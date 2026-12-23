/* wcn_qmi.h - User-mode QRTR + QMI WLFW handshake, BDF/REGDB & M3 loader
 *             for Qualcomm WCN7850 over MHI IPCR (ch 20/21).
 * Hardware references: Linux ath12k and OpenBSD qwz (see README.md).
 */

#ifndef WCN_QMI_H
#define WCN_QMI_H

#include "wcn_mhi.h"
#include <stdint.h>
#include <stdbool.h>

#define WCN_QMI_MAX_MEM_SEGS        52U
#define WCN_QMI_MAX_DEV_MEM         4U
#define WCN_QMI_MAX_RESP_BYTES      2048U

typedef struct _wcn_qmi_mem_req_seg {
    uint32_t size;
    int32_t  type;
    uint8_t  mem_cfg_len;
} wcn_qmi_mem_req_seg_t;

typedef struct _wcn_qmi_dev_mem {
    uint64_t start;
    uint64_t size;
} wcn_qmi_dev_mem_t;

typedef struct _wcn_qmi_target_info {
    /* From PHY_CAP_RESP (0x0057) */
    bool     phy_cap_ok;
    uint8_t  num_phy;
    uint32_t phy_board_id;
    uint8_t  single_chip_mlo_support;

    /* From IND_REGISTER_RESP (0x0020) */
    uint64_t fw_status;

    /* From CAP_RESP (0x0024) */
    uint32_t chip_id;
    uint32_t chip_family;
    uint32_t board_id;
    uint32_t soc_id;
    uint32_t fw_version;
    char     fw_build_timestamp[64];
    char     fw_build_id[160];
    uint8_t  num_macs;
    uint32_t voltage_mv;
    uint32_t time_freq_hz;
    uint32_t otp_version;
    uint32_t eeprom_read_timeout;
    uint64_t fw_caps;
    uint32_t rd_card_chain_cap;
    uint32_t dev_mem_count;
    wcn_qmi_dev_mem_t dev_mem[WCN_QMI_MAX_DEV_MEM];

    /* BDF / REGDB / M3 summary */
    uint32_t regdb_size;
    uint32_t bdf_size;
    uint8_t  bdf_type;
    char     bdf_matched_name[200];
    uint32_t m3_size;
} wcn_qmi_target_info_t;

typedef struct _wcn_qmi_ctx {
    wcn_mhi_ctx_t *mhi;
    bool           verbose;

    /* QRTR state */
    bool           hello_rx;
    bool           hello_tx;
    uint32_t       peer_node;
    bool           srv_found;
    uint32_t       srv_service;
    uint32_t       srv_instance;
    uint32_t       srv_node;
    uint32_t       srv_port;
    uint64_t       qrtr_rx_pkts;
    uint64_t       qrtr_tx_pkts;
    uint64_t       qrtr_resume_tx_cnt;

    /* QMI transaction state */
    uint16_t       next_txn_id;
    bool           resp_ready;
    uint16_t       resp_txn_id;
    uint16_t       resp_msg_id;
    uint16_t       resp_result;
    uint16_t       resp_error;
    uint16_t       resp_body_len;
    uint8_t        resp_body[WCN_QMI_MAX_RESP_BYTES];

    /* Async indications */
    bool           req_mem_pending;
    uint32_t       req_mem_count;
    wcn_qmi_mem_req_seg_t req_mem_segs[WCN_QMI_MAX_MEM_SEGS];

    bool           fw_mem_ready;
    bool           fw_ready;
    bool           fw_init_done;
    bool           cal_done;

    /* Firmware DMA buffers (MUST be freed AFTER wcn_mhi_power_down!) */
    uint32_t       fwmem_count;
    wcn_dma_buf_t  fwmem[WCN_QMI_MAX_MEM_SEGS];
    int32_t        fwmem_types[WCN_QMI_MAX_MEM_SEGS];
    uint32_t       fwmem_req_sizes[WCN_QMI_MAX_MEM_SEGS];
    wcn_dma_buf_t  m3_dma;

    wcn_qmi_target_info_t target;
} wcn_qmi_ctx_t;

/* Callback suitable for wcn_mhi_start_ipcr(mhi, wcn_qmi_ipcr_rx_cb, &qmi) */
void wcn_qmi_init(wcn_qmi_ctx_t *q, wcn_mhi_ctx_t *mhi, bool verbose);
void wcn_qmi_ipcr_rx_cb(void *user_ctx, const uint8_t *data, uint32_t len);

/* Full M2b QMI boot sequence through QMI_WLFW_FW_READY_IND_V01 (+ optional WLAN_INI_REQ) */
bool wcn_qmi_boot(wcn_qmi_ctx_t *q, const char *board2_path,
                  const char *m3_path, bool send_wlan_ini);

/* M2c QMI firmware start / stop helpers */
#define WCN_QMI_FW_MODE_MISSION     0U
#define WCN_QMI_FW_MODE_OFF         4U

typedef struct _wcn_qmi_ce_tgt_cfg {
    uint32_t pipe_num;
    int32_t  pipe_dir;
    uint32_t nentries;
    uint32_t nbytes_max;
    uint32_t flags;
} wcn_qmi_ce_tgt_cfg_t;

typedef struct _wcn_qmi_ce_svc_cfg {
    uint32_t service_id;
    int32_t  pipe_dir;
    uint32_t pipe_num;
} wcn_qmi_ce_svc_cfg_t;

bool wcn_qmi_wlan_ini_send(wcn_qmi_ctx_t *q);
bool wcn_qmi_wlan_cfg_send(wcn_qmi_ctx_t *q,
                           const wcn_qmi_ce_tgt_cfg_t *tgt_cfg, uint32_t tgt_cnt,
                           const wcn_qmi_ce_svc_cfg_t *svc_cfg, uint32_t svc_cnt,
                           const uint32_t *shadow_v3, uint32_t shadow_cnt);
bool wcn_qmi_wlan_mode_send(wcn_qmi_ctx_t *q, uint32_t mode);

/* Free all QMI-allocated DMA regions (call ONLY AFTER wcn_mhi_power_down!) */
void wcn_qmi_free_dma(wcn_qmi_ctx_t *q);

#endif /* WCN_QMI_H */
