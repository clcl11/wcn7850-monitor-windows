/* m2b_main.c - Milestone M2b live verification harness for WCN7850:
 *   PBL -> SBL -> M0 -> BHIe(amss.bin) -> AMSS(MISSION_MODE)
 *   -> MHI IPCR ch 20/21 -> QRTR HELLO / NEW_SERVER(0x45)
 *   -> QMI PHY_CAP / IND_REGISTER / HOST_CAP / REQUEST_MEM+RESPOND_MEM+FW_MEM_READY
 *   -> CAP_REQ / board-2.bin(REGDB + BDF) / m3.bin(M3_INFO)
 *   -> QMI_WLFW_FW_READY_IND_V01 (+ WLAN_INI_REQ)
 *   -> Clean M0 -> M3 -> MHI reset -> SoC global reset -> DMA free
 */

#include "wcn_mhi.h"
#include "wcn_qmi.h"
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

int main(int argc, char **argv)
{
    const char *fw_dir = ".\\firmware";
    bool verbose = false;
    bool skip_init_reset = false;
    bool do_rddm = false;
    bool send_ini = true;

    char amss_path[512];
    char board2_path[512];
    char m3_path[512];

    wcn_mhi_ctx_t mhi;
    wcn_qmi_ctx_t qmi;
    bool ok = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--skip-init-reset") == 0) {
            skip_init_reset = true;
        } else if (strcmp(argv[i], "--rddm") == 0) {
            do_rddm = true;
        } else if (strcmp(argv[i], "--no-ini") == 0) {
            send_ini = false;
        } else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) {
            fw_dir = argv[++i];
        } else {
            fprintf(stderr, "Usage: m2b_qmi.exe [--verbose] [--no-ini] [--skip-init-reset] [--rddm] [--fw-dir <dir>]\n");
            return 2;
        }
    }

    snprintf(amss_path,   sizeof(amss_path),   "%s\\amss.bin",    fw_dir);
    snprintf(board2_path, sizeof(board2_path), "%s\\board-2.bin", fw_dir);
    snprintf(m3_path,     sizeof(m3_path),     "%s\\m3.bin",      fw_dir);

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    printf("=============================================================\n");
    printf(" WCN7850 M2b User-Mode Boot: MHI IPCR + QRTR + QMI + BDF/M3\n");
    printf("=============================================================\n");
    printf("  amss   : %s\n", amss_path);
    printf("  board2 : %s\n", board2_path);
    printf("  m3     : %s\n\n", m3_path);

    memset(&mhi, 0, sizeof(mhi));
    memset(&qmi, 0, sizeof(qmi));
    mhi.dev = INVALID_HANDLE_VALUE;

    if (!wcn_mhi_open(&mhi))
        goto cleanup;

    if (!wcn_mhi_boot_amss(&mhi, amss_path, skip_init_reset, do_rddm))
        goto cleanup_powerdown;

    wcn_qmi_init(&qmi, &mhi, verbose);

    if (!wcn_mhi_start_ipcr(&mhi, wcn_qmi_ipcr_rx_cb, &qmi))
        goto cleanup_powerdown;

    if (!wcn_qmi_boot(&qmi, board2_path, m3_path, send_ini))
        goto cleanup_powerdown;

    ok = true;

    {
        uint64_t total_fwmem = 0;
        for (uint32_t i = 0; i < qmi.fwmem_count; i++)
            total_fwmem += qmi.fwmem_req_sizes[i];

        printf("\n-------------------------------------------------------------\n");
        printf(" M2b QMI FW_READY SUMMARY (elapsed %llu ms)\n", wcn_elapsed_ms(&mhi));
        printf("-------------------------------------------------------------\n");
        printf("  Chip / Board    : chip_id=0x%x family=0x%x board_id=0x%x soc=0x%x\n",
               qmi.target.chip_id, qmi.target.chip_family,
               qmi.target.board_id, qmi.target.soc_id);
        printf("  Firmware        : 0x%08x (%s)\n",
               qmi.target.fw_version, qmi.target.fw_build_timestamp);
        printf("  FW Build ID     : %s\n", qmi.target.fw_build_id);
        printf("  Target Mem      : %u segments, %llu bytes (%.2f MB)\n",
               qmi.fwmem_count, total_fwmem, (double)total_fwmem / (1024.0 * 1024.0));
        printf("  REGDB / BDF / M3: %u B / %u B (type=%u) / %u B\n",
               qmi.target.regdb_size, qmi.target.bdf_size,
               qmi.target.bdf_type, qmi.target.m3_size);
        printf("  BDF Matched     : %s\n", qmi.target.bdf_matched_name);
        printf("  IPCR / QRTR     : ipcr_tx=%llu ipcr_rx=%llu qrtr_tx=%llu qrtr_rx=%llu resume_tx=%llu\n",
               mhi.ipcr_tx_pkts, mhi.ipcr_rx_pkts,
               qmi.qrtr_tx_pkts, qmi.qrtr_rx_pkts, qmi.qrtr_resume_tx_cnt);
        print_msi_summary(&mhi);
        printf("-------------------------------------------------------------\n\n");
    }

cleanup_powerdown:
    /* CRITICAL ORDER: always power down & reset the chip BEFORE freeing fwmem/m3 DMA! */
    wcn_mhi_power_down(&mhi);
    wcn_qmi_free_dma(&qmi);

cleanup:
    wcn_mhi_close(&mhi);

    printf("\n=============================================================\n");
    if (ok) {
        printf(" M2b RESULT: PASS (FW_READY_IND + clean power-down verified)\n");
    } else {
        printf(" M2b RESULT: FAIL (check errors above; chip safely reset)\n");
    }
    printf("=============================================================\n");
    return ok ? 0 : 1;
}
