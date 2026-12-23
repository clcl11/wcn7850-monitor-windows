/* wcn_tx.c - M5: 802.11 frame transmission for WCN7850
 *
 * Bit-field layout verified against upstream Linux drivers/net/wireless/ath/ath12k/:
 *   wifi7/hal_desc.h   struct hal_tcl_data_cmd (32 B) + HAL_TCL_DATA_CMD_INFO*
 *   wifi7/hal_tx.c     ath12k_wifi7_hal_tx_cmd_desc_setup()
 *   wifi7/dp_tx.c      ath12k_wifi7_dp_tx() / ath12k_wifi7_dp_tx_completion_handler()
 *   wifi7/hal_wcn7850.c wcn7850_regs + ath12k_hal_tcl_to_wbm_rbm_map_wcn7850
 *   wifi.c             ath12k_wmi_mgmt_send()  struct wmi_mgmt_send_cmd
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "wcn_tx.h"
#include <stdio.h>
#include <string.h>

/* ---- WMI MGMT TX constants ---------------------------------------------- */

#define WMI_MGMT_TX_SEND_CMDID          0x7008U
#define WMI_TAG_MGMT_TX_SEND_CMD        0x01A6U
#define WMI_TAG_ARRAY_BYTE              0x0011U
#define WMI_MGMT_SEND_DOWNLD_LEN        64U

/* ---- TCL RAW TX constants ----------------------------------------------- */

#define HAL_SEQ_WCSS_UMAC_TCL_REG       0x00A44000UL
#define HAL_TCL_SW_CONFIG_BANK_ADDR     (HAL_SEQ_WCSS_UMAC_TCL_REG + 0x008CUL) /* 0x00A4408C */
#define HAL_TCL1_RING_CMN_CTRL_REG      (HAL_SEQ_WCSS_UMAC_TCL_REG + 0x0020UL) /* 0x00A44020 */
#define HAL_TCL1_RING_DSCP_TID_MAP      (HAL_SEQ_WCSS_UMAC_TCL_REG + 0x0240UL) /* 0x00A44240 */
#define HAL_TCL1_RING_CMN_CTRL_DSCP_TID_MAP_PROG_EN (1UL << 23)
#define HAL_DSCP_TID_TBL_SIZE          24U

#define HAL_TCL_DESC_TYPE_BUFFER        0U     /* enum hal_tcl_desc_type */
#define HAL_TCL_ENCAP_TYPE_RAW          0U     /* enum hal_tcl_encap_type */
#define HAL_RX_BUF_RBM_SW0_BM           5U     /* enum hal_rx_buf_return_buf_manager */

/* hal_tcl_data_cmd.info2 / info3 bit positions */
#define TCL_INFO2_DATA_LEN_MASK         0xFFFFUL
#define TCL_INFO3_TID_OVERWRITE         (1UL << 0)

/* WBM2SW TX completion (hal_wbm_completion_ring_tx) info0 bits */
#define WBM_COMPL_TX_INFO0_REL_SRC_MODULE_SHIFT  0U
#define WBM_COMPL_TX_INFO0_TQM_REL_REASON_SHIFT  13U
#define WBM_COMPL_TX_INFO0_TQM_REL_REASON_MASK   0xFUL
#define WBM_COMPL_TX_INFO0_CC_DONE               (1UL << 30)
#define WBM_COMPL_TX_INFO0_WBM_INTERNAL_ERROR    (1UL << 31)

/* ---- Exact wire-format structures (byte size verified by C_ASSERT) ------- */

#pragma pack(push, 1)

/* struct wmi_mgmt_send_cmd (wmi.h:4092) = 9 x __le32 = 36 B */
typedef struct _wcn_wmi_mgmt_send_cmd {
    uint32_t tlv_header;
    uint32_t vdev_id;
    uint32_t desc_id;
    uint32_t chanfreq;
    uint32_t paddr_lo;
    uint32_t paddr_hi;
    uint32_t frame_len;
    uint32_t buf_len;
    uint32_t tx_params_valid;
} wcn_wmi_mgmt_send_cmd_t;

/* struct hal_tcl_data_cmd (wifi7/hal_desc.h:1121) = 2 + 6 words = 32 B */
typedef struct _wcn_tcl_data_cmd {
    uint32_t buf_addr_info0;
    uint32_t buf_addr_info1;
    uint32_t info0;
    uint32_t info1;
    uint32_t info2;
    uint32_t info3;
    uint32_t info4;
    uint32_t info5;
} wcn_tcl_data_cmd_t;

/* struct hal_wbm_completion_ring_tx (wifi7/hal_desc.h:1630)
 * = 5 words + rate_stats(2) + info3 = 32 B */
typedef struct _wcn_wbm_compl_tx {
    uint32_t buf_va_lo;
    uint32_t buf_va_hi;
    uint32_t info0;
    uint32_t info1;
    uint32_t info2;
    uint32_t rate_stats_info0;
    uint32_t rate_stats_tsf;
    uint32_t info3;
} wcn_wbm_compl_tx_t;

/* struct wmi_mgmt_tx_compl_event (wmi.h:4700) = 5 x __le32 = 20 B */
typedef struct _wcn_mgmt_tx_compl_event {
    uint32_t desc_id;
    uint32_t status;
    uint32_t pdev_id;
    uint32_t ppdu_id;
    uint32_t ack_rssi;
} wcn_mgmt_tx_compl_event_t;

#pragma pack(pop)

C_ASSERT(sizeof(wcn_wmi_mgmt_send_cmd_t) == 36);
C_ASSERT(sizeof(wcn_tcl_data_cmd_t) == 32);
C_ASSERT(sizeof(wcn_wbm_compl_tx_t) == 32);
C_ASSERT(sizeof(wcn_mgmt_tx_compl_event_t) == 20);

static void twr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/* ---- WMI MGMT TX async completion callback ------------------------------- */

static void on_wmi_mgmt_tx_compl(void *ctx, uint32_t desc_id, uint32_t status)
{
    wcn_tx_ctx_t *tx = (wcn_tx_ctx_t *)ctx;
    if (!tx)
        return;

    for (uint32_t i = 0U; i < WCN_TX_WMI_BUFS; i++) {
        if (tx->wmi_slot_busy[i] && tx->wmi_slot_desc_id[i] == desc_id) {
            tx->wmi_slot_busy[i] = false;
            if (tx->wmi_inflight > 0U)
                tx->wmi_inflight--;
            tx->stats.completed++;
            if (status == 0U)
                tx->stats.status_ok++;
            else
                tx->stats.status_err++;
            return;
        }
    }
}

static void wmi_reclaim_stale_slots(wcn_tx_ctx_t *tx, uint64_t now_ms)
{
    for (uint32_t i = 0U; i < WCN_TX_WMI_BUFS; i++) {
        if (tx->wmi_slot_busy[i] &&
            (now_ms - tx->wmi_slot_ts_ms[i]) >= WCN_TX_WMI_SLOT_STALE_MS) {
            tx->wmi_slot_busy[i] = false;
            if (tx->wmi_inflight > 0U)
                tx->wmi_inflight--;
            tx->stats.stale_reclaims++;
        }
    }
}

/* ---- Init / free --------------------------------------------------------- */

bool wcn_tx_init(wcn_tx_ctx_t *tx, wcn_mhi_ctx_t *mhi, wcn_htc_wmi_ctx_t *hw,
                 wcn_dp_ctx_t *dp, uint32_t vdev_id, bool verbose)
{
    memset(tx, 0, sizeof(*tx));
    tx->mhi     = mhi;
    tx->hw      = hw;
    tx->dp      = dp;
    tx->vdev_id = vdev_id;
    tx->verbose = verbose;

    if (!wcn_dma_alloc(mhi, WCN_TX_WMI_BUF_SIZE, 4096U, 0xFFFFFFFFULL, &tx->wmi_dma)) {
        fprintf(stderr, "[%5llu ms] ERR: TX wmi-frame DMA alloc failed\n", wcn_elapsed_ms(mhi));
        return false;
    }
    memset(tx->wmi_dma.va, 0, tx->wmi_dma.size);

    /* Single contiguous DMA slab (64 x 2KB = 128KB) saves kernel DMA slots
     * and supports strict per-slot in-flight tracking without DMA overwrite. */
    if (!wcn_dma_alloc(mhi, WCN_TX_WMI_BUFS * WCN_TX_WMI_BUF_SIZE, 4096U,
                       0xFFFFFFFFULL, &tx->wmi_pool_dma)) {
        fprintf(stderr, "[%5llu ms] ERR: TX wmi-pool DMA slab alloc failed\n",
                wcn_elapsed_ms(mhi));
        wcn_dma_free(mhi, &tx->wmi_dma);
        return false;
    }
    memset(tx->wmi_pool_dma.va, 0, tx->wmi_pool_dma.size);
    tx->wmi_pool_cursor = 0U;
    tx->wmi_inflight    = 0U;

    if (hw)
        wcn_wmi_set_mgmt_tx_compl_cb(hw, on_wmi_mgmt_tx_compl, tx);

    /* TCL Bank 0 = RAW 802.11 profile: encap RAW, encrypt OPEN, no checks */
    wcn_mhi_wake(mhi);
    (void)wcn_w32(mhi, HAL_TCL_SW_CONFIG_BANK_ADDR, 0UL);

    /* DSCP -> TID map 0: same algorithm as ath12k_wifi7_hal_tx_set_dscp_tid_map(0) */
    {
        uint32_t ctrl = wcn_r32(mhi, HAL_TCL1_RING_CMN_CTRL_REG);
        uint8_t  map[HAL_DSCP_TID_TBL_SIZE];
        uint32_t dscp = 0U;

        (void)wcn_w32(mhi, HAL_TCL1_RING_CMN_CTRL_REG,
                      ctrl | HAL_TCL1_RING_CMN_CTRL_DSCP_TID_MAP_PROG_EN);
        memset(map, 0, sizeof(map));
        for (uint32_t i = 0U; i < HAL_DSCP_TID_TBL_SIZE; i += 3U) {
            uint32_t value = 0U;
            for (uint32_t k = 0U; k < 8U; k++) {
                uint32_t tid = (dscp >> 3) & 0x7U;
                value |= (tid & 0x7U) << (3U * k);
                dscp++;
            }
            memcpy(&map[i], &value, 3U);
        }
        for (uint32_t i = 0U; i < HAL_DSCP_TID_TBL_SIZE; i += 4U) {
            uint32_t v = 0U;
            memcpy(&v, &map[i], 4U);
            (void)wcn_w32(mhi, HAL_TCL1_RING_DSCP_TID_MAP + i, v);
        }
        (void)wcn_w32(mhi, HAL_TCL1_RING_CMN_CTRL_REG, ctrl);
    }
    wcn_mhi_release(mhi);

    tx->tcl_ready = (dp != NULL) &&
                    dp->tcl_data_ring.initialized && dp->tx_comp_ring.initialized &&
                    (dp->tx_pool.va != NULL) && (dp->tx_spt.va != NULL);

    printf("[%5llu ms] TX init: WMI mgmt path ready (frame DMA=0x%llx), TCL RAW path %s\n",
           wcn_elapsed_ms(mhi), (unsigned long long)tx->wmi_dma.phys,
           tx->tcl_ready ? "ready" : "NOT ready");
    return true;
}

void wcn_tx_free(wcn_tx_ctx_t *tx)
{
    if (!tx || !tx->mhi)
        return;
    if (tx->hw)
        wcn_wmi_set_mgmt_tx_compl_cb(tx->hw, NULL, NULL);
    if (tx->wmi_pool_dma.va) {
        wcn_dma_free(tx->mhi, &tx->wmi_pool_dma);
        tx->wmi_pool_dma.va = NULL;
    }
    if (tx->wmi_dma.va) {
        wcn_dma_free(tx->mhi, &tx->wmi_dma);
        tx->wmi_dma.va = NULL;
    }
}

void wcn_tx_set_freq(wcn_tx_ctx_t *tx, uint32_t freq_mhz, uint32_t mac_id)
{
    if (!tx)
        return;
    tx->chanfreq_mhz = freq_mhz;
    tx->mac_id       = mac_id;
}

/* ---- 802.11 test-frame builders ------------------------------------------ */

uint32_t wcn_tx_build_probe_req(uint8_t *buf, uint32_t cap, const uint8_t sa[6], const char *ssid)
{
    static const uint8_t rates[8] = { 0x82U, 0x84U, 0x8BU, 0x96U, 0x0CU, 0x12U, 0x18U, 0x24U };
    uint32_t slen = ssid ? (uint32_t)strlen(ssid) : 0U;
    uint32_t n;

    if (!buf || !sa || cap < 24U + 2U + 32U + 10U)
        return 0U;
    if (slen > 32U)
        slen = 32U;

    memset(buf, 0, 24U);
    buf[0] = 0x40U; /* Probe Request: type 0, subtype 4 */
    buf[1] = 0x00U;
    memset(buf + 4, 0xFF, 6U);                    /* DA = broadcast */
    memcpy(buf + 10, sa, 6U);                     /* SA */
    memset(buf + 16, 0xFF, 6U);                   /* BSSID = broadcast */
    n = 24U;

    /* SSID IE */
    buf[n++] = 0U;
    buf[n++] = (uint8_t)slen;
    if (slen > 0U)
        memcpy(buf + n, ssid, slen);
    n += slen;

    /* Supported Rates IE */
    buf[n++] = 1U;
    buf[n++] = 8U;
    memcpy(buf + n, rates, 8U);
    n += 8U;

    return n;
}

uint32_t wcn_tx_build_beacon(uint8_t *buf, uint32_t cap, const uint8_t sa[6], const char *ssid)
{
    static const uint8_t rates[8] = { 0x82U, 0x84U, 0x8BU, 0x96U, 0x0CU, 0x12U, 0x18U, 0x24U };
    uint32_t slen = ssid ? (uint32_t)strlen(ssid) : 0U;
    uint32_t n;

    if (!buf || !sa || cap < 24U + 12U + 2U + 32U + 10U + 3U)
        return 0U;
    if (slen > 32U)
        slen = 32U;

    memset(buf, 0, 24U);
    buf[0] = 0x80U; /* Beacon: type 0, subtype 8 */
    buf[1] = 0x00U;
    memset(buf + 4, 0xFF, 6U);                    /* DA = broadcast */
    memcpy(buf + 10, sa, 6U);                     /* SA */
    memcpy(buf + 16, sa, 6U);                     /* BSSID = SA */
    n = 24U;

    /* Fixed parameters (12 B): timestamp(8) + beacon interval(2) + capability(2) */
    memset(buf + n, 0, 8U);
    n += 8U;
    buf[n++] = 0x64U; /* beacon interval = 100 TU */
    buf[n++] = 0x00U;
    buf[n++] = 0x01U; /* capability: ESS */
    buf[n++] = 0x00U;

    /* SSID IE */
    buf[n++] = 0U;
    buf[n++] = (uint8_t)slen;
    if (slen > 0U)
        memcpy(buf + n, ssid, slen);
    n += slen;

    /* Supported Rates IE */
    buf[n++] = 1U;
    buf[n++] = 8U;
    memcpy(buf + n, rates, 8U);
    n += 8U;

    /* DS Parameter Set IE: channel 1 */
    buf[n++] = 3U;
    buf[n++] = 1U;
    buf[n++] = 1U;

    return n;
}

static int hex_nibble(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

uint32_t wcn_tx_parse_hex(const char *hex, uint8_t *buf, uint32_t cap)
{
    const char *p = hex;
    uint32_t n = 0U;
    int hi = -1;

    if (!hex || !buf)
        return 0U;
    while (*p) {
        int v;
        char c = *p++;
        if (c == ':' || c == ' ' || c == '-' || c == '_' || c == '\t' || c == '\r' || c == '\n')
            continue;
        v = hex_nibble((unsigned char)c);
        if (v < 0)
            return 0U;
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= cap)
                return 0U;
            buf[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    if (hi >= 0)
        return 0U;
    return n;
}

/* ---- Path 1: WMI MGMT TX ------------------------------------------------- */

bool wcn_tx_send_wmi(wcn_tx_ctx_t *tx, const uint8_t *frame, uint32_t len)
{
    uint8_t  body[4U + 9U * 4U + 4U + WMI_MGMT_SEND_DOWNLD_LEN];
    uint32_t buf_len, aligned, total;
    uint32_t desc_id;
    uint64_t ev0;
    uint64_t deadline;

    if (!tx || !tx->hw || !frame || len == 0U || len > 2048U) {
        if (tx) tx->stats.submit_errors++;
        return false;
    }

    /* full frame must be reachable by the device through paddr_lo/hi (<4GB) */
    memcpy(tx->wmi_dma.va, frame, len);
    MemoryBarrier();

    buf_len = (len < WMI_MGMT_SEND_DOWNLD_LEN) ? len : WMI_MGMT_SEND_DOWNLD_LEN;
    aligned = (buf_len + 3U) & ~3U;

    memset(body, 0, sizeof(body));
    {
        wcn_wmi_mgmt_send_cmd_t *cmd = (wcn_wmi_mgmt_send_cmd_t *)body;
        cmd->tlv_header      = ((uint32_t)WMI_TAG_MGMT_TX_SEND_CMD << 16) |
                               (uint32_t)(sizeof(wcn_wmi_mgmt_send_cmd_t) - 4U);
        cmd->vdev_id         = tx->vdev_id;
        desc_id              = tx->wmi_desc_seq++;
        cmd->desc_id         = desc_id;
        cmd->chanfreq        = tx->chanfreq_mhz;
        cmd->paddr_lo        = (uint32_t)(tx->wmi_dma.phys & 0xFFFFFFFFULL);
        cmd->paddr_hi        = (uint32_t)(tx->wmi_dma.phys >> 32);
        cmd->frame_len       = len;
        cmd->buf_len         = buf_len;
        cmd->tx_params_valid = 0U;
    }
    /* WMI_TAG_ARRAY_BYTE frame TLV at offset sizeof(wmi_mgmt_send_cmd) */
    twr32(body + sizeof(wcn_wmi_mgmt_send_cmd_t),
          ((uint32_t)WMI_TAG_ARRAY_BYTE << 16) | aligned);
    memcpy(body + sizeof(wcn_wmi_mgmt_send_cmd_t) + 4U, frame, buf_len);
    total = (uint32_t)sizeof(wcn_wmi_mgmt_send_cmd_t) + 4U + aligned;

    ev0 = tx->hw->wmi.mgmt_tx_compl_events;
    if (!wcn_wmi_send_raw_cmd(tx->hw, WMI_MGMT_TX_SEND_CMDID, body, total)) {
        tx->stats.submit_errors++;
        return false;
    }
    tx->stats.submitted++;

    /* Synchronous wait for WMI_MGMT_TX_COMPLETION_EVENTID (bounded) */
    deadline = wcn_now_ms() + 500ULL;
    while (tx->hw->wmi.mgmt_tx_compl_events == ev0 && wcn_now_ms() < deadline) {
        wcn_htc_poll_once(tx->hw);
        Sleep(1);
        if (tx->mhi->fatal_error)
            break;
    }
    if (tx->hw->wmi.mgmt_tx_compl_events != ev0) {
        tx->stats.completed++;
        if (tx->hw->wmi.mgmt_tx_last_status == 0U)
            tx->stats.status_ok++;
        else
            tx->stats.status_err++;
    }
    if (tx->verbose) {
        printf("[%5llu ms] TX WMI mgmt: desc=%u len=%u buf_len=%u -> %s\n",
               wcn_elapsed_ms(tx->mhi), desc_id, len, buf_len,
               (tx->hw->wmi.mgmt_tx_compl_events != ev0) ? "completed" : "no-completion");
    }
    return true;
}

/* ---- Async variant: flow-controlled DMA slab, never overwrites in-flight slot */
bool wcn_tx_send_wmi_async(wcn_tx_ctx_t *tx, const uint8_t *frame, uint32_t len)
{
    uint8_t  body[4U + 9U * 4U + 4U + WMI_MGMT_SEND_DOWNLD_LEN];
    uint32_t slot = 0xFFFFFFFFUL;
    uint8_t *slot_va;
    uint64_t slot_pa;
    uint32_t buf_len, aligned, total;
    uint32_t desc_id;
    uint64_t deadline;

    if (!tx || !tx->hw || !tx->mhi || !tx->wmi_pool_dma.va ||
        !frame || len == 0U || len > WCN_TX_WMI_BUF_SIZE) {
        if (tx) tx->stats.submit_errors++;
        return false;
    }
    if (tx->mhi->fatal_error) {
        tx->stats.submit_errors++;
        return false;
    }

    /* Always reap pending completions first so slots return promptly */
    wcn_htc_poll_once(tx->hw);
    wmi_reclaim_stale_slots(tx, wcn_now_ms());

    /* Hard backpressure: cap in-flight WMI mgmt TX frames well below CE3=32 */
    if (tx->wmi_inflight >= WCN_TX_WMI_MAX_INFLIGHT) {
        tx->stats.backpressure_waits++;
        deadline = wcn_now_ms() + 500ULL;
        while (tx->wmi_inflight >= WCN_TX_WMI_MAX_INFLIGHT && wcn_now_ms() < deadline) {
            wcn_htc_poll_once(tx->hw);
            if (tx->mhi->fatal_error) {
                tx->stats.submit_errors++;
                return false;
            }
            wmi_reclaim_stale_slots(tx, wcn_now_ms());
            if (tx->wmi_inflight < WCN_TX_WMI_MAX_INFLIGHT)
                break;
            Sleep(1);
        }
        if (tx->wmi_inflight >= WCN_TX_WMI_MAX_INFLIGHT) {
            tx->stats.ring_full++;
            return false;
        }
    }

    /* Pick a genuinely free DMA slot (NEVER overwrite a busy slot!) */
    for (uint32_t i = 0U; i < WCN_TX_WMI_BUFS; i++) {
        uint32_t cand = (tx->wmi_pool_cursor + i) % WCN_TX_WMI_BUFS;
        if (!tx->wmi_slot_busy[cand]) {
            slot = cand;
            break;
        }
    }
    if (slot == 0xFFFFFFFFUL) {
        tx->stats.ring_full++;
        return false;
    }

    slot_va = (uint8_t *)tx->wmi_pool_dma.va + ((size_t)slot * WCN_TX_WMI_BUF_SIZE);
    slot_pa = tx->wmi_pool_dma.phys + ((uint64_t)slot * WCN_TX_WMI_BUF_SIZE);

    memcpy(slot_va, frame, len);
    MemoryBarrier();

    buf_len = (len < WMI_MGMT_SEND_DOWNLD_LEN) ? len : WMI_MGMT_SEND_DOWNLD_LEN;
    aligned = (buf_len + 3U) & ~3U;

    memset(body, 0, sizeof(body));
    {
        wcn_wmi_mgmt_send_cmd_t *cmd = (wcn_wmi_mgmt_send_cmd_t *)body;
        cmd->tlv_header      = ((uint32_t)WMI_TAG_MGMT_TX_SEND_CMD << 16) |
                               (uint32_t)(sizeof(wcn_wmi_mgmt_send_cmd_t) - 4U);
        cmd->vdev_id         = tx->vdev_id;
        desc_id              = tx->wmi_desc_seq++;
        cmd->desc_id         = desc_id;
        cmd->chanfreq        = tx->chanfreq_mhz;
        cmd->paddr_lo        = (uint32_t)(slot_pa & 0xFFFFFFFFULL);
        cmd->paddr_hi        = (uint32_t)(slot_pa >> 32);
        cmd->frame_len       = len;
        cmd->buf_len         = buf_len;
        cmd->tx_params_valid = 0U;
    }
    twr32(body + sizeof(wcn_wmi_mgmt_send_cmd_t),
          ((uint32_t)WMI_TAG_ARRAY_BYTE << 16) | aligned);
    memcpy(body + sizeof(wcn_wmi_mgmt_send_cmd_t) + 4U, frame, buf_len);
    total = (uint32_t)sizeof(wcn_wmi_mgmt_send_cmd_t) + 4U + aligned;

    /* Mark slot busy BEFORE sending in case htc_send() polls and receives
     * a fast completion inline; roll back if submission fails. */
    tx->wmi_slot_busy[slot]    = true;
    tx->wmi_slot_desc_id[slot] = desc_id;
    tx->wmi_slot_ts_ms[slot]   = wcn_now_ms();
    tx->wmi_inflight++;
    tx->wmi_pool_cursor = (slot + 1U) % WCN_TX_WMI_BUFS;

    if (!wcn_wmi_send_raw_cmd(tx->hw, WMI_MGMT_TX_SEND_CMDID, body, total)) {
        if (tx->wmi_slot_busy[slot] && tx->wmi_slot_desc_id[slot] == desc_id) {
            tx->wmi_slot_busy[slot] = false;
            if (tx->wmi_inflight > 0U)
                tx->wmi_inflight--;
        }
        tx->stats.submit_errors++;
        return false;
    }
    tx->stats.submitted++;
    return true;
}

/* ---- Path 2: TCL RAW TX -------------------------------------------------- */

bool wcn_tx_send_tcl(wcn_tx_ctx_t *tx, const uint8_t *frame, uint32_t len)
{
    wcn_dp_srng_t *s;
    uint32_t slot = 0xFFFFFFFFUL;
    uint32_t hp, tp, next_hp;
    wcn_tcl_data_cmd_t *cmd;
    uint64_t pa;
    uint8_t *dst;

    if (!tx || !frame || len == 0U || len > WCN_DP_TX_BUF_SIZE) {
        if (tx) tx->stats.submit_errors++;
        return false;
    }
    if (!tx->tcl_ready) {
        tx->stats.submit_errors++;
        return false;
    }

    /* pick a free TX pool slot (round robin) */
    for (uint32_t i = 0U; i < WCN_DP_TX_BUF_COUNT; i++) {
        uint32_t cand = (tx->slot_cursor + i) % WCN_DP_TX_BUF_COUNT;
        if (!tx->slot_used[cand]) {
            slot = cand;
            break;
        }
    }
    if (slot == 0xFFFFFFFFUL) {
        tx->stats.ring_full++;
        return false;
    }

    pa  = tx->dp->tx_pool.phys + (uint64_t)slot * WCN_DP_TX_BUF_SIZE;
    dst = (uint8_t *)tx->dp->tx_pool.va + (uint64_t)slot * WCN_DP_TX_BUF_SIZE;
    memcpy(dst, frame, len);

    s = &tx->dp->tcl_data_ring;
    MemoryBarrier();
    hp = s->hp;
    tp = *s->rdp_ptr;
    next_hp = (hp + s->entry_size) % s->ring_size;
    if (next_hp == tp) {
        tx->stats.ring_full++;
        return false;
    }

    cmd = (wcn_tcl_data_cmd_t *)(s->base_va + hp);
    memset(cmd, 0, sizeof(*cmd));

    /* struct hal_tcl_data_cmd (32 B) per ath12k_wifi7_hal_tx_cmd_desc_setup():
     *   buf_addr_info0 = paddr[31:0]
     *   buf_addr_info1 = paddr[39:32] | rbm<<8 | sw_cookie<<12
     *   info0 = desc_type (BUFFER=0) | bank_id (0)
     *   info1 = cmd_num (meta_data_flags = 0)
     *   info2 = data_len | flags0 | pkt_offset<<23
     *   info3 = flags1 | tid<<4 | lmac_id<<9 | vdev_id<<24
     *   info4 = lookup_override | bss_ast_idx | bss_ast_hash
     *   info5 = 0
     */
    cmd->buf_addr_info0 = (uint32_t)(pa & 0xFFFFFFFFULL);
    cmd->buf_addr_info1 = (uint32_t)((pa >> 32) & 0xFFULL) |
                          ((uint32_t)HAL_RX_BUF_RBM_SW0_BM << 8) |
                          ((slot & 0xFFFFFUL) << 12);
    cmd->info0 = 0U;                                /* desc_type=BUFFER, bank_id=0 */
    cmd->info1 = 0U;                                /* cmd_num=0 */
    cmd->info2 = (len & TCL_INFO2_DATA_LEN_MASK);   /* data_len */
    cmd->info3 = TCL_INFO3_TID_OVERWRITE |
                 (((tx->mac_id > 0U ? (tx->mac_id - 1U) : 0U) & 0x3UL) << 9) |
                 (((tx->vdev_id & 0xFFUL) << 24));  /* flags1 | 0-based lmac | vdev */
    cmd->info4 = 0U;
    cmd->info5 = 0U;

    MemoryBarrier();
    s->hp = next_hp;
    (void)wcn_w32(tx->mhi, s->shadow_bar0_off, s->hp);

    tx->slot_used[slot] = true;
    tx->slot_cursor    = (slot + 1U) % WCN_DP_TX_BUF_COUNT;
    tx->stats.submitted++;

    if (tx->verbose) {
        printf("[%5llu ms] TX TCL raw: slot=%u len=%u pa=0x%llx vdev=%u mac_id=%u\n",
               wcn_elapsed_ms(tx->mhi), slot, len,
               (unsigned long long)pa, tx->vdev_id, tx->mac_id);
    }
    return true;
}

/* ---- TX completion reap (WBM2SW_RELEASE[0]) ------------------------------ */

uint32_t wcn_tx_poll(wcn_tx_ctx_t *tx)
{
    wcn_dp_srng_t *s;
    uint32_t hp, tp, n = 0U;

    if (!tx || !tx->dp)
        return 0U;
    s = &tx->dp->tx_comp_ring;
    if (!s->initialized)
        return 0U;

    MemoryBarrier();
    hp = *s->rdp_ptr;
    tp = s->tp;

    while (tp != hp) {
        const wcn_wbm_compl_tx_t *c = (const wcn_wbm_compl_tx_t *)(s->base_va + tp);
        uint32_t info0 = c->info0;
        uint32_t slot;
        uint32_t rel_reason;
        bool     internal_err;

        /* Identify the TX slot: with CC done the SPT entry (slot index) is
         * returned in buf_va; otherwise buf_va_hi holds the SW cookie. */
        if ((info0 & WBM_COMPL_TX_INFO0_CC_DONE) != 0U)
            slot = c->buf_va_lo & 0xFFFFUL;
        else
            slot = (c->buf_va_hi >> 12) & 0xFFFFFUL;

        rel_reason   = (info0 >> WBM_COMPL_TX_INFO0_TQM_REL_REASON_SHIFT) &
                       WBM_COMPL_TX_INFO0_TQM_REL_REASON_MASK;
        internal_err = (info0 & WBM_COMPL_TX_INFO0_WBM_INTERNAL_ERROR) != 0U;

        if (slot < WCN_DP_TX_BUF_COUNT)
            tx->slot_used[slot] = false;

        tx->stats.completed++;
        if (!internal_err && rel_reason == 0U)
            tx->stats.status_ok++;
        else
            tx->stats.status_err++;

        if (tx->verbose) {
            printf("[%5llu ms] TX compl: slot=%u rel_reason=%u internal_err=%u\n",
                   wcn_elapsed_ms(tx->mhi), slot, rel_reason, internal_err ? 1U : 0U);
        }

        tp += s->entry_size;
        if (tp >= s->ring_size)
            tp = 0U;
        n++;
    }

    if (n > 0U) {
        s->tp = tp;
        MemoryBarrier();
        (void)wcn_w32(tx->mhi, s->shadow_bar0_off, s->tp);
    }
    return n;
}
