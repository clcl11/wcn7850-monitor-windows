/* wcn_tx.h - M5: 802.11 frame transmission for WCN7850
 *
 * Two transmit paths:
 *   1. WMI MGMT TX  (WMI_MGMT_TX_SEND_CMDID 0x7008, TLV 0x01A6) - lightweight,
 *      used for Probe Request / Beacon / Deauth / Action frames.
 *   2. TCL RAW TX   (HAL_TCL_DATA[0] ring 24 + HAL_WBM2SW_RELEASE[0] ring 128)
 *      - arbitrary raw 802.11 frames through the hardware TCL ring.
 *
 * Also provides standard 802.11 test-frame builders.
 */

#ifndef WCN_TX_H
#define WCN_TX_H

#include "wcn_mhi.h"
#include "wcn_dp.h"
#include "wcn_htc_wmi.h"
#include <stdint.h>
#include <stdbool.h>

#define WCN_TX_WMI_BUFS            64U
#define WCN_TX_WMI_BUF_SIZE        2048U
#define WCN_TX_WMI_MAX_INFLIGHT    16U    /* hard cap below CE3=32 & target WMI mgmt pool */
#define WCN_TX_WMI_SLOT_STALE_MS   1500ULL /* reclaim lost completion after 1.5s */

typedef struct _wcn_tx_stats {
    uint64_t submitted;
    uint64_t completed;
    uint64_t status_ok;
    uint64_t status_err;
    uint64_t submit_errors;
    uint64_t ring_full;
    uint64_t backpressure_waits;
    uint64_t stale_reclaims;
} wcn_tx_stats_t;

typedef struct _wcn_tx_ctx {
    wcn_mhi_ctx_t     *mhi;
    wcn_htc_wmi_ctx_t *hw;
    wcn_dp_ctx_t      *dp;
    uint32_t           vdev_id;
    uint32_t           chanfreq_mhz;
    uint32_t           mac_id;
    bool               verbose;
    bool               tcl_ready;

    wcn_dma_buf_t      wmi_dma;        /* sync path (one frame at a time) */
    uint32_t           wmi_desc_seq;
    /* Single contiguous DMA slab (64 x 2KB) with per-slot in-flight tracking
     * so we never overwrite a physical buffer while firmware DMA is reading it. */
    wcn_dma_buf_t      wmi_pool_dma;
    bool               wmi_slot_busy[WCN_TX_WMI_BUFS];
    uint32_t           wmi_slot_desc_id[WCN_TX_WMI_BUFS];
    uint64_t           wmi_slot_ts_ms[WCN_TX_WMI_BUFS];
    uint32_t           wmi_inflight;
    uint32_t           wmi_pool_cursor;

    bool               slot_used[WCN_DP_TX_BUF_COUNT];
    uint32_t           slot_cursor;
    wcn_tx_stats_t     stats;
} wcn_tx_ctx_t;

bool wcn_tx_init(wcn_tx_ctx_t *tx, wcn_mhi_ctx_t *mhi, wcn_htc_wmi_ctx_t *hw,
                 wcn_dp_ctx_t *dp, uint32_t vdev_id, bool verbose);
void wcn_tx_free(wcn_tx_ctx_t *tx);
void wcn_tx_set_freq(wcn_tx_ctx_t *tx, uint32_t freq_mhz, uint32_t mac_id);

/* Frame builders (return frame length in bytes, or 0 on error) */
uint32_t wcn_tx_build_probe_req(uint8_t *buf, uint32_t cap, const uint8_t sa[6], const char *ssid);
uint32_t wcn_tx_build_beacon(uint8_t *buf, uint32_t cap, const uint8_t sa[6], const char *ssid);
uint32_t wcn_tx_parse_hex(const char *hex, uint8_t *buf, uint32_t cap);

/* Transmit (one frame, synchronous: waits for the completion event) */
bool wcn_tx_send_wmi(wcn_tx_ctx_t *tx, const uint8_t *frame, uint32_t len);
/* Transmit without waiting for the completion event (uses the buffer ring). */
bool wcn_tx_send_wmi_async(wcn_tx_ctx_t *tx, const uint8_t *frame, uint32_t len);
bool wcn_tx_send_tcl(wcn_tx_ctx_t *tx, const uint8_t *frame, uint32_t len);

/* Drain TX completion ring (call from the main polling loop) */
uint32_t wcn_tx_poll(wcn_tx_ctx_t *tx);

#endif /* WCN_TX_H */
