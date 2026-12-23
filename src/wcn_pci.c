/* wcn_pci.c - WCN7850 A2 thin-kernel PCIe / BAR0 / MSI / DMA hardware proxy
 *
 * Key fixes over M1 prototype:
 *   1. BAR0 physical address & size are taken strictly from PnP
 *      AllocatedResourcesTranslated (zero PCI config BAR probing/corruption).
 *   2. Fixed register window mask GENMASK(24,19) = 0x01F80000 (6 bits).
 *   3. Smoke test proves BAR0 is genuinely writable (0x310C readback == 0x40000036)
 *      in addition to TCSR_SOC_HW_VERSION major == 2 and MHI header reads.
 *   4. No destructive chip reset during START_DEVICE (reset only on explicit IOCTL).
 *   5. MSI / fallback interrupt hook via IoConnectInterruptEx -> DPC -> user KEVENT.
 *   6. Crash-safe contiguous DMA pool mapped into user space with automatic
 *      IRP_MJ_CLEANUP reclamation (prevents BugCheck 0x76 PROCESS_HAS_LOCKED_PAGES).
 */

#include "wcnmon.h"
#include "wcn_regs.h"

/* ---- Static helpers ---- */

static VOID WcnSleepMs(ULONG ms)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -10000LL * (LONGLONG)ms;
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        /* Fallback only if ever called at elevated IRQL */
        KeStallExecutionProcessor(ms * 1000UL);
    }
}

static NTSTATUS WcnSyncIrpComplete(PDEVICE_OBJECT DeviceObject,
                                   PIRP Irp,
                                   PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* ---- PCI config-space interface (BUS_INTERFACE_STANDARD) ---- */

NTSTATUS WcnPciQueryBusInterface(PDEVICE_EXTENSION ext)
{
    NTSTATUS status;
    PIRP irp;
    PIO_STACK_LOCATION isl;
    KEVENT event;
    BUS_INTERFACE_STANDARD iface;
    PDEVICE_OBJECT target;

    if (ext->PciInterface)
        return STATUS_SUCCESS;

    target = ext->LowerDeviceObject ? ext->LowerDeviceObject : ext->Pdo;
    if (!target)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(&iface, sizeof(iface));
    iface.Size = (USHORT)sizeof(BUS_INTERFACE_STANDARD);
    iface.Version = 1;

    KeInitializeEvent(&event, NotificationEvent, FALSE);

    irp = IoAllocateIrp(target->StackSize, FALSE);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;

    isl = IoGetNextIrpStackLocation(irp);
    isl->MajorFunction = IRP_MJ_PNP;
    isl->MinorFunction = IRP_MN_QUERY_INTERFACE;
    isl->Parameters.QueryInterface.InterfaceType = (LPGUID)&GUID_BUS_INTERFACE_STANDARD;
    isl->Parameters.QueryInterface.Size = (USHORT)sizeof(BUS_INTERFACE_STANDARD);
    isl->Parameters.QueryInterface.Version = 1;
    isl->Parameters.QueryInterface.Interface = (PINTERFACE)&iface;
    isl->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;

    IoSetCompletionRoutine(irp, WcnSyncIrpComplete, &event, TRUE, TRUE, TRUE);

    status = IoCallDriver(target, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
    }

    IoFreeIrp(irp);

    if (NT_SUCCESS(status)) {
        ext->PciInterface = (PBUS_INTERFACE_STANDARD)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            sizeof(BUS_INTERFACE_STANDARD),
            WCNMON_POOL_TAG);
        if (!ext->PciInterface) {
            if (iface.InterfaceDereference)
                iface.InterfaceDereference(iface.Context);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(ext->PciInterface, &iface, sizeof(BUS_INTERFACE_STANDARD));
        DbgPrint("[WCNMON] BUS_INTERFACE_STANDARD acquired\n");
    }

    return status;
}

VOID WcnPciReleaseBusInterface(PDEVICE_EXTENSION ext)
{
    if (ext->PciInterface) {
        if (ext->PciInterface->InterfaceDereference) {
            ext->PciInterface->InterfaceDereference(ext->PciInterface->Context);
        }
        ExFreePoolWithTag(ext->PciInterface, WCNMON_POOL_TAG);
        ext->PciInterface = NULL;
    }
}

NTSTATUS WcnPciReadConfig(PDEVICE_EXTENSION ext, ULONG offset,
                          PVOID buffer, ULONG length)
{
    PBUS_INTERFACE_STANDARD iface = ext->PciInterface;
    ULONG got;

    if (!iface || !iface->GetBusData)
        return STATUS_DEVICE_NOT_READY;
    if (offset > 0x1000 || length == 0 || (offset + length) > 0x1000)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(buffer, length);
    got = iface->GetBusData(iface->Context,
                            PCI_WHICHSPACE_CONFIG,
                            buffer,
                            offset,
                            length);
    return (got == length) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

NTSTATUS WcnPciWriteConfig(PDEVICE_EXTENSION ext, ULONG offset,
                           PVOID buffer, ULONG length)
{
    PBUS_INTERFACE_STANDARD iface = ext->PciInterface;
    ULONG written;

    if (!iface || !iface->SetBusData)
        return STATUS_DEVICE_NOT_READY;
    if (offset > 0x1000 || length == 0 || (offset + length) > 0x1000)
        return STATUS_INVALID_PARAMETER;

    written = iface->SetBusData(iface->Context,
                                PCI_WHICHSPACE_CONFIG,
                                buffer,
                                offset,
                                length);
    return (written == length) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

VOID WcnPciEnableBusMaster(PDEVICE_EXTENSION ext)
{
    USHORT cmd = 0;
    USHORT rb = 0;

    if (NT_SUCCESS(WcnPciReadConfig(ext, 0x04, &cmd, sizeof(cmd)))) {
        USHORT newCmd = (USHORT)(cmd | 0x0006);
        if (newCmd != cmd) {
            (VOID)WcnPciWriteConfig(ext, 0x04, &newCmd, sizeof(newCmd));
            (VOID)WcnPciReadConfig(ext, 0x04, &rb, sizeof(rb));
            DbgPrint("[WCNMON] PCI Bus Master enabled (cmd=0x%04x -> 0x%04x)\n", cmd, rb);
        }
    }
}

VOID WcnPciDisableBusMaster(PDEVICE_EXTENSION ext)
{
    USHORT cmd = 0;
    USHORT rb = 0;

    if (NT_SUCCESS(WcnPciReadConfig(ext, 0x04, &cmd, sizeof(cmd)))) {
        if (cmd & 0x0004) {
            cmd &= (USHORT)~0x0004;
            (VOID)WcnPciWriteConfig(ext, 0x04, &cmd, sizeof(cmd));
            /* Flush posted config write and let in-flight PCIe DMA TLPs drain */
            (VOID)WcnPciReadConfig(ext, 0x04, &rb, sizeof(rb));
            WcnSleepMs(20);
            DbgPrint("[WCNMON] PCI Bus Master disabled & drained (cmd=0x%04x)\n", rb);
        }
    }
}

static VOID WcnPciDisableAspm(PDEVICE_EXTENSION ext)
{
    USHORT lctl = 0;
    USHORT rb = 0;

    if (ext->PcieCapOffset == 0)
        return;

    if (NT_SUCCESS(WcnPciReadConfig(ext, ext->PcieCapOffset + 0x10UL, &lctl, sizeof(lctl)))) {
        if (lctl & 0x0003U) {
            if (!ext->AspmSaved) {
                ext->SavedLinkCtl = lctl;
                ext->AspmSaved = TRUE;
            }
            lctl &= 0xFFFCU;
            (VOID)WcnPciWriteConfig(ext, ext->PcieCapOffset + 0x10UL, &lctl, sizeof(lctl));
            (VOID)WcnPciReadConfig(ext, ext->PcieCapOffset + 0x10UL, &rb, sizeof(rb));
            DbgPrint("[WCNMON] PCIe ASPM disabled for wcnmon session (lctl=0x%04x -> 0x%04x)\n",
                     ext->SavedLinkCtl, rb);
        }
    }
}

static VOID WcnPciRestoreAspm(PDEVICE_EXTENSION ext)
{
    if (ext->AspmSaved && ext->PcieCapOffset != 0) {
        USHORT lctl = ext->SavedLinkCtl;
        (VOID)WcnPciWriteConfig(ext, ext->PcieCapOffset + 0x10UL, &lctl, sizeof(lctl));
        ext->AspmSaved = FALSE;
        DbgPrint("[WCNMON] PCIe ASPM restored (lctl=0x%04x)\n", lctl);
    }
}

/* Parse PCI identity & capability list (MSI=0x05, PCIe=0x10) */
static VOID WcnPciProbeCapabilities(PDEVICE_EXTENSION ext)
{
    USHORT statusReg = 0;
    UCHAR capPtr = 0;
    ULONG iter;

    (VOID)WcnPciReadConfig(ext, 0x00, &ext->VendorId, sizeof(ext->VendorId));
    (VOID)WcnPciReadConfig(ext, 0x02, &ext->DeviceId, sizeof(ext->DeviceId));
    (VOID)WcnPciReadConfig(ext, 0x08, &ext->RevisionId, sizeof(ext->RevisionId));
    (VOID)WcnPciReadConfig(ext, 0x2C, &ext->SubsysVendorId, sizeof(ext->SubsysVendorId));
    (VOID)WcnPciReadConfig(ext, 0x2E, &ext->SubsysDeviceId, sizeof(ext->SubsysDeviceId));
    (VOID)WcnPciReadConfig(ext, 0x06, &statusReg, sizeof(statusReg));

    ext->MsiCapOffset = 0;
    ext->PcieCapOffset = 0;

    if (statusReg & 0x0010) { /* Capabilities List present */
        if (NT_SUCCESS(WcnPciReadConfig(ext, 0x34, &capPtr, sizeof(capPtr)))) {
            capPtr &= 0xFC;
            for (iter = 0; iter < 48 && capPtr >= 0x40; iter++) {
                UCHAR hdr[2] = { 0, 0 };
                if (!NT_SUCCESS(WcnPciReadConfig(ext, capPtr, hdr, sizeof(hdr))))
                    break;
                if (hdr[0] == WCN_PCI_CAP_ID_MSI && ext->MsiCapOffset == 0)
                    ext->MsiCapOffset = capPtr;
                else if (hdr[0] == WCN_PCI_CAP_ID_PCIE && ext->PcieCapOffset == 0)
                    ext->PcieCapOffset = capPtr;
                capPtr = (UCHAR)(hdr[1] & 0xFC);
            }
        }
    }

    if (ext->MsiCapOffset != 0) {
        USHORT msiCtrl = 0;
        ULONG addrLo = 0, addrHi = 0;
        USHORT data16 = 0;

        (VOID)WcnPciReadConfig(ext, ext->MsiCapOffset + 2, &msiCtrl, sizeof(msiCtrl));
        ext->IsMsi64 = (msiCtrl & 0x0080) ? TRUE : FALSE;
        (VOID)WcnPciReadConfig(ext, ext->MsiCapOffset + 4, &addrLo, sizeof(addrLo));
        if (ext->IsMsi64) {
            (VOID)WcnPciReadConfig(ext, ext->MsiCapOffset + 8, &addrHi, sizeof(addrHi));
            (VOID)WcnPciReadConfig(ext, ext->MsiCapOffset + 12, &data16, sizeof(data16));
        } else {
            (VOID)WcnPciReadConfig(ext, ext->MsiCapOffset + 8, &data16, sizeof(data16));
        }

        if (ext->MsiAddress == 0) {
            ext->MsiAddress = ((ULONGLONG)addrHi << 32) | (ULONGLONG)addrLo;
            ext->MsiData = (ULONG)data16;
        }
        DbgPrint("[WCNMON] PCI MSI cap@0x%02x ctrl=0x%04x 64bit=%d cfgAddr=0x%I64x cfgData=0x%04x\n",
                 ext->MsiCapOffset, msiCtrl, ext->IsMsi64,
                 ((ULONGLONG)addrHi << 32) | (ULONGLONG)addrLo, data16);
    }

    DbgPrint("[WCNMON] PCI ID %04x:%04x subsys %04x:%04x rev=%02x pcieCap@0x%02x\n",
             ext->VendorId, ext->DeviceId,
             ext->SubsysVendorId, ext->SubsysDeviceId,
             ext->RevisionId, ext->PcieCapOffset);
}

/* ---- Interrupt service routines & DPC ---- */

static VOID WcnIrqDpcRoutine(PKDPC Dpc,
                             PVOID DeferredContext,
                             PVOID SystemArgument1,
                             PVOID SystemArgument2)
{
    PDEVICE_EXTENSION ext = (PDEVICE_EXTENSION)DeferredContext;
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    KeAcquireSpinLock(&ext->IrqEventLock, &oldIrql);
    if (ext->UserIrqEvent != NULL) {
        KeSetEvent(ext->UserIrqEvent, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&ext->IrqEventLock, oldIrql);
}

static BOOLEAN WcnMessageIsr(PKINTERRUPT Interrupt,
                             PVOID ServiceContext,
                             ULONG MessageID)
{
    PDEVICE_EXTENSION ext = (PDEVICE_EXTENSION)ServiceContext;
    ULONG bit = MessageID & 63UL;

    UNREFERENCED_PARAMETER(Interrupt);

    InterlockedOr64(&ext->IrqPendingMask, (LONG64)(1ULL << bit));
    if (MessageID < WCNMON_MAX_MSI_VECTORS) {
        InterlockedIncrement(&ext->IrqCounts[MessageID]);
    }
    KeInsertQueueDpc(&ext->IrqDpc, NULL, NULL);
    return TRUE;
}

static BOOLEAN WcnLineIsr(PKINTERRUPT Interrupt,
                          PVOID ServiceContext)
{
    PDEVICE_EXTENSION ext = (PDEVICE_EXTENSION)ServiceContext;

    UNREFERENCED_PARAMETER(Interrupt);

    InterlockedOr64(&ext->IrqPendingMask, 1LL);
    InterlockedIncrement(&ext->IrqCounts[0]);
    KeInsertQueueDpc(&ext->IrqDpc, NULL, NULL);
    /* Line interrupts on PCI can be shared; only claim if we actually use INTx.
     * WCN7850 uses MSI when INF advertises MSISupported=1. */
    return FALSE;
}

static VOID WcnDisconnectInterrupt(PDEVICE_EXTENSION ext)
{
    IO_DISCONNECT_INTERRUPT_PARAMETERS disconn;

    if (!ext->InterruptConnected)
        return;

    RtlZeroMemory(&disconn, sizeof(disconn));
    if (ext->IrqMode == WCNMON_IRQ_MODE_MSI && ext->InterruptMessageInfo != NULL) {
        disconn.Version = CONNECT_MESSAGE_BASED;
        disconn.ConnectionContext.InterruptMessageTable = ext->InterruptMessageInfo;
        IoDisconnectInterruptEx(&disconn);
        ext->InterruptMessageInfo = NULL;
    } else if (ext->IrqMode == WCNMON_IRQ_MODE_LINE && ext->LineInterrupt != NULL) {
        disconn.Version = CONNECT_LINE_BASED;
        disconn.ConnectionContext.InterruptObject = ext->LineInterrupt;
        IoDisconnectInterruptEx(&disconn);
        ext->LineInterrupt = NULL;
    }

    ext->InterruptConnected = FALSE;
    ext->IrqMode = WCNMON_IRQ_MODE_NONE;
    ext->MsiVectorCount = 0;

    KeFlushQueuedDpcs();
    DbgPrint("[WCNMON] interrupt disconnected\n");
}

static NTSTATUS WcnConnectInterrupt(PDEVICE_EXTENSION ext, BOOLEAN hasInterruptResource)
{
    IO_CONNECT_INTERRUPT_PARAMETERS params;
    PVOID connObj = NULL;
    NTSTATUS status;

    if (!hasInterruptResource) {
        DbgPrint("[WCNMON] WARNING: no interrupt resource in AllocatedResourcesTranslated\n");
        return STATUS_SUCCESS;
    }

    KeInitializeDpc(&ext->IrqDpc, WcnIrqDpcRoutine, ext);

    RtlZeroMemory(&params, sizeof(params));
    params.Version = CONNECT_MESSAGE_BASED;
    params.MessageBased.PhysicalDeviceObject = ext->Pdo;
    params.MessageBased.ConnectionContext.Generic = &connObj;
    params.MessageBased.MessageServiceRoutine = WcnMessageIsr;
    params.MessageBased.ServiceContext = ext;
    params.MessageBased.SpinLock = NULL;
    params.MessageBased.SynchronizeIrql = 0;
    params.MessageBased.FloatingSave = FALSE;
    params.MessageBased.FallBackServiceRoutine = WcnLineIsr;

    status = IoConnectInterruptEx(&params);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[WCNMON] WARNING: IoConnectInterruptEx failed: 0x%x (polling only)\n", status);
        return status;
    }

    ext->InterruptConnected = TRUE;
    if (params.Version == CONNECT_MESSAGE_BASED) {
        PIO_INTERRUPT_MESSAGE_INFO msgInfo = (PIO_INTERRUPT_MESSAGE_INFO)connObj;
        ext->InterruptMessageInfo = msgInfo;
        ext->IrqMode = WCNMON_IRQ_MODE_MSI;
        ext->MsiVectorCount = msgInfo->MessageCount;
        if (msgInfo->MessageCount > 0) {
            ext->MsiAddress = (ULONGLONG)msgInfo->MessageInfo[0].MessageAddress.QuadPart;
            ext->MsiData = msgInfo->MessageInfo[0].MessageData;
        }
        DbgPrint("[WCNMON] MSI connected: vectors=%lu addr=0x%I64x data=0x%x\n",
                 ext->MsiVectorCount, ext->MsiAddress, ext->MsiData);
    } else {
        ext->LineInterrupt = (PKINTERRUPT)connObj;
        ext->IrqMode = WCNMON_IRQ_MODE_LINE;
        ext->MsiVectorCount = 0;
        DbgPrint("[WCNMON] Line-based interrupt connected (MSI not granted by OS)\n");
    }

    return STATUS_SUCCESS;
}

/* ---- Register windowing & bounds-checked BAR0 access ---- */

static VOID WcnPciSelectWindowLocked(PDEVICE_EXTENSION ext, ULONG offset)
{
    ULONG window = (offset & WCN_WINDOW_VALUE_MASK) >> WCN_WINDOW_VALUE_SHIFT;
    ULONG staticWindow = ext->RegisterWindow & WCN_WINDOW_STATIC_MASK;
    ULONG newWindow = window | staticWindow;

    if (newWindow != ext->RegisterWindow) {
        WRITE_REGISTER_ULONG((PULONG)(ext->Bar0Virt + WCN_WINDOW_REG_ADDRESS),
                             WCN_WINDOW_ENABLE_BIT | newWindow);
        /* Flush posted write */
        (VOID)READ_REGISTER_ULONG((PULONG)(ext->Bar0Virt + WCN_WINDOW_REG_ADDRESS));
        ext->RegisterWindow = newWindow;
    }
}

static VOID WcnPciRestoreWindow(PDEVICE_EXTENSION ext)
{
    KIRQL oldIrql;

    oldIrql = KeAcquireSpinLockRaiseToDpc(&ext->WindowLock);
    WRITE_REGISTER_ULONG((PULONG)(ext->Bar0Virt + WCN_WINDOW_REG_ADDRESS),
                         WCN_WINDOW_ENABLE_BIT | ext->RegisterWindow);
    (VOID)READ_REGISTER_ULONG((PULONG)(ext->Bar0Virt + WCN_WINDOW_REG_ADDRESS));
    KeReleaseSpinLock(&ext->WindowLock, oldIrql);
}

static BOOLEAN WcnPciIsOffsetInMhiRegion(ULONG offset)
{
    return (offset >= WCN_PCI_MHIREGLEN_REG && offset <= WCN_PCI_MHI_REGION_END);
}

BOOLEAN WcnPciBar0RawRw(PDEVICE_EXTENSION ext, ULONG offset, BOOLEAN isWrite, PULONG value)
{
    if (!ext || !ext->Bar0Virt || !value)
        return FALSE;
    if ((offset & 3UL) != 0 || offset > ext->Bar0Length || (ext->Bar0Length - offset) < sizeof(ULONG))
        return FALSE;

    if (isWrite) {
        WRITE_REGISTER_ULONG((PULONG)(ext->Bar0Virt + offset), *value);
        *value = READ_REGISTER_ULONG((PULONG)(ext->Bar0Virt + offset));
    } else {
        *value = READ_REGISTER_ULONG((PULONG)(ext->Bar0Virt + offset));
    }
    return TRUE;
}

BOOLEAN WcnPciRead32Safe(PDEVICE_EXTENSION ext, ULONG offset, PULONG outVal)
{
    ULONG barOff;
    KIRQL oldIrql;

    if (!ext || !ext->Bar0Virt || !outVal)
        return FALSE;
    if ((offset & 3UL) != 0)
        return FALSE;

    if (offset < WCN_WINDOW_START) {
        if (offset > ext->Bar0Length || (ext->Bar0Length - offset) < sizeof(ULONG))
            return FALSE;
        *outVal = READ_REGISTER_ULONG((PULONG)(ext->Bar0Virt + offset));
        return TRUE;
    }

    if (WcnPciIsOffsetInMhiRegion(offset)) {
        barOff = (offset - WCN_PCI_MHIREGLEN_REG) & WCN_WINDOW_RANGE_MASK;
    } else {
        barOff = WCN_WINDOW_START + (offset & WCN_WINDOW_RANGE_MASK);
    }

    if (barOff > ext->Bar0Length || (ext->Bar0Length - barOff) < sizeof(ULONG))
        return FALSE;

    oldIrql = KeAcquireSpinLockRaiseToDpc(&ext->WindowLock);
    WcnPciSelectWindowLocked(ext, offset);
    *outVal = READ_REGISTER_ULONG((PULONG)(ext->Bar0Virt + barOff));
    KeReleaseSpinLock(&ext->WindowLock, oldIrql);
    return TRUE;
}

BOOLEAN WcnPciWrite32Safe(PDEVICE_EXTENSION ext, ULONG offset, ULONG value)
{
    ULONG barOff;
    KIRQL oldIrql;

    if (!ext || !ext->Bar0Virt)
        return FALSE;
    if ((offset & 3UL) != 0)
        return FALSE;

    if (offset < WCN_WINDOW_START) {
        if (offset > ext->Bar0Length || (ext->Bar0Length - offset) < sizeof(ULONG))
            return FALSE;
        WRITE_REGISTER_ULONG((PULONG)(ext->Bar0Virt + offset), value);
        return TRUE;
    }

    if (WcnPciIsOffsetInMhiRegion(offset)) {
        barOff = (offset - WCN_PCI_MHIREGLEN_REG) & WCN_WINDOW_RANGE_MASK;
    } else {
        barOff = WCN_WINDOW_START + (offset & WCN_WINDOW_RANGE_MASK);
    }

    if (barOff > ext->Bar0Length || (ext->Bar0Length - barOff) < sizeof(ULONG))
        return FALSE;

    oldIrql = KeAcquireSpinLockRaiseToDpc(&ext->WindowLock);
    WcnPciSelectWindowLocked(ext, offset);
    WRITE_REGISTER_ULONG((PULONG)(ext->Bar0Virt + barOff), value);
    KeReleaseSpinLock(&ext->WindowLock, oldIrql);
    return TRUE;
}

ULONG WcnPciRead32(PDEVICE_EXTENSION ext, ULONG offset)
{
    ULONG val = 0xFFFFFFFFUL;
    (VOID)WcnPciRead32Safe(ext, offset, &val);
    return val;
}

VOID WcnPciWrite32(PDEVICE_EXTENSION ext, ULONG offset, ULONG value)
{
    (VOID)WcnPciWrite32Safe(ext, offset, value);
}

/* ---- Software reset (explicit IOCTL / CLEANUP; ported from ath12k + qwz) ---- */

VOID WcnPciForceWake(PDEVICE_EXTENSION ext)
{
    WcnPciWrite32(ext, WCN_PCIE_SOC_WAKE_PCIE_LOCAL, 1UL);
    WcnSleepMs(5);
}

static VOID WcnPciEnableLtssm(PDEVICE_EXTENSION ext)
{
    ULONG val;
    int i;

    val = WcnPciRead32(ext, WCN_PCIE_PCIE_PARF_LTSSM);
    for (i = 0; val != WCN_PARM_LTSSM_VALUE && i < 5; i++) {
        if (val == 0xFFFFFFFFUL)
            WcnSleepMs(5);
        WcnPciWrite32(ext, WCN_PCIE_PCIE_PARF_LTSSM, WCN_PARM_LTSSM_VALUE);
        val = WcnPciRead32(ext, WCN_PCIE_PCIE_PARF_LTSSM);
    }
    DbgPrint("[WCNMON] pci ltssm 0x%x\n", val);

    val = WcnPciRead32(ext, WCN_GCC_PCIE_HOT_RST);
    val |= WCN_GCC_PCIE_HOT_RST_VAL;
    WcnPciWrite32(ext, WCN_GCC_PCIE_HOT_RST, val);
    val = WcnPciRead32(ext, WCN_GCC_PCIE_HOT_RST);
    DbgPrint("[WCNMON] pci pcie_hot_rst 0x%x\n", val);

    WcnSleepMs(5);
}

static VOID WcnMhiClearVector(PDEVICE_EXTENSION ext)
{
    WcnPciWrite32(ext, WCN_PCIE_TXVECDB, 0);
    WcnPciWrite32(ext, WCN_PCIE_TXVECSTATUS, 0);
    WcnPciWrite32(ext, WCN_PCIE_RXVECDB, 0);
    WcnPciWrite32(ext, WCN_PCIE_RXVECSTATUS, 0);
}

static VOID WcnMhiSetMhiCtrlReset(PDEVICE_EXTENSION ext)
{
    ULONG status = WcnPciRead32(ext, WCN_MHI_STATUS);
    ULONG ctrl = 0;
    ULONG i;
    BOOLEAN cleared = FALSE;

    DbgPrint("[WCNMON] MHISTATUS before reset = 0x%x\n", status);
    WcnPciWrite32(ext, WCN_MHI_CTRL, WCN_MHI_CTRL_RESET_MASK);

    for (i = 0; i < 50; i++) {
        ctrl = WcnPciRead32(ext, WCN_MHI_CTRL);
        if ((ctrl & WCN_MHI_CTRL_RESET_MASK) == 0) {
            cleared = TRUE;
            break;
        }
        WcnSleepMs(10);
    }

    if (!cleared) {
        DbgPrint("[WCNMON] WARNING: MHI_CTRL reset did not clear (ctrl=0x%x)\n", ctrl);
    }
}

static VOID WcnPciClearDbgRegisters(PDEVICE_EXTENSION ext)
{
    ULONG val;

    val = WcnPciRead32(ext, WCN_PCIE_Q6_COOKIE_ADDR);
    DbgPrint("[WCNMON] cookie: 0x%x\n", val);

    val = WcnPciRead32(ext, WCN_WLAON_WARM_SW_ENTRY);
    DbgPrint("[WCNMON] WLAON_WARM_SW_ENTRY before=0x%x\n", val);

    WcnSleepMs(10);
    WcnPciWrite32(ext, WCN_WLAON_WARM_SW_ENTRY, 0);
    WcnSleepMs(10);

    val = WcnPciRead32(ext, WCN_WLAON_WARM_SW_ENTRY);
    DbgPrint("[WCNMON] WLAON_WARM_SW_ENTRY after=0x%x\n", val);

    val = WcnPciRead32(ext, WCN_WLAON_SOC_RESET_CAUSE_REG);
    DbgPrint("[WCNMON] soc reset cause: 0x%x\n", val);
}

static VOID WcnPciSocGlobalReset(PDEVICE_EXTENSION ext)
{
    ULONG val;

    val = WcnPciRead32(ext, WCN_PCIE_SOC_GLOBAL_RESET);
    val |= WCN_PCIE_SOC_GLOBAL_RESET_V;
    WcnPciWrite32(ext, WCN_PCIE_SOC_GLOBAL_RESET, val);
    (VOID)WcnPciRead32(ext, WCN_PCIE_SOC_GLOBAL_RESET);

    WcnSleepMs(10);

    val &= ~WCN_PCIE_SOC_GLOBAL_RESET_V;
    WcnPciWrite32(ext, WCN_PCIE_SOC_GLOBAL_RESET, val);
    (VOID)WcnPciRead32(ext, WCN_PCIE_SOC_GLOBAL_RESET);

    WcnSleepMs(20);

    val = WcnPciRead32(ext, WCN_PCIE_SOC_GLOBAL_RESET);
    if (val == 0xFFFFFFFFUL) {
        DbgPrint("[WCNMON] WARNING: link down during global reset\n");
        return;
    }

    WcnPciRestoreWindow(ext);
}

VOID WcnPciSwReset(PDEVICE_EXTENSION ext, BOOLEAN powerOn)
{
    ULONG val;

    DbgPrint("[WCNMON] performing WCN7850 software reset (powerOn=%d)\n", powerOn ? 1 : 0);
    ext->RegisterWindow = 0;

    /* Ensure PCIe ASPM is OFF before waking/resetting so L1/L1ss cannot drop
     * HOT_RST / WLAON / GLOBAL_RESET writes across idle gaps between sessions. */
    WcnPciDisableAspm(ext);

    /* Always wake PCIe local domain before touching windowed/WLAON registers
     * (mirrors ath12k_pci_force_wake before reset; prevents lost writes in M1/M2/L1). */
    WcnPciForceWake(ext);

    if (powerOn) {
        WcnPciEnableLtssm(ext);
        WcnPciWrite32(ext, WCN_PCIE_PCIE_INT_ALL_CLEAR, WCN_PCIE_INT_CLEAR_ALL);

        val = WcnPciRead32(ext, WCN_WLAON_QFPROM_PWR_CTRL_REG);
        val &= ~WCN_QFPROM_PWR_CTRL_VDD4BLOW;
        WcnPciWrite32(ext, WCN_WLAON_QFPROM_PWR_CTRL_REG, val);
    }

    WcnMhiClearVector(ext);
    WcnPciClearDbgRegisters(ext);
    WcnPciSocGlobalReset(ext);
    WcnMhiSetMhiCtrlReset(ext);

    DbgPrint("[WCNMON] software reset complete\n");
}

/* ---- True M1 Smoke Test (non-destructive, proves real BAR0 access) ---- */

BOOLEAN WcnPciSmokeTest(PDEVICE_EXTENSION ext)
{
    ULONG socHwVersion;
    ULONG major, minor;
    ULONG winReg;
    ULONG expectedWin = WCN_WINDOW_ENABLE_BIT |
                        ((WCN_TCSR_SOC_HW_VERSION & WCN_WINDOW_VALUE_MASK) >> WCN_WINDOW_VALUE_SHIFT);

    DbgPrint("[WCNMON] running non-destructive M1 smoke test...\n");

    /* Direct BAR0 MHI headers (always accessible, offset < 0x100) */
    ext->MhiRegLen = WcnPciRead32(ext, WCN_MHI_REGLEN);
    ext->MhiVer = WcnPciRead32(ext, WCN_MHI_VER);
    ext->BhiOffset = WcnPciRead32(ext, WCN_MHI_BHI_OFFSET);
    ext->BhieOffset = WcnPciRead32(ext, WCN_MHI_BHIE_OFFSET);
    ext->MhiStatus = WcnPciRead32(ext, WCN_MHI_STATUS);
    ext->BhiExecEnv = 0xFFFFFFFFUL;
    if (ext->BhiOffset != 0 && ext->BhiOffset < ext->Bar0Length - 0x40) {
        ext->BhiExecEnv = WcnPciRead32(ext, ext->BhiOffset + WCN_BHI_EXECENV);
    }

    DbgPrint("[WCNMON] MHI: reglen=0x%x ver=0x%x bhi=0x%x bhie=0x%x status=0x%x ee=0x%x\n",
             ext->MhiRegLen, ext->MhiVer, ext->BhiOffset, ext->BhieOffset,
             ext->MhiStatus, ext->BhiExecEnv);

    /* Reset host window cache so WcnPciRead32 definitely writes 0x310C */
    ext->RegisterWindow = 0;

    /* Read TCSR_SOC_HW_VERSION (0x1B00000 -> window 0x36 -> writes 0x40000036 to 0x310C) */
    socHwVersion = WcnPciRead32(ext, WCN_TCSR_SOC_HW_VERSION);
    winReg = WcnPciRead32(ext, WCN_WINDOW_REG_ADDRESS);

    major = (socHwVersion & WCN_TCSR_SOC_HW_VER_MAJOR_MASK) >> 8;
    minor = (socHwVersion & WCN_TCSR_SOC_HW_VER_MINOR_MASK) >> 4;

    ext->SocHwVersion = socHwVersion;
    ext->WindowRegAfterSmoke = winReg;
    ext->WindowWriteVerified = ((winReg & 0x4000003FUL) == expectedWin) ? TRUE : FALSE;

    DbgPrint("[WCNMON] TCSR_SOC_HW_VERSION=0x%08x (major=%lu minor=%lu) winReg=0x%08x (expected=0x%08x, writable=%d)\n",
             socHwVersion, major, minor, winReg, expectedWin, ext->WindowWriteVerified);

    if (socHwVersion == 0xFFFFFFFFUL || major != 2 || !ext->WindowWriteVerified) {
        ext->SmokeTestPassed = FALSE;
        DbgPrint("[WCNMON] smoke test FAILED\n");
        return FALSE;
    }

    ext->SmokeTestPassed = TRUE;
    DbgPrint("[WCNMON] smoke test PASSED: real WCN7850 HW2.0 BAR0 confirmed\n");
    return TRUE;
}

/* ---- PnP StartDevice / StopDevice ---- */

NTSTATUS WcnPciStartDevice(PDEVICE_EXTENSION ext,
                           PCM_RESOURCE_LIST rawResources,
                           PCM_RESOURCE_LIST translatedResources)
{
    NTSTATUS status;
    BOOLEAN foundBar0 = FALSE;
    BOOLEAN hasInterrupt = FALSE;
    PHYSICAL_ADDRESS bar0Phys;
    ULONGLONG bar0Len = 0;
    ULONG i, j;
    USHORT cmd = 0;

    UNREFERENCED_PARAMETER(rawResources);

    bar0Phys.QuadPart = 0;

    if (!translatedResources || translatedResources->Count == 0) {
        DbgPrint("[WCNMON] START_DEVICE: missing AllocatedResourcesTranslated\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Extract BAR0 and interrupt presence strictly from PnP translated resources */
    for (i = 0; i < translatedResources->Count; i++) {
        PCM_PARTIAL_RESOURCE_LIST partialList =
            &translatedResources->List[i].PartialResourceList;
        for (j = 0; j < partialList->Count; j++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = &partialList->PartialDescriptors[j];
            if ((desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeMemoryLarge) &&
                !foundBar0) {
                bar0Phys = desc->u.Memory.Start;
                bar0Len = RtlCmDecodeMemIoResource(desc, NULL);
                foundBar0 = TRUE;
                DbgPrint("[WCNMON] PnP BAR0 resource: phys=0x%I64x len=0x%I64x\n",
                         bar0Phys.QuadPart, bar0Len);
            } else if (desc->Type == CmResourceTypeInterrupt) {
                hasInterrupt = TRUE;
                DbgPrint("[WCNMON] PnP Interrupt resource: flags=0x%x level=%lu vec=0x%x\n",
                         desc->Flags, desc->u.Interrupt.Level, desc->u.Interrupt.Vector);
            }
        }
    }

    if (!foundBar0 || bar0Len == 0 || bar0Len > 0x20000000ULL) {
        DbgPrint("[WCNMON] START_DEVICE: invalid/missing BAR0 resource (found=%d len=0x%I64x)\n",
                 foundBar0, bar0Len);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Map BAR0 */
    ext->Bar0Phys = bar0Phys;
    ext->Bar0Length = (ULONG)bar0Len;
    ext->Bar0Virt = (PUCHAR)MmMapIoSpaceEx(bar0Phys, (SIZE_T)bar0Len,
                                           PAGE_READWRITE | PAGE_NOCACHE);
    if (!ext->Bar0Virt) {
        DbgPrint("[WCNMON] MmMapIoSpaceEx failed: phys=0x%I64x len=0x%I64x\n",
                 bar0Phys.QuadPart, bar0Len);
        ext->Bar0Length = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    DbgPrint("[WCNMON] BAR0 mapped: phys=0x%I64x virt=%p len=0x%x\n",
             ext->Bar0Phys.QuadPart, ext->Bar0Virt, ext->Bar0Length);

    /* Ensure PCI Memory Space + Bus Master enabled (never touch BAR registers!) */
    if (NT_SUCCESS(WcnPciReadConfig(ext, 0x04, &cmd, sizeof(cmd)))) {
        USHORT newCmd = (USHORT)(cmd | 0x0006);
        if (newCmd != cmd) {
            (VOID)WcnPciWriteConfig(ext, 0x04, &newCmd, sizeof(newCmd));
            DbgPrint("[WCNMON] PCI Command updated: 0x%04x -> 0x%04x\n", cmd, newCmd);
        }
    }

    /* Connect MSI (or fallback line) interrupt before probing capabilities */
    ext->HasInterruptResource = hasInterrupt;
    status = WcnConnectInterrupt(ext, hasInterrupt);
    UNREFERENCED_PARAMETER(status); /* Non-fatal if OS gave no IRQ; polling still works */

    /* Read PCI IDs & MSI/PCIe capability offsets */
    WcnPciProbeCapabilities(ext);

    /* Keep PCIe ASPM disabled while wcnmon owns the device (restored on STOP/D3) */
    WcnPciDisableAspm(ext);

    /* Non-destructive smoke test (does NOT reset chip on driver start) */
    (VOID)WcnPciSmokeTest(ext);

    InterlockedExchange(&ext->DevicePoweredDown, 0);
    ext->DeviceStarted = TRUE;
    return STATUS_SUCCESS;
}

VOID WcnPciStopDevice(PDEVICE_EXTENSION ext)
{
    InterlockedExchange(&ext->DevicePoweredDown, 1);
    if (ext->DeviceStarted) {
        WcnPciDisableBusMaster(ext);
    }
    WcnPciRestoreAspm(ext);
    ext->DeviceStarted = FALSE;

    WcnDisconnectInterrupt(ext);

    if (ext->Bar0Virt) {
        MmUnmapIoSpace(ext->Bar0Virt, ext->Bar0Length);
        ext->Bar0Virt = NULL;
        ext->Bar0Length = 0;
        DbgPrint("[WCNMON] BAR0 unmapped\n");
    }
}

VOID WcnPciPowerDown(PDEVICE_EXTENSION ext)
{
    InterlockedExchange(&ext->DevicePoweredDown, 1);
    if (ext->DeviceStarted) {
        WcnPciDisableBusMaster(ext);
        WcnDisconnectInterrupt(ext);
        WcnPciRestoreAspm(ext);
    }
    DbgPrint("[WCNMON] PowerDown prepared (BME disabled, IRQ disconnected)\n");
}

VOID WcnPciPowerUp(PDEVICE_EXTENSION ext)
{
    if (ext->DeviceStarted) {
        WcnPciEnableBusMaster(ext);
        WcnPciDisableAspm(ext);
        if (!ext->InterruptConnected && ext->HasInterruptResource) {
            (VOID)WcnConnectInterrupt(ext, TRUE);
        }
        ext->RegisterWindow = 0;
        InterlockedExchange(&ext->DevicePoweredDown, 0);
        DbgPrint("[WCNMON] PowerUp complete (BME enabled, IRQ reconnected=%d)\n",
                 ext->InterruptConnected ? 1 : 0);
    }
}

BOOLEAN WcnDmaHasActiveSlots(PDEVICE_EXTENSION ext)
{
    ULONG i;
    BOOLEAN active = FALSE;

    ExAcquireFastMutex(&ext->DmaMutex);
    for (i = 0; i < WCNMON_MAX_DMA_SLOTS; i++) {
        if (ext->DmaSlots[i].InUse) {
            active = TRUE;
            break;
        }
    }
    ExReleaseFastMutex(&ext->DmaMutex);
    return active;
}

NTSTATUS WcnPciFlrReset(PDEVICE_EXTENSION ext, PWCNMON_FLR_RESULT outResult)
{
    NTSTATUS status;
    PIRP irp;
    PIO_STACK_LOCATION isl;
    KEVENT event;
    DEVICE_RESET_INTERFACE_STANDARD iface;
    PDEVICE_OBJECT target;
    USHORT v1Size = (USHORT)RTL_SIZEOF_THROUGH_FIELD(DEVICE_RESET_INTERFACE_STANDARD, Reserved);

    if (!ext || !outResult)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (WcnDmaHasActiveSlots(ext))
        return STATUS_DEVICE_BUSY;

    RtlZeroMemory(outResult, sizeof(*outResult));
    outResult->MhiCtrl      = 0xFFFFFFFFUL;
    outResult->MhiStatus    = 0xFFFFFFFFUL;
    outResult->BhiExecEnv   = 0xFFFFFFFFUL;
    outResult->BhiErrCode   = 0xFFFFFFFFUL;
    outResult->SocHwVersion = 0xFFFFFFFFUL;

    target = ext->LowerDeviceObject ? ext->LowerDeviceObject : ext->Pdo;
    if (!target)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(&iface, sizeof(iface));
    iface.Size = v1Size;
    iface.Version = DEVICE_RESET_INTERFACE_VERSION_1;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoAllocateIrp(target->StackSize, FALSE);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;

    isl = IoGetNextIrpStackLocation(irp);
    isl->MajorFunction = IRP_MJ_PNP;
    isl->MinorFunction = IRP_MN_QUERY_INTERFACE;
    isl->Parameters.QueryInterface.InterfaceType = (LPGUID)&GUID_DEVICE_RESET_INTERFACE_STANDARD;
    isl->Parameters.QueryInterface.Size = v1Size;
    isl->Parameters.QueryInterface.Version = DEVICE_RESET_INTERFACE_VERSION_1;
    isl->Parameters.QueryInterface.Interface = (PINTERFACE)&iface;
    isl->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;

    IoSetCompletionRoutine(irp, WcnSyncIrpComplete, &event, TRUE, TRUE, TRUE);
    status = IoCallDriver(target, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
    }
    IoFreeIrp(irp);

    if (!NT_SUCCESS(status)) {
        outResult->NtStatus = (LONG)status;
        DbgPrint("[WCNMON] FLR: GUID_DEVICE_RESET_INTERFACE_STANDARD query failed: 0x%x\n", status);
        return STATUS_SUCCESS;
    }

    outResult->SupportedResetTypes = iface.SupportedResetTypes;
    if (iface.DeviceReset &&
        (iface.SupportedResetTypes & (1UL << FunctionLevelDeviceReset))) {
        outResult->MethodUsed = 1UL;
        DbgPrint("[WCNMON] FLR: issuing OS-coordinated FunctionLevelDeviceReset (supported=0x%x)\n",
                 iface.SupportedResetTypes);

        InterlockedExchange(&ext->DevicePoweredDown, 1);
        WcnPciDisableBusMaster(ext);
        WcnDisconnectInterrupt(ext);

        status = iface.DeviceReset(iface.Context, FunctionLevelDeviceReset, 0UL, NULL);
        outResult->NtStatus = (LONG)status;
        DbgPrint("[WCNMON] FLR: DeviceReset returned 0x%x\n", status);

        WcnSleepMs(50);
        WcnPciEnableBusMaster(ext);
        if (ext->HasInterruptResource) {
            (VOID)WcnConnectInterrupt(ext, TRUE);
        }
        ext->RegisterWindow = 0;
        InterlockedExchange(&ext->DevicePoweredDown, 0);
    } else {
        outResult->NtStatus = (LONG)STATUS_NOT_SUPPORTED;
        DbgPrint("[WCNMON] FLR: FunctionLevelDeviceReset not supported (mask=0x%x)\n",
                 iface.SupportedResetTypes);
    }

    if (iface.InterfaceDereference) {
        iface.InterfaceDereference(iface.Context);
    }

    if (ext->Bar0Virt && !ext->DevicePoweredDown) {
        ULONG bhiOff = 0;
        (VOID)WcnPciSmokeTest(ext);
        outResult->MhiCtrl      = WcnPciRead32(ext, WCN_MHI_CTRL);
        outResult->MhiStatus    = WcnPciRead32(ext, WCN_MHI_STATUS);
        outResult->SocHwVersion = WcnPciRead32(ext, WCN_TCSR_SOC_HW_VERSION);
        bhiOff = WcnPciRead32(ext, WCN_MHI_BHI_OFFSET);
        if (bhiOff != 0 && bhiOff != 0xFFFFFFFFUL &&
            ext->Bar0Length > 0x40UL && bhiOff < ext->Bar0Length - 0x40UL) {
            outResult->BhiExecEnv = WcnPciRead32(ext, bhiOff + WCN_BHI_EXECENV);
            outResult->BhiErrCode = WcnPciRead32(ext, bhiOff + WCN_BHI_ERRCODE);
        }
    }

    return STATUS_SUCCESS;
}

/* ---- User-space DMA buffer pool (A2 core) ---- */

static VOID WcnDmaFreeSlotUnlocked(PWCNMON_DMA_SLOT slot)
{
    KAPC_STATE apcState;
    BOOLEAN attached = FALSE;

    if (!slot->InUse)
        return;

    if (slot->UserVa && slot->Mdl) {
        if (slot->OwnerProcess && IoGetCurrentProcess() != slot->OwnerProcess) {
            KeStackAttachProcess(slot->OwnerProcess, &apcState);
            attached = TRUE;
        }
        MmUnmapLockedPages(slot->UserVa, slot->Mdl);
        if (attached) {
            KeUnstackDetachProcess(&apcState);
        }
        slot->UserVa = NULL;
    }

    if (slot->Mdl) {
        IoFreeMdl(slot->Mdl);
        slot->Mdl = NULL;
    }

    if (slot->RawVirt) {
        MmFreeContiguousMemorySpecifyCache(slot->RawVirt, slot->AllocSize, slot->CacheType);
        slot->RawVirt = NULL;
    }

    if (slot->OwnerProcess) {
        ObDereferenceObject(slot->OwnerProcess);
        slot->OwnerProcess = NULL;
    }

    RtlZeroMemory(slot, sizeof(*slot));
}

NTSTATUS WcnDmaAlloc(PDEVICE_EXTENSION ext,
                     PFILE_OBJECT ownerFile,
                     const WCNMON_DMA_ALLOC_REQ *req,
                     PWCNMON_DMA_ALLOC_RESP resp)
{
    SIZE_T alignedSize;
    SIZE_T align;
    SIZE_T extra;
    SIZE_T allocSize;
    PHYSICAL_ADDRESS lowAddr, highAddr, boundaryAddr, rawPhys;
    ULONGLONG alignedPhysVal;
    SIZE_T pad;
    PVOID rawVirt = NULL;
    PUCHAR alignedVirt = NULL;
    PMDL mdl = NULL;
    PVOID userVa = NULL;
    PEPROCESS curProc = IoGetCurrentProcess();
    ULONG slotIdx = WCNMON_MAX_DMA_SLOTS;
    ULONG i;

    if (!req || !resp || !ownerFile)
        return STATUS_INVALID_PARAMETER;
    if (req->Size == 0 || req->Size > WCNMON_MAX_DMA_ALLOC_BYTES)
        return STATUS_INVALID_PARAMETER;

    align = req->Alignment;
    if (align == 0)
        align = PAGE_SIZE;
    if ((align & (align - 1)) != 0 || align > WCNMON_MAX_DMA_ALIGN)
        return STATUS_INVALID_PARAMETER;
    if (align < PAGE_SIZE)
        align = PAGE_SIZE;

    alignedSize = ((SIZE_T)req->Size + PAGE_SIZE - 1) & ~(SIZE_T)(PAGE_SIZE - 1);
    extra = (align > PAGE_SIZE) ? (align - PAGE_SIZE) : 0;
    allocSize = alignedSize + extra;

    lowAddr.QuadPart = 0;
    highAddr.QuadPart = (req->MaxPhysAddr != 0)
        ? (LONGLONG)req->MaxPhysAddr
        : (LONGLONG)WCNMON_DEFAULT_DMA_LIMIT;
    if ((ULONGLONG)highAddr.QuadPart > WCNMON_HW_DMA_LIMIT)
        highAddr.QuadPart = (LONGLONG)WCNMON_HW_DMA_LIMIT;
    boundaryAddr.QuadPart = 0;

    rawVirt = MmAllocateContiguousMemorySpecifyCache(allocSize,
                                                     lowAddr,
                                                     highAddr,
                                                     boundaryAddr,
                                                     MmCached);
    if (!rawVirt && (ULONGLONG)highAddr.QuadPart < WCNMON_HW_DMA_LIMIT && req->MaxPhysAddr == 0) {
        /* Fallback to 36-bit WCN7850 limit if <4GB pool is fragmented */
        highAddr.QuadPart = (LONGLONG)WCNMON_HW_DMA_LIMIT;
        rawVirt = MmAllocateContiguousMemorySpecifyCache(allocSize,
                                                         lowAddr,
                                                         highAddr,
                                                         boundaryAddr,
                                                         MmCached);
    }
    if (!rawVirt) {
        DbgPrint("[WCNMON] DMA alloc failed: size=0x%Ix align=0x%Ix limit=0x%I64x\n",
                 alignedSize, align, highAddr.QuadPart);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    rawPhys = MmGetPhysicalAddress(rawVirt);
    alignedPhysVal = ((ULONGLONG)rawPhys.QuadPart + (ULONGLONG)(align - 1)) &
                     ~((ULONGLONG)(align - 1));
    pad = (SIZE_T)(alignedPhysVal - (ULONGLONG)rawPhys.QuadPart);

    if (pad + alignedSize > allocSize ||
        (alignedPhysVal + alignedSize - 1) > (ULONGLONG)highAddr.QuadPart) {
        MmFreeContiguousMemorySpecifyCache(rawVirt, allocSize, MmCached);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    alignedVirt = (PUCHAR)rawVirt + pad;
    RtlZeroMemory(alignedVirt, alignedSize);

    mdl = IoAllocateMdl(alignedVirt, (ULONG)alignedSize, FALSE, FALSE, NULL);
    if (!mdl) {
        MmFreeContiguousMemorySpecifyCache(rawVirt, allocSize, MmCached);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MmBuildMdlForNonPagedPool(mdl);

    __try {
        userVa = MmMapLockedPagesSpecifyCache(mdl,
                                              UserMode,
                                              MmCached,
                                              NULL,
                                              FALSE,
                                              NormalPagePriority | MdlMappingNoExecute);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        userVa = NULL;
    }

    if (!userVa) {
        IoFreeMdl(mdl);
        MmFreeContiguousMemorySpecifyCache(rawVirt, allocSize, MmCached);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ExAcquireFastMutex(&ext->DmaMutex);
    for (i = 0; i < WCNMON_MAX_DMA_SLOTS; i++) {
        if (!ext->DmaSlots[i].InUse) {
            slotIdx = i;
            break;
        }
    }

    if (slotIdx == WCNMON_MAX_DMA_SLOTS) {
        ExReleaseFastMutex(&ext->DmaMutex);
        MmUnmapLockedPages(userVa, mdl);
        IoFreeMdl(mdl);
        MmFreeContiguousMemorySpecifyCache(rawVirt, allocSize, MmCached);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ext->NextDmaHandle++;
    if (ext->NextDmaHandle == 0)
        ext->NextDmaHandle = 1;

    ObReferenceObject(curProc);

    ext->DmaSlots[slotIdx].InUse = TRUE;
    ext->DmaSlots[slotIdx].HandleId = ext->NextDmaHandle;
    ext->DmaSlots[slotIdx].OwnerFileObject = ownerFile;
    ext->DmaSlots[slotIdx].OwnerProcess = curProc;
    ext->DmaSlots[slotIdx].RawVirt = rawVirt;
    ext->DmaSlots[slotIdx].AllocSize = allocSize;
    ext->DmaSlots[slotIdx].AlignedVirt = alignedVirt;
    ext->DmaSlots[slotIdx].AlignedSize = alignedSize;
    ext->DmaSlots[slotIdx].PhysAddr.QuadPart = (LONGLONG)alignedPhysVal;
    ext->DmaSlots[slotIdx].Mdl = mdl;
    ext->DmaSlots[slotIdx].UserVa = userVa;
    ext->DmaSlots[slotIdx].CacheType = MmCached;

    resp->HandleId = ext->DmaSlots[slotIdx].HandleId;
    resp->ActualSize = (ULONG)alignedSize;
    resp->PhysAddr = alignedPhysVal;
    resp->UserVa = (ULONGLONG)(ULONG_PTR)userVa;

    ExReleaseFastMutex(&ext->DmaMutex);

    DbgPrint("[WCNMON] DMA alloc id=%lu size=0x%Ix align=0x%Ix phys=0x%I64x uva=%p\n",
             resp->HandleId, alignedSize, align, alignedPhysVal, userVa);
    return STATUS_SUCCESS;
}

NTSTATUS WcnDmaFree(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile, ULONG handleId)
{
    ULONG i;
    WCNMON_DMA_SLOT localSlot;
    BOOLEAN found = FALSE;

    RtlZeroMemory(&localSlot, sizeof(localSlot));

    ExAcquireFastMutex(&ext->DmaMutex);
    for (i = 0; i < WCNMON_MAX_DMA_SLOTS; i++) {
        if (ext->DmaSlots[i].InUse &&
            ext->DmaSlots[i].HandleId == handleId &&
            ext->DmaSlots[i].OwnerFileObject == ownerFile) {
            localSlot = ext->DmaSlots[i];
            RtlZeroMemory(&ext->DmaSlots[i], sizeof(ext->DmaSlots[i]));
            found = TRUE;
            break;
        }
    }
    ExReleaseFastMutex(&ext->DmaMutex);

    if (!found)
        return STATUS_NOT_FOUND;

    WcnDmaFreeSlotUnlocked(&localSlot);
    return STATUS_SUCCESS;
}

VOID WcnDmaCleanupForFile(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile)
{
    ULONG i;
    ULONG reclaimed = 0;

    for (;;) {
        WCNMON_DMA_SLOT localSlot;
        BOOLEAN found = FALSE;

        RtlZeroMemory(&localSlot, sizeof(localSlot));

        ExAcquireFastMutex(&ext->DmaMutex);
        for (i = 0; i < WCNMON_MAX_DMA_SLOTS; i++) {
            if (ext->DmaSlots[i].InUse &&
                (ownerFile == NULL || ext->DmaSlots[i].OwnerFileObject == ownerFile)) {
                localSlot = ext->DmaSlots[i];
                RtlZeroMemory(&ext->DmaSlots[i], sizeof(ext->DmaSlots[i]));
                found = TRUE;
                break;
            }
        }
        ExReleaseFastMutex(&ext->DmaMutex);

        if (!found)
            break;

        if (reclaimed == 0) {
            /* Process exited without freeing DMA (or device stopping with leaked DMA):
             * 1. Disable PCI Bus Master and drain in-flight TLPs (20 ms).
             * 2. If called from IRP_MJ_CLEANUP while device is active, wake PCIe local
             *    domain and run the power_down SoC reset (powerOn=FALSE: do NOT poke
             *    PARF_LTSSM or GCC_PCIE_HOT_RST) BEFORE returning physical pages to MM. */
            WcnPciDisableBusMaster(ext);
            if (ownerFile != NULL && ext->DeviceStarted &&
                !ext->DevicePoweredDown && ext->Bar0Virt) {
                DbgPrint("[WCNMON] CLEANUP: leaked DMA detected, forcing power_down SoC reset to PBL before freeing pages\n");
                WcnPciForceWake(ext);
                WcnMhiSetMhiCtrlReset(ext);
                WcnPciSwReset(ext, FALSE);
            }
            KeFlushQueuedDpcs();
        }

        WcnDmaFreeSlotUnlocked(&localSlot);
        reclaimed++;
    }

    if (reclaimed > 0) {
        DbgPrint("[WCNMON] CLEANUP reclaimed %lu leaked DMA buffer(s)\n", reclaimed);
    }
}

/* ---- User-space IRQ event registration & status ---- */

NTSTATUS WcnIrqRegisterEvent(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile, ULONGLONG eventHandle)
{
    PKEVENT newEvent = NULL;
    PKEVENT oldEvent = NULL;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    if (eventHandle != 0) {
        status = ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)eventHandle,
                                           EVENT_MODIFY_STATE,
                                           *ExEventObjectType,
                                           UserMode,
                                           (PVOID *)&newEvent,
                                           NULL);
        if (!NT_SUCCESS(status))
            return status;
    }

    KeAcquireSpinLock(&ext->IrqEventLock, &oldIrql);
    oldEvent = ext->UserIrqEvent;
    ext->UserIrqEvent = newEvent;
    ext->UserIrqEventOwner = (newEvent != NULL) ? ownerFile : NULL;
    KeReleaseSpinLock(&ext->IrqEventLock, oldIrql);

    if (oldEvent != NULL) {
        ObDereferenceObject(oldEvent);
    }

    return STATUS_SUCCESS;
}

VOID WcnIrqCleanupForFile(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile)
{
    PKEVENT oldEvent = NULL;
    KIRQL oldIrql;

    KeAcquireSpinLock(&ext->IrqEventLock, &oldIrql);
    if (ext->UserIrqEvent != NULL &&
        (ownerFile == NULL || ext->UserIrqEventOwner == ownerFile)) {
        oldEvent = ext->UserIrqEvent;
        ext->UserIrqEvent = NULL;
        ext->UserIrqEventOwner = NULL;
    }
    KeReleaseSpinLock(&ext->IrqEventLock, oldIrql);

    if (oldEvent != NULL) {
        ObDereferenceObject(oldEvent);
    }
}

VOID WcnIrqGetStatus(PDEVICE_EXTENSION ext, PWCNMON_IRQ_STATUS outStatus)
{
    ULONG i;

    RtlZeroMemory(outStatus, sizeof(*outStatus));
    outStatus->PendingMask = (ULONGLONG)InterlockedExchange64(&ext->IrqPendingMask, 0);
    outStatus->IrqMode = ext->IrqMode;
    outStatus->VectorCount = ext->MsiVectorCount;
    for (i = 0; i < WCNMON_MAX_MSI_VECTORS; i++) {
        outStatus->Counts[i] = (ULONG)ext->IrqCounts[i];
    }
}
