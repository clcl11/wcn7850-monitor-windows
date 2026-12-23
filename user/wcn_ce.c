/* wcn_ce.c - User-mode WCN7850 HAL SRNG + Copy Engine (CE0..CE8) implementation */

#include "wcn_ce.h"
#include <stdio.h>
#include <string.h>
#include <intrin.h>

/* ---- WCN7850 HAL / CE register constants (verified against qwz & ath12k) ---- */

#define HAL_SHADOW_BASE_ADDR                0x000008FCUL
#define HAL_SHADOW_REG(idx)                 (HAL_SHADOW_BASE_ADDR + 4U * (idx))

#define HAL_SEQ_WCSS_UMAC_WBM_REG           0x00A34000UL
#define HAL_SEQ_WCSS_UMAC_REO_REG           0x00A38000UL
#define HAL_SEQ_WCSS_UMAC_TCL_REG           0x00A44000UL
#define HAL_SEQ_WCSS_UMAC_CE0_SRC_REG       0x01B80000UL
#define HAL_SEQ_WCSS_UMAC_CE0_DST_REG       0x01B81000UL
#define HAL_CE_REG_STRIDE                   0x00002000UL

#define HAL_CE_SRC_RING_BASE_LSB            0x00000000UL
#define HAL_CE_DST_RING_BASE_LSB            0x00000000UL
#define HAL_CE_DST_STATUS_RING_BASE_LSB     0x00000058UL
#define HAL_CE_DST_RING_CTRL                0x000000B0UL
#define HAL_CE_DST_RING_HP                  0x00000400UL
#define HAL_CE_DST_STATUS_RING_HP           0x00000408UL
#define HAL_OFFSET_HP_TO_TP                 0x00000004UL

/* SRC ring R0 relative offsets (WCN7850: HAL_TCL1_RING_* - 0x900) */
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

/* DST ring R0 relative offsets (WCN7850: HAL_REO1_RING_* - 0x4e4) */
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

/* SRNG MISC & MSI bits */
#define SRNG_MISC_MSI_LOOPCNT_DISABLE       (1UL << 1)
#define SRNG_MISC_SRNG_ENABLE               (1UL << 6)
#define SRNG_MSI1_BASE_MSB_ENABLE           (1UL << 8)

/* HAL SRNG Ring IDs for CE */
#define HAL_SRNG_RING_ID_CE0_SRC            64U
#define HAL_SRNG_RING_ID_CE0_DST            81U
#define HAL_SRNG_RING_ID_CE0_DST_STATUS     100U

/* HTC Service IDs used in svc_to_ce_map */
#define HTC_SVC_ID_RSVD_CTRL                0x0001U
#define HTC_SVC_ID_WMI_CONTROL              0x0100U
#define HTC_SVC_ID_WMI_DATA_BE              0x0101U
#define HTC_SVC_ID_WMI_DATA_BK              0x0102U
#define HTC_SVC_ID_WMI_DATA_VI              0x0103U
#define HTC_SVC_ID_WMI_DATA_VO              0x0104U
#define HTC_SVC_ID_HTT_DATA_MSG             0x0300U

/* CE descriptor layouts (exact match to qwzreg.h / ath12k) */
#pragma pack(push, 1)
typedef struct _hal_ce_src_desc {
    uint32_t buffer_addr_low;
    uint32_t buffer_addr_info; /* [7:0] hi, [9] swap, [11] gather, [31:16] len */
    uint32_t meta_info;        /* [15:0] transfer_id */
    uint32_t flags;
} hal_ce_src_desc_t;

typedef struct _hal_ce_dst_desc {
    uint32_t buffer_addr_low;
    uint32_t buffer_addr_info; /* [7:0] hi */
} hal_ce_dst_desc_t;

typedef struct _hal_ce_dst_status_desc {
    uint32_t flags;            /* [31:16] len */
    uint32_t toeplitz_hash0;
    uint32_t toeplitz_hash1;
    uint32_t meta_info;
} hal_ce_dst_status_desc_t;
#pragma pack(pop)

C_ASSERT(sizeof(hal_ce_src_desc_t) == 16);
C_ASSERT(sizeof(hal_ce_dst_desc_t) == 8);
C_ASSERT(sizeof(hal_ce_dst_status_desc_t) == 16);

/* ---- WCN7850 static CE configuration tables ---- */

static const wcn_qmi_ce_tgt_cfg_t g_wcn7850_tgt_ce_cfg[WCN_CE_COUNT] = {
    /* CE0: host->target HTC control & raw */
    { 0, WCN_PIPEDIR_OUT,        32,  2048, 0 },
    /* CE1: target->host HTT + HTC control */
    { 1, WCN_PIPEDIR_IN,         32,  2048, 0 },
    /* CE2: target->host WMI */
    { 2, WCN_PIPEDIR_IN,         32,  2048, 0 },
    /* CE3: host->target WMI */
    { 3, WCN_PIPEDIR_OUT,        32,  2048, 0 },
    /* CE4: host->target HTT */
    { 4, WCN_PIPEDIR_OUT,       256,   256, WCN_CE_ATTR_DIS_INTR },
    /* CE5: target->host Pktlog */
    { 5, WCN_PIPEDIR_IN,         32,  2048, 0 },
    /* CE6: target autonomous hif_memcpy */
    { 6, WCN_PIPEDIR_INOUT,      32, 16384, 0 },
    /* CE7: host-only */
    { 7, WCN_PIPEDIR_INOUT_H2H,   0,     0, WCN_CE_ATTR_DIS_INTR },
    /* CE8: target autonomous IPA */
    { 8, WCN_PIPEDIR_INOUT,      32, 16384, 0 },
};

static const wcn_qmi_ce_svc_cfg_t g_wcn7850_svc_to_ce_map[WCN_CE_SVC_MAP_COUNT] = {
    { HTC_SVC_ID_WMI_DATA_VO,  WCN_PIPEDIR_OUT, 3 },
    { HTC_SVC_ID_WMI_DATA_VO,  WCN_PIPEDIR_IN,  2 },
    { HTC_SVC_ID_WMI_DATA_BK,  WCN_PIPEDIR_OUT, 3 },
    { HTC_SVC_ID_WMI_DATA_BK,  WCN_PIPEDIR_IN,  2 },
    { HTC_SVC_ID_WMI_DATA_BE,  WCN_PIPEDIR_OUT, 3 },
    { HTC_SVC_ID_WMI_DATA_BE,  WCN_PIPEDIR_IN,  2 },
    { HTC_SVC_ID_WMI_DATA_VI,  WCN_PIPEDIR_OUT, 3 },
    { HTC_SVC_ID_WMI_DATA_VI,  WCN_PIPEDIR_IN,  2 },
    { HTC_SVC_ID_WMI_CONTROL,  WCN_PIPEDIR_OUT, 3 },
    { HTC_SVC_ID_WMI_CONTROL,  WCN_PIPEDIR_IN,  2 },
    { HTC_SVC_ID_RSVD_CTRL,    WCN_PIPEDIR_OUT, 0 },
    { HTC_SVC_ID_RSVD_CTRL,    WCN_PIPEDIR_IN,  2 },
    { HTC_SVC_ID_HTT_DATA_MSG, WCN_PIPEDIR_OUT, 4 },
    { HTC_SVC_ID_HTT_DATA_MSG, WCN_PIPEDIR_IN,  1 },
};

typedef struct _host_ce_attr {
    uint32_t flags;
    uint32_t src_nentries;
    uint32_t buf_sz;
    uint32_t dst_nentries;
} host_ce_attr_t;

static const host_ce_attr_t g_wcn7850_host_ce_cfg[WCN_CE_COUNT] = {
    { 0,                    16,   2048,   0 }, /* CE0: HTC ctrl TX */
    { 0,                     0,   2048, 512 }, /* CE1: HTT + HTC RX */
    { 0,                     0,   2048,  64 }, /* CE2: WMI + HTC RX */
    { 0,                    32,   2048,   0 }, /* CE3: WMI TX */
    { WCN_CE_ATTR_DIS_INTR, 2048,  256,   0 }, /* CE4: HTT TX (no IRQ) */
    { WCN_CE_ATTR_DIS_INTR,  0,      0,   0 }, /* CE5: unused */
    { WCN_CE_ATTR_DIS_INTR,  0,      0,   0 }, /* CE6: target-owned */
    { WCN_CE_ATTR_DIS_INTR,  0,   2048,   0 }, /* CE7: unused */
    { WCN_CE_ATTR_DIS_INTR,  0,      0,   0 }, /* CE8: target-owned */
};

/* ---- Public table helpers ---- */

const wcn_qmi_ce_tgt_cfg_t *wcn_ce_get_wcn7850_tgt_cfg(uint32_t *out_count)
{
    if (out_count)
        *out_count = WCN_CE_COUNT;
    return g_wcn7850_tgt_ce_cfg;
}

const wcn_qmi_ce_svc_cfg_t *wcn_ce_get_wcn7850_svc_map(uint32_t *out_count)
{
    if (out_count)
        *out_count = WCN_CE_SVC_MAP_COUNT;
    return g_wcn7850_svc_to_ce_map;
}

bool wcn_ce_map_service_to_pipe(uint16_t service_id, uint8_t *ul_pipe, uint8_t *dl_pipe)
{
    bool ul_ok = false, dl_ok = false;

    for (uint32_t i = 0; i < WCN_CE_SVC_MAP_COUNT; i++) {
        if (g_wcn7850_svc_to_ce_map[i].service_id != service_id)
            continue;
        if (g_wcn7850_svc_to_ce_map[i].pipe_dir == WCN_PIPEDIR_OUT) {
            *ul_pipe = (uint8_t)g_wcn7850_svc_to_ce_map[i].pipe_num;
            ul_ok = true;
        } else if (g_wcn7850_svc_to_ce_map[i].pipe_dir == WCN_PIPEDIR_IN) {
            *dl_pipe = (uint8_t)g_wcn7850_svc_to_ce_map[i].pipe_num;
            dl_ok = true;
        } else if (g_wcn7850_svc_to_ce_map[i].pipe_dir == WCN_PIPEDIR_INOUT) {
            *ul_pipe = (uint8_t)g_wcn7850_svc_to_ce_map[i].pipe_num;
            *dl_pipe = (uint8_t)g_wcn7850_svc_to_ce_map[i].pipe_num;
            ul_ok = dl_ok = true;
        }
    }
    return ul_ok && dl_ok;
}

/* ---- Shadow register v3 builder (exact match to qwz_ce_get_shadow_config) ---- */

static uint32_t add_shadow_reg(wcn_ce_ctx_t *ce, uint32_t target_reg)
{
    uint32_t idx = ce->shadow_reg_v3_len;
    if (idx >= WCN_HAL_SHADOW_MAX_REGS)
        return 0;
    ce->shadow_reg_v3[idx] = target_reg;
    ce->shadow_reg_v3_len++;
    return HAL_SHADOW_REG(idx);
}

static void build_wcn7850_shadow_config(wcn_ce_ctx_t *ce)
{
    ce->shadow_reg_v3_len = 0;

    /* 1. Non-CE UMAC rings (29 entries, exact qwz/ath12k order) */
    for (uint32_t i = 0; i < 8; i++) /* HAL_REO_DST (DST -> TP) */
        (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_REO_REG + 0x3048U + HAL_OFFSET_HP_TO_TP + i * 8U);
    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_REO_REG + 0x3088U + HAL_OFFSET_HP_TO_TP); /* HAL_REO_EXCEPTION */
    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_REO_REG + 0x3028U);                       /* HAL_REO_REINJECT */
    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_REO_REG + 0x3020U);                       /* HAL_REO_CMD */
    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_REO_REG + 0x30A8U + HAL_OFFSET_HP_TO_TP); /* HAL_REO_STATUS */

    for (uint32_t i = 0; i < 5; i++) /* HAL_TCL_DATA (SRC -> HP) */
        (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_TCL_REG + 0x2000U + i * 8U);
    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_TCL_REG + 0x2028U);                       /* HAL_TCL_CMD */
    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_TCL_REG + 0x2048U + HAL_OFFSET_HP_TO_TP); /* HAL_TCL_STATUS */

    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_WBM_REG + 0x30B8U);                       /* HAL_WBM_IDLE_LINK */
    (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_WBM_REG + 0x3010U);                       /* HAL_SW2WBM_RELEASE */
    for (uint32_t i = 0; i < 8; i++) /* HAL_WBM2SW_RELEASE (DST -> TP) */
        (void)add_shadow_reg(ce, HAL_SEQ_WCSS_UMAC_WBM_REG + 0x30C8U + HAL_OFFSET_HP_TO_TP + i * 8U);

    /* 2. Active CE rings (7 entries: CE0 SRC, CE1 DST/STATUS, CE2 DST/STATUS, CE3 SRC, CE4 SRC) */
    for (uint32_t i = 0; i < WCN_CE_COUNT; i++) {
        wcn_ce_pipe_t *p = &ce->pipes[i];
        if (p->src_nentries > 0) {
            uint32_t hp_reg = HAL_SEQ_WCSS_UMAC_CE0_SRC_REG + HAL_CE_DST_RING_HP + i * HAL_CE_REG_STRIDE;
            p->src_srng.shadow_bar0_off = add_shadow_reg(ce, hp_reg);
        }
        if (p->dst_nentries > 0) {
            uint32_t dst_hp_reg = HAL_SEQ_WCSS_UMAC_CE0_DST_REG + HAL_CE_DST_RING_HP + i * HAL_CE_REG_STRIDE;
            uint32_t st_tp_reg  = HAL_SEQ_WCSS_UMAC_CE0_DST_REG + HAL_CE_DST_STATUS_RING_HP +
                                  HAL_OFFSET_HP_TO_TP + i * HAL_CE_REG_STRIDE;
            p->dst_srng.shadow_bar0_off    = add_shadow_reg(ce, dst_hp_reg);
            p->status_srng.shadow_bar0_off = add_shadow_reg(ce, st_tp_reg);
        }
    }
}

/* ---- HAL SRNG low-level helpers ---- */

static void srng_access_begin(wcn_hal_srng_t *s)
{
    MemoryBarrier();
    if (!s->is_dst)
        s->cached_tp = *s->rdp_ptr;
    else
        s->cached_hp = *s->rdp_ptr;
}

static void srng_access_end(wcn_ce_ctx_t *ce, wcn_hal_srng_t *s)
{
    MemoryBarrier();
    if (!s->is_dst)
        (void)wcn_w32(ce->mhi, s->shadow_bar0_off, s->hp);
    else
        (void)wcn_w32(ce->mhi, s->shadow_bar0_off, s->tp);
}

static uint32_t srng_src_num_free(const wcn_hal_srng_t *s)
{
    uint32_t hp = s->hp;
    uint32_t tp = s->cached_tp;
    if (tp > hp)
        return ((tp - hp) / s->entry_size) - 1U;
    else
        return ((s->ring_size - hp + tp) / s->entry_size) - 1U;
}

static uint32_t *srng_src_get_next_entry(wcn_hal_srng_t *s)
{
    uint32_t next_hp = (s->hp + s->entry_size) % s->ring_size;
    uint32_t *desc;
    if (next_hp == s->cached_tp)
        return NULL;
    desc = s->base_va + s->hp;
    s->hp = next_hp;
    s->reap_hp = next_hp;
    return desc;
}

static uint32_t *srng_src_get_next_reaped(wcn_hal_srng_t *s)
{
    uint32_t *desc;
    if (s->hp == s->reap_hp)
        return NULL;
    desc = s->base_va + s->hp;
    s->hp = (s->hp + s->entry_size) % s->ring_size;
    return desc;
}

static uint32_t *srng_src_reap_next(wcn_hal_srng_t *s)
{
    uint32_t next_reap = (s->reap_hp + s->entry_size) % s->ring_size;
    if (next_reap == s->cached_tp)
        return NULL;
    s->reap_hp = next_reap;
    return s->base_va + next_reap;
}

static uint32_t *srng_dst_get_next_entry(wcn_hal_srng_t *s)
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

static void srng_hw_init_src(wcn_ce_ctx_t *ce, wcn_hal_srng_t *s)
{
    wcn_mhi_ctx_t *mhi = ce->mhi;
    uint32_t r0 = s->reg_r0_base;
    uint32_t r2 = s->reg_r2_base;
    uint64_t tp_pa = ce->rdp_dma.phys + (uint64_t)s->ring_id * sizeof(uint32_t);
    uint32_t val;

    if (s->use_msi) {
        wcn_w32(mhi, r0 + SRNG_SRC_MSI1_BASE_LSB_OFF, (uint32_t)(s->msi_addr & 0xFFFFFFFFULL));
        val = ((uint32_t)(s->msi_addr >> 32) & 0xFFU) | SRNG_MSI1_BASE_MSB_ENABLE;
        wcn_w32(mhi, r0 + SRNG_SRC_MSI1_BASE_MSB_OFF, val);
        wcn_w32(mhi, r0 + SRNG_SRC_MSI1_DATA_OFF, s->msi_data);
    }

    wcn_w32(mhi, r0 + SRNG_SRC_BASE_LSB_OFF, (uint32_t)(s->base_pa & 0xFFFFFFFFULL));
    val = ((uint32_t)(s->base_pa >> 32) & 0xFFU) |
          (((s->entry_size * s->num_entries) & 0xFFFFFU) << 8);
    wcn_w32(mhi, r0 + SRNG_SRC_BASE_MSB_OFF, val);

    wcn_w32(mhi, r0 + SRNG_SRC_RING_ID_OFF, s->entry_size & 0xFFU);

    val = ((s->intr_timer_us & 0xFFFFU) << 16) |
          ((s->intr_batch_entries * s->entry_size) & 0x7FFFU);
    wcn_w32(mhi, r0 + SRNG_SRC_CONSR_INT_IX0_OFF, val);

    val = s->low_thresh_en ? (s->low_threshold & 0xFFFFU) : 0U;
    wcn_w32(mhi, r0 + SRNG_SRC_CONSR_INT_IX1_OFF, val);

    wcn_w32(mhi, r0 + SRNG_SRC_TP_ADDR_LSB_OFF, (uint32_t)(tp_pa & 0xFFFFFFFFULL));
    wcn_w32(mhi, r0 + SRNG_SRC_TP_ADDR_MSB_OFF, (uint32_t)(tp_pa >> 32));

    /* Reset HP/TP to empty */
    wcn_w32(mhi, r2, 0);
    wcn_w32(mhi, r2 + HAL_OFFSET_HP_TO_TP, 0);
    *s->rdp_ptr = 0;

    val = SRNG_MISC_MSI_LOOPCNT_DISABLE | SRNG_MISC_SRNG_ENABLE;
    wcn_w32(mhi, r0 + SRNG_SRC_MISC_OFF, val);
}

static void srng_hw_init_dst(wcn_ce_ctx_t *ce, wcn_hal_srng_t *s)
{
    wcn_mhi_ctx_t *mhi = ce->mhi;
    uint32_t r0 = s->reg_r0_base;
    uint32_t r2 = s->reg_r2_base;
    uint64_t hp_pa = ce->rdp_dma.phys + (uint64_t)s->ring_id * sizeof(uint32_t);
    uint32_t val;

    if (s->use_msi) {
        wcn_w32(mhi, r0 + SRNG_DST_MSI1_BASE_LSB_OFF, (uint32_t)(s->msi_addr & 0xFFFFFFFFULL));
        val = ((uint32_t)(s->msi_addr >> 32) & 0xFFU) | SRNG_MSI1_BASE_MSB_ENABLE;
        wcn_w32(mhi, r0 + SRNG_DST_MSI1_BASE_MSB_OFF, val);
        wcn_w32(mhi, r0 + SRNG_DST_MSI1_DATA_OFF, s->msi_data);
    }

    wcn_w32(mhi, r0 + SRNG_DST_BASE_LSB_OFF, (uint32_t)(s->base_pa & 0xFFFFFFFFULL));
    val = ((uint32_t)(s->base_pa >> 32) & 0xFFU) |
          (((s->entry_size * s->num_entries) & 0xFFFFFU) << 8);
    wcn_w32(mhi, r0 + SRNG_DST_BASE_MSB_OFF, val);

    val = ((s->ring_id & 0xFFU) << 8) | (s->entry_size & 0xFFU);
    wcn_w32(mhi, r0 + SRNG_DST_RING_ID_OFF, val);

    val = (((s->intr_timer_us >> 3) & 0xFFFFU) << 16) |
          ((s->intr_batch_entries * s->entry_size) & 0x7FFFU);
    wcn_w32(mhi, r0 + SRNG_DST_PRDR_INT_SETUP_OFF, val);

    wcn_w32(mhi, r0 + SRNG_DST_HP_ADDR_LSB_OFF, (uint32_t)(hp_pa & 0xFFFFFFFFULL));
    wcn_w32(mhi, r0 + SRNG_DST_HP_ADDR_MSB_OFF, (uint32_t)(hp_pa >> 32));

    /* Reset HP/TP to empty */
    wcn_w32(mhi, r2, 0);
    wcn_w32(mhi, r2 + HAL_OFFSET_HP_TO_TP, 0);
    *s->rdp_ptr = 0;

    wcn_w32(mhi, r0 + SRNG_DST_MISC_OFF, SRNG_MISC_SRNG_ENABLE);
}

static void setup_ce_msi(const wcn_ce_ctx_t *ce, uint8_t ce_id, wcn_hal_srng_t *s)
{
    const WCNMON_PCI_INFO *pci = &ce->mhi->pci;
    if (pci->MsiAddress == 0) {
        s->use_msi = false;
        return;
    }
    s->use_msi  = true;
    s->msi_addr = pci->MsiAddress;
    if (pci->MsiVectorCount >= 8U)
        s->msi_data = pci->MsiData + 3U + ((uint32_t)ce_id % 5U);
    else
        s->msi_data = pci->MsiData;
}

/* ---- Public lifecycle ---- */

bool wcn_ce_alloc(wcn_ce_ctx_t *ce, wcn_mhi_ctx_t *mhi, bool verbose)
{
    memset(ce, 0, sizeof(*ce));
    ce->mhi     = mhi;
    ce->verbose = verbose;

    /* Shared HAL RDP buffer (256 u32s, <4GB) */
    if (!wcn_dma_alloc(mhi, WCN_HAL_SRNG_RING_ID_MAX * sizeof(uint32_t), 4096U,
                       0xFFFFFFFFULL, &ce->rdp_dma)) {
        return false;
    }

    for (uint32_t i = 0; i < WCN_CE_COUNT; i++) {
        const host_ce_attr_t *attr = &g_wcn7850_host_ce_cfg[i];
        wcn_ce_pipe_t *p = &ce->pipes[i];
        p->pipe_id      = (uint8_t)i;
        p->flags        = attr->flags;
        p->buf_sz       = attr->buf_sz;
        p->src_nentries = attr->src_nentries;
        p->dst_nentries = attr->dst_nentries;

        if (p->src_nentries > 0) {
            uint32_t ring_bytes = p->src_nentries * (uint32_t)sizeof(hal_ce_src_desc_t);
            uint32_t pool_bytes = p->src_nentries * p->buf_sz;
            if (!wcn_dma_alloc(mhi, ring_bytes, 4096U, 0, &p->src_ring_dma) ||
                !wcn_dma_alloc(mhi, pool_bytes, 4096U, 0, &p->src_pool_dma)) {
                wcn_ce_free(ce);
                return false;
            }
        }

        if (p->dst_nentries > 0) {
            uint32_t dst_bytes = p->dst_nentries * (uint32_t)sizeof(hal_ce_dst_desc_t);
            uint32_t st_bytes  = p->dst_nentries * (uint32_t)sizeof(hal_ce_dst_status_desc_t);
            uint32_t pool_bytes = p->dst_nentries * p->buf_sz;
            if (!wcn_dma_alloc(mhi, dst_bytes, 4096U, 0, &p->dst_ring_dma) ||
                !wcn_dma_alloc(mhi, st_bytes,  4096U, 0, &p->status_ring_dma) ||
                !wcn_dma_alloc(mhi, pool_bytes, 4096U, 0, &p->dst_pool_dma)) {
                wcn_ce_free(ce);
                return false;
            }
        }
    }

    build_wcn7850_shadow_config(ce);
    printf("[%5llu ms] CE DMA rings allocated (RDP=0x%llx, shadow_v3=%u regs)\n",
           wcn_elapsed_ms(mhi), ce->rdp_dma.phys, ce->shadow_reg_v3_len);
    return true;
}

bool wcn_ce_init_hw(wcn_ce_ctx_t *ce, wcn_ce_rx_cb_t rx_cb, void *rx_ctx)
{
    wcn_mhi_ctx_t *mhi = ce->mhi;
    volatile uint32_t *rdp_va = (volatile uint32_t *)ce->rdp_dma.va;

    ce->rx_cb     = rx_cb;
    ce->rx_cb_ctx = rx_ctx;
    memset(ce->rdp_dma.va, 0, ce->rdp_dma.size);

    /* Keep device awake while programming windowed CE registers (0x01b8xxxx) */
    wcn_mhi_wake(mhi);

    for (uint32_t i = 0; i < WCN_CE_COUNT; i++) {
        wcn_ce_pipe_t *p = &ce->pipes[i];
        bool intr_en = ((p->flags & WCN_CE_ATTR_DIS_INTR) == 0);

        if (p->src_nentries > 0) {
            wcn_hal_srng_t *s = &p->src_srng;
            uint32_t saved_shadow = s->shadow_bar0_off;
            memset(s, 0, sizeof(*s));
            memset(p->src_ring_dma.va, 0, p->src_ring_dma.size);

            s->initialized        = true;
            s->is_dst             = false;
            s->ring_id            = HAL_SRNG_RING_ID_CE0_SRC + i;
            s->entry_size         = (uint32_t)(sizeof(hal_ce_src_desc_t) >> 2);
            s->num_entries        = p->src_nentries;
            s->ring_size          = s->entry_size * s->num_entries;
            s->reg_r0_base        = HAL_SEQ_WCSS_UMAC_CE0_SRC_REG + HAL_CE_SRC_RING_BASE_LSB + i * HAL_CE_REG_STRIDE;
            s->reg_r2_base        = HAL_SEQ_WCSS_UMAC_CE0_SRC_REG + HAL_CE_DST_RING_HP + i * HAL_CE_REG_STRIDE;
            s->shadow_bar0_off    = saved_shadow;
            s->base_va            = (uint32_t *)p->src_ring_dma.va;
            s->base_pa            = p->src_ring_dma.phys;
            s->rdp_ptr            = &rdp_va[s->ring_id];
            s->hp                 = 0;
            s->reap_hp            = s->ring_size - s->entry_size;
            s->cached_tp          = 0;
            if (intr_en) {
                setup_ce_msi(ce, (uint8_t)i, s);
                s->intr_batch_entries = 1U;
            }
            srng_hw_init_src(ce, s);
            p->src_write_idx = 0;
            p->src_sw_idx    = 0;
        }

        if (p->dst_nentries > 0) {
            /* 1. HAL_CE_DST (host produces empty RX buffers -> SRC direction) */
            {
                wcn_hal_srng_t *s = &p->dst_srng;
                uint32_t saved_shadow = s->shadow_bar0_off;
                uint32_t ctrl_addr, ctrl_val;

                memset(s, 0, sizeof(*s));
                memset(p->dst_ring_dma.va, 0, p->dst_ring_dma.size);

                s->initialized     = true;
                s->is_dst          = false;
                s->ring_id         = HAL_SRNG_RING_ID_CE0_DST + i;
                s->entry_size      = (uint32_t)(sizeof(hal_ce_dst_desc_t) >> 2);
                s->num_entries     = p->dst_nentries;
                s->ring_size       = s->entry_size * s->num_entries;
                s->reg_r0_base     = HAL_SEQ_WCSS_UMAC_CE0_DST_REG + HAL_CE_DST_RING_BASE_LSB + i * HAL_CE_REG_STRIDE;
                s->reg_r2_base     = HAL_SEQ_WCSS_UMAC_CE0_DST_REG + HAL_CE_DST_RING_HP + i * HAL_CE_REG_STRIDE;
                s->shadow_bar0_off = saved_shadow;
                s->base_va         = (uint32_t *)p->dst_ring_dma.va;
                s->base_pa         = p->dst_ring_dma.phys;
                s->rdp_ptr         = &rdp_va[s->ring_id];
                s->hp              = 0;
                s->reap_hp         = s->ring_size - s->entry_size;
                s->cached_tp       = 0;
                if (intr_en) {
                    setup_ce_msi(ce, (uint8_t)i, s);
                    s->intr_timer_us = 1024U;
                    s->low_thresh_en = true;
                    s->low_threshold = (p->dst_nentries - 3U) * s->entry_size;
                }
                srng_hw_init_src(ce, s);

                /* HAL_CE_DST_RING_CTRL max buffer length */
                ctrl_addr = s->reg_r0_base + HAL_CE_DST_RING_CTRL;
                ctrl_val  = wcn_r32(mhi, ctrl_addr);
                ctrl_val  = (ctrl_val & ~0xFFFFUL) | (p->buf_sz & 0xFFFFUL);
                wcn_w32(mhi, ctrl_addr, ctrl_val);

                p->dst_write_idx = 0;
                p->dst_sw_idx    = 0;
                p->rx_buf_needed = (p->dst_nentries >= 2U) ? (p->dst_nentries - 2U) : 0U;
            }

            /* 2. HAL_CE_DST_STATUS (target produces RX completions -> DST direction) */
            {
                wcn_hal_srng_t *s = &p->status_srng;
                uint32_t saved_shadow = s->shadow_bar0_off;

                memset(s, 0, sizeof(*s));
                memset(p->status_ring_dma.va, 0, p->status_ring_dma.size);

                s->initialized     = true;
                s->is_dst          = true;
                s->ring_id         = HAL_SRNG_RING_ID_CE0_DST_STATUS + i;
                s->entry_size      = (uint32_t)(sizeof(hal_ce_dst_status_desc_t) >> 2);
                s->num_entries     = p->dst_nentries;
                s->ring_size       = s->entry_size * s->num_entries;
                s->reg_r0_base     = HAL_SEQ_WCSS_UMAC_CE0_DST_REG + HAL_CE_DST_STATUS_RING_BASE_LSB + i * HAL_CE_REG_STRIDE;
                s->reg_r2_base     = HAL_SEQ_WCSS_UMAC_CE0_DST_REG + HAL_CE_DST_STATUS_RING_HP + i * HAL_CE_REG_STRIDE;
                s->shadow_bar0_off = saved_shadow;
                s->base_va         = (uint32_t *)p->status_ring_dma.va;
                s->base_pa         = p->status_ring_dma.phys;
                s->rdp_ptr         = &rdp_va[s->ring_id];
                s->tp              = 0;
                s->cached_hp       = 0;
                if (intr_en) {
                    setup_ce_msi(ce, (uint8_t)i, s);
                    s->intr_batch_entries = 1U;
                    s->intr_timer_us      = 0x1000U;
                }
                srng_hw_init_dst(ce, s);
            }
        }
    }

    wcn_mhi_release(mhi);
    ce->hw_initialized = true;
    printf("[%5llu ms] CE0..CE4 HAL SRNG hardware initialized (MSI addr=0x%llx base_data=0x%lx)\n",
           wcn_elapsed_ms(mhi), mhi->pci.MsiAddress, mhi->pci.MsiData);
    return true;
}

static bool ce_post_rx_pipe(wcn_ce_ctx_t *ce, wcn_ce_pipe_t *p)
{
    wcn_hal_srng_t *s = &p->dst_srng;
    uint32_t posted = 0;

    if (!s->initialized || p->rx_buf_needed == 0)
        return true;

    srng_access_begin(s);
    while (p->rx_buf_needed > 0 && srng_src_num_free(s) >= 1U) {
        uint32_t *raw = srng_src_get_next_entry(s);
        hal_ce_dst_desc_t *desc;
        uint64_t buf_pa;

        if (!raw)
            break;
        desc = (hal_ce_dst_desc_t *)raw;
        buf_pa = p->dst_pool_dma.phys + (uint64_t)p->dst_write_idx * p->buf_sz;
        desc->buffer_addr_low  = (uint32_t)(buf_pa & 0xFFFFFFFFULL);
        desc->buffer_addr_info = (uint32_t)((buf_pa >> 32) & 0xFFULL);

        p->dst_write_idx = (p->dst_write_idx + 1U) & (p->dst_nentries - 1U);
        p->rx_buf_needed--;
        posted++;
    }
    if (posted > 0)
        srng_access_end(ce, s);
    return true;
}

bool wcn_ce_post_rx_all(wcn_ce_ctx_t *ce)
{
    for (uint32_t i = 0; i < WCN_CE_COUNT; i++) {
        if (ce->pipes[i].dst_nentries > 0) {
            if (!ce_post_rx_pipe(ce, &ce->pipes[i]))
                return false;
        }
    }
    printf("[%5llu ms] CE RX buffers posted (CE1=%u x %uB, CE2=%u x %uB)\n",
           wcn_elapsed_ms(ce->mhi),
           ce->pipes[1].dst_nentries - 2U, ce->pipes[1].buf_sz,
           ce->pipes[2].dst_nentries - 2U, ce->pipes[2].buf_sz);
    return true;
}

static uint32_t ce_reap_tx_pipe(wcn_ce_pipe_t *p)
{
    wcn_hal_srng_t *s = &p->src_srng;
    uint32_t reaped = 0;

    if (!s->initialized)
        return 0;

    srng_access_begin(s);
    while (srng_src_reap_next(s) != NULL) {
        p->src_sw_idx = (p->src_sw_idx + 1U) & (p->src_nentries - 1U);
        p->tx_reaped++;
        reaped++;
    }
    return reaped;
}

bool wcn_ce_send(wcn_ce_ctx_t *ce, uint8_t pipe_id,
                 const uint8_t *data, uint32_t len, uint16_t transfer_id)
{
    wcn_ce_pipe_t *p;
    wcn_hal_srng_t *s;
    uint32_t *raw;
    hal_ce_src_desc_t *desc;
    uint8_t *buf_va;
    uint64_t buf_pa;

    if (!ce->hw_initialized || pipe_id >= WCN_CE_COUNT || len == 0)
        return false;

    p = &ce->pipes[pipe_id];
    s = &p->src_srng;
    if (!s->initialized || len > p->buf_sz) {
        fprintf(stderr, "[%5llu ms] ERR: CE%u invalid send len=%u (max=%u)\n",
                wcn_elapsed_ms(ce->mhi), pipe_id, len, p->buf_sz);
        return false;
    }

    /* Reap any completed descriptors before checking space */
    (void)ce_reap_tx_pipe(p);

    srng_access_begin(s);
    if (srng_src_num_free(s) < 1U) {
        fprintf(stderr, "[%5llu ms] ERR: CE%u TX ring full\n", wcn_elapsed_ms(ce->mhi), pipe_id);
        return false;
    }

    raw = srng_src_get_next_reaped(s);
    if (!raw) {
        fprintf(stderr, "[%5llu ms] ERR: CE%u TX no reaped desc\n", wcn_elapsed_ms(ce->mhi), pipe_id);
        return false;
    }

    buf_va = (uint8_t *)p->src_pool_dma.va + (size_t)p->src_write_idx * p->buf_sz;
    buf_pa = p->src_pool_dma.phys + (uint64_t)p->src_write_idx * p->buf_sz;
    memcpy(buf_va, data, len);
    MemoryBarrier();

    desc = (hal_ce_src_desc_t *)raw;
    desc->buffer_addr_low  = (uint32_t)(buf_pa & 0xFFFFFFFFULL);
    desc->buffer_addr_info = (uint32_t)((buf_pa >> 32) & 0xFFULL) |
                             ((len & 0xFFFFU) << 16);
    desc->meta_info        = (uint32_t)transfer_id;
    desc->flags            = 0;

    p->src_write_idx = (p->src_write_idx + 1U) & (p->src_nentries - 1U);
    p->tx_pkts++;

    srng_access_end(ce, s);
    return true;
}

static uint32_t ce_service_rx_pipe(wcn_ce_ctx_t *ce, wcn_ce_pipe_t *p)
{
    wcn_hal_srng_t *st = &p->status_srng;
    uint32_t count = 0;

    if (!st->initialized)
        return 0;

    for (;;) {
        uint32_t *raw;
        hal_ce_dst_status_desc_t *desc;
        uint32_t nbytes;
        uint32_t slot;
        uint8_t tmp[2048];

        srng_access_begin(st);
        raw = srng_dst_get_next_entry(st);
        if (!raw)
            break;

        desc   = (hal_ce_dst_status_desc_t *)raw;
        nbytes = (desc->flags >> 16) & 0xFFFFU;
        desc->flags &= 0xFFFFU;

        slot = p->dst_sw_idx;
        p->dst_sw_idx = (p->dst_sw_idx + 1U) & (p->dst_nentries - 1U);
        p->rx_buf_needed++;

        srng_access_end(ce, st);

        if (nbytes > 0 && nbytes <= p->buf_sz && nbytes <= sizeof(tmp)) {
            const uint8_t *src = (const uint8_t *)p->dst_pool_dma.va + (size_t)slot * p->buf_sz;
            MemoryBarrier();
            memcpy(tmp, src, nbytes);
            p->rx_pkts++;
            count++;

            /* Refill RX buffer immediately before invoking callback */
            (void)ce_post_rx_pipe(ce, p);

            if (ce->rx_cb)
                ce->rx_cb(ce->rx_cb_ctx, p->pipe_id, tmp, nbytes);
        } else {
            (void)ce_post_rx_pipe(ce, p);
        }
    }

    return count;
}

uint32_t wcn_ce_poll(wcn_ce_ctx_t *ce)
{
    uint32_t work = 0;

    if (!ce->hw_initialized)
        return 0;

    for (uint32_t i = 0; i < WCN_CE_COUNT; i++) {
        wcn_ce_pipe_t *p = &ce->pipes[i];
        if (p->src_nentries > 0)
            work += ce_reap_tx_pipe(p);
        if (p->dst_nentries > 0)
            work += ce_service_rx_pipe(ce, p);
    }
    return work;
}

void wcn_ce_free(wcn_ce_ctx_t *ce)
{
    if (!ce || !ce->mhi)
        return;

    for (uint32_t i = 0; i < WCN_CE_COUNT; i++) {
        wcn_ce_pipe_t *p = &ce->pipes[i];
        wcn_dma_free(ce->mhi, &p->src_pool_dma);
        wcn_dma_free(ce->mhi, &p->src_ring_dma);
        wcn_dma_free(ce->mhi, &p->dst_pool_dma);
        wcn_dma_free(ce->mhi, &p->status_ring_dma);
        wcn_dma_free(ce->mhi, &p->dst_ring_dma);
    }
    wcn_dma_free(ce->mhi, &ce->rdp_dma);
    ce->hw_initialized = false;
}
