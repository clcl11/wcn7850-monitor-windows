/* wcn_mhi.c - WCN7850 user-mode MHI / BHI / BHIe / IPCR transport implementation */

#include "wcn_mhi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>

/* ---- BHI / BHIe / TRE constants ---- */

#define BHI_IMGADDR_LOW                0x08UL
#define BHI_IMGADDR_HIGH               0x0CUL
#define BHI_IMGSIZE                    0x10UL
#define BHI_IMGTXDB                    0x18UL
#define BHI_INTVEC                     0x20UL

#define BHI_TXDB_SEQNUM_MASK           0x3FFFFFFFUL
#define BHI_STATUS_MASK                0xC0000000UL
#define BHI_STATUS_SHFT                30
#define BHI_STATUS_SUCCESS             0x2U
#define BHI_STATUS_ERROR               0x3U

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
#define BHIE_STATUS_XFER_COMPL         0x2U
#define BHIE_STATUS_ERROR              0x3U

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

#define MHI_CMD_STOP_CHAN              17U
#define MHI_CMD_START_CHAN             18U

#define MHI_PKT_TYPE_STATE_CHANGE      0x20U
#define MHI_PKT_TYPE_CMD_COMPLETION    0x21U
#define MHI_PKT_TYPE_TX_EVENT          0x22U
#define MHI_PKT_TYPE_EE_EVENT          0x40U

#define MHI_EV_CC_INVALID              0x0U
#define MHI_EV_CC_SUCCESS              0x1U
#define MHI_EV_CC_EOT                  0x2U

#define MHI_TRE1_DATA_IEOT             (1UL << 9)
#define MHI_TRE1_DATA_BEI              (1UL << 10)
#define MHI_TRE1_DATA_TYPE_TRANSFER    (0x2UL << 16)

/* ---- Helpers ---- */

uint64_t wcn_now_ms(void)
{
    return GetTickCount64();
}

uint64_t wcn_elapsed_ms(const wcn_mhi_ctx_t *c)
{
    return wcn_now_ms() - c->t0_ms;
}

const char *wcn_ee_name(uint32_t ee)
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

const char *wcn_mhi_state_name(uint32_t st)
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

uint8_t *wcn_read_file(const char *path, size_t *out_len)
{
    FILE *f = NULL;
    long sz;
    uint8_t *buf;

    if (fopen_s(&f, path, "rb") != 0 || !f) {
        fprintf(stderr, "ERR: cannot open file: %s\n", path);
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

/* ---- IOCTL wrappers ---- */

bool wcn_reg_read32(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t *val)
{
    WCNMON_REG_RW rw = { offset, 0 };
    DWORD ret = 0;
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_READ_REG,
                         &rw, sizeof(rw), &rw, sizeof(rw), &ret, NULL)) {
        fprintf(stderr, "[%5llu ms] ERR: READ_REG(0x%08x) gle=%lu\n",
                wcn_elapsed_ms(c), offset, GetLastError());
        *val = 0xFFFFFFFFUL;
        return false;
    }
    *val = rw.Value;
    return true;
}

uint32_t wcn_r32(wcn_mhi_ctx_t *c, uint32_t offset)
{
    uint32_t v = 0xFFFFFFFFUL;
    (void)wcn_reg_read32(c, offset, &v);
    return v;
}

bool wcn_w32(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t val)
{
    WCNMON_REG_RW rw = { offset, val };
    DWORD ret = 0;
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_WRITE_REG,
                         &rw, sizeof(rw), &rw, sizeof(rw), &ret, NULL)) {
        fprintf(stderr, "[%5llu ms] ERR: WRITE_REG(0x%08x, 0x%08x) gle=%lu\n",
                wcn_elapsed_ms(c), offset, val, GetLastError());
        return false;
    }
    return true;
}

bool wcn_cfg_read(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t len, uint32_t *val)
{
    WCNMON_CFG_RW cfg = { offset, len, 0 };
    DWORD ret = 0;
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_READ_CFG,
                         &cfg, sizeof(cfg), &cfg, sizeof(cfg), &ret, NULL))
        return false;
    *val = cfg.Value;
    return true;
}

bool wcn_cfg_write(wcn_mhi_ctx_t *c, uint32_t offset, uint32_t len, uint32_t val)
{
    WCNMON_CFG_RW cfg = { offset, len, val };
    DWORD ret = 0;
    return DeviceIoControl(c->dev, IOCTL_WCNMON_WRITE_CFG,
                           &cfg, sizeof(cfg), &cfg, sizeof(cfg), &ret, NULL) != FALSE;
}

bool wcn_dma_alloc(wcn_mhi_ctx_t *c, uint32_t size, uint32_t align,
                   uint64_t max_phys, wcn_dma_buf_t *out)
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
        fprintf(stderr, "[%5llu ms] ERR: DMA_ALLOC(size=0x%x align=0x%x max=0x%llx) gle=%lu\n",
                wcn_elapsed_ms(c), size, align, max_phys, GetLastError());
        return false;
    }

    out->handle_id = resp.HandleId;
    out->size = resp.ActualSize;
    out->phys = resp.PhysAddr;
    out->va = (void *)(uintptr_t)resp.UserVa;
    memset(out->va, 0, out->size);
    return true;
}

void wcn_dma_free(wcn_mhi_ctx_t *c, wcn_dma_buf_t *buf)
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

uint64_t wcn_poll_irqs(wcn_mhi_ctx_t *c, bool verbose)
{
    WCNMON_IRQ_STATUS st;
    DWORD ret = 0;
    memset(&st, 0, sizeof(st));
    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_GET_IRQ_STATUS,
                         NULL, 0, &st, sizeof(st), &ret, NULL))
        return 0;

    for (uint32_t i = 0; i < WCNMON_MAX_MSI_VECTORS; i++) {
        if (st.Counts[i] != c->irq_counts[i]) {
            ULONG delta = st.Counts[i] - c->irq_counts[i];
            c->irq_counts[i] = st.Counts[i];
            c->irq_total_fired += delta;
            if (verbose) {
                printf("[%5llu ms] MSI vec[%u] (+%lu, total=%lu)\n",
                       wcn_elapsed_ms(c), i, delta, st.Counts[i]);
            }
        }
    }
    return st.PendingMask;
}

/* ---- Internal MHI helpers ---- */

static void mhi_ring_doorbell(wcn_mhi_ctx_t *c, uint32_t db_addr, uint64_t val)
{
    MemoryBarrier();
    wcn_w32(c, db_addr + 4, (uint32_t)(val >> 32));
    wcn_w32(c, db_addr, (uint32_t)(val & 0xFFFFFFFFULL));
}

static void mhi_device_wake(wcn_mhi_ctx_t *c)
{
    if (c->wake_db != 0)
        mhi_ring_doorbell(c, c->wake_db, 1ULL);
}

static void mhi_device_zzz(wcn_mhi_ctx_t *c)
{
    if (c->wake_db != 0)
        mhi_ring_doorbell(c, c->wake_db, 0ULL);
}

static void mhi_set_state(wcn_mhi_ctx_t *c, uint32_t state)
{
    uint32_t reg = wcn_r32(c, MHI_CTRL);
    if (state != MHI_STATE_RESET) {
        reg &= ~MHI_CTRL_MHISTATE_MASK;
        reg |= (state << MHI_CTRL_MHISTATE_SHFT) & MHI_CTRL_MHISTATE_MASK;
    } else {
        reg |= MHI_CTRL_RESET_MASK;
    }
    wcn_w32(c, MHI_CTRL, reg);
}

static bool mhi_await_reset_clear(wcn_mhi_ctx_t *c, uint32_t timeout_ms)
{
    uint64_t deadline = wcn_now_ms() + timeout_ms;
    while (wcn_now_ms() < deadline) {
        if ((wcn_r32(c, MHI_CTRL) & MHI_CTRL_RESET_MASK) == 0)
            return true;
        Sleep(10);
    }
    fprintf(stderr, "[%5llu ms] WARN: MHI_CTRL reset did not clear (0x%08x)\n",
            wcn_elapsed_ms(c), wcn_r32(c, MHI_CTRL));
    return false;
}

static bool mhi_alloc_rings(wcn_mhi_ctx_t *c)
{
    const uint64_t lim32 = 0xFFFFFFFFULL;

    if (!wcn_dma_alloc(c, WCN7850_MAX_CHANNELS * sizeof(mhi_chan_ctxt_t), 4096, lim32, &c->chan_ctxt_dma))
        return false;
    if (!wcn_dma_alloc(c, WCN7850_NUM_EVENT_RINGS * sizeof(mhi_event_ctxt_t), 4096, lim32, &c->event_ctxt_dma))
        return false;
    if (!wcn_dma_alloc(c, sizeof(mhi_cmd_ctxt_t), 4096, lim32, &c->cmd_ctxt_dma))
        return false;

    c->er[0].num_elements = WCN7850_ER0_ELEMENTS;
    c->er[0].msivec = 1;
    c->er[0].intmod_ms = 0;
    if (!wcn_dma_alloc(c, WCN7850_ER0_ELEMENTS * sizeof(mhi_ring_element_t), 4096, lim32, &c->er[0].dma))
        return false;

    c->er[1].num_elements = WCN7850_ER1_ELEMENTS;
    c->er[1].msivec = 2;
    c->er[1].intmod_ms = 1;
    if (!wcn_dma_alloc(c, WCN7850_ER1_ELEMENTS * sizeof(mhi_ring_element_t), 4096, lim32, &c->er[1].dma))
        return false;

    c->cr.num_elements = WCN7850_CMD_ELEMENTS;
    if (!wcn_dma_alloc(c, WCN7850_CMD_ELEMENTS * sizeof(mhi_ring_element_t), 4096, lim32, &c->cr.dma))
        return false;

    /* IPCR ch 20 outbound (TX) + 512KB data pool (64 x 8KB) */
    c->xr[0].chan_id = 20;
    c->xr[0].direction = MHI_CHAN_TYPE_OUTBOUND;
    c->xr[0].er_index = 1;
    c->xr[0].num_elements = WCN7850_XFER_ELEMENTS;
    if (!wcn_dma_alloc(c, WCN7850_XFER_ELEMENTS * sizeof(mhi_ring_element_t), 4096, lim32, &c->xr[0].dma))
        return false;
    if (!wcn_dma_alloc(c, WCN7850_XFER_ELEMENTS * WCN7850_IPCR_BUF_SIZE, 4096, lim32, &c->xr[0].data_pool))
        return false;

    /* IPCR ch 21 inbound (RX) + 512KB data pool (64 x 8KB) */
    c->xr[1].chan_id = 21;
    c->xr[1].direction = MHI_CHAN_TYPE_INBOUND;
    c->xr[1].er_index = 1;
    c->xr[1].num_elements = WCN7850_XFER_ELEMENTS;
    if (!wcn_dma_alloc(c, WCN7850_XFER_ELEMENTS * sizeof(mhi_ring_element_t), 4096, lim32, &c->xr[1].dma))
        return false;
    if (!wcn_dma_alloc(c, WCN7850_XFER_ELEMENTS * WCN7850_IPCR_BUF_SIZE, 4096, lim32, &c->xr[1].data_pool))
        return false;

    return true;
}

static void mhi_init_dev_ctxt(wcn_mhi_ctx_t *c)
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
        wcn_xfer_ring_t *xr = &c->xr[i];
        volatile mhi_chan_ctxt_t *cc = &cbase[xr->chan_id];
        cc->chtype = xr->direction;
        cc->erindex = xr->er_index;
        xr->ctxt = cc;
        xr->rp = xr->dma.phys;
        xr->wp = xr->dma.phys;
        xr->queued = 0;
        xr->started = false;
    }

    memset(c->event_ctxt_dma.va, 0, c->event_ctxt_dma.size);
    for (uint32_t i = 0; i < WCN7850_NUM_EVENT_RINGS; i++) {
        wcn_event_ring_t *er = &c->er[i];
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

static bool mhi_init_mmio_and_enter_m0(wcn_mhi_ctx_t *c)
{
    uint32_t cfg;

    if (!mhi_await_reset_clear(c, 200))
        return false;

    c->chdboff = wcn_r32(c, MHI_CHDBOFF);
    c->erdboff = wcn_r32(c, MHI_ERDBOFF);
    c->wake_db = c->chdboff + 8U * MHI_DEV_WAKE_DB;
    c->xr[0].db_addr = c->chdboff + 8U * c->xr[0].chan_id;
    c->xr[1].db_addr = c->chdboff + 8U * c->xr[1].chan_id;
    c->er[0].db_addr = c->erdboff + 8U * 0U;
    c->er[1].db_addr = c->erdboff + 8U * 1U;

    if (c->chdboff == 0 || c->chdboff >= c->pci.Bar0Length ||
        c->erdboff == 0 || c->erdboff >= c->pci.Bar0Length) {
        fprintf(stderr, "[%5llu ms] ERR: invalid CHDBOFF=0x%x ERDBOFF=0x%x\n",
                wcn_elapsed_ms(c), c->chdboff, c->erdboff);
        return false;
    }

    wcn_w32(c, MHI_CCABAP_HIGHER, (uint32_t)(c->chan_ctxt_dma.phys >> 32));
    wcn_w32(c, MHI_CCABAP_LOWER,  (uint32_t)(c->chan_ctxt_dma.phys & 0xFFFFFFFFULL));
    wcn_w32(c, MHI_ECABAP_HIGHER, (uint32_t)(c->event_ctxt_dma.phys >> 32));
    wcn_w32(c, MHI_ECABAP_LOWER,  (uint32_t)(c->event_ctxt_dma.phys & 0xFFFFFFFFULL));
    wcn_w32(c, MHI_CRCBAP_HIGHER, (uint32_t)(c->cmd_ctxt_dma.phys >> 32));
    wcn_w32(c, MHI_CRCBAP_LOWER,  (uint32_t)(c->cmd_ctxt_dma.phys & 0xFFFFFFFFULL));

    wcn_w32(c, MHI_CTRLBASE_HIGHER, 0);
    wcn_w32(c, MHI_CTRLBASE_LOWER,  0);
    wcn_w32(c, MHI_DATABASE_HIGHER, 0);
    wcn_w32(c, MHI_DATABASE_LOWER,  0);
    wcn_w32(c, MHI_CTRLLIMIT_HIGHER, 0x0000000FUL);
    wcn_w32(c, MHI_CTRLLIMIT_LOWER,  0xFFFFFFFFUL);
    wcn_w32(c, MHI_DATALIMIT_HIGHER, 0x0000000FUL);
    wcn_w32(c, MHI_DATALIMIT_LOWER,  0xFFFFFFFFUL);

    cfg = wcn_r32(c, MHI_CFG);
    cfg &= ~(MHI_CFG_NER_MASK | MHI_CFG_NHWER_MASK);
    cfg |= (WCN7850_NUM_EVENT_RINGS << MHI_CFG_NER_SHFT);
    wcn_w32(c, MHI_CFG, cfg);

    for (uint32_t i = 0; i < WCN7850_NUM_EVENT_RINGS; i++)
        mhi_ring_doorbell(c, c->er[i].db_addr, c->er[i].wp);

    c->mmio_initialized = true;
    mhi_set_state(c, MHI_STATE_M0);
    return true;
}

static void mhi_drain_ctrl_events(wcn_mhi_ctx_t *c, bool flush_only)
{
    wcn_event_ring_t *er = &c->er[0];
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

        uint32_t ev_code = (tre0 >> 24) & 0xFFU;
        uint32_t ev_type = (tre1 >> 16) & 0xFFU;

        if (!flush_only) {
            switch (ev_type) {
            case MHI_PKT_TYPE_STATE_CHANGE:
                printf("[%5llu ms] MHI ER0 STATE -> %s (0x%x)\n",
                       wcn_elapsed_ms(c), wcn_mhi_state_name(ev_code), ev_code);
                c->ev_mhi_state = ev_code;
                if (ev_code == MHI_STATE_M0 && !c->m0_announced) {
                    c->m0_announced = true;
                    mhi_device_wake(c);
                    for (uint32_t i = 0; i < WCN7850_NUM_EVENT_RINGS; i++)
                        mhi_ring_doorbell(c, c->er[i].db_addr, c->er[i].wp);
                    mhi_device_zzz(c);
                } else if (ev_code == MHI_STATE_M1) {
                    mhi_set_state(c, MHI_STATE_M2);
                } else if (ev_code == MHI_STATE_SYS_ERR) {
                    c->fatal_error = true;
                }
                break;

            case MHI_PKT_TYPE_EE_EVENT:
                printf("[%5llu ms] MHI ER0 EE -> %s (0x%x)\n",
                       wcn_elapsed_ms(c), wcn_ee_name(ev_code), ev_code);
                c->ev_ee = ev_code;
                if (ev_code == MHI_EE_RDDM)
                    c->fatal_error = true;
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

/* ---- Drain MHI Event Ring 1 (Data / IPCR TX & RX completions) ---- */

static void mhi_handle_tx_event(wcn_mhi_ctx_t *c, uint64_t ptr, uint32_t tre0, uint32_t tre1)
{
    uint32_t evlen = tre0 & 0xFFFFU;
    uint32_t code  = (tre0 >> 24) & 0xFFU;
    uint32_t chid  = (tre1 >> 24) & 0xFFU;
    wcn_xfer_ring_t *xr = NULL;

    if (code != MHI_EV_CC_EOT) {
        printf("[%5llu ms] MHI ER1 ch=%u non-EOT code=0x%x\n", wcn_elapsed_ms(c), chid, code);
        return;
    }

    for (uint32_t i = 0; i < 2; i++) {
        if (c->xr[i].chan_id == chid) {
            xr = &c->xr[i];
            break;
        }
    }
    if (!xr)
        return;

    uint64_t base = xr->dma.phys;
    uint64_t rlen = (uint64_t)xr->num_elements * sizeof(mhi_ring_element_t);
    uint64_t evrp = ptr;
    uint64_t stop_rp;

    if (evrp < base || evrp >= base + rlen)
        return;

    stop_rp = (evrp + sizeof(mhi_ring_element_t) >= base + rlen)
        ? base : (evrp + sizeof(mhi_ring_element_t));

    while (xr->rp != stop_rp) {
        uint32_t slot = (uint32_t)((xr->rp - base) / sizeof(mhi_ring_element_t));
        volatile mhi_ring_element_t *xe =
            (volatile mhi_ring_element_t *)((uint8_t *)xr->dma.va + (xr->rp - base));

        if (xr->direction == MHI_CHAN_TYPE_INBOUND) {
            uint8_t *buf_va = (uint8_t *)xr->data_pool.va + ((size_t)slot * WCN7850_IPCR_BUF_SIZE);
            uint64_t buf_pa = xr->data_pool.phys + ((uint64_t)slot * WCN7850_IPCR_BUF_SIZE);
            uint32_t pkt_len = (xr->rp == evrp) ? evlen : WCN7850_IPCR_BUF_SIZE;

            MemoryBarrier();
            c->ipcr_rx_pkts++;
            if (c->rx_cb && pkt_len > 0 && pkt_len <= WCN7850_IPCR_BUF_SIZE) {
                /* Copy to a stack/temp buffer before recycling slot, in case callback triggers send/poll */
                uint8_t tmp[WCN7850_IPCR_BUF_SIZE];
                memcpy(tmp, buf_va, pkt_len);

                /* Refill this slot immediately */
                xe->ptr = buf_pa;
                xe->dword[0] = WCN7850_IPCR_BUF_SIZE;
                xe->dword[1] = MHI_TRE1_DATA_IEOT | MHI_TRE1_DATA_BEI | MHI_TRE1_DATA_TYPE_TRANSFER;

                if (xr->wp + sizeof(mhi_ring_element_t) >= base + rlen)
                    xr->wp = base;
                else
                    xr->wp += sizeof(mhi_ring_element_t);

                if (xr->rp + sizeof(mhi_ring_element_t) >= base + rlen)
                    xr->rp = base;
                else
                    xr->rp += sizeof(mhi_ring_element_t);

                /* Update inbound doorbell BEFORE calling callback so hardware stays fed */
                xr->ctxt->wp = xr->wp;
                mhi_ring_doorbell(c, xr->db_addr, xr->wp);

                c->rx_cb(c->rx_cb_ctx, tmp, pkt_len);
                continue;
            } else {
                xe->ptr = buf_pa;
                xe->dword[0] = WCN7850_IPCR_BUF_SIZE;
                xe->dword[1] = MHI_TRE1_DATA_IEOT | MHI_TRE1_DATA_BEI | MHI_TRE1_DATA_TYPE_TRANSFER;
                if (xr->wp + sizeof(mhi_ring_element_t) >= base + rlen)
                    xr->wp = base;
                else
                    xr->wp += sizeof(mhi_ring_element_t);
            }
        } else {
            /* Outbound TX completion */
            if (xr->queued > 0)
                xr->queued--;
        }

        if (xr->rp + sizeof(mhi_ring_element_t) >= base + rlen)
            xr->rp = base;
        else
            xr->rp += sizeof(mhi_ring_element_t);
    }

    if (xr->direction == MHI_CHAN_TYPE_INBOUND) {
        xr->ctxt->wp = xr->wp;
        mhi_ring_doorbell(c, xr->db_addr, xr->wp);
    }
}

static void mhi_drain_data_events(wcn_mhi_ctx_t *c, bool flush_only)
{
    wcn_event_ring_t *er = &c->er[1];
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
        uint32_t ev_type = (tre1 >> 16) & 0xFFU;

        if (er->rp + sizeof(mhi_ring_element_t) >= base + rlen)
            er->rp = base;
        else
            er->rp += sizeof(mhi_ring_element_t);

        if (er->wp + sizeof(mhi_ring_element_t) >= base + rlen)
            er->wp = base;
        else
            er->wp += sizeof(mhi_ring_element_t);

        progressed = true;

        if (!flush_only && ev_type == MHI_PKT_TYPE_TX_EVENT) {
            mhi_handle_tx_event(c, ptr, tre0, tre1);
        }
    }

    if (progressed) {
        er->ctxt->wp = er->wp;
        mhi_ring_doorbell(c, er->db_addr, er->wp);
    }
}

static bool mhi_send_cmd_wait(wcn_mhi_ctx_t *c, uint32_t cmd, uint32_t chan)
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

    deadline = wcn_now_ms() + 3000ULL;
    while (wcn_now_ms() < deadline) {
        WaitForSingleObject(c->irq_event, 5);
        wcn_poll_irqs(c, false);
        mhi_drain_ctrl_events(c, false);
        if (c->cmd_done && c->cmd_done_chan == chan)
            return (c->cmd_done_code == MHI_EV_CC_SUCCESS);
    }
    fprintf(stderr, "[%5llu ms] ERR: MHI cmd=%u ch=%u timed out\n", wcn_elapsed_ms(c), cmd, chan);
    return false;
}

static void mhi_prepare_rddm(wcn_mhi_ctx_t *c)
{
    uint32_t nseg = (WCN7850_RDDM_SIZE + WCN7850_BHIE_CHUNK_SIZE - 1) / WCN7850_BHIE_CHUNK_SIZE;
    uint32_t vec_size = nseg * (uint32_t)sizeof(bhi_vec_entry_t);
    uint32_t remain = WCN7850_RDDM_SIZE;
    bhi_vec_entry_t *vec;
    uint32_t seq, reg;

    if (nseg > WCN7850_MAX_BHIE_SEGS)
        return;
    if (!wcn_dma_alloc(c, vec_size, 4096, 0xFFFFFFFFULL, &c->rddm_vec))
        return;

    vec = (bhi_vec_entry_t *)c->rddm_vec.va;
    for (uint32_t i = 0; i < nseg; i++) {
        uint32_t chunk = (remain >= WCN7850_BHIE_CHUNK_SIZE) ? WCN7850_BHIE_CHUNK_SIZE : remain;
        if (!wcn_dma_alloc(c, chunk, 4096, 0, &c->rddm_segs[i])) {
            for (uint32_t j = 0; j < i; j++)
                wcn_dma_free(c, &c->rddm_segs[j]);
            wcn_dma_free(c, &c->rddm_vec);
            return;
        }
        vec[i].dma_addr = c->rddm_segs[i].phys;
        vec[i].size = chunk;
        remain -= chunk;
    }
    c->rddm_nseg = nseg;
    MemoryBarrier();

    wcn_w32(c, c->bhie_off + BHIE_RXVECADDR_HIGH, (uint32_t)(c->rddm_vec.phys >> 32));
    wcn_w32(c, c->bhie_off + BHIE_RXVECADDR_LOW,  (uint32_t)(c->rddm_vec.phys & 0xFFFFFFFFULL));
    wcn_w32(c, c->bhie_off + BHIE_RXVECSIZE,      vec_size);

    seq = (uint32_t)((wcn_now_ms() ^ 0x5A17U) & BHIE_SEQNUM_MASK);
    if (seq == 0) seq = 1;
    reg = wcn_r32(c, c->bhie_off + BHIE_RXVECDB);
    reg = (reg & ~BHIE_SEQNUM_MASK) | seq;
    wcn_w32(c, c->bhie_off + BHIE_RXVECDB, reg);
}

/* ---- Public lifecycle ---- */

bool wcn_mhi_open(wcn_mhi_ctx_t *c)
{
    DWORD ret = 0;

    memset(c, 0, sizeof(*c));
    c->t0_ms = wcn_now_ms();
    c->dev = INVALID_HANDLE_VALUE;
    c->ev_ee = 0xFFFFFFFFUL;
    c->ev_mhi_state = 0xFFFFFFFFUL;

    c->dev = CreateFileW(L"\\\\.\\WcnMon", GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (c->dev == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "ERR: CreateFile(\\\\.\\WcnMon) failed gle=%lu\n", GetLastError());
        return false;
    }

    if (!DeviceIoControl(c->dev, IOCTL_WCNMON_GET_PCI_INFO,
                         NULL, 0, &c->pci, sizeof(c->pci), &ret, NULL)) {
        fprintf(stderr, "ERR: GET_PCI_INFO failed gle=%lu\n", GetLastError());
        return false;
    }

    if (c->pci.DriverVersion < 2 || c->pci.VendorId != 0x17CB || c->pci.DeviceId != 0x1107) {
        fprintf(stderr, "ERR: unexpected driver/device (%04x:%04x v%lu)\n",
                c->pci.VendorId, c->pci.DeviceId, c->pci.DriverVersion);
        return false;
    }

    c->irq_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (c->irq_event) {
        WCNMON_IRQ_EVENT_REQ evreq = { (ULONGLONG)(uintptr_t)c->irq_event };
        (void)DeviceIoControl(c->dev, IOCTL_WCNMON_REGISTER_IRQ_EVENT,
                              &evreq, sizeof(evreq), NULL, 0, &ret, NULL);
    }
    (void)wcn_poll_irqs(c, false);

    printf("[%5llu ms] Connected \\\\.\\WcnMon %04x:%04x (subsys %04x:%04x) BAR0=0x%llx MSI=%lu vecs\n",
           wcn_elapsed_ms(c), c->pci.VendorId, c->pci.DeviceId,
           c->pci.SubsysVendorId, c->pci.SubsysDeviceId,
           c->pci.Bar0Phys, c->pci.MsiVectorCount);

    return mhi_alloc_rings(c);
}

bool wcn_mhi_boot_amss(wcn_mhi_ctx_t *c, const char *amss_path,
                       bool skip_init_reset, bool do_rddm)
{
    uint8_t *fw_data = NULL;
    size_t fw_len = 0;
    wcn_dma_buf_t sbl_dma;
    DWORD ret = 0;
    uint32_t seq, reg;
    uint64_t deadline;
    bool ok = false;

    memset(&sbl_dma, 0, sizeof(sbl_dma));
    fw_data = wcn_read_file(amss_path, &fw_len);
    if (!fw_data || fw_len < WCN7850_SBL_SIZE) {
        free(fw_data);
        return false;
    }

    /* Disable ASPM BEFORE RESET_CHIP so PCIe cannot be in L1/L1ss during HOT_RST/GLOBAL_RESET */
    if (c->pci.PcieCapOffset != 0) {
        uint32_t lctl = 0;
        if (wcn_cfg_read(c, c->pci.PcieCapOffset + 0x10U, 2, &lctl) && (lctl & 0x0003U)) {
            c->saved_lctl = (uint16_t)lctl;
            c->aspm_saved = true;
            (void)wcn_cfg_write(c, c->pci.PcieCapOffset + 0x10U, 2, lctl & ~0x0003U);
        }
    }

    if (!skip_init_reset) {
        uint32_t pre_ctrl = wcn_r32(c, MHI_CTRL);
        uint32_t pre_st   = wcn_r32(c, MHI_STATUS);
        if (pre_ctrl == 0xFFFFFFFFUL || pre_st == 0xFFFFFFFFUL) {
            fprintf(stderr, "[%5llu ms] ERR: PCIe link dead before RESET_CHIP (MHI_CTRL=%08x MHI_STATUS=%08x)\n",
                    wcn_elapsed_ms(c), pre_ctrl, pre_st);
            c->chip_wedged = true;
            c->fatal_error = true;
            free(fw_data);
            return false;
        }
        Sleep(100);
        if (!DeviceIoControl(c->dev, IOCTL_WCNMON_RESET_CHIP,
                             NULL, 0, NULL, 0, &ret, NULL)) {
            fprintf(stderr, "ERR: IOCTL_WCNMON_RESET_CHIP failed gle=%lu\n", GetLastError());
            free(fw_data);
            return false;
        }
        if ((wcn_r32(c, MHI_CTRL) & MHI_CTRL_RESET_MASK) != 0U) {
            if (!mhi_await_reset_clear(c, 500)) {
                c->bhi_off = wcn_r32(c, MHI_BHI_OFFSET);
                wcn_mhi_dump_fault_regs(c);
                fprintf(stderr, "[%5llu ms] ERR: MHI_CTRL reset stuck after RESET_CHIP - chip wedged (cold power-off required)\n",
                        wcn_elapsed_ms(c));
                c->chip_wedged = true;
                c->fatal_error = true;
                free(fw_data);
                return false;
            }
        }
    }

    mhi_init_dev_ctxt(c);

    c->bhi_off  = wcn_r32(c, MHI_BHI_OFFSET);
    c->bhie_off = wcn_r32(c, MHI_BHIE_OFFSET);
    if (c->bhi_off == 0 || c->bhie_off == 0 ||
        c->bhi_off >= c->pci.Bar0Length || c->bhie_off >= c->pci.Bar0Length) {
        fprintf(stderr, "ERR: invalid BHI/BHIE offsets (0x%x/0x%x)\n", c->bhi_off, c->bhie_off);
        free(fw_data);
        return false;
    }

    for (uint32_t off = BHIE_RXVECADDR_LOW; off < BHIE_RXVECSTATUS - 4; off += 4)
        wcn_w32(c, c->bhie_off + off, 0);

    if (do_rddm)
        mhi_prepare_rddm(c);

    wcn_w32(c, c->bhi_off + BHI_INTVEC, 0);

    c->ee = wcn_r32(c, c->bhi_off + BHI_EXECENV);
    c->mhi_state = (wcn_r32(c, MHI_STATUS) & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;
    if (c->mhi_state == MHI_STATE_SYS_ERR) {
        mhi_set_state(c, MHI_STATE_RESET);
        if (!mhi_await_reset_clear(c, 500)) {
            free(fw_data);
            return false;
        }
        wcn_w32(c, c->bhi_off + BHI_INTVEC, 0);
        c->ee = wcn_r32(c, c->bhi_off + BHI_EXECENV);
    }

    if (c->ee != MHI_EE_PBL && c->ee != MHI_EE_PTHRU && c->ee != MHI_EE_EDL) {
        fprintf(stderr, "ERR: expected PBL EE, got 0x%x\n", c->ee);
        free(fw_data);
        return false;
    }

    /* Stage 1 + 2: BHI 512KB SBL -> READY -> M0 + SBL */
    if (!wcn_dma_alloc(c, WCN7850_SBL_SIZE, 4096, 0xFFFFFFFFULL, &sbl_dma)) {
        free(fw_data);
        return false;
    }
    memcpy(sbl_dma.va, fw_data, WCN7850_SBL_SIZE);
    MemoryBarrier();

    wcn_w32(c, c->bhi_off + BHI_STATUS, 0);
    wcn_w32(c, c->bhi_off + BHI_IMGADDR_HIGH, (uint32_t)(sbl_dma.phys >> 32));
    wcn_w32(c, c->bhi_off + BHI_IMGADDR_LOW,  (uint32_t)(sbl_dma.phys & 0xFFFFFFFFULL));
    wcn_w32(c, c->bhi_off + BHI_IMGSIZE,      WCN7850_SBL_SIZE);
    seq = (uint32_t)((wcn_now_ms() ^ 0x13579U) & BHI_TXDB_SEQNUM_MASK);
    if (seq == 0) seq = 1;
    wcn_w32(c, c->bhi_off + BHI_IMGTXDB, seq);

    deadline = wcn_now_ms() + 8000ULL;
    while (wcn_now_ms() < deadline) {
        WaitForSingleObject(c->irq_event, 5);
        wcn_poll_irqs(c, false);

        uint32_t bhi_st = (wcn_r32(c, c->bhi_off + BHI_STATUS) & BHI_STATUS_MASK) >> BHI_STATUS_SHFT;
        uint32_t ee     = wcn_r32(c, c->bhi_off + BHI_EXECENV);
        uint32_t mhi_r  = wcn_r32(c, MHI_STATUS);
        uint32_t mhi_st = (mhi_r & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;

        c->ee = ee;
        c->mhi_state = mhi_st;

        if (bhi_st == BHI_STATUS_ERROR || ee == MHI_EE_RDDM || (mhi_r & MHI_STATUS_SYSERR_MASK)) {
            uint32_t errcode = wcn_r32(c, c->bhi_off + BHI_ERRCODE);
            c->last_bhi_errcode = errcode;
            c->fatal_error = true;
            fprintf(stderr, "[%5llu ms] ERR: BHI/SBL fault (st=%u ee=%x mhi=%08x err=%08x)\n",
                    wcn_elapsed_ms(c), bhi_st, ee, mhi_r, errcode);
            wcn_mhi_dump_fault_regs(c);
            if ((bhi_st == BHI_STATUS_ERROR && ee == MHI_EE_PBL && errcode != 0U) ||
                (wcn_r32(c, MHI_CTRL) & MHI_CTRL_RESET_MASK) != 0U) {
                c->chip_wedged = true;
            }
            wcn_dma_free(c, &sbl_dma);
            free(fw_data);
            return false;
        }

        if (!c->mmio_initialized && ((mhi_r & MHI_STATUS_READY_MASK) || mhi_st == MHI_STATE_READY)) {
            if (!mhi_init_mmio_and_enter_m0(c)) {
                wcn_dma_free(c, &sbl_dma);
                free(fw_data);
                return false;
            }
        }

        mhi_drain_ctrl_events(c, false);

        if (c->mmio_initialized &&
            (c->ee >= MHI_EE_SBL || c->ev_ee >= MHI_EE_SBL) &&
            (c->mhi_state == MHI_STATE_M0 || c->ev_mhi_state == MHI_STATE_M0)) {
            ok = true;
            break;
        }
    }
    wcn_dma_free(c, &sbl_dma);
    if (!ok) {
        fprintf(stderr, "[%5llu ms] ERR: SBL+M0 timeout (chip wedged; cold power-off required)\n",
                wcn_elapsed_ms(c));
        wcn_mhi_dump_fault_regs(c);
        c->chip_wedged = true;
        c->fatal_error = true;
        free(fw_data);
        return false;
    }

    /* Stage 3: BHIe full amss.bin -> AMSS (MISSION_MODE) */
    {
        uint32_t nseg = (uint32_t)((fw_len + WCN7850_BHIE_CHUNK_SIZE - 1) / WCN7850_BHIE_CHUNK_SIZE);
        uint32_t vec_size = nseg * (uint32_t)sizeof(bhi_vec_entry_t);
        bhi_vec_entry_t *vec;
        size_t offset = 0;
        bool xfer_done = false;

        if (nseg == 0 || nseg > WCN7850_MAX_BHIE_SEGS ||
            !wcn_dma_alloc(c, vec_size, 4096, 0xFFFFFFFFULL, &c->amss_vec)) {
            free(fw_data);
            return false;
        }

        vec = (bhi_vec_entry_t *)c->amss_vec.va;
        for (uint32_t i = 0; i < nseg; i++) {
            size_t rem = fw_len - offset;
            uint32_t chunk = (rem >= WCN7850_BHIE_CHUNK_SIZE) ? WCN7850_BHIE_CHUNK_SIZE : (uint32_t)rem;
            if (!wcn_dma_alloc(c, chunk, 4096, 0, &c->amss_segs[i])) {
                free(fw_data);
                return false;
            }
            memcpy(c->amss_segs[i].va, fw_data + offset, chunk);
            vec[i].dma_addr = c->amss_segs[i].phys;
            vec[i].size = chunk;
            offset += chunk;
            c->amss_nseg = i + 1;
        }
        MemoryBarrier();

        wcn_w32(c, c->bhie_off + BHIE_TXVECADDR_HIGH, (uint32_t)(c->amss_vec.phys >> 32));
        wcn_w32(c, c->bhie_off + BHIE_TXVECADDR_LOW,  (uint32_t)(c->amss_vec.phys & 0xFFFFFFFFULL));
        wcn_w32(c, c->bhie_off + BHIE_TXVECSIZE,      vec_size);

        seq = (uint32_t)((wcn_now_ms() ^ 0x2468AU) & BHIE_SEQNUM_MASK);
        if (seq == 0) seq = 1;
        reg = wcn_r32(c, c->bhie_off + BHIE_TXVECDB);
        reg = (reg & ~BHIE_SEQNUM_MASK) | seq;
        wcn_w32(c, c->bhie_off + BHIE_TXVECDB, reg);

        ok = false;
        deadline = wcn_now_ms() + 10000ULL;
        while (wcn_now_ms() < deadline) {
            WaitForSingleObject(c->irq_event, 5);
            wcn_poll_irqs(c, false);
            mhi_drain_ctrl_events(c, false);

            uint32_t tx_st = (wcn_r32(c, c->bhie_off + BHIE_TXVECSTATUS) & BHIE_STATUS_MASK) >> BHIE_STATUS_SHFT;
            uint32_t ee    = wcn_r32(c, c->bhi_off + BHI_EXECENV);
            uint32_t mhi_r = wcn_r32(c, MHI_STATUS);
            c->ee = ee;
            c->mhi_state = (mhi_r & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;

            if (tx_st == BHIE_STATUS_XFER_COMPL)
                xfer_done = true;
            if (tx_st == BHIE_STATUS_ERROR || ee == MHI_EE_RDDM || (mhi_r & MHI_STATUS_SYSERR_MASK)) {
                fprintf(stderr, "[%5llu ms] ERR: BHIe fault (tx_st=%u ee=%x mhi=%08x)\n",
                        wcn_elapsed_ms(c), tx_st, ee, mhi_r);
                break;
            }
            if (xfer_done && (ee == MHI_EE_AMSS || ee == MHI_EE_WFW ||
                              c->ev_ee == MHI_EE_AMSS || c->ev_ee == MHI_EE_WFW)) {
                ok = true;
                break;
            }
        }
    }

    free(fw_data);
    if (ok) {
        printf("[%5llu ms] MHI AMSS (MISSION_MODE) ready (%zu B loaded)\n",
               wcn_elapsed_ms(c), fw_len);
    } else {
        fprintf(stderr, "[%5llu ms] ERR: AMSS boot failed\n", wcn_elapsed_ms(c));
    }
    return ok;
}

bool wcn_mhi_start_ipcr(wcn_mhi_ctx_t *c, wcn_ipcr_rx_cb_t rx_cb, void *rx_ctx)
{
    c->rx_cb = rx_cb;
    c->rx_cb_ctx = rx_ctx;

    Sleep(10);
    mhi_device_wake(c);

    for (uint32_t i = 0; i < 2; i++) {
        wcn_xfer_ring_t *xr = &c->xr[i];
        uint64_t rlen = (uint64_t)xr->num_elements * sizeof(mhi_ring_element_t);
        uint32_t chcfg = xr->ctxt->chcfg;

        chcfg = (chcfg & ~MHI_CHAN_CTX_CHSTATE_MASK) | MHI_CHAN_CTX_CHSTATE_ENABLED;
        xr->ctxt->chcfg = chcfg;
        xr->rp = xr->wp = xr->dma.phys;
        xr->queued = 0;
        xr->ctxt->rbase = xr->dma.phys;
        xr->ctxt->rlen = rlen;
        xr->ctxt->rp = xr->rp;
        xr->ctxt->wp = xr->wp;
        MemoryBarrier();

        if (!mhi_send_cmd_wait(c, MHI_CMD_START_CHAN, xr->chan_id)) {
            mhi_device_zzz(c);
            return false;
        }
        xr->started = true;

        /* Pre-post inbound RX buffers on ch 21 (identical to OpenBSD qwz) */
        if (xr->direction == MHI_CHAN_TYPE_INBOUND) {
            uint64_t wp = xr->dma.phys;
            for (uint32_t slot = 0; slot < xr->num_elements; slot++) {
                volatile mhi_ring_element_t *e =
                    (volatile mhi_ring_element_t *)((uint8_t *)xr->dma.va +
                                                    ((size_t)slot * sizeof(mhi_ring_element_t)));
                uint64_t buf_pa = xr->data_pool.phys + ((uint64_t)slot * WCN7850_IPCR_BUF_SIZE);
                e->ptr = buf_pa;
                e->dword[0] = WCN7850_IPCR_BUF_SIZE;
                e->dword[1] = MHI_TRE1_DATA_IEOT | MHI_TRE1_DATA_BEI | MHI_TRE1_DATA_TYPE_TRANSFER;
                xr->wp = wp;
                wp += sizeof(mhi_ring_element_t);
            }
            xr->ctxt->wp = xr->wp;
            mhi_ring_doorbell(c, xr->db_addr, xr->wp);
        }
    }

    mhi_device_zzz(c);
    printf("[%5llu ms] MHI IPCR ch 20 (TX) & ch 21 (RX, 64x8KB posted) started\n",
           wcn_elapsed_ms(c));
    return true;
}

bool wcn_mhi_ipcr_send(wcn_mhi_ctx_t *c, const uint8_t *data, uint32_t len)
{
    wcn_xfer_ring_t *xr = &c->xr[0]; /* ch 20 outbound */
    uint64_t base = xr->dma.phys;
    uint64_t rlen = (uint64_t)xr->num_elements * sizeof(mhi_ring_element_t);
    uint32_t slot;
    uint8_t *buf_va;
    uint64_t buf_pa;
    volatile mhi_ring_element_t *e;

    if (!xr->started || len == 0 || len > WCN7850_IPCR_BUF_SIZE)
        return false;

    /* Drain TX completions if ring is nearly full */
    if (xr->queued >= xr->num_elements - 2) {
        mhi_drain_data_events(c, false);
        if (xr->queued >= xr->num_elements - 1) {
            fprintf(stderr, "[%5llu ms] ERR: IPCR TX ring full\n", wcn_elapsed_ms(c));
            return false;
        }
    }

    slot = (uint32_t)((xr->wp - base) / sizeof(mhi_ring_element_t));
    buf_va = (uint8_t *)xr->data_pool.va + ((size_t)slot * WCN7850_IPCR_BUF_SIZE);
    buf_pa = xr->data_pool.phys + ((uint64_t)slot * WCN7850_IPCR_BUF_SIZE);
    e = (volatile mhi_ring_element_t *)((uint8_t *)xr->dma.va + (xr->wp - base));

    memcpy(buf_va, data, len);
    MemoryBarrier();

    e->ptr = buf_pa;
    e->dword[0] = len & 0xFFFFU;
    e->dword[1] = MHI_TRE1_DATA_IEOT | MHI_TRE1_DATA_TYPE_TRANSFER;

    if (xr->wp + sizeof(mhi_ring_element_t) >= base + rlen)
        xr->wp = base;
    else
        xr->wp += sizeof(mhi_ring_element_t);
    xr->queued++;
    c->ipcr_tx_pkts++;

    xr->ctxt->wp = xr->wp;
    mhi_ring_doorbell(c, xr->db_addr, xr->wp);
    return true;
}

void wcn_mhi_poll(wcn_mhi_ctx_t *c, uint32_t wait_ms, bool verbose_irq)
{
    if (wait_ms > 0 && c->irq_event)
        WaitForSingleObject(c->irq_event, wait_ms);
    (void)wcn_poll_irqs(c, verbose_irq);
    mhi_drain_ctrl_events(c, false);
    mhi_drain_data_events(c, false);
}

void wcn_mhi_wake(wcn_mhi_ctx_t *c)
{
    mhi_device_wake(c);
}

void wcn_mhi_release(wcn_mhi_ctx_t *c)
{
    mhi_device_zzz(c);
}

void wcn_mhi_dump_fault_regs(wcn_mhi_ctx_t *c)
{
    uint32_t mhi_ctrl, mhi_st, reset_cause;

    if (!c || c->dev == INVALID_HANDLE_VALUE)
        return;

    mhi_ctrl    = wcn_r32(c, MHI_CTRL);
    mhi_st      = wcn_r32(c, MHI_STATUS);
    reset_cause = wcn_r32(c, WCN_WLAON_SOC_RESET_CAUSE_REG);

    if (c->bhi_off != 0U && c->bhi_off < c->pci.Bar0Length - 0x40U) {
        uint32_t ee   = wcn_r32(c, c->bhi_off + BHI_EXECENV);
        uint32_t bst  = wcn_r32(c, c->bhi_off + BHI_STATUS);
        uint32_t err  = wcn_r32(c, c->bhi_off + BHI_ERRCODE);
        uint32_t dbg1 = wcn_r32(c, c->bhi_off + BHI_ERRDBG1);
        uint32_t dbg2 = wcn_r32(c, c->bhi_off + BHI_ERRDBG2);
        uint32_t dbg3 = wcn_r32(c, c->bhi_off + BHI_ERRDBG3);
        fprintf(stderr,
                "[%5llu ms] FAULT REGS: MHI_CTRL=%08x MHI_ST=%08x EE=%08x BHI_ST=%08x "
                "ERR=%08x DBG=(%08x,%08x,%08x) RST_CAUSE=%08x\n",
                wcn_elapsed_ms(c), mhi_ctrl, mhi_st, ee, bst, err, dbg1, dbg2, dbg3, reset_cause);
    } else {
        fprintf(stderr,
                "[%5llu ms] FAULT REGS: MHI_CTRL=%08x MHI_ST=%08x RST_CAUSE=%08x\n",
                wcn_elapsed_ms(c), mhi_ctrl, mhi_st, reset_cause);
    }
}

void wcn_mhi_power_down(wcn_mhi_ctx_t *c)
{
    uint32_t st, i;

    if (c->dev == INVALID_HANDLE_VALUE)
        return;

    if (c->chip_wedged && !c->mmio_initialized) {
        fprintf(stderr,
                "[%5llu ms] WARN: Chip is already in wedged PBL/BHI fault state; "
                "skipping repeated SOC_GLOBAL_RESET (cold power-off recommended)\n",
                wcn_elapsed_ms(c));
        if (c->aspm_saved && c->pci.PcieCapOffset != 0) {
            (void)wcn_cfg_write(c, c->pci.PcieCapOffset + 0x10U, 2, c->saved_lctl);
            c->aspm_saved = false;
        }
        return;
    }

    printf("[%5llu ms] MHI power-down (wake -> M3 -> reset -> restore ASPM)...\n",
           wcn_elapsed_ms(c));

    /* Keep ASPM disabled throughout M3 / MHI_RESET / SOC_GLOBAL_RESET so PCIe
     * cannot enter L1/L1ss mid-reset and drop register writes. */
    wcn_w32(c, WCN_PCIE_SOC_WAKE_PCIE_LOCAL, 1);
    Sleep(5);

    if (c->mmio_initialized) {
        for (i = 0; i < 2; i++) {
            if (c->xr[i].started) {
                (void)mhi_send_cmd_wait(c, MHI_CMD_STOP_CHAN, c->xr[i].chan_id);
                c->xr[i].started = false;
            }
        }
        mhi_drain_ctrl_events(c, true);
        mhi_drain_data_events(c, true);
    }

    st = (wcn_r32(c, MHI_STATUS) & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;
    if (st == MHI_STATE_M0) {
        mhi_set_state(c, MHI_STATE_M3);
        for (i = 0; i < 100; i++) {
            st = (wcn_r32(c, MHI_STATUS) & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHFT;
            if (st == MHI_STATE_M3)
                break;
            Sleep(10);
        }
        printf("[%5llu ms] MHI M3 state = %s (0x%x)\n",
               wcn_elapsed_ms(c), wcn_mhi_state_name(st), st);
    }

    mhi_set_state(c, MHI_STATE_RESET);
    if (!mhi_await_reset_clear(c, 500)) {
        fprintf(stderr,
                "[%5llu ms] ERR: MHI_CTRL reset stuck during power-down; "
                "aborting SOC_GLOBAL_RESET to avoid masking/deepening wedge\n",
                wcn_elapsed_ms(c));
        wcn_mhi_dump_fault_regs(c);
        c->chip_wedged = true;
        if (c->aspm_saved && c->pci.PcieCapOffset != 0) {
            (void)wcn_cfg_write(c, c->pci.PcieCapOffset + 0x10U, 2, c->saved_lctl);
            c->aspm_saved = false;
        }
        return;
    }

    Sleep(100);
    wcn_w32(c, WCN_PCIE_TXVECDB, 0);
    wcn_w32(c, WCN_PCIE_TXVECSTATUS, 0);
    wcn_w32(c, WCN_PCIE_RXVECDB, 0);
    wcn_w32(c, WCN_PCIE_RXVECSTATUS, 0);

    (void)wcn_r32(c, WCN_PCIE_Q6_COOKIE_ADDR);
    (void)wcn_r32(c, WCN_WLAON_WARM_SW_ENTRY);
    Sleep(10);
    wcn_w32(c, WCN_WLAON_WARM_SW_ENTRY, 0);
    Sleep(10);
    (void)wcn_r32(c, WCN_WLAON_SOC_RESET_CAUSE_REG);

    {
        uint32_t g = wcn_r32(c, WCN_PCIE_SOC_GLOBAL_RESET);
        wcn_w32(c, WCN_PCIE_SOC_GLOBAL_RESET, g | WCN_PCIE_SOC_GLOBAL_RESET_V);
        (void)wcn_r32(c, WCN_PCIE_SOC_GLOBAL_RESET);
        Sleep(10);
        wcn_w32(c, WCN_PCIE_SOC_GLOBAL_RESET, g & ~WCN_PCIE_SOC_GLOBAL_RESET_V);
        (void)wcn_r32(c, WCN_PCIE_SOC_GLOBAL_RESET);
        Sleep(20);
    }

    if (wcn_r32(c, MHI_STATUS) & MHI_STATUS_SYSERR_MASK) {
        mhi_set_state(c, MHI_STATE_RESET);
        (void)mhi_await_reset_clear(c, 500);
    }
    if (c->bhi_off != 0)
        wcn_w32(c, c->bhi_off + BHI_INTVEC, 0);

    /* Resync kernel driver window cache */
    (void)wcn_r32(c, WCN_UMAC_BASE);
    printf("[%5llu ms] Post-powerdown: TCSR_HW=0x%08x MHI_CTRL=0x%08x MHI_STATUS=0x%08x EE=%s\n",
           wcn_elapsed_ms(c),
           wcn_r32(c, WCN_TCSR_SOC_HW_VERSION),
           wcn_r32(c, MHI_CTRL),
           wcn_r32(c, MHI_STATUS),
           wcn_ee_name(c->bhi_off ? wcn_r32(c, c->bhi_off + BHI_EXECENV) : 0xFF));

    /* Restore ASPM ONLY after all reset writes and readbacks have completed */
    if (c->aspm_saved && c->pci.PcieCapOffset != 0) {
        (void)wcn_cfg_write(c, c->pci.PcieCapOffset + 0x10U, 2, c->saved_lctl);
        c->aspm_saved = false;
    }
}

void wcn_mhi_close(wcn_mhi_ctx_t *c)
{
    DWORD ret = 0;

    if (c->dev != INVALID_HANDLE_VALUE) {
        if (c->irq_event) {
            WCNMON_IRQ_EVENT_REQ evreq = { 0 };
            (void)DeviceIoControl(c->dev, IOCTL_WCNMON_REGISTER_IRQ_EVENT,
                                  &evreq, sizeof(evreq), NULL, 0, &ret, NULL);
        }

        for (uint32_t i = 0; i < c->amss_nseg; i++)
            wcn_dma_free(c, &c->amss_segs[i]);
        c->amss_nseg = 0;
        wcn_dma_free(c, &c->amss_vec);

        for (uint32_t i = 0; i < c->rddm_nseg; i++)
            wcn_dma_free(c, &c->rddm_segs[i]);
        c->rddm_nseg = 0;
        wcn_dma_free(c, &c->rddm_vec);

        wcn_dma_free(c, &c->xr[1].data_pool);
        wcn_dma_free(c, &c->xr[1].dma);
        wcn_dma_free(c, &c->xr[0].data_pool);
        wcn_dma_free(c, &c->xr[0].dma);
        wcn_dma_free(c, &c->cr.dma);
        wcn_dma_free(c, &c->er[1].dma);
        wcn_dma_free(c, &c->er[0].dma);
        wcn_dma_free(c, &c->cmd_ctxt_dma);
        wcn_dma_free(c, &c->event_ctxt_dma);
        wcn_dma_free(c, &c->chan_ctxt_dma);

        CloseHandle(c->dev);
        c->dev = INVALID_HANDLE_VALUE;
    }

    if (c->irq_event) {
        CloseHandle(c->irq_event);
        c->irq_event = NULL;
    }
}
