/* wcn_pcapng.h - Standards-compliant PCAPNG + IEEE 802.11 Radiotap writer
 *                (LINKTYPE_IEEE802_11_RADIOTAP = 127)
 *
 * M4.1: supports plain files, Windows named pipes and an arbitrary Win32
 *       HANDLE (e.g. stdout for Wireshark extcap streaming).
 */

#ifndef WCN_PCAPNG_H
#define WCN_PCAPNG_H

#include "wcn_dp.h"
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <windows.h>

typedef struct _wcn_pcapng {
    FILE    *fp;
    HANDLE   os_handle;        /* used when use_handle == true */
    bool     use_handle;
    bool     own_handle;
    bool     flush_each_pkt;
    bool     peer_closed;      /* downstream pipe closed (ERROR_BROKEN_PIPE) */
    uint64_t pkts_written;
    uint64_t bytes_written;
} wcn_pcapng_t;

bool wcn_pcapng_open(wcn_pcapng_t *p, const char *path, const char *if_name);
bool wcn_pcapng_open_pipe(wcn_pcapng_t *p, const char *pipe_path, const char *if_name);
bool wcn_pcapng_open_handle(wcn_pcapng_t *p, HANDLE h, const char *if_name);
bool wcn_pcapng_write_frame(wcn_pcapng_t *p, const wcn_dp_rx_frame_t *frame);
bool wcn_pcapng_write_isb(wcn_pcapng_t *p, uint64_t if_recv, uint64_t if_drop);
void wcn_pcapng_close(wcn_pcapng_t *p);

#endif /* WCN_PCAPNG_H */
