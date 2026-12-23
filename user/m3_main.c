/* m3_main.c - Milestone M3 live 802.11 Monitor Mode & PCAPNG capture harness
 *             for Qualcomm WCN7850 over \\.\WcnMon (pure user-mode stack).
 *
 * Full lifecycle:
 *   MHI(amss) -> IPCR/QRTR/QMI(BDF+REGDB+M3) -> CE + ShadowReg v3
 *   -> QMI WLAN_INI -> WLAN_CFG -> WLAN_MODE(MISSION)
 *   -> CE HW init + DP SRNG/WBM/REO/CMEM alloc & init
 *   -> HTC -> WMI_SERVICE_READY -> DP CC/REO HW setup -> WMI_INIT -> WMI_READY
 *   -> PDEV_SET_HW_MODE(DBS) -> HTT_VERSION_REQ/CONF
 *   -> DP HTT setup (6x SRING_SETUP + 2x Stage-A RX_RING_SEL_CFG)
 *   -> WMI PDEV params -> Monitor VDEV CREATE/PARAM/START/UP
 *   -> DP HTT Monitor filters (4x Stage-B RX_RING_SEL_CFG)
 *   -> Live 802.11 capture -> Radiotap PCAPNG + live frame decode
 *   -> Clean VDEV STOP/DOWN -> HTT filter reset -> VDEV DELETE
 *   -> QMI WLAN_MODE(OFF) -> MHI power-down/reset -> DP/CE/QMI DMA free
 */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include "wcn_mhi.h"
#include "wcn_qmi.h"
#include "wcn_ce.h"
#include "wcn_htc_wmi.h"
#include "wcn_dp.h"
#include "wcn_pcapng.h"
#include "wcn_tx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* M4.1: all logging goes through M3PRINT so it can be redirected to stderr
 * when stdout carries the raw PCAPNG byte stream (--pipe -). */
static FILE *g_log = NULL;
#define M3PRINT(...) fprintf((g_log ? g_log : stdout), __VA_ARGS__)

static volatile LONG g_stop_requested = 0;

static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type)
{
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_stop_requested, 1);
        return TRUE;
    }
    return FALSE;
}

typedef struct _capture_state {
    wcn_mhi_ctx_t *mhi;
    wcn_pcapng_t  *pcap;
    uint32_t       print_limit;
    uint32_t       max_pkts;
    uint64_t       total_frames;
    uint64_t       mgmt_frames;
    uint64_t       ctrl_frames;
    uint64_t       data_frames;
    uint64_t       beacon_frames;
    uint64_t       probe_frames;
    uint64_t       fcs_err_frames;
    uint64_t       total_bytes;
    bool           pipe_closed;
} capture_state_t;

static const char *dot11_subtype_name(uint8_t type, uint8_t sub)
{
    if (type == 0) { /* Management */
        switch (sub) {
        case 0:  return "AssocReq";
        case 1:  return "AssocResp";
        case 2:  return "ReassocReq";
        case 3:  return "ReassocResp";
        case 4:  return "ProbeReq";
        case 5:  return "ProbeResp";
        case 8:  return "Beacon";
        case 9:  return "ATIM";
        case 10: return "Disassoc";
        case 11: return "Auth";
        case 12: return "Deauth";
        case 13: return "Action";
        default: return "Mgmt";
        }
    } else if (type == 1) { /* Control */
        switch (sub) {
        case 8:  return "BlockAckReq";
        case 9:  return "BlockAck";
        case 10: return "PS-Poll";
        case 11: return "RTS";
        case 12: return "CTS";
        case 13: return "ACK";
        case 14: return "CF-End";
        default: return "Ctrl";
        }
    } else if (type == 2) { /* Data */
        switch (sub) {
        case 0:  return "Data";
        case 4:  return "Null";
        case 8:  return "QoS-Data";
        case 12: return "QoS-Null";
        default: return "Data+";
        }
    }
    return "Ext";
}

static const char *pkt_type_name(uint8_t pt)
{
    switch (pt) {
    case WCN_PKT_TYPE_11A:  return "11a";
    case WCN_PKT_TYPE_11B:  return "11b";
    case WCN_PKT_TYPE_11N:  return "11n";
    case WCN_PKT_TYPE_11AC: return "11ac";
    case WCN_PKT_TYPE_11AX: return "11ax";
    case WCN_PKT_TYPE_11BE: return "11be";
    default:                return "phy?";
    }
}

static void extract_beacon_ssid(const uint8_t *mpdu, uint32_t len, char *out, size_t out_sz)
{
    /* Beacon/ProbeResp: 24B 802.11 hdr + 12B fixed params = offset 36 */
    uint32_t off = 36U;
    out[0] = '\0';

    while (off + 2U <= len) {
        uint8_t id   = mpdu[off];
        uint8_t elen = mpdu[off + 1U];
        off += 2U;
        if (off + elen > len)
            break;
        if (id == 0) {
            if (elen == 0) {
                snprintf(out, out_sz, "<hidden>");
                return;
            }
            size_t n = (elen < out_sz - 1U) ? elen : (out_sz - 1U);
            for (size_t i = 0; i < n; i++) {
                uint8_t c = mpdu[off + i];
                out[i] = (c >= 32 && c < 127) ? (char)c : '.';
            }
            out[n] = '\0';
            return;
        }
        off += elen;
    }
}

/* ---- stdin command channel & pipe-EOF graceful shutdown ---- */
static bool g_cmd_mode = false;
static bool g_watch_stdin = false;

static bool stdin_ready(void)
{
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD  avail = 0U;
    if (h == INVALID_HANDLE_VALUE || h == NULL)
        return false;
    if (GetFileType(h) != FILE_TYPE_PIPE)
        return false;
    if (!PeekNamedPipe(h, NULL, 0U, NULL, &avail, NULL)) {
        DWORD gle = GetLastError();
        if (gle == ERROR_BROKEN_PIPE || gle == ERROR_PIPE_NOT_CONNECTED) {
            if (InterlockedCompareExchange(&g_stop_requested, 1, 0) == 0) {
                M3PRINT("[m3] stdin pipe closed (EOF) -> initiating graceful shutdown\n");
            }
        }
        return false;
    }
    return avail > 0U;
}

static bool preflight_read_reg(HANDLE h, ULONG offset, ULONG *out_val)
{
    WCNMON_REG_RW rw;
    DWORD bytes = 0U;
    rw.Offset = offset;
    rw.Value  = 0xFFFFFFFFUL;
    if (!DeviceIoControl(h, IOCTL_WCNMON_READ_REG,
                         &rw, (DWORD)sizeof(rw), &rw, (DWORD)sizeof(rw), &bytes, NULL)) {
        *out_val = 0xFFFFFFFFUL;
        return false;
    }
    *out_val = rw.Value;
    return true;
}

static int run_preflight_check(void)
{
    HANDLE h = CreateFileW(L"\\\\.\\WcnMon", GENERIC_READ | GENERIC_WRITE,
                           0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD gle = GetLastError();
        if (gle == ERROR_SHARING_VIOLATION) {
            printf("{\"status\":\"busy\",\"error\":\"ERROR_SHARING_VIOLATION\",\"gle\":%lu}\n",
                   (unsigned long)gle);
        } else if (gle == ERROR_FILE_NOT_FOUND || gle == ERROR_PATH_NOT_FOUND) {
            printf("{\"status\":\"driver_not_loaded\",\"error\":\"WcnMon device not found\",\"gle\":%lu}\n",
                   (unsigned long)gle);
        } else {
            printf("{\"status\":\"error\",\"error\":\"CreateFileW failed\",\"gle\":%lu}\n",
                   (unsigned long)gle);
        }
        return 3;
    }

    WCNMON_PCI_INFO pi;
    DWORD bytes = 0U;
    ULONG live_mhi_ctrl   = 0xFFFFFFFFUL;
    ULONG live_mhi_status = 0xFFFFFFFFUL;
    ULONG live_soc_hw     = 0xFFFFFFFFUL;
    ULONG live_bhi_off    = 0U;
    ULONG live_bhi_ee     = 0xFFFFFFFFUL;
    ULONG live_bhi_err    = 0U;
    bool  link_dead, reset_stuck, syserr, bhi_err, wedged;
    const char *reason = "ok";

    memset(&pi, 0, sizeof(pi));
    BOOL ok_pi = DeviceIoControl(h, IOCTL_WCNMON_GET_PCI_INFO,
                                 NULL, 0U, &pi, (DWORD)sizeof(pi), &bytes, NULL);
    if (!ok_pi) {
        DWORD gle = GetLastError();
        CloseHandle(h);
        printf("{\"status\":\"error\",\"error\":\"IOCTL_WCNMON_GET_PCI_INFO failed\",\"gle\":%lu}\n",
               (unsigned long)gle);
        return 1;
    }

    /* Live BAR0 register probe (never rely solely on cached START_DEVICE values) */
    (void)preflight_read_reg(h, MHI_CTRL, &live_mhi_ctrl);
    (void)preflight_read_reg(h, MHI_STATUS, &live_mhi_status);
    (void)preflight_read_reg(h, WCN_TCSR_SOC_HW_VERSION, &live_soc_hw);
    (void)preflight_read_reg(h, MHI_BHI_OFFSET, &live_bhi_off);
    if (live_bhi_off != 0U && live_bhi_off != 0xFFFFFFFFUL &&
        pi.Bar0Length > 0x40U && live_bhi_off < pi.Bar0Length - 0x40U) {
        (void)preflight_read_reg(h, live_bhi_off + BHI_EXECENV, &live_bhi_ee);
        (void)preflight_read_reg(h, live_bhi_off + BHI_ERRCODE, &live_bhi_err);
    }
    CloseHandle(h);

    link_dead   = (live_mhi_ctrl == 0xFFFFFFFFUL || live_mhi_status == 0xFFFFFFFFUL ||
                   live_soc_hw == 0xFFFFFFFFUL || live_bhi_off == 0xFFFFFFFFUL);
    reset_stuck = !link_dead && ((live_mhi_ctrl & MHI_CTRL_RESET_MASK) != 0U);
    syserr      = !link_dead && ((live_mhi_status & MHI_STATUS_SYSERR_MASK) != 0U);
    bhi_err     = !link_dead && (live_bhi_err != 0U && live_bhi_err != 0xFFFFFFFFUL);
    wedged      = link_dead || reset_stuck || syserr || bhi_err || (live_bhi_ee == MHI_EE_RDDM);

    if (link_dead)                   reason = "pcie_link_dead";
    else if (reset_stuck)            reason = "mhi_ctrl_reset_stuck";
    else if (bhi_err)                reason = "bhi_errcode_nonzero";
    else if (live_bhi_ee == MHI_EE_RDDM) reason = "ee_rddm_crash";
    else if (syserr)                 reason = "mhi_syserr";

    printf("{\"status\":\"%s\",\"reason\":\"%s\",\"vendor_id\":\"0x%04x\",\"device_id\":\"0x%04x\","
           "\"subsys\":\"0x%04x:0x%04x\",\"bar0\":\"0x%llx\",\"msi_vectors\":%lu,"
           "\"driver_version\":%lu,\"smoke_passed\":%s,\"soc_hw\":\"0x%08lx\","
           "\"mhi_ctrl\":\"0x%08lx\",\"mhi_status\":\"0x%08lx\","
           "\"bhi_ee\":\"0x%08lx\",\"bhi_errcode\":\"0x%08lx\"}\n",
           wedged ? "wedged" : "ready",
           reason,
           (unsigned)pi.VendorId, (unsigned)pi.DeviceId,
           (unsigned)pi.SubsysVendorId, (unsigned)pi.SubsysDeviceId,
           (unsigned long long)pi.Bar0Phys, (unsigned long)pi.MsiVectorCount,
           (unsigned long)pi.DriverVersion,
           (pi.Flags & WCNMON_PCI_FLAG_SMOKE_PASSED) ? "true" : "false",
           (unsigned long)live_soc_hw,
           (unsigned long)live_mhi_ctrl,
           (unsigned long)live_mhi_status,
           (unsigned long)live_bhi_ee,
           (unsigned long)live_bhi_err);
    return wedged ? 4 : 0;
}

static int run_flr_reset(void)
{
    HANDLE h = CreateFileW(L"\\\\.\\WcnMon", GENERIC_READ | GENERIC_WRITE,
                           0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("{\"status\":\"error\",\"error\":\"CreateFileW failed\",\"gle\":%lu}\n",
               (unsigned long)GetLastError());
        return 3;
    }

    WCNMON_FLR_RESULT res;
    DWORD bytes = 0U;
    memset(&res, 0, sizeof(res));
    BOOL ok = DeviceIoControl(h, IOCTL_WCNMON_FLR_RESET,
                              NULL, 0U, &res, (DWORD)sizeof(res), &bytes, NULL);
    DWORD gle = GetLastError();
    CloseHandle(h);

    if (!ok) {
        printf("{\"status\":\"error\",\"error\":\"IOCTL_WCNMON_FLR_RESET failed\",\"gle\":%lu}\n",
               (unsigned long)gle);
        return 1;
    }

    bool clean = (res.NtStatus >= 0) &&
                 (res.MhiCtrl != 0xFFFFFFFFUL) &&
                 ((res.MhiCtrl & MHI_CTRL_RESET_MASK) == 0U) &&
                 (res.BhiErrCode == 0U);
    printf("{\"status\":\"%s\",\"method\":%lu,\"supported_reset_types\":\"0x%08lx\","
           "\"nt_status\":\"0x%08lx\",\"soc_hw\":\"0x%08lx\",\"mhi_ctrl\":\"0x%08lx\","
           "\"mhi_status\":\"0x%08lx\",\"bhi_ee\":\"0x%08lx\",\"bhi_errcode\":\"0x%08lx\"}\n",
           clean ? "ok" : "wedged",
           (unsigned long)res.MethodUsed,
           (unsigned long)res.SupportedResetTypes,
           (unsigned long)res.NtStatus,
           (unsigned long)res.SocHwVersion,
           (unsigned long)res.MhiCtrl,
           (unsigned long)res.MhiStatus,
           (unsigned long)res.BhiExecEnv,
           (unsigned long)res.BhiErrCode);
    return clean ? 0 : 4;
}

static void cmd_handle_line(wcn_tx_ctx_t *tx, char *line)
{
    size_t L = strlen(line);
    while (L > 0U && (line[L - 1U] == '\r' || line[L - 1U] == '\n' || line[L - 1U] == ' '))
        line[--L] = 0;
    if (L == 0U)
        return;

    if (strncmp(line, "TX ", 3) == 0) {
        static uint8_t frame[2048];
        uint32_t n = wcn_tx_parse_hex(line + 3, frame, (uint32_t)sizeof(frame));
        if (n == 0U) {
            M3PRINT("TXERR parse\n");
            return;
        }
        if (wcn_tx_send_wmi_async(tx, frame, n)) {
            M3PRINT("TXOK %u\n", n);
        } else {
            M3PRINT("TXERR send\n");
        }
    } else if (strcmp(line, "QUIT") == 0) {
        g_stop_requested = 1;
        M3PRINT("QUIT\n");
    }
}

#define CMD_MAX_PER_POLL 8U

static void cmd_drain(wcn_tx_ctx_t *tx)
{
    static char     acc[16384];
    static uint32_t acc_len = 0U;
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD  n = 0U;
    uint32_t start = 0U, i, handled = 0U;

    if (!g_cmd_mode || h == INVALID_HANDLE_VALUE || h == NULL)
        return;

    /* Bounded read: never drop buffered commands; leave remaining data in OS pipe
     * so backpressure naturally throttles the producer. */
    while (acc_len + 1U < sizeof(acc) && stdin_ready()) {
        DWORD space = (DWORD)(sizeof(acc) - 1U - acc_len);
        DWORD to_read = (space < 2048U) ? space : 2048U;
        if (!ReadFile(h, acc + acc_len, to_read, &n, NULL) || n == 0U)
            break;
        acc_len += n;
    }

    for (i = 0U; i < acc_len; i++) {
        if (acc[i] == '\n') {
            acc[i] = 0;
            cmd_handle_line(tx, acc + start);
            start = i + 1U;
            handled++;
            if (g_stop_requested || (tx && tx->mhi && tx->mhi->fatal_error))
                break;
            if (handled >= CMD_MAX_PER_POLL)
                break;
        }
    }
    if (start > 0U) {
        memmove(acc, acc + start, acc_len - start);
        acc_len -= start;
    }
}

static void on_rx_frame(void *ctx, const wcn_dp_rx_frame_t *frame)
{
    capture_state_t *st = (capture_state_t *)ctx;
    uint16_t fc;
    uint8_t type, sub;

    if (!st || !frame || !frame->mpdu || frame->mpdu_len < 10U)
        return;

    if (st->pcap) {
        (void)wcn_pcapng_write_frame(st->pcap, frame);
        if (st->pcap->peer_closed)
            st->pipe_closed = true;
    }

    fc   = (uint16_t)frame->mpdu[0] | ((uint16_t)frame->mpdu[1] << 8);
    type = (uint8_t)((fc >> 2) & 0x3U);
    sub  = (uint8_t)((fc >> 4) & 0xFU);

    st->total_frames++;
    st->total_bytes += frame->mpdu_len;
    if (frame->fcs_err)
        st->fcs_err_frames++;

    if (type == 0) {
        st->mgmt_frames++;
        if (sub == 8) st->beacon_frames++;
        else if (sub == 4 || sub == 5) st->probe_frames++;
    } else if (type == 1) {
        st->ctrl_frames++;
    } else if (type == 2) {
        st->data_frames++;
    }

    if (st->total_frames <= st->print_limit) {
        const wcn_dp_ppdu_info_t *pi = frame->ppdu;
        int rssi = (pi && pi->rssi_valid) ? (int)pi->rssi_dbm : 0;
        uint16_t freq = pi ? pi->freq_mhz : 0;
        const char *pt = pi ? pkt_type_name(pi->pkt_type) : "?";
        char ssid[40] = "";

        if (type == 0 && (sub == 8 || sub == 5) && frame->mpdu_len > 36U)
            extract_beacon_ssid(frame->mpdu, frame->mpdu_len, ssid, sizeof(ssid));

        if (frame->mpdu_len >= 24U) {
            const uint8_t *a1 = frame->mpdu + 4;
            const uint8_t *a2 = frame->mpdu + 10;
            const uint8_t *a3 = frame->mpdu + 16;
            M3PRINT("  [%5llu ms] #%04llu %-10s %4uB %4uMHz %4ddBm %-4s "
                   "A1=%02x:%02x:%02x:%02x:%02x:%02x A2=%02x:%02x:%02x:%02x:%02x:%02x "
                   "A3=%02x:%02x:%02x:%02x:%02x:%02x%s%s%s\n",
                   wcn_elapsed_ms(st->mhi), st->total_frames,
                   dot11_subtype_name(type, sub), frame->mpdu_len, freq, rssi, pt,
                   a1[0], a1[1], a1[2], a1[3], a1[4], a1[5],
                   a2[0], a2[1], a2[2], a2[3], a2[4], a2[5],
                   a3[0], a3[1], a3[2], a3[3], a3[4], a3[5],
                   ssid[0] ? " SSID=\"" : "", ssid, ssid[0] ? "\"" : "");
        } else {
            const uint8_t *a1 = frame->mpdu + 4;
            M3PRINT("  [%5llu ms] #%04llu %-10s %4uB %4uMHz %4ddBm %-4s "
                   "RA=%02x:%02x:%02x:%02x:%02x:%02x%s\n",
                   wcn_elapsed_ms(st->mhi), st->total_frames,
                   dot11_subtype_name(type, sub), frame->mpdu_len, freq, rssi, pt,
                   a1[0], a1[1], a1[2], a1[3], a1[4], a1[5],
                   frame->fcs_err ? " [BADFCS]" : "");
        }
    }
}

static bool resolve_channel_params(uint32_t chan, uint32_t freq_override, uint32_t bw,
                                   uint32_t *out_mhz, uint32_t *out_cf1,
                                   uint32_t *out_phymode, uint32_t *out_flags)
{
    uint32_t mhz = freq_override;
    uint32_t cf1 = 0;
    uint32_t phymode = 0;
    uint32_t flags = WCN_WMI_CHAN_INFO_PASSIVE;

    if (mhz == 0) {
        if (chan >= 1U && chan <= 13U) {
            mhz = 2407U + chan * 5U;
        } else if (chan == 14U) {
            mhz = 2484U;
        } else if (chan >= 36U && chan <= 177U) {
            mhz = 5000U + chan * 5U;
        } else {
            fprintf(stderr, "ERR: unsupported --chan %u (use 1..14, 36..177, or --freq <MHz>)\n", chan);
            return false;
        }
    }

    if (mhz >= 2412U && mhz <= 2484U) {
        if (bw == 20U) {
            cf1 = mhz;
            phymode = WCN_WMI_MODE_11BE_EHT20_2G;
        } else if (bw == 40U) {
            cf1 = (mhz <= 2442U) ? (mhz + 10U) : (mhz - 10U);
            phymode = WCN_WMI_MODE_11BE_EHT40_2G;
        } else {
            fprintf(stderr, "ERR: 2.4 GHz supports only --bw 20 or 40\n");
            return false;
        }
    } else if (mhz >= 5180U && mhz <= 5885U) {
        /* DFS channels 52..144 (5260..5720 MHz) */
        if (mhz >= 5260U && mhz <= 5720U)
            flags |= WCN_WMI_CHAN_INFO_DFS;
        if (bw == 20U) {
            cf1 = mhz;
            phymode = WCN_WMI_MODE_11BE_EHT20;
        } else if (bw == 40U) {
            uint32_t base = (mhz >= 5745U) ? 5745U : 5180U;
            uint32_t idx  = (mhz - base) / 20U;
            cf1 = base + (idx & ~1U) * 20U + 10U;
            phymode = WCN_WMI_MODE_11BE_EHT40;
        } else if (bw == 80U) {
            uint32_t base = (mhz >= 5745U) ? 5745U : 5180U;
            uint32_t idx  = (mhz - base) / 20U;
            cf1 = base + (idx & ~3U) * 20U + 30U;
            phymode = WCN_WMI_MODE_11BE_EHT80;
        } else if (bw == 160U) {
            cf1 = (mhz < 5480U) ? 5250U : 5570U;
            phymode = WCN_WMI_MODE_11BE_EHT160;
        } else {
            fprintf(stderr, "ERR: 5 GHz supports --bw 20/40/80/160\n");
            return false;
        }
    } else if (mhz >= 5955U && mhz <= 7115U) {
        if (bw == 20U) {
            cf1 = mhz;
            phymode = WCN_WMI_MODE_11BE_EHT20;
        } else if (bw == 40U) {
            uint32_t idx = (mhz - 5955U) / 20U;
            cf1 = 5955U + (idx & ~1U) * 20U + 10U;
            phymode = WCN_WMI_MODE_11BE_EHT40;
        } else if (bw == 80U) {
            uint32_t idx = (mhz - 5955U) / 20U;
            cf1 = 5955U + (idx & ~3U) * 20U + 30U;
            phymode = WCN_WMI_MODE_11BE_EHT80;
        } else if (bw == 160U) {
            uint32_t idx = (mhz - 5955U) / 20U;
            cf1 = 5955U + (idx & ~7U) * 20U + 70U;
            phymode = WCN_WMI_MODE_11BE_EHT160;
        } else {
            fprintf(stderr, "ERR: 6 GHz supports --bw 20/40/80/160\n");
            return false;
        }
    } else {
        fprintf(stderr, "ERR: unsupported frequency %u MHz\n", mhz);
        return false;
    }

    *out_mhz     = mhz;
    *out_cf1     = cf1;
    *out_phymode = phymode;
    *out_flags   = flags;
    return true;
}

/* M4.2: monitor VDEV channel hop:
 *   VDEV_STOP -> VDEV_DOWN -> VDEV_START(new chan) -> VDEV_UP -> retune + filters.
 * Matches ath12k mac.c monitor channel-switch order (no VDEV_RESTART, no
 * VDEV_DELETE/CREATE). */
static bool do_channel_hop(wcn_htc_wmi_ctx_t *hw, wcn_dp_ctx_t *dp, uint32_t vdev_id,
                           uint32_t chan, uint32_t bw,
                           uint32_t *io_mhz, uint32_t *io_cf1,
                           uint32_t *io_phymode, uint32_t *io_flags,
                           uint32_t *io_mac_id)
{
    uint32_t mhz = 0U, cf1 = 0U, phymode = 0U, flags = 0U, mac_id = 0U;
    uint32_t streams = hw->wmi.num_rf_chains ? hw->wmi.num_rf_chains : 2U;

    if (!resolve_channel_params(chan, 0U, bw, &mhz, &cf1, &phymode, &flags))
        return false;

    if (!wcn_wmi_vdev_stop(hw, vdev_id)) {
        fprintf(stderr, "ERR: hop ch %u: VDEV_STOP failed\n", chan);
        return false;
    }
    (void)wcn_wmi_vdev_down(hw, vdev_id);
    if (!wcn_wmi_vdev_start(hw, vdev_id, mhz, cf1, 0U, phymode, flags,
                            streams, streams, &mac_id)) {
        fprintf(stderr, "ERR: hop ch %u: VDEV_START failed\n", chan);
        return false;
    }
    if (!wcn_wmi_vdev_up(hw, vdev_id, hw->wmi.mac_addr)) {
        fprintf(stderr, "ERR: hop ch %u: VDEV_UP failed\n", chan);
        return false;
    }
    wcn_dp_set_tuned_freq(dp, mhz);
    if (!wcn_dp_mon_config_filters(dp, true))
        fprintf(stderr, "WARN: hop ch %u: monitor filter re-config failed\n", chan);

    if (io_mhz)     *io_mhz = mhz;
    if (io_cf1)     *io_cf1 = cf1;
    if (io_phymode) *io_phymode = phymode;
    if (io_flags)   *io_flags = flags;
    if (io_mac_id)  *io_mac_id = mac_id;

    M3PRINT("[%5llu ms] HOP -> ch %u (%u MHz cf1=%u bw=%u mode=%u) mac_id=%u\n",
            wcn_elapsed_ms(hw->mhi), chan, mhz, cf1, bw, phymode, mac_id);
    return true;
}

static void print_msi_summary(const wcn_mhi_ctx_t *mhi)
{
    M3PRINT("  MSI total fired : %llu (", mhi->irq_total_fired);
    bool first = true;
    for (uint32_t i = 0; i < WCNMON_MAX_MSI_VECTORS; i++) {
        if (mhi->irq_counts[i] != 0) {
            M3PRINT("%svec[%u]=%lu", first ? "" : ", ", i, mhi->irq_counts[i]);
            first = false;
        }
    }
    if (first)
        M3PRINT("none");
    M3PRINT(")\n");
}

/* ---- M5 extension: multi-frame TX script (auth -> assoc -> EAPOL -> ...) ----
 * One frame per line:   [<delay_ms>|]<hex bytes>
 * delay_ms (default 200) = wait AFTER this frame before the next one is sent.
 * A line starting with '#' is a comment. */
#define TX_SCRIPT_MAX_FRAMES 16U

static uint32_t load_tx_script(const char *path,
                               uint8_t (*buf)[WCN_DP_TX_BUF_SIZE],
                               uint32_t *delays, uint32_t *lens,
                               uint32_t max_frames)
{
    FILE    *f;
    char     line[3U * WCN_DP_TX_BUF_SIZE];
    uint32_t n = 0U;

    f = fopen(path, "r");
    if (f == NULL) {
        fprintf(stderr, "ERR: cannot open TX script '%s'\n", path);
        return 0U;
    }
    while (fgets(line, (int)sizeof(line), f) != NULL && n < max_frames) {
        char    *p = line;
        char    *sep;
        uint32_t d = 200U;
        uint32_t l;

        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || *p == '\r' || *p == '\n' || *p == '\0')
            continue;
        sep = strchr(p, '|');
        if (sep != NULL) {
            *sep = '\0';
            d = (uint32_t)strtoul(p, NULL, 10);
            p = sep + 1;
        }
        l = wcn_tx_parse_hex(p, buf[n], WCN_DP_TX_BUF_SIZE);
        if (l == 0U) {
            fprintf(stderr, "ERR: bad hex in TX script at entry %u\n", n + 1U);
            continue;
        }
        delays[n] = (d == 0U) ? 1U : d;
        lens[n]   = l;
        n++;
    }
    fclose(f);
    return n;
}

int main(int argc, char **argv)
{
    const char *fw_dir   = ".\\firmware";
    const char *out_path = ".\\logs\\m3_capture.pcapng";
    uint32_t chan        = 1U;
    uint32_t freq_arg    = 0U;
    uint32_t bw          = 20U;
    uint32_t duration_s  = 5U;
    uint32_t max_pkts    = 0U;
    uint32_t print_limit = 20U;
    bool     verbose     = false;
    bool     skip_reset  = false;
    bool     chan_explicit = false;

    /* M4.1 / M4.2 / M5 options */
    const char *pipe_path = NULL;
    const char *json_path = NULL;
    uint32_t hop_chans[32];
    uint32_t hop_count    = 0U;
    uint32_t hop_ms       = 500U;
    const char *tx_mode   = "wmi";
    const char *tx_probe  = NULL;
    const char *tx_beacon = NULL;
    const char *tx_raw    = NULL;
    uint32_t tx_count     = 0U;
    uint32_t tx_interval  = 100U;
    bool     tx_enabled   = false;
    bool     use_tcl      = false;
    HANDLE   stdout_raw   = INVALID_HANDLE_VALUE;
    uint8_t  tx_frame[WCN_DP_TX_BUF_SIZE];
    uint32_t tx_frame_len = 0U;
    static uint8_t tx_script_buf[TX_SCRIPT_MAX_FRAMES][WCN_DP_TX_BUF_SIZE];
    uint32_t tx_script_len[TX_SCRIPT_MAX_FRAMES]   = { 0 };
    uint32_t tx_script_delay[TX_SCRIPT_MAX_FRAMES] = { 0 };
    uint32_t tx_script_cnt = 0U;
    uint32_t tx_seq        = 0U;
    const char *tx_script  = NULL;

    uint32_t mhz = 0, cf1 = 0, phymode = 0, chan_flags = 0;
    uint32_t active_mac_id = 0;
    const uint32_t MON_VDEV_ID = 0U;
    const uint32_t TX_VDEV_ID  = 1U;
    uint8_t  tx_vdev_mac[6] = { 0 };
    uint8_t  ap_bssid[6]   = { 0 };

    char amss_path[512];
    char board2_path[512];
    char m3_path[512];

    wcn_mhi_ctx_t     mhi;
    wcn_qmi_ctx_t     qmi;
    wcn_ce_ctx_t      ce;
    wcn_htc_wmi_ctx_t hw;
    wcn_dp_ctx_t      dp;
    wcn_pcapng_t      pcap;
    capture_state_t   cap;
    wcn_tx_ctx_t      tx;

    bool mhi_booted        = false;
    bool ce_allocated      = false;
    bool dp_allocated      = false;
    bool tx_inited         = false;
    bool wlan_mode_started = false;
    bool vdev_created      = false;
    bool vdev_started      = false;
    bool tx_vdev_created   = false;
    bool tx_vdev_started   = false;
    bool tx_peer_created   = false;
    bool mon_filters_on    = false;
    bool pcap_open         = false;
    bool ok                = false;
    int  exit_code         = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--skip-init-reset") == 0) {
            skip_reset = true;
        } else if (strcmp(argv[i], "--chan") == 0 && i + 1 < argc) {
            chan = (uint32_t)strtoul(argv[++i], NULL, 0);
            chan_explicit = true;
        } else if (strcmp(argv[i], "--freq") == 0 && i + 1 < argc) {
            freq_arg = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--bw") == 0 && i + 1 < argc) {
            bw = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            duration_s = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--max-pkts") == 0 && i + 1 < argc) {
            max_pkts = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--print-limit") == 0 && i + 1 < argc) {
            print_limit = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) {
            fw_dir = argv[++i];
        } else if (strcmp(argv[i], "--hop") == 0 && i + 1 < argc) {
            char *q = argv[++i];
            hop_count = 0U;
            while (*q && hop_count < 32U) {
                char *endp = NULL;
                unsigned long v = strtoul(q, &endp, 10);
                if (endp == q)
                    break;
                hop_chans[hop_count++] = (uint32_t)v;
                q = endp;
                while (*q == ',' || *q == ' ')
                    q++;
            }
            if (hop_count == 0U) {
                fprintf(stderr, "ERR: --hop needs a comma-separated channel list (e.g. 1,6,11,36)\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--hop-ms") == 0 && i + 1 < argc) {
            hop_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
            if (hop_ms < 50U)
                hop_ms = 50U;
        } else if (strcmp(argv[i], "--pipe") == 0 && i + 1 < argc) {
            pipe_path = argv[++i];
        } else if (strcmp(argv[i], "--tx-mode") == 0 && i + 1 < argc) {
            tx_mode = argv[++i];
        } else if (strcmp(argv[i], "--tx-probe") == 0 && i + 1 < argc) {
            tx_probe = argv[++i];
        } else if (strcmp(argv[i], "--tx-beacon") == 0 && i + 1 < argc) {
            tx_beacon = argv[++i];
        } else if (strcmp(argv[i], "--tx-raw") == 0 && i + 1 < argc) {
            tx_raw = argv[++i];
        } else if (strcmp(argv[i], "--tx-script") == 0 && i + 1 < argc) {
            tx_script = argv[++i];
        } else if (strcmp(argv[i], "--bssid") == 0 && i + 1 < argc) {
            unsigned v0 = 0U, v1 = 0U, v2 = 0U, v3 = 0U, v4 = 0U, v5 = 0U;
            if (sscanf(argv[++i], "%x:%x:%x:%x:%x:%x", &v0, &v1, &v2, &v3, &v4, &v5) == 6) {
                ap_bssid[0] = (uint8_t)v0; ap_bssid[1] = (uint8_t)v1; ap_bssid[2] = (uint8_t)v2;
                ap_bssid[3] = (uint8_t)v3; ap_bssid[4] = (uint8_t)v4; ap_bssid[5] = (uint8_t)v5;
            }
        } else if (strcmp(argv[i], "--check") == 0) {
            return run_preflight_check();
        } else if (strcmp(argv[i], "--flr") == 0) {
            return run_flr_reset();
        } else if (strcmp(argv[i], "--watch-stdin") == 0) {
            g_watch_stdin = true;
        } else if (strcmp(argv[i], "--json-summary") == 0 && i + 1 < argc) {
            json_path = argv[++i];
        } else if (strcmp(argv[i], "--cmd") == 0) {
            g_cmd_mode = true;
            g_watch_stdin = true;
        } else if (strcmp(argv[i], "--tx-count") == 0 && i + 1 < argc) {
            tx_count = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--tx-interval") == 0 && i + 1 < argc) {
            tx_interval = (uint32_t)strtoul(argv[++i], NULL, 0);
            if (tx_interval == 0U)
                tx_interval = 100U;
        } else {
            fprintf(stderr,
                    "Usage: m3_monitor.exe [--chan <ch>] [--freq <MHz>] [--bw <20|40|80|160>]\n"
                    "                      [--duration <sec|0=infinite>] [--max-pkts <N>]\n"
                    "                      [--print-limit <N>] [--out <file.pcapng>]\n"
                    "                      [--pipe <\\\\.\\pipe\\name | ->]\n"
                    "                      [--hop <ch1,ch2,...>] [--hop-ms <ms>]\n"
                    "                      [--tx-mode <wmi|tcl>] [--tx-probe <ssid>]\n"
                    "                      [--tx-beacon <ssid>] [--tx-raw <hex>]\n"
                    "                      [--tx-script <file>] [--bssid <aa:bb:..>] [--cmd]\n"
                    "                      [--watch-stdin] [--json-summary <file.json>] [--check] [--flr]\n"
                    "                      [--tx-count <N>] [--tx-interval <ms>]\n"
                    "                      [--fw-dir <dir>] [--verbose]\n");
            return 2;
        }
    }

    if (strcmp(tx_mode, "tcl") == 0)
        use_tcl = true;
    else if (strcmp(tx_mode, "wmi") != 0) {
        fprintf(stderr, "ERR: --tx-mode must be wmi or tcl\n");
        return 2;
    }
    if (tx_probe || tx_beacon || tx_raw || tx_script || g_cmd_mode)
        tx_enabled = true;
    if (tx_enabled && tx_count == 0U)
        tx_count = 5U;
    if (hop_count > 0U && !chan_explicit && freq_arg == 0U)
        chan = hop_chans[0];

    if (!resolve_channel_params(chan, freq_arg, bw, &mhz, &cf1, &phymode, &chan_flags))
        return 2;

    snprintf(amss_path,   sizeof(amss_path),   "%s\\amss.bin",    fw_dir);
    snprintf(board2_path, sizeof(board2_path), "%s\\board-2.bin", fw_dir);
    snprintf(m3_path,     sizeof(m3_path),     "%s\\m3.bin",      fw_dir);

    /* M4.1: "--pipe -" -> duplicate raw stdout fd in binary mode BEFORE redirecting stdout to stderr */
    if (pipe_path && strcmp(pipe_path, "-") == 0) {
        int raw_fd = _dup(_fileno(stdout));
        if (raw_fd < 0) {
            fprintf(stderr, "ERR: failed to dup stdout for --pipe -\n");
            return 1;
        }
        (void)_setmode(raw_fd, _O_BINARY);
        stdout_raw = (HANDLE)_get_osfhandle(raw_fd);
        (void)_dup2(_fileno(stderr), _fileno(stdout));
        g_log = stderr;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    M3PRINT("=============================================================\n");
    M3PRINT(" WCN7850 M3 Live 802.11 Monitor Capture -> Radiotap PCAPNG\n");
    M3PRINT("=============================================================\n");
    M3PRINT("  Target   : %u MHz (cf1=%u MHz, bw=%u MHz, mode=%u, flags=0x%x)\n",
           mhz, cf1, bw, phymode, chan_flags);
    if (duration_s == 0U)
        M3PRINT("  Duration : infinite (until Ctrl+C or pipe close) (max_pkts=%u)\n", max_pkts);
    else
        M3PRINT("  Duration : %u s (max_pkts=%u)\n", duration_s, max_pkts);
    if (hop_count > 0U) {
        M3PRINT("  Hop      : %u channels, %u ms/channel (first=%u)\n",
                hop_count, hop_ms, hop_chans[0]);
    }
    if (tx_enabled) {
        M3PRINT("  TX       : mode=%s count=%u interval=%u ms frame=%s%s%s\n",
                use_tcl ? "tcl" : "wmi", tx_count, tx_interval,
                tx_probe ? "probe" : (tx_beacon ? "beacon" : "raw"),
                tx_probe ? " " : "", tx_probe ? tx_probe : "");
    }
    if (pipe_path)
        M3PRINT("  Output   : pipe %s\n\n", pipe_path);
    else
        M3PRINT("  PCAPNG   : %s\n\n", out_path);

    memset(&mhi,  0, sizeof(mhi));
    memset(&qmi,  0, sizeof(qmi));
    memset(&ce,   0, sizeof(ce));
    memset(&hw,   0, sizeof(hw));
    memset(&dp,   0, sizeof(dp));
    memset(&pcap, 0, sizeof(pcap));
    memset(&cap,  0, sizeof(cap));
    memset(&tx,   0, sizeof(tx));
    mhi.dev = INVALID_HANDLE_VALUE;

    if (pipe_path) {
        if (strcmp(pipe_path, "-") == 0) {
            if (!wcn_pcapng_open_handle(&pcap, stdout_raw, "wcnmon0"))
                return 1;
        } else {
            if (!wcn_pcapng_open_pipe(&pcap, pipe_path, "wcnmon0"))
                return 1;
        }
    } else {
        if (!wcn_pcapng_open(&pcap, out_path, "wcnmon0"))
            return 1;
    }
    pcap_open = true;

    /* 1. Open \\.\WcnMon and boot AMSS */
    if (!wcn_mhi_open(&mhi)) {
        exit_code = 3;
        goto cleanup;
    }

    if (!wcn_mhi_boot_amss(&mhi, amss_path, skip_reset, false)) {
        if (mhi.chip_wedged)
            exit_code = 4;
        goto cleanup_powerdown;
    }
    mhi_booted = true;

    /* 2. IPCR + QMI through FW_READY_IND */
    wcn_qmi_init(&qmi, &mhi, verbose);
    if (!wcn_mhi_start_ipcr(&mhi, wcn_qmi_ipcr_rx_cb, &qmi))
        goto cleanup_powerdown;

    if (!wcn_qmi_boot(&qmi, board2_path, m3_path, false))
        goto cleanup_powerdown;

    /* 3. Allocate CE DMA & build shadow_reg_v3[36] BEFORE QMI WLAN_CFG */
    if (!wcn_ce_alloc(&ce, &mhi, verbose))
        goto cleanup_powerdown;
    ce_allocated = true;

    /* 4. QMI WLAN_INI -> WLAN_CFG -> WLAN_MODE(MISSION) */
    if (!wcn_qmi_wlan_ini_send(&qmi))
        goto cleanup_powerdown;

    {
        uint32_t tgt_cnt = 0, svc_cnt = 0;
        const wcn_qmi_ce_tgt_cfg_t *tgt_cfg = wcn_ce_get_wcn7850_tgt_cfg(&tgt_cnt);
        const wcn_qmi_ce_svc_cfg_t *svc_map = wcn_ce_get_wcn7850_svc_map(&svc_cnt);
        if (!wcn_qmi_wlan_cfg_send(&qmi, tgt_cfg, tgt_cnt, svc_map, svc_cnt,
                                   ce.shadow_reg_v3, ce.shadow_reg_v3_len))
            goto cleanup_powerdown;
    }

    if (!wcn_qmi_wlan_mode_send(&qmi, WCN_QMI_FW_MODE_MISSION))
        goto cleanup_powerdown;
    wlan_mode_started = true;

    /* 5. CE hardware init + DP rings/WBM/REO/CMEM alloc & init BEFORE WMI_INIT */
    wcn_htc_wmi_init(&hw, &mhi, &ce, verbose);
    if (!wcn_ce_init_hw(&ce, wcn_htc_ce_rx_cb, &hw))
        goto cleanup_powerdown;
    if (!wcn_ce_post_rx_all(&ce))
        goto cleanup_powerdown;

    {
        uint32_t cmem_base = (qmi.target.dev_mem_count > 0)
                             ? (uint32_t)qmi.target.dev_mem[0].start : 0U;
        if (!wcn_dp_alloc_and_init(&dp, &mhi, &ce, &hw, cmem_base, verbose))
            goto cleanup_powerdown;
        dp_allocated = true;
    }

    /* 5.5 M5: TX module init (TCL bank 0 + DSCP-TID map + WMI frame DMA) */
    if (!wcn_tx_init(&tx, &mhi, &hw, &dp, tx_enabled ? TX_VDEV_ID : MON_VDEV_ID, verbose))
        goto cleanup_powerdown;
    tx_inited = true;

    /* 6. HTC + WMI bringup (with DP CC & REO HW setup right before WMI_INIT_CMD) */
    if (!wcn_htc_wmi_bringup_ex(&hw, true, true, wcn_dp_pre_wmi_init_cb, &dp))
        goto cleanup_powerdown;

    /* 7. DP HTT ring setup (6x SRING_SETUP + 2x Stage-A RX_RING_SEL_CFG) */
    if (!wcn_dp_htt_setup(&dp))
        goto cleanup_powerdown;

    /* 8. Standard post-ready WMI PDEV params (pdev_id = 0 on WCN7850) */
    {
        uint32_t chains = hw.wmi.num_rf_chains ? hw.wmi.num_rf_chains : 2U;
        uint32_t cmask  = (chains >= 32U) ? 0xFFFFFFFFUL : ((1UL << chains) - 1UL);
        if (!wcn_wmi_pdev_set_param(&hw, 0U, WCN_WMI_PDEV_PARAM_PMF_QOS, 1U) ||
            !wcn_wmi_pdev_set_param(&hw, 0U, WCN_WMI_PDEV_PARAM_DYNAMIC_BW, 1U) ||
            !wcn_wmi_pdev_set_param(&hw, 0U, WCN_WMI_PDEV_PARAM_ARP_AC_OVERRIDE, 0U) ||
            !wcn_wmi_pdev_set_param(&hw, 0U, WCN_WMI_PDEV_PARAM_MESH_MCAST_ENABLE, 1U) ||
            !wcn_wmi_pdev_set_param(&hw, 0U, WCN_WMI_PDEV_PARAM_TX_CHAIN_MASK, cmask) ||
            !wcn_wmi_pdev_set_param(&hw, 0U, WCN_WMI_PDEV_PARAM_RX_CHAIN_MASK, cmask))
            goto cleanup_powerdown;
        M3PRINT("[%5llu ms] WMI PDEV params configured (pdev=0 chainmask=0x%x)\n",
               wcn_elapsed_ms(&mhi), cmask);
    }

    /* 9. Create & configure Monitor VDEV (vdev_id=0, pdev_id=0, no self-peer!) */
    {
        uint32_t streams = hw.wmi.num_rf_chains ? hw.wmi.num_rf_chains : 2U;
        if (!wcn_wmi_vdev_create(&hw, MON_VDEV_ID, WCN_WMI_VDEV_TYPE_MONITOR,
                                 WCN_WMI_VDEV_SUBTYPE_NONE, hw.wmi.mac_addr,
                                 0U, streams, streams))
            goto cleanup_powerdown;
        vdev_created = true;

        if (!wcn_wmi_vdev_set_param(&hw, MON_VDEV_ID, WCN_WMI_VDEV_PARAM_TX_ENCAP_TYPE,
                                    WCN_WMI_TXRX_NATIVE_WIFI) ||
            !wcn_wmi_vdev_set_param(&hw, MON_VDEV_ID, WCN_WMI_VDEV_PARAM_RX_DECAP_TYPE,
                                    WCN_WMI_TXRX_NATIVE_WIFI) ||
            !wcn_wmi_vdev_set_param(&hw, MON_VDEV_ID, WCN_WMI_VDEV_PARAM_NSS, streams) ||
            !wcn_wmi_vdev_set_param(&hw, MON_VDEV_ID, WCN_WMI_VDEV_PARAM_RTS_THRESHOLD,
                                    0xFFFFFFFFUL))
            goto cleanup_powerdown;

        if (!wcn_wmi_vdev_start(&hw, MON_VDEV_ID, mhz, cf1, 0U, phymode, chan_flags,
                                streams, streams, &active_mac_id))
            goto cleanup_powerdown;
        vdev_started = true;

        if (!wcn_wmi_vdev_up(&hw, MON_VDEV_ID, hw.wmi.mac_addr))
            goto cleanup_powerdown;

        /* 9b. M5: Companion STA TX VDEV (vdev_id=1 + self-peer, no AP TBTT) */
        if (tx_enabled) {
            uint32_t tx_chan_flags = (chan_flags & WCN_WMI_CHAN_INFO_DFS)
                                     ? chan_flags
                                     : (chan_flags & ~WCN_WMI_CHAN_INFO_PASSIVE);
            uint32_t tx_mac_id = active_mac_id;
            memcpy(tx_vdev_mac, hw.wmi.mac_addr, 6U);
            tx_vdev_mac[0] |= 0x02U; /* locally administered distinct MAC */

            if (!wcn_wmi_vdev_create(&hw, TX_VDEV_ID, WCN_WMI_VDEV_TYPE_STA,
                                     WCN_WMI_VDEV_SUBTYPE_NONE, tx_vdev_mac,
                                     0U, streams, streams))
                goto cleanup_powerdown;
            tx_vdev_created = true;

            if (!wcn_wmi_vdev_set_param(&hw, TX_VDEV_ID, WCN_WMI_VDEV_PARAM_TX_ENCAP_TYPE,
                                        use_tcl ? WCN_WMI_TXRX_RAW : WCN_WMI_TXRX_NATIVE_WIFI) ||
                !wcn_wmi_vdev_set_param(&hw, TX_VDEV_ID, WCN_WMI_VDEV_PARAM_RX_DECAP_TYPE,
                                        WCN_WMI_TXRX_NATIVE_WIFI) ||
                !wcn_wmi_vdev_set_param(&hw, TX_VDEV_ID, WCN_WMI_VDEV_PARAM_NSS, streams))
                goto cleanup_powerdown;

            if (!wcn_wmi_vdev_start(&hw, TX_VDEV_ID, mhz, cf1, 0U, phymode, tx_chan_flags,
                                    streams, streams, &tx_mac_id))
                goto cleanup_powerdown;
            tx_vdev_started = true;
            active_mac_id = tx_mac_id;
        }
    }

    /* 9.5 M5: TX target state + build the requested test frame */
    if (tx_inited)
        wcn_tx_set_freq(&tx, mhz, active_mac_id);
    if (tx_enabled) {
        if (tx_probe)
            tx_frame_len = wcn_tx_build_probe_req(tx_frame, (uint32_t)sizeof(tx_frame),
                                                  tx_vdev_mac, tx_probe);
        else if (tx_beacon)
            tx_frame_len = wcn_tx_build_beacon(tx_frame, (uint32_t)sizeof(tx_frame),
                                               tx_vdev_mac, tx_beacon);
        else if (tx_raw)
            tx_frame_len = wcn_tx_parse_hex(tx_raw, tx_frame, (uint32_t)sizeof(tx_frame));
        else if (tx_script) {
            tx_script_cnt = load_tx_script(tx_script, tx_script_buf,
                                           tx_script_delay, tx_script_len,
                                           TX_SCRIPT_MAX_FRAMES);
            if (tx_script_cnt == 0U) {
                fprintf(stderr, "ERR: TX script produced no frames\n");
                goto cleanup_powerdown;
            }
            tx_frame_len = tx_script_len[0];
            M3PRINT("[%5llu ms] TX script loaded: %u frame(s) from %s\n",
                    wcn_elapsed_ms(&mhi), tx_script_cnt, tx_script);
        }
        if (tx_frame_len == 0U && !g_cmd_mode) {
            fprintf(stderr, "ERR: TX frame build failed\n");
            goto cleanup_powerdown;
        }
        M3PRINT("[%5llu ms] TX frame built: %u bytes (mode=%s count=%u interval=%u ms)\n",
                wcn_elapsed_ms(&mhi), tx_frame_len, use_tcl ? "tcl" : "wmi",
                tx_count, tx_interval);
    }

    /* 10. Enable HTT Monitor filters (4x Stage-B RX_RING_SEL_CFG) */
    wcn_dp_set_tuned_freq(&dp, mhz);
    if (!wcn_dp_mon_config_filters(&dp, true))
        goto cleanup_powerdown;
    mon_filters_on = true;

    /* 11. Live 802.11 capture loop (optional channel hop + TX) */
    if (duration_s == 0U)
        M3PRINT("\n[%5llu ms] >>> CAPTURING 802.11 FRAMES on %u MHz (%u MHz BW, mac_id=%u) until stopped...\n",
               wcn_elapsed_ms(&mhi), mhz, bw, active_mac_id);
    else
        M3PRINT("\n[%5llu ms] >>> CAPTURING 802.11 FRAMES on %u MHz (%u MHz BW, mac_id=%u) for %u s...\n",
               wcn_elapsed_ms(&mhi), mhz, bw, active_mac_id, duration_s);

    cap.mhi         = &mhi;
    cap.pcap        = &pcap;
    cap.print_limit = print_limit;
    cap.max_pkts    = max_pkts;

    {
        uint64_t end_ms      = (duration_s == 0U) ? 0ULL
                                                  : (wcn_now_ms() + (uint64_t)duration_s * 1000ULL);
        uint64_t next_hop_ms = wcn_now_ms() + (uint64_t)hop_ms;
        uint64_t next_tx_ms  = wcn_now_ms() + 100ULL;
        uint32_t hop_idx     = (hop_count > 1U && !chan_explicit && freq_arg == 0U) ? 1U : 0U;
        uint32_t tx_sent     = 0U;
        uint32_t hop_fail    = 0U;

        while (!g_stop_requested && (end_ms == 0ULL || wcn_now_ms() < end_ms)) {
            uint32_t n = wcn_dp_poll(&dp, on_rx_frame, &cap);
            wcn_htc_poll_once(&hw);
            if (tx_inited)
                (void)wcn_tx_poll(&tx);
            if (g_cmd_mode && tx_inited)
                cmd_drain(&tx);
            else if (g_watch_stdin)
                (void)stdin_ready();
            if (mhi.fatal_error) {
                fprintf(stderr, "[%5llu ms] ERR: fatal MHI error during capture!\n",
                        wcn_elapsed_ms(&mhi));
                goto cleanup_powerdown;
            }
            if (cap.pipe_closed) {
                M3PRINT("[%5llu ms] downstream pipe closed -> finishing\n",
                        wcn_elapsed_ms(&mhi));
                break;
            }
            if (max_pkts > 0 && cap.total_frames >= max_pkts)
                break;

            /* M4.2: periodic channel hop (STOP -> DOWN -> START -> UP -> filters) */
            if (hop_count > 0U && wcn_now_ms() >= next_hop_ms) {
                if (!do_channel_hop(&hw, &dp, MON_VDEV_ID, hop_chans[hop_idx], bw,
                                    &mhz, &cf1, &phymode, &chan_flags, &active_mac_id)) {
                    hop_fail++;
                }
                if (tx_inited)
                    wcn_tx_set_freq(&tx, mhz, active_mac_id);
                hop_idx     = (hop_idx + 1U) % hop_count;
                next_hop_ms = wcn_now_ms() + (uint64_t)hop_ms;
            }

            /* M5: sequential TX script (takes priority over repeat-one-frame) */
            if (tx_script_cnt > 0U) {
                if (tx_seq < tx_script_cnt && wcn_now_ms() >= next_tx_ms) {
                    bool sent = false;
                    if (tx_inited) {
                        if (use_tcl)
                            sent = wcn_tx_send_tcl(&tx, tx_script_buf[tx_seq],
                                                   tx_script_len[tx_seq]);
                        else
                            sent = wcn_tx_send_wmi(&tx, tx_script_buf[tx_seq],
                                                   tx_script_len[tx_seq]);
                    }
                    M3PRINT("[%5llu ms] TX script %u/%u len=%u %s\n",
                            wcn_elapsed_ms(&mhi), tx_seq + 1U, tx_script_cnt,
                            tx_script_len[tx_seq], sent ? "ok" : "FAIL");
                    next_tx_ms = wcn_now_ms() + (uint64_t)tx_script_delay[tx_seq];
                    tx_seq++;
                    tx_sent++;
                }
            } else if (tx_enabled && tx_frame_len > 0U && tx_sent < tx_count &&
                wcn_now_ms() >= next_tx_ms) {
                bool sent = false;
                if (tx_inited) {
                    if (use_tcl)
                        sent = wcn_tx_send_tcl(&tx, tx_frame, tx_frame_len);
                    else
                        sent = wcn_tx_send_wmi(&tx, tx_frame, tx_frame_len);
                }
                if (sent)
                    tx_sent++;
                else
                    tx_sent++; /* count failed attempts too - do not spin forever */
                next_tx_ms = wcn_now_ms() + (uint64_t)tx_interval;
            }

            if (n == 0U) {
                /* Wait up to 1 ms for any MSI vector (CE or MonStatus vec[8..9]) */
                wcn_mhi_poll(&mhi, 1U, false);
            }
        }
        if (hop_fail > 0U) {
            fprintf(stderr, "[%5llu ms] WARN: %u channel-hop failures\n",
                    wcn_elapsed_ms(&mhi), hop_fail);
        }
    }

    ok = (cap.total_frames > 0);
    if (ok)
        exit_code = 0;

    M3PRINT("\n-------------------------------------------------------------\n");
    M3PRINT(" M3 MONITOR CAPTURE SUMMARY (elapsed %llu ms)\n", wcn_elapsed_ms(&mhi));
    M3PRINT("-------------------------------------------------------------\n");
    M3PRINT("  Tuned Channel   : %u MHz (cf1=%u MHz, bw=%u MHz, active_mac_id=%u)\n",
           mhz, cf1, bw, active_mac_id);
    M3PRINT("  Factory MAC     : %02x:%02x:%02x:%02x:%02x:%02x\n",
           hw.wmi.mac_addr[0], hw.wmi.mac_addr[1], hw.wmi.mac_addr[2],
           hw.wmi.mac_addr[3], hw.wmi.mac_addr[4], hw.wmi.mac_addr[5]);
    M3PRINT("  Captured Frames : %llu total (%llu bytes, %llu FCS_ERR)\n",
           cap.total_frames, cap.total_bytes, cap.fcs_err_frames);
    M3PRINT("  Frame Breakdown : Mgmt=%llu (Beacon=%llu, Probe=%llu)  Ctrl=%llu  Data=%llu\n",
           cap.mgmt_frames, cap.beacon_frames, cap.probe_frames,
           cap.ctrl_frames, cap.data_frames);
    if (pipe_path)
        M3PRINT("  PCAPNG Output   : pipe %s (%llu pkts, %llu bytes)\n",
               pipe_path, pcap.pkts_written, pcap.bytes_written);
    else
        M3PRINT("  PCAPNG Output   : %s (%llu pkts, %llu bytes)\n",
               out_path, pcap.pkts_written, pcap.bytes_written);
    M3PRINT("  MonStatus LMAC0 : reaped=%llu ppdu_done=%llu no_dma=%llu\n",
           dp.stats.status_bufs_reaped[0], dp.stats.status_ppdu_done[0], dp.stats.status_no_dma[0]);
    M3PRINT("  MonStatus LMAC1 : reaped=%llu ppdu_done=%llu no_dma=%llu\n",
           dp.stats.status_bufs_reaped[1], dp.stats.status_ppdu_done[1], dp.stats.status_no_dma[1]);
    M3PRINT("  Dest Ring       : popped=%llu delivered=%llu dropped=%llu not_reaped=%llu resync=%llu bad_tag=%llu\n",
           dp.stats.dest_entries_popped, dp.stats.dest_mpdus_delivered,
           dp.stats.dest_mpdus_dropped, dp.stats.dest_not_reaped,
           dp.stats.dest_stuck_resyncs, dp.stats.dest_bad_tag);
    M3PRINT("  Pool Health     : rx_replenished=%llu link_returned=%llu wbm2sw3=%llu reo_exc=%llu reo_dst=%llu\n",
           dp.stats.rx_bufs_replenished, dp.stats.link_descs_returned,
           dp.stats.wbm2sw3_drained, dp.stats.reo_exc_drained, dp.stats.reo_dst_drained);
    M3PRINT("  WMI / HTT       : wmi_tx=%llu wmi_rx=%llu mgmt_wmi=%llu reg_ev=%llu htt_tx=%llu htt_rx=%llu\n",
           hw.wmi.wmi_tx_cmds, hw.wmi.wmi_rx_events, hw.wmi.mgmt_rx_events,
           hw.wmi.reg_chan_list_events, hw.wmi.htt_tx_msgs, hw.wmi.htt_rx_msgs);
    M3PRINT("  TX (M5)         : tx_submitted=%llu tx_completed=%llu tx_status_ok=%llu tx_status_err=%llu\n",
           tx.stats.submitted, tx.stats.completed, tx.stats.status_ok, tx.stats.status_err);
    M3PRINT("  TX detail       : submit_errors=%llu ring_full=%llu bp_waits=%llu stale=%llu (wmi_mgmt_compl_ev=%llu ok=%u err=%u)\n",
           tx.stats.submit_errors, tx.stats.ring_full,
           tx.stats.backpressure_waits, tx.stats.stale_reclaims,
           hw.wmi.mgmt_tx_compl_events, hw.wmi.mgmt_tx_compl_ok, hw.wmi.mgmt_tx_compl_err);
    print_msi_summary(&mhi);
    M3PRINT("-------------------------------------------------------------\n\n");

cleanup_powerdown:
    /* Strict teardown order:
     *   1. VDEV_STOP -> VDEV_DOWN -> HTT filter reset -> VDEV_DELETE
     *   2. QMI WLAN_MODE(OFF)
     *   3. MHI power-down & SoC reset to EE=PBL
     *   4. ONLY THEN free DP, CE, and QMI DMA!
     */
    if (tx_vdev_started && !mhi.fatal_error) {
        (void)wcn_wmi_vdev_stop(&hw, TX_VDEV_ID);
        (void)wcn_wmi_vdev_down(&hw, TX_VDEV_ID);
    }
    if (tx_peer_created && !mhi.fatal_error) {
        (void)wcn_wmi_peer_delete(&hw, TX_VDEV_ID, tx_vdev_mac);
    }
    if (tx_vdev_created && !mhi.fatal_error) {
        (void)wcn_wmi_vdev_delete(&hw, TX_VDEV_ID);
    }
    if (vdev_started && !mhi.fatal_error) {
        (void)wcn_wmi_vdev_stop(&hw, MON_VDEV_ID);
        (void)wcn_wmi_vdev_down(&hw, MON_VDEV_ID);
    }
    if (mon_filters_on && !mhi.fatal_error) {
        (void)wcn_dp_mon_config_filters(&dp, false);
    }
    if (vdev_created && !mhi.fatal_error) {
        (void)wcn_wmi_vdev_delete(&hw, MON_VDEV_ID);
    }
    if (wlan_mode_started) {
        if (!wcn_qmi_wlan_mode_send(&qmi, WCN_QMI_FW_MODE_OFF))
            fprintf(stderr, "[m3] warning: QMI WLAN_MODE(OFF) failed; proceeding to MHI reset\n");
    }
    if (mhi_booted || mhi.dev != INVALID_HANDLE_VALUE) {
        wcn_mhi_power_down(&mhi);
    }
    if (tx_inited)
        wcn_tx_free(&tx);
    if (dp_allocated)
        wcn_dp_free(&dp);
    if (ce_allocated)
        wcn_ce_free(&ce);
    wcn_qmi_free_dma(&qmi);

cleanup:
    wcn_mhi_close(&mhi);
    if (pcap_open) {
        if (!pcap.peer_closed)
            (void)wcn_pcapng_write_isb(&pcap, cap.total_frames, dp.stats.dest_mpdus_dropped);
        wcn_pcapng_close(&pcap);
    }

    M3PRINT("\n=============================================================\n");
    if (ok) {
        M3PRINT(" M3 RESULT: PASS (%llu live 802.11 frames captured to PCAPNG + clean reset)\n",
               cap.total_frames);
    } else if (mhi.chip_wedged) {
        M3PRINT(" M3 RESULT: CHIP_WEDGED (bhi_err=0x%08x; stop retrying and cold power-off PC)\n",
               mhi.last_bhi_errcode);
    } else {
        M3PRINT(" M3 RESULT: %s (captured=%llu; chip safely reset)\n",
               (vdev_started && !mhi.fatal_error) ? "NO_FRAMES" : "FAIL",
               cap.total_frames);
    }
    M3PRINT("=============================================================\n");
    if (json_path != NULL) {
        FILE *jf = fopen(json_path, "w");
        if (jf != NULL) {
            fprintf(jf,
                    "{\n"
                    "  \"ok\": %s,\n"
                    "  \"exit_code\": %d,\n"
                    "  \"elapsed_ms\": %llu,\n"
                    "  \"freq_mhz\": %u,\n"
                    "  \"bw_mhz\": %u,\n"
                    "  \"captured_frames\": %llu,\n"
                    "  \"captured_bytes\": %llu,\n"
                    "  \"fcs_err_frames\": %llu,\n"
                    "  \"dropped_frames\": %llu,\n"
                    "  \"tx_submitted\": %llu,\n"
                    "  \"tx_status_ok\": %llu,\n"
                    "  \"tx_status_err\": %llu,\n"
                    "  \"fatal_error\": %s\n"
                    "}\n",
                    ok ? "true" : "false",
                    ok ? 0 : exit_code,
                    (unsigned long long)(mhi_booted ? wcn_elapsed_ms(&mhi) : 0ULL),
                    (unsigned)mhz,
                    (unsigned)bw,
                    (unsigned long long)cap.total_frames,
                    (unsigned long long)cap.total_bytes,
                    (unsigned long long)cap.fcs_err_frames,
                    (unsigned long long)dp.stats.dest_mpdus_dropped,
                    (unsigned long long)tx.stats.submitted,
                    (unsigned long long)tx.stats.status_ok,
                    (unsigned long long)tx.stats.status_err,
                    mhi.fatal_error ? "true" : "false");
            fclose(jf);
        }
    }
    return ok ? 0 : exit_code;
}
