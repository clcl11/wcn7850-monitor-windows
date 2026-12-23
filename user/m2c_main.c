/* m2c_main.c - Milestone M2c live verification harness for WCN7850:
 *   MHI(amss) -> IPCR -> QRTR/QMI(BDF+REGDB+M3 -> FW_READY_IND)
 *   -> CE/HAL DMA + ShadowReg v3 alloc
 *   -> QMI WLAN_INI -> WLAN_CFG -> WLAN_MODE(MISSION)
 *   -> CE0..CE4 HAL SRNG HW init + post RX buffers
 *   -> HTC(READY -> CONNECT HTT & WMI -> SETUP_COMPLETE_EX)
 *   -> WMI(SERVICE_READY / AVAIL / EXT / EXT2 -> WMI_INIT_CMD -> WMI_READY_EVENT + MAC)
 *   -> WMI_PDEV_SET_HW_MODE(DBS) -> HTT VERSION_REQ/CONF
 *   -> Clean QMI WLAN_MODE(OFF) -> MHI power-down/reset -> CE/QMI DMA free
 */

#include "wcn_mhi.h"
#include "wcn_qmi.h"
#include "wcn_ce.h"
#include "wcn_htc_wmi.h"
#include <stdio.h>
#include <string.h>

static void print_msi_summary(const wcn_mhi_ctx_t *mhi)
{
    printf("  MSI total fired : %llu (", mhi->irq_total_fired);
    bool first = true;
    for (uint32_t i = 0; i < WCNMON_MAX_MSI_VECTORS; i++) {
        if (mhi->irq_counts[i] != 0) {
            printf("%svec[%u]=%lu", first ? "" : ", ", i, mhi->irq_counts[i]);
            first = false;
        }
    }
    if (first)
        printf("none");
    printf(")\n");
}

static void print_ce_summary(const wcn_ce_ctx_t *ce)
{
    printf("  CE pipe traffic :\n");
    for (uint32_t i = 0; i < WCN_CE_COUNT; i++) {
        const wcn_ce_pipe_t *p = &ce->pipes[i];
        if (p->src_nentries == 0 && p->dst_nentries == 0)
            continue;
        printf("    CE%u: tx=%llu (reaped=%llu) rx=%llu\n",
               i, p->tx_pkts, p->tx_reaped, p->rx_pkts);
    }
}

int main(int argc, char **argv)
{
    const char *fw_dir = ".\\firmware";
    bool verbose = false;
    bool skip_init_reset = false;
    bool do_rddm = false;
    bool do_dbs = true;
    bool do_htt = true;

    char amss_path[512];
    char board2_path[512];
    char m3_path[512];

    wcn_mhi_ctx_t     mhi;
    wcn_qmi_ctx_t     qmi;
    wcn_ce_ctx_t      ce;
    wcn_htc_wmi_ctx_t hw;

    bool mhi_booted        = false;
    bool ce_allocated      = false;
    bool wlan_mode_started = false;
    bool ok                = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--skip-init-reset") == 0) {
            skip_init_reset = true;
        } else if (strcmp(argv[i], "--rddm") == 0) {
            do_rddm = true;
        } else if (strcmp(argv[i], "--no-dbs") == 0) {
            do_dbs = false;
        } else if (strcmp(argv[i], "--no-htt") == 0) {
            do_htt = false;
        } else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) {
            fw_dir = argv[++i];
        } else {
            fprintf(stderr,
                    "Usage: m2c_wmi.exe [--verbose] [--no-dbs] [--no-htt] "
                    "[--skip-init-reset] [--rddm] [--fw-dir <dir>]\n");
            return 2;
        }
    }

    snprintf(amss_path,   sizeof(amss_path),   "%s\\amss.bin",    fw_dir);
    snprintf(board2_path, sizeof(board2_path), "%s\\board-2.bin", fw_dir);
    snprintf(m3_path,     sizeof(m3_path),     "%s\\m3.bin",      fw_dir);

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    printf("=============================================================\n");
    printf(" WCN7850 M2c User-Mode Bringup: QMI CFG + CE + HTC + WMI/HTT\n");
    printf("=============================================================\n");
    printf("  amss   : %s\n", amss_path);
    printf("  board2 : %s\n", board2_path);
    printf("  m3     : %s\n", m3_path);
    printf("  opts   : dbs=%d htt_ver=%d verbose=%d\n\n",
           do_dbs ? 1 : 0, do_htt ? 1 : 0, verbose ? 1 : 0);

    memset(&mhi, 0, sizeof(mhi));
    memset(&qmi, 0, sizeof(qmi));
    memset(&ce,  0, sizeof(ce));
    memset(&hw,  0, sizeof(hw));
    mhi.dev = INVALID_HANDLE_VALUE;

    /* 1. Open \\.\WcnMon and boot MHI AMSS */
    if (!wcn_mhi_open(&mhi))
        goto cleanup;

    if (!wcn_mhi_boot_amss(&mhi, amss_path, skip_init_reset, do_rddm))
        goto cleanup_powerdown;
    mhi_booted = true;

    /* 2. Start IPCR + QMI boot through QMI_WLFW_FW_READY_IND_V01 (without WLAN_INI yet) */
    wcn_qmi_init(&qmi, &mhi, verbose);
    if (!wcn_mhi_start_ipcr(&mhi, wcn_qmi_ipcr_rx_cb, &qmi))
        goto cleanup_powerdown;

    if (!wcn_qmi_boot(&qmi, board2_path, m3_path, false))
        goto cleanup_powerdown;

    /* 3. Allocate CE/HAL DMA rings/pools and build shadow_reg_v3[36] BEFORE WLAN_CFG */
    if (!wcn_ce_alloc(&ce, &mhi, verbose))
        goto cleanup_powerdown;
    ce_allocated = true;

    /* 4. QMI WLAN_INI -> WLAN_CFG (CE pipes + SVC map + ShadowReg v3) -> WLAN_MODE(MISSION) */
    if (!wcn_qmi_wlan_ini_send(&qmi))
        goto cleanup_powerdown;

    {
        uint32_t tgt_cnt = 0;
        uint32_t svc_cnt = 0;
        const wcn_qmi_ce_tgt_cfg_t *tgt_cfg = wcn_ce_get_wcn7850_tgt_cfg(&tgt_cnt);
        const wcn_qmi_ce_svc_cfg_t *svc_map = wcn_ce_get_wcn7850_svc_map(&svc_cnt);

        if (!wcn_qmi_wlan_cfg_send(&qmi, tgt_cfg, tgt_cnt, svc_map, svc_cnt,
                                   ce.shadow_reg_v3, ce.shadow_reg_v3_len))
            goto cleanup_powerdown;
    }

    if (!wcn_qmi_wlan_mode_send(&qmi, WCN_QMI_FW_MODE_MISSION))
        goto cleanup_powerdown;
    wlan_mode_started = true;

    /* 5. Initialize HTC/WMI context, program CE0..CE4 HAL SRNG hardware, post RX buffers */
    wcn_htc_wmi_init(&hw, &mhi, &ce, verbose);

    if (!wcn_ce_init_hw(&ce, wcn_htc_ce_rx_cb, &hw))
        goto cleanup_powerdown;

    if (!wcn_ce_post_rx_all(&ce))
        goto cleanup_powerdown;

    /* 6. Run HTC -> WMI_SERVICE_READY -> WMI_INIT -> WMI_READY -> DBS -> HTT_VERSION */
    if (!wcn_htc_wmi_bringup(&hw, do_dbs, do_htt))
        goto cleanup_powerdown;

    ok = true;

    printf("\n-------------------------------------------------------------\n");
    printf(" M2c WMI_READY SUMMARY (elapsed %llu ms)\n", wcn_elapsed_ms(&mhi));
    printf("-------------------------------------------------------------\n");
    printf("  Chip / Board    : chip_id=0x%x family=0x%x board_id=0x%x soc=0x%x\n",
           qmi.target.chip_id, qmi.target.chip_family,
           qmi.target.board_id, qmi.target.soc_id);
    printf("  Firmware        : 0x%08x (%s)\n",
           qmi.target.fw_version, qmi.target.fw_build_timestamp);
    printf("  FW Build ID     : %s\n", qmi.target.fw_build_id);
    printf("  BDF Matched     : %s\n", qmi.target.bdf_matched_name);
    printf("  Factory MAC     : %02x:%02x:%02x:%02x:%02x:%02x (init_status=%u)\n",
           hw.wmi.mac_addr[0], hw.wmi.mac_addr[1], hw.wmi.mac_addr[2],
           hw.wmi.mac_addr[3], hw.wmi.mac_addr[4], hw.wmi.mac_addr[5],
           hw.wmi.init_status);
    printf("  RF / Bands      : rf_chains=%u txrx_mask=0x%08x bands=0x%x "
           "(2G:%u-%u MHz, 5G/6G:%u-%u MHz)\n",
           hw.wmi.num_rf_chains, hw.wmi.txrx_chainmask, hw.wmi.supported_bands,
           hw.wmi.low_2g_freq, hw.wmi.high_2g_freq,
           hw.wmi.low_5g_freq, hw.wmi.high_5g_freq);
    printf("  WMI Caps        : hw_modes=%u num_phy=%u reg_db=0x%x peers=%u ast=%u extra_mac=%u\n",
           hw.wmi.num_hw_modes, hw.wmi.num_phy, hw.wmi.reg_db_version,
           hw.wmi.num_total_peers, hw.wmi.max_ast_index, hw.wmi.num_extra_mac_addr);
    printf("  HW Mode (DBS)   : %s (status=%u)\n",
           !do_dbs ? "SKIPPED" : (hw.wmi.hw_mode_resp_seen ? "OK" : "NOT_SEEN"),
           hw.wmi.hw_mode_status);
    printf("  HTT Version     : %s (%u.%u)\n",
           !do_htt ? "SKIPPED" : (hw.wmi.htt_ver_seen ? "OK" : "NOT_SEEN"),
           hw.wmi.htt_ver_major, hw.wmi.htt_ver_minor);
    printf("  HTC / WMI / HTT : htc_tx=%llu htc_rx=%llu credits=%llu "
           "wmi_tx=%llu wmi_rx=%llu htt_rx=%llu reg_ev=%llu\n",
           hw.htc_tx_pkts, hw.htc_rx_pkts, hw.htc_credit_reports,
           hw.wmi.wmi_tx_cmds, hw.wmi.wmi_rx_events,
           hw.wmi.htt_rx_msgs, hw.wmi.reg_chan_list_events);
    printf("  IPCR / QRTR     : ipcr_tx=%llu ipcr_rx=%llu qrtr_tx=%llu qrtr_rx=%llu\n",
           mhi.ipcr_tx_pkts, mhi.ipcr_rx_pkts,
           qmi.qrtr_tx_pkts, qmi.qrtr_rx_pkts);
    print_ce_summary(&ce);
    print_msi_summary(&mhi);
    printf("-------------------------------------------------------------\n\n");

cleanup_powerdown:
    /* CRITICAL SHUTDOWN ORDER:
     *   1. Stop WLAN mission mode via QMI WLAN_MODE(OFF) while IPCR is still active
     *   2. Power down MHI & global SoC reset back to EE=PBL
     *   3. ONLY THEN free CE DMA rings/pools and QMI fwmem/m3 DMA!
     */
    if (wlan_mode_started) {
        if (!wcn_qmi_wlan_mode_send(&qmi, WCN_QMI_FW_MODE_OFF)) {
            fprintf(stderr, "[m2c] warning: QMI WLAN_MODE(OFF) failed; proceeding to MHI reset\n");
        }
    }

    if (mhi_booted || mhi.dev != INVALID_HANDLE_VALUE) {
        wcn_mhi_power_down(&mhi);
    }

    if (ce_allocated) {
        wcn_ce_free(&ce);
    }
    wcn_qmi_free_dma(&qmi);

cleanup:
    wcn_mhi_close(&mhi);

    printf("\n=============================================================\n");
    if (ok) {
        printf(" M2c RESULT: PASS (WMI_READY + Factory MAC + clean power-down)\n");
    } else {
        printf(" M2c RESULT: FAIL (check errors above; chip safely reset)\n");
    }
    printf("=============================================================\n");
    return ok ? 0 : 1;
}
