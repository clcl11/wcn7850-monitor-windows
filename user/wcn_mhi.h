/* wcn_mhi.h - Reusable user-mode WCN7850 MHI / BHI / BHIe / IPCR transport
 *             running over \\.\WcnMon (A2 thin-kernel hardware proxy).
 * Hardware references: Linux ath12k and OpenBSD qwz (see README.md).
 */

#ifndef WCN_MHI_H
#define WCN_MHI_H

#include "wcnmon_ioctl.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---- WCN7850 register constants ---- */

#define WCN_UMAC_BASE                  0x00A00000UL
#define WCN_TCSR_SOC_HW_VERSION        0x01B00000UL
#define WCN_PCIE_SOC_WAKE_PCIE_LOCAL   0x00003004UL
#define WCN_PCIE_SOC_GLOBAL_RESET      0x00003008UL
#define WCN_PCIE_SOC_GLOBAL_RESET_V    0x00000001UL
#define WCN_PCIE_Q6_COOKIE_ADDR        0x01F80500UL
#define WCN_WLAON_WARM_SW_ENTRY        0x01F80504UL
#define WCN_WLAON_SOC_RESET_CAUSE_REG  0x01F8060CUL

#define WCN_PCIE_TXVECDB               0x00000360UL
#define WCN_PCIE_TXVECSTATUS           0x00000368UL
#define WCN_PCIE_RXVECDB               0x00000394UL
#define WCN_PCIE_RXVECSTATUS           0x0000039CUL

/* Direct BAR0 MHI registers */
#define MHI_REGLEN                     0x0000UL
#define MHI_VER                        0x0008UL
#define MHI_CFG                        0x0010UL
#define   MHI_CFG_NHWER_MASK           0xFF000000UL
#define   MHI_CFG_NER_MASK             0x00FF0000UL
#define   MHI_CFG_NER_SHFT             16
#define MHI_CHDBOFF                    0x0018UL
#define MHI_ERDBOFF                    0x0020UL
#define MHI_BHI_OFFSET                 0x0028UL
#define MHI_BHIE_OFFSET                0x002CUL
#define MHI_CTRL                       0x0038UL
#define   MHI_CTRL_READY_MASK          0x00000001UL
#define   MHI_CTRL_RESET_MASK          0x00000002UL
#define   MHI_CTRL_MHISTATE_MASK       0x0000FF00UL
#define   MHI_CTRL_MHISTATE_SHFT       8
#define MHI_STATUS                     0x0048UL
#define   MHI_STATUS_READY_MASK        0x00000001UL
#define   MHI_STATUS_SYSERR_MASK       0x00000004UL
#define   MHI_STATUS_MHISTATE_MASK     0x0000FF00UL
#define   MHI_STATUS_MHISTATE_SHFT     8
#define MHI_CCABAP_LOWER               0x0058UL
#define MHI_CCABAP_HIGHER              0x005CUL
#define MHI_ECABAP_LOWER               0x0060UL
#define MHI_ECABAP_HIGHER              0x0064UL
#define MHI_CRCBAP_LOWER               0x0068UL
#define MHI_CRCBAP_HIGHER              0x006CUL
#define MHI_CRDB_LOWER                 0x0070UL
#define MHI_CRDB_HIGHER                0x0074UL
#define MHI_CTRLBASE_LOWER             0x0080UL
#define MHI_CTRLBASE_HIGHER            0x0084UL
#define MHI_CTRLLIMIT_LOWER            0x0088UL
#define MHI_CTRLLIMIT_HIGHER           0x008CUL
#define MHI_DATABASE_LOWER             0x0098UL
#define MHI_DATABASE_HIGHER            0x009CUL
#define MHI_DATALIMIT_LOWER            0x00A0UL
#define MHI_DATALIMIT_HIGHER           0x00A4UL

/* BHI register offsets (relative to MHI_BHI_OFFSET) */
#define BHI_EXECENV                    0x28UL
#define BHI_STATUS                     0x2CUL
#define BHI_ERRCODE                    0x30UL
#define BHI_ERRDBG1                    0x34UL
#define BHI_ERRDBG2                    0x38UL
#define BHI_ERRDBG3                    0x3CUL

#define MHI_DEV_WAKE_DB                127U

#define MHI_STATE_RESET                0x0U
#define MHI_STATE_READY                0x1U
#define MHI_STATE_M0                   0x2U
#define MHI_STATE_M1                   0x3U
#define MHI_STATE_M2                   0x4U
#define MHI_STATE_M3                   0x5U
#define MHI_STATE_M3_FAST              0x6U
#define MHI_STATE_BHI                  0x7U
#define MHI_STATE_SYS_ERR              0xFFU

#define MHI_EE_PBL                     0x0U
#define MHI_EE_SBL                     0x1U
#define MHI_EE_AMSS                    0x2U
#define MHI_EE_RDDM                    0x3U
#define MHI_EE_WFW                     0x4U
#define MHI_EE_PTHRU                   0x5U
#define MHI_EE_EDL                     0x6U
#define MHI_EE_FP                      0x7U

/* WCN7850 MHI sizing */
#define WCN7850_MAX_CHANNELS           128U
#define WCN7850_NUM_EVENT_RINGS        2U
#define WCN7850_ER0_ELEMENTS           32U
#define WCN7850_ER1_ELEMENTS           256U
#define WCN7850_CMD_ELEMENTS           128U
#define WCN7850_XFER_ELEMENTS          64U
#define WCN7850_IPCR_BUF_SIZE          8192U
#define WCN7850_SBL_SIZE               (512U * 1024U)
#define WCN7850_BHIE_CHUNK_SIZE        (512U * 1024U)
#define WCN7850_RDDM_SIZE              0x780000U
#define WCN7850_MAX_BHIE_SEGS          32U

/* Hardware-shared MHI structs (4-byte packed = 44 bytes) */
#pragma pack(push, 4)
typedef struct _mhi_event_ctxt {
    uint32_t intmod;
    uint32_t ertype;
    uint32_t msivec;
    uint64_t rbase;
    uint64_t rlen;
    uint64_t rp;
    uint64_t wp;
} mhi_event_ctxt_t;

typedef struct _mhi_chan_ctxt {
    uint32_t chcfg;
    uint32_t chtype;
    uint32_t erindex;
    uint64_t rbase;
    uint64_t rlen;
    uint64_t rp;
    uint64_t wp;
} mhi_chan_ctxt_t;

typedef struct _mhi_cmd_ctxt {
    uint32_t reserved0;
    uint32_t reserved1;
    uint32_t reserved2;
    uint64_t rbase;
    uint64_t rlen;
    uint64_t rp;
    uint64_t wp;
} mhi_cmd_ctxt_t;
#pragma pack(pop)

typedef struct _mhi_ring_element {
    uint64_t ptr;
    uint32_t dword[2];
} mhi_ring_element_t;

typedef struct _bhi_vec_entry {
    uint64_t dma_addr;
    uint64_t size;
} bhi_vec_entry_t;

C_ASSERT(sizeof(mhi_event_ctxt_t) == 44);
C_ASSERT(sizeof(mhi_chan_ctxt_t) == 44);
C_ASSERT(sizeof(mhi_cmd_ctxt_t) == 44);
C_ASSERT(sizeof(mhi_ring_element_t) == 16);
C_ASSERT(sizeof(bhi_vec_entry_t) == 16);

typedef struct _wcn_dma_buf {
    ULONG    handle_id;
    uint32_t size;
    uint64_t phys;
    void    *va;
} wcn_dma_buf_t;

typedef struct _wcn_event_ring {
    wcn_dma_buf_t dma;
    uint32_t  num_elements;
    uint32_t  msivec;
    uint32_t  intmod_ms;
    uint32_t  db_addr;
    uint64_t  rp;
    uint64_t  wp;
    volatile mhi_event_ctxt_t *ctxt;
} wcn_event_ring_t;

typedef struct _wcn_cmd_ring {
    wcn_dma_buf_t dma;
    uint32_t  num_elements;
    uint64_t  rp;
    uint64_t  wp;
    volatile mhi_cmd_ctxt_t *ctxt;
} wcn_cmd_ring_t;

typedef struct _wcn_xfer_ring {
    wcn_dma_buf_t dma;
    wcn_dma_buf_t data_pool; /* 64 x 8192 B contiguous pool */
    uint32_t  chan_id;
    uint32_t  direction;
    uint32_t  er_index;
    uint32_t  num_elements;
    uint32_t  db_addr;
    uint64_t  rp;
    uint64_t  wp;
    uint32_t  queued;
    bool      started;
    volatile mhi_chan_ctxt_t *ctxt;
} wcn_xfer_ring_t;

typedef void (*wcn_ipcr_rx_cb_t)(void *user_ctx, const uint8_t *data, uint32_t len);

typedef struct _wcn_mhi_ctx {
    HANDLE          dev;
    HANDLE          irq_event;
    WCNMON_PCI_INFO pci;
    uint64_t        t0_ms;

    uint32_t        bhi_off;
    uint32_t        bhie_off;
    uint32_t        chdboff;
    uint32_t        erdboff;
    uint32_t        wake_db;
    bool            mmio_initialized;
    bool            m0_announced;

    uint32_t        ee;
    uint32_t        mhi_state;
    uint32_t        ev_ee;
    uint32_t        ev_mhi_state;
    bool            fatal_error;
    bool            chip_wedged;
    uint32_t        last_bhi_errcode;

    bool            cmd_done;
    uint32_t        cmd_done_chan;
    uint32_t        cmd_done_code;

    ULONG           irq_counts[WCNMON_MAX_MSI_VECTORS];
    uint64_t        irq_total_fired;

    wcn_dma_buf_t   chan_ctxt_dma;
    wcn_dma_buf_t   event_ctxt_dma;
    wcn_dma_buf_t   cmd_ctxt_dma;
    wcn_event_ring_t er[WCN7850_NUM_EVENT_RINGS];
    wcn_cmd_ring_t  cr;
    wcn_xfer_ring_t xr[2]; /* 0 = ch20 outbound (TX), 1 = ch21 inbound (RX) */

    wcn_dma_buf_t   amss_segs[WCN7850_MAX_BHIE_SEGS];
    uint32_t        amss_nseg;
    wcn_dma_buf_t   amss_vec;

    wcn_dma_buf_t   rddm_segs[WCN7850_MAX_BHIE_SEGS];
    uint32_t        rddm_nseg;
    wcn_dma_buf_t   rddm_vec;

    bool            aspm_saved;
    uint16_t        saved_lctl;

    wcn_ipcr_rx_cb_t rx_cb;
    void            *rx_cb_ctx;
    uint64_t         ipcr_rx_pkts;
    uint64_t         ipcr_tx_pkts;
} wcn_mhi_ctx_t;

/* ---- Public API ---- */

uint64_t    wcn_now_ms(void);
uint64_t    wcn_elapsed_ms(const wcn_mhi_ctx_t *c);
const char *wcn_ee_name(uint32_t ee);
const char *wcn_mhi_state_name(uint32_t st);
uint8_t    *wcn_read_file(const char *path, size_t *out_len);

bool     wcn_reg_read32(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t *val);
uint32_t wcn_r32(wcn_mhi_ctx_t *c, uint32_t offset);
bool     wcn_w32(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t val);
bool     wcn_cfg_read(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t len, uint32_t *val);
bool     wcn_cfg_write(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t len, uint32_t val);

bool     wcn_dma_alloc(wcn_mhi_ctx_t *c, uint32_t size, uint32_t align,
                       uint64_t max_phys, wcn_dma_buf_t *out);
void     wcn_dma_free(wcn_mhi_ctx_t *c, wcn_dma_buf_t *buf);
uint64_t wcn_poll_irqs(wcn_mhi_ctx_t *c, bool verbose);

bool     wcn_mhi_open(wcn_mhi_ctx_t *c);
bool     wcn_mhi_boot_amss(wcn_mhi_ctx_t *c, const char *amss_path,
                           bool skip_init_reset, bool do_rddm);
bool     wcn_mhi_start_ipcr(wcn_mhi_ctx_t *c, wcn_ipcr_rx_cb_t rx_cb, void *rx_ctx);
bool     wcn_mhi_ipcr_send(wcn_mhi_ctx_t *c, const uint8_t *data, uint32_t len);
void     wcn_mhi_poll(wcn_mhi_ctx_t *c, uint32_t wait_ms, bool verbose_irq);
void     wcn_mhi_wake(wcn_mhi_ctx_t *c);
void     wcn_mhi_release(wcn_mhi_ctx_t *c);
void     wcn_mhi_power_down(wcn_mhi_ctx_t *c);
void     wcn_mhi_dump_fault_regs(wcn_mhi_ctx_t *c);
void     wcn_mhi_close(wcn_mhi_ctx_t *c);

#endif /* WCN_MHI_H */
