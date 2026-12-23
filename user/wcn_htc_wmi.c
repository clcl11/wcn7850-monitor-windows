/* wcn_htc_wmi.c - User-mode HTC + WMI + HTT handshake for WCN7850 */

#include "wcn_htc_wmi.h"
#include <stdio.h>
#include <string.h>

/* ---- HTC protocol constants ---- */

#define HTC_SVC_ID_RSVD_CTRL                    0x0001U
#define HTC_SVC_ID_WMI_CONTROL                  0x0100U
#define HTC_SVC_ID_HTT_DATA_MSG                 0x0300U

#define HTC_MSG_READY_ID                        1U
#define HTC_MSG_CONNECT_SERVICE_ID              2U
#define HTC_MSG_CONNECT_SERVICE_RESP_ID         3U
#define HTC_MSG_SETUP_COMPLETE_EX_ID            5U

#define HTC_TX_FLAG_NEED_CREDIT_UPDATE          0x01U
#define HTC_RX_FLAG_TRAILER_PRESENT             0x02U
#define HTC_CONN_FLAG_DISABLE_CREDIT_FLOW_CTRL  0x0008U
#define HTC_RECORD_CREDITS                      1U

/* ---- WMI protocol constants (exact values verified against qwzreg.h) ---- */

#define WMI_INIT_CMDID                          0x0001U
#define WMI_PDEV_SET_PARAM_CMDID                0x4003U
#define WMI_PDEV_SET_HW_MODE_CMDID              0x401EU
#define WMI_VDEV_CREATE_CMDID                   0x5001U
#define WMI_VDEV_DELETE_CMDID                   0x5002U
#define WMI_VDEV_START_REQUEST_CMDID            0x5003U
#define WMI_VDEV_UP_CMDID                       0x5005U
#define WMI_VDEV_STOP_CMDID                     0x5006U
#define WMI_VDEV_DOWN_CMDID                     0x5007U
#define WMI_VDEV_SET_PARAM_CMDID                0x5008U
#define WMI_PEER_CREATE_CMDID                   0x6001U
#define WMI_PEER_DELETE_CMDID                   0x6002U

#define WMI_SERVICE_READY_EVENTID               0x0001U
#define WMI_READY_EVENTID                       0x0002U
#define WMI_SERVICE_AVAILABLE_EVENTID           0x0003U
#define WMI_SERVICE_READY_EXT_EVENTID           0x4009U
#define WMI_PDEV_SET_HW_MODE_RESP_EVENTID       0x4010U
#define WMI_SERVICE_READY_EXT2_EVENTID          0x4022U
#define WMI_VDEV_START_RESP_EVENTID             0x5001U
#define WMI_VDEV_STOPPED_EVENTID                0x5002U
#define WMI_VDEV_DELETE_RESP_EVENTID            0x5006U
#define WMI_MGMT_RX_EVENTID                     0x7001U
#define WMI_MGMT_TX_COMPLETION_EVENTID          0x7006U
#define WMI_REG_CHAN_LIST_CC_EVENTID            0x3A001U
#define WMI_REG_CHAN_LIST_CC_EXT_EVENTID        0x3A003U

#define WMI_TAG_ARRAY_UINT32                    0x0010U
#define WMI_TAG_ARRAY_STRUCT                    0x0012U
#define WMI_TAG_ARRAY_FIXED_STRUCT              0x0013U
#define WMI_TAG_SERVICE_READY_EVENT             0x0020U
#define WMI_TAG_READY_EVENT                     0x0023U
#define WMI_TAG_VDEV_START_RESPONSE_EVENT       0x0028U
#define WMI_TAG_VDEV_STOPPED_EVENT              0x0029U
#define WMI_TAG_INIT_CMD                        0x004AU
#define WMI_TAG_RESOURCE_CONFIG                 0x004BU
#define WMI_TAG_CHANNEL                         0x0050U
#define WMI_TAG_PDEV_SET_PARAM_CMD              0x0052U
#define WMI_TAG_VDEV_CREATE_CMD                 0x0056U
#define WMI_TAG_VDEV_DELETE_CMD                 0x0057U
#define WMI_TAG_VDEV_START_REQUEST_CMD          0x0058U
#define WMI_TAG_VDEV_UP_CMD                     0x005CU
#define WMI_TAG_VDEV_STOP_CMD                   0x005DU
#define WMI_TAG_VDEV_DOWN_CMD                   0x005EU
#define WMI_TAG_VDEV_SET_PARAM_CMD              0x005FU
#define WMI_TAG_PEER_CREATE_CMD                 0x0061U
#define WMI_TAG_PEER_DELETE_CMD                 0x0062U
#define WMI_TAG_VDEV_TXRX_STREAMS               0x019BU
#define WMI_TAG_SERVICE_READY_EXT_EVENT         0x01ACU
#define WMI_TAG_VDEV_DELETE_RESP_EVENT          0x01C2U
#define WMI_TAG_PDEV_SET_HW_MODE_CMD            0x0203U
#define WMI_TAG_PDEV_SET_HW_MODE_RESP_EVENT     0x0206U
#define WMI_TAG_MAC_PHY_CAPABILITIES            0x0210U
#define WMI_TAG_SOC_MAC_PHY_HW_MODE_CAPS        0x0212U
#define WMI_TAG_SOC_HAL_REG_CAPABILITIES        0x0214U
#define WMI_TAG_SERVICE_AVAILABLE_EVENT         0x022FU
#define WMI_TAG_SERVICE_READY_EXT2_EVENT        0x0334U
#define WMI_TAG_MGMT_TX_COMPL_EVENT             0x01A7U

#define WMI_TLV_SERVICE_EXT2_MSG                        220U
#define WMI_TLV_SERVICE_REG_CC_EXT_EVENT_SUPPORT        281U
#define WMI_TLV_SERVICE_PEER_METADATA_V1A_V1B_SUPPORT   365U

#define WMI_RSRC_CFG_FLAG1_BSS_CHANNEL_INFO_64          (1UL << 5)
#define WMI_RSRC_CFG_FLAG1_ACK_RSSI                     (1UL << 18)
#define WMI_RSRC_CFG_FLAG2_CALC_NEXT_DTIM_COUNT_SET     (1UL << 9)
#define WMI_RSRC_CFG_FLAG2_FW_AST_INDICATION_DISABLE    (1UL << 18)
#define WMI_CFG_HOST_SERVICE_FLAG_REG_CC_EXT            4U
#define WMI_PEER_METADATA_V1A                           2U

#define WMI_VDEV_MBSSID_FLAGS_NON_MBSSID_AP             (1UL << 0)
#define WMI_VDEV_START_LDPC_RX_ENABLED                  (1UL << 3)
#define WMI_TPC_CHAINMASK_CONFIG_BAND_2G                0U
#define WMI_TPC_CHAINMASK_CONFIG_BAND_5G                1U

#define WMI_HOST_HW_MODE_DBS                            1U
#define WMI_PDEV_ID_SOC                                 0U

/* HTT version messages */
#define HTT_H2T_MSG_TYPE_VERSION_REQ                    0U
#define HTT_T2H_MSG_TYPE_VERSION_CONF                   0U

#pragma pack(push, 1)
typedef struct _htc_hdr {
    uint32_t htc_info;
    uint32_t ctrl_info;
} htc_hdr_t;

typedef struct _htc_conn_svc {
    uint32_t msg_svc_id;
    uint32_t flags_len;
} htc_conn_svc_t;

typedef struct _htc_conn_svc_resp {
    uint32_t msg_svc_id;
    uint32_t flags_len;
    uint32_t svc_meta_pad;
} htc_conn_svc_resp_t;

typedef struct _htc_setup_complete_ex {
    uint32_t msg_id;
    uint32_t flags;
    uint32_t max_msgs_per_bundled_recv;
} htc_setup_complete_ex_t;

typedef struct _wmi_cmd_hdr {
    uint32_t cmd_id;
} wmi_cmd_hdr_t;

typedef struct _wmi_abi_version {
    uint32_t abi_version_0;
    uint32_t abi_version_1;
    uint32_t abi_version_ns_0;
    uint32_t abi_version_ns_1;
    uint32_t abi_version_ns_2;
    uint32_t abi_version_ns_3;
} wmi_abi_version_t;

typedef struct _wmi_init_cmd {
    uint32_t          tlv_header;
    wmi_abi_version_t host_abi_vers;
    uint32_t          num_host_mem_chunks;
} wmi_init_cmd_t;

typedef struct _wmi_resource_config {
    uint32_t tlv_header;
    uint32_t num_vdevs;
    uint32_t num_peers;
    uint32_t num_offload_peers;
    uint32_t num_offload_reorder_buffs;
    uint32_t num_peer_keys;
    uint32_t num_tids;
    uint32_t ast_skid_limit;
    uint32_t tx_chain_mask;
    uint32_t rx_chain_mask;
    uint32_t rx_timeout_pri[4];
    uint32_t rx_decap_mode;
    uint32_t scan_max_pending_req;
    uint32_t bmiss_offload_max_vdev;
    uint32_t roam_offload_max_vdev;
    uint32_t roam_offload_max_ap_profiles;
    uint32_t num_mcast_groups;
    uint32_t num_mcast_table_elems;
    uint32_t mcast2ucast_mode;
    uint32_t tx_dbg_log_size;
    uint32_t num_wds_entries;
    uint32_t dma_burst_size;
    uint32_t mac_aggr_delim;
    uint32_t rx_skip_defrag_timeout_dup_detection_check;
    uint32_t vow_config;
    uint32_t gtk_offload_max_vdev;
    uint32_t num_msdu_desc;
    uint32_t max_frag_entries;
    uint32_t num_tdls_vdevs;
    uint32_t num_tdls_conn_table_entries;
    uint32_t beacon_tx_offload_max_vdev;
    uint32_t num_multicast_filter_entries;
    uint32_t num_wow_filters;
    uint32_t num_keep_alive_pattern;
    uint32_t keep_alive_pattern_size;
    uint32_t max_tdls_concurrent_sleep_sta;
    uint32_t max_tdls_concurrent_buffer_sta;
    uint32_t wmi_send_separate;
    uint32_t num_ocb_vdevs;
    uint32_t num_ocb_channels;
    uint32_t num_ocb_schedules;
    uint32_t flag1;
    uint32_t smart_ant_cap;
    uint32_t bk_minfree;
    uint32_t be_minfree;
    uint32_t vi_minfree;
    uint32_t vo_minfree;
    uint32_t alloc_frag_desc_for_data_pkt;
    uint32_t num_ns_ext_tuples_cfg;
    uint32_t bpf_instruction_size;
    uint32_t max_bssid_rx_filters;
    uint32_t use_pdev_id;
    uint32_t max_num_dbs_scan_duty_cycle;
    uint32_t max_num_group_keys;
    uint32_t peer_map_unmap_version;
    uint32_t sched_params;
    uint32_t twt_ap_pdev_count;
    uint32_t twt_ap_sta_count;
    uint32_t max_nlo_ssids;
    uint32_t num_pkt_filters;
    uint32_t num_max_sta_vdevs;
    uint32_t max_bssid_indicator;
    uint32_t ul_resp_config;
    uint32_t msdu_flow_override_config0;
    uint32_t msdu_flow_override_config1;
    uint32_t flags2;
    uint32_t host_service_flags;
    uint32_t max_rnr_neighbours;
    uint32_t ema_max_vap_cnt;
    uint32_t ema_max_profile_period;
} wmi_resource_config_t;

typedef struct _wmi_pdev_set_hw_mode_cmd {
    uint32_t tlv_header;
    uint32_t pdev_id;
    uint32_t hw_mode_index;
    uint32_t num_band_to_mac;
} wmi_pdev_set_hw_mode_cmd_t;

typedef struct _wmi_service_ready_ev_fixed {
    uint32_t          fw_build_vers;
    wmi_abi_version_t fw_abi_vers;
    uint32_t          phy_capability;
    uint32_t          max_frag_entry;
    uint32_t          num_rf_chains;
    uint32_t          ht_cap_info;
    uint32_t          vht_cap_info;
    uint32_t          vht_supp_mcs;
    uint32_t          hw_min_tx_power;
    uint32_t          hw_max_tx_power;
    uint32_t          sys_cap_info;
    uint32_t          min_pkt_size_enable;
    uint32_t          max_bcn_ie_size;
    uint32_t          num_mem_reqs;
    uint32_t          max_num_scan_channels;
    uint32_t          hw_bd_id;
    uint32_t          hw_bd_info[5];
    uint32_t          max_supported_macs;
    uint32_t          wmi_fw_sub_feat_caps;
    uint32_t          num_dbs_hw_modes;
    uint32_t          txrx_chainmask;
    uint32_t          default_dbs_hw_mode_index;
    uint32_t          num_msdu_desc;
} wmi_service_ready_ev_fixed_t;

typedef struct _wmi_ready_ev_fixed {
    wmi_abi_version_t fw_abi_vers;
    uint8_t           mac_addr[6];
    uint8_t           mac_pad[2];
    uint32_t          status;
    uint32_t          num_dscp_table;
    uint32_t          num_extra_mac_addr;
    uint32_t          num_total_peers;
    uint32_t          num_extra_peers;
    uint32_t          max_ast_index;
    uint32_t          pktlog_defs_checksum;
} wmi_ready_ev_fixed_t;

typedef struct _wmi_pdev_set_param_cmd {
    uint32_t tlv_header;
    uint32_t pdev_id;
    uint32_t param_id;
    uint32_t param_value;
} wmi_pdev_set_param_cmd_t;

typedef struct _wmi_vdev_create_cmd {
    uint32_t tlv_header;
    uint32_t vdev_id;
    uint32_t vdev_type;
    uint32_t vdev_subtype;
    uint8_t  vdev_macaddr[6];
    uint8_t  vdev_macpad[2];
    uint32_t num_cfg_txrx_streams;
    uint32_t pdev_id;
    uint32_t mbssid_flags;
    uint32_t mbssid_tx_vdev_id;
    uint32_t vdev_stats_id_valid; /* mandatory trailing fields on WCN7850 */
    uint32_t vdev_stats_id;
} wmi_vdev_create_cmd_t;

typedef struct _wmi_vdev_txrx_streams {
    uint32_t tlv_header;
    uint32_t band;
    uint32_t supported_tx_streams;
    uint32_t supported_rx_streams;
} wmi_vdev_txrx_streams_t;

typedef struct _wmi_vdev_set_param_cmd {
    uint32_t tlv_header;
    uint32_t vdev_id;
    uint32_t param_id;
    uint32_t param_value;
} wmi_vdev_set_param_cmd_t;

typedef struct _wmi_vdev_start_req_cmd {
    uint32_t tlv_header;
    uint32_t vdev_id;
    uint32_t requestor_id;
    uint32_t beacon_interval;
    uint32_t dtim_period;
    uint32_t flags;
    uint32_t ssid_len;
    uint8_t  ssid[32];
    uint32_t bcn_tx_rate;
    uint32_t bcn_txpower;
    uint32_t num_noa_descriptors;
    uint32_t disable_hw_ack;
    uint32_t preferred_tx_streams;
    uint32_t preferred_rx_streams;
    uint32_t he_ops;
    uint32_t cac_duration_ms;
    uint32_t regdomain;
    uint32_t min_data_rate;
    uint32_t mbssid_flags;
    uint32_t mbssid_tx_vdev_id;
    uint32_t eht_ops;      /* mandatory trailing fields on WCN7850 */
    uint32_t punct_bitmap; /* 0xFFFFFFFF = no puncturing */
} wmi_vdev_start_req_cmd_t;

typedef struct _wmi_channel_param {
    uint32_t tlv_header;
    uint32_t mhz;
    uint32_t band_center_freq1;
    uint32_t band_center_freq2;
    uint32_t info;
    uint32_t reg_info_1;
    uint32_t reg_info_2;
} wmi_channel_param_t;

typedef struct _wmi_vdev_up_cmd {
    uint32_t tlv_header;
    uint32_t vdev_id;
    uint32_t vdev_assoc_id;
    uint8_t  vdev_bssid[6];
    uint8_t  vdev_bssid_pad[2];
    uint8_t  tx_vdev_bssid[6];
    uint8_t  tx_vdev_bssid_pad[2];
    uint32_t nontx_profile_idx;
    uint32_t nontx_profile_cnt;
} wmi_vdev_up_cmd_t;

typedef struct _wmi_vdev_simple_cmd {
    uint32_t tlv_header;
    uint32_t vdev_id;
} wmi_vdev_simple_cmd_t;

typedef struct _wmi_vdev_start_resp_ev {
    uint32_t vdev_id;
    uint32_t requestor_id;
    uint32_t resp_type;
    uint32_t status;
    uint32_t chain_mask;
    uint32_t smps_mode;
    uint32_t mac_id;
    uint32_t cfgd_tx_streams;
    uint32_t cfgd_rx_streams;
    uint32_t max_allowed_tx_power;
} wmi_vdev_start_resp_ev_t;
#pragma pack(pop)

C_ASSERT(sizeof(htc_hdr_t) == 8);
C_ASSERT(sizeof(htc_conn_svc_t) == 8);
C_ASSERT(sizeof(htc_conn_svc_resp_t) == 12);
C_ASSERT(sizeof(htc_setup_complete_ex_t) == 12);
C_ASSERT(sizeof(wmi_init_cmd_t) == 32);
C_ASSERT(sizeof(wmi_resource_config_t) == 292);
C_ASSERT(sizeof(wmi_pdev_set_hw_mode_cmd_t) == 16);
C_ASSERT(sizeof(wmi_pdev_set_param_cmd_t) == 16);
C_ASSERT(sizeof(wmi_vdev_create_cmd_t) == 48);
C_ASSERT(sizeof(wmi_vdev_txrx_streams_t) == 16);
C_ASSERT(sizeof(wmi_vdev_set_param_cmd_t) == 16);
C_ASSERT(sizeof(wmi_vdev_start_req_cmd_t) == 116);
C_ASSERT(sizeof(wmi_channel_param_t) == 28);
C_ASSERT(sizeof(wmi_vdev_up_cmd_t) == 36);
C_ASSERT(sizeof(wmi_vdev_simple_cmd_t) == 8);
C_ASSERT(sizeof(wmi_vdev_start_resp_ev_t) == 40);

/* ---- Little-endian & bitmap helpers ---- */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t wmi_tlv_hdr(uint16_t tag, uint16_t len)
{
    return ((uint32_t)tag << 16) | (uint32_t)len;
}

static void svc_set_bit(wcn_wmi_info_t *w, uint32_t bit)
{
    if (bit < WCN_WMI_SVC_BITMAP_WORDS * 32U)
        w->svc_map[bit >> 5] |= (1UL << (bit & 31U));
}

static bool svc_test_bit(const wcn_wmi_info_t *w, uint32_t bit)
{
    if (bit >= WCN_WMI_SVC_BITMAP_WORDS * 32U)
        return false;
    return (w->svc_map[bit >> 5] & (1UL << (bit & 31U))) != 0;
}

static void poll_all(wcn_htc_wmi_ctx_t *hw, uint32_t wait_ms)
{
    wcn_mhi_poll(hw->mhi, wait_ms, false);
    (void)wcn_ce_poll(hw->ce);
}

/* ---- WMI TLV event parsers ---- */

static void parse_wmi_service_ready(wcn_htc_wmi_ctx_t *hw, const uint8_t *buf, uint32_t len)
{
    size_t off = 0;
    bool bm_done = false;

    while (off + 4U <= len) {
        uint32_t hdr = rd32(buf + off);
        uint16_t tag = (uint16_t)(hdr >> 16);
        uint16_t tlen = (uint16_t)(hdr & 0xFFFFU);
        off += 4U;
        if (off + tlen > len)
            break;

        if (tag == WMI_TAG_SERVICE_READY_EVENT && tlen >= sizeof(wmi_service_ready_ev_fixed_t)) {
            wmi_service_ready_ev_fixed_t ev;
            memcpy(&ev, buf + off, sizeof(ev));
            hw->wmi.svc_ready_seen        = true;
            hw->wmi.fw_build_vers         = ev.fw_build_vers;
            hw->wmi.phy_capability        = ev.phy_capability;
            hw->wmi.num_rf_chains         = ev.num_rf_chains;
            hw->wmi.txrx_chainmask        = ev.txrx_chainmask;
            hw->wmi.ht_cap_info           = ev.ht_cap_info;
            hw->wmi.vht_cap_info          = ev.vht_cap_info;
            hw->wmi.max_num_scan_channels = ev.max_num_scan_channels;
            hw->wmi.hw_bd_id              = ev.hw_bd_id;
            hw->wmi.max_supported_macs    = ev.max_supported_macs;
            hw->wmi.num_msdu_desc         = ev.num_msdu_desc;
            hw->wmi.num_mem_reqs          = ev.num_mem_reqs;

            printf("[%5llu ms] WMI RX SERVICE_READY: fw_ver=0x%08x rf_chains=%u txrx_mask=0x%08x scan_ch=%u macs=%u mem_reqs=%u\n",
                   wcn_elapsed_ms(hw->mhi), ev.fw_build_vers, ev.num_rf_chains,
                   ev.txrx_chainmask, ev.max_num_scan_channels,
                   ev.max_supported_macs, ev.num_mem_reqs);
        } else if (tag == WMI_TAG_ARRAY_UINT32 && !bm_done && tlen >= 32U * 4U) {
            /* 4 service bits per u32 word (bits 0..127) */
            for (uint32_t i = 0; i < 32U; i++) {
                uint32_t w = rd32(buf + off + i * 4U);
                for (uint32_t b = 0; b < 4U; b++) {
                    if (w & (1UL << b))
                        svc_set_bit(&hw->wmi, i * 4U + b);
                }
            }
            bm_done = true;
        }
        off += tlen;
    }
}

static void parse_wmi_service_available(wcn_htc_wmi_ctx_t *hw, const uint8_t *buf, uint32_t len)
{
    size_t off = 0;

    while (off + 4U <= len) {
        uint32_t hdr = rd32(buf + off);
        uint16_t tag = (uint16_t)(hdr >> 16);
        uint16_t tlen = (uint16_t)(hdr & 0xFFFFU);
        off += 4U;
        if (off + tlen > len)
            break;

        if (tag == WMI_TAG_SERVICE_AVAILABLE_EVENT && tlen >= 20U) {
            /* u32 segment_offset + 4 x u32 bitmap (bits 128..255) */
            for (uint32_t i = 0; i < 4U; i++) {
                uint32_t w = rd32(buf + off + 4U + i * 4U);
                for (uint32_t b = 0; b < 32U; b++) {
                    if (w & (1UL << b))
                        svc_set_bit(&hw->wmi, 128U + i * 32U + b);
                }
            }
            hw->wmi.svc_avail_seen = true;
        } else if (tag == WMI_TAG_ARRAY_UINT32 && tlen >= 16U) {
            /* 4 x u32 ext2 service bitmap (bits 256..383) */
            for (uint32_t i = 0; i < 4U; i++) {
                uint32_t w = rd32(buf + off + i * 4U);
                for (uint32_t b = 0; b < 32U; b++) {
                    if (w & (1UL << b))
                        svc_set_bit(&hw->wmi, 256U + i * 32U + b);
                }
            }
        }
        off += tlen;
    }

    printf("[%5llu ms] WMI RX SERVICE_AVAILABLE: ext2=%d reg_cc_ext=%d peer_meta_v1a=%d\n",
           wcn_elapsed_ms(hw->mhi),
           svc_test_bit(&hw->wmi, WMI_TLV_SERVICE_EXT2_MSG) ? 1 : 0,
           svc_test_bit(&hw->wmi, WMI_TLV_SERVICE_REG_CC_EXT_EVENT_SUPPORT) ? 1 : 0,
           svc_test_bit(&hw->wmi, WMI_TLV_SERVICE_PEER_METADATA_V1A_V1B_SUPPORT) ? 1 : 0);
}

static void parse_wmi_service_ready_ext(wcn_htc_wmi_ctx_t *hw, const uint8_t *buf, uint32_t len)
{
    size_t off = 0;

    while (off + 4U <= len) {
        uint32_t hdr = rd32(buf + off);
        uint16_t tag = (uint16_t)(hdr >> 16);
        uint16_t tlen = (uint16_t)(hdr & 0xFFFFU);
        off += 4U;
        if (off + tlen > len)
            break;

        if (tag == WMI_TAG_SERVICE_READY_EXT_EVENT && tlen >= 44U) {
            hw->wmi.fw_build_vers_ext = rd32(buf + off + 44U - 16U); /* best-effort */
        } else if (tag == WMI_TAG_SOC_MAC_PHY_HW_MODE_CAPS && tlen >= 4U) {
            hw->wmi.num_hw_modes = rd32(buf + off);
        } else if (tag == WMI_TAG_SOC_HAL_REG_CAPABILITIES && tlen >= 4U) {
            hw->wmi.num_phy = rd32(buf + off);
        } else if (tag == WMI_TAG_ARRAY_STRUCT && tlen >= 4U) {
            /* Scan inner TLVs for MAC_PHY_CAPABILITIES */
            size_t sub = 0;
            while (sub + 4U <= tlen) {
                uint32_t shdr = rd32(buf + off + sub);
                uint16_t stag = (uint16_t)(shdr >> 16);
                uint16_t slen = (uint16_t)(shdr & 0xFFFFU);
                sub += 4U;
                if (sub + slen > tlen)
                    break;
                if (stag == WMI_TAG_MAC_PHY_CAPABILITIES && slen >= 58U * 4U) {
                    const uint8_t *mp = buf + off + sub;
                    uint32_t bands = rd32(mp + 4U * 4U);
                    uint32_t tx2g  = rd32(mp + 12U * 4U);
                    uint32_t tx5g  = rd32(mp + 20U * 4U);
                    uint32_t l2 = rd32(mp + 54U * 4U);
                    uint32_t h2 = rd32(mp + 55U * 4U);
                    uint32_t l5 = rd32(mp + 56U * 4U);
                    uint32_t h5 = rd32(mp + 57U * 4U);
                    hw->wmi.supported_bands |= bands;
                    hw->wmi.txrx_chainmask  |= (tx2g | tx5g);
                    if (l2 != 0 && (hw->wmi.low_2g_freq == 0 || l2 < hw->wmi.low_2g_freq))
                        hw->wmi.low_2g_freq = l2;
                    if (h2 > hw->wmi.high_2g_freq)
                        hw->wmi.high_2g_freq = h2;
                    if (l5 != 0 && (hw->wmi.low_5g_freq == 0 || l5 < hw->wmi.low_5g_freq))
                        hw->wmi.low_5g_freq = l5;
                    if (h5 > hw->wmi.high_5g_freq)
                        hw->wmi.high_5g_freq = h5;
                }
                sub += slen;
            }
        }
        off += tlen;
    }

    hw->wmi.svc_ready_ext_seen = true;
    printf("[%5llu ms] WMI RX SERVICE_READY_EXT: hw_modes=%u num_phy=%u bands=0x%x (2G:%u-%u MHz, 5G/6G:%u-%u MHz)\n",
           wcn_elapsed_ms(hw->mhi), hw->wmi.num_hw_modes, hw->wmi.num_phy,
           hw->wmi.supported_bands, hw->wmi.low_2g_freq, hw->wmi.high_2g_freq,
           hw->wmi.low_5g_freq, hw->wmi.high_5g_freq);
}

static void parse_wmi_service_ready_ext2(wcn_htc_wmi_ctx_t *hw, const uint8_t *buf, uint32_t len)
{
    size_t off = 0;

    while (off + 4U <= len) {
        uint32_t hdr = rd32(buf + off);
        uint16_t tag = (uint16_t)(hdr >> 16);
        uint16_t tlen = (uint16_t)(hdr & 0xFFFFU);
        off += 4U;
        if (off + tlen > len)
            break;

        if (tag == WMI_TAG_SERVICE_READY_EXT2_EVENT && tlen >= 32U) {
            hw->wmi.reg_db_version    = rd32(buf + off + 0);
            hw->wmi.peer_metadata_ver = rd32(buf + off + 28) & 0x3U;
        }
        off += tlen;
    }

    hw->wmi.svc_ready_ext2_seen = true;
    printf("[%5llu ms] WMI RX SERVICE_READY_EXT2: reg_db_ver=0x%x peer_meta_ver=%u\n",
           wcn_elapsed_ms(hw->mhi), hw->wmi.reg_db_version, hw->wmi.peer_metadata_ver);
}

static void parse_wmi_ready(wcn_htc_wmi_ctx_t *hw, const uint8_t *buf, uint32_t len)
{
    size_t off = 0;

    while (off + 4U <= len) {
        uint32_t hdr = rd32(buf + off);
        uint16_t tag = (uint16_t)(hdr >> 16);
        uint16_t tlen = (uint16_t)(hdr & 0xFFFFU);
        off += 4U;
        if (off + tlen > len)
            break;

        if (tag == WMI_TAG_READY_EVENT && tlen >= 48U) {
            wmi_ready_ev_fixed_t ev;
            memset(&ev, 0, sizeof(ev));
            memcpy(&ev, buf + off, (tlen < sizeof(ev)) ? tlen : sizeof(ev));
            memcpy(hw->wmi.mac_addr, ev.mac_addr, 6);
            memcpy(hw->wmi.fw_abi_vers, &ev.fw_abi_vers, sizeof(hw->wmi.fw_abi_vers));
            hw->wmi.init_status        = ev.status;
            hw->wmi.num_total_peers    = ev.num_total_peers;
            hw->wmi.num_extra_mac_addr = ev.num_extra_mac_addr;
            hw->wmi.max_ast_index      = ev.max_ast_index;
            hw->wmi.pktlog_checksum    = ev.pktlog_defs_checksum;
            hw->wmi.ready_seen         = true;

            printf("[%5llu ms] WMI RX WMI_READY_EVENT !!! status=%u MAC=%02x:%02x:%02x:%02x:%02x:%02x peers=%u ast=%u\n",
                   wcn_elapsed_ms(hw->mhi), ev.status,
                   ev.mac_addr[0], ev.mac_addr[1], ev.mac_addr[2],
                   ev.mac_addr[3], ev.mac_addr[4], ev.mac_addr[5],
                   ev.num_total_peers, ev.max_ast_index);
        }
        off += tlen;
    }
}

static void wmi_rx_dispatch(wcn_htc_wmi_ctx_t *hw, const uint8_t *data, uint32_t len)
{
    uint32_t evt_id;

    if (len < sizeof(wmi_cmd_hdr_t))
        return;

    evt_id = rd32(data) & 0x00FFFFFFUL;
    hw->wmi.wmi_rx_events++;

    switch (evt_id) {
    case WMI_SERVICE_READY_EVENTID:
        parse_wmi_service_ready(hw, data + 4, len - 4);
        break;
    case WMI_SERVICE_AVAILABLE_EVENTID:
        parse_wmi_service_available(hw, data + 4, len - 4);
        break;
    case WMI_SERVICE_READY_EXT_EVENTID:
        parse_wmi_service_ready_ext(hw, data + 4, len - 4);
        break;
    case WMI_SERVICE_READY_EXT2_EVENTID:
        parse_wmi_service_ready_ext2(hw, data + 4, len - 4);
        break;
    case WMI_READY_EVENTID:
        parse_wmi_ready(hw, data + 4, len - 4);
        break;
    case WMI_PDEV_SET_HW_MODE_RESP_EVENTID: {
        uint32_t st = 0;
        if (len >= 16U) {
            uint32_t hdr = rd32(data + 4);
            if ((hdr >> 16) == WMI_TAG_PDEV_SET_HW_MODE_RESP_EVENT)
                st = rd32(data + 12); /* pdev_id @+8, status @+12 */
        }
        hw->wmi.hw_mode_resp_seen = true;
        hw->wmi.hw_mode_status    = st;
        printf("[%5llu ms] WMI RX PDEV_SET_HW_MODE_RESP: status=%u\n",
               wcn_elapsed_ms(hw->mhi), st);
        break;
    }
    case WMI_VDEV_START_RESP_EVENTID: {
        size_t off = 4U;
        while (off + 4U <= len) {
            uint32_t hdr = rd32(data + off);
            uint16_t tag = (uint16_t)(hdr >> 16);
            uint16_t tlen = (uint16_t)(hdr & 0xFFFFU);
            off += 4U;
            if (off + tlen > len)
                break;
            if (tag == WMI_TAG_VDEV_START_RESPONSE_EVENT &&
                tlen >= sizeof(wmi_vdev_start_resp_ev_t)) {
                wmi_vdev_start_resp_ev_t ev;
                memcpy(&ev, data + off, sizeof(ev));
                hw->wmi.vdev_start_resp_seen    = true;
                hw->wmi.vdev_start_resp_vdev_id = ev.vdev_id;
                hw->wmi.vdev_start_resp_status  = ev.status;
                hw->wmi.vdev_start_resp_mac_id  = ev.mac_id;
                printf("[%5llu ms] WMI RX VDEV_START_RESP: vdev=%u status=%u mac_id=%u "
                       "chain_mask=0x%x tx=%u rx=%u max_pwr=%d\n",
                       wcn_elapsed_ms(hw->mhi), ev.vdev_id, ev.status, ev.mac_id,
                       ev.chain_mask, ev.cfgd_tx_streams, ev.cfgd_rx_streams,
                       (int8_t)(ev.max_allowed_tx_power & 0xFFU));
                break;
            }
            off += tlen;
        }
        break;
    }
    case WMI_VDEV_STOPPED_EVENTID: {
        if (len >= 12U) {
            uint32_t hdr = rd32(data + 4);
            if ((hdr >> 16) == WMI_TAG_VDEV_STOPPED_EVENT) {
                hw->wmi.vdev_stopped_vdev_id = rd32(data + 8);
                hw->wmi.vdev_stopped_seen    = true;
                printf("[%5llu ms] WMI RX VDEV_STOPPED: vdev=%u\n",
                       wcn_elapsed_ms(hw->mhi), hw->wmi.vdev_stopped_vdev_id);
            }
        }
        break;
    }
    case WMI_VDEV_DELETE_RESP_EVENTID: {
        if (len >= 12U) {
            uint32_t hdr = rd32(data + 4);
            if ((hdr >> 16) == WMI_TAG_VDEV_DELETE_RESP_EVENT) {
                hw->wmi.vdev_deleted_vdev_id = rd32(data + 8);
                hw->wmi.vdev_deleted_seen    = true;
                printf("[%5llu ms] WMI RX VDEV_DELETE_RESP: vdev=%u\n",
                       wcn_elapsed_ms(hw->mhi), hw->wmi.vdev_deleted_vdev_id);
            }
        }
        break;
    }
    case WMI_MGMT_RX_EVENTID:
        hw->wmi.mgmt_rx_events++;
        if (hw->verbose && hw->wmi.mgmt_rx_events <= 5U) {
            printf("[%5llu ms] WMI RX MGMT_RX #%llu (len=%u B)\n",
                   wcn_elapsed_ms(hw->mhi), hw->wmi.mgmt_rx_events, len - 4U);
        }
        break;
    case WMI_MGMT_TX_COMPLETION_EVENTID: {
        uint32_t desc_id = 0U, status = 0xFFFFFFFFUL, pdev = 0U;
        size_t off = 4U;
        while (off + 4U <= len) {
            uint32_t hdr = rd32(data + off);
            uint16_t tag = (uint16_t)(hdr >> 16);
            uint16_t tlen = (uint16_t)(hdr & 0xFFFFU);
            off += 4U;
            if (off + tlen > len)
                break;
            if (tag == WMI_TAG_MGMT_TX_COMPL_EVENT && tlen >= 8U) {
                desc_id = rd32(data + off);
                status  = rd32(data + off + 4U);
                if (tlen >= 12U)
                    pdev = rd32(data + off + 8U);
                break;
            }
            off += tlen;
        }
        hw->wmi.mgmt_tx_compl_events++;
        hw->wmi.mgmt_tx_last_desc_id = desc_id;
        hw->wmi.mgmt_tx_last_status  = status;
        if (status == 0U)
            hw->wmi.mgmt_tx_compl_ok++;
        else
            hw->wmi.mgmt_tx_compl_err++;
        if (hw->mgmt_tx_compl_cb)
            hw->mgmt_tx_compl_cb(hw->mgmt_tx_compl_ctx, desc_id, status);
        if (hw->verbose) {
            printf("[%5llu ms] WMI RX MGMT_TX_COMPL: desc=%u status=%u pdev=%u\n",
                   wcn_elapsed_ms(hw->mhi), desc_id, status, pdev);
        }
        break;
    }
    case WMI_REG_CHAN_LIST_CC_EVENTID:
    case WMI_REG_CHAN_LIST_CC_EXT_EVENTID:
        hw->wmi.reg_chan_list_events++;
        printf("[%5llu ms] WMI RX REG_CHAN_LIST (evt=0x%x, len=%u B)\n",
               wcn_elapsed_ms(hw->mhi), evt_id, len - 4);
        break;
    default:
        if (hw->verbose) {
            printf("[%5llu ms] WMI RX evt=0x%x (len=%u B)\n",
                   wcn_elapsed_ms(hw->mhi), evt_id, len - 4);
        }
        break;
    }
}

static void htt_rx_dispatch(wcn_htc_wmi_ctx_t *hw, const uint8_t *data, uint32_t len)
{
    uint32_t w0, msg_type;

    if (len < 4U)
        return;

    hw->wmi.htt_rx_msgs++;
    w0 = rd32(data);
    msg_type = w0 & 0xFFU;

    if (msg_type == HTT_T2H_MSG_TYPE_VERSION_CONF) {
        hw->wmi.htt_ver_minor = (uint8_t)((w0 >> 8) & 0xFFU);
        hw->wmi.htt_ver_major = (uint8_t)((w0 >> 16) & 0xFFU);
        hw->wmi.htt_ver_seen  = true;
        printf("[%5llu ms] HTT RX VERSION_CONF: v%u.%u\n",
               wcn_elapsed_ms(hw->mhi), hw->wmi.htt_ver_major, hw->wmi.htt_ver_minor);
    } else if (hw->verbose) {
        printf("[%5llu ms] HTT RX type=0x%x (len=%u B)\n",
               wcn_elapsed_ms(hw->mhi), msg_type, len);
    }
}

/* ---- HTC RX callback (registered with wcn_ce_init_hw) ---- */

static void htc_process_trailer(wcn_htc_wmi_ctx_t *hw, const uint8_t *buf, uint32_t len)
{
    uint32_t off = 0;
    while (off + 4U <= len) {
        uint8_t id   = buf[off];
        uint8_t rlen = buf[off + 1];
        off += 4U;
        if (off + rlen > len)
            break;

        if (id == HTC_RECORD_CREDITS) {
            uint32_t nrep = rlen / 4U;
            for (uint32_t i = 0; i < nrep; i++) {
                uint8_t eid     = buf[off + i * 4U];
                uint8_t credits = buf[off + i * 4U + 1U];
                if (eid < WCN_HTC_EP_COUNT) {
                    hw->ep[eid].tx_credits += credits;
                    hw->htc_credit_reports++;
                    if (hw->verbose) {
                        printf("[%5llu ms] HTC CREDIT REPORT: ep=%u +%u (now=%d)\n",
                               wcn_elapsed_ms(hw->mhi), eid, credits, hw->ep[eid].tx_credits);
                    }
                }
            }
        }
        off += rlen;
    }
}

void wcn_htc_ce_rx_cb(void *user_ctx, uint8_t pipe_id,
                      const uint8_t *data, uint32_t len)
{
    wcn_htc_wmi_ctx_t *hw = (wcn_htc_wmi_ctx_t *)user_ctx;
    htc_hdr_t hdr;
    uint8_t  eid, flags;
    uint16_t payload_len;
    uint32_t trailer_len = 0;
    uint32_t body_len;
    const uint8_t *body;

    if (!hw || !data || len < sizeof(hdr))
        return;

    hw->htc_rx_pkts++;
    memcpy(&hdr, data, sizeof(hdr));
    eid         = (uint8_t)(hdr.htc_info & 0xFFU);
    flags       = (uint8_t)((hdr.htc_info >> 8) & 0xFFU);
    payload_len = (uint16_t)((hdr.htc_info >> 16) & 0xFFFFU);

    if (eid >= WCN_HTC_EP_COUNT || (uint32_t)sizeof(hdr) + payload_len > len) {
        fprintf(stderr, "[%5llu ms] WARN: HTC RX bad frame CE%u eid=%u plen=%u rx=%u\n",
                wcn_elapsed_ms(hw->mhi), pipe_id, eid, payload_len, len);
        return;
    }

    if (flags & HTC_RX_FLAG_TRAILER_PRESENT) {
        trailer_len = hdr.ctrl_info & 0xFFU;
        if (trailer_len < 4U || trailer_len > payload_len) {
            fprintf(stderr, "[%5llu ms] WARN: HTC RX bad trailer_len=%u plen=%u\n",
                    wcn_elapsed_ms(hw->mhi), trailer_len, payload_len);
            return;
        }
        htc_process_trailer(hw, data + sizeof(hdr) + payload_len - trailer_len, trailer_len);
    }

    if (trailer_len >= payload_len)
        return;

    body     = data + sizeof(hdr);
    body_len = payload_len - trailer_len;

    if (eid == 0) {
        if (body_len >= 2U) {
            uint16_t msg_id = (uint16_t)(body[0] | ((uint16_t)body[1] << 8));
            if (msg_id == HTC_MSG_READY_ID || msg_id == HTC_MSG_CONNECT_SERVICE_RESP_ID) {
                uint32_t clen = (body_len <= WCN_HTC_MAX_CTRL_RESP) ? body_len : WCN_HTC_MAX_CTRL_RESP;
                memcpy(hw->ctl_resp_buf, body, clen);
                hw->ctl_resp_len   = clen;
                hw->ctl_resp_ready = true;
            } else if (hw->verbose) {
                printf("[%5llu ms] HTC EP0 RX msg_id=%u len=%u\n",
                       wcn_elapsed_ms(hw->mhi), msg_id, body_len);
            }
        }
    } else if (hw->wmi_connected && eid == hw->wmi_eid) {
        wmi_rx_dispatch(hw, body, body_len);
    } else if (hw->htt_connected && eid == hw->htt_eid) {
        htt_rx_dispatch(hw, body, body_len);
    }
}

/* ---- HTC TX helper ---- */

static bool htc_send(wcn_htc_wmi_ctx_t *hw, uint8_t eid,
                     const uint8_t *payload, uint32_t payload_len)
{
    uint8_t frame[2048];
    wcn_htc_ep_t *ep;
    htc_hdr_t hdr;
    uint32_t tot_len = (uint32_t)sizeof(hdr) + payload_len;
    int32_t credits_needed = 0;

    if (eid >= WCN_HTC_EP_COUNT || tot_len > sizeof(frame))
        return false;

    ep = &hw->ep[eid];

    if (ep->credit_flow) {
        uint32_t csz = hw->target_credit_size ? hw->target_credit_size : 1024U;
        uint64_t deadline = wcn_now_ms() + 3000ULL;
        credits_needed = (int32_t)((tot_len + csz - 1U) / csz);

        while (ep->tx_credits < credits_needed && wcn_now_ms() < deadline) {
            poll_all(hw, 2);
            if (hw->mhi->fatal_error)
                return false;
        }
        if (ep->tx_credits < credits_needed) {
            fprintf(stderr, "[%5llu ms] ERR: HTC ep=%u insufficient credits (have=%d need=%d)\n",
                    wcn_elapsed_ms(hw->mhi), eid, ep->tx_credits, credits_needed);
            return false;
        }
        ep->tx_credits -= credits_needed;
    }

    hdr.htc_info  = (uint32_t)eid |
                    ((ep->credit_flow ? (uint32_t)HTC_TX_FLAG_NEED_CREDIT_UPDATE : 0U) << 8) |
                    ((payload_len & 0xFFFFU) << 16);
    hdr.ctrl_info = ((uint32_t)ep->seq_no++) << 8;

    memcpy(frame, &hdr, sizeof(hdr));
    if (payload_len > 0)
        memcpy(frame + sizeof(hdr), payload, payload_len);

    if (!wcn_ce_send(hw->ce, ep->ul_pipe, frame, tot_len, eid)) {
        if (ep->credit_flow)
            ep->tx_credits += credits_needed;
        return false;
    }

    hw->htc_tx_pkts++;
    return true;
}

static bool htc_connect_service(wcn_htc_wmi_ctx_t *hw, uint16_t svc_id,
                                uint8_t tx_alloc, bool credit_flow,
                                uint8_t *out_eid)
{
    htc_conn_svc_t req;
    htc_conn_svc_resp_t resp;
    uint16_t flags = (uint16_t)((uint16_t)tx_alloc << 8);
    uint64_t deadline;
    uint16_t msg_id, resp_svc, max_msg_len;
    uint8_t  status, assigned_eid;
    uint8_t  ul = 0, dl = 0;

    if (!credit_flow)
        flags |= HTC_CONN_FLAG_DISABLE_CREDIT_FLOW_CTRL;

    req.msg_svc_id = (uint32_t)HTC_MSG_CONNECT_SERVICE_ID | ((uint32_t)svc_id << 16);
    req.flags_len  = (uint32_t)flags;

    hw->ctl_resp_ready = false;
    if (!htc_send(hw, 0, (const uint8_t *)&req, sizeof(req)))
        return false;

    deadline = wcn_now_ms() + 3000ULL;
    while (!hw->ctl_resp_ready && wcn_now_ms() < deadline) {
        poll_all(hw, 2);
        if (hw->mhi->fatal_error)
            return false;
    }
    if (!hw->ctl_resp_ready || hw->ctl_resp_len < sizeof(resp)) {
        fprintf(stderr, "[%5llu ms] ERR: HTC connect svc=0x%04x timeout\n",
                wcn_elapsed_ms(hw->mhi), svc_id);
        return false;
    }
    hw->ctl_resp_ready = false;

    memcpy(&resp, hw->ctl_resp_buf, sizeof(resp));
    msg_id       = (uint16_t)(resp.msg_svc_id & 0xFFFFU);
    resp_svc     = (uint16_t)((resp.msg_svc_id >> 16) & 0xFFFFU);
    status       = (uint8_t)(resp.flags_len & 0xFFU);
    assigned_eid = (uint8_t)((resp.flags_len >> 8) & 0xFFU);
    max_msg_len  = (uint16_t)((resp.flags_len >> 16) & 0xFFFFU);

    if (msg_id != HTC_MSG_CONNECT_SERVICE_RESP_ID || status != 0 ||
        assigned_eid >= WCN_HTC_EP_COUNT) {
        fprintf(stderr, "[%5llu ms] ERR: HTC connect svc=0x%04x bad resp (msg=%u status=%u eid=%u)\n",
                wcn_elapsed_ms(hw->mhi), svc_id, msg_id, status, assigned_eid);
        return false;
    }

    if (!wcn_ce_map_service_to_pipe(svc_id, &ul, &dl)) {
        fprintf(stderr, "[%5llu ms] ERR: no CE map for svc=0x%04x\n", wcn_elapsed_ms(hw->mhi), svc_id);
        return false;
    }

    hw->ep[assigned_eid].eid         = assigned_eid;
    hw->ep[assigned_eid].service_id  = resp_svc;
    hw->ep[assigned_eid].ul_pipe     = ul;
    hw->ep[assigned_eid].dl_pipe     = dl;
    hw->ep[assigned_eid].max_msg_len = max_msg_len;
    hw->ep[assigned_eid].credit_flow = credit_flow;
    hw->ep[assigned_eid].tx_credits  = tx_alloc;
    hw->ep[assigned_eid].seq_no      = 0;

    *out_eid = assigned_eid;
    printf("[%5llu ms] HTC CONNECT svc=0x%04x -> eid=%u (CE UL=%u DL=%u max=%u credits=%u flow=%d)\n",
           wcn_elapsed_ms(hw->mhi), svc_id, assigned_eid, ul, dl,
           max_msg_len, tx_alloc, credit_flow ? 1 : 0);
    return true;
}

/* ---- WMI commands ---- */

static bool wmi_send_cmd(wcn_htc_wmi_ctx_t *hw, uint32_t cmd_id,
                         const uint8_t *tlv_body, uint32_t tlv_len)
{
    uint8_t buf[1024];
    wmi_cmd_hdr_t hdr;
    uint32_t padded = (tlv_len + 3U) & ~3U;

    if (sizeof(hdr) + padded > sizeof(buf))
        return false;

    hdr.cmd_id = cmd_id & 0x00FFFFFFUL;
    memcpy(buf, &hdr, sizeof(hdr));
    if (tlv_len > 0)
        memcpy(buf + sizeof(hdr), tlv_body, tlv_len);
    if (padded > tlv_len)
        memset(buf + sizeof(hdr) + tlv_len, 0, padded - tlv_len);

    if (!htc_send(hw, hw->wmi_eid, buf, (uint32_t)sizeof(hdr) + padded))
        return false;

    hw->wmi.wmi_tx_cmds++;
    return true;
}

static bool wmi_send_init_cmd(wcn_htc_wmi_ctx_t *hw)
{
    uint8_t body[sizeof(wmi_init_cmd_t) + sizeof(wmi_resource_config_t) + 4U];
    wmi_init_cmd_t *cmd;
    wmi_resource_config_t *cfg;
    uint32_t *empty_chunks_tlv;
    uint32_t rf_chains = hw->wmi.num_rf_chains ? hw->wmi.num_rf_chains : 2U;
    uint32_t chain_mask = (rf_chains >= 32U) ? 0xFFFFFFFFUL : ((1UL << rf_chains) - 1UL);
    uint32_t peer_meta = svc_test_bit(&hw->wmi, WMI_TLV_SERVICE_PEER_METADATA_V1A_V1B_SUPPORT)
                         ? WMI_PEER_METADATA_V1A : hw->wmi.peer_metadata_ver;
    uint32_t reg_cc_ext = svc_test_bit(&hw->wmi, WMI_TLV_SERVICE_REG_CC_EXT_EVENT_SUPPORT) ? 1U : 0U;

    memset(body, 0, sizeof(body));
    cmd = (wmi_init_cmd_t *)body;
    cmd->tlv_header = wmi_tlv_hdr(WMI_TAG_INIT_CMD, (uint16_t)(sizeof(*cmd) - 4U));
    cmd->num_host_mem_chunks = 0;

    /* Exact WCN7850 resource config from qwz_wmi_init_wcn7850 + qwz_wmi_copy_resource_config */
    cfg = (wmi_resource_config_t *)(body + sizeof(*cmd));
    cfg->tlv_header                     = wmi_tlv_hdr(WMI_TAG_RESOURCE_CONFIG, (uint16_t)(sizeof(*cfg) - 4U));
    cfg->num_vdevs                      = 4U;
    cfg->num_peers                      = 16U;
    cfg->num_offload_peers              = 3U;
    cfg->num_offload_reorder_buffs      = 3U;
    cfg->num_peer_keys                  = 2U;
    cfg->num_tids                       = 32U;
    cfg->ast_skid_limit                 = 16U;
    cfg->tx_chain_mask                  = chain_mask;
    cfg->rx_chain_mask                  = chain_mask;
    cfg->rx_timeout_pri[0]              = 100U;
    cfg->rx_timeout_pri[1]              = 100U;
    cfg->rx_timeout_pri[2]              = 100U;
    cfg->rx_timeout_pri[3]              = 40U;
    cfg->rx_decap_mode                  = 1U; /* TARGET_DECAP_MODE_NATIVE_WIFI */
    cfg->scan_max_pending_req           = 4U;
    cfg->bmiss_offload_max_vdev         = 3U;
    cfg->roam_offload_max_vdev          = 3U;
    cfg->roam_offload_max_ap_profiles   = 8U;
    cfg->tx_dbg_log_size                = 1024U;
    cfg->gtk_offload_max_vdev           = 2U;
    cfg->num_msdu_desc                  = 0x400U;
    cfg->max_frag_entries               = 0x0AU;
    cfg->num_tdls_vdevs                 = 1U;
    cfg->num_tdls_conn_table_entries    = 8U;
    cfg->beacon_tx_offload_max_vdev     = 2U;
    cfg->num_multicast_filter_entries   = 0x20U;
    cfg->num_wow_filters                = 0x16U;
    cfg->flag1                          = WMI_RSRC_CFG_FLAG1_BSS_CHANNEL_INFO_64 |
                                          WMI_RSRC_CFG_FLAG1_ACK_RSSI;
    cfg->use_pdev_id                    = 1U;
    cfg->peer_map_unmap_version         = 1U;
    cfg->flags2                         = ((peer_meta & 0x3U) << 4) |
                                          WMI_RSRC_CFG_FLAG2_CALC_NEXT_DTIM_COUNT_SET |
                                          WMI_RSRC_CFG_FLAG2_FW_AST_INDICATION_DISABLE;
    cfg->host_service_flags             = reg_cc_ext << WMI_CFG_HOST_SERVICE_FLAG_REG_CC_EXT;

    /* Empty host_mem_chunks ARRAY_STRUCT TLV */
    empty_chunks_tlv = (uint32_t *)(body + sizeof(*cmd) + sizeof(*cfg));
    *empty_chunks_tlv = wmi_tlv_hdr(WMI_TAG_ARRAY_STRUCT, 0);

    printf("[%5llu ms] WMI TX WMI_INIT_CMD (chain_mask=0x%x peer_meta=%u reg_cc_ext=%u, %zu B)\n",
           wcn_elapsed_ms(hw->mhi), chain_mask, peer_meta, reg_cc_ext, sizeof(body));
    return wmi_send_cmd(hw, WMI_INIT_CMDID, body, (uint32_t)sizeof(body));
}

static bool wmi_send_set_hw_mode_dbs(wcn_htc_wmi_ctx_t *hw)
{
    wmi_pdev_set_hw_mode_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.tlv_header    = wmi_tlv_hdr(WMI_TAG_PDEV_SET_HW_MODE_CMD, (uint16_t)(sizeof(cmd) - 4U));
    cmd.pdev_id       = WMI_PDEV_ID_SOC;
    cmd.hw_mode_index = WMI_HOST_HW_MODE_DBS;

    printf("[%5llu ms] WMI TX PDEV_SET_HW_MODE (DBS)\n", wcn_elapsed_ms(hw->mhi));
    return wmi_send_cmd(hw, WMI_PDEV_SET_HW_MODE_CMDID,
                        (const uint8_t *)&cmd, (uint32_t)sizeof(cmd));
}

static bool htt_send_version_req(wcn_htc_wmi_ctx_t *hw)
{
    uint32_t ver_req[2];
    ver_req[0] = HTT_H2T_MSG_TYPE_VERSION_REQ;
    ver_req[1] = 0x00020405UL; /* TAG=5, LEN=4, VALUE=2 (TCL_METADATA_VER_V2) */
    printf("[%5llu ms] HTT TX VERSION_REQ (eid=%u, CE4 -> CE1)\n",
           wcn_elapsed_ms(hw->mhi), hw->htt_eid);
    hw->wmi.htt_tx_msgs++;
    return htc_send(hw, hw->htt_eid, (const uint8_t *)ver_req, sizeof(ver_req));
}

/* ---- Public API ---- */

void wcn_htc_wmi_init(wcn_htc_wmi_ctx_t *hw, wcn_mhi_ctx_t *mhi,
                      wcn_ce_ctx_t *ce, bool verbose)
{
    memset(hw, 0, sizeof(*hw));
    hw->mhi     = mhi;
    hw->ce      = ce;
    hw->verbose = verbose;

    /* Setup EP0 pseudo control channel (CE0 UL / CE2 DL) */
    hw->ep[0].eid         = 0;
    hw->ep[0].service_id  = HTC_SVC_ID_RSVD_CTRL;
    hw->ep[0].ul_pipe     = 0;
    hw->ep[0].dl_pipe     = 2;
    hw->ep[0].max_msg_len = 256;
    hw->ep[0].credit_flow = false;
}

bool wcn_htc_wmi_bringup_ex(wcn_htc_wmi_ctx_t *hw, bool set_dbs_mode, bool check_htt_ver,
                            wcn_pre_wmi_init_cb_t pre_init_cb, void *pre_init_ctx)
{
    uint64_t deadline;

    /* 1. Wait for HTC_MSG_READY_ID from target */
    deadline = wcn_now_ms() + 5000ULL;
    while (!hw->ctl_resp_ready && wcn_now_ms() < deadline) {
        poll_all(hw, 2);
        if (hw->mhi->fatal_error)
            return false;
    }
    if (!hw->ctl_resp_ready || hw->ctl_resp_len < 8U) {
        fprintf(stderr, "[%5llu ms] ERR: timed out waiting for HTC_MSG_READY\n",
                wcn_elapsed_ms(hw->mhi));
        return false;
    }
    hw->ctl_resp_ready = false;

    {
        uint32_t w0 = rd32(hw->ctl_resp_buf);
        uint32_t w1 = rd32(hw->ctl_resp_buf + 4);
        uint16_t msg_id = (uint16_t)(w0 & 0xFFFFU);
        if (msg_id != HTC_MSG_READY_ID) {
            fprintf(stderr, "[%5llu ms] ERR: expected HTC_MSG_READY(1), got %u\n",
                    wcn_elapsed_ms(hw->mhi), msg_id);
            return false;
        }
        hw->total_tx_credits   = (uint16_t)((w0 >> 16) & 0xFFFFU);
        hw->target_credit_size = (uint16_t)(w1 & 0xFFFFU);
        hw->max_endpoints      = (uint8_t)((w1 >> 16) & 0xFFU);
        printf("[%5llu ms] HTC RX READY: credits=%u credit_size=%u max_ep=%u\n",
               wcn_elapsed_ms(hw->mhi), hw->total_tx_credits,
               hw->target_credit_size, hw->max_endpoints);
        if (hw->total_tx_credits == 0 || hw->target_credit_size == 0)
            return false;
    }

    /* 2. Connect HTT_DATA_MSG (no credit flow) and WMI_CONTROL (all credits) */
    if (!htc_connect_service(hw, HTC_SVC_ID_HTT_DATA_MSG, 0, false, &hw->htt_eid))
        return false;
    hw->htt_connected = true;

    if (!htc_connect_service(hw, HTC_SVC_ID_WMI_CONTROL,
                             (uint8_t)hw->total_tx_credits, true, &hw->wmi_eid))
        return false;
    hw->wmi_connected = true;

    /* 3. Send HTC_MSG_SETUP_COMPLETE_EX_ID -> target sends WMI SERVICE_READY sequence */
    {
        htc_setup_complete_ex_t msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_id = HTC_MSG_SETUP_COMPLETE_EX_ID;
        printf("[%5llu ms] HTC TX SETUP_COMPLETE_EX\n", wcn_elapsed_ms(hw->mhi));
        if (!htc_send(hw, 0, (const uint8_t *)&msg, sizeof(msg)))
            return false;
    }

    /* 4. Wait for WMI SERVICE_READY + EXT (+ EXT2 if advertised) */
    deadline = wcn_now_ms() + 5000ULL;
    while (wcn_now_ms() < deadline) {
        poll_all(hw, 2);
        if (hw->mhi->fatal_error)
            return false;
        if (hw->wmi.svc_ready_seen && hw->wmi.svc_ready_ext_seen) {
            bool need_ext2 = svc_test_bit(&hw->wmi, WMI_TLV_SERVICE_EXT2_MSG);
            if (!need_ext2 || hw->wmi.svc_ready_ext2_seen)
                break;
        }
    }
    if (!hw->wmi.svc_ready_seen || !hw->wmi.svc_ready_ext_seen ||
        (svc_test_bit(&hw->wmi, WMI_TLV_SERVICE_EXT2_MSG) && !hw->wmi.svc_ready_ext2_seen)) {
        fprintf(stderr, "[%5llu ms] ERR: WMI SERVICE_READY sequence timeout (rdy=%d avail=%d ext=%d ext2=%d)\n",
                wcn_elapsed_ms(hw->mhi), hw->wmi.svc_ready_seen, hw->wmi.svc_avail_seen,
                hw->wmi.svc_ready_ext_seen, hw->wmi.svc_ready_ext2_seen);
        return false;
    }

    /* 4b. Optional DP hardware config (CC + REO setup) right before WMI_INIT_CMD */
    if (pre_init_cb && !pre_init_cb(pre_init_ctx))
        return false;

    /* 5. Send WMI_INIT_CMD and wait for WMI_READY_EVENT */
    if (!wmi_send_init_cmd(hw))
        return false;

    deadline = wcn_now_ms() + 5000ULL;
    while (!hw->wmi.ready_seen && wcn_now_ms() < deadline) {
        poll_all(hw, 2);
        if (hw->mhi->fatal_error)
            return false;
    }
    if (!hw->wmi.ready_seen) {
        fprintf(stderr, "[%5llu ms] ERR: timed out waiting for WMI_READY_EVENT\n",
                wcn_elapsed_ms(hw->mhi));
        return false;
    }

    /* 6. Put WCN7850 into DBS mode (matches qwz_core_start / ath12k_core_start) */
    if (set_dbs_mode) {
        if (!wmi_send_set_hw_mode_dbs(hw))
            return false;
        deadline = wcn_now_ms() + 5000ULL;
        while (!hw->wmi.hw_mode_resp_seen && wcn_now_ms() < deadline) {
            poll_all(hw, 2);
            if (hw->mhi->fatal_error)
                return false;
        }
        if (!hw->wmi.hw_mode_resp_seen) {
            fprintf(stderr, "[%5llu ms] ERR: timed out waiting for PDEV_SET_HW_MODE_RESP\n",
                    wcn_elapsed_ms(hw->mhi));
            return false;
        }
    }

    /* 7. Verify HTT H2T/T2H pipe (CE4 -> CE1) via HTT VERSION_REQ/CONF */
    if (check_htt_ver) {
        if (!htt_send_version_req(hw))
            return false;
        deadline = wcn_now_ms() + 3000ULL;
        while (!hw->wmi.htt_ver_seen && wcn_now_ms() < deadline) {
            poll_all(hw, 2);
            if (hw->mhi->fatal_error)
                return false;
        }
        if (!hw->wmi.htt_ver_seen) {
            fprintf(stderr, "[%5llu ms] ERR: timed out waiting for HTT VERSION_CONF\n",
                    wcn_elapsed_ms(hw->mhi));
            return false;
        }
    }

    /* Briefly drain any trailing regulatory channel list / credit events */
    deadline = wcn_now_ms() + 50ULL;
    while (wcn_now_ms() < deadline)
        poll_all(hw, 2);

    return true;
}

bool wcn_htc_wmi_bringup(wcn_htc_wmi_ctx_t *hw, bool set_dbs_mode, bool check_htt_ver)
{
    return wcn_htc_wmi_bringup_ex(hw, set_dbs_mode, check_htt_ver, NULL, NULL);
}

bool wcn_wmi_svc_supported(const wcn_htc_wmi_ctx_t *hw, uint32_t bit)
{
    return hw ? svc_test_bit(&hw->wmi, bit) : false;
}

bool wcn_wmi_pdev_set_param(wcn_htc_wmi_ctx_t *hw, uint32_t pdev_id,
                            uint32_t param_id, uint32_t param_val)
{
    wmi_pdev_set_param_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.tlv_header  = wmi_tlv_hdr(WMI_TAG_PDEV_SET_PARAM_CMD, (uint16_t)(sizeof(cmd) - 4U));
    cmd.pdev_id     = pdev_id;
    cmd.param_id    = param_id;
    cmd.param_value = param_val;
    if (hw->verbose) {
        printf("[%5llu ms] WMI TX PDEV_SET_PARAM: pdev=%u param=0x%x val=0x%x\n",
               wcn_elapsed_ms(hw->mhi), pdev_id, param_id, param_val);
    }
    return wmi_send_cmd(hw, WMI_PDEV_SET_PARAM_CMDID,
                        (const uint8_t *)&cmd, (uint32_t)sizeof(cmd));
}

bool wcn_wmi_vdev_create(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id,
                         uint32_t vdev_type, uint32_t vdev_subtype,
                         const uint8_t mac[6], uint32_t pdev_id,
                         uint32_t tx_streams, uint32_t rx_streams)
{
    uint8_t body[sizeof(wmi_vdev_create_cmd_t) + 4U + 2U * sizeof(wmi_vdev_txrx_streams_t)];
    wmi_vdev_create_cmd_t *cmd;
    uint32_t *arr_hdr;
    wmi_vdev_txrx_streams_t *st;

    memset(body, 0, sizeof(body));
    cmd = (wmi_vdev_create_cmd_t *)body;
    cmd->tlv_header           = wmi_tlv_hdr(WMI_TAG_VDEV_CREATE_CMD, (uint16_t)(sizeof(*cmd) - 4U));
    cmd->vdev_id              = vdev_id;
    cmd->vdev_type            = vdev_type;
    cmd->vdev_subtype         = vdev_subtype;
    memcpy(cmd->vdev_macaddr, mac, 6U);
    cmd->num_cfg_txrx_streams = 2U;
    cmd->pdev_id              = pdev_id;
    cmd->mbssid_flags         = WMI_VDEV_MBSSID_FLAGS_NON_MBSSID_AP;
    cmd->mbssid_tx_vdev_id    = 0;
    cmd->vdev_stats_id_valid  = 1U;
    cmd->vdev_stats_id        = vdev_id;

    arr_hdr = (uint32_t *)(body + sizeof(*cmd));
    *arr_hdr = wmi_tlv_hdr(WMI_TAG_ARRAY_STRUCT, (uint16_t)(2U * sizeof(wmi_vdev_txrx_streams_t)));

    st = (wmi_vdev_txrx_streams_t *)(body + sizeof(*cmd) + 4U);
    st[0].tlv_header           = wmi_tlv_hdr(WMI_TAG_VDEV_TXRX_STREAMS, (uint16_t)(sizeof(*st) - 4U));
    st[0].band                 = WMI_TPC_CHAINMASK_CONFIG_BAND_2G;
    st[0].supported_tx_streams = tx_streams;
    st[0].supported_rx_streams = rx_streams;

    st[1].tlv_header           = wmi_tlv_hdr(WMI_TAG_VDEV_TXRX_STREAMS, (uint16_t)(sizeof(*st) - 4U));
    st[1].band                 = WMI_TPC_CHAINMASK_CONFIG_BAND_5G;
    st[1].supported_tx_streams = tx_streams;
    st[1].supported_rx_streams = rx_streams;

    printf("[%5llu ms] WMI TX VDEV_CREATE: vdev=%u type=%u pdev=%u streams=%ux%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           wcn_elapsed_ms(hw->mhi), vdev_id, vdev_type, pdev_id, tx_streams, rx_streams,
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return wmi_send_cmd(hw, WMI_VDEV_CREATE_CMDID, body, (uint32_t)sizeof(body));
}

bool wcn_wmi_vdev_set_param(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id,
                            uint32_t param_id, uint32_t param_val)
{
    wmi_vdev_set_param_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.tlv_header  = wmi_tlv_hdr(WMI_TAG_VDEV_SET_PARAM_CMD, (uint16_t)(sizeof(cmd) - 4U));
    cmd.vdev_id     = vdev_id;
    cmd.param_id    = param_id;
    cmd.param_value = param_val;
    if (hw->verbose) {
        printf("[%5llu ms] WMI TX VDEV_SET_PARAM: vdev=%u param=0x%x val=0x%x\n",
               wcn_elapsed_ms(hw->mhi), vdev_id, param_id, param_val);
    }
    return wmi_send_cmd(hw, WMI_VDEV_SET_PARAM_CMDID,
                        (const uint8_t *)&cmd, (uint32_t)sizeof(cmd));
}

bool wcn_wmi_vdev_start(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id,
                        uint32_t mhz, uint32_t cfreq1, uint32_t cfreq2,
                        uint32_t phymode, uint32_t chan_flags,
                        uint32_t tx_streams, uint32_t rx_streams,
                        uint32_t *out_mac_id)
{
    uint8_t body[sizeof(wmi_vdev_start_req_cmd_t) + sizeof(wmi_channel_param_t) + 4U];
    wmi_vdev_start_req_cmd_t *cmd;
    wmi_channel_param_t *ch;
    uint32_t *noa_hdr;
    uint32_t bc1 = cfreq1 ? cfreq1 : mhz;
    uint32_t bc2 = cfreq2;
    uint64_t deadline;

    /* 160 MHz / 320 MHz center frequency folding per ath12k_wmi_put_wmi_channel */
    if (phymode == WCN_WMI_MODE_11AX_HE160 || phymode == WCN_WMI_MODE_11BE_EHT160) {
        bc2 = bc1;
        bc1 = (mhz > bc1) ? (bc1 + 40U) : (bc1 - 40U);
    } else if (phymode == WCN_WMI_MODE_11BE_EHT320) {
        bc2 = bc1;
        bc1 = (mhz > bc1) ? (bc1 + 80U) : (bc1 - 80U);
    }

    memset(body, 0, sizeof(body));
    cmd = (wmi_vdev_start_req_cmd_t *)body;
    cmd->tlv_header           = wmi_tlv_hdr(WMI_TAG_VDEV_START_REQUEST_CMD,
                                            (uint16_t)(sizeof(*cmd) - 4U));
    cmd->vdev_id              = vdev_id;
    cmd->flags                = WMI_VDEV_START_LDPC_RX_ENABLED;
    cmd->preferred_tx_streams = tx_streams;
    cmd->preferred_rx_streams = rx_streams;
    cmd->punct_bitmap         = 0xFFFFFFFFUL;

    ch = (wmi_channel_param_t *)(body + sizeof(*cmd));
    ch->tlv_header        = wmi_tlv_hdr(WMI_TAG_CHANNEL, (uint16_t)(sizeof(*ch) - 4U));
    ch->mhz               = mhz;
    ch->band_center_freq1 = bc1;
    ch->band_center_freq2 = bc2;
    ch->info              = (phymode & 0x3FU) | (chan_flags & ~0x3FUL);
    /* min_pwr=0, max_pwr=30, max_reg_pwr=30, reg_cls=0; ant_max=0, max_tx_pwr=30 */
    ch->reg_info_1        = (30UL << 8) | (30UL << 16);
    ch->reg_info_2        = (30UL << 8);

    noa_hdr = (uint32_t *)(body + sizeof(*cmd) + sizeof(*ch));
    *noa_hdr = wmi_tlv_hdr(WMI_TAG_ARRAY_STRUCT, 0);

    hw->wmi.vdev_start_resp_seen   = false;
    hw->wmi.vdev_start_resp_status = 0xFFFFFFFFUL;

    printf("[%5llu ms] WMI TX VDEV_START: vdev=%u freq=%u MHz (cf1=%u cf2=%u mode=%u flags=0x%x)\n",
           wcn_elapsed_ms(hw->mhi), vdev_id, mhz, bc1, bc2, phymode, chan_flags);
    if (!wmi_send_cmd(hw, WMI_VDEV_START_REQUEST_CMDID, body, (uint32_t)sizeof(body)))
        return false;

    deadline = wcn_now_ms() + 5000ULL;
    while (!hw->wmi.vdev_start_resp_seen && wcn_now_ms() < deadline) {
        poll_all(hw, 2);
        if (hw->mhi->fatal_error)
            return false;
    }
    if (!hw->wmi.vdev_start_resp_seen) {
        fprintf(stderr, "[%5llu ms] ERR: timed out waiting for WMI_VDEV_START_RESP\n",
                wcn_elapsed_ms(hw->mhi));
        return false;
    }
    if (hw->wmi.vdev_start_resp_status != 0) {
        fprintf(stderr, "[%5llu ms] ERR: WMI_VDEV_START_RESP failed status=%u\n",
                wcn_elapsed_ms(hw->mhi), hw->wmi.vdev_start_resp_status);
        return false;
    }
    if (out_mac_id)
        *out_mac_id = hw->wmi.vdev_start_resp_mac_id;
    return true;
}

bool wcn_wmi_vdev_up(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id, const uint8_t bssid[6])
{
    wmi_vdev_up_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.tlv_header = wmi_tlv_hdr(WMI_TAG_VDEV_UP_CMD, (uint16_t)(sizeof(cmd) - 4U));
    cmd.vdev_id    = vdev_id;
    memcpy(cmd.vdev_bssid, bssid, 6U);

    printf("[%5llu ms] WMI TX VDEV_UP: vdev=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
           wcn_elapsed_ms(hw->mhi), vdev_id,
           bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
    return wmi_send_cmd(hw, WMI_VDEV_UP_CMDID, (const uint8_t *)&cmd, (uint32_t)sizeof(cmd));
}

bool wcn_wmi_vdev_stop(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id)
{
    wmi_vdev_simple_cmd_t cmd;
    uint64_t deadline;

    cmd.tlv_header = wmi_tlv_hdr(WMI_TAG_VDEV_STOP_CMD, (uint16_t)(sizeof(cmd) - 4U));
    cmd.vdev_id    = vdev_id;

    hw->wmi.vdev_stopped_seen = false;
    printf("[%5llu ms] WMI TX VDEV_STOP: vdev=%u\n", wcn_elapsed_ms(hw->mhi), vdev_id);
    if (!wmi_send_cmd(hw, WMI_VDEV_STOP_CMDID, (const uint8_t *)&cmd, (uint32_t)sizeof(cmd)))
        return false;

    deadline = wcn_now_ms() + 5000ULL;
    while (!hw->wmi.vdev_stopped_seen && wcn_now_ms() < deadline) {
        poll_all(hw, 2);
        if (hw->mhi->fatal_error)
            return false;
    }
    if (!hw->wmi.vdev_stopped_seen) {
        fprintf(stderr, "[%5llu ms] WARN: timed out waiting for WMI_VDEV_STOPPED\n",
                wcn_elapsed_ms(hw->mhi));
        return false;
    }
    return true;
}

bool wcn_wmi_vdev_down(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id)
{
    wmi_vdev_simple_cmd_t cmd;
    cmd.tlv_header = wmi_tlv_hdr(WMI_TAG_VDEV_DOWN_CMD, (uint16_t)(sizeof(cmd) - 4U));
    cmd.vdev_id    = vdev_id;
    printf("[%5llu ms] WMI TX VDEV_DOWN: vdev=%u\n", wcn_elapsed_ms(hw->mhi), vdev_id);
    return wmi_send_cmd(hw, WMI_VDEV_DOWN_CMDID, (const uint8_t *)&cmd, (uint32_t)sizeof(cmd));
}

bool wcn_wmi_vdev_delete(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id)
{
    wmi_vdev_simple_cmd_t cmd;
    uint64_t deadline;

    cmd.tlv_header = wmi_tlv_hdr(WMI_TAG_VDEV_DELETE_CMD, (uint16_t)(sizeof(cmd) - 4U));
    cmd.vdev_id    = vdev_id;

    hw->wmi.vdev_deleted_seen = false;
    printf("[%5llu ms] WMI TX VDEV_DELETE: vdev=%u\n", wcn_elapsed_ms(hw->mhi), vdev_id);
    if (!wmi_send_cmd(hw, WMI_VDEV_DELETE_CMDID, (const uint8_t *)&cmd, (uint32_t)sizeof(cmd)))
        return false;

    deadline = wcn_now_ms() + 5000ULL;
    while (!hw->wmi.vdev_deleted_seen && wcn_now_ms() < deadline) {
        poll_all(hw, 2);
        if (hw->mhi->fatal_error)
            return false;
    }
    if (!hw->wmi.vdev_deleted_seen) {
        fprintf(stderr, "[%5llu ms] WARN: timed out waiting for WMI_VDEV_DELETE_RESP\n",
                wcn_elapsed_ms(hw->mhi));
        return false;
    }
    return true;
}

bool wcn_wmi_peer_create(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id, const uint8_t peer_mac[6])
{
    uint8_t body[20];
    uint32_t tlv = wmi_tlv_hdr(WMI_TAG_PEER_CREATE_CMD, 16U);
    memset(body, 0, sizeof(body));
    memcpy(body + 0,  &tlv,     4U);
    memcpy(body + 4,  &vdev_id, 4U);
    memcpy(body + 8,  peer_mac, 6U);
    /* peer_type @ +16 = 0 (WMI_PEER_TYPE_DEFAULT) */
    printf("[%5llu ms] WMI TX PEER_CREATE: vdev=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           wcn_elapsed_ms(hw->mhi), vdev_id,
           peer_mac[0], peer_mac[1], peer_mac[2], peer_mac[3], peer_mac[4], peer_mac[5]);
    return wmi_send_cmd(hw, WMI_PEER_CREATE_CMDID, body, (uint32_t)sizeof(body));
}

bool wcn_wmi_peer_delete(wcn_htc_wmi_ctx_t *hw, uint32_t vdev_id, const uint8_t peer_mac[6])
{
    uint8_t body[16];
    uint32_t tlv = wmi_tlv_hdr(WMI_TAG_PEER_DELETE_CMD, 12U);
    memset(body, 0, sizeof(body));
    memcpy(body + 0, &tlv,     4U);
    memcpy(body + 4, &vdev_id, 4U);
    memcpy(body + 8, peer_mac, 6U);
    printf("[%5llu ms] WMI TX PEER_DELETE: vdev=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           wcn_elapsed_ms(hw->mhi), vdev_id,
           peer_mac[0], peer_mac[1], peer_mac[2], peer_mac[3], peer_mac[4], peer_mac[5]);
    return wmi_send_cmd(hw, WMI_PEER_DELETE_CMDID, body, (uint32_t)sizeof(body));
}

bool wcn_htt_send(wcn_htc_wmi_ctx_t *hw, const uint8_t *data, uint32_t len)
{
    if (!hw || !hw->htt_connected || !data || len == 0)
        return false;
    hw->wmi.htt_tx_msgs++;
    return htc_send(hw, hw->htt_eid, data, len);
}

void wcn_htc_poll_once(wcn_htc_wmi_ctx_t *hw)
{
    if (!hw)
        return;
    (void)wcn_ce_poll(hw->ce);
    wcn_mhi_poll(hw->mhi, 0, false);
}

bool wcn_wmi_send_raw_cmd(wcn_htc_wmi_ctx_t *hw, uint32_t cmd_id,
                          const uint8_t *tlv_body, uint32_t tlv_len)
{
    if (!hw)
        return false;
    return wmi_send_cmd(hw, cmd_id, tlv_body, tlv_len);
}

void wcn_wmi_set_mgmt_tx_compl_cb(wcn_htc_wmi_ctx_t *hw,
                                  wcn_wmi_mgmt_tx_compl_cb_t cb, void *ctx)
{
    if (!hw)
        return;
    hw->mgmt_tx_compl_cb  = cb;
    hw->mgmt_tx_compl_ctx = ctx;
}
