/* wcnmon_ioctl.h - User-mode IOCTL interface matching src/wcnmon.h (v2 A2 proxy) */

#ifndef WCNMON_IOCTL_H
#define WCNMON_IOCTL_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>

#define WCNMON_DRIVER_VERSION      2
#define WCNMON_MAX_MSI_VECTORS     32

#define WCNMON_IRQ_MODE_NONE       0
#define WCNMON_IRQ_MODE_LINE       1
#define WCNMON_IRQ_MODE_MSI        2

#define FILE_DEVICE_WCNMON         0x8000UL

#define IOCTL_WCNMON_GET_CHIP_INFO \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_READ_REG \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_WRITE_REG \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_RESET_CHIP \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS))

#define IOCTL_WCNMON_GET_PCI_INFO \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x810, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_READ_CFG \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x811, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_WRITE_CFG \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x812, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_DMA_ALLOC \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x813, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_DMA_FREE \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x814, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_REGISTER_IRQ_EVENT \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x815, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_GET_IRQ_STATUS \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x816, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_BAR0_RAW_RW \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x817, METHOD_BUFFERED, FILE_ANY_ACCESS))
#define IOCTL_WCNMON_FLR_RESET \
    ((DWORD)CTL_CODE(FILE_DEVICE_WCNMON, 0x818, METHOD_BUFFERED, FILE_ANY_ACCESS))

#define WCNMON_PCI_FLAG_SMOKE_PASSED       0x00000001UL
#define WCNMON_PCI_FLAG_WINDOW_WRITABLE    0x00000002UL
#define WCNMON_PCI_FLAG_IRQ_CONNECTED      0x00000004UL
#define WCNMON_PCI_FLAG_MSI_64BIT          0x00000008UL

typedef struct _WCNMON_CHIP_INFO {
    ULONG SocHwVersionRaw;
    ULONG SocHwMajor;
    ULONG SocHwMinor;
    ULONG WindowRegValue;
    ULONG Bar0Length;
    ULONG DriverVersion;
} WCNMON_CHIP_INFO;

typedef struct _WCNMON_REG_RW {
    ULONG Offset;
    ULONG Value;
} WCNMON_REG_RW;

typedef struct _WCNMON_BAR0_RAW_RW {
    ULONG Offset;
    ULONG IsWrite;
    ULONG Value;
} WCNMON_BAR0_RAW_RW;

typedef struct _WCNMON_PCI_INFO {
    ULONG     DriverVersion;
    ULONG     Flags;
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
    ULONG     IrqMode;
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
} WCNMON_PCI_INFO;

typedef struct _WCNMON_CFG_RW {
    ULONG Offset;
    ULONG Length;
    ULONG Value;
} WCNMON_CFG_RW;

typedef struct _WCNMON_DMA_ALLOC_REQ {
    ULONG     Size;
    ULONG     Alignment;
    ULONGLONG MaxPhysAddr;
    ULONG     Flags;
} WCNMON_DMA_ALLOC_REQ;

typedef struct _WCNMON_DMA_ALLOC_RESP {
    ULONG     HandleId;
    ULONG     ActualSize;
    ULONGLONG PhysAddr;
    ULONGLONG UserVa;
} WCNMON_DMA_ALLOC_RESP;

typedef struct _WCNMON_DMA_FREE_REQ {
    ULONG     HandleId;
} WCNMON_DMA_FREE_REQ;

typedef struct _WCNMON_IRQ_EVENT_REQ {
    ULONGLONG EventHandle;
} WCNMON_IRQ_EVENT_REQ;

typedef struct _WCNMON_IRQ_STATUS {
    ULONGLONG PendingMask;
    ULONG     IrqMode;
    ULONG     VectorCount;
    ULONG     Counts[WCNMON_MAX_MSI_VECTORS];
} WCNMON_IRQ_STATUS;

/* Result of explicit PCIe Function Level Reset (IOCTL_WCNMON_FLR_RESET) */
typedef struct _WCNMON_FLR_RESULT {
    ULONG SupportedResetTypes;  /* Bitmask from DEVICE_RESET_INTERFACE_STANDARD */
    ULONG MethodUsed;           /* 0=none, 1=FunctionLevelDeviceReset */
    LONG  NtStatus;             /* NTSTATUS returned by reset call */
    ULONG MhiCtrl;              /* Live post-FLR MHI_CTRL */
    ULONG MhiStatus;            /* Live post-FLR MHI_STATUS */
    ULONG BhiExecEnv;           /* Live post-FLR BHI_EXECENV */
    ULONG BhiErrCode;           /* Live post-FLR BHI_ERRCODE */
    ULONG SocHwVersion;         /* Live post-FLR TCSR_SOC_HW_VERSION */
} WCNMON_FLR_RESULT;

#endif /* WCNMON_IOCTL_H */
