/* wcn_htc_wmi.h - User-mode HTC + WMI + HTT version handshake for WCN7850
 *                 running over wcn_ce (Copy Engine HAL SRNG).
 * Hardware references: Linux ath12k and OpenBSD qwz (see README.md).
 */

#ifndef WCN_HTC_WMI_H
#define WCN_HTC_WMI_H

#include "wcn_ce.h"
#include <stdint.h>
#include <stdbool.h>

#define WCN_HTC_EP_COUNT            9U
#define WCN_HTC_MAX_CTRL_RESP       256U
#define WCN_WMI_SVC_BITMAP_WORDS    16U /* 512 bits */

/* WMI VDEV / PDEV constants for Monitor Mode (WCN7850) */
#define WCN_WMI_VDEV_TYPE_AP                    1U
#define WCN_WMI_VDEV_TYPE_STA                   2U
#define WCN_WMI_VDEV_TYPE_MONITOR               4U
#define WCN_WMI_VDEV_SUBTYPE_NONE               0U

#define WCN_WMI_PDEV_PARAM_TX_CHAIN_MASK        0x01U
#define WCN_WMI_PDEV_PARAM_RX_CHAIN_MASK        0x02U
#define WCN_WMI_PDEV_PARAM_DYNAMIC_BW           0x0AU
#define WCN_WMI_PDEV_PARAM_PMF_QOS              0x22U
#define WCN_WMI_PDEV_PARAM_ARP_AC_OVERRIDE      0x23U
#define WCN_WMI_PDEV_PARAM_IDLE_PS_CONFIG       0x2CU
#define WCN_WMI_PDEV_PARAM_MESH_MCAST_ENABLE    0x8FU

#define WCN_WMI_VDEV_PARAM_RTS_THRESHOLD        0x01U
#define WCN_WMI_VDEV_PARAM_NSS                  0x22U
#define WCN_WMI_VDEV_PARAM_TX_ENCAP_TYPE        0x30U
#define WCN_WMI_VDEV_PARAM_RX_DECAP_TYPE        0x5BU

#define WCN_WMI_TXRX_RAW                        0U
#define WCN_WMI_TXRX_NATIVE_WIFI                1U
#define WCN_WMI_TXRX_ETHERNET                   2U

/* WMI PHY modes (enum wmi_phy_mode) */
#define WCN_WMI_MODE_11A                        0U
#define WCN_WMI_MODE_11G                        1U
#define WCN_WMI_MODE_11NA_HT20                  4U
#define WCN_WMI_MODE_11NG_HT20                  5U
#define WCN_WMI_MODE_11AC_VHT20                 8U
#define WCN_WMI_MODE_11AC_VHT40                 9U
#define WCN_WMI_MODE_11AC_VHT80                 10U
#define WCN_WMI_MODE_11AX_HE20                  16U
#define WCN_WMI_MODE_11AX_HE40                  17U
#define WCN_WMI_MODE_11AX_HE80                  18U
#define WCN_WMI_MODE_11AX_HE160                 20U
#define WCN_WMI_MODE_11AX_HE20_2G               21U
#define WCN_WMI_MODE_11AX_HE40_2G               22U
#define WCN_WMI_MODE_11BE_EHT20                 24U
#define WCN_WMI_MODE_11BE_EHT40                 25U
#define WCN_WMI_MODE_11BE_EHT80                 26U
#define WCN_WMI_MODE_11BE_EHT160                28U
#define WCN_WMI_MODE_11BE_EHT320                30U
#define WCN_WMI_MODE_11BE_EHT20_2G              31U
#define WCN_WMI_MODE_11BE_EHT40_2G              32U

/* WMI channel info flags */
#define WCN_WMI_CHAN_INFO_PASSIVE               (1UL << 7)
#define WCN_WMI_CHAN_INFO_DFS                   (1UL << 10)
#define WCN_WMI_CHAN_INFO_PSC                   (1UL << 18)

#define WCN_WMI_SVC_HW_DB2DBM_CONVERSION        178U

typedef bool (*wcn_pre_wmi_init_cb_t)(void *ctx);
typedef void (*wcn_wmi_mgmt_tx_compl_cb_t)(void *ctx, uint32_t desc_id, uint32_t status);

typedef struct _wcn_htc_ep {
    uint8_t  eid;
    uint16_t service_id;
    uint8_t  ul_pipe;
    uint8_t  dl_pipe;
    uint16_t max_msg_len;
    bool     credit_flow;
    int32_t  tx_credits;
    uint8_t  seq_no;
} wcn_htc_ep_t;

typedef struct _wcn_wmi_info {
    /* From WMI_SERVICE_READY_EVENT */
    bool     svc_ready_seen;
    uint32_t fw_build_vers;
    uint32_t phy_capability;
    uint32_t num_rf_chains;
    uint32_t txrx_chainmask;
    uint32_t ht_cap_info;
    uint32_t vht_cap_info;
    uint32_t max_num_scan_channels;
    uint32_t hw_bd_id;
    uint32_t max_supported_macs;
    uint32_t num_msdu_desc;
    uint32_t num_mem_reqs;

    /* Service bitmap (bits 0..511) */
    bool     svc_avail_seen;
    uint32_t svc_map[WCN_WMI_SVC_BITMAP_WORDS];

    /* From WMI_SERVICE_READY_EXT / EXT2 */
    bool     svc_ready_ext_seen;
    bool     svc_ready_ext2_seen;
    uint32_t fw_build_vers_ext;
    uint32_t num_hw_modes;
    uint32_t num_phy;
    uint32_t reg_db_version;
    uint32_t peer_metadata_ver;
    uint32_t supported_bands;
    uint32_t low_2g_freq;
    uint32_t high_2g_freq;
    uint32_t low_5g_freq;
    uint32_t high_5g_freq;

    /* From WMI_READY_EVENT */
    bool     ready_seen;
    uint8_t  mac_addr[6];
    uint32_t init_status;
    uint32_t fw_abi_vers[6];
    uint32_t num_total_peers;
    uint32_t num_extra_mac_addr;
    uint32_t max_ast_index;
    uint32_t pktlog_checksum;

    /* From WMI_PDEV_SET_HW_MODE_RESP_EVENT */
    bool     hw_mode_resp_seen;
    uint32_t hw_mode_status;

    /* From HTT_T2H_MSG_TYPE_VERSION_CONF */
    bool     htt_ver_seen;
    uint8_t  htt_ver_major;
    uint8_t  htt_ver_minor;

    /* VDEV lifecycle events */
    bool     vdev_start_resp_seen;
    uint32_t vdev_start_resp_vdev_id;
    uint32_t vdev_start_resp_status;
    uint32_t vdev_start_resp_mac_id;

    bool     vdev_stopped_seen;
    uint32_t vdev_stopped_vdev_id;

    bool     vdev_deleted_seen;
    uint32_t vdev_deleted_vdev_id;

    /* Counters */
    uint64_t wmi_rx_events;
    uint64_t wmi_tx_cmds;
    uint64_t htt_rx_msgs;
    uint64_t htt_tx_msgs;
    uint64_t reg_chan_list_events;
    uint64_t mgmt_rx_events;

    /* MGMT TX completion (M5) */
    uint64_t mgmt_tx_compl_events;
    uint32_t mgmt_tx_compl_ok;
    uint32_t mgmt_tx_compl_err;
    uint32_t mgmt_tx_last_desc_id;
    uint32_t mgmt_tx_last_status;
} wcn_wmi_info_t;

typedef struct _wcn_htc_wmi_ctx {
    wcn_mhi_ctx_t *mhi;
    wcn_ce_ctx_t  *ce;
    bool           verbose;

    /* HTC state */
    uint16_t       total_tx_credits;
    uint16_t       target_credit_size;
    uint8_t        max_endpoints;
    wcn_htc_ep_t   ep[WCN_HTC_EP_COUNT];
    uint8_t        wmi_eid;
    uint8_t        htt_eid;
    bool           wmi_connected;
    bool           htt_connected;

    bool           ctl_resp_ready;
    uint32_t       ctl_resp_len;
    uint8_t        ctl_resp_buf[WCN_HTC_MAX_CTRL_RESP];

    uint64_t       htc_rx_pkts;
    uint64_t       htc_tx_pkts;
    uint64_t       htc_credit_reports;

    wcn_wmi_mgmt_tx_compl_cb_t mgmt_tx_compl_cb;
    void                      *mgmt_tx_compl_ctx;

    wcn_wmi_info_t wmi;
} wcn_htc_wmi_ctx_t;

void wcn_htc_wmi_init(wcn_htc_wmi_ctx_t *hw, wcn_mhi_ctx_t *mhi,
                      wcn_ce_ctx_t *ce, bool verbose);

/* CE RX callback to pass to wcn_ce_init_hw() */
void wcn_htc_ce_rx_cb(void *user_ctx, uint8_t pipe_id,
                      const uint8_t *data, uint32_t len);

/* Full M2c handshake (+ optional callback between WMI_SERVICE_READY and WMI_INIT_CMD):
 *   HTC READY -> CONNECT HTT & WMI -> HTC SETUP_COMPLETE_EX
 *   -> WMI SERVICE_READY (+ AVAIL + EXT + EXT2)
 *   -> [pre_init_cb(pre_init_ctx)]
 *   -> WMI_INIT_CMD -> WMI_READY_EVENT (reads factory MAC!)
 *   -> WMI_PDEV_SET_HW_MODE(DBS) -> HTT_VERSION_REQ/CONF
 */
bool wcn_htc_wmi_bringup_ex(wcn_htc_wmi_ctx_t *hw, bool set_dbs_mode, bool check_htt_ver,
                            wcn_pre_wmi_init_cb_t pre_init_cb, void *pre_init_ctx);
bool wcn_htc_wmi_bringup(wcn_htc_wmi_ctx_t *hw, bool set_dbs_mode, bool check_htt_ver);

/* Service bitmap query */
bool wcn_wmi_svc_supported(const wcn_htc_wmi_ctx_t *hw, uint32_t bit);

/* M3 WMI PDEV / Monitor VDEV control APIs (WCN7850: pdev_id = 0) */
bool wcn_wmi_pdev_set_param(wcn_htc_wmi_ctx_t *hw, uint32_t pdev_id,
                            uint32_t param_id, uint32_t param_val);
bool wcn_wmi_vdev_create(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id,
                         uint32_t vdev_type, uint32_t vdev_subtype,
                         const uint8_t mac[6], uint32_t pdev_id,
                         uint32_t tx_streams, uint32_t rx_streams);
bool wcn_wmi_vdev_set_param(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id,
                            uint32_t param_id, uint32_t param_val);
bool wcn_wmi_vdev_start(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id,
                        uint32_t mhz, uint32_t cfreq1, uint32_t cfreq2,
                        uint32_t phymode, uint32_t chan_flags,
                        uint32_t tx_streams, uint32_t rx_streams,
                        uint32_t *out_mac_id);
bool wcn_wmi_vdev_up(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id, const uint8_t bssid[6]);
bool wcn_wmi_vdev_stop(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id);
bool wcn_wmi_vdev_down(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id);
bool wcn_wmi_vdev_delete(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id);
bool wcn_wmi_peer_create(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id, const uint8_t peer_mac[6]);
bool wcn_wmi_peer_delete(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id, const uint8_t peer_mac[6]);

/* Raw HTT H2T send over CE4 (eid = htt_eid) & single non-blocking CE/MHI poll */
bool wcn_htt_send(wcn_htc_wmi_ctx_t *hw, const uint8_t *data, uint32_t len);
void wcn_htc_poll_once(wcn_htc_wmi_ctx_t *hw);

/* Raw WMI command send (M5: used by wcn_tx for WMI_MGMT_TX_SEND_CMDID) */
bool wcn_wmi_send_raw_cmd(wcn_htc_wmi_ctx_t *hw, uint32_t cmd_id,
                          const uint8_t *tlv_body, uint32_t tlv_len);
void wcn_wmi_set_mgmt_tx_compl_cb(wcn_htc_wmi_ctx_t *hw,
                                  wcn_wmi_mgmt_tx_compl_cb_t cb, void *ctx);

#endif /* WCN_HTC_WMI_H */
