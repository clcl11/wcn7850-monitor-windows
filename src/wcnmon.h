/* wcnmon.h - WCN7850 Windows A2 thin-kernel hardware proxy driver
 *
 * Architecture (A2 hybrid):
 *   - Kernel driver (wcnmon.sys): minimal, safe WDM hardware proxy
 *       * PnP Translated Resource BAR0 mapping (zero config-space BAR probing)
 *       * Atomic dynamic register windowing + raw BAR0 access
 *       * PCI config-space R/W (with BAR write protection)
 *       * Physically contiguous DMA allocation (<36-bit / <4GB) mapped to user mode
 *         with automatic cleanup in IRP_MJ_CLEANUP (prevents BugCheck 0x76)
 *       * MSI / INTx interrupt hook -> DPC -> user-mode KEVENT signaling
 *   - User-space controller (M2a..M4):
 *       * BHI/BHIe firmware load, MHI, QRTR/QMI, CE/HTC, WMI, HAL SRNG, dp_mon, PCAPNG
 */

#ifndef WCNMON_H
#define WCNMON_H

#include <ntifs.h>
#include <ntstrsafe.h>

#define WCNMON_DRIVER_VERSION      2
#define WCNMON_POOL_TAG            'nomW'

#define WCNMON_MAX_DMA_SLOTS       256
#define WCNMON_MAX_DMA_ALLOC_BYTES (16UL * 1024UL * 1024UL) /* 16 MB per buffer */
#define WCNMON_MAX_DMA_ALIGN       (4UL * 1024UL * 1024UL)  /* 4 MB max alignment */
#define WCNMON_DEFAULT_DMA_LIMIT   0x00000000FFFFFFFFULL    /* < 4 GB (32-bit safe) */
#define WCNMON_HW_DMA_LIMIT        0x0000000FFFFFFFFFULL    /* WCN7850 36-bit DMA */

#define WCNMON_MAX_MSI_VECTORS     32

#define WCNMON_IRQ_MODE_NONE       0
#define WCNMON_IRQ_MODE_LINE       1
#define WCNMON_IRQ_MODE_MSI        2

/* GUID_BUS_INTERFACE_STANDARD ({496b8280-6f25-11d0-beaf-08002be2092f}) and
 * GUID_DEVICE_RESET_INTERFACE_STANDARD ({649fdf26-3bc0-4813-ad24-7e0c1eda3fa3}).
 * Instantiated in wcnmon.c via initguid.h. */
extern CONST GUID GUID_BUS_INTERFACE_STANDARD;
extern CONST GUID GUID_DEVICE_RESET_INTERFACE_STANDARD;

/* ---- DMA tracking slot ---- */

typedef struct _WCNMON_DMA_SLOT {
    BOOLEAN          InUse;
    ULONG            HandleId;
    PFILE_OBJECT     OwnerFileObject;
    PEPROCESS        OwnerProcess;
    PVOID            RawVirt;       /* Base returned by MmAllocateContiguousMemorySpecifyCache */
    SIZE_T           AllocSize;     /* Raw allocation size */
    PVOID            AlignedVirt;   /* Aligned kernel VA inside RawVirt */
    SIZE_T           AlignedSize;   /* Requested size (page-rounded for MDL) */
    PHYSICAL_ADDRESS PhysAddr;      /* Physical address of AlignedVirt */
    PMDL             Mdl;
    PVOID            UserVa;        /* Mapped VA in OwnerProcess */
    MEMORY_CACHING_TYPE CacheType;
} WCNMON_DMA_SLOT, *PWCNMON_DMA_SLOT;

/* ---- Device extension ---- */

typedef struct _DEVICE_EXTENSION {
    PDEVICE_OBJECT           Fdo;
    PDEVICE_OBJECT           Pdo;
    PDEVICE_OBJECT           LowerDeviceObject;
    IO_REMOVE_LOCK           RemoveLock;

    /* PCI config-space interface */
    PBUS_INTERFACE_STANDARD  PciInterface;

    /* PCI identity & capability offsets */
    USHORT                   VendorId;
    USHORT                   DeviceId;
    USHORT                   SubsysVendorId;
    USHORT                   SubsysDeviceId;
    UCHAR                    RevisionId;
    UCHAR                    MsiCapOffset;
    UCHAR                    PcieCapOffset;
    BOOLEAN                  AspmSaved;
    USHORT                   SavedLinkCtl;

    /* BAR0 from PnP AllocatedResourcesTranslated */
    PHYSICAL_ADDRESS         Bar0Phys;
    ULONG                    Bar0Length;
    PUCHAR                   Bar0Virt;

    /* Register window state */
    ULONG                    RegisterWindow;
    KSPIN_LOCK               WindowLock;

    /* Interrupt state */
    ULONG                    IrqMode;           /* WCNMON_IRQ_MODE_* */
    ULONG                    MsiVectorCount;
    BOOLEAN                  IsMsi64;
    ULONGLONG                MsiAddress;        /* Base MSI address */
    ULONG                    MsiData;           /* Base MSI data */
    PIO_INTERRUPT_MESSAGE_INFO InterruptMessageInfo; /* Non-NULL for CONNECT_MESSAGE_BASED */
    PKINTERRUPT              LineInterrupt;     /* Non-NULL for line-based fallback */
    BOOLEAN                  InterruptConnected;
    BOOLEAN                  HasInterruptResource;
    volatile LONG            DevicePoweredDown;
    KDPC                     IrqDpc;
    KSPIN_LOCK               IrqEventLock;
    PKEVENT                  UserIrqEvent;      /* Referenced KEVENT from user mode */
    PFILE_OBJECT             UserIrqEventOwner;
    volatile LONG64          IrqPendingMask;
    volatile LONG            IrqCounts[WCNMON_MAX_MSI_VECTORS];

    /* Hardware probe / smoke test results */
    BOOLEAN                  DeviceStarted;
    BOOLEAN                  SmokeTestPassed;
    BOOLEAN                  WindowWriteVerified;
    ULONG                    SocHwVersion;
    ULONG                    WindowRegAfterSmoke;
    ULONG                    MhiRegLen;
    ULONG                    MhiVer;
    ULONG                    BhiOffset;
    ULONG                    BhieOffset;
    ULONG                    MhiStatus;
    ULONG                    BhiExecEnv;

    /* Exclusive control-device open tracking */
    volatile LONG            ControlOpenCount;
    PFILE_OBJECT             ActiveFileObject;

    /* User-space DMA buffer pool */
    FAST_MUTEX               DmaMutex;
    ULONG                    NextDmaHandle;
    WCNMON_DMA_SLOT          DmaSlots[WCNMON_MAX_DMA_SLOTS];
} DEVICE_EXTENSION, *PDEVICE_EXTENSION;

/* ---- Device names & IOCTL codes ---- */

#define WCNMON_FILE_DEVICE L"\\Device\\WcnMon"
#define WCNMON_LINK_NAME   L"\\DosDevices\\WcnMon"

#define FILE_DEVICE_WCNMON 0x8000

/* M1-compatible IOCTLs (0x800..0x803) */
#define IOCTL_WCNMON_GET_CHIP_INFO \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_READ_REG \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_WRITE_REG \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_RESET_CHIP \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* A2 thin-kernel hardware proxy IOCTLs (0x810..0x817) */
#define IOCTL_WCNMON_GET_PCI_INFO \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x810, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_READ_CFG \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x811, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_WRITE_CFG \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x812, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_DMA_ALLOC \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x813, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_DMA_FREE \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x814, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_REGISTER_IRQ_EVENT \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x815, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_GET_IRQ_STATUS \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x816, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_BAR0_RAW_RW \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x817, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WCNMON_FLR_RESET \
    CTL_CODE(FILE_DEVICE_WCNMON, 0x818, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* ---- IOCTL payload structs ---- */

/* Backwards-compatible M1 struct (24 bytes) */
typedef struct _WCNMON_CHIP_INFO {
    ULONG SocHwVersionRaw;      /* TCSR_SOC_HW_VERSION */
    ULONG SocHwMajor;           /* bits 11-8 */
    ULONG SocHwMinor;           /* bits 7-4 */
    ULONG WindowRegValue;       /* current window register content */
    ULONG Bar0Length;
    ULONG DriverVersion;        /* 2 = A2 thin-kernel proxy */
} WCNMON_CHIP_INFO, *PWCNMON_CHIP_INFO;

/* Register read/write request (windowed ath12k address space) */
typedef struct _WCNMON_REG_RW {
    ULONG Offset;
    ULONG Value;
} WCNMON_REG_RW, *PWCNMON_REG_RW;

/* Direct BAR0 read/write request (no windowing; Offset < Bar0Length) */
typedef struct _WCNMON_BAR0_RAW_RW {
    ULONG Offset;
    ULONG IsWrite;              /* 0 = read, 1 = write */
    ULONG Value;
} WCNMON_BAR0_RAW_RW, *PWCNMON_BAR0_RAW_RW;

/* Full PCI + BAR0 + MSI + MHI initial state snapshot */
typedef struct _WCNMON_PCI_INFO {
    ULONG     DriverVersion;
    ULONG     Flags;            /* bit0=SmokePassed, bit1=WindowWriteVerified, bit2=IrqConnected, bit3=IsMsi64 */
    ULONGLONG Bar0Phys;
    ULONG     Bar0Length;
    USHORT    VendorId;
    USHORT    DeviceId;
    USHORT    SubsysVendorId;
    USHORT    SubsysDeviceId;
    UCHAR     RevisionId;
    UCHAR     MsiCapOffset;
    UCHAR     PcieCapOffset;
    UCHAR     Reserved0;
    ULONG     IrqMode;          /* 0=none, 1=line, 2=MSI */
    ULONG     MsiVectorCount;
    ULONGLONG MsiAddress;
    ULONG     MsiData;
    ULONG     SocHwVersionRaw;
    ULONG     WindowRegAfterSmoke;
    ULONG     MhiRegLen;
    ULONG     MhiVer;
    ULONG     BhiOffset;
    ULONG     BhieOffset;
    ULONG     MhiStatus;
    ULONG     BhiExecEnv;
} WCNMON_PCI_INFO, *PWCNMON_PCI_INFO;

#define WCNMON_PCI_FLAG_SMOKE_PASSED       0x00000001UL
#define WCNMON_PCI_FLAG_WINDOW_WRITABLE    0x00000002UL
#define WCNMON_PCI_FLAG_IRQ_CONNECTED      0x00000004UL
#define WCNMON_PCI_FLAG_MSI_64BIT          0x00000008UL

/* PCI config space R/W (1, 2, or 4 bytes) */
typedef struct _WCNMON_CFG_RW {
    ULONG Offset;               /* 0..0xFFC */
    ULONG Length;               /* 1, 2, or 4 */
    ULONG Value;                /* write value / read result */
} WCNMON_CFG_RW, *PWCNMON_CFG_RW;

/* User-space DMA allocation request / response */
typedef struct _WCNMON_DMA_ALLOC_REQ {
    ULONG     Size;             /* bytes (1..16MB) */
    ULONG     Alignment;        /* 0 or power-of-two (<=4MB); default PAGE_SIZE */
    ULONGLONG MaxPhysAddr;      /* 0 -> <4GB; max 36-bit (0xFFFFFFFFFULL) */
    ULONG     Flags;            /* reserved (0) */
} WCNMON_DMA_ALLOC_REQ, *PWCNMON_DMA_ALLOC_REQ;

typedef struct _WCNMON_DMA_ALLOC_RESP {
    ULONG     HandleId;
    ULONG     ActualSize;
    ULONGLONG PhysAddr;
    ULONGLONG UserVa;
} WCNMON_DMA_ALLOC_RESP, *PWCNMON_DMA_ALLOC_RESP;

typedef struct _WCNMON_DMA_FREE_REQ {
    ULONG     HandleId;
} WCNMON_DMA_FREE_REQ, *PWCNMON_DMA_FREE_REQ;

/* Interrupt event registration (pass Win32 HANDLE cast to ULONGLONG; 0 = unregister) */
typedef struct _WCNMON_IRQ_EVENT_REQ {
    ULONGLONG EventHandle;
} WCNMON_IRQ_EVENT_REQ, *PWCNMON_IRQ_EVENT_REQ;

/* Interrupt status & counters */
typedef struct _WCNMON_IRQ_STATUS {
    ULONGLONG PendingMask;      /* Atomically read & cleared bitmask of fired MSI vectors */
    ULONG     IrqMode;
    ULONG     VectorCount;
    ULONG     Counts[WCNMON_MAX_MSI_VECTORS];
} WCNMON_IRQ_STATUS, *PWCNMON_IRQ_STATUS;

/* Result of explicit PCIe Function Level Reset (IOCTL_WCNMON_FLR_RESET) */
typedef struct _WCNMON_FLR_RESULT {
    ULONG SupportedResetTypes;
    ULONG MethodUsed;
    LONG  NtStatus;
    ULONG MhiCtrl;
    ULONG MhiStatus;
    ULONG BhiExecEnv;
    ULONG BhiErrCode;
    ULONG SocHwVersion;
} WCNMON_FLR_RESULT, *PWCNMON_FLR_RESULT;

/* ---- Function prototypes ---- */

/* wcn_pci.c */
NTSTATUS WcnPciQueryBusInterface(PDEVICE_EXTENSION ext);
VOID     WcnPciReleaseBusInterface(PDEVICE_EXTENSION ext);
NTSTATUS WcnPciReadConfig(PDEVICE_EXTENSION ext, ULONG offset, PVOID buffer, ULONG length);
NTSTATUS WcnPciWriteConfig(PDEVICE_EXTENSION ext, ULONG offset, PVOID buffer, ULONG length);
NTSTATUS WcnPciStartDevice(PDEVICE_EXTENSION ext,
                           PCM_RESOURCE_LIST rawResources,
                           PCM_RESOURCE_LIST translatedResources);
VOID     WcnPciStopDevice(PDEVICE_EXTENSION ext);
BOOLEAN  WcnPciRead32Safe(PDEVICE_EXTENSION ext, ULONG offset, PULONG outVal);
BOOLEAN  WcnPciWrite32Safe(PDEVICE_EXTENSION ext, ULONG offset, ULONG value);
BOOLEAN  WcnPciBar0RawRw(PDEVICE_EXTENSION ext, ULONG offset, BOOLEAN isWrite, PULONG value);
ULONG    WcnPciRead32(PDEVICE_EXTENSION ext, ULONG offset);
VOID     WcnPciWrite32(PDEVICE_EXTENSION ext, ULONG offset, ULONG value);
VOID     WcnPciForceWake(PDEVICE_EXTENSION ext);
VOID     WcnPciSwReset(PDEVICE_EXTENSION ext, BOOLEAN powerOn);
BOOLEAN  WcnPciSmokeTest(PDEVICE_EXTENSION ext);
VOID     WcnPciEnableBusMaster(PDEVICE_EXTENSION ext);
VOID     WcnPciDisableBusMaster(PDEVICE_EXTENSION ext);
VOID     WcnPciPowerDown(PDEVICE_EXTENSION ext);
VOID     WcnPciPowerUp(PDEVICE_EXTENSION ext);
NTSTATUS WcnPciFlrReset(PDEVICE_EXTENSION ext, PWCNMON_FLR_RESULT outResult);
BOOLEAN  WcnDmaHasActiveSlots(PDEVICE_EXTENSION ext);

/* DMA & IRQ helpers in wcn_pci.c */
NTSTATUS WcnDmaAlloc(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile,
                     const WCNMON_DMA_ALLOC_REQ *req, PWCNMON_DMA_ALLOC_RESP resp);
NTSTATUS WcnDmaFree(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile, ULONG handleId);
VOID     WcnDmaCleanupForFile(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile);
NTSTATUS WcnIrqRegisterEvent(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile, ULONGLONG eventHandle);
VOID     WcnIrqCleanupForFile(PDEVICE_EXTENSION ext, PFILE_OBJECT ownerFile);
VOID     WcnIrqGetStatus(PDEVICE_EXTENSION ext, PWCNMON_IRQ_STATUS outStatus);

/* wcnmon.c */
VOID WcnCompleteIrp(PIRP Irp, NTSTATUS Status, ULONG_PTR Information);

DRIVER_INITIALIZE DriverEntry;
DRIVER_ADD_DEVICE WcnAddDevice;
DRIVER_UNLOAD     WcnUnload;

#endif /* WCNMON_H */
