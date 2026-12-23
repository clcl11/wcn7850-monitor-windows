/* wcn_regs.h - WCN7850 PCI / MHI / Reset register definitions
 *
 * Cross-checked against:
 *   - Linux 6.16+ drivers/net/wireless/ath/ath12k/{pci.h,pci.c,wifi7/pci.c,wifi7/hal_wcn7850.c}
 *   - OpenBSD sys/dev/pci/if_qwz_pci.c
 */

#ifndef WCN_REGS_H
#define WCN_REGS_H

/* ---- BAR0 register windowing (ath12k/pci.c, WCN7850: static_window_map=false) ---- */
#define WCN_WINDOW_ENABLE_BIT          0x40000000UL
#define WCN_WINDOW_VALUE_MASK          0x01F80000UL /* GENMASK(24, 19) -> 6 bits (0..0x3F) */
#define WCN_WINDOW_VALUE_SHIFT         19
#define WCN_WINDOW_START               0x00080000UL /* 512 KB */
#define WCN_WINDOW_RANGE_MASK          0x0007FFFFUL /* GENMASK(18, 0) */
#define WCN_WINDOW_STATIC_MASK         0xFFFFFFC0UL /* GENMASK(31, 6) */

#define WCN_ACCESS_ALWAYS_OFF          0x00000FE0UL /* BAR0 + 4K - 32 */
#define WCN_WINDOW_REG_ADDRESS         0x0000310CUL /* WCN7850 window selector */

/* Register region bases */
#define WCN_UMAC_BASE                  0x00A00000UL /* HAL_SEQ_WCSS_UMAC_OFFSET */
#define WCN_CE_REG_BASE                0x01B80000UL /* HAL_CE_WFSS_CE_REG_BASE */

/* MHI register region mapped via special BAR0 offset rule */
#define WCN_PCI_MHIREGLEN_REG          0x01E0E100UL
#define WCN_PCI_MHI_REGION_END         0x01E0EFFCUL

/* Direct BAR0 MHI registers (offset < WCN_WINDOW_START, BAR0 + offset) */
#define WCN_MHI_REGLEN                 0x00000000UL
#define WCN_MHI_VER                    0x00000008UL
#define WCN_MHI_CFG                    0x00000010UL
#define WCN_MHI_CHDBOFF                0x00000018UL
#define WCN_MHI_ERDBOFF                0x00000020UL
#define WCN_MHI_BHI_OFFSET             0x00000028UL
#define WCN_MHI_BHIE_OFFSET            0x0000002CUL
#define WCN_MHI_CTRL                   0x00000038UL
#define   WCN_MHI_CTRL_RESET_MASK      0x00000002UL
#define WCN_MHI_STATUS                 0x00000048UL
#define   WCN_MHI_STATUS_SYSERR_MASK   0x00000004UL

/* BHI register offsets relative to *(BAR0 + WCN_MHI_BHI_OFFSET) */
#define WCN_BHI_INTVEC                 0x00000020UL
#define WCN_BHI_EXECENV                0x00000028UL
#define WCN_BHI_STATUS                 0x0000002CUL
#define WCN_BHI_ERRCODE                0x00000030UL

/* Direct BAR0 BHIe vector registers cleared during reset (ath12k/mhi.c) */
#define WCN_PCIE_TXVECDB               0x00000360UL
#define WCN_PCIE_TXVECSTATUS           0x00000368UL
#define WCN_PCIE_RXVECDB               0x00000394UL
#define WCN_PCIE_RXVECSTATUS           0x0000039CUL

/* ---- SoC / PCIe registers ---- */
#define WCN_TCSR_SOC_HW_VERSION        0x01B00000UL /* wifi7/pci.c */
#define WCN_TCSR_SOC_HW_VER_MAJOR_MASK 0x00000F00UL /* GENMASK(11, 8) */
#define WCN_TCSR_SOC_HW_VER_MINOR_MASK 0x000000F0UL /* GENMASK(7, 4) */

#define WCN_PCIE_SOC_WAKE_PCIE_LOCAL   0x00003004UL
#define WCN_PCIE_SOC_GLOBAL_RESET      0x00003008UL
#define WCN_PCIE_SOC_GLOBAL_RESET_V    0x00000001UL
#define WCN_PCIE_SCRATCH_0_SOC_PCIE    0x00004040UL

#define WCN_WLAON_QFPROM_PWR_CTRL_REG  0x01F8031CUL
#define WCN_QFPROM_PWR_CTRL_VDD4BLOW   0x00000004UL
#define WCN_PCIE_Q6_COOKIE_ADDR        0x01F80500UL
#define WCN_WLAON_WARM_SW_ENTRY        0x01F80504UL
#define WCN_WLAON_SOC_RESET_CAUSE_REG  0x01F8060CUL

#define WCN_PCIE_PCIE_PARF_LTSSM       0x01E081B0UL
#define WCN_PARM_LTSSM_VALUE           0x00000111UL
#define WCN_PCIE_PCIE_INT_ALL_CLEAR    0x01E08228UL
#define WCN_PCIE_INT_CLEAR_ALL         0xFFFFFFFFUL

/* WCN7850 specific GCC PCIE hot reset (Linux wifi7/hal_wcn7850.c) */
#define WCN_GCC_PCIE_HOT_RST           0x01E40304UL
#define WCN_GCC_PCIE_HOT_RST_VAL       0x00000010UL

/* ---- PCI IDs & capability IDs ---- */
#define WCN_VEN_ID_QUALCOMM            0x17CB
#define WCN_DEV_ID_WCN7850             0x1107
#define WCN_DEV_ID_QCN9274             0x1109
#define WCN_DEV_ID_QCC2072             0x1112

#define WCN_PCI_CAP_ID_MSI             0x05
#define WCN_PCI_CAP_ID_PCIE            0x10

#endif /* WCN_REGS_H */
