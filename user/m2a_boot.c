/* m2a_boot.c - WCN7850 M2a user-mode MHI / BHI / BHIe firmware booter
 *
 * Ported from OpenBSD sys/dev/pci/if_qwz_pci.c + Linux drivers/bus/mhi/host
 * running over the A2 thin-kernel hardware proxy driver (\\.\WcnMon).
 *
 * Milestone M2a goals:
 *   1. Clean hardware power-up & MHI context/ring setup (chan/event/cmd rings)
 *   2. BHI upload of first 512 KB (SBL) -> READY -> MMIO init -> M0 + SBL EE
 *   3. BHIe scatter-gather upload of full amss.bin -> AMSS (MISSION_MODE) EE
 *   4. Verify real MSI interrupts and (optionally) MHI IPCR ch 20/21 start/stop
 *   5. Clean M0 -> M3 -> MHI reset -> SoC global reset power-down before exit
 *      so returning to stock qcwlan64.sys works without reboot/Code 31.
 */

#include "wcnmon_ioctl.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <intrin.h>

/* ---- WCN7850 / MHI / BHI / BHIe register definitions ---- */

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

#define MHI_DEV_WAKE_DB                127U

/* MHI states */
#define MHI_STATE_RESET                0x0U
#define MHI_STATE_READY                0x1U
#define MHI_STATE_M0                   0x2U
#define MHI_STATE_M1                   0x3U
#define MHI_STATE_M2                   0x4U
#define MHI_STATE_M3                   0x5U
#define MHI_STATE_M3_FAST              0x6U
#define MHI_STATE_BHI                  0x7U
#define MHI_STATE_SYS_ERR              0xFFU

/* MHI Execution Environments */
#define MHI_EE_PBL                     0x0U
#define MHI_EE_SBL                     0x1U
#define MHI_EE_AMSS                    0x2U
#define MHI_EE_RDDM                    0x3U
#define MHI_EE_WFW                     0x4U
#define MHI_EE_PTHRU                   0x5U
#define MHI_EE_EDL                     0x6U
#define MHI_EE_FP                      0x7U

/* BHI register offsets (relative to bhi_off) */
#define BHI_IMGADDR_LOW                0x08UL
#define BHI_IMGADDR_HIGH               0x0CUL
#define BHI_IMGSIZE                    0x10UL
#define BHI_IMGTXDB                    0x18UL
#define BHI_INTVEC                     0x20UL
#define BHI_EXECENV                    0x28UL
#define BHI_STATUS                     0x2CUL
#define BHI_ERRCODE                    0x30UL
#define BHI_ERRDBG1                    0x34UL
#define BHI_ERRDBG2                    0x38UL
#define BHI_ERRDBG3                    0x3CUL
#define BHI_SERIALNU                   0x40UL

#define BHI_TXDB_SEQNUM_MASK           0x3FFFFFFFUL
#define BHI_STATUS_MASK                0xC0000000UL
#define BHI_STATUS_SHFT                30
#define BHI_STATUS_RESET               0x0U
#define BHI_STATUS_SUCCESS             0x2U
#define BHI_STATUS_ERROR               0x3U

/* BHIe register offsets (relative to bhie_off) */
#define BHIE_MSMSOCID                  0x00UL
#define BHIE_TXVECADDR_LOW             0x2CUL
#define BHIE_TXVECADDR_HIGH            0x30UL
#define BHIE_TXVECSIZE                 0x34UL
#define BHIE_TXVECDB                   0x3CUL
#define BHIE_TXVECSTATUS               0x44UL
#define BHIE_RXVECADDR_LOW             0x60UL
#define BHIE_RXVECADDR_HIGH            0x64UL
#define BHIE_RXVECSIZE                 0x68UL
#define BHIE_RXVECDB                   0x70UL
#define BHIE_RXVECSTATUS               0x78UL

#define BHIE_SEQNUM_MASK               0x3FFFFFFFUL
#define BHIE_STATUS_MASK               0xC0000000UL
#define BHIE_STATUS_SHFT               30
#define BHIE_STATUS_RESET              0x0U
#define BHIE_STATUS_XFER_COMPL         0x2U
#define BHIE_STATUS_ERROR              0x3U

/* MHI context / ring constants (WCN7850) */
#define WCN7850_MAX_CHANNELS           128U
#define WCN7850_NUM_EVENT_RINGS        2U
#define WCN7850_ER0_ELEMENTS           32U   /* MHI_ER_CTRL, vec 1 */
#define WCN7850_ER1_ELEMENTS           256U  /* MHI_ER_DATA, vec 2 */
#define WCN7850_CMD_ELEMENTS           128U
#define WCN7850_XFER_ELEMENTS          64U   /* IPCR ch 20 & 21 */
#define WCN7850_SBL_SIZE               (512U * 1024U)
#define WCN7850_BHIE_CHUNK_SIZE        (512U * 1024U)
#define WCN7850_RDDM_SIZE              0x780000U
#define WCN7850_MAX_BHIE_SEGS          32U

#define MHI_CHAN_CTX_CHSTATE_MASK      0x000000FFUL
#define MHI_CHAN_CTX_CHSTATE_DISABLED  0U
#define MHI_CHAN_CTX_CHSTATE_ENABLED   1U
#define MHI_CHAN_CTX_BRSTMODE_SHFT     8
#define MHI_CHAN_CTX_BRSTMODE_DISABLE  2U

#define MHI_CHAN_TYPE_INVALID          0U
#define MHI_CHAN_TYPE_OUTBOUND         1U
#define MHI_CHAN_TYPE_INBOUND          2U

#define MHI_ER_TYPE_VALID              1U
#define MHI_EV_CTX_INTMODT_SHFT        16

#define MHI_CMD_RESET_CHAN             16U
#define MHI_CMD_STOP_CHAN              17U
#define MHI_CMD_START_CHAN             18U

#define MHI_PKT_TYPE_STATE_CHANGE      0x20U
#define MHI_PKT_TYPE_CMD_COMPLETION    0x21U
#define MHI_PKT_TYPE_TX_EVENT          0x22U
#define MHI_PKT_TYPE_EE_EVENT          0x40U

#define MHI_EV_CC_INVALID              0x0U
#define MHI_EV_CC_SUCCESS              0x1U

/* ---- Hardware-shared DMA structs (4-byte packed = 44 bytes, exact Linux/OpenBSD layout) ---- */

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

/* ---- User-mode DMA buffer wrapper ---- */

typedef struct _dma_buf {
    ULONG    handle_id;
    uint32_t size;
    uint64_t phys;
    void    *va;
} dma_buf_t;

typedef struct _event_ring {
    dma_buf_t dma;
    uint32_t  num_elements;
    uint32_t  msivec;
    uint32_t  intmod_ms;
    uint32_t  db_addr;
    uint64_t  rp;
    uint64_t  wp;
    volatile mhi_event_ctxt_t *ctxt;
} event_ring_t;

typedef struct _cmd_ring {
    dma_buf_t dma;
    uint32_t  num_elements;
    uint64_t  rp;
    uint64_t  wp;
    volatile mhi_cmd_ctxt_t *ctxt;
} cmd_ring_t;

typedef struct _xfer_ring {
    dma_buf_t dma;
    uint32_t  chan_id;
    uint32_t  direction;
    uint32_t  er_index;
    uint32_t  num_elements;
    uint32_t  db_addr;
    uint64_t  rp;
    uint64_t  wp;
    bool      started;
    volatile mhi_chan_ctxt_t *ctxt;
} xfer_ring_t;

typedef struct _m2a_ctx {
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

    /* Hardware-reported and event-ring-reported state */
    uint32_t        ee;
    uint32_t        mhi_state;
    uint32_t        ev_ee;
    uint32_t        ev_mhi_state;

    /* Last command completion observed on ER0 */
    bool            cmd_done;
    uint32_t        cmd_done_chan;
    uint32_t        cmd_done_code;

    /* Total IRQ counters snapshot */
    ULONG           irq_counts[WCNMON_MAX_MSI_VECTORS];
    uint64_t        irq_total_fired;

    /* Core MHI DMA rings & contexts */
    dma_buf_t       chan_ctxt_dma;
    dma_buf_t       event_ctxt_dma;
    dma_buf_t       cmd_ctxt_dma;
    event_ring_t    er[WCN7850_NUM_EVENT_RINGS];
    cmd_ring_t      cr;
    xfer_ring_t     xr[2]; /* 0 = ch20 outbound, 1 = ch21 inbound */

    /* BHIe AMSS firmware segments (kept live until power_down!) */
    dma_buf_t       amss_segs[WCN7850_MAX_BHIE_SEGS];
    uint32_t        amss_nseg;
    dma_buf_t       amss_vec;

    /* Optional RDDM dump buffers (kept live until power_down!) */
    dma_buf_t       rddm_segs[WCN7850_MAX_BHIE_SEGS];
    uint32_t        rddm_nseg;
    dma_buf_t       rddm_vec;

    /* Saved PCIe Link Control for ASPM restore */
    bool            aspm_saved;
    uint16_t        saved_lctl;
} m2a_ctx_t;

/* ---- Logging helpers ---- */

static uint64_t now_ms(void)
{
    return GetTickCount64();
}

static uint64_t elapsed_ms(const m2a_ctx_t *c)
{
    return now_ms() - c->t0_ms;
}

static const char *ee_name(uint32_t ee)
{
    switch (ee) {
    case MHI_EE_PBL:   return "PBL";
    case MHI_EE_SBL:   return "SBL";
    case MHI_EE_AMSS:  return "AMSS(MISSION_MODE)";
    case MHI_EE_RDDM:  return "RDDM(CRASH)";
    case MHI_EE_WFW:   return "WFW";
    case MHI_EE_PTHRU: return "PTHRU";
    case MHI_EE_EDL:   return "EDL";
    case MHI_EE_FP:    return "FP";
    default:           return "UNKNOWN";
    }
}

static const char *mhi_state_name(uint32_t st)
{
    switch (st) {
    case MHI_STATE_RESET:   return "RESET";
    case MHI_STATE_READY:   return "READY";
    case MHI_STATE_M0:      return "M0";
    case MHI_STATE_M1:      return "M1";
    case MHI_STATE_M2:      return "M2";
    case MHI_STATE_M3:      return "M3";
    case MHI_STATE_M3_FAST: return "M3_FAST";
    case MHI_STATE_BHI:     return "BHI";
    case MHI_STATE_SYS_ERR: return "SYS_ERR";
    default:                return "UNKNOWN";
    }
}

/* ---- IOCTL wrappers ---- */

static bool reg_read32(m2a_ctx_t *c, uint32_t offset, uint32_t *val)
{
    WCNMON_REG_RW rw;
    DWORD ret = 0;
    rw.Offset = offset;
    rw.Value = 0;
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_READ_REG,
                         &rw, sizeof(rw), &rw, sizeof(rw), &ret, NULL)) {
        fprintf(stderr, "[%5llu ms] ERR: READ_REG(0x%08x) failed gle=%lu\n",
                elapsed_ms(c), offset, GetLastError());
        *val = 0xFFFFFFFFUL;
        return false;
    }
    *val = rw.Value;
    return true;
}

static uint32_t r32(m2a_ctx_t *c, uint32_t offset)
{
    uint32_t v = 0xFFFFFFFFUL;
    (void)reg_read32(c, offset, &v);
    return v;
}

static bool w32(m2a_ctx_t *c, uint32_t offset, uint32_t val)
{
    WCNMON_REG_RW rw;
    DWORD ret = 0;
    rw.Offset = offset;
    rw.Value = val;
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_WRITE_REG,
                         &rw, sizeof(rw), &rw, sizeof(rw), &ret, NULL)) {
        fprintf(stderr, "[%5llu ms] ERR: WRITE_REG(0x%08x, 0x%08x) failed gle=%lu\n",
                elapsed_ms(c), offset, val, GetLastError());
        return false;
    }
    return true;
}

static bool cfg_read(m2a_ctx_t *c, uint32_t offset, uint32_t len, uint32_t *val)
{
    WCNMON_CFG_RW cfg;
    DWORD ret = 0;
    cfg.Offset = offset;
    cfg.Length = len;
    cfg.Value = 0;
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_READ_CFG,
                         &cfg, sizeof(cfg), &cfg, sizeof(cfg), &ret, NULL)) {
        return false;
    }
    *val = cfg.Value;
    return true;
}

static bool cfg_write(m2a_ctx_t *c, uint32_t offset, uint32_t len, uint32_t val)
{
    WCNMON_CFG_RW cfg;
    DWORD ret = 0;
    cfg.Offset = offset;
    cfg.Length = len;
    cfg.Value = val;
    return DeviceIoControl(c->dev, IOCTL_WCNMON_WRITE_CFG,
                           &cfg, sizeof(cfg), &cfg, sizeof(cfg), &ret, NULL) != FALSE;
}

static bool dma_alloc(m2a_ctx_t *c, uint32_t size, uint32_t align,
                      uint64_t max_phys, dma_buf_t *out)
{
    WCNMON_DMA_ALLOC_REQ req;
    WCNMON_DMA_ALLOC_RESP resp;
    DWORD ret = 0;

    memset(out, 0, sizeof(*out));
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.Size = size;
    req.Alignment = align;
    req.MaxPhysAddr = max_phys;

    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_DMA_ALLOC,
                         &req, sizeof(req), &resp, sizeof(resp), &ret, NULL)) {
        fprintf(stderr, "[%5llu ms] ERR: DMA_ALLOC(size=0x%x align=0x%x max=0x%llx) failed gle=%lu\n",
                elapsed_ms(c), size, align, max_phys, GetLastError());
        return false;
    }

    out->handle_id = resp.HandleId;
    out->size = resp.ActualSize;
    out->phys = resp.PhysAddr;
    out->va = (void *)(uintptr_t)resp.UserVa;
    memset(out->va, 0, out->size);
    return true;
}

static void dma_free(m2a_ctx_t *c, dma_buf_t *buf)
{
    WCNMON_DMA_FREE_REQ req;
    DWORD ret = 0;
    if (buf->handle_id == 0)
        return;
    req.HandleId = buf->handle_id;
    (void)DeviceIoControl(c->dev, IOCTL_WCNMON_DMA_FREE,
                          &req, sizeof(req), NULL, 0, &ret, NULL);
    memset(buf, 0, sizeof(*buf));
}

static uint64_t poll_irqs(m2a_ctx_t *c, bool verbose)
{
    WCNMON_IRQ_STATUS st;
    DWORD ret = 0;
    memset(&st, 0, sizeof(st));
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_GET_IRQ_STATUS,
                         NULL, 0, &st, sizeof(st), &ret, NULL)) {
        return 0;
    }
    for (uint32_t i = 0; i < WCNMON_MAX_MSI_VECTORS; i++) {
        if (st.Counts[i] != c->irq_counts[i]) {
            ULONG delta = st.Counts[i] - c->irq_counts[i];
            c->irq_counts[i] = st.Counts[i];
            c->irq_total_fired += delta;
            if (verbose) {
                printf("[%5llu ms] MSI vec[%u] fired (+%lu, total=%lu)\n",
                       elapsed_ms(c), i, delta, st.Counts[i]);
            }
        }
    }
    return st.PendingMask;
}

static void mhi_ring_doorbell(m2a_ctx_t *c, uint32_t db_addr, uint64_t val)
{
    MemoryBarrier();
    w32(c, db_addr + 4, (uint32_t)(val >> 32));
    w32(c, db_addr, (uint32_t)(val & 0xFFFFFFFFULL));
}

static void mhi_device_wake(m2a_ctx_t *c)
{
    if (c->wake_db != 0)
        mhi_ring_doorbell(c, c->wake_db, 1ULL);
}

static void mhi_device_zzz(m2a_ctx_t *c)
{
    if (c->wake_db != 0)
        mhi_ring_doorbell(c, c->wake_db, 0ULL);
}

static void mhi_set_state(m2a_ctx_t *c, uint32_t state)
{
    uint32_t reg = r32(c, MHI_CTRL);
    if (state != MHI_STATE_RESET) {
        reg &= ~MHI_CTRL_MHISTATE_MASK;
        reg |= (state << MHI_CTRL_MHISTATE_SHFT) & MHI_CTRL_MHISTATE_MASK;
    } else {
        reg |= MHI_CTRL_RESET_MASK;
    }
    w32(c, MHI_CTRL, reg);
}

static bool mhi_await_reset_clear(m2a_ctx_t *c, uint32_t timeout_ms)
{
    uint64_t deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        uint32_t ctrl = r32(c, MHI_CTRL);
        if ((ctrl & MHI_CTRL_RESET_MASK) == 0)
            return true;
        Sleep(10);
    }
    fprintf(stderr, "[%5llu ms] WARN: MHI_CTRL reset did not clear (MHI_CTRL=0x%08x)\n",
            elapsed_ms(c), r32(c, MHI_CTRL));
    return false;
}

/* ---- Allocate & initialize MHI contexts / rings ---- */

static bool mhi_alloc_rings(m2a_ctx_t *c)
{
    const uint64_t limit32 = 0xFFFFFFFFULL;

    if (!dma_alloc(c, WCN7850_MAX_CHANNELS * sizeof(mhi_chan_ctxt_t), 4096, limit32, &c->chan_ctxt_dma))
        return false;
    if (!dma_alloc(c, WCN7850_NUM_EVENT_RINGS * sizeof(mhi_event_ctxt_t), 4096, limit32, &c->event_ctxt_dma))
        return false;
    if (!dma_alloc(c, sizeof(mhi_cmd_ctxt_t), 4096, limit32, &c->cmd_ctxt_dma))
        return false;

    /* Event ring 0: CTRL, 32 elements (512 B), MSI vector 1, intmod 0 */
    c->er[0].num_elements = WCN7850_ER0_ELEMENTS;
    c->er[0].msivec = 1;
    c->er[0].intmod_ms = 0;
    if (!dma_alloc(c, WCN7850_ER0_ELEMENTS * sizeof(mhi_ring_element_t), 4096, limit32, &c->er[0].dma))
        return false;

    /* Event ring 1: DATA, 256 elements (4096 B), MSI vector 2, intmod 1 ms */
    c->er[1].num_elements = WCN7850_ER1_ELEMENTS;
    c->er[1].msivec = 2;
    c->er[1].intmod_ms = 1;
    if (!dma_alloc(c, WCN7850_ER1_ELEMENTS * sizeof(mhi_ring_element_t), 4096, limit32, &c->er[1].dma))
        return false;

    /* Command ring: 128 elements (2048 B) */
    c->cr.num_elements = WCN7850_CMD_ELEMENTS;
    if (!dma_alloc(c, WCN7850_CMD_ELEMENTS * sizeof(mhi_ring_element_t), 4096, limit32, &c->cr.dma))
        return false;

    /* Transfer ring 0: IPCR ch 20 outbound (64 elements = 1024 B) */
    c->xr[0].chan_id = 20;
    c->xr[0].direction = MHI_CHAN_TYPE_OUTBOUND;
    c->xr[0].er_index = 1;
    c->xr[0].num_elements = WCN7850_XFER_ELEMENTS;
    if (!dma_alloc(c, WCN7850_XFER_ELEMENTS * sizeof(mhi_ring_element_t), 4096, limit32, &c->xr[0].dma))
        return false;

    /* Transfer ring 1: IPCR ch 21 inbound (64 elements = 1024 B) */
    c->xr[1].chan_id = 21;
    c->xr[1].direction = MHI_CHAN_TYPE_INBOUND;
    c->xr[1].er_index = 1;
    c->xr[1].num_elements = WCN7850_XFER_ELEMENTS;
    if (!dma_alloc(c, WCN7850_XFER_ELEMENTS * sizeof(mhi_ring_element_t), 4096, limit32, &c->xr[1].dma))
        return false;

    printf("[%5llu ms] MHI DMA rings allocated (<4GB): CCABAP=0x%llx ECABAP=0x%llx CRCBAP=0x%llx ER0=0x%llx ER1=0x%llx CR=0x%llx\n",
           elapsed_ms(c),
           c->chan_ctxt_dma.phys, c->event_ctxt_dma.phys, c->cmd_ctxt_dma.phys,
           c->er[0].dma.phys, c->er[1].dma.phys, c->cr.dma.phys);
    return true;
}

static void mhi_init_dev_ctxt(m2a_ctx_t *c)
{
    volatile mhi_chan_ctxt_t *cbase = (volatile mhi_chan_ctxt_t *)c->chan_ctxt_dma.va;
    volatile mhi_event_ctxt_t *ebase = (volatile mhi_event_ctxt_t *)c->event_ctxt_dma.va;
    volatile mhi_cmd_ctxt_t *cmdc = (volatile mhi_cmd_ctxt_t *)c->cmd_ctxt_dma.va;

    memset(c->chan_ctxt_dma.va, 0, c->chan_ctxt_dma.size);
    for (uint32_t i = 0; i < WCN7850_MAX_CHANNELS; i++) {
        cbase[i].chcfg = MHI_CHAN_CTX_CHSTATE_DISABLED |
                         (MHI_CHAN_CTX_BRSTMODE_DISABLE << MHI_CHAN_CTX_BRSTMODE_SHFT);
        cbase[i].chtype = MHI_CHAN_TYPE_INVALID;
        cbase[i].erindex = 0;
    }

    for (uint32_t i = 0; i < 2; i++) {
        xfer_ring_t *xr = &c->xr[i];
        volatile mhi_chan_ctxt_t *cc = &cbase[xr->chan_id];
        cc->chtype = xr->direction;
        cc->erindex = xr->er_index;
        xr->ctxt = cc;
        xr->rp = xr->dma.phys;
        xr->wp = xr->dma.phys;
        xr->started = false;
    }

    memset(c->event_ctxt_dma.va, 0, c->event_ctxt_dma.size);
    for (uint32_t i = 0; i < WCN7850_NUM_EVENT_RINGS; i++) {
        event_ring_t *er = &c->er[i];
        volatile mhi_event_ctxt_t *ec = &ebase[i];
        uint64_t rlen = (uint64_t)er->num_elements * sizeof(mhi_ring_element_t);

        memset(er->dma.va, 0, er->dma.size);
        er->ctxt = ec;
        er->rp = er->dma.phys;
        er->wp = er->dma.phys + rlen - sizeof(mhi_ring_element_t);

        ec->intmod = (er->intmod_ms << MHI_EV_CTX_INTMODT_SHFT);
        ec->ertype = MHI_ER_TYPE_VALID;
        ec->msivec = er->msivec;
        ec->rbase = er->dma.phys;
        ec->rlen = rlen;
        ec->rp = er->rp;
        ec->wp = er->wp;
    }

    memset(c->cmd_ctxt_dma.va, 0, c->cmd_ctxt_dma.size);
    memset(c->cr.dma.va, 0, c->cr.dma.size);
    c->cr.ctxt = cmdc;
    c->cr.rp = c->cr.dma.phys;
    c->cr.wp = c->cr.dma.phys;
    cmdc->rbase = c->cr.dma.phys;
    cmdc->rlen = (uint64_t)c->cr.num_elements * sizeof(mhi_ring_element_t);
    cmdc->rp = c->cr.rp;
    cmdc->wp = c->cr.wp;

    MemoryBarrier();
}

static bool mhi_init_mmio_and_enter_m0(m2a_ctx_t *c)
{
    uint32_t cfg;

    if (!mhi_await_reset_clear(c, 200))
        return false;

    c->chdboff = r32(c, MHI_CHDBOFF);
    c->erdboff = r32(c, MHI_ERDBOFF);
    c->wake_db = c->chdboff + 8U * MHI_DEV_WAKE_DB;
    c->xr[0].db_addr = c->chdboff + 8U * c->xr[0].chan_id;
    c->xr[1].db_addr = c->chdboff + 8U * c->xr[1].chan_id;
    c->er[0].db_addr = c->erdboff + 8U * 0U;
    c->er[1].db_addr = c->erdboff + 8U * 1U;

    printf("[%5llu ms] MHI MMIO init: CHDBOFF=0x%x ERDBOFF=0x%x wake_db=0x%x\n",
           elapsed_ms(c), c->chdboff, c->erdboff, c->wake_db);

    if (c->chdboff == 0 || c->chdboff >= c->pci.Bar0Length ||
        c->erdboff == 0 || c->erdboff >= c->pci.Bar0Length) {
        fprintf(stderr, "[%5llu ms] ERR: invalid CHDBOFF/ERDBOFF!\n", elapsed_ms(c));
        return false;
    }

    w32(c, MHI_CCABAP_HIGHER, (uint32_t)(c->chan_ctxt_dma.phys >> 32));
    w32(c, MHI_CCABAP_LOWER,  (uint32_t)(c->chan_ctxt_dma.phys & 0xFFFFFFFFULL));

    w32(c, MHI_ECABAP_HIGHER, (uint32_t)(c->event_ctxt_dma.phys >> 32));
    w32(c, MHI_ECABAP_LOWER,  (uint32_t)(c->event_ctxt_dma.phys & 0xFFFFFFFFULL));

    w32(c, MHI_CRCBAP_HIGHER, (uint32_t)(c->cmd_ctxt_dma.phys >> 32));
    w32(c, MHI_CRCBAP_LOWER,  (uint32_t)(c->cmd_ctxt_dma.phys & 0xFFFFFFFFULL));

    w32(c, MHI_CTRLBASE_HIGHER, 0);
    w32(c, MHI_CTRLBASE_LOWER,  0);
    w32(c, MHI_DATABASE_HIGHER, 0);
    w32(c, MHI_DATABASE_LOWER,  0);
    w32(c, MHI_CTRLLIMIT_HIGHER, 0x0000000FUL); /* 36-bit WCN7850 DMA limit */
    w32(c, MHI_CTRLLIMIT_LOWER,  0xFFFFFFFFUL);
    w32(c, MHI_DATALIMIT_HIGHER, 0x0000000FUL);
    w32(c, MHI_DATALIMIT_LOWER,  0xFFFFFFFFUL);

    cfg = r32(c, MHI_CFG);
    cfg &= ~(MHI_CFG_NER_MASK | MHI_CFG_NHWER_MASK);
    cfg |= (WCN7850_NUM_EVENT_RINGS << MHI_CFG_NER_SHFT);
    w32(c, MHI_CFG, cfg);

    /* Notify event rings */
    for (uint32_t i = 0; i < WCN7850_NUM_EVENT_RINGS; i++) {
        mhi_ring_doorbell(c, c->er[i].db_addr, c->er[i].wp);
    }

    c->mmio_initialized = true;

    /* Transition device READY -> M0 */
    printf("[%5llu ms] Setting MHI_CTRL -> M0...\n", elapsed_ms(c));
    mhi_set_state(c, MHI_STATE_M0);
    return true;
}

/* ---- Drain MHI Event Ring 0 (Control events) ---- */

static void mhi_drain_ctrl_events(m2a_ctx_t *c, bool flush_only)
{
    event_ring_t *er = &c->er[0];
    uint64_t base = er->dma.phys;
    uint64_t rlen = (uint64_t)er->num_elements * sizeof(mhi_ring_element_t);
    uint64_t dev_rp;
    bool progressed = false;

    if (!c->mmio_initialized || !er->ctxt)
        return;

    MemoryBarrier();
    dev_rp = er->ctxt->rp;
    if (dev_rp == er->rp || dev_rp < base || dev_rp >= base + rlen)
        return;

    while (er->rp != dev_rp) {
        uint64_t off = er->rp - base;
        volatile mhi_ring_element_t *e =
            (volatile mhi_ring_element_t *)((uint8_t *)er->dma.va + off);
        uint64_t ptr  = e->ptr;
        uint32_t tre0 = e->dword[0];
        uint32_t tre1 = e->dword[1];

        uint32_t ev_len  = tre0 & 0xFFFFU;
        uint32_t ev_code = (tre0 >> 24) & 0xFFU;
        uint32_t ev_type = (tre1 >> 16) & 0xFFU;
        uint32_t ev_chid = (tre1 >> 24) & 0xFFU;

        if (!flush_only) {
            switch (ev_type) {
            case MHI_PKT_TYPE_STATE_CHANGE:
                printf("[%5llu ms] ER0 STATE_CHANGE -> 0x%x (%s)\n",
                       elapsed_ms(c), ev_code, mhi_state_name(ev_code));
                c->ev_mhi_state = ev_code;
                if (ev_code == MHI_STATE_M0 && !c->m0_announced) {
                    c->m0_announced = true;
                    mhi_device_wake(c);
                    for (uint32_t i = 0; i < WCN7850_NUM_EVENT_RINGS; i++) {
                        mhi_ring_doorbell(c, c->er[i].db_addr, c->er[i].wp);
                    }
                    mhi_device_zzz(c);
                } else if (ev_code == MHI_STATE_M1) {
                    mhi_set_state(c, MHI_STATE_M2);
                }
                break;

            case MHI_PKT_TYPE_EE_EVENT:
                printf("[%5llu ms] ER0 EE_EVENT -> 0x%x (%s)\n",
                       elapsed_ms(c), ev_code, ee_name(ev_code));
                c->ev_ee = ev_code;
                break;

            case MHI_PKT_TYPE_CMD_COMPLETION: {
                uint32_t ch = 0xFFU;
                uint64_t cr_base = c->cr.dma.phys;
                uint64_t cr_len = (uint64_t)c->cr.num_elements * sizeof(mhi_ring_element_t);
                if (ptr >= cr_base && ptr < cr_base + cr_len) {
                    volatile mhi_ring_element_t *ce =
                        (volatile mhi_ring_element_t *)((uint8_t *)c->cr.dma.va + (ptr - cr_base));
                    ch = (ce->dword[1] >> 24) & 0xFFU;
                }
                printf("[%5llu ms] ER0 CMD_COMPLETION ch=%u status=0x%x ptr=0x%llx\n",
                       elapsed_ms(c), ch, ev_code, ptr);
                c->cmd_done = true;
                c->cmd_done_chan = ch;
                c->cmd_done_code = ev_code;
                if (c->cr.rp + sizeof(mhi_ring_element_t) >= cr_base + cr_len)
                    c->cr.rp = cr_base;
                else
                    c->cr.rp += sizeof(mhi_ring_element_t);
                break;
            }

            default:
                printf("[%5llu ms] ER0 event type=0x%02x code=0x%02x chid=%u len=%u ptr=0x%llx\n",
                       elapsed_ms(c), ev_type, ev_code, ev_chid, ev_len, ptr);
                break;
            }
        }

        if (er->rp + sizeof(mhi_ring_element_t) >= base + rlen)
            er->rp = base;
        else
            er->rp += sizeof(mhi_ring_element_t);

        if (er->wp + sizeof(mhi_ring_element_t) >= base + rlen)
            er->wp = base;
        else
            er->wp += sizeof(mhi_ring_element_t);

        progressed = true;
    }

    if (progressed) {
        er->ctxt->wp = er->wp;
        mhi_ring_doorbell(c, er->db_addr, er->wp);
    }
}

/* ---- Optional RDDM preparation (best-effort) ---- */

static void mhi_prepare_rddm(m2a_ctx_t *c)
{
    uint32_t nseg = (WCN7850_RDDM_SIZE + WCN7850_BHIE_CHUNK_SIZE - 1) / WCN7850_BHIE_CHUNK_SIZE;
    uint32_t vec_size = nseg * (uint32_t)sizeof(bhi_vec_entry_t);
    uint32_t remain = WCN7850_RDDM_SIZE;
    bhi_vec_entry_t *vec;
    uint32_t seq, reg;

    if (nseg > WCN7850_MAX_BHIE_SEGS)
        return;

    if (!dma_alloc(c, vec_size, 4096, 0xFFFFFFFFULL, &c->rddm_vec)) {
        printf("[%5llu ms] WARN: RDDM vec alloc skipped\n", elapsed_ms(c));
        return;
    }

    vec = (bhi_vec_entry_t *)c->rddm_vec.va;
    for (uint32_t i = 0; i < nseg; i++) {
        uint32_t chunk = (remain >= WCN7850_BHIE_CHUNK_SIZE) ? WCN7850_BHIE_CHUNK_SIZE : remain;
        if (!dma_alloc(c, chunk, 4096, 0, &c->rddm_segs[i])) {
            printf("[%5llu ms] WARN: RDDM seg[%u] alloc failed; continuing without RDDM\n",
                   elapsed_ms(c), i);
            for (uint32_t j = 0; j < i; j++)
                dma_free(c, &c->rddm_segs[j]);
            dma_free(c, &c->rddm_vec);
            return;
        }
        vec[i].dma_addr = c->rddm_segs[i].phys;
        vec[i].size = chunk;
        remain -= chunk;
    }
    c->rddm_nseg = nseg;
    MemoryBarrier();

    w32(c, c->bhie_off + BHIE_RXVECADDR_HIGH, (uint32_t)(c->rddm_vec.phys >> 32));
    w32(c, c->bhie_off + BHIE_RXVECADDR_LOW,  (uint32_t)(c->rddm_vec.phys & 0xFFFFFFFFULL));
    w32(c, c->bhie_off + BHIE_RXVECSIZE,      vec_size);

    seq = (uint32_t)((now_ms() ^ 0x5A17U) & BHIE_SEQNUM_MASK);
    if (seq == 0) seq = 1;
    reg = r32(c, c->bhie_off + BHIE_RXVECDB);
    reg = (reg & ~BHIE_SEQNUM_MASK) | seq;
    w32(c, c->bhie_off + BHIE_RXVECDB, reg);

    printf("[%5llu ms] RDDM prepared: %u segs (0x%x B), vec=0x%llx seq=0x%x\n",
           elapsed_ms(c), nseg, WCN7850_RDDM_SIZE, c->rddm_vec.phys, seq);
}

/* ---- Stage 1 + 2: BHI upload (512KB SBL) -> READY -> M0 + SBL ---- */

static bool load_bhi_and_enter_sbl_m0(m2a_ctx_t *c, const uint8_t *fw, size_t fw_len)
{
    dma_buf_t sbl_dma;
    uint32_t seq;
    uint32_t last_bhi_st = 0xFFFFFFFFUL;
    uint32_t last_ee = c->ee;
    uint32_t last_mhi_st = 0xFFFFFFFFUL;
    uint64_t deadline;
    bool ok = false;

    if (fw_len < WCN7850_SBL_SIZE) {
        fprintf(stderr, "ERR: amss.bin too small (%zu < %u)\n", fw_len, WCN7850_SBL_SIZE);
        return false;
    }

    if (!dma_alloc(c, WCN7850_SBL_SIZE, 4096, 0xFFFFFFFFULL, &sbl_dma))
        return false;

    memcpy(sbl_dma.va, fw, WCN7850_SBL_SIZE);
    MemoryBarrier();

    printf("[%5llu ms] === Stage 1: BHI upload (512 KB SBL) phys=0x%llx ===\n",
           elapsed_ms(c), sbl_dma.phys);

    w32(c, c->bhi_off + BHI_STATUS, 0);
    w32(c, c->bhi_off + BHI_IMGADDR_HIGH, (uint32_t)(sbl_dma.phys >> 32));
    w32(c, c->bhi_off + BHI_IMGADDR_LOW,  (uint32_t)(sbl_dma.phys & 0xFFFFFFFFULL));
    w32(c, c->bhi_off + BHI_IMGSIZE,      WCN7850_SBL_SIZE);

    seq = (uint32_t)((now_ms() ^ 0x13579U) & BHI_TXDB_SEQNUM_MASK);
    if (seq == 0) seq = 1;
    w32(c, c->bhi_off + BHI_IMGTXDB, seq);
    printf("[%5llu ms] BHI_IMGTXDB rung (seq=0x%x), waiting for SBL + READY -> M0...\n",
           elapsed_ms(c), seq);

    deadline = now_ms() + 8000ULL;
    while (now_ms() < deadline) {
        WaitForSingleObject(c->irq_event, 10);
        poll_irqs(c, true);

        uint32_t bhi_reg = r32(c, c->bhi_off + BHI_STATUS);
        uint32_t bhi_st  = (bhi_reg & BHI_STATUS_MASK) >> BHI_STATUS_SHFT;
        uint32_t ee      = r32(c, c->bhi_off + BHI_EXECENV);
        uint32_t mhi_reg = r32(c, MHI_STATUS);
        uint32_t mhi_st  = (mhi_reg & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;
        bool ready_bit   = (mhi_reg & MHI_STATUS_READY_MASK) != 0;
        bool syserr_bit  = (mhi_reg & MHI_STATUS_SYSERR_MASK) != 0;

        if (bhi_st != last_bhi_st || ee != last_ee || mhi_reg != last_mhi_st) {
            printf("[%5llu ms] state: BHI_STATUS=0x%08x(st=%u) EE=0x%x(%s) MHI_STATUS=0x%08x(st=%s ready=%d syserr=%d)\n",
                   elapsed_ms(c), bhi_reg, bhi_st, ee, ee_name(ee),
                   mhi_reg, mhi_state_name(mhi_st), ready_bit, syserr_bit);
            last_bhi_st = bhi_st;
            last_ee = ee;
            last_mhi_st = mhi_reg;
        }

        c->ee = ee;
        c->mhi_state = mhi_st;

        if (ee == MHI_EE_RDDM || syserr_bit) {
            fprintf(stderr, "[%5llu ms] ERR: chip entered RDDM/SYSERR during BHI! ERRCODE=0x%08x DBG=0x%08x/0x%08x/0x%08x\n",
                    elapsed_ms(c),
                    r32(c, c->bhi_off + BHI_ERRCODE),
                    r32(c, c->bhi_off + BHI_ERRDBG1),
                    r32(c, c->bhi_off + BHI_ERRDBG2),
                    r32(c, c->bhi_off + BHI_ERRDBG3));
            break;
        }

        if (bhi_st == BHI_STATUS_ERROR) {
            fprintf(stderr, "[%5llu ms] ERR: BHI reported ERROR! ERRCODE=0x%08x DBG=0x%08x/0x%08x/0x%08x\n",
                    elapsed_ms(c),
                    r32(c, c->bhi_off + BHI_ERRCODE),
                    r32(c, c->bhi_off + BHI_ERRDBG1),
                    r32(c, c->bhi_off + BHI_ERRDBG2),
                    r32(c, c->bhi_off + BHI_ERRDBG3));
            break;
        }

        /* Stage 2: Once SBL asserts READY, init MHI MMIO + ring ER doorbells + set M0 */
        if (!c->mmio_initialized && (ready_bit || mhi_st == MHI_STATE_READY)) {
            printf("[%5llu ms] === Stage 2: MHI READY detected -> initializing MMIO & M0 ===\n",
                   elapsed_ms(c));
            if (!mhi_init_mmio_and_enter_m0(c))
                break;
        }

        mhi_drain_ctrl_events(c, false);

        if (c->mmio_initialized &&
            (c->ee >= MHI_EE_SBL || c->ev_ee >= MHI_EE_SBL) &&
            (c->mhi_state == MHI_STATE_M0 || c->ev_mhi_state == MHI_STATE_M0)) {
            printf("[%5llu ms] OK: Reached SBL + M0! (hw_ee=%s ev_ee=%s hw_mhi=%s ev_mhi=%s)\n",
                   elapsed_ms(c),
                   ee_name(c->ee), ee_name(c->ev_ee),
                   mhi_state_name(c->mhi_state), mhi_state_name(c->ev_mhi_state));
            ok = true;
            break;
        }
    }

    if (!ok) {
        fprintf(stderr, "[%5llu ms] FAIL: Stage 1/2 timed out or failed (BHI_STATUS=0x%08x EE=0x%x MHI_STATUS=0x%08x ERRCODE=0x%08x)\n",
                elapsed_ms(c),
                r32(c, c->bhi_off + BHI_STATUS),
                r32(c, c->bhi_off + BHI_EXECENV),
                r32(c, MHI_STATUS),
                r32(c, c->bhi_off + BHI_ERRCODE));
    }

    dma_free(c, &sbl_dma);
    return ok;
}

/* ---- Stage 3: BHIe scatter-gather upload of full amss.bin -> AMSS ---- */

static bool load_bhie_and_enter_amss(m2a_ctx_t *c, const uint8_t *fw, size_t fw_len)
{
    uint32_t nseg = (uint32_t)((fw_len + WCN7850_BHIE_CHUNK_SIZE - 1) / WCN7850_BHIE_CHUNK_SIZE);
    uint32_t vec_size = nseg * (uint32_t)sizeof(bhi_vec_entry_t);
    bhi_vec_entry_t *vec;
    size_t offset = 0;
    uint32_t seq, reg;
    uint32_t last_tx_reg = 0xFFFFFFFFUL;
    uint32_t last_ee = c->ee;
    uint64_t deadline;
    bool xfer_done = false;

    if (nseg == 0 || nseg > WCN7850_MAX_BHIE_SEGS) {
        fprintf(stderr, "ERR: invalid BHIe segment count %u\n", nseg);
        return false;
    }

    printf("[%5llu ms] === Stage 3: BHIe upload (%zu bytes in %u x 512KB segments) ===\n",
           elapsed_ms(c), fw_len, nseg);

    if (!dma_alloc(c, vec_size, 4096, 0xFFFFFFFFULL, &c->amss_vec))
        return false;

    vec = (bhi_vec_entry_t *)c->amss_vec.va;
    for (uint32_t i = 0; i < nseg; i++) {
        size_t remain = fw_len - offset;
        uint32_t chunk = (remain >= WCN7850_BHIE_CHUNK_SIZE)
            ? WCN7850_BHIE_CHUNK_SIZE : (uint32_t)remain;

        if (!dma_alloc(c, chunk, 4096, 0, &c->amss_segs[i])) {
            fprintf(stderr, "ERR: failed to allocate AMSS segment %u\n", i);
            return false;
        }
        memcpy(c->amss_segs[i].va, fw + offset, chunk);
        vec[i].dma_addr = c->amss_segs[i].phys;
        vec[i].size = chunk;
        offset += chunk;
        c->amss_nseg = i + 1;
    }
    MemoryBarrier();

    printf("[%5llu ms] AMSS vec=0x%llx (%u bytes), seg[0]=0x%llx .. seg[%u]=0x%llx\n",
           elapsed_ms(c), c->amss_vec.phys, vec_size,
           c->amss_segs[0].phys, nseg - 1, c->amss_segs[nseg - 1].phys);

    w32(c, c->bhie_off + BHIE_TXVECADDR_HIGH, (uint32_t)(c->amss_vec.phys >> 32));
    w32(c, c->bhie_off + BHIE_TXVECADDR_LOW,  (uint32_t)(c->amss_vec.phys & 0xFFFFFFFFULL));
    w32(c, c->bhie_off + BHIE_TXVECSIZE,      vec_size);

    seq = (uint32_t)((now_ms() ^ 0x2468AU) & BHIE_SEQNUM_MASK);
    if (seq == 0) seq = 1;
    reg = r32(c, c->bhie_off + BHIE_TXVECDB);
    reg = (reg & ~BHIE_SEQNUM_MASK) | seq;
    w32(c, c->bhie_off + BHIE_TXVECDB, reg);
    printf("[%5llu ms] BHIE_TXVECDB rung (seq=0x%x), waiting for XFER_COMPL + AMSS...\n",
           elapsed_ms(c), seq);

    deadline = now_ms() + 10000ULL;
    while (now_ms() < deadline) {
        WaitForSingleObject(c->irq_event, 10);
        poll_irqs(c, true);
        mhi_drain_ctrl_events(c, false);

        uint32_t tx_reg = r32(c, c->bhie_off + BHIE_TXVECSTATUS);
        uint32_t tx_st  = (tx_reg & BHIE_STATUS_MASK) >> BHIE_STATUS_SHFT;
        uint32_t ee     = r32(c, c->bhi_off + BHI_EXECENV);
        uint32_t mhi_reg = r32(c, MHI_STATUS);
        uint32_t mhi_st = (mhi_reg & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;

        c->ee = ee;
        c->mhi_state = mhi_st;

        if (tx_reg != last_tx_reg || ee != last_ee) {
            printf("[%5llu ms] state: TXVECSTATUS=0x%08x(st=%u) EE=0x%x(%s) ev_ee=%s MHI=%s\n",
                   elapsed_ms(c), tx_reg, tx_st, ee, ee_name(ee),
                   ee_name(c->ev_ee), mhi_state_name(mhi_st));
            last_tx_reg = tx_reg;
            last_ee = ee;
        }

        if (tx_st == BHIE_STATUS_XFER_COMPL && !xfer_done) {
            printf("[%5llu ms] OK: BHIe firmware transfer COMPLETE!\n", elapsed_ms(c));
            xfer_done = true;
        }

        if (tx_st == BHIE_STATUS_ERROR || ee == MHI_EE_RDDM || (mhi_reg & MHI_STATUS_SYSERR_MASK)) {
            fprintf(stderr, "[%5llu ms] ERR: BHIe/firmware error! TXVEC=0x%08x EE=0x%x MHI_STATUS=0x%08x ERRCODE=0x%08x\n",
                    elapsed_ms(c), tx_reg, ee, mhi_reg, r32(c, c->bhi_off + BHI_ERRCODE));
            return false;
        }

        if (xfer_done && (ee == MHI_EE_AMSS || ee == MHI_EE_WFW ||
                          c->ev_ee == MHI_EE_AMSS || c->ev_ee == MHI_EE_WFW)) {
            printf("[%5llu ms] *** SUCCESS: WCN7850 ENTERED MISSION MODE (AMSS)! ***\n",
                   elapsed_ms(c));
            return true;
        }
    }

    fprintf(stderr, "[%5llu ms] FAIL: Stage 3 timed out (TXVECSTATUS=0x%08x EE=0x%x MHI_STATUS=0x%08x)\n",
            elapsed_ms(c),
            r32(c, c->bhie_off + BHIE_TXVECSTATUS),
            r32(c, c->bhi_off + BHI_EXECENV),
            r32(c, MHI_STATUS));
    return false;
}

/* ---- Stage 3b: MHI Command Ring + IPCR Channel 20/21 Start/Stop check ---- */

static bool mhi_send_cmd_wait(m2a_ctx_t *c, uint32_t cmd, uint32_t chan, const char *label)
{
    uint64_t base = c->cr.dma.phys;
    uint64_t rlen = (uint64_t)c->cr.num_elements * sizeof(mhi_ring_element_t);
    uint64_t off  = c->cr.wp - base;
    volatile mhi_ring_element_t *e =
        (volatile mhi_ring_element_t *)((uint8_t *)c->cr.dma.va + off);
    uint64_t deadline;

    c->cmd_done = false;
    c->cmd_done_chan = 0xFFU;
    c->cmd_done_code = MHI_EV_CC_INVALID;

    e->ptr = 0ULL;
    e->dword[0] = 0;
    e->dword[1] = ((chan & 0xFFU) << 24) | ((cmd & 0xFFU) << 16);

    if (c->cr.wp + sizeof(mhi_ring_element_t) >= base + rlen)
        c->cr.wp = base;
    else
        c->cr.wp += sizeof(mhi_ring_element_t);

    MemoryBarrier();
    c->cr.ctxt->wp = c->cr.wp;
    mhi_ring_doorbell(c, MHI_CRDB_LOWER, c->cr.wp);

    deadline = now_ms() + 3000ULL;
    while (now_ms() < deadline) {
        WaitForSingleObject(c->irq_event, 10);
        poll_irqs(c, false);
        mhi_drain_ctrl_events(c, false);
        if (c->cmd_done && c->cmd_done_chan == chan) {
            printf("[%5llu ms] MHI %s ch=%u -> CC=0x%x (%s)\n",
                   elapsed_ms(c), label, chan, c->cmd_done_code,
                   (c->cmd_done_code == MHI_EV_CC_SUCCESS) ? "SUCCESS" : "FAIL");
            return (c->cmd_done_code == MHI_EV_CC_SUCCESS);
        }
    }

    fprintf(stderr, "[%5llu ms] ERR: MHI %s ch=%u timed out\n", elapsed_ms(c), label, chan);
    return false;
}

static bool test_ipcr_channels(m2a_ctx_t *c)
{
    bool ok = true;
    printf("[%5llu ms] === Stage 3b: Testing MHI IPCR channels 20/21 START ===\n", elapsed_ms(c));
    Sleep(10);
    mhi_device_wake(c);

    for (uint32_t i = 0; i < 2; i++) {
        xfer_ring_t *xr = &c->xr[i];
        uint64_t rlen = (uint64_t)xr->num_elements * sizeof(mhi_ring_element_t);
        uint32_t chcfg = xr->ctxt->chcfg;
        chcfg = (chcfg & ~MHI_CHAN_CTX_CHSTATE_MASK) | MHI_CHAN_CTX_CHSTATE_ENABLED;
        xr->ctxt->chcfg = chcfg;
        xr->rp = xr->wp = xr->dma.phys;
        xr->ctxt->rbase = xr->dma.phys;
        xr->ctxt->rlen = rlen;
        xr->ctxt->rp = xr->rp;
        xr->ctxt->wp = xr->wp;
        MemoryBarrier();

        if (mhi_send_cmd_wait(c, MHI_CMD_START_CHAN, xr->chan_id, "START_CHAN")) {
            xr->started = true;
        } else {
            ok = false;
            break;
        }
    }

    mhi_device_zzz(c);
    return ok;
}

/* ---- Stage 4: Clean Power-Down (faithful port of qwz_pci_power_down) ---- */

static void mhi_power_down(m2a_ctx_t *c)
{
    uint32_t st, i;

    printf("[%5llu ms] === Stage 4: Clean power-down (M0 -> M3 -> MHI reset -> SoC reset) ===\n",
           elapsed_ms(c));

    /* Restore ASPM if we modified it */
    if (c->aspm_saved && c->pci.PcieCapOffset != 0) {
        (void)cfg_write(c, c->pci.PcieCapOffset + 0x10U, 2, c->saved_lctl);
        c->aspm_saved = false;
    }

    /* Force wake PCIe local */
    w32(c, WCN_PCIE_SOC_WAKE_PCIE_LOCAL, 1);
    Sleep(5);

    /* Stop any started IPCR channels */
    if (c->mmio_initialized) {
        for (i = 0; i < 2; i++) {
            if (c->xr[i].started) {
                (void)mhi_send_cmd_wait(c, MHI_CMD_STOP_CHAN, c->xr[i].chan_id, "STOP_CHAN");
                c->xr[i].started = false;
            }
        }
        mhi_drain_ctrl_events(c, true);
    }

    /* Ask firmware to transition M0 -> M3 cleanly before reset */
    st = (r32(c, MHI_STATUS) & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;
    if (st == MHI_STATE_M0) {
        printf("[%5llu ms] Requesting MHI M0 -> M3...\n", elapsed_ms(c));
        mhi_set_state(c, MHI_STATE_M3);
        for (i = 0; i < 100; i++) {
            st = (r32(c, MHI_STATUS) & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;
            if (st == MHI_STATE_M3)
                break;
            Sleep(10);
        }
        printf("[%5llu ms] After M3 request: MHI state = 0x%x (%s)\n",
               elapsed_ms(c), st, mhi_state_name(st));
    }

    /* MHI reset (force=1) */
    mhi_set_state(c, MHI_STATE_RESET);
    (void)mhi_await_reset_clear(c, 500);

    /* sw_reset(power_on=false): clear vectors, clear dbg regs, SoC global reset, clear SYSERR */
    Sleep(100);
    w32(c, WCN_PCIE_TXVECDB, 0);
    w32(c, WCN_PCIE_TXVECSTATUS, 0);
    w32(c, WCN_PCIE_RXVECDB, 0);
    w32(c, WCN_PCIE_RXVECSTATUS, 0);

    (void)r32(c, WCN_PCIE_Q6_COOKIE_ADDR);
    (void)r32(c, WCN_WLAON_WARM_SW_ENTRY);
    Sleep(10);
    w32(c, WCN_WLAON_WARM_SW_ENTRY, 0);
    Sleep(10);
    (void)r32(c, WCN_WLAON_SOC_RESET_CAUSE_REG);

    /* Toggle PCIE_SOC_GLOBAL_RESET */
    {
        uint32_t g = r32(c, WCN_PCIE_SOC_GLOBAL_RESET);
        w32(c, WCN_PCIE_SOC_GLOBAL_RESET, g | WCN_PCIE_SOC_GLOBAL_RESET_V);
        (void)r32(c, WCN_PCIE_SOC_GLOBAL_RESET);
        Sleep(10);
        w32(c, WCN_PCIE_SOC_GLOBAL_RESET, g & ~WCN_PCIE_SOC_GLOBAL_RESET_V);
        (void)r32(c, WCN_PCIE_SOC_GLOBAL_RESET);
        Sleep(10);
    }

    /* Clear SYSERR if set after SoC global reset */
    {
        uint32_t ms = r32(c, MHI_STATUS);
        if (ms & MHI_STATUS_SYSERR_MASK) {
            mhi_set_state(c, MHI_STATE_RESET);
            (void)mhi_await_reset_clear(c, 500);
        }
        w32(c, c->bhi_off + BHI_INTVEC, 0);
    }

    /* Force kernel driver window cache resync after chip reset (two distinct windows) */
    (void)r32(c, WCN_UMAC_BASE);
    {
        uint32_t hwv = r32(c, WCN_TCSR_SOC_HW_VERSION);
        uint32_t ms  = r32(c, MHI_STATUS);
        uint32_t ee  = r32(c, c->bhi_off + BHI_EXECENV);
        printf("[%5llu ms] Post-powerdown verify: TCSR_HW=0x%08x MHI_STATUS=0x%08x EE=0x%x(%s)\n",
               elapsed_ms(c), hwv, ms, ee, ee_name(ee));
    }
}

static void free_all_dma(m2a_ctx_t *c)
{
    for (uint32_t i = 0; i < c->amss_nseg; i++)
        dma_free(c, &c->amss_segs[i]);
    c->amss_nseg = 0;
    dma_free(c, &c->amss_vec);

    for (uint32_t i = 0; i < c->rddm_nseg; i++)
        dma_free(c, &c->rddm_segs[i]);
    c->rddm_nseg = 0;
    dma_free(c, &c->rddm_vec);

    dma_free(c, &c->xr[1].dma);
    dma_free(c, &c->xr[0].dma);
    dma_free(c, &c->cr.dma);
    dma_free(c, &c->er[1].dma);
    dma_free(c, &c->er[0].dma);
    dma_free(c, &c->cmd_ctxt_dma);
    dma_free(c, &c->event_ctxt_dma);
    dma_free(c, &c->chan_ctxt_dma);
}

static uint8_t *read_entire_file(const char *path, size_t *out_len)
{
    FILE *f = NULL;
    long sz;
    uint8_t *buf;

    if (fopen_s(&f, path, "rb") != 0 || !f) {
        fprintf(stderr, "ERR: cannot open firmware file: %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);

    buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

int main(int argc, char **argv)
{
    const char *fw_path = ".\\firmware\\amss.bin";
    bool skip_init_reset = false;
    bool test_channels = true;
    bool do_powerdown = true;
    bool do_rddm = true;
    uint8_t *fw_data = NULL;
    size_t fw_len = 0;
    m2a_ctx_t ctx;
    DWORD ret = 0;
    int exit_code = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fw") == 0 && i + 1 < argc) {
            fw_path = argv[++i];
        } else if (strcmp(argv[i], "--skip-init-reset") == 0) {
            skip_init_reset = true;
        } else if (strcmp(argv[i], "--no-channels") == 0) {
            test_channels = false;
        } else if (strcmp(argv[i], "--no-powerdown") == 0) {
            do_powerdown = false;
        } else if (strcmp(argv[i], "--no-rddm") == 0) {
            do_rddm = false;
        } else {
            printf("Usage: m2a_boot.exe [--fw path] [--skip-init-reset] [--no-channels] [--no-powerdown] [--no-rddm]\n");
            return 2;
        }
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.t0_ms = now_ms();
    ctx.dev = INVALID_HANDLE_VALUE;
    ctx.ev_ee = 0xFFFFFFFFUL;
    ctx.ev_mhi_state = 0xFFFFFFFFUL;

    fw_data = read_entire_file(fw_path, &fw_len);
    if (!fw_data)
        return 1;
    printf("[%5llu ms] Loaded firmware %s (%zu bytes)\n", elapsed_ms(&ctx), fw_path, fw_len);

    ctx.dev = CreateFileW(L"\\\\.\\WcnMon", GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (ctx.dev == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "ERR: CreateFile(\\\\.\\WcnMon) failed gle=%lu (is wcnmon bound?)\n",
                GetLastError());
        free(fw_data);
        return 1;
    }

    if (!DeviceIoControl(ctx.dev, IOCTL_WCNMON_GET_PCI_INFO,
                         NULL, 0, &ctx.pci, sizeof(ctx.pci), &ret, NULL)) {
        fprintf(stderr, "ERR: GET_PCI_INFO failed gle=%lu\n", GetLastError());
        goto cleanup;
    }

    printf("[%5llu ms] Connected \\\\.\\WcnMon drvVer=%lu ID=%04x:%04x BAR0=0x%llx(0x%x) IRQmode=%lu vecs=%lu\n",
           elapsed_ms(&ctx), ctx.pci.DriverVersion, ctx.pci.VendorId, ctx.pci.DeviceId,
           ctx.pci.Bar0Phys, ctx.pci.Bar0Length, ctx.pci.IrqMode, ctx.pci.MsiVectorCount);

    if (ctx.pci.DriverVersion < 2 || ctx.pci.VendorId != 0x17CB || ctx.pci.DeviceId != 0x1107) {
        fprintf(stderr, "ERR: unexpected driver/device!\n");
        goto cleanup;
    }

    /* Register IRQ wakeup event */
    ctx.irq_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (ctx.irq_event) {
        WCNMON_IRQ_EVENT_REQ evreq;
        evreq.EventHandle = (ULONGLONG)(uintptr_t)ctx.irq_event;
        if (!DeviceIoControl(ctx.dev, IOCTL_WCNMON_REGISTER_IRQ_EVENT,
                             &evreq, sizeof(evreq), NULL, 0, &ret, NULL)) {
            fprintf(stderr, "WARN: REGISTER_IRQ_EVENT failed gle=%lu\n", GetLastError());
        }
    }
    /* Capture baseline IRQ counts */
    (void)poll_irqs(&ctx, false);

    /* Allocate MHI contexts and rings (<4GB) */
    if (!mhi_alloc_rings(&ctx))
        goto cleanup;

    /* Power-up sequence: sw_reset(true) + disable ASPM */
    if (!skip_init_reset) {
        printf("[%5llu ms] Running kernel IOCTL_WCNMON_RESET_CHIP (power_on sw_reset)...\n",
               elapsed_ms(&ctx));
        Sleep(100);
        if (!DeviceIoControl(ctx.dev, IOCTL_WCNMON_RESET_CHIP,
                             NULL, 0, NULL, 0, &ret, NULL)) {
            fprintf(stderr, "ERR: IOCTL_WCNMON_RESET_CHIP failed gle=%lu\n", GetLastError());
            goto cleanup;
        }
    } else {
        printf("[%5llu ms] Skipping initial RESET_CHIP (--skip-init-reset)\n", elapsed_ms(&ctx));
    }

    /* Ensure ASPM L0s/L1 are disabled during firmware download */
    if (ctx.pci.PcieCapOffset != 0) {
        uint32_t lctl = 0;
        if (cfg_read(&ctx, ctx.pci.PcieCapOffset + 0x10U, 2, &lctl)) {
            ctx.saved_lctl = (uint16_t)lctl;
            if ((lctl & 0x0003U) != 0) {
                ctx.aspm_saved = true;
                (void)cfg_write(&ctx, ctx.pci.PcieCapOffset + 0x10U, 2, lctl & ~0x0003U);
                printf("[%5llu ms] Disabled PCIe ASPM: 0x%04x -> 0x%04x\n",
                       elapsed_ms(&ctx), lctl, lctl & ~0x0003U);
            } else {
                printf("[%5llu ms] PCIe Link Control=0x%04x (ASPM already off)\n",
                       elapsed_ms(&ctx), lctl);
            }
        }
    }

    /* Populate MHI device contexts in DMA memory */
    mhi_init_dev_ctxt(&ctx);

    ctx.bhi_off  = r32(&ctx, MHI_BHI_OFFSET);
    ctx.bhie_off = r32(&ctx, MHI_BHIE_OFFSET);
    printf("[%5llu ms] MHI headers: VER=0x%08x BHI=0x%x BHIE=0x%x STATUS=0x%08x EE=0x%x(%s)\n",
           elapsed_ms(&ctx),
           r32(&ctx, MHI_VER), ctx.bhi_off, ctx.bhie_off,
           r32(&ctx, MHI_STATUS),
           r32(&ctx, ctx.bhi_off + BHI_EXECENV),
           ee_name(r32(&ctx, ctx.bhi_off + BHI_EXECENV)));

    if (ctx.bhi_off == 0 || ctx.bhie_off == 0 ||
        ctx.bhi_off >= ctx.pci.Bar0Length || ctx.bhie_off >= ctx.pci.Bar0Length) {
        fprintf(stderr, "ERR: invalid BHI/BHIE offsets!\n");
        goto cleanup;
    }

    /* Clean BHIE RX registers */
    for (uint32_t off = BHIE_RXVECADDR_LOW; off < BHIE_RXVECSTATUS - 4; off += 4)
        w32(&ctx, ctx.bhie_off + off, 0);

    if (do_rddm)
        mhi_prepare_rddm(&ctx);

    /* Program BHI INTVEC = 0 (MSI vector 0) */
    w32(&ctx, ctx.bhi_off + BHI_INTVEC, 0);

    ctx.ee = r32(&ctx, ctx.bhi_off + BHI_EXECENV);
    ctx.mhi_state = (r32(&ctx, MHI_STATUS) & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;

    if (ctx.mhi_state == MHI_STATE_SYS_ERR) {
        printf("[%5llu ms] MHI in SYS_ERR, issuing MHI_CTRL reset...\n", elapsed_ms(&ctx));
        mhi_set_state(&ctx, MHI_STATE_RESET);
        if (!mhi_await_reset_clear(&ctx, 500))
            goto cleanup;
        w32(&ctx, ctx.bhi_off + BHI_INTVEC, 0);
        ctx.ee = r32(&ctx, ctx.bhi_off + BHI_EXECENV);
        ctx.mhi_state = (r32(&ctx, MHI_STATUS) & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;
    }

    if (ctx.ee != MHI_EE_PBL && ctx.ee != MHI_EE_PTHRU && ctx.ee != MHI_EE_EDL) {
        fprintf(stderr, "[%5llu ms] ERR: expected PBL EE, got 0x%x (%s)\n",
                elapsed_ms(&ctx), ctx.ee, ee_name(ctx.ee));
        goto powerdown;
    }

    /* Stage 1 & 2: BHI (SBL) -> READY -> MMIO -> M0 + SBL */
    if (!load_bhi_and_enter_sbl_m0(&ctx, fw_data, fw_len))
        goto powerdown;

    /* Stage 3: BHIe (full amss.bin) -> AMSS (MISSION_MODE) */
    if (!load_bhie_and_enter_amss(&ctx, fw_data, fw_len))
        goto powerdown;

    /* Stage 3b: Optional MHI IPCR channel 20/21 start test */
    if (test_channels) {
        if (!test_ipcr_channels(&ctx)) {
            fprintf(stderr, "[%5llu ms] WARN: IPCR channel start check failed (AMSS boot itself succeeded)\n",
                    elapsed_ms(&ctx));
        } else {
            printf("[%5llu ms] *** BONUS: MHI IPCR CHANNELS 20/21 STARTED SUCCESSFULLY! ***\n",
                   elapsed_ms(&ctx));
        }
    }

    /* Print final MSI summary */
    (void)poll_irqs(&ctx, false);
    printf("[%5llu ms] MSI summary (total=%llu):", elapsed_ms(&ctx), ctx.irq_total_fired);
    for (uint32_t i = 0; i < 16; i++) {
        if (ctx.irq_counts[i] > 0)
            printf(" vec[%u]=%lu", i, ctx.irq_counts[i]);
    }
    printf("\n");

    exit_code = 0;

powerdown:
    if (do_powerdown) {
        mhi_power_down(&ctx);
    } else {
        printf("[%5llu ms] Leaving chip running (--no-powerdown); note: DMA buffers freed on exit!\n",
               elapsed_ms(&ctx));
    }

cleanup:
    if (ctx.irq_event) {
        WCNMON_IRQ_EVENT_REQ evreq = { 0 };
        (void)DeviceIoControl(ctx.dev, IOCTL_WCNMON_REGISTER_IRQ_EVENT,
                              &evreq, sizeof(evreq), NULL, 0, &ret, NULL);
        CloseHandle(ctx.irq_event);
    }
    free_all_dma(&ctx);
    if (ctx.dev != INVALID_HANDLE_VALUE)
        CloseHandle(ctx.dev);
    free(fw_data);

    printf("[%5llu ms] m2a_boot exiting with code %d\n", elapsed_ms(&ctx), exit_code);
    return exit_code;
}
