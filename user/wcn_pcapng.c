/* wcn_pcapng.c - PCAPNG (SHB + IDB + EPB) + IEEE 802.11 Radiotap writer
 *
 * M4.1: streaming support - plain file, Windows named pipe, or a raw Win32
 *       HANDLE (stdout for Wireshark extcap). In streaming mode every EPB is
 *       flushed and a broken pipe is reported via p->peer_closed.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "wcn_pcapng.h"
#include <string.h>

#define PCAPNG_BT_SHB                   0x0A0D0D0AUL
#define PCAPNG_BT_IDB                   0x00000001UL
#define PCAPNG_BT_EPB                   0x00000006UL
#define PCAPNG_BYTE_ORDER_MAGIC         0x1A2B3C4DUL
#define LINKTYPE_IEEE802_11_RADIOTAP    127U

/* Radiotap present flags */
#define RTAP_BIT_TSFT                   (1UL << 0)
#define RTAP_BIT_FLAGS                  (1UL << 1)
#define RTAP_BIT_RATE                   (1UL << 2)
#define RTAP_BIT_CHANNEL                (1UL << 3)
#define RTAP_BIT_DBM_ANTSIGNAL          (1UL << 5)
#define RTAP_BIT_MCS                    (1UL << 19)
#define RTAP_BIT_VHT                    (1UL << 21)

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr32(p + 4, (uint32_t)(v >> 32));
}

static uint64_t now_unix_usec(void)
{
    FILETIME ft;
    ULARGE_INTEGER uli;
    /* Windows FILETIME epoch (1601-01-01) to Unix epoch (1970-01-01) in 100ns ticks */
    const uint64_t EPOCH_DIFF = 116444736000000000ULL;

    GetSystemTimeAsFileTime(&ft);
    uli.LowPart  = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    if (uli.QuadPart < EPOCH_DIFF)
        return 0;
    return (uli.QuadPart - EPOCH_DIFF) / 10ULL;
}

static uint32_t build_radiotap(uint8_t *out, uint32_t out_cap, const wcn_dp_rx_frame_t *frame)
{
    const wcn_dp_ppdu_info_t *pi = frame->ppdu;
    uint32_t present = 0;
    uint32_t off = 8U; /* version(1) + pad(1) + len(2) + present(4) */
    uint8_t  rt_flags = 0;
    uint16_t freq = (pi && pi->freq_mhz) ? pi->freq_mhz : 2412U;
    uint16_t ch_flags;

    if (out_cap < 64U)
        return 0;
    memset(out, 0, 64U);

    /* 1. TSFT (bit 0, 8B, 8B aligned) */
    if (pi && pi->tsft != 0) {
        present |= RTAP_BIT_TSFT;
        off = (off + 7U) & ~7U;
        wr64(out + off, pi->tsft);
        off += 8U;
    }

    /* 2. Flags (bit 1, 1B) */
    present |= RTAP_BIT_FLAGS;
    if (frame->has_fcs)
        rt_flags |= 0x10U; /* IEEE80211_RADIOTAP_F_FCS */
    if (frame->fcs_err)
        rt_flags |= 0x40U; /* IEEE80211_RADIOTAP_F_BADFCS */
    if (pi && (pi->pkt_type == WCN_PKT_TYPE_11N || pi->pkt_type == WCN_PKT_TYPE_11AC) && pi->gi)
        rt_flags |= 0x80U; /* IEEE80211_RADIOTAP_F_SHORTGI */
    out[off++] = rt_flags;

    /* 3. Rate (bit 2, 1B) for legacy 11a/b/g */
    if (pi && (pi->pkt_type == WCN_PKT_TYPE_11A || pi->pkt_type == WCN_PKT_TYPE_11B) &&
        pi->rate_500kbps != 0) {
        present |= RTAP_BIT_RATE;
        out[off++] = pi->rate_500kbps;
    }

    /* 4. Channel (bit 3, 4B, 2B aligned) */
    present |= RTAP_BIT_CHANNEL;
    off = (off + 1U) & ~1U;
    if (freq < 3000U) {
        ch_flags = 0x0080U; /* 2 GHz */
        ch_flags |= (pi && pi->pkt_type == WCN_PKT_TYPE_11B) ? 0x0020U /* CCK */ : 0x0040U /* OFDM */;
    } else {
        ch_flags = 0x0140U; /* 5/6 GHz + OFDM */
    }
    wr16(out + off, freq);
    wr16(out + off + 2U, ch_flags);
    off += 4U;

    /* 5. Antenna Signal dBm (bit 5, 1B) */
    if (pi && pi->rssi_valid) {
        present |= RTAP_BIT_DBM_ANTSIGNAL;
        out[off++] = (uint8_t)pi->rssi_dbm;
    }

    /* 6. HT MCS (bit 19, 3B, 1B aligned) */
    if (pi && pi->pkt_type == WCN_PKT_TYPE_11N) {
        uint8_t mcs_flags = 0;
        present |= RTAP_BIT_MCS;
        if (pi->bw == 1U)
            mcs_flags |= 0x01U; /* 40 MHz */
        if (pi->gi)
            mcs_flags |= 0x04U; /* Short GI */
        if (pi->ldpc)
            mcs_flags |= 0x10U; /* LDPC */
        out[off++] = 0x17U;     /* known: BW | MCS | GI | FEC */
        out[off++] = mcs_flags;
        out[off++] = pi->mcs;
    } else if (pi && pi->pkt_type == WCN_PKT_TYPE_11AC) {
        /* 7. VHT (bit 21, 12B, 2B aligned) */
        uint8_t vht_bw = 0;
        present |= RTAP_BIT_VHT;
        off = (off + 1U) & ~1U;
        if (pi->bw == 1U) vht_bw = 1U;      /* 40 */
        else if (pi->bw == 2U) vht_bw = 4U; /* 80 */
        else if (pi->bw == 3U) vht_bw = 11U;/* 160 */
        wr16(out + off, 0x0045U);           /* known: STBC | GI | BW */
        out[off + 2U] = (uint8_t)((pi->stbc ? 0x01U : 0U) | (pi->gi ? 0x04U : 0U));
        out[off + 3U] = vht_bw;
        out[off + 4U] = (uint8_t)(((pi->mcs & 0xFU) << 4) | ((pi->nss ? pi->nss : 1U) & 0xFU));
        out[off + 8U] = pi->ldpc ? 0x01U : 0U;
        off += 12U;
    }

    out[0] = 0; /* version */
    out[1] = 0; /* pad */
    wr16(out + 2U, (uint16_t)off);
    wr32(out + 4U, present);
    return off;
}

/* ---- M4.1: unified byte-output backend (file OR handle) ---- */

static bool pcapng_write(wcn_pcapng_t *p, const void *buf, size_t len)
{
    if (!p)
        return false;
    if (p->use_handle) {
        const uint8_t *q = (const uint8_t *)buf;
        size_t left = len;
        while (left > 0U) {
            DWORD chunk = (left > 0x10000000U) ? 0x10000000UL : (DWORD)left;
            DWORD done = 0;
            if (!WriteFile(p->os_handle, q, chunk, &done, NULL) || done == 0U) {
                DWORD gle = GetLastError();
                if (gle == ERROR_BROKEN_PIPE || gle == ERROR_NO_DATA || gle == ERROR_PIPE_NOT_CONNECTED)
                    p->peer_closed = true;
                return false;
            }
            q += (size_t)done;
            left -= (size_t)done;
        }
        return true;
    }
    if (!p->fp)
        return false;
    return fwrite(buf, 1, len, p->fp) == len;
}

static bool pcapng_write_headers(wcn_pcapng_t *p, const char *if_name)
{
    uint8_t shb[28];
    uint8_t idb[128];
    uint32_t off = 0;
    size_t name_len;
    uint32_t name_pad;

    /* 1. Write Section Header Block (SHB, 28 B) */
    memset(shb, 0, sizeof(shb));
    wr32(shb + 0,  PCAPNG_BT_SHB);
    wr32(shb + 4,  (uint32_t)sizeof(shb));
    wr32(shb + 8,  PCAPNG_BYTE_ORDER_MAGIC);
    wr16(shb + 12, 1U); /* major */
    wr16(shb + 14, 0U); /* minor */
    wr64(shb + 16, 0xFFFFFFFFFFFFFFFFULL);
    wr32(shb + 24, (uint32_t)sizeof(shb));
    if (!pcapng_write(p, shb, sizeof(shb)))
        return false;
    p->bytes_written += sizeof(shb);

    /* 2. Write Interface Description Block (IDB, LINKTYPE_IEEE802_11_RADIOTAP = 127) */
    if (!if_name || !if_name[0])
        if_name = "wcnmon0";
    name_len = strlen(if_name);
    if (name_len > 32U)
        name_len = 32U;
    name_pad = (uint32_t)((4U - (name_len & 3U)) & 3U);

    memset(idb, 0, sizeof(idb));
    wr32(idb + 0,  PCAPNG_BT_IDB);
    /* total length filled at end */
    wr16(idb + 8,  (uint16_t)LINKTYPE_IEEE802_11_RADIOTAP);
    wr16(idb + 10, 0U);
    wr32(idb + 12, 65535U);
    off = 16U;

    /* Option 2: if_name */
    wr16(idb + off,      2U);
    wr16(idb + off + 2U, (uint16_t)name_len);
    memcpy(idb + off + 4U, if_name, name_len);
    off += 4U + (uint32_t)name_len + name_pad;

    /* Option 9: if_tsresol = 6 (microseconds) */
    wr16(idb + off,      9U);
    wr16(idb + off + 2U, 1U);
    idb[off + 4U] = 6U;
    off += 8U;

    /* Option 0: opt_endofopt */
    wr16(idb + off,      0U);
    wr16(idb + off + 2U, 0U);
    off += 4U;

    /* Trailing block_total_length */
    off += 4U;
    wr32(idb + 4U,       off);
    wr32(idb + off - 4U, off);

    if (!pcapng_write(p, idb, off))
        return false;
    p->bytes_written += off;
    if (p->flush_each_pkt) {
        if (p->use_handle) (void)FlushFileBuffers(p->os_handle);
        else if (p->fp) fflush(p->fp);
    }
    return true;
}

bool wcn_pcapng_open(wcn_pcapng_t *p, const char *path, const char *if_name)
{
    memset(p, 0, sizeof(*p));
    p->os_handle = INVALID_HANDLE_VALUE;
    if (fopen_s(&p->fp, path, "wb") != 0 || !p->fp) {
        fprintf(stderr, "ERR: cannot open PCAPNG for write: %s\n", path);
        return false;
    }
    if (!pcapng_write_headers(p, if_name)) {
        fclose(p->fp);
        p->fp = NULL;
        return false;
    }
    return true;
}

bool wcn_pcapng_open_handle(wcn_pcapng_t *p, HANDLE h, const char *if_name)
{
    memset(p, 0, sizeof(*p));
    p->os_handle = h;
    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "ERR: invalid PCAPNG output handle\n");
        return false;
    }
    p->use_handle     = true;
    p->own_handle     = false;
    p->flush_each_pkt = true;
    return pcapng_write_headers(p, if_name);
}

bool wcn_pcapng_open_pipe(wcn_pcapng_t *p, const char *pipe_path, const char *if_name)
{
    char full[512];
    HANDLE h;

    if (!pipe_path || !pipe_path[0])
        return false;

    /* "-" means: write raw PCAPNG to stdout */
    if (strcmp(pipe_path, "-") == 0)
        return wcn_pcapng_open_handle(p, GetStdHandle(STD_OUTPUT_HANDLE), if_name);

    if (strncmp(pipe_path, "\\\\.\\pipe\\", 9) == 0)
        (void)strncpy_s(full, sizeof(full), pipe_path, _TRUNCATE);
    else
        (void)_snprintf_s(full, sizeof(full), _TRUNCATE, "\\\\.\\pipe\\%s", pipe_path);

    h = CreateFileA(full, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "ERR: cannot open named pipe: %s (gle=%lu)\n", full, GetLastError());
        return false;
    }
    if (!wcn_pcapng_open_handle(p, h, if_name)) {
        CloseHandle(h);
        return false;
    }
    p->own_handle = true;
    return true;
}

bool wcn_pcapng_write_frame(wcn_pcapng_t *p, const wcn_dp_rx_frame_t *frame)
{
    uint8_t rtap[64];
    uint8_t epb_hdr[28];
    uint8_t pad[4] = { 0, 0, 0, 0 };
    uint8_t trailer[4];
    uint32_t rtap_len;
    uint32_t cap_len;
    uint32_t pad_len;
    uint32_t total_len;
    uint64_t ts_us;

    if (!p || (!p->fp && !p->use_handle) || !frame || !frame->mpdu || frame->mpdu_len == 0)
        return false;

    rtap_len = build_radiotap(rtap, sizeof(rtap), frame);
    if (rtap_len == 0)
        return false;

    cap_len   = rtap_len + frame->mpdu_len;
    pad_len   = (4U - (cap_len & 3U)) & 3U;
    total_len = 28U + cap_len + pad_len + 4U;
    ts_us     = now_unix_usec();

    wr32(epb_hdr + 0,  PCAPNG_BT_EPB);
    wr32(epb_hdr + 4,  total_len);
    wr32(epb_hdr + 8,  0U); /* interface_id = 0 */
    wr32(epb_hdr + 12, (uint32_t)(ts_us >> 32));
    wr32(epb_hdr + 16, (uint32_t)(ts_us & 0xFFFFFFFFULL));
    wr32(epb_hdr + 20, cap_len);
    wr32(epb_hdr + 24, cap_len);
    wr32(trailer,      total_len);

    if (!pcapng_write(p, epb_hdr, sizeof(epb_hdr)) ||
        !pcapng_write(p, rtap, rtap_len) ||
        !pcapng_write(p, frame->mpdu, frame->mpdu_len) ||
        (pad_len > 0U && !pcapng_write(p, pad, pad_len)) ||
        !pcapng_write(p, trailer, sizeof(trailer))) {
        return false;
    }

    p->pkts_written++;
    p->bytes_written += total_len;

    /* M4.1: streaming mode - push every packet downstream immediately */
    if (p->flush_each_pkt) {
        if (p->use_handle) (void)FlushFileBuffers(p->os_handle);
        else if (p->fp) fflush(p->fp);
    }
    return true;
}

bool wcn_pcapng_write_isb(wcn_pcapng_t *p, uint64_t if_recv, uint64_t if_drop)
{
    uint8_t  blk[52];
    uint64_t ts_us;

    if (!p || p->peer_closed || (!p->fp && !p->use_handle))
        return false;

    ts_us = now_unix_usec();
    memset(blk, 0, sizeof(blk));
    /* PCAPNG Interface Statistics Block (0x00000005), total length = 52 bytes */
    wr32(blk + 0,  0x00000005U);
    wr32(blk + 4,  52U);
    wr32(blk + 8,  0U); /* interface_id = 0 */
    wr32(blk + 12, (uint32_t)(ts_us >> 32));
    wr32(blk + 16, (uint32_t)(ts_us & 0xFFFFFFFFULL));
    /* Option 4: isb_ifrecv (uint64) */
    wr16(blk + 20, 4U);
    wr16(blk + 22, 8U);
    wr32(blk + 24, (uint32_t)(if_recv & 0xFFFFFFFFULL));
    wr32(blk + 28, (uint32_t)(if_recv >> 32));
    /* Option 5: isb_ifdrop (uint64) */
    wr16(blk + 32, 5U);
    wr16(blk + 34, 8U);
    wr32(blk + 36, (uint32_t)(if_drop & 0xFFFFFFFFULL));
    wr32(blk + 40, (uint32_t)(if_drop >> 32));
    /* Option 0: opt_endofopt */
    wr16(blk + 44, 0U);
    wr16(blk + 46, 0U);
    /* Trailing block length */
    wr32(blk + 48, 52U);

    if (!pcapng_write(p, blk, sizeof(blk)))
        return false;

    p->bytes_written += sizeof(blk);
    if (p->flush_each_pkt) {
        if (p->use_handle) (void)FlushFileBuffers(p->os_handle);
        else if (p->fp) fflush(p->fp);
    }
    return true;
}

void wcn_pcapng_close(wcn_pcapng_t *p)
{
    if (!p)
        return;
    if (p->use_handle) {
        if (p->own_handle && p->os_handle != INVALID_HANDLE_VALUE && p->os_handle != NULL)
            (void)CloseHandle(p->os_handle);
        p->os_handle  = INVALID_HANDLE_VALUE;
        p->use_handle = false;
        p->own_handle = false;
    } else if (p->fp) {
        fflush(p->fp);
        fclose(p->fp);
        p->fp = NULL;
    }
}
