/* wcn_dp.h - User-mode WCN7850 Monitor Data Path (HAL SRNG + WBM/REO/CC +
 *            HTT ring setup + 64-bit Status TLV parser + 802.11 MPDU reassembly)
 * Hardware references: Linux ath12k and OpenBSD qwz (see README.md).
 */

#ifndef WCN_DP_H
#define WCN_DP_H

#include "wcn_mhi.h"
#include "wcn_ce.h"
#include "wcn_htc_wmi.h"
#include <stdint.h>
#include <stdbool.h>

/* RX packet buffer pool: 4 x 1 MB chunks = 2048 x 2048 B buffers */
#define WCN_DP_RX_BUF_CHUNKS        4U
#define WCN_DP_RX_BUFS_PER_CHUNK    512U
#define WCN_DP_RX_BUF_TOTAL         (WCN_DP_RX_BUF_CHUNKS * WCN_DP_RX_BUFS_PER_CHUNK)
#define WCN_DP_RX_BUF_SIZE          2048U
#define WCN_DP_RX_PPT_BASE          256U

/* WBM link descriptor pool: 2048 x 128 B = 256 KB single bank */
#define WCN_DP_LINK_DESC_COUNT      2048U
#define WCN_DP_LINK_DESC_SIZE       128U

/* Monitor status buffer pool per LMAC: 512 x 2048 B = 1 MB (HTT buf_size = 1536) */
#define WCN_DP_NUM_LMACS            2U
#define WCN_DP_MON_STATUS_ENTRIES   512U
#define WCN_DP_MON_STATUS_STRIDE    2048U
#define WCN_DP_MON_STATUS_BUF_SIZE  1536U /* 128-byte aligned, <= 2048 */

/* Ring entry counts */
#define WCN_DP_RX_REFILL_ENTRIES    2048U
#define WCN_DP_RX_MAC_BUF_ENTRIES   4096U
#define WCN_DP_RXDMA_DST_ENTRIES    1024U
#define WCN_DP_WBM_REL_ENTRIES      64U
#define WCN_DP_WBM2SW3_ENTRIES      512U
#define WCN_DP_REO_EXC_ENTRIES      128U
#define WCN_DP_REO_DST_ENTRIES      128U
#define WCN_DP_REO_DST_COUNT        8U

/* M5 (TCL RAW TX) resources: HAL_TCL_DATA[0] + HAL_WBM2SW_RELEASE[0] rings,
 * 512 x 2048 B TX buffer pool and one 4 KB TX SPT page (CMEM PPT 0). */
#define WCN_DP_TCL_DATA_ENTRIES     512U
#define WCN_DP_TX_COMP_ENTRIES      512U
#define WCN_DP_TX_BUF_COUNT         512U
#define WCN_DP_TX_BUF_SIZE          2048U

/* HAL packet type values from HAL_RX_PPDU_END_USER_STATS / START_USER_INFO */
#define WCN_PKT_TYPE_11A            0U
#define WCN_PKT_TYPE_11B            1U
#define WCN_PKT_TYPE_11N            2U
#define WCN_PKT_TYPE_11AC           3U
#define WCN_PKT_TYPE_11AX           4U
#define WCN_PKT_TYPE_11BE           6U

typedef struct _wcn_dp_ppdu_info {
    uint16_t ppdu_id;
    uint16_t chan_num;
    uint16_t freq_mhz;
    uint64_t tsft;
    int8_t   rssi_dbm;
    bool     rssi_valid;
    uint8_t  pkt_type;     /* WCN_PKT_TYPE_* */
    uint8_t  bw;           /* 0=20, 1=40, 2=80, 3=160, 4=320 */
    uint8_t  mcs;
    uint8_t  nss;
    uint8_t  gi;           /* 0=0.8us, 1=0.4us (HT/VHT) or 1.6/3.2 (HE/EHT) */
    uint8_t  rate_500kbps; /* Legacy 11a/b/g rate in 500 kbps units (for Radiotap) */
    bool     ldpc;
    bool     stbc;
    bool     ppdu_continuation;
} wcn_dp_ppdu_info_t;

typedef struct _wcn_dp_rx_frame {
    const uint8_t            *mpdu;
    uint32_t                  mpdu_len;
    bool                      fcs_err;
    bool                      has_fcs;
    uint8_t                   decap_format;
    uint8_t                   mac_id;
    const wcn_dp_ppdu_info_t *ppdu;
} wcn_dp_rx_frame_t;

typedef void (*wcn_dp_frame_cb_t)(void *ctx, const wcn_dp_rx_frame_t *frame);

/* Extended SRNG descriptor supporting both UMAC (shadow reg) and PMAC/LMAC (WRP DMA) */
typedef struct _wcn_dp_srng {
    bool               initialized;
    bool               is_dst;
    bool               is_lmac;        /* true = PMAC/LMAC ring (WRP in DMA), false = UMAC (Shadow BAR0) */
    uint32_t           ring_id;
    uint32_t           entry_size;     /* in 32-bit words */
    uint32_t           num_entries;
    uint32_t           ring_size;      /* entry_size * num_entries (u32 words) */

    uint32_t           reg_r0_base;
    uint32_t           reg_r2_base;
    uint32_t           shadow_bar0_off;

    wcn_dma_buf_t      ring_dma;
    uint32_t          *base_va;
    uint64_t           base_pa;

    volatile uint32_t *rdp_ptr;        /* HW-written TP (SRC) or HP (DST) */
    volatile uint32_t *wrp_ptr;        /* SW-written HP (SRC) or TP (DST) for LMAC rings */
    uint64_t           rdp_pa;
    uint64_t           wrp_pa;

    uint32_t           hp;             /* SRC SW HP (u32 words) */
    uint32_t           cached_tp;      /* SRC cached HW TP */
    uint32_t           tp;             /* DST SW TP (u32 words) */
    uint32_t           cached_hp;      /* DST cached HW HP */

    bool               use_msi;
    uint64_t           msi_addr;
    uint32_t           msi_data;
    uint32_t           intr_timer_us;
    uint32_t           intr_batch_entries;
    uint32_t           low_threshold;  /* in u32 words */
    bool               low_thresh_en;
} wcn_dp_srng_t;

typedef struct _wcn_dp_stats {
    uint64_t status_bufs_reaped[WCN_DP_NUM_LMACS];
    uint64_t status_no_dma[WCN_DP_NUM_LMACS];
    uint64_t status_ppdu_done[WCN_DP_NUM_LMACS];
    uint64_t dest_entries_popped;
    uint64_t dest_mpdus_delivered;
    uint64_t dest_mpdus_dropped;
    uint64_t dest_fcs_err;
    uint64_t dest_not_reaped;
    uint64_t dest_stuck_resyncs;
    uint64_t dest_bad_tag;
    uint64_t rx_bufs_replenished;
    uint64_t link_descs_returned;
    uint64_t wbm2sw3_drained;
    uint64_t reo_exc_drained;
    uint64_t reo_dst_drained;
} wcn_dp_stats_t;

typedef struct _wcn_dp_ctx {
    wcn_mhi_ctx_t     *mhi;
    wcn_ce_ctx_t      *ce;
    wcn_htc_wmi_ctx_t *hw;
    bool               verbose;
    bool               allocated;
    bool               hw_cc_configured;
    bool               htt_rings_ready;
    uint32_t           cmem_base;
    uint32_t           tuned_freq_mhz; /* Fallback freq if PPDU_START omits it */
    bool               db2dbm_supported;

    /* Shared HAL WRP memory for LMAC/PMAC rings (ring_id >= 160) */
    wcn_dma_buf_t      wrp_dma;

    /* SPT pages (4 x 4KB = 16 KB) for HW Cookie Conversion */
    wcn_dma_buf_t      spt_dma;

    /* RX packet buffer pool (4 x 1 MB = 2048 x 2048 B) */
    wcn_dma_buf_t      rx_pool[WCN_DP_RX_BUF_CHUNKS];

    /* WBM idle link descriptor bank (2048 x 128 B = 256 KB) */
    wcn_dma_buf_t      link_desc_bank;

    /* Monitor status buffer pools (2 x 1 MB = 512 x 2048 B per LMAC) */
    wcn_dma_buf_t      mon_status_pool[WCN_DP_NUM_LMACS];
    uint32_t           mon_status_spare_id[WCN_DP_NUM_LMACS];
    bool               mon_status_spare_avail[WCN_DP_NUM_LMACS];

    /* UMAC SRNGs */
    wcn_dp_srng_t      wbm_idle_ring;
    wcn_dp_srng_t      wbm_desc_rel_ring;
    wcn_dp_srng_t      wbm2sw3_rx_rel_ring;
    wcn_dp_srng_t      reo_exc_ring;
    wcn_dp_srng_t      reo_dst_ring[WCN_DP_REO_DST_COUNT];

    /* PMAC / LMAC SRNGs */
    wcn_dp_srng_t      rx_refill_buf_ring;
    wcn_dp_srng_t      rx_mac_buf_ring[WCN_DP_NUM_LMACS];
    wcn_dp_srng_t      rxdma_err_dst_ring;
    wcn_dp_srng_t      rx_mon_status_ring[WCN_DP_NUM_LMACS];

    /* M5 TX rings + pools (TCL RAW TX path) */
    wcn_dp_srng_t      tcl_data_ring;    /* HAL_TCL_DATA[0], ring_id 24, 512 x 32B */
    wcn_dp_srng_t      tx_comp_ring;     /* HAL_WBM2SW_RELEASE[0], ring_id 128, 512 x 32B */
    wcn_dma_buf_t      tx_pool;          /* 512 x 2048 B = 1 MB TX buffer pool */
    wcn_dma_buf_t      tx_spt;           /* 4 KB TX SPT page, CMEM PPT index 0 */

    /* Active PPDU parsing state per LMAC */
    wcn_dp_ppdu_info_t ppdu_info[WCN_DP_NUM_LMACS];
    uint32_t           dest_stuck_cnt;

    /* Reassembly scratch buffer for multi-fragment MPDUs */
    uint8_t            mpdu_scratch[8192];

    wcn_dp_stats_t     stats;
} wcn_dp_ctx_t;

/* Step 1 (after QMI WLAN_MODE(MISSION) & CE init, before WMI_INIT):
 *   Allocate all DP DMA rings/pools, initialize UMAC SRNGs & WBM idle link pool,
 *   pre-fill RX refill & monitor status rings, write SPT PPT into CMEM.
 */
bool wcn_dp_alloc_and_init(wcn_dp_ctx_t *dp, wcn_mhi_ctx_t *mhi, wcn_ce_ctx_t *ce,
                           wcn_htc_wmi_ctx_t *hw, uint32_t cmem_base, bool verbose);

/* Step 2 (callback invoked between WMI_SERVICE_READY and WMI_INIT_CMD):
 *   Program 6 REO/WBM HW cookie-conversion registers + REO HW setup.
 */
bool wcn_dp_pre_wmi_init_cb(void *ctx);

/* Step 3 (after HTT_VERSION_CONF):
 *   Send 6 HTT SRING_SETUP + 2 initial RX_RING_SELECTION_CFG (Stage A offsets).
 */
bool wcn_dp_htt_setup(wcn_dp_ctx_t *dp);

/* Step 4 (after WMI_VDEV_UP / before WMI_VDEV_DELETE):
 *   Enable (Stage B: 4 msgs) or reset (Stage C: 2 msgs) HTT monitor filters.
 */
bool wcn_dp_mon_config_filters(wcn_dp_ctx_t *dp, bool enable);

/* Set tuned center frequency as fallback metadata for Radiotap */
void wcn_dp_set_tuned_freq(wcn_dp_ctx_t *dp, uint32_t freq_mhz);

/* Poll monitor status rings + dest ring + defensive drain; returns delivered MPDU count */
uint32_t wcn_dp_poll(wcn_dp_ctx_t *dp, wcn_dp_frame_cb_t cb, void *cb_ctx);

/* Free all DP DMA allocations (call ONLY AFTER wcn_mhi_power_down!) */
void wcn_dp_free(wcn_dp_ctx_t *dp);

#endif /* WCN_DP_H */
