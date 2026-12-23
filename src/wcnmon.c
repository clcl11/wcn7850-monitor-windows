/* wcnmon.c - WCN7850 Windows A2 thin-kernel driver: DriverEntry / PnP / Power / IOCTL
 *
 * Implements WDM lifecycle (AddDevice, synchronous START_DEVICE at PASSIVE_LEVEL,
 * IO_REMOVE_LOCK, compliant PnP/Power forwarding, IRP_MJ_CLEANUP DMA reclamation)
 * and user-space IOCTLs on \\.\WcnMon.
 */

#include <initguid.h>
#include "wcnmon.h"
#include "wcn_regs.h"

/* ---- Globals ---- */

static PDEVICE_EXTENSION gWcnExt = NULL;
static KSPIN_LOCK        gExtLock;
static PDEVICE_OBJECT    gControlDevObj = NULL;
static UNICODE_STRING    gControlName;
static UNICODE_STRING    gControlLink;

static PDEVICE_EXTENSION WcnAcquireGlobalExt(PVOID tag)
{
    KIRQL oldIrql;
    PDEVICE_EXTENSION ext;

    KeAcquireSpinLock(&gExtLock, &oldIrql);
    ext = gWcnExt;
    if (ext != NULL) {
        if (!NT_SUCCESS(IoAcquireRemoveLock(&ext->RemoveLock, tag))) {
            ext = NULL;
        }
    }
    KeReleaseSpinLock(&gExtLock, oldIrql);
    return ext;
}

/* {7B2C8F4E-9D1A-4C5B-A3E7-0F1D2C3B4A5E} - WCNMON device interface */
DEFINE_GUID(GUID_DEVINTERFACE_WCNMON,
    0x7b2c8f4e, 0x9d1a, 0x4c5b,
    0xa3, 0xe7, 0x0f, 0x1d, 0x2c, 0x3b, 0x4a, 0x5e);

/* {496b8280-6f25-11d0-beaf-08002be2092f} - GUID_BUS_INTERFACE_STANDARD */
DEFINE_GUID(GUID_BUS_INTERFACE_STANDARD,
    0x496B8280L, 0x6F25, 0x11D0, 0xBE, 0xAF, 0x08,
    0x00, 0x2B, 0xE2, 0x09, 0x2F);

/* {649fdf26-3bc0-4813-ad24-7e0c1eda3fa3} - GUID_DEVICE_RESET_INTERFACE_STANDARD */
DEFINE_GUID(GUID_DEVICE_RESET_INTERFACE_STANDARD,
    0x649FDF26L, 0x3BC0, 0x4813, 0xAD, 0x24, 0x7E,
    0x0C, 0x1E, 0xDA, 0x3F, 0xA3);

/* ---- Forward declarations ---- */

static NTSTATUS WcnCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS WcnClose(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS WcnCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS WcnShutdown(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS WcnDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS WcnPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS WcnPower(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS WcnForwardIrp(PDEVICE_OBJECT DeviceObject, PIRP Irp);

static NTSTATUS WcnPnpSyncComplete(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS WcnForwardIrpSync(PDEVICE_OBJECT LowerDevice, PIRP Irp)
{
    KEVENT event;
    NTSTATUS status;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, WcnPnpSyncComplete, &event, TRUE, TRUE, TRUE);

    status = IoCallDriver(LowerDevice, Irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = Irp->IoStatus.Status;
    }
    return status;
}

static VOID WcnDestroyControlDevice(VOID)
{
    if (gControlDevObj) {
        IoDeleteSymbolicLink(&gControlLink);
        IoDeleteDevice(gControlDevObj);
        gControlDevObj = NULL;
    }
}

static NTSTATUS WcnCreateControlDevice(PDRIVER_OBJECT DriverObject)
{
    NTSTATUS status;

    if (gControlDevObj)
        return STATUS_SUCCESS;

    status = IoCreateDevice(DriverObject,
                            0,
                            &gControlName,
                            FILE_DEVICE_WCNMON,
                            0,
                            FALSE,
                            &gControlDevObj);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[WCNMON] IoCreateDevice(control) failed: 0x%x\n", status);
        gControlDevObj = NULL;
        return status;
    }

    status = IoCreateSymbolicLink(&gControlLink, &gControlName);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[WCNMON] IoCreateSymbolicLink failed: 0x%x\n", status);
        IoDeleteDevice(gControlDevObj);
        gControlDevObj = NULL;
        return status;
    }

    gControlDevObj->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* DriverEntry                                                         */
/* ------------------------------------------------------------------ */

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    DbgPrint("[WCNMON] DriverEntry v2.1 (A2 thin-kernel proxy, auto-unload)\n");

    KeInitializeSpinLock(&gExtLock);

    RtlInitUnicodeString(&gControlName, WCNMON_FILE_DEVICE);
    RtlInitUnicodeString(&gControlLink, WCNMON_LINK_NAME);

    DriverObject->MajorFunction[IRP_MJ_CREATE] = WcnCreate;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = WcnClose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = WcnCleanup;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN] = WcnShutdown;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = WcnDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = WcnPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = WcnPower;
    DriverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = WcnForwardIrp;
    DriverObject->DriverUnload = WcnUnload;
    DriverObject->DriverExtension->AddDevice = WcnAddDevice;

    DbgPrint("[WCNMON] DriverEntry complete\n");
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* AddDevice                                                           */
/* ------------------------------------------------------------------ */

_Use_decl_annotations_
NTSTATUS WcnAddDevice(PDRIVER_OBJECT DriverObject,
                      PDEVICE_OBJECT PhysicalDeviceObject)
{
    NTSTATUS status;
    PDEVICE_EXTENSION ext = NULL;
    PDEVICE_OBJECT fdo = NULL;

    DbgPrint("[WCNMON] AddDevice(PDO=%p)\n", PhysicalDeviceObject);

    status = IoCreateDevice(DriverObject,
                            sizeof(DEVICE_EXTENSION),
                            NULL,
                            FILE_DEVICE_WCNMON,
                            FILE_DEVICE_SECURE_OPEN,
                            FALSE,
                            &fdo);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[WCNMON] IoCreateDevice(FDO) failed: 0x%x\n", status);
        return status;
    }

    ext = (PDEVICE_EXTENSION)fdo->DeviceExtension;
    RtlZeroMemory(ext, sizeof(DEVICE_EXTENSION));
    ext->Fdo = fdo;
    ext->Pdo = PhysicalDeviceObject;

    IoInitializeRemoveLock(&ext->RemoveLock, WCNMON_POOL_TAG, 0, 0);
    KeInitializeSpinLock(&ext->WindowLock);
    KeInitializeSpinLock(&ext->IrqEventLock);
    ExInitializeFastMutex(&ext->DmaMutex);

    ext->LowerDeviceObject = IoAttachDeviceToDeviceStack(fdo, PhysicalDeviceObject);
    if (!ext->LowerDeviceObject) {
        DbgPrint("[WCNMON] IoAttachDeviceToDeviceStack failed\n");
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }

    fdo->Flags |= DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;

    status = WcnPciQueryBusInterface(ext);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[WCNMON] WARNING: BUS_INTERFACE_STANDARD query failed: 0x%x\n", status);
    }

    status = WcnCreateControlDevice(DriverObject);
    if (!NT_SUCCESS(status)) {
        WcnPciReleaseBusInterface(ext);
        IoDetachDevice(ext->LowerDeviceObject);
        IoDeleteDevice(fdo);
        return status;
    }

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&gExtLock, &oldIrql);
        gWcnExt = ext;
        KeReleaseSpinLock(&gExtLock, oldIrql);
    }
    DbgPrint("[WCNMON] AddDevice OK: FDO=%p lower=%p ctrl=%p\n",
             fdo, ext->LowerDeviceObject, gControlDevObj);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Unload                                                              */
/* ------------------------------------------------------------------ */

_Use_decl_annotations_
VOID WcnUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    DbgPrint("[WCNMON] Unload\n");

    WcnDestroyControlDevice();
}

/* ------------------------------------------------------------------ */
/* CREATE / CLOSE / CLEANUP / SHUTDOWN                                 */
/* ------------------------------------------------------------------ */

_Use_decl_annotations_
NTSTATUS WcnCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);

    if (DeviceObject == gControlDevObj) {
        PDEVICE_EXTENSION ext = WcnAcquireGlobalExt(Irp);
        if (!ext) {
            WcnCompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
            return STATUS_DEVICE_NOT_READY;
        }
        if (InterlockedCompareExchange(&ext->ControlOpenCount, 1, 0) != 0) {
            DbgPrint("[WCNMON] CREATE rejected: \\\\.\\WcnMon already open by another handle\n");
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            WcnCompleteIrp(Irp, STATUS_SHARING_VIOLATION, 0);
            return STATUS_SHARING_VIOLATION;
        }
        ext->ActiveFileObject = stack->FileObject;
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
    }

    WcnCompleteIrp(Irp, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS WcnClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    WcnCompleteIrp(Irp, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS WcnCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PDEVICE_EXTENSION ext = WcnAcquireGlobalExt(Irp);

    if (ext) {
        WcnIrqCleanupForFile(ext, stack->FileObject);
        WcnDmaCleanupForFile(ext, stack->FileObject);
        if (DeviceObject == gControlDevObj && ext->ActiveFileObject == stack->FileObject) {
            ext->ActiveFileObject = NULL;
            InterlockedExchange(&ext->ControlOpenCount, 0);
        }
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
    }

    WcnCompleteIrp(Irp, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS WcnShutdown(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    WcnCompleteIrp(Irp, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Forward generic internal IOCTLs                                     */
/* ------------------------------------------------------------------ */

_Use_decl_annotations_
NTSTATUS WcnForwardIrp(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PDEVICE_EXTENSION ext;

    if (DeviceObject == gControlDevObj) {
        WcnCompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    ext = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (!ext || !ext->LowerDeviceObject) {
        WcnCompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDeviceObject, Irp);
}

/* ------------------------------------------------------------------ */
/* POWER (D3 teardown / D0 restore at PASSIVE_LEVEL via DO_POWER_PAGABLE) */
/* ------------------------------------------------------------------ */

static NTSTATUS WcnForwardPowerIrpSync(PDEVICE_OBJECT LowerDevice, PIRP Irp)
{
    KEVENT event;
    NTSTATUS status;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, WcnPnpSyncComplete, &event, TRUE, TRUE, TRUE);

    status = PoCallDriver(LowerDevice, Irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = Irp->IoStatus.Status;
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS WcnPower(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PDEVICE_EXTENSION ext;
    NTSTATUS status;

    if (DeviceObject == gControlDevObj) {
        PoStartNextPowerIrp(Irp);
        WcnCompleteIrp(Irp, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    ext = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (!ext || !ext->LowerDeviceObject) {
        PoStartNextPowerIrp(Irp);
        WcnCompleteIrp(Irp, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    status = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        PoStartNextPowerIrp(Irp);
        WcnCompleteIrp(Irp, status, 0);
        return status;
    }

    if (stack->MinorFunction == IRP_MN_SET_POWER &&
        stack->Parameters.Power.Type == DevicePowerState) {
        DEVICE_POWER_STATE targetState = stack->Parameters.Power.State.DeviceState;

        if (targetState > PowerDeviceD0) {
            /* Powering DOWN (D0 -> D3): disable BME and disconnect IRQ BEFORE pci.sys cuts power */
            DbgPrint("[WCNMON] SET_POWER DeviceState=%d (powering down)\n", (int)targetState);
            WcnPciPowerDown(ext);
            PoSetPowerState(DeviceObject, DevicePowerState, stack->Parameters.Power.State);
            PoStartNextPowerIrp(Irp);
            IoSkipCurrentIrpStackLocation(Irp);
            status = PoCallDriver(ext->LowerDeviceObject, Irp);
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            return status;
        } else if (targetState == PowerDeviceD0) {
            /* Powering UP (D3 -> D0): let pci.sys restore device power & config space first */
            DbgPrint("[WCNMON] SET_POWER DeviceState=D0 (powering up)\n");
            status = WcnForwardPowerIrpSync(ext->LowerDeviceObject, Irp);
            if (NT_SUCCESS(status)) {
                WcnPciPowerUp(ext);
                PoSetPowerState(DeviceObject, DevicePowerState, stack->Parameters.Power.State);
            }
            PoStartNextPowerIrp(Irp);
            WcnCompleteIrp(Irp, status, 0);
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            return status;
        }
    }

    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    status = PoCallDriver(ext->LowerDeviceObject, Irp);
    IoReleaseRemoveLock(&ext->RemoveLock, Irp);
    return status;
}

/* ------------------------------------------------------------------ */
/* PNP (synchronous PASSIVE_LEVEL START + RemoveLock + clean REMOVE)   */
/* ------------------------------------------------------------------ */

_Use_decl_annotations_
NTSTATUS WcnPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PDEVICE_EXTENSION ext;
    NTSTATUS status;

    if (DeviceObject == gControlDevObj) {
        WcnCompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    ext = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (!ext || !ext->LowerDeviceObject) {
        WcnCompleteIrp(Irp, STATUS_NO_SUCH_DEVICE, 0);
        return STATUS_NO_SUCH_DEVICE;
    }

    status = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        WcnCompleteIrp(Irp, status, 0);
        return status;
    }

    switch (stack->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = WcnForwardIrpSync(ext->LowerDeviceObject, Irp);
        if (NT_SUCCESS(status)) {
            status = WcnPciStartDevice(
                ext,
                stack->Parameters.StartDevice.AllocatedResources,
                stack->Parameters.StartDevice.AllocatedResourcesTranslated);
        }
        WcnCompleteIrp(Irp, status, 0);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_STOP_DEVICE:
        DbgPrint("[WCNMON] STOP_DEVICE\n");
        WcnIrqCleanupForFile(ext, NULL);
        WcnDmaCleanupForFile(ext, NULL);
        WcnPciStopDevice(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_SURPRISE_REMOVAL:
        DbgPrint("[WCNMON] SURPRISE_REMOVAL\n");
        WcnIrqCleanupForFile(ext, NULL);
        WcnDmaCleanupForFile(ext, NULL);
        WcnPciStopDevice(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    case IRP_MN_REMOVE_DEVICE:
        DbgPrint("[WCNMON] REMOVE_DEVICE\n");
        /* Clear global pointer under lock before draining RemoveLock */
        {
            KIRQL oldIrql;
            KeAcquireSpinLock(&gExtLock, &oldIrql);
            if (gWcnExt == ext)
                gWcnExt = NULL;
            KeReleaseSpinLock(&gExtLock, oldIrql);
        }

        IoReleaseRemoveLockAndWait(&ext->RemoveLock, Irp);

        WcnIrqCleanupForFile(ext, NULL);
        WcnDmaCleanupForFile(ext, NULL);
        WcnPciStopDevice(ext);
        WcnPciReleaseBusInterface(ext);
        WcnDestroyControlDevice();

        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDeviceObject, Irp);

        IoDetachDevice(ext->LowerDeviceObject);
        IoDeleteDevice(ext->Fdo);
        DbgPrint("[WCNMON] REMOVE_DEVICE complete\n");
        return status;

    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
        /* Required by WDM: function driver must set STATUS_SUCCESS before forwarding */
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;

    default:
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(ext->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        return status;
    }
}

/* ------------------------------------------------------------------ */
/* DEVICE_CONTROL                                                      */
/* ------------------------------------------------------------------ */

static BOOLEAN WcnIsConfigOffsetWriteBlocked(ULONG offset, ULONG length)
{
    ULONG end = offset + length;
    /* Block BAR0..BAR5 (0x10..0x27) and Expansion ROM BAR (0x30..0x33) */
    if (offset < 0x28 && end > 0x10)
        return TRUE;
    if (offset < 0x34 && end > 0x30)
        return TRUE;
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS WcnDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG ctlCode = stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = stack->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    PDEVICE_EXTENSION ext = WcnAcquireGlobalExt(Irp);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (!ext) {
        WcnCompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
        return STATUS_DEVICE_NOT_READY;
    }

    if (!ext->DeviceStarted || !ext->Bar0Virt) {
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        WcnCompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
        return STATUS_DEVICE_NOT_READY;
    }

    if (ext->DevicePoweredDown) {
        IoReleaseRemoveLock(&ext->RemoveLock, Irp);
        WcnCompleteIrp(Irp, STATUS_DEVICE_POWERED_OFF, 0);
        return STATUS_DEVICE_POWERED_OFF;
    }

    status = STATUS_INVALID_DEVICE_REQUEST;

    switch (ctlCode) {
    case IOCTL_WCNMON_GET_CHIP_INFO:
        if (outLen < sizeof(WCNMON_CHIP_INFO)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            PWCNMON_CHIP_INFO ci = (PWCNMON_CHIP_INFO)buf;
            RtlZeroMemory(ci, sizeof(*ci));
            ci->SocHwVersionRaw = ext->SocHwVersion;
            ci->SocHwMajor = (ext->SocHwVersion & WCN_TCSR_SOC_HW_VER_MAJOR_MASK) >> 8;
            ci->SocHwMinor = (ext->SocHwVersion & WCN_TCSR_SOC_HW_VER_MINOR_MASK) >> 4;
            ci->WindowRegValue = WcnPciRead32(ext, WCN_WINDOW_REG_ADDRESS);
            ci->Bar0Length = ext->Bar0Length;
            ci->DriverVersion = WCNMON_DRIVER_VERSION;
            info = sizeof(*ci);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_WCNMON_READ_REG:
        if (inLen < sizeof(WCNMON_REG_RW) || outLen < sizeof(WCNMON_REG_RW)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            PWCNMON_REG_RW rw = (PWCNMON_REG_RW)buf;
            if (!WcnPciRead32Safe(ext, rw->Offset, &rw->Value)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            info = sizeof(*rw);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_WCNMON_WRITE_REG:
        if (inLen < sizeof(WCNMON_REG_RW)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            PWCNMON_REG_RW rw = (PWCNMON_REG_RW)buf;
            if (!WcnPciWrite32Safe(ext, rw->Offset, rw->Value)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            (VOID)WcnPciRead32Safe(ext, rw->Offset, &rw->Value);
            info = (outLen >= sizeof(*rw)) ? sizeof(*rw) : 0;
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_WCNMON_RESET_CHIP:
        WcnPciSwReset(ext, TRUE);
        /* Re-enable PCI Bus Master after chip is cleanly reset to PBL
         * (recovers cleanly if a prior crashed process triggered CLEANUP BME disable). */
        WcnPciEnableBusMaster(ext);
        (VOID)WcnPciSmokeTest(ext);
        info = 0;
        status = STATUS_SUCCESS;
        break;

    case IOCTL_WCNMON_GET_PCI_INFO:
        if (outLen < sizeof(WCNMON_PCI_INFO)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            PWCNMON_PCI_INFO pi = (PWCNMON_PCI_INFO)buf;
            ULONG flags = 0;
            /* Refresh live MHI/BHI status so callers never read stale START_DEVICE cache */
            ext->MhiStatus = WcnPciRead32(ext, WCN_MHI_STATUS);
            if (ext->BhiOffset != 0 && ext->BhiOffset < ext->Bar0Length - 0x40UL) {
                ext->BhiExecEnv = WcnPciRead32(ext, ext->BhiOffset + WCN_BHI_EXECENV);
            }
            RtlZeroMemory(pi, sizeof(*pi));
            if (ext->SmokeTestPassed)     flags |= WCNMON_PCI_FLAG_SMOKE_PASSED;
            if (ext->WindowWriteVerified) flags |= WCNMON_PCI_FLAG_WINDOW_WRITABLE;
            if (ext->InterruptConnected)  flags |= WCNMON_PCI_FLAG_IRQ_CONNECTED;
            if (ext->IsMsi64)             flags |= WCNMON_PCI_FLAG_MSI_64BIT;

            pi->DriverVersion = WCNMON_DRIVER_VERSION;
            pi->Flags = flags;
            pi->Bar0Phys = (ULONGLONG)ext->Bar0Phys.QuadPart;
            pi->Bar0Length = ext->Bar0Length;
            pi->VendorId = ext->VendorId;
            pi->DeviceId = ext->DeviceId;
            pi->SubsysVendorId = ext->SubsysVendorId;
            pi->SubsysDeviceId = ext->SubsysDeviceId;
            pi->RevisionId = ext->RevisionId;
            pi->MsiCapOffset = ext->MsiCapOffset;
            pi->PcieCapOffset = ext->PcieCapOffset;
            pi->IrqMode = ext->IrqMode;
            pi->MsiVectorCount = ext->MsiVectorCount;
            pi->MsiAddress = ext->MsiAddress;
            pi->MsiData = ext->MsiData;
            pi->SocHwVersionRaw = ext->SocHwVersion;
            pi->WindowRegAfterSmoke = ext->WindowRegAfterSmoke;
            pi->MhiRegLen = ext->MhiRegLen;
            pi->MhiVer = ext->MhiVer;
            pi->BhiOffset = ext->BhiOffset;
            pi->BhieOffset = ext->BhieOffset;
            pi->MhiStatus = ext->MhiStatus;
            pi->BhiExecEnv = ext->BhiExecEnv;
            info = sizeof(*pi);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_WCNMON_READ_CFG:
        if (inLen < sizeof(WCNMON_CFG_RW) || outLen < sizeof(WCNMON_CFG_RW)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            PWCNMON_CFG_RW cfg = (PWCNMON_CFG_RW)buf;
            ULONG val = 0;
            if (cfg->Length != 1 && cfg->Length != 2 && cfg->Length != 4) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            status = WcnPciReadConfig(ext, cfg->Offset, &val, cfg->Length);
            if (NT_SUCCESS(status)) {
                cfg->Value = val;
                info = sizeof(*cfg);
            }
        }
        break;

    case IOCTL_WCNMON_WRITE_CFG:
        if (inLen < sizeof(WCNMON_CFG_RW)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            PWCNMON_CFG_RW cfg = (PWCNMON_CFG_RW)buf;
            ULONG val = cfg->Value;
            if (cfg->Length != 1 && cfg->Length != 2 && cfg->Length != 4) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            if (WcnIsConfigOffsetWriteBlocked(cfg->Offset, cfg->Length)) {
                status = STATUS_ACCESS_DENIED;
                break;
            }
            status = WcnPciWriteConfig(ext, cfg->Offset, &val, cfg->Length);
            if (NT_SUCCESS(status) && outLen >= sizeof(*cfg)) {
                ULONG rb = 0;
                (VOID)WcnPciReadConfig(ext, cfg->Offset, &rb, cfg->Length);
                cfg->Value = rb;
                info = sizeof(*cfg);
            }
        }
        break;

    case IOCTL_WCNMON_DMA_ALLOC:
        if (inLen < sizeof(WCNMON_DMA_ALLOC_REQ) || outLen < sizeof(WCNMON_DMA_ALLOC_RESP)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            WCNMON_DMA_ALLOC_REQ req;
            WCNMON_DMA_ALLOC_RESP resp;
            RtlCopyMemory(&req, buf, sizeof(req));
            RtlZeroMemory(&resp, sizeof(resp));
            status = WcnDmaAlloc(ext, stack->FileObject, &req, &resp);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(buf, &resp, sizeof(resp));
                info = sizeof(resp);
            }
        }
        break;

    case IOCTL_WCNMON_DMA_FREE:
        if (inLen < sizeof(WCNMON_DMA_FREE_REQ)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            PWCNMON_DMA_FREE_REQ req = (PWCNMON_DMA_FREE_REQ)buf;
            status = WcnDmaFree(ext, stack->FileObject, req->HandleId);
            info = 0;
        }
        break;

    case IOCTL_WCNMON_REGISTER_IRQ_EVENT:
        if (inLen < sizeof(WCNMON_IRQ_EVENT_REQ)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            PWCNMON_IRQ_EVENT_REQ req = (PWCNMON_IRQ_EVENT_REQ)buf;
            status = WcnIrqRegisterEvent(ext, stack->FileObject, req->EventHandle);
            info = 0;
        }
        break;

    case IOCTL_WCNMON_GET_IRQ_STATUS:
        if (outLen < sizeof(WCNMON_IRQ_STATUS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            PWCNMON_IRQ_STATUS st = (PWCNMON_IRQ_STATUS)buf;
            WcnIrqGetStatus(ext, st);
            info = sizeof(*st);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_WCNMON_BAR0_RAW_RW:
        if (inLen < sizeof(WCNMON_BAR0_RAW_RW) || outLen < sizeof(WCNMON_BAR0_RAW_RW)) {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        {
            PWCNMON_BAR0_RAW_RW rw = (PWCNMON_BAR0_RAW_RW)buf;
            if (!WcnPciBar0RawRw(ext, rw->Offset, rw->IsWrite ? TRUE : FALSE, &rw->Value)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            info = sizeof(*rw);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_WCNMON_FLR_RESET:
        if (outLen < sizeof(WCNMON_FLR_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            WCNMON_FLR_RESULT res;
            status = WcnPciFlrReset(ext, &res);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(buf, &res, sizeof(res));
                info = sizeof(res);
            }
        }
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    IoReleaseRemoveLock(&ext->RemoveLock, Irp);
    WcnCompleteIrp(Irp, status, info);
    return status;
}

/* ------------------------------------------------------------------ */
/* Helper: complete an IRP inline                                      */
/* ------------------------------------------------------------------ */

_Use_decl_annotations_
VOID WcnCompleteIrp(PIRP Irp, NTSTATUS Status, ULONG_PTR Information)
{
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
}
