/* wcn_ce.h - User-mode WCN7850 HAL SRNG + Copy Engine (CE0..CE8) transport
 *            with Shadow Register v3 support over \\.\WcnMon.
 * Hardware references: Linux ath12k and OpenBSD qwz (see README.md).
 */

#ifndef WCN_CE_H
#define WCN_CE_H

#include "wcn_mhi.h"
#include "wcn_qmi.h"
#include <stdint.h>
#include <stdbool.h>

#define WCN_CE_COUNT                9U
#define WCN_CE_SVC_MAP_COUNT        14U
#define WCN_HAL_SHADOW_MAX_REGS     40U
#define WCN_HAL_SRNG_RING_ID_MAX    256U

/* Copy Engine pipe directions (shared with firmware QMI WLAN_CFG) */
#define WCN_PIPEDIR_NONE            0
#define WCN_PIPEDIR_IN              1 /* target -> host */
#define WCN_PIPEDIR_OUT             2 /* host -> target */
#define WCN_PIPEDIR_INOUT           3
#define WCN_PIPEDIR_INOUT_H2H       4

#define WCN_CE_ATTR_BYTE_SWAP_DATA  2U
#define WCN_CE_ATTR_DIS_INTR        8U

typedef void (*wcn_ce_rx_cb_t)(void *user_ctx, uint8_t pipe_id,
                               const uint8_t *data, uint32_t len);

typedef struct _wcn_hal_srng {
    bool      initialized;
    bool      is_dst;              /* false = SRC (host produces), true = DST (host consumes) */
    uint32_t  ring_id;
    uint32_t  entry_size;          /* in 32-bit words */
    uint32_t  num_entries;
    uint32_t  ring_size;           /* entry_size * num_entries (in 32-bit words) */

    uint32_t  reg_r0_base;
    uint32_t  reg_r2_base;
    uint32_t  shadow_bar0_off;     /* BAR0 offset 0x08fc + 4*idx (always-on, no wake needed) */

    uint32_t *base_va;
    uint64_t  base_pa;

    volatile uint32_t *rdp_ptr;    /* HW-updated TP (for SRC) or HP (for DST) in rdp_dma */
    uint32_t  hp;                  /* SRC ring SW HP (in u32 words) */
    uint32_t  reap_hp;             /* SRC ring reap cursor (in u32 words) */
    uint32_t  cached_tp;           /* SRC ring cached HW TP */
    uint32_t  tp;                  /* DST ring SW TP (in u32 words) */
    uint32_t  cached_hp;           /* DST ring cached HW HP */

    bool      use_msi;
    uint64_t  msi_addr;
    uint32_t  msi_data;
    uint32_t  intr_timer_us;
    uint32_t  intr_batch_entries;
    uint32_t  low_threshold;       /* in u32 words */
    bool      low_thresh_en;
} wcn_hal_srng_t;

typedef struct _wcn_ce_pipe {
    uint8_t        pipe_id;
    uint32_t       flags;
    uint32_t       buf_sz;

    /* Outbound (Host -> Target) */
    uint32_t       src_nentries;
    wcn_dma_buf_t  src_ring_dma;
    wcn_dma_buf_t  src_pool_dma;
    wcn_hal_srng_t src_srng;
    uint32_t       src_write_idx;
    uint32_t       src_sw_idx;

    /* Inbound (Target -> Host) */
    uint32_t       dst_nentries;
    wcn_dma_buf_t  dst_ring_dma;
    wcn_dma_buf_t  status_ring_dma;
    wcn_dma_buf_t  dst_pool_dma;
    wcn_hal_srng_t dst_srng;
    wcn_hal_srng_t status_srng;
    uint32_t       dst_write_idx;
    uint32_t       dst_sw_idx;
    uint32_t       rx_buf_needed;

    uint64_t       tx_pkts;
    uint64_t       tx_reaped;
    uint64_t       rx_pkts;
} wcn_ce_pipe_t;

typedef struct _wcn_ce_ctx {
    wcn_mhi_ctx_t *mhi;
    bool           verbose;
    bool           hw_initialized;

    /* Shared HAL RDP memory (256 x u32) */
    wcn_dma_buf_t  rdp_dma;

    /* Shadow register v3 mapping sent in QMI WLAN_CFG_REQ */
    uint32_t       shadow_reg_v3[WCN_HAL_SHADOW_MAX_REGS];
    uint32_t       shadow_reg_v3_len;

    wcn_ce_pipe_t  pipes[WCN_CE_COUNT];

    wcn_ce_rx_cb_t rx_cb;
    void          *rx_cb_ctx;
} wcn_ce_ctx_t;

/* Accessors for WCN7850 QMI WLAN_CFG tables */
const wcn_qmi_ce_tgt_cfg_t *wcn_ce_get_wcn7850_tgt_cfg(uint32_t *out_count);
const wcn_qmi_ce_svc_cfg_t *wcn_ce_get_wcn7850_svc_map(uint32_t *out_count);
bool wcn_ce_map_service_to_pipe(uint16_t service_id, uint8_t *ul_pipe, uint8_t *dl_pipe);

/* Step 1: Allocate DMA rings/pools & build shadow_reg_v3[] BEFORE QMI WLAN_CFG_REQ */
bool wcn_ce_alloc(wcn_ce_ctx_t *ce, wcn_mhi_ctx_t *mhi, bool verbose);

/* Step 2: Program CE hardware registers AFTER QMI WLAN_MODE(MISSION) */
bool wcn_ce_init_hw(wcn_ce_ctx_t *ce, wcn_ce_rx_cb_t rx_cb, void *rx_ctx);

/* Step 3: Post initial RX buffers to CE1 & CE2 (triggers firmware HTC_READY) */
bool wcn_ce_post_rx_all(wcn_ce_ctx_t *ce);

/* Runtime TX / poll */
bool wcn_ce_send(wcn_ce_ctx_t *ce, uint8_t pipe_id,
                 const uint8_t *data, uint32_t len, uint16_t transfer_id);
uint32_t wcn_ce_poll(wcn_ce_ctx_t *ce);

/* Free all CE DMA buffers (call ONLY AFTER wcn_mhi_power_down!) */
void wcn_ce_free(wcn_ce_ctx_t *ce);

#endif /* WCN_CE_H */
