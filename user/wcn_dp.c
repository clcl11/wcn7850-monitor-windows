/* wcn_dp.c - User-mode WCN7850 Monitor Data Path implementation */

#include "wcn_dp.h"
#include <stdio.h>
#include <string.h>
#include <intrin.h>

/* ---- WCN7850 UMAC / HAL SRNG register addresses ---- */

#define HAL_SHADOW_BASE_ADDR                0x000008FCUL
#define HAL_SHADOW_REG(idx)                 (HAL_SHADOW_BASE_ADDR + 4U * (idx))

#define HAL_SEQ_WCSS_UMAC_WBM_REG           0x00A34000UL
#define HAL_SEQ_WCSS_UMAC_REO_REG           0x00A38000UL
#define HAL_SEQ_WCSS_UMAC_TCL_REG           0x00A44000UL

/* UMAC R0 / R2 ring register addresses */
#define HAL_WBM_IDLE_LINK_R0                (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x0D3CUL)
#define HAL_WBM_IDLE_LINK_R2_HP             (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x30B8UL)
#define HAL_WBM_SW_REL_R0                   (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x037CUL)
#define HAL_WBM_SW_REL_R2_HP                (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x3010UL)
#define HAL_WBM2SW0_REL_R0                  (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x0E08UL)
#define HAL_WBM2SW0_REL_R2_HP               (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x30C8UL)
#define HAL_WBM2SW_R0_STRIDE                0x78UL /* 0x0E80 - 0x0E08 */
#define HAL_WBM2SW_R2_STRIDE                0x08UL

#define HAL_REO_EXC_R0                      (HAL_SEQ_WCSS_UMAC_REO_REG + 0x08A4UL)
#define HAL_REO_EXC_R2_HP                   (HAL_SEQ_WCSS_UMAC_REO_REG + 0x3088UL)
#define HAL_REO1_DST_R0                     (HAL_SEQ_WCSS_UMAC_REO_REG + 0x04E4UL)
#define HAL_REO1_DST_R2_HP                  (HAL_SEQ_WCSS_UMAC_REO_REG + 0x3048UL)
#define HAL_REO_DST_R0_STRIDE               0x78UL /* 0x055C - 0x04E4 */
#define HAL_REO_DST_R2_STRIDE               0x08UL
#define HAL_OFFSET_HP_TO_TP                 0x04UL

/* M5 TX (TCL) ring register addresses: HAL_TCL_DATA[0] / HAL_WBM2SW_RELEASE[0] */
#define HAL_TCL1_RING_R0_BASE               (HAL_SEQ_WCSS_UMAC_TCL_REG + 0x0900UL) /* 0x00A44900 */
#define HAL_TCL1_RING_R2_HP                 (HAL_SEQ_WCSS_UMAC_TCL_REG + 0x2000UL) /* 0x00A46000 */

/* Shadow register indices matching build_wcn7850_shadow_config() in wcn_ce.c */
#define SHADOW_IDX_REO_DST_BASE             0U  /* 0..7 */
#define SHADOW_IDX_REO_EXC                  8U
#define SHADOW_IDX_WBM_IDLE_LINK            19U
#define SHADOW_IDX_SW2WBM_REL               20U
#define SHADOW_IDX_WBM2SW_BASE              21U /* 21..28; WBM2SW3 = 24 */
#define SHADOW_IDX_TCL_DATA_BASE            12U /* 12..16; TCL_DATA[0] = 12 */

#define HAL_SRNG_RING_ID_SW2TCL1            24U
#define HAL_SRNG_RING_ID_WBM2SW0_RELEASE    128U

/* SRC / DST SRNG R0 sub-register offsets (WCN7850) */
#define SRNG_SRC_BASE_LSB_OFF               0x00UL
#define SRNG_SRC_BASE_MSB_OFF               0x04UL
#define SRNG_SRC_RING_ID_OFF                0x08UL
#define SRNG_SRC_MISC_OFF                   0x10UL
#define SRNG_SRC_TP_ADDR_LSB_OFF            0x1CUL
#define SRNG_SRC_TP_ADDR_MSB_OFF            0x20UL
#define SRNG_SRC_CONSR_INT_IX0_OFF          0x30UL
#define SRNG_SRC_CONSR_INT_IX1_OFF          0x34UL
#define SRNG_SRC_MSI1_BASE_LSB_OFF          0x48UL
#define SRNG_SRC_MSI1_BASE_MSB_OFF          0x4CUL
#define SRNG_SRC_MSI1_DATA_OFF              0x50UL

#define SRNG_DST_BASE_LSB_OFF               0x00UL
#define SRNG_DST_BASE_MSB_OFF               0x04UL
#define SRNG_DST_RING_ID_OFF                0x08UL
#define SRNG_DST_MISC_OFF                   0x10UL
#define SRNG_DST_HP_ADDR_LSB_OFF            0x14UL
#define SRNG_DST_HP_ADDR_MSB_OFF            0x18UL
#define SRNG_DST_PRDR_INT_SETUP_OFF         0x24UL
#define SRNG_DST_MSI1_BASE_LSB_OFF          0x48UL
#define SRNG_DST_MSI1_BASE_MSB_OFF          0x4CUL
#define SRNG_DST_MSI1_DATA_OFF              0x50UL

#define SRNG_MISC_RING_ID_DISABLE           (1UL << 0)
#define SRNG_MISC_MSI_LOOPCNT_DISABLE       (1UL << 1)
#define SRNG_MISC_SRNG_ENABLE               (1UL << 6)
#define SRNG_MSI1_BASE_MSB_ENABLE           (1UL << 8)

/* HW Cookie Conversion & REO setup registers (WCN7850) */
#define HAL_REO1_GEN_ENABLE                 (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0000UL)
#define HAL_REO1_DEST_RING_CTRL_IX_2        (HAL_SEQ_WCSS_UMAC_REO_REG + 0x000CUL)
#define HAL_REO1_DEST_RING_CTRL_IX_3        (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0010UL)
#define HAL_REO1_SW_COOKIE_CFG0             (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0050UL)
#define HAL_REO1_SW_COOKIE_CFG1             (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0054UL)
#define HAL_REO1_AGING_THRESH_IX_0          (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0B08UL)
#define HAL_REO1_AGING_THRESH_IX_1          (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0B0CUL)
#define HAL_REO1_AGING_THRESH_IX_2          (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0B10UL)
#define HAL_REO1_AGING_THRESH_IX_3          (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0B14UL)
#define HAL_REO1_MISC_CTRL_ADDR             (HAL_SEQ_WCSS_UMAC_REO_REG + 0x0B7CUL)

#define HAL_WBM_SW_COOKIE_CFG0              (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x0040UL)
#define HAL_WBM_SW_COOKIE_CFG1              (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x0044UL)
#define HAL_WBM_SW_COOKIE_CFG2              (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x0090UL)
#define HAL_WBM_SW_COOKIE_CONVERT_CFG       (HAL_SEQ_WCSS_UMAC_WBM_REG + 0x0094UL)

/* HAL SRNG ring IDs */
#define HAL_SRNG_RING_ID_REO2SW0            0U
#define HAL_SRNG_RING_ID_REO2SW1            1U
#define HAL_SRNG_RING_ID_WBM_IDLE_LINK      120U
#define HAL_SRNG_RING_ID_WBM_SW0_RELEASE    121U
#define HAL_SRNG_RING_ID_WBM2SW3_RELEASE    131U
#define HAL_SRNG_RING_ID_DMAC_CMN_START     160U
#define HAL_SRNG_SW2RXDMA_BUF0              160U
#define HAL_SRNG_SW2RXDMA_BUF1_MAC0         161U
#define HAL_SRNG_SW2RXDMA_BUF1_MAC1         169U
#define HAL_SRNG_MON_STATUS_MAC0            185U
#define HAL_SRNG_MON_STATUS_MAC1            193U
#define HAL_SRNG_RXDMA_DST_MAC0             186U

#define HAL_RX_BUF_RBM_WBM_DEV0_IDLE        1U
#define HAL_RX_BUF_RBM_SW1_BM               6U

/* HTT H2T message types & ring IDs */
#define HTT_H2T_MSG_TYPE_SRING_SETUP        0x0BU
#define HTT_H2T_MSG_TYPE_RX_RING_SEL_CFG    0x0CU

#define HTT_HW_TO_SW_RING                   0U
#define HTT_SW_TO_HW_RING                   1U
#define HTT_SW_TO_SW_RING                   2U

#define HTT_RXDMA_HOST_BUF_RING             0U
#define HTT_RXDMA_MONITOR_STATUS_RING       1U
#define HTT_HOST1_TO_FW_RXBUF_RING          5U
#define HTT_RXDMA_NON_MONITOR_DEST_RING     7U

/* 64-bit Monitor Status TLV tags (verified against wifi7/hal_desc.h) */
#define HAL_PHYRX_RSSI_LEGACY               0x064U /* 100 */
#define HAL_PHYRX_L_SIG_A                   0x06BU /* 107 */
#define HAL_PHYRX_L_SIG_B                   0x06CU /* 108 */
#define HAL_PHYRX_HT_SIG                    0x06DU /* 109 */
#define HAL_PHYRX_VHT_SIG_A                 0x06EU /* 110 */
#define HAL_PHYRX_HE_SIG_A_SU               0x077U /* 119 */
#define HAL_PHYRX_HE_SIG_A_MU_DL            0x078U /* 120 */
#define HAL_PHYRX_COMMON_USER_INFO          0x07EU /* 126 */
#define HAL_DUMMY                           0x081U /* 129 */
#define HAL_RX_PPDU_START                   0x0C0U /* 192 */
#define HAL_RX_PPDU_END                     0x0C1U /* 193 */
#define HAL_RX_MPDU_START                   0x0C2U /* 194 */
#define HAL_RX_MSDU_END                     0x0C5U /* 197 */
#define HAL_RX_PPDU_END_USER_STATS          0x117U /* 279 */
#define HAL_RX_PPDU_END_STATUS_DONE         0x125U /* 293 */
#define HAL_RX_STATUS_BUFFER_DONE           0x126U /* 294 */
#define HAL_RX_PPDU_START_USER_INFO         0x136U /* 310 */
#define HAL_RXPCU_PPDU_END_INFO             0x139U /* 313 */
#define HAL_PHYRX_GENERIC_U_SIG             0x1D6U /* 470 */

#define DP_NOT_PPDU_ID_WRAP_AROUND          20000U
#define MON_DEST_RING_STUCK_MAX_CNT         16U

#define DP_RX_DECAP_TYPE_RAW                0U
#define DP_RX_DECAP_TYPE_NATIVE_WIFI        1U

/* ---- Exact Hardware Descriptor Layouts ---- */

#pragma pack(push, 1)
typedef struct _hal_buf_addr {
    uint32_t info0; /* paddr[31:0] */
    uint32_t info1; /* [7:0] paddr_hi, [11:8] rbm, [31:12] sw_cookie */
} hal_buf_addr_t;

typedef struct _hal_reo_entrance_ring {
    hal_buf_addr_t buf_addr_info;
    uint32_t       mpdu_info0;      /* [7:0] msdu_count */
    uint32_t       peer_meta_data;
    uint32_t       queue_addr_lo;
    uint32_t       info0;
    uint32_t       info1;           /* [1:0] push_reason, [6:2] err_code */
    uint32_t       info2;           /* [15:0] phy_ppdu_id */
} hal_reo_entrance_ring_t;

typedef struct _hal_rx_msdu_details {
    hal_buf_addr_t buf_addr_info;
    uint32_t       rx_msdu_info;     /* [0] first, [1] last, [2] cont, [16:3] msdu_len */
    uint32_t       rx_msdu_ext_info;
} hal_rx_msdu_details_t;

typedef struct _hal_rx_msdu_link {
    uint32_t              desc_hdr;
    hal_buf_addr_t        buf_addr_info; /* next link desc */
    uint32_t              info0;
    uint32_t              pn[4];
    hal_rx_msdu_details_t msdu_link[6];
} hal_rx_msdu_link_t;

typedef struct _hal_wbm_release_ring {
    hal_buf_addr_t buf_addr_info;
    uint32_t       info0;
    uint32_t       info1;
    uint32_t       info2;
    uint32_t       info3;
    uint32_t       info4;
    uint32_t       info5;
} hal_wbm_release_ring_t;

/* Exact WCN7850 400-byte RX descriptor at offset 0 of every RX packet DMA buffer */
typedef struct _rx_msdu_end_wcn7850 {
    uint16_t info0;
    uint16_t phy_ppdu_id;
    uint16_t ip_hdr_cksum;
    uint16_t info1;
    uint16_t info2;
    uint16_t cumulative_l3_checksum;
    uint32_t rule_indication0;
    uint32_t ipv6_options_crc;
    uint16_t info3;
    uint16_t l3_type;
    uint32_t rule_indication1;
    uint32_t tcp_seq_num;
    uint32_t tcp_ack_num;
    uint16_t info4;
    uint16_t window_size;
    uint16_t sa_sw_peer_id;
    uint16_t info5;                 /* [11:10] l3_hdr_padding (0..3) */
    uint16_t sa_idx;
    uint16_t da_idx_or_sw_peer_id;
    uint32_t info6;
    uint32_t fse_metadata;
    uint16_t cce_metadata;
    uint16_t tcp_udp_cksum;
    uint16_t info7;
    uint16_t cumulative_ip_length;
    uint32_t info8;
    uint32_t info9;
    uint32_t info10;                /* [13:0] msdu_length */
    uint32_t info11;                /* [9:8] decap_format */
    uint16_t vlan_ctag_ci;
    uint16_t vlan_stag_ci;
    uint32_t peer_meta_data;
    uint32_t info12;                /* [7:0] user_rssi, [11:8] pkt_type, [13:12] sgi, [17:14] mcs, [20:18] bw */
    uint32_t flow_id_toeplitz;
    uint32_t ppdu_start_ts_hi;
    uint32_t phy_meta_data;
    uint32_t ppdu_start_ts_lo;
    uint32_t toeplitz_hash_2_or_4;
    uint16_t res0;
    uint16_t sa_15_0;
    uint32_t sa_47_16;
    uint32_t info13;                /* [31] fcs_err */
    uint32_t info14;                /* [31] msdu_done */
} rx_msdu_end_wcn7850_t;

typedef struct _rx_mpdu_start_wcn7850 {
    uint32_t info0;
    uint32_t reo_queue_desc_lo;
    uint32_t info1;
    uint32_t pn[4];
    uint32_t info2;
    uint32_t peer_meta_data;
    uint16_t info3;
    uint16_t phy_ppdu_id;
    uint16_t ast_index;
    uint16_t sw_peer_id;
    uint32_t info4;
    uint32_t info5;
    uint32_t info6;
    uint16_t frame_ctrl;
    uint16_t duration;
    uint8_t  addr1[6];
    uint8_t  addr2[6];
    uint8_t  addr3[6];
    uint16_t seq_ctrl;
    uint8_t  addr4[6];
    uint16_t qos_ctrl;
    uint32_t ht_ctrl;
    uint32_t info7;
    uint8_t  multi_link_addr1[6];
    uint8_t  multi_link_addr2[6];
    uint32_t info8;
    uint32_t res0;
    uint32_t res1;
} rx_mpdu_start_wcn7850_t;

typedef struct _rx_pkt_hdr_tlv {
    uint64_t tag;
    uint64_t phy_ppdu_id;
    uint8_t  rx_pkt_hdr[112];
} rx_pkt_hdr_tlv_t;

typedef struct _hal_rx_desc_wcn7850 {
    uint64_t                msdu_end_tag;
    rx_msdu_end_wcn7850_t   msdu_end;
    uint8_t                 rx_padding0[8];
    uint64_t                mpdu_start_tag;
    rx_mpdu_start_wcn7850_t mpdu_start;
    rx_pkt_hdr_tlv_t        pkt_hdr_tlv;
} hal_rx_desc_wcn7850_t;

typedef struct _htt_srng_setup_cmd {
    uint32_t info0;
    uint32_t ring_base_addr_lo;
    uint32_t ring_base_addr_hi;
    uint32_t info1;
    uint32_t ring_head_off32_remote_addr_lo;
    uint32_t ring_head_off32_remote_addr_hi;
    uint32_t ring_tail_off32_remote_addr_lo;
    uint32_t ring_tail_off32_remote_addr_hi;
    uint32_t ring_msi_addr_lo;
    uint32_t ring_msi_addr_hi;
    uint32_t msi_data;
    uint32_t intr_info;
    uint32_t info2;
} htt_srng_setup_cmd_t;

typedef struct _htt_rx_ring_sel_cfg_cmd {
    uint32_t info0;
    uint32_t info1;
    uint32_t pkt_type_en_flags0;
    uint32_t pkt_type_en_flags1;
    uint32_t pkt_type_en_flags2;
    uint32_t pkt_type_en_flags3;
    uint32_t rx_filter_tlv;
    uint32_t rx_packet_offset;
    uint32_t rx_mpdu_offset;
    uint32_t rx_msdu_offset;
    uint32_t rx_attn_offset;
    uint32_t info2;
    uint32_t reserved[2];
    uint32_t rx_mpdu_start_end_mask;
    uint32_t rx_msdu_end_word_mask;
    uint32_t info3;
} htt_rx_ring_sel_cfg_cmd_t;
#pragma pack(pop)

C_ASSERT(sizeof(hal_buf_addr_t) == 8);
C_ASSERT(sizeof(hal_reo_entrance_ring_t) == 32);
C_ASSERT(sizeof(hal_rx_msdu_details_t) == 16);
C_ASSERT(sizeof(hal_rx_msdu_link_t) == 128);
C_ASSERT(sizeof(hal_wbm_release_ring_t) == 32);
C_ASSERT(sizeof(rx_msdu_end_wcn7850_t) == 128);
C_ASSERT(sizeof(rx_mpdu_start_wcn7850_t) == 120);
C_ASSERT(sizeof(rx_pkt_hdr_tlv_t) == 128);
C_ASSERT(sizeof(hal_rx_desc_wcn7850_t) == 400);
C_ASSERT(sizeof(htt_srng_setup_cmd_t) == 52);
C_ASSERT(sizeof(htt_rx_ring_sel_cfg_cmd_t) == 68);

/* ---- Little-endian & descriptor helpers ---- */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void buf_addr_set(hal_buf_addr_t *b, uint64_t paddr, uint32_t cookie, uint8_t rbm)
{
    b->info0 = (uint32_t)(paddr & 0xFFFFFFFFULL);
    b->info1 = (uint32_t)((paddr >> 32) & 0xFFULL) |
               (((uint32_t)rbm & 0xFU) << 8) |
               ((cookie & 0xFFFFFU) << 12);
}

static void buf_addr_get(const hal_buf_addr_t *b, uint64_t *paddr,
                         uint32_t *cookie, uint8_t *rbm)
{
    if (paddr)
        *paddr = (uint64_t)b->info0 | (((uint64_t)(b->info1 & 0xFFU)) << 32);
    if (rbm)
        *rbm = (uint8_t)((b->info1 >> 8) & 0xFU);
    if (cookie)
        *cookie = (b->info1 >> 12) & 0xFFFFFU;
}

static uint16_t decode_tlv64_hdr(const uint8_t *p, uint16_t *out_len, uint8_t *out_usr)
{
    uint64_t tl = rd64(p);
    uint16_t tag = (uint16_t)((tl >> 1) & 0x1FFU);
    if (out_len)
        *out_len = (uint16_t)((tl >> 10) & 0xFFFU);
    if (out_usr)
        *out_usr = (uint8_t)((tl >> 26) & 0x3FU);
    return tag;
}

/* ---- Generic SRNG access helpers (UMAC shadow reg & LMAC WRP DMA) ---- */

static void dp_srng_access_begin(wcn_dp_srng_t *s)
{
    MemoryBarrier();
    if (!s->is_dst)
        s->cached_tp = *s->rdp_ptr;
    else
        s->cached_hp = *s->rdp_ptr;
}

static void dp_srng_access_end(wcn_dp_ctx_t *dp, wcn_dp_srng_t *s)
{
    MemoryBarrier();
    if (s->is_lmac) {
        if (!s->is_dst)
            *s->wrp_ptr = s->hp;
        else
            *s->wrp_ptr = s->tp;
        MemoryBarrier();
    } else {
        if (!s->is_dst)
            (void)wcn_w32(dp->mhi, s->shadow_bar0_off, s->hp);
        else
            (void)wcn_w32(dp->mhi, s->shadow_bar0_off, s->tp);
    }
}

static uint32_t *dp_srng_src_peek(wcn_dp_srng_t *s)
{
    uint32_t next_hp = (s->hp + s->entry_size) % s->ring_size;
    if (next_hp == s->cached_tp)
        return NULL;
    return s->base_va + s->hp;
}

static uint32_t *dp_srng_src_next_peek(wcn_dp_srng_t *s)
{
    uint32_t next_hp = (s->hp + s->entry_size) % s->ring_size;
    if (next_hp == s->cached_tp)
        return NULL;
    return s->base_va + next_hp;
}

static uint32_t *dp_srng_src_get_next_entry(wcn_dp_srng_t *s)
{
    uint32_t next_hp = (s->hp + s->entry_size) % s->ring_size;
    uint32_t *desc;
    if (next_hp == s->cached_tp)
        return NULL;
    desc = s->base_va + s->hp;
    s->hp = next_hp;
    return desc;
}

static uint32_t *dp_srng_dst_peek(wcn_dp_srng_t *s)
{
    if (s->tp == s->cached_hp)
        return NULL;
    return s->base_va + s->tp;
}

static uint32_t *dp_srng_dst_get_next_entry(wcn_dp_srng_t *s)
{
    uint32_t *desc;
    if (s->tp == s->cached_hp)
        return NULL;
    desc = s->base_va + s->tp;
    s->tp += s->entry_size;
    if (s->tp == s->ring_size)
        s->tp = 0;
    return desc;
}

/* ---- UMAC SRNG hardware programming ---- */

static bool alloc_srng_common(wcn_dp_ctx_t *dp, wcn_dp_srng_t *s,
                              uint32_t ring_id, bool is_dst, bool is_lmac,
                              uint32_t entry_words, uint32_t num_entries)
{
    uint32_t ring_bytes = entry_words * num_entries * 4U;
    volatile uint32_t *rdp_va = (volatile uint32_t *)dp->ce->rdp_dma.va;
    volatile uint32_t *wrp_va = (volatile uint32_t *)dp->wrp_dma.va;

    memset(s, 0, sizeof(*s));
    if (!wcn_dma_alloc(dp->mhi, ring_bytes, 4096U, 0xFFFFFFFFULL, &s->ring_dma))
        return false;
    memset(s->ring_dma.va, 0, s->ring_dma.size);

    s->initialized = true;
    s->is_dst      = is_dst;
    s->is_lmac     = is_lmac;
    s->ring_id     = ring_id;
    s->entry_size  = entry_words;
    s->num_entries = num_entries;
    s->ring_size   = entry_words * num_entries;
    s->base_va     = (uint32_t *)s->ring_dma.va;
    s->base_pa     = s->ring_dma.phys;

    s->rdp_ptr     = &rdp_va[ring_id];
    s->rdp_pa      = dp->ce->rdp_dma.phys + (uint64_t)ring_id * sizeof(uint32_t);
    *s->rdp_ptr    = 0;

    if (is_lmac) {
        uint32_t idx = ring_id - HAL_SRNG_RING_ID_DMAC_CMN_START;
        s->wrp_ptr  = &wrp_va[idx];
        s->wrp_pa   = dp->wrp_dma.phys + (uint64_t)idx * sizeof(uint32_t);
        *s->wrp_ptr = 0;
    }
    return true;
}

static void hw_init_umac_src(wcn_dp_ctx_t *dp, wcn_dp_srng_t *s, bool is_wbm_idle)
{
    wcn_mhi_ctx_t *mhi = dp->mhi;
    uint32_t r0 = s->reg_r0_base;
    uint32_t r2 = s->reg_r2_base;
    uint32_t val;

    if (s->use_msi) {
        wcn_w32(mhi, r0 + SRNG_SRC_MSI1_BASE_LSB_OFF, (uint32_t)(s->msi_addr & 0xFFFFFFFFULL));
        val = ((uint32_t)(s->msi_addr >> 32) & 0xFFU) | SRNG_MSI1_BASE_MSB_ENABLE;
        wcn_w32(mhi, r0 + SRNG_SRC_MSI1_BASE_MSB_OFF, val);
        wcn_w32(mhi, r0 + SRNG_SRC_MSI1_DATA_OFF, s->msi_data);
    }

    wcn_w32(mhi, r0 + SRNG_SRC_BASE_LSB_OFF, (uint32_t)(s->base_pa & 0xFFFFFFFFULL));
    val = ((uint32_t)(s->base_pa >> 32) & 0xFFU) |
          ((s->ring_size & 0xFFFFFU) << 8);
    wcn_w32(mhi, r0 + SRNG_SRC_BASE_MSB_OFF, val);

    wcn_w32(mhi, r0 + SRNG_SRC_RING_ID_OFF, s->entry_size & 0xFFU);

    val = ((s->intr_timer_us & 0xFFFFU) << 16) |
          ((s->intr_batch_entries * s->entry_size) & 0x7FFFU);
    wcn_w32(mhi, r0 + SRNG_SRC_CONSR_INT_IX0_OFF, val);

    val = s->low_thresh_en ? (s->low_threshold & 0xFFFFU) : 0U;
    wcn_w32(mhi, r0 + SRNG_SRC_CONSR_INT_IX1_OFF, val);

    if (!is_wbm_idle) {
        wcn_w32(mhi, r0 + SRNG_SRC_TP_ADDR_LSB_OFF, (uint32_t)(s->rdp_pa & 0xFFFFFFFFULL));
        wcn_w32(mhi, r0 + SRNG_SRC_TP_ADDR_MSB_OFF, (uint32_t)(s->rdp_pa >> 32));
    }

    wcn_w32(mhi, r2, 0);
    wcn_w32(mhi, r2 + HAL_OFFSET_HP_TO_TP, 0);
    *s->rdp_ptr = 0;

    val = SRNG_MISC_MSI_LOOPCNT_DISABLE | SRNG_MISC_SRNG_ENABLE;
    if (is_wbm_idle)
        val |= SRNG_MISC_RING_ID_DISABLE;
    wcn_w32(mhi, r0 + SRNG_SRC_MISC_OFF, val);
}

static void hw_init_umac_dst(wcn_dp_ctx_t *dp, wcn_dp_srng_t *s)
{
    wcn_mhi_ctx_t *mhi = dp->mhi;
    uint32_t r0 = s->reg_r0_base;
    uint32_t r2 = s->reg_r2_base;
    uint32_t val;

    if (s->use_msi) {
        wcn_w32(mhi, r0 + SRNG_DST_MSI1_BASE_LSB_OFF, (uint32_t)(s->msi_addr & 0xFFFFFFFFULL));
        val = ((uint32_t)(s->msi_addr >> 32) & 0xFFU) | SRNG_MSI1_BASE_MSB_ENABLE;
        wcn_w32(mhi, r0 + SRNG_DST_MSI1_BASE_MSB_OFF, val);
        wcn_w32(mhi, r0 + SRNG_DST_MSI1_DATA_OFF, s->msi_data);
    }

    wcn_w32(mhi, r0 + SRNG_DST_BASE_LSB_OFF, (uint32_t)(s->base_pa & 0xFFFFFFFFULL));
    val = ((uint32_t)(s->base_pa >> 32) & 0xFFU) |
          ((s->ring_size & 0xFFFFFU) << 8);
    wcn_w32(mhi, r0 + SRNG_DST_BASE_MSB_OFF, val);

    val = ((s->ring_id & 0xFFU) << 8) | (s->entry_size & 0xFFU);
    wcn_w32(mhi, r0 + SRNG_DST_RING_ID_OFF, val);

    val = (((s->intr_timer_us >> 3) & 0xFFFFU) << 16) |
          ((s->intr_batch_entries * s->entry_size) & 0x7FFFU);
    wcn_w32(mhi, r0 + SRNG_DST_PRDR_INT_SETUP_OFF, val);

    wcn_w32(mhi, r0 + SRNG_DST_HP_ADDR_LSB_OFF, (uint32_t)(s->rdp_pa & 0xFFFFFFFFULL));
    wcn_w32(mhi, r0 + SRNG_DST_HP_ADDR_MSB_OFF, (uint32_t)(s->rdp_pa >> 32));

    wcn_w32(mhi, r2, 0);
    wcn_w32(mhi, r2 + HAL_OFFSET_HP_TO_TP, 0);
    *s->rdp_ptr = 0;

    wcn_w32(mhi, r0 + SRNG_DST_MISC_OFF, SRNG_MISC_SRNG_ENABLE);
}

/* ---- RX buffer & link descriptor cookie mapping ---- */

static uint32_t rx_buf_idx_to_cookie(uint32_t buf_idx)
{
    uint32_t chunk = buf_idx / WCN_DP_RX_BUFS_PER_CHUNK;
    uint32_t slot  = buf_idx % WCN_DP_RX_BUFS_PER_CHUNK;
    uint32_t ppt   = WCN_DP_RX_PPT_BASE + chunk;
    return (ppt << 9) | (slot & 0x1FFU);
}

static bool rx_cookie_to_idx(uint32_t cookie, uint32_t *out_idx)
{
    uint32_t ppt = (cookie >> 9) & 0x7FFU;
    uint32_t spt = cookie & 0x1FFU;
    if (ppt < WCN_DP_RX_PPT_BASE || ppt >= WCN_DP_RX_PPT_BASE + WCN_DP_RX_BUF_CHUNKS)
        return false;
    *out_idx = (ppt - WCN_DP_RX_PPT_BASE) * WCN_DP_RX_BUFS_PER_CHUNK + spt;
    return (*out_idx < WCN_DP_RX_BUF_TOTAL);
}

static uint8_t *rx_buf_get_va(wcn_dp_ctx_t *dp, uint32_t buf_idx)
{
    uint32_t chunk = buf_idx / WCN_DP_RX_BUFS_PER_CHUNK;
    uint32_t slot  = buf_idx % WCN_DP_RX_BUFS_PER_CHUNK;
    return (uint8_t *)dp->rx_pool[chunk].va + (size_t)slot * WCN_DP_RX_BUF_SIZE;
}

static uint64_t rx_buf_get_pa(const wcn_dp_ctx_t *dp, uint32_t buf_idx)
{
    uint32_t chunk = buf_idx / WCN_DP_RX_BUFS_PER_CHUNK;
    uint32_t slot  = buf_idx % WCN_DP_RX_BUFS_PER_CHUNK;
    return dp->rx_pool[chunk].phys + (uint64_t)slot * WCN_DP_RX_BUF_SIZE;
}

static void replenish_rx_buf_list(wcn_dp_ctx_t *dp, const uint32_t *buf_ids, uint32_t count)
{
    wcn_dp_srng_t *s = &dp->rx_refill_buf_ring;
    uint32_t posted = 0;

    if (!s->initialized || count == 0)
        return;

    dp_srng_access_begin(s);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t *raw = dp_srng_src_get_next_entry(s);
        uint32_t idx = buf_ids[i];
        if (!raw)
            break;
        /* Clear first 160 bytes (msdu_end + mpdu_start tag) before returning to HW */
        memset(rx_buf_get_va(dp, idx), 0, 160U);
        buf_addr_set((hal_buf_addr_t *)raw, rx_buf_get_pa(dp, idx),
                     rx_buf_idx_to_cookie(idx), HAL_RX_BUF_RBM_SW1_BM);
        posted++;
    }
    if (posted > 0) {
        dp_srng_access_end(dp, s);
        dp->stats.rx_bufs_replenished += posted;
    }
}

static void return_link_desc_to_wbm(wcn_dp_ctx_t *dp, uint64_t paddr, uint32_t cookie)
{
    wcn_dp_srng_t *s = &dp->wbm_desc_rel_ring;
    uint32_t *raw;
    hal_wbm_release_ring_t *rel;

    dp_srng_access_begin(s);
    raw = dp_srng_src_get_next_entry(s);
    if (!raw) {
        fprintf(stderr, "[%5llu ms] WARN: HAL_SW2WBM_RELEASE ring full!\n",
                wcn_elapsed_ms(dp->mhi));
        return;
    }
    rel = (hal_wbm_release_ring_t *)raw;
    memset(rel, 0, sizeof(*rel));
    buf_addr_set(&rel->buf_addr_info, paddr, cookie, HAL_RX_BUF_RBM_WBM_DEV0_IDLE);
    /* REL_SRC_MODULE_SW(4) | PUT_IN_IDLE(0<<3) | DESC_TYPE_MSDU_LINK(1<<6) = 0x44 */
    rel->info0 = 0x00000044UL;
    dp_srng_access_end(dp, s);
    dp->stats.link_descs_returned++;
}

/* ---- Step 1: Allocate & initialize UMAC + PMAC SRNGs ---- */

bool wcn_dp_alloc_and_init(wcn_dp_ctx_t *dp, wcn_mhi_ctx_t *mhi, wcn_ce_ctx_t *ce,
                           wcn_htc_wmi_ctx_t *hw, uint32_t cmem_base, bool verbose)
{
    memset(dp, 0, sizeof(*dp));
    dp->mhi       = mhi;
    dp->ce        = ce;
    dp->hw        = hw;
    dp->cmem_base = cmem_base;
    dp->verbose   = verbose;

    /* 1. Shared HAL WRP buffer (128 u32s, <4GB) */
    if (!wcn_dma_alloc(mhi, 128U * sizeof(uint32_t), 4096U, 0xFFFFFFFFULL, &dp->wrp_dma))
        goto fail;
    memset(dp->wrp_dma.va, 0, dp->wrp_dma.size);

    /* 2. 4 x 4KB SPT pages (16 KB contiguous) for HW Cookie Conversion */
    if (!wcn_dma_alloc(mhi, WCN_DP_RX_BUF_CHUNKS * 4096U, 4096U, 0xFFFFFFFFULL, &dp->spt_dma))
        goto fail;
    memset(dp->spt_dma.va, 0, dp->spt_dma.size);
    {
        uint64_t *spt = (uint64_t *)dp->spt_dma.va;
        for (uint32_t idx = 0; idx < WCN_DP_RX_BUF_TOTAL; idx++)
            spt[idx] = (uint64_t)(idx + 1U); /* non-zero cookie value */
    }

    /* 3. RX packet buffer pool: 4 x 1 MB = 2048 x 2048 B buffers */
    for (uint32_t i = 0; i < WCN_DP_RX_BUF_CHUNKS; i++) {
        uint32_t bytes = WCN_DP_RX_BUFS_PER_CHUNK * WCN_DP_RX_BUF_SIZE;
        if (!wcn_dma_alloc(mhi, bytes, 4096U, 0xFFFFFFFFULL, &dp->rx_pool[i]))
            goto fail;
        memset(dp->rx_pool[i].va, 0, bytes);
    }

    /* 4. WBM idle link descriptor bank: 2048 x 128 B = 256 KB */
    if (!wcn_dma_alloc(mhi, WCN_DP_LINK_DESC_COUNT * WCN_DP_LINK_DESC_SIZE,
                       4096U, 0xFFFFFFFFULL, &dp->link_desc_bank))
        goto fail;
    memset(dp->link_desc_bank.va, 0, dp->link_desc_bank.size);

    /* 5. Monitor status buffer pools: 2 x 1 MB = 512 x 2048 B per LMAC */
    for (uint32_t i = 0; i < WCN_DP_NUM_LMACS; i++) {
        uint32_t bytes = WCN_DP_MON_STATUS_ENTRIES * WCN_DP_MON_STATUS_STRIDE;
        if (!wcn_dma_alloc(mhi, bytes, 4096U, 0xFFFFFFFFULL, &dp->mon_status_pool[i]))
            goto fail;
        memset(dp->mon_status_pool[i].va, 0, bytes);
    }

    /* 5.5 M5: TX buffer pool (512 x 2048 B = 1 MB) + TX SPT page (4 KB, PPT index 0) */
    if (!wcn_dma_alloc(mhi, WCN_DP_TX_BUF_COUNT * WCN_DP_TX_BUF_SIZE, 4096U,
                       0xFFFFFFFFULL, &dp->tx_pool))
        goto fail;
    memset(dp->tx_pool.va, 0, dp->tx_pool.size);
    if (!wcn_dma_alloc(mhi, 4096U, 4096U, 0xFFFFFFFFULL, &dp->tx_spt))
        goto fail;
    memset(dp->tx_spt.va, 0, dp->tx_spt.size);
    {
        uint64_t *spt = (uint64_t *)dp->tx_spt.va;
        for (uint32_t i = 0; i < WCN_DP_TX_BUF_COUNT; i++)
            spt[i] = (uint64_t)i; /* SW-visible TX desc identifier per slot */
    }

    /* 6. Allocate UMAC SRNGs */
    if (!alloc_srng_common(dp, &dp->wbm_idle_ring, HAL_SRNG_RING_ID_WBM_IDLE_LINK,
                           false, false, 2U, WCN_DP_LINK_DESC_COUNT))
        goto fail;
    dp->wbm_idle_ring.reg_r0_base        = HAL_WBM_IDLE_LINK_R0;
    dp->wbm_idle_ring.reg_r2_base        = HAL_WBM_IDLE_LINK_R2_HP;
    dp->wbm_idle_ring.shadow_bar0_off    = HAL_SHADOW_REG(SHADOW_IDX_WBM_IDLE_LINK);
    dp->wbm_idle_ring.intr_batch_entries = 1U;
    dp->wbm_idle_ring.intr_timer_us      = 256U;

    if (!alloc_srng_common(dp, &dp->wbm_desc_rel_ring, HAL_SRNG_RING_ID_WBM_SW0_RELEASE,
                           false, false, 8U, WCN_DP_WBM_REL_ENTRIES))
        goto fail;
    dp->wbm_desc_rel_ring.reg_r0_base        = HAL_WBM_SW_REL_R0;
    dp->wbm_desc_rel_ring.reg_r2_base        = HAL_WBM_SW_REL_R2_HP;
    dp->wbm_desc_rel_ring.shadow_bar0_off    = HAL_SHADOW_REG(SHADOW_IDX_SW2WBM_REL);
    dp->wbm_desc_rel_ring.intr_batch_entries = 1U;
    dp->wbm_desc_rel_ring.intr_timer_us      = 256U;

    if (!alloc_srng_common(dp, &dp->wbm2sw3_rx_rel_ring, HAL_SRNG_RING_ID_WBM2SW3_RELEASE,
                           true, false, 8U, WCN_DP_WBM2SW3_ENTRIES))
        goto fail;
    dp->wbm2sw3_rx_rel_ring.reg_r0_base        = HAL_WBM2SW0_REL_R0 + 3U * HAL_WBM2SW_R0_STRIDE;
    dp->wbm2sw3_rx_rel_ring.reg_r2_base        = HAL_WBM2SW0_REL_R2_HP + 3U * HAL_WBM2SW_R2_STRIDE;
    dp->wbm2sw3_rx_rel_ring.shadow_bar0_off    = HAL_SHADOW_REG(SHADOW_IDX_WBM2SW_BASE + 3U);
    dp->wbm2sw3_rx_rel_ring.intr_batch_entries = 1U;
    dp->wbm2sw3_rx_rel_ring.intr_timer_us      = 256U;

    if (!alloc_srng_common(dp, &dp->reo_exc_ring, HAL_SRNG_RING_ID_REO2SW0,
                           true, false, 8U, WCN_DP_REO_EXC_ENTRIES))
        goto fail;
    dp->reo_exc_ring.reg_r0_base        = HAL_REO_EXC_R0;
    dp->reo_exc_ring.reg_r2_base        = HAL_REO_EXC_R2_HP;
    dp->reo_exc_ring.shadow_bar0_off    = HAL_SHADOW_REG(SHADOW_IDX_REO_EXC);
    dp->reo_exc_ring.intr_batch_entries = 1U;
    dp->reo_exc_ring.intr_timer_us      = 256U;

    for (uint32_t i = 0; i < WCN_DP_REO_DST_COUNT; i++) {
        wcn_dp_srng_t *r = &dp->reo_dst_ring[i];
        if (!alloc_srng_common(dp, r, HAL_SRNG_RING_ID_REO2SW1 + i,
                               true, false, 8U, WCN_DP_REO_DST_ENTRIES))
            goto fail;
        r->reg_r0_base        = HAL_REO1_DST_R0 + i * HAL_REO_DST_R0_STRIDE;
        r->reg_r2_base        = HAL_REO1_DST_R2_HP + i * HAL_REO_DST_R2_STRIDE;
        r->shadow_bar0_off    = HAL_SHADOW_REG(SHADOW_IDX_REO_DST_BASE + i);
        r->intr_batch_entries = 1U;
        r->intr_timer_us      = 256U;
    }

    /* 6.5 M5: TX rings - HAL_TCL_DATA[0] (SRC) + HAL_WBM2SW_RELEASE[0] (DST) */
    if (!alloc_srng_common(dp, &dp->tcl_data_ring, HAL_SRNG_RING_ID_SW2TCL1,
                           false, false, 8U, WCN_DP_TCL_DATA_ENTRIES))
        goto fail;
    dp->tcl_data_ring.reg_r0_base        = HAL_TCL1_RING_R0_BASE;
    dp->tcl_data_ring.reg_r2_base        = HAL_TCL1_RING_R2_HP;
    dp->tcl_data_ring.shadow_bar0_off    = HAL_SHADOW_REG(SHADOW_IDX_TCL_DATA_BASE);
    dp->tcl_data_ring.intr_batch_entries = 1U;
    dp->tcl_data_ring.intr_timer_us      = 256U;

    if (!alloc_srng_common(dp, &dp->tx_comp_ring, HAL_SRNG_RING_ID_WBM2SW0_RELEASE,
                           true, false, 8U, WCN_DP_TX_COMP_ENTRIES))
        goto fail;
    dp->tx_comp_ring.reg_r0_base        = HAL_WBM2SW0_REL_R0;
    dp->tx_comp_ring.reg_r2_base        = HAL_WBM2SW0_REL_R2_HP;
    dp->tx_comp_ring.shadow_bar0_off    = HAL_SHADOW_REG(SHADOW_IDX_WBM2SW_BASE);
    dp->tx_comp_ring.intr_batch_entries = 1U;
    dp->tx_comp_ring.intr_timer_us      = 256U;

    /* 7. Allocate PMAC/LMAC SRNGs */
    if (!alloc_srng_common(dp, &dp->rx_refill_buf_ring, HAL_SRNG_SW2RXDMA_BUF0,
                           false, true, 2U, WCN_DP_RX_REFILL_ENTRIES))
        goto fail;
    dp->rx_refill_buf_ring.intr_timer_us = 200U;
    dp->rx_refill_buf_ring.low_thresh_en = true;
    dp->rx_refill_buf_ring.low_threshold = (WCN_DP_RX_REFILL_ENTRIES / 8U) * 2U;

    for (uint32_t i = 0; i < WCN_DP_NUM_LMACS; i++) {
        uint32_t rid = (i == 0) ? HAL_SRNG_SW2RXDMA_BUF1_MAC0 : HAL_SRNG_SW2RXDMA_BUF1_MAC1;
        if (!alloc_srng_common(dp, &dp->rx_mac_buf_ring[i], rid,
                               false, true, 2U, WCN_DP_RX_MAC_BUF_ENTRIES))
            goto fail;
        dp->rx_mac_buf_ring[i].intr_timer_us = 200U;
        dp->rx_mac_buf_ring[i].low_thresh_en = true;
        dp->rx_mac_buf_ring[i].low_threshold = (WCN_DP_RX_MAC_BUF_ENTRIES / 8U) * 2U;
    }

    if (!alloc_srng_common(dp, &dp->rxdma_err_dst_ring, HAL_SRNG_RXDMA_DST_MAC0,
                           true, true, 8U, WCN_DP_RXDMA_DST_ENTRIES))
        goto fail;
    dp->rxdma_err_dst_ring.intr_batch_entries = 1U;
    dp->rxdma_err_dst_ring.intr_timer_us      = 256U;

    for (uint32_t i = 0; i < WCN_DP_NUM_LMACS; i++) {
        uint32_t rid = (i == 0) ? HAL_SRNG_MON_STATUS_MAC0 : HAL_SRNG_MON_STATUS_MAC1;
        wcn_dp_srng_t *ms = &dp->rx_mon_status_ring[i];
        if (!alloc_srng_common(dp, ms, rid, false, true, 2U, WCN_DP_MON_STATUS_ENTRIES))
            goto fail;
        ms->intr_batch_entries = 1U;
        ms->intr_timer_us      = 200U;
        ms->low_thresh_en      = true;
        ms->low_threshold      = (WCN_DP_MON_STATUS_ENTRIES / 8U) * 2U;
        if (mhi->pci.MsiAddress != 0 && mhi->pci.MsiVectorCount >= 12U) {
            ms->use_msi  = true;
            ms->msi_addr = mhi->pci.MsiAddress;
            ms->msi_data = mhi->pci.MsiData + 8U + i; /* vec[8] & vec[9] */
        }
    }

    /* 8. Program UMAC SRNG registers + CMEM PPT under MHI wake */
    wcn_mhi_wake(mhi);

    hw_init_umac_src(dp, &dp->wbm_idle_ring, true);
    hw_init_umac_src(dp, &dp->wbm_desc_rel_ring, false);
    hw_init_umac_src(dp, &dp->tcl_data_ring, false);   /* M5: HAL_TCL_DATA[0] */
    hw_init_umac_dst(dp, &dp->wbm2sw3_rx_rel_ring);
    hw_init_umac_dst(dp, &dp->tx_comp_ring);           /* M5: HAL_WBM2SW_RELEASE[0] */
    hw_init_umac_dst(dp, &dp->reo_exc_ring);
    for (uint32_t i = 0; i < WCN_DP_REO_DST_COUNT; i++)
        hw_init_umac_dst(dp, &dp->reo_dst_ring[i]);

    /* Write 4 SPT page addresses (paddr >> 12) into CMEM PPT at indices 256..259 */
    if (dp->cmem_base != 0) {
        for (uint32_t i = 0; i < WCN_DP_RX_BUF_CHUNKS; i++) {
            uint64_t page_pa = dp->spt_dma.phys + (uint64_t)i * 4096ULL;
            uint32_t ppt_off = (WCN_DP_RX_PPT_BASE + i) * 4U;
            wcn_w32(mhi, dp->cmem_base + ppt_off, (uint32_t)(page_pa >> 12));
        }
        /* M5: TX SPT page lives at CMEM PPT index 0 */
        wcn_w32(mhi, dp->cmem_base, (uint32_t)(dp->tx_spt.phys >> 12));
    }

    wcn_mhi_release(mhi);

    /* 9. Populate HAL_WBM_IDLE_LINK with (WCN_DP_LINK_DESC_COUNT - 1) descriptors */
    {
        wcn_dp_srng_t *s = &dp->wbm_idle_ring;
        uint32_t filled = 0;
        dp_srng_access_begin(s);
        for (uint32_t i = 0; i < WCN_DP_LINK_DESC_COUNT - 1U; i++) {
            uint32_t *raw = dp_srng_src_get_next_entry(s);
            uint64_t pa   = dp->link_desc_bank.phys + (uint64_t)i * WCN_DP_LINK_DESC_SIZE;
            uint32_t cookie = ((i + 0x4000U) << 3) | 0U; /* bank 0 */
            if (!raw)
                break;
            buf_addr_set((hal_buf_addr_t *)raw, pa, cookie, HAL_RX_BUF_RBM_WBM_DEV0_IDLE);
            filled++;
        }
        dp_srng_access_end(dp, s);
        if (dp->verbose)
            printf("[%5llu ms] DP WBM_IDLE_LINK filled with %u link descs\n",
                   wcn_elapsed_ms(mhi), filled);
    }

    /* 10. Pre-fill rx_refill_buf_ring with (WCN_DP_RX_BUF_TOTAL - 1) RX packet buffers */
    {
        wcn_dp_srng_t *s = &dp->rx_refill_buf_ring;
        uint32_t filled = 0;
        dp_srng_access_begin(s);
        for (uint32_t i = 0; i < WCN_DP_RX_BUF_TOTAL - 1U; i++) {
            uint32_t *raw = dp_srng_src_get_next_entry(s);
            if (!raw)
                break;
            buf_addr_set((hal_buf_addr_t *)raw, rx_buf_get_pa(dp, i),
                         rx_buf_idx_to_cookie(i), HAL_RX_BUF_RBM_SW1_BM);
            filled++;
        }
        dp_srng_access_end(dp, s);
        if (dp->verbose)
            printf("[%5llu ms] DP rx_refill_buf_ring pre-filled with %u x %uB bufs\n",
                   wcn_elapsed_ms(mhi), filled, WCN_DP_RX_BUF_SIZE);
    }

    /* 11. Pre-fill rx_mon_status_ring[0..1] with (WCN_DP_MON_STATUS_ENTRIES - 1) buffers */
    for (uint32_t m = 0; m < WCN_DP_NUM_LMACS; m++) {
        wcn_dp_srng_t *s = &dp->rx_mon_status_ring[m];
        dp_srng_access_begin(s);
        for (uint32_t i = 0; i < WCN_DP_MON_STATUS_ENTRIES - 1U; i++) {
            uint32_t *raw = dp_srng_src_get_next_entry(s);
            uint64_t pa   = dp->mon_status_pool[m].phys + (uint64_t)i * WCN_DP_MON_STATUS_STRIDE;
            uint32_t cookie = (m << 18) | (i & 0x3FFFFU);
            if (!raw)
                break;
            buf_addr_set((hal_buf_addr_t *)raw, pa, cookie, HAL_RX_BUF_RBM_SW1_BM);
        }
        dp_srng_access_end(dp, s);
        dp->mon_status_spare_id[m]    = WCN_DP_MON_STATUS_ENTRIES - 1U;
        dp->mon_status_spare_avail[m] = true;
    }

    dp->allocated = true;
    printf("[%5llu ms] DP rings & pools ready (WRP=0x%llx, RX=%u x %uB, Link=%u, MonStat=2x%u)\n",
           wcn_elapsed_ms(mhi), dp->wrp_dma.phys, WCN_DP_RX_BUF_TOTAL - 1U,
           WCN_DP_RX_BUF_SIZE, WCN_DP_LINK_DESC_COUNT - 1U,
           WCN_DP_MON_STATUS_ENTRIES - 1U);
    return true;

fail:
    fprintf(stderr, "[%5llu ms] ERR: DP DMA allocation failed\n", wcn_elapsed_ms(mhi));
    wcn_dp_free(dp);
    return false;
}

/* ---- Step 2: HW Cookie Conversion + REO HW setup (before WMI_INIT_CMD) ---- */

bool wcn_dp_pre_wmi_init_cb(void *ctx)
{
    wcn_dp_ctx_t *dp = (wcn_dp_ctx_t *)ctx;
    wcn_mhi_ctx_t *mhi = dp->mhi;
    uint32_t val;

    if (!dp || !dp->allocated)
        return false;

    dp->db2dbm_supported = wcn_wmi_svc_supported(dp->hw, WCN_WMI_SVC_HW_DB2DBM_CONVERSION);

    wcn_mhi_wake(mhi);

    /* 1. ath12k_wifi7_hal_cc_config() for WCN7850 */
    if (dp->cmem_base != 0) {
        wcn_w32(mhi, HAL_REO1_SW_COOKIE_CFG0, dp->cmem_base);
        wcn_w32(mhi, HAL_REO1_SW_COOKIE_CFG1, 0x001D1310UL);

        wcn_w32(mhi, HAL_WBM_SW_COOKIE_CFG0, dp->cmem_base);
        wcn_w32(mhi, HAL_WBM_SW_COOKIE_CFG1, 0x00051310UL);

        val = wcn_r32(mhi, HAL_WBM_SW_COOKIE_CFG2);
        val |= 0x0000000BUL; /* RELEASE_PATH_EN | ERR_PATH_EN | CONV_IND_EN */
        wcn_w32(mhi, HAL_WBM_SW_COOKIE_CFG2, val);

        val = wcn_r32(mhi, HAL_WBM_SW_COOKIE_CONVERT_CFG);
        val |= 0x0000013AUL; /* GLOBAL_EN | WBM2SW0/2/3/4 (wcn7850) */
        wcn_w32(mhi, HAL_WBM_SW_COOKIE_CONVERT_CFG, val);
    }

    /* 2. ath12k_wifi7_hal_reo_hw_setup() */
    val = wcn_r32(mhi, HAL_REO1_GEN_ENABLE);
    val |= (1UL << 2) | (1UL << 3); /* AGING_LIST_ENABLE | AGING_FLUSH_ENABLE */
    wcn_w32(mhi, HAL_REO1_GEN_ENABLE, val);

    val = wcn_r32(mhi, HAL_REO1_MISC_CTRL_ADDR);
    val &= ~((0xFUL << 17) | (0xFUL << 21)); /* FRAG_DST_RING & BAR_DST_RING -> REO2SW0 */
    wcn_w32(mhi, HAL_REO1_MISC_CTRL_ADDR, val);

    wcn_w32(mhi, HAL_REO1_AGING_THRESH_IX_0, 100000UL); /* 100 ms */
    wcn_w32(mhi, HAL_REO1_AGING_THRESH_IX_1, 100000UL);
    wcn_w32(mhi, HAL_REO1_AGING_THRESH_IX_2, 100000UL);
    wcn_w32(mhi, HAL_REO1_AGING_THRESH_IX_3, 40000UL);  /* 40 ms */

    wcn_w32(mhi, HAL_REO1_DEST_RING_CTRL_IX_2, 0x43214321UL);
    wcn_w32(mhi, HAL_REO1_DEST_RING_CTRL_IX_3, 0x43214321UL);

    wcn_mhi_release(mhi);

    dp->hw_cc_configured = true;
    printf("[%5llu ms] DP HW Cookie Conversion (CMEM=0x%x) & REO setup done (db2dbm=%d)\n",
           wcn_elapsed_ms(mhi), dp->cmem_base, dp->db2dbm_supported ? 1 : 0);
    return true;
}

/* ---- Step 3 & 4: HTT SRING_SETUP & RX_RING_SELECTION_CFG ---- */

static bool send_htt_sring_setup(wcn_dp_ctx_t *dp, const wcn_dp_srng_t *s,
                                 uint8_t htt_ring_type, uint8_t htt_ring_id, uint8_t pdev_id)
{
    htt_srng_setup_cmd_t cmd;
    uint64_t hp_pa, tp_pa;
    uint32_t loop_dis = (htt_ring_type == HTT_SW_TO_HW_RING) ? 1U : 0U;

    memset(&cmd, 0, sizeof(cmd));

    if (!s->is_dst) {
        hp_pa = s->wrp_pa;
        tp_pa = s->rdp_pa;
    } else {
        hp_pa = s->rdp_pa;
        tp_pa = s->wrp_pa;
    }

    cmd.info0 = (HTT_H2T_MSG_TYPE_SRING_SETUP & 0xFFUL) |
                (((uint32_t)pdev_id & 0xFFUL) << 8) |
                (((uint32_t)htt_ring_id & 0xFFUL) << 16) |
                (((uint32_t)htt_ring_type & 0xFFUL) << 24);
    cmd.ring_base_addr_lo = (uint32_t)(s->base_pa & 0xFFFFFFFFULL);
    cmd.ring_base_addr_hi = (uint32_t)(s->base_pa >> 32);
    cmd.info1 = (s->ring_size & 0xFFFFUL) |
                ((s->entry_size & 0xFFUL) << 16) |
                (loop_dis << 25);

    cmd.ring_head_off32_remote_addr_lo = (uint32_t)(hp_pa & 0xFFFFFFFFULL);
    cmd.ring_head_off32_remote_addr_hi = (uint32_t)(hp_pa >> 32);
    cmd.ring_tail_off32_remote_addr_lo = (uint32_t)(tp_pa & 0xFFFFFFFFULL);
    cmd.ring_tail_off32_remote_addr_hi = (uint32_t)(tp_pa >> 32);

    if (s->use_msi) {
        cmd.ring_msi_addr_lo = (uint32_t)(s->msi_addr & 0xFFFFFFFFULL);
        cmd.ring_msi_addr_hi = (uint32_t)(s->msi_addr >> 32);
        cmd.msi_data         = s->msi_data;
    }

    cmd.intr_info = ((s->intr_batch_entries * s->entry_size) & 0x7FFFUL) |
                    (((s->intr_timer_us >> 3) & 0xFFFFUL) << 16);
    cmd.info2     = s->low_thresh_en ? (s->low_threshold & 0xFFFFUL) : 0U;

    if (dp->verbose) {
        printf("[%5llu ms] HTT TX SRING_SETUP: rid=%u htt_type=%u htt_id=%u pdev=%u "
               "entries=%u base=0x%llx msi=%u\n",
               wcn_elapsed_ms(dp->mhi), s->ring_id, htt_ring_type, htt_ring_id, pdev_id,
               s->num_entries, s->base_pa, s->use_msi ? s->msi_data : 0U);
    }
    return wcn_htt_send(dp->hw, (const uint8_t *)&cmd, (uint32_t)sizeof(cmd));
}

bool wcn_dp_htt_setup(wcn_dp_ctx_t *dp)
{
    if (!dp || !dp->allocated)
        return false;

    /* 1. 6 x HTT_H2T_MSG_TYPE_SRING_SETUP (exact WCN7850 ath12k_dp_rx_htt_setup) */
    if (!send_htt_sring_setup(dp, &dp->rx_refill_buf_ring,
                              HTT_SW_TO_SW_RING, HTT_HOST1_TO_FW_RXBUF_RING, 0U))
        return false;

    for (uint8_t m = 0; m < WCN_DP_NUM_LMACS; m++) {
        if (!send_htt_sring_setup(dp, &dp->rx_mac_buf_ring[m],
                                  HTT_SW_TO_HW_RING, HTT_RXDMA_HOST_BUF_RING, (uint8_t)(m + 1U)))
            return false;
    }

    if (!send_htt_sring_setup(dp, &dp->rxdma_err_dst_ring,
                              HTT_HW_TO_SW_RING, HTT_RXDMA_NON_MONITOR_DEST_RING, 1U))
        return false;

    for (uint8_t m = 0; m < WCN_DP_NUM_LMACS; m++) {
        if (!send_htt_sring_setup(dp, &dp->rx_mon_status_ring[m],
                                  HTT_SW_TO_HW_RING, HTT_RXDMA_MONITOR_STATUS_RING, (uint8_t)(m + 1U)))
            return false;
    }

    /* 2. Stage A: initial RX_RING_SELECTION_CFG on rx_mac_buf_ring[0..1]
     *    Programs WCN7850 400-byte hal_rx_desc_wcn7850 offsets (400/272/144/0).
     */
    for (uint8_t m = 0; m < WCN_DP_NUM_LMACS; m++) {
        htt_rx_ring_sel_cfg_cmd_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        /* OFFSET_VALID=BIT(26), EN_RXMON=BIT(28) */
        cfg.info0 = HTT_H2T_MSG_TYPE_RX_RING_SEL_CFG |
                    (((uint32_t)(m + 1U)) << 8) |
                    ((uint32_t)HTT_RXDMA_HOST_BUF_RING << 16) |
                    (1UL << 26) | (1UL << 28);
        cfg.info1              = WCN_DP_RX_BUF_SIZE; /* 2048 */
        cfg.pkt_type_en_flags2 = 0x01000000UL;       /* FP BAR */
        cfg.pkt_type_en_flags3 = 0x01240000UL;       /* FP MCAST|UCAST|NULL DATA */
        cfg.rx_filter_tlv      = 0x0000000DUL;       /* MPDU_START | RX_PACKET | MSDU_END */
        cfg.rx_packet_offset   = 400UL | (272UL << 16);
        cfg.rx_mpdu_offset     = (144UL << 16);
        cfg.rx_msdu_offset     = 0UL;
        if (!wcn_htt_send(dp->hw, (const uint8_t *)&cfg, (uint32_t)sizeof(cfg)))
            return false;
    }

    dp->htt_rings_ready = true;
    printf("[%5llu ms] DP HTT setup complete (6 SRING_SETUP + 2 Stage-A RX_RING_SEL_CFG)\n",
           wcn_elapsed_ms(dp->mhi));
    return true;
}

bool wcn_dp_mon_config_filters(wcn_dp_ctx_t *dp, bool enable)
{
    if (!dp || !dp->htt_rings_ready)
        return false;

    if (enable) {
        /* Stage B: enable full FP+MO monitor filters on rx_mac_buf_ring[0..1]
         *          and rx_mon_status_ring[0..1] (exact dp_htt.c:1257-1292).
         */
        for (uint8_t m = 0; m < WCN_DP_NUM_LMACS; m++) {
            htt_rx_ring_sel_cfg_cmd_t cfg;
            memset(&cfg, 0, sizeof(cfg));
            /* OFFSET_VALID=0 (keep Stage A), DROP_THRES_VAL=BIT(27), EN_RXMON=BIT(28) */
            cfg.info0 = HTT_H2T_MSG_TYPE_RX_RING_SEL_CFG |
                        (((uint32_t)(m + 1U)) << 8) |
                        ((uint32_t)HTT_RXDMA_HOST_BUF_RING << 16) |
                        (1UL << 27) | (1UL << 28);
            /* BUF_SIZE=2048, CONF_LEN_MGMT/CTRL/DATA = 7 (full DMA) */
            cfg.info1              = WCN_DP_RX_BUF_SIZE | (7UL << 16) | (7UL << 19) | (7UL << 22);
            cfg.pkt_type_en_flags0 = 0x2DB6DB6DUL;
            cfg.pkt_type_en_flags1 = 0x0002DB6DUL;
            cfg.pkt_type_en_flags2 = 0x2DB6DB6DUL;
            cfg.pkt_type_en_flags3 = 0x05B6DB6DUL;
            cfg.rx_filter_tlv      = 0x00003F7FUL; /* MON_DEST_RING */
            cfg.info2              = 0x000E0020UL; /* drop_thresh=32 + log mgmt/ctrl/data */
            cfg.info3              = 0x00000003UL; /* en_tlv_pkt_offset=1, pkt_tlv_offset=1 */
            if (!wcn_htt_send(dp->hw, (const uint8_t *)&cfg, (uint32_t)sizeof(cfg)))
                return false;
        }

        for (uint8_t m = 0; m < WCN_DP_NUM_LMACS; m++) {
            htt_rx_ring_sel_cfg_cmd_t cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.info0 = HTT_H2T_MSG_TYPE_RX_RING_SEL_CFG |
                        (((uint32_t)(m + 1U)) << 8) |
                        ((uint32_t)HTT_RXDMA_MONITOR_STATUS_RING << 16) |
                        (1UL << 27) | (1UL << 28);
            cfg.info1              = WCN_DP_MON_STATUS_BUF_SIZE | (7UL << 16) | (7UL << 19) | (7UL << 22);
            cfg.pkt_type_en_flags0 = 0x2DB6DB6DUL;
            cfg.pkt_type_en_flags1 = 0x0002DB6DUL;
            cfg.pkt_type_en_flags2 = 0x2DB6DB6DUL;
            cfg.pkt_type_en_flags3 = 0x05B6DB6DUL;
            cfg.rx_filter_tlv      = 0x00001F01UL; /* MON_STATUS_RING */
            cfg.info2              = 0x000E0020UL;
            cfg.info3              = 0x00000003UL;
            if (!wcn_htt_send(dp->hw, (const uint8_t *)&cfg, (uint32_t)sizeof(cfg)))
                return false;
        }

        printf("[%5llu ms] DP HTT Monitor filters ENABLED (4x RX_RING_SEL_CFG, status_sz=%u B)\n",
               wcn_elapsed_ms(dp->mhi), WCN_DP_MON_STATUS_BUF_SIZE);
    } else {
        /* Stage C: reset monitor status rings back to default non-monitor filter */
        for (uint8_t m = 0; m < WCN_DP_NUM_LMACS; m++) {
            htt_rx_ring_sel_cfg_cmd_t cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.info0 = HTT_H2T_MSG_TYPE_RX_RING_SEL_CFG |
                        (((uint32_t)(m + 1U)) << 8) |
                        ((uint32_t)HTT_RXDMA_MONITOR_STATUS_RING << 16) |
                        (1UL << 28);
            cfg.info1              = WCN_DP_MON_STATUS_BUF_SIZE;
            cfg.pkt_type_en_flags0 = 0x09049249UL;
            cfg.pkt_type_en_flags1 = 0x00001249UL;
            cfg.pkt_type_en_flags2 = 0x09200000UL;
            cfg.pkt_type_en_flags3 = 0x01249249UL;
            cfg.rx_filter_tlv      = 0x00003201UL;
            if (!wcn_htt_send(dp->hw, (const uint8_t *)&cfg, (uint32_t)sizeof(cfg)))
                return false;
        }
        printf("[%5llu ms] DP HTT Monitor filters RESET\n", wcn_elapsed_ms(dp->mhi));
    }

    return true;
}

void wcn_dp_set_tuned_freq(wcn_dp_ctx_t *dp, uint32_t freq_mhz)
{
    if (dp)
        dp->tuned_freq_mhz = freq_mhz;
}

/* ---- Legacy CCK/OFDM rate code helpers ---- */

static uint8_t cck_code_to_500kbps(uint8_t code)
{
    switch (code & 0x7U) {
    case 1: return 22U; /* 11 Mbps LP */
    case 2: return 11U; /* 5.5 Mbps LP */
    case 3: return 4U;  /* 2 Mbps LP */
    case 4: return 2U;  /* 1 Mbps LP */
    case 5: return 22U; /* 11 Mbps SP */
    case 6: return 11U; /* 5.5 Mbps SP */
    case 7: return 4U;  /* 2 Mbps SP */
    default: return 2U;
    }
}

static uint8_t ofdm_code_to_500kbps(uint8_t code)
{
    switch (code & 0xFU) {
    case 8:  return 96U;  /* 48 Mbps */
    case 9:  return 48U;  /* 24 Mbps */
    case 10: return 24U;  /* 12 Mbps */
    case 11: return 12U;  /* 6 Mbps */
    case 12: return 108U; /* 54 Mbps */
    case 13: return 72U;  /* 36 Mbps */
    case 14: return 36U;  /* 18 Mbps */
    case 15: return 18U;  /* 9 Mbps */
    default: return 12U;
    }
}

/* ---- 64-bit Monitor Status TLV stream parser ---- */

static bool parse_mon_status_buf(wcn_dp_ctx_t *dp, wcn_dp_ppdu_info_t *pi,
                                 const uint8_t *buf, uint32_t buf_len)
{
    uint32_t off = 0;

    while (off + 8U <= buf_len) {
        uint16_t tlv_len = 0;
        uint16_t tag = decode_tlv64_hdr(buf + off, &tlv_len, NULL);
        const uint8_t *val = buf + off + 8U;
        uint32_t avail = buf_len - (off + 8U);

        /* Critical hardware rule: HAL_RX_PPDU_END wraps nested PHY TLVs; step by 4B! */
        if (tag == HAL_RX_PPDU_END) {
            tlv_len = 4U;
        }

        if (tag == HAL_RX_PPDU_END_STATUS_DONE) {
            return true; /* PPDU_DONE! */
        }
        if (tag == HAL_DUMMY) {
            return false; /* End of this status buffer; PPDU continues in next buffer */
        }

        if (tlv_len <= avail) {
            switch (tag) {
            case HAL_RX_PPDU_START:
                if (tlv_len >= 16U) {
                    uint32_t info0 = rd32(val + 0);
                    uint32_t info1 = rd32(val + 4);
                    pi->ppdu_id  = (uint16_t)(info0 & 0xFFFFU);
                    pi->chan_num = (uint16_t)(info1 & 0xFFFFU);
                    pi->freq_mhz = (uint16_t)((info1 >> 16) & 0xFFFFU);
                    pi->tsft     = (uint64_t)rd32(val + 8) | ((uint64_t)rd32(val + 12) << 32);
                }
                break;

            case HAL_PHYRX_RSSI_LEGACY:
                if (tlv_len >= 0xA8U) {
                    uint32_t info0 = rd32(val + 0);
                    uint32_t info2 = rd32(val + 0xA4U);
                    uint8_t raw_rssi = (uint8_t)(info2 & 0xFFU);
                    pi->bw = (uint8_t)((info0 >> 5) & 0x7U);
                    if (dp->db2dbm_supported) {
                        pi->rssi_dbm = (int8_t)raw_rssi;
                    } else {
                        int32_t dbm = (int32_t)(int8_t)raw_rssi - 96;
                        if (dbm < -127) dbm = -127;
                        if (dbm > 0)    dbm = 0;
                        pi->rssi_dbm = (int8_t)dbm;
                    }
                    pi->rssi_valid = true;
                }
                break;

            case HAL_RXPCU_PPDU_END_INFO:
                if (tlv_len >= 8U) {
                    uint64_t ts = (uint64_t)rd32(val + 0) | ((uint64_t)rd32(val + 4) << 32);
                    if (ts != 0)
                        pi->tsft = ts;
                }
                break;

            case HAL_RX_PPDU_END_USER_STATS:
                if (tlv_len >= 16U) {
                    uint32_t info1 = rd32(val + 12);
                    pi->pkt_type = (uint8_t)((info1 >> 21) & 0xFU);
                }
                break;

            case HAL_RX_PPDU_START_USER_INFO:
                if (tlv_len >= 12U) {
                    uint32_t info0 = rd32(val + 0);
                    uint32_t info1 = rd32(val + 4);
                    uint32_t info2 = rd32(val + 8);
                    pi->pkt_type = (uint8_t)((info0 >> 24) & 0xFU);
                    pi->stbc     = ((info0 >> 28) & 1U) != 0;
                    pi->mcs      = (uint8_t)(info1 & 0xFU);
                    pi->gi       = (uint8_t)((info1 >> 4) & 0x3U);
                    pi->bw       = (uint8_t)((info1 >> 16) & 0x7U);
                    pi->nss      = (uint8_t)(((info2 >> 8) & 0x7U) + 1U);
                    pi->ldpc     = ((info2 >> 15) & 1U) != 0;
                }
                break;

            case HAL_PHYRX_L_SIG_B:
                if (tlv_len >= 4U) {
                    pi->pkt_type     = WCN_PKT_TYPE_11B;
                    pi->rate_500kbps = cck_code_to_500kbps((uint8_t)(rd32(val) & 0xFU));
                }
                break;

            case HAL_PHYRX_L_SIG_A:
                if (tlv_len >= 4U) {
                    pi->pkt_type     = WCN_PKT_TYPE_11A;
                    pi->rate_500kbps = ofdm_code_to_500kbps((uint8_t)(rd32(val) & 0xFU));
                }
                break;

            case HAL_PHYRX_HT_SIG:
                if (tlv_len >= 8U) {
                    uint32_t i0 = rd32(val + 0);
                    uint32_t i1 = rd32(val + 4);
                    pi->pkt_type = WCN_PKT_TYPE_11N;
                    pi->mcs      = (uint8_t)(i0 & 0x7FU);
                    pi->nss      = (uint8_t)((pi->mcs >> 3) + 1U);
                    pi->bw       = (uint8_t)((i0 >> 7) & 1U);
                    pi->stbc     = ((i1 >> 4) & 0x3U) != 0;
                    pi->ldpc     = ((i1 >> 6) & 1U) != 0;
                    pi->gi       = (uint8_t)((i1 >> 7) & 1U);
                }
                break;

            case HAL_PHYRX_VHT_SIG_A:
                if (tlv_len >= 8U) {
                    uint32_t i0 = rd32(val + 0);
                    uint32_t i1 = rd32(val + 4);
                    pi->pkt_type = WCN_PKT_TYPE_11AC;
                    pi->bw       = (uint8_t)(i0 & 0x3U);
                    pi->stbc     = ((i0 >> 3) & 1U) != 0;
                    pi->nss      = (uint8_t)(((i0 >> 10) & 0x7U) + 1U);
                    pi->gi       = (uint8_t)(i1 & 1U);
                    pi->ldpc     = ((i1 >> 2) & 1U) != 0;
                    pi->mcs      = (uint8_t)((i1 >> 4) & 0xFU);
                }
                break;

            case HAL_PHYRX_HE_SIG_A_SU:
                if (tlv_len >= 8U) {
                    uint32_t i0 = rd32(val + 0);
                    uint32_t i1 = rd32(val + 4);
                    pi->pkt_type = WCN_PKT_TYPE_11AX;
                    pi->mcs      = (uint8_t)((i0 >> 3) & 0xFU);
                    pi->bw       = (uint8_t)((i0 >> 19) & 0x3U);
                    pi->gi       = (uint8_t)((i0 >> 21) & 0x3U);
                    pi->nss      = (uint8_t)(((i0 >> 23) & 0x7U) + 1U);
                    pi->ldpc     = ((i1 >> 7) & 1U) != 0;
                    pi->stbc     = ((i1 >> 9) & 1U) != 0;
                }
                break;

            case HAL_PHYRX_HE_SIG_A_MU_DL:
                if (tlv_len >= 8U) {
                    uint32_t i0 = rd32(val + 0);
                    pi->pkt_type = WCN_PKT_TYPE_11AX;
                    pi->bw       = (uint8_t)((i0 >> 15) & 0x7U);
                    pi->gi       = (uint8_t)((i0 >> 23) & 0x3U);
                }
                break;

            case HAL_PHYRX_GENERIC_U_SIG:
                if (tlv_len >= 4U) {
                    uint32_t i0 = rd32(val + 0);
                    pi->pkt_type = WCN_PKT_TYPE_11BE;
                    pi->bw       = (uint8_t)((i0 >> 3) & 0x7U);
                }
                break;

            default:
                break;
            }
        }

        /* Advance to next 8-byte aligned 64-bit TLV */
        {
            uint32_t step = (8U + (uint32_t)tlv_len + 7U) & ~7U;
            if (step == 0 || off + step > buf_len)
                break;
            off += step;
        }
    }

    return false;
}

/* ---- HAL_RXDMA_DST MPDU popper + reassembly ---- */

static bool ppdu_id_is_ahead(uint16_t dest_id, uint16_t status_id)
{
    int32_t diff = (int32_t)dest_id - (int32_t)status_id;
    return (diff > 0 && diff < (int32_t)DP_NOT_PPDU_ID_WRAP_AROUND) ||
           (diff < -(int32_t)DP_NOT_PPDU_ID_WRAP_AROUND);
}

static uint32_t process_rxdma_dest_ring(wcn_dp_ctx_t *dp, uint8_t mac_id,
                                        wcn_dp_ppdu_info_t *pi,
                                        wcn_dp_frame_cb_t cb, void *cb_ctx)
{
    wcn_dp_srng_t *dst = &dp->rxdma_err_dst_ring;
    uint32_t delivered = 0;
    uint32_t used_bufs[128];
    uint32_t used_cnt = 0;

    if (!dst->initialized)
        return 0;

    dp_srng_access_begin(dst);

    for (;;) {
        uint32_t *raw = dp_srng_dst_peek(dst);
        hal_reo_entrance_ring_t ent;
        uint64_t link_pa;
        uint32_t link_cookie;
        uint8_t  link_rbm;
        uint32_t push_reason, err_code;
        bool     drop_mpdu = false;
        uint32_t msdu_buf_ids[16];
        uint32_t msdu_frag_lens[16];
        uint32_t msdu_cnt_collected = 0;
        uint32_t total_frag_len = 0;
        bool     is_frag = false;
        uint16_t first_ppdu_id = pi->ppdu_id;
        bool     stop_before_advance = false;
        uint32_t link_hops = 0;

        if (!raw)
            break;

        memcpy(&ent, raw, sizeof(ent));
        buf_addr_get(&ent.buf_addr_info, &link_pa, &link_cookie, &link_rbm);
        push_reason = ent.info1 & 0x3U;
        err_code    = (ent.info1 >> 2) & 0x1FU;
        /* FLUSH_REQUEST(13) / MPDU_LEN(1) / OVERFLOW(0) -> drop payload but still reclaim descs */
        if (push_reason == 0 && (err_code == 0 || err_code == 1 || err_code == 13))
            drop_mpdu = true;

        /* Walk link_desc chain: first peek first MSDU to check PPDU ID synchronization! */
        {
            uint64_t cur_pa     = link_pa;
            uint32_t cur_cookie = link_cookie;
            bool     checked_ppdu = false;

            while (cur_pa != 0 && link_hops < 32U) {
                uint64_t off_in_bank;
                const hal_rx_msdu_link_t *ld;
                uint64_t next_pa = 0;
                uint32_t next_cookie = 0;
                uint8_t  next_rbm = 0;

                if (cur_pa < dp->link_desc_bank.phys ||
                    cur_pa + sizeof(hal_rx_msdu_link_t) >
                    dp->link_desc_bank.phys + dp->link_desc_bank.size) {
                    fprintf(stderr, "[%5llu ms] WARN: link_desc PA 0x%llx outside bank\n",
                            wcn_elapsed_ms(dp->mhi), cur_pa);
                    drop_mpdu = true;
                    break;
                }

                off_in_bank = cur_pa - dp->link_desc_bank.phys;
                MemoryBarrier();
                ld = (const hal_rx_msdu_link_t *)((const uint8_t *)dp->link_desc_bank.va + off_in_bank);
                buf_addr_get(&ld->buf_addr_info, &next_pa, &next_cookie, &next_rbm);

                for (uint32_t i = 0; i < 6U; i++) {
                    uint64_t m_pa = 0;
                    uint32_t m_cookie = 0;
                    uint8_t  m_rbm = 0;
                    uint32_t buf_idx = 0;
                    uint32_t m_info = ld->msdu_link[i].rx_msdu_info;
                    bool     cont   = ((m_info >> 2) & 1U) != 0;
                    uint32_t m_len  = (m_info >> 3) & 0x3FFFU;

                    buf_addr_get(&ld->msdu_link[i].buf_addr_info, &m_pa, &m_cookie, &m_rbm);
                    if (m_pa == 0)
                        break;

                    if (!rx_cookie_to_idx(m_cookie, &buf_idx)) {
                        drop_mpdu = true;
                        continue;
                    }

                    if (!checked_ppdu) {
                        const uint8_t *bva = rx_buf_get_va(dp, buf_idx);
                        const hal_rx_desc_wcn7850_t *rxd = (const hal_rx_desc_wcn7850_t *)bva;
                        uint16_t mpdu_tag;
                        MemoryBarrier();
                        mpdu_tag = (uint16_t)((rxd->mpdu_start_tag >> 1) & 0x1FFU);
                        if (mpdu_tag == HAL_RX_MPDU_START) {
                            first_ppdu_id = rxd->mpdu_start.phy_ppdu_id;
                            if (first_ppdu_id != pi->ppdu_id &&
                                ppdu_id_is_ahead(first_ppdu_id, pi->ppdu_id)) {
                                /* Dest ring is ahead of status ring: pause without consuming! */
                                dp->dest_stuck_cnt++;
                                dp->stats.dest_not_reaped++;
                                if (dp->dest_stuck_cnt <= MON_DEST_RING_STUCK_MAX_CNT) {
                                    stop_before_advance = true;
                                    break;
                                }
                                /* Resync if stuck > 16 PPDUs (exact ath12k rule) */
                                dp->stats.dest_stuck_resyncs++;
                                pi->ppdu_id = first_ppdu_id;
                                dp->dest_stuck_cnt = 0;
                            }
                        } else {
                            dp->stats.dest_bad_tag++;
                            drop_mpdu = true;
                        }
                        checked_ppdu = true;
                    }

                    /* Record MSDU buffer for reassembly & replenishment */
                    {
                        uint32_t flen;
                        if (cont) {
                            flen = (WCN_DP_RX_BUF_SIZE - (uint32_t)sizeof(hal_rx_desc_wcn7850_t)) & ~127U; /* 1536 */
                            total_frag_len += flen;
                            is_frag = true;
                        } else {
                            flen = (is_frag && m_len >= total_frag_len)
                                   ? (m_len - total_frag_len) : m_len;
                            total_frag_len = 0;
                            is_frag = false;
                        }

                        if (msdu_cnt_collected < 16U) {
                            msdu_buf_ids[msdu_cnt_collected]   = buf_idx;
                            msdu_frag_lens[msdu_cnt_collected] = flen;
                            msdu_cnt_collected++;
                        }
                        if (used_cnt < 128U) {
                            used_bufs[used_cnt++] = buf_idx;
                        } else {
                            replenish_rx_buf_list(dp, used_bufs, used_cnt);
                            used_cnt = 0;
                            used_bufs[used_cnt++] = buf_idx;
                        }
                    }
                }

                if (stop_before_advance)
                    break;

                /* Return this hal_rx_msdu_link immediately to WBM idle pool */
                return_link_desc_to_wbm(dp, cur_pa, cur_cookie);
                cur_pa     = next_pa;
                cur_cookie = next_cookie;
                link_hops++;
            }
        }

        if (stop_before_advance)
            break;

        /* Advance DST ring TP past this consumed entry */
        (void)dp_srng_dst_get_next_entry(dst);
        dp->stats.dest_entries_popped++;
        dp->dest_stuck_cnt = 0;

        /* Assemble and deliver 802.11 MPDU */
        if (!drop_mpdu && msdu_cnt_collected > 0) {
            const hal_rx_desc_wcn7850_t *tail_rxd =
                (const hal_rx_desc_wcn7850_t *)rx_buf_get_va(dp, msdu_buf_ids[msdu_cnt_collected - 1U]);
            uint32_t l3_pad = ((uint32_t)tail_rxd->msdu_end.info5 >> 10) & 0x3U;
            uint8_t  decap  = (uint8_t)((tail_rxd->msdu_end.info11 >> 8) & 0x3U);
            bool     fcs_err = ((tail_rxd->msdu_end.info13 >> 31) & 1U) != 0;
            uint32_t payload_off = (uint32_t)sizeof(hal_rx_desc_wcn7850_t) + l3_pad;
            uint32_t out_len = 0;

            if (fcs_err)
                dp->stats.dest_fcs_err++;

            /* Populate fallback metadata from msdu_end if status TLV didn't supply it */
            if (!pi->rssi_valid) {
                uint8_t urssi = (uint8_t)(tail_rxd->msdu_end.info12 & 0xFFU);
                if (urssi != 0 && urssi != 0x80U) {
                    pi->rssi_dbm   = dp->db2dbm_supported ? (int8_t)urssi : (int8_t)((int32_t)(int8_t)urssi - 96);
                    pi->rssi_valid = true;
                }
            }
            if (pi->freq_mhz == 0 && dp->tuned_freq_mhz != 0)
                pi->freq_mhz = (uint16_t)dp->tuned_freq_mhz;
            if (pi->tsft == 0) {
                pi->tsft = (uint64_t)tail_rxd->msdu_end.ppdu_start_ts_lo |
                           ((uint64_t)tail_rxd->msdu_end.ppdu_start_ts_hi << 32);
            }

            if (decap == DP_RX_DECAP_TYPE_RAW || decap == DP_RX_DECAP_TYPE_NATIVE_WIFI) {
                for (uint32_t k = 0; k < msdu_cnt_collected; k++) {
                    const uint8_t *bva = rx_buf_get_va(dp, msdu_buf_ids[k]);
                    uint32_t flen = msdu_frag_lens[k];
                    if (payload_off + flen > WCN_DP_RX_BUF_SIZE)
                        flen = (WCN_DP_RX_BUF_SIZE > payload_off) ? (WCN_DP_RX_BUF_SIZE - payload_off) : 0U;
                    if (out_len + flen > sizeof(dp->mpdu_scratch))
                        flen = (uint32_t)sizeof(dp->mpdu_scratch) - out_len;
                    if (flen > 0) {
                        memcpy(dp->mpdu_scratch + out_len, bva + payload_off, flen);
                        out_len += flen;
                    }
                }
            }

            if (out_len >= 10U && cb) {
                wcn_dp_rx_frame_t f;
                f.mpdu         = dp->mpdu_scratch;
                f.mpdu_len     = out_len;
                f.fcs_err      = fcs_err;
                f.has_fcs      = false; /* RAW msdu_length excludes 4B FCS on WCN7850 */
                f.decap_format = decap;
                f.mac_id       = mac_id;
                f.ppdu         = pi;
                cb(cb_ctx, &f);
                dp->stats.dest_mpdus_delivered++;
                delivered++;
            } else {
                dp->stats.dest_mpdus_dropped++;
            }
        } else {
            dp->stats.dest_mpdus_dropped++;
        }

        if (first_ppdu_id != pi->ppdu_id)
            break;
    }

    dp_srng_access_end(dp, dst);

    if (used_cnt > 0)
        replenish_rx_buf_list(dp, used_bufs, used_cnt);

    return delivered;
}

/* ---- Monitor Status SRC ring reaper (exact ath12k_wifi7_dp_rx_reap_mon_status_ring) ---- */

static bool mon_status_next_is_done(wcn_dp_ctx_t *dp, wcn_dp_srng_t *s, uint8_t mac_id)
{
    uint32_t *next_raw = dp_srng_src_next_peek(s);
    uint64_t pa = 0;
    uint32_t cookie = 0;
    uint32_t buf_id;
    const uint8_t *bva;

    if (!next_raw)
        return false;

    buf_addr_get((const hal_buf_addr_t *)next_raw, &pa, &cookie, NULL);
    if (pa == 0)
        return false;
    buf_id = cookie & 0x3FFFFU;
    if (buf_id >= WCN_DP_MON_STATUS_ENTRIES)
        return false;

    bva = (const uint8_t *)dp->mon_status_pool[mac_id].va +
          (size_t)buf_id * WCN_DP_MON_STATUS_STRIDE;
    MemoryBarrier();
    return (decode_tlv64_hdr(bva, NULL, NULL) == HAL_RX_STATUS_BUFFER_DONE);
}

static uint32_t service_mon_status_ring(wcn_dp_ctx_t *dp, uint8_t mac_id,
                                        wcn_dp_frame_cb_t cb, void *cb_ctx)
{
    wcn_dp_srng_t *s = &dp->rx_mon_status_ring[mac_id];
    uint32_t delivered = 0;
    uint32_t budget = 64U;
    bool touched = false;
    uint8_t local_copy[WCN_DP_MON_STATUS_BUF_SIZE];

    if (!s->initialized)
        return 0;

    dp_srng_access_begin(s);

    while (budget-- > 0) {
        uint32_t *raw = dp_srng_src_peek(s);
        uint64_t pa = 0;
        uint32_t cookie = 0;
        uint32_t buf_id = 0;
        bool has_valid_status = false;

        if (!raw)
            break;

        buf_addr_get((const hal_buf_addr_t *)raw, &pa, &cookie, NULL);
        if (pa != 0) {
            uint8_t *bva;
            uint16_t tag;

            buf_id = cookie & 0x3FFFFU;
            if (buf_id >= WCN_DP_MON_STATUS_ENTRIES) {
                /* Corrupt slot; skip safely */
                (void)dp_srng_src_get_next_entry(s);
                touched = true;
                continue;
            }
            bva = (uint8_t *)dp->mon_status_pool[mac_id].va +
                  (size_t)buf_id * WCN_DP_MON_STATUS_STRIDE;
            MemoryBarrier();
            tag = decode_tlv64_hdr(bva, NULL, NULL);

            if (tag != HAL_RX_STATUS_BUFFER_DONE) {
                dp->stats.status_no_dma[mac_id]++;
                /* If HP+1 is not done either, stop and retry on next poll */
                if (!mon_status_next_is_done(dp, s, mac_id))
                    break;
                /* Otherwise discard this incomplete buffer and refill same buf_id */
                memset(bva, 0, 16U);
            } else {
                memcpy(local_copy, bva, WCN_DP_MON_STATUS_BUF_SIZE);
                /* Clear buffer header so stale DONE tag cannot trigger next time */
                memset(bva, 0, 16U);
                has_valid_status = true;
                dp->stats.status_bufs_reaped[mac_id]++;
            }

            /* Re-post this same buf_id immediately back to the slot */
            MemoryBarrier();
            {
                uint64_t rep_pa = dp->mon_status_pool[mac_id].phys +
                                  (uint64_t)buf_id * WCN_DP_MON_STATUS_STRIDE;
                uint32_t rep_ck = ((uint32_t)mac_id << 18) | (buf_id & 0x3FFFFU);
                buf_addr_set((hal_buf_addr_t *)raw, rep_pa, rep_ck, HAL_RX_BUF_RBM_SW1_BM);
                (void)dp_srng_src_get_next_entry(s);
                touched = true;
            }
        } else {
            /* Initial empty slot (slot N-1): populate with our 1 spare buffer */
            if (dp->mon_status_spare_avail[mac_id]) {
                uint32_t sp_id = dp->mon_status_spare_id[mac_id];
                uint8_t *bva = (uint8_t *)dp->mon_status_pool[mac_id].va +
                               (size_t)sp_id * WCN_DP_MON_STATUS_STRIDE;
                uint64_t rep_pa = dp->mon_status_pool[mac_id].phys +
                                  (uint64_t)sp_id * WCN_DP_MON_STATUS_STRIDE;
                uint32_t rep_ck = ((uint32_t)mac_id << 18) | (sp_id & 0x3FFFFU);
                memset(bva, 0, 16U);
                MemoryBarrier();
                buf_addr_set((hal_buf_addr_t *)raw, rep_pa, rep_ck, HAL_RX_BUF_RBM_SW1_BM);
                dp->mon_status_spare_avail[mac_id] = false;
            }
            (void)dp_srng_src_get_next_entry(s);
            touched = true;
        }

        if (has_valid_status) {
            wcn_dp_ppdu_info_t *pi = &dp->ppdu_info[mac_id];
            bool ppdu_done;

            if (!pi->ppdu_continuation)
                memset(pi, 0, sizeof(*pi));

            ppdu_done = parse_mon_status_buf(dp, pi, local_copy, WCN_DP_MON_STATUS_BUF_SIZE);
            if (ppdu_done) {
                pi->ppdu_continuation = false;
                dp->stats.status_ppdu_done[mac_id]++;
                delivered += process_rxdma_dest_ring(dp, mac_id, pi, cb, cb_ctx);
            } else {
                pi->ppdu_continuation = true;
            }
        }
    }

    if (touched)
        dp_srng_access_end(dp, s);

    return delivered;
}

/* ---- Defensive drain of WBM2SW3 / REO rings so hardware never stalls ---- */

static void drain_defensive_umac_rings(wcn_dp_ctx_t *dp)
{
    uint32_t used_bufs[64];
    uint32_t used_cnt = 0;

    /* 1. Drain WBM2SW3 (RX error/release ring) and recycle any RX buffer cookies */
    if (dp->wbm2sw3_rx_rel_ring.initialized) {
        wcn_dp_srng_t *s = &dp->wbm2sw3_rx_rel_ring;
        bool moved = false;
        dp_srng_access_begin(s);
        for (uint32_t n = 0; n < 64U; n++) {
            uint32_t *raw = dp_srng_dst_get_next_entry(s);
            hal_wbm_release_ring_t rel;
            uint32_t cookie = 0, buf_idx = 0;
            if (!raw)
                break;
            memcpy(&rel, raw, sizeof(rel));
            buf_addr_get(&rel.buf_addr_info, NULL, &cookie, NULL);
            if (rx_cookie_to_idx(cookie, &buf_idx) && used_cnt < 64U)
                used_bufs[used_cnt++] = buf_idx;
            dp->stats.wbm2sw3_drained++;
            moved = true;
        }
        if (moved)
            dp_srng_access_end(dp, s);
    }

    /* 2. Drain REO_EXCEPTION (REO2SW0) if anything ever arrives */
    if (dp->reo_exc_ring.initialized) {
        wcn_dp_srng_t *s = &dp->reo_exc_ring;
        bool moved = false;
        dp_srng_access_begin(s);
        for (uint32_t n = 0; n < 32U; n++) {
            if (!dp_srng_dst_get_next_entry(s))
                break;
            dp->stats.reo_exc_drained++;
            moved = true;
        }
        if (moved)
            dp_srng_access_end(dp, s);
    }

    /* 3. Drain REO_DST[0..7] if any FP packet enters REO */
    for (uint32_t i = 0; i < WCN_DP_REO_DST_COUNT; i++) {
        wcn_dp_srng_t *s = &dp->reo_dst_ring[i];
        bool moved = false;
        if (!s->initialized)
            continue;
        dp_srng_access_begin(s);
        for (uint32_t n = 0; n < 32U; n++) {
            if (!dp_srng_dst_get_next_entry(s))
                break;
            dp->stats.reo_dst_drained++;
            moved = true;
        }
        if (moved)
            dp_srng_access_end(dp, s);
    }

    if (used_cnt > 0)
        replenish_rx_buf_list(dp, used_bufs, used_cnt);
}

uint32_t wcn_dp_poll(wcn_dp_ctx_t *dp, wcn_dp_frame_cb_t cb, void *cb_ctx)
{
    uint32_t delivered = 0;

    if (!dp || !dp->htt_rings_ready)
        return 0;

    for (uint8_t m = 0; m < WCN_DP_NUM_LMACS; m++)
        delivered += service_mon_status_ring(dp, m, cb, cb_ctx);

    drain_defensive_umac_rings(dp);
    return delivered;
}

/* ---- Cleanup (call ONLY AFTER wcn_mhi_power_down!) ---- */

static void free_srng(wcn_dp_ctx_t *dp, wcn_dp_srng_t *s)
{
    if (s && s->ring_dma.va)
        wcn_dma_free(dp->mhi, &s->ring_dma);
    if (s)
        s->initialized = false;
}

void wcn_dp_free(wcn_dp_ctx_t *dp)
{
    if (!dp || !dp->mhi)
        return;

    for (uint32_t i = 0; i < WCN_DP_NUM_LMACS; i++) {
        free_srng(dp, &dp->rx_mon_status_ring[i]);
        free_srng(dp, &dp->rx_mac_buf_ring[i]);
        wcn_dma_free(dp->mhi, &dp->mon_status_pool[i]);
    }
    free_srng(dp, &dp->rxdma_err_dst_ring);
    free_srng(dp, &dp->rx_refill_buf_ring);

    for (uint32_t i = 0; i < WCN_DP_REO_DST_COUNT; i++)
        free_srng(dp, &dp->reo_dst_ring[i]);
    free_srng(dp, &dp->reo_exc_ring);
    free_srng(dp, &dp->wbm2sw3_rx_rel_ring);
    free_srng(dp, &dp->wbm_desc_rel_ring);
    free_srng(dp, &dp->wbm_idle_ring);
    free_srng(dp, &dp->tx_comp_ring);
    free_srng(dp, &dp->tcl_data_ring);

    wcn_dma_free(dp->mhi, &dp->link_desc_bank);
    for (uint32_t i = 0; i < WCN_DP_RX_BUF_CHUNKS; i++)
        wcn_dma_free(dp->mhi, &dp->rx_pool[i]);
    wcn_dma_free(dp->mhi, &dp->spt_dma);
    wcn_dma_free(dp->mhi, &dp->wrp_dma);
    wcn_dma_free(dp->mhi, &dp->tx_spt);
    wcn_dma_free(dp->mhi, &dp->tx_pool);

    dp->allocated       = false;
    dp->htt_rings_ready = false;
}
