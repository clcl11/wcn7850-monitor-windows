/* wcn_qmi.c - User-mode QRTR + QMI WLFW protocol implementation for WCN7850.
 *
 * Implements the exact ath12k / OpenBSD qwz QMI boot sequence over MHI IPCR:
 *   QRTR HELLO <-> NEW_SERVER (service 0x45)
 *   -> PHY_CAP_REQ (0x0057)
 *   -> IND_REGISTER_REQ (0x0020)
 *   -> HOST_CAP_REQ (0x0034)
 *   -> wait REQUEST_MEM_IND (0x0035) -> DMA alloc + RESPOND_MEM_REQ (0x0036)
 *      (with automatic mem_seg_len=0 fallback retry for chunk splitting)
 *   -> wait FW_MEM_READY_IND (0x0037)
 *   -> CAP_REQ (0x0024)
 *   -> board-2.bin REGDB (type 4) + BDF (type ELF/BIN) via BDF_DOWNLOAD_REQ (0x0025)
 *   -> m3.bin 64KB-aligned DMA + M3_INFO_REQ (0x003C)
 *   -> wait FW_READY_IND (0x0038)
 *   -> optional WLAN_INI_REQ (0x002F)
 */

#include "wcn_qmi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>

/* ---- QRTR protocol constants & wire structs ---- */

#define QRTR_PROTO_VER_1               1U
#define QRTR_PROTO_VER_2               3U /* upstream quirk: v2 wire tag is 3 */

#define QRTR_TYPE_DATA                 1U
#define QRTR_TYPE_HELLO                2U
#define QRTR_TYPE_BYE                  3U
#define QRTR_TYPE_NEW_SERVER           4U
#define QRTR_TYPE_DEL_SERVER           5U
#define QRTR_TYPE_DEL_CLIENT           6U
#define QRTR_TYPE_RESUME_TX            7U

#define QRTR_FLAGS_CONFIRM_RX          (1U << 0)

#define QRTR_HOST_NODE_ID              0x00000001U
#define QRTR_HOST_CLIENT_PORT          0x00004000U
#define QRTR_DEFAULT_PEER_NODE         0x00000007U
#define QRTR_DEFAULT_PEER_PORT         0x00000001U
#define QRTR_PORT_CTRL                 0xFFFFFFFEU

#define QMI_WLFW_SERVICE_ID_V01        0x00000045U

/* QMI message types */
#define QMI_TYPE_REQUEST               0U
#define QMI_TYPE_RESPONSE              2U
#define QMI_TYPE_INDICATION            4U

/* QMI standard response result */
#define QMI_RESULT_SUCCESS_V01         0U
#define QMI_RESULT_FAILURE_V01         1U

/* QMI WLFW message IDs */
#define QMI_WLFW_IND_REGISTER_REQ      0x0020U
#define QMI_WLFW_IND_REGISTER_RESP     0x0020U
#define QMI_WLFW_WLAN_MODE_REQ         0x0022U
#define QMI_WLFW_WLAN_MODE_RESP        0x0022U
#define QMI_WLFW_WLAN_CFG_REQ          0x0023U
#define QMI_WLFW_WLAN_CFG_RESP         0x0023U
#define QMI_WLFW_CAP_REQ               0x0024U
#define QMI_WLFW_CAP_RESP              0x0024U
#define QMI_WLFW_BDF_DOWNLOAD_REQ      0x0025U
#define QMI_WLFW_BDF_DOWNLOAD_RESP     0x0025U
#define QMI_WLFW_WLAN_INI_REQ          0x002FU
#define QMI_WLFW_WLAN_INI_RESP         0x002FU
#define QMI_WLFW_HOST_CAP_REQ          0x0034U
#define QMI_WLFW_HOST_CAP_RESP         0x0034U
#define QMI_WLFW_REQUEST_MEM_IND       0x0035U
#define QMI_WLFW_RESPOND_MEM_REQ       0x0036U
#define QMI_WLFW_RESPOND_MEM_RESP      0x0036U
#define QMI_WLFW_FW_MEM_READY_IND      0x0037U
#define QMI_WLFW_FW_READY_IND          0x0038U
#define QMI_WLFW_M3_INFO_REQ           0x003CU
#define QMI_WLFW_M3_INFO_RESP          0x003CU
#define QMI_WLFW_CAL_DONE_IND          0x0041U
#define QMI_WLFW_FW_INIT_DONE_IND      0x0044U
#define QMI_WLFW_PHY_CAP_REQ           0x0057U
#define QMI_WLFW_PHY_CAP_RESP          0x0057U

#define QMI_WLFW_CLIENT_ID             0x4B4E454CU /* "KNEL" */

/* Host cap flags for WCN7850 */
#define WCN_NM_MODEM_SLEEP_CLK_INT     0x02U
#define WCN_NM_MODEM_HOST_CSTATE       0x04U
#define WCN_NM_MODEM_PCIE_GLOBAL_RST   0x08U
#define WCN_CNSS_FEAT_QDSS_CFG_MISS    (1ULL << 3)
#define WCN_CNSS_FEAT_PERST_NO_PULL    (1ULL << 4)

/* BDF / board-2.bin constants */
#define WCN_BOARD_MAGIC                "QCA-ATH12K-BOARD"
#define WCN_BD_IE_BOARD                0U
#define WCN_BD_IE_REGDB                1U
#define WCN_BD_SUBIE_NAME              0U
#define WCN_BD_SUBIE_DATA              1U

#define WCN_BDF_TYPE_BIN               0U
#define WCN_BDF_TYPE_ELF               1U
#define WCN_BDF_TYPE_REGDB             4U
#define WCN_BDF_MAX_CHUNK              6144U
#define WCN_WCN7850_BOARD_SIZE_CAP     (256U * 1024U)
#define WCN_MAX_DMA_ALIGN              (4U * 1024U * 1024U)

#pragma pack(push, 1)
typedef struct _qrtr_hdr_v1 {
    uint32_t version;
    uint32_t type;
    uint32_t src_node_id;
    uint32_t src_port_id;
    uint32_t confirm_rx;
    uint32_t size;
    uint32_t dst_node_id;
    uint32_t dst_port_id;
} qrtr_hdr_v1_t;

typedef struct _qrtr_hdr_v2 {
    uint8_t  version;
    uint8_t  type;
    uint8_t  flags;
    uint8_t  optlen;
    uint32_t size;
    uint16_t src_node_id;
    uint16_t src_port_id;
    uint16_t dst_node_id;
    uint16_t dst_port_id;
} qrtr_hdr_v2_t;

typedef struct _qrtr_ctrl_pkt {
    uint32_t cmd;
    union {
        struct {
            uint32_t service;
            uint32_t instance;
            uint32_t node;
            uint32_t port;
        } server;
        struct {
            uint32_t node;
            uint32_t port;
        } client;
    } u;
} qrtr_ctrl_pkt_t;

typedef struct _qmi_hdr {
    uint8_t  type;
    uint16_t txn_id;
    uint16_t msg_id;
    uint16_t msg_len;
} qmi_hdr_t;

typedef struct _qmi_mem_seg_resp_wire {
    uint64_t addr;
    uint32_t size;
    int32_t  type;
    uint8_t  restore;
} qmi_mem_seg_resp_wire_t;

typedef struct _board_fw_ie_hdr {
    uint32_t id;
    uint32_t len;
} board_fw_ie_hdr_t;
#pragma pack(pop)

C_ASSERT(sizeof(qrtr_hdr_v1_t) == 32);
C_ASSERT(sizeof(qrtr_hdr_v2_t) == 16);
C_ASSERT(sizeof(qrtr_ctrl_pkt_t) == 20);
C_ASSERT(sizeof(qmi_hdr_t) == 7);
C_ASSERT(sizeof(qmi_mem_seg_resp_wire_t) == 17);
C_ASSERT(sizeof(board_fw_ie_hdr_t) == 8);

/* ---- Little-endian read/write helpers ---- */

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static size_t roundup4(size_t n)
{
    return (n + 3U) & ~3U;
}

static const char *qmi_mem_type_name(int32_t t)
{
    switch (t) {
    case 0:  return "MSA";
    case 1:  return "DDR";
    case 2:  return "BDF";
    case 3:  return "M3";
    case 4:  return "CAL";
    case 5:  return "DPD";
    case 10: return "PAGEABLE";
    default: return "OTHER";
    }
}

/* ---- QMI TLV builder ---- */

typedef struct _qmi_tlv_builder {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    bool     overflow;
} qmi_tlv_builder_t;

static void tlv_init(qmi_tlv_builder_t *b, uint8_t *buf, size_t cap)
{
    b->buf = buf;
    b->cap = cap;
    b->len = 0;
    b->overflow = false;
}

static void tlv_put_raw(qmi_tlv_builder_t *b, uint8_t tag, const void *data, uint16_t dlen)
{
    if (b->overflow || b->len + 3U + dlen > b->cap) {
        b->overflow = true;
        return;
    }
    b->buf[b->len++] = tag;
    wr_le16(b->buf + b->len, dlen);
    b->len += 2;
    if (dlen > 0) {
        memcpy(b->buf + b->len, data, dlen);
        b->len += dlen;
    }
}

static void tlv_put_u8(qmi_tlv_builder_t *b, uint8_t tag, uint8_t v)
{
    tlv_put_raw(b, tag, &v, 1);
}

static void tlv_put_u32(qmi_tlv_builder_t *b, uint8_t tag, uint32_t v)
{
    uint8_t tmp[4];
    wr_le32(tmp, v);
    tlv_put_raw(b, tag, tmp, 4);
}

static void tlv_put_u64(qmi_tlv_builder_t *b, uint8_t tag, uint64_t v)
{
    uint8_t tmp[8];
    wr_le64(tmp, v);
    tlv_put_raw(b, tag, tmp, 8);
}

static void tlv_put_u16len_bytes(qmi_tlv_builder_t *b, uint8_t tag,
                                 const uint8_t *data, uint16_t dlen)
{
    uint16_t total = (uint16_t)(2U + dlen);
    if (b->overflow || b->len + 3U + total > b->cap) {
        b->overflow = true;
        return;
    }
    b->buf[b->len++] = tag;
    wr_le16(b->buf + b->len, total);
    b->len += 2;
    wr_le16(b->buf + b->len, dlen);
    b->len += 2;
    if (dlen > 0) {
        memcpy(b->buf + b->len, data, dlen);
        b->len += dlen;
    }
}

/* ---- QRTR TX helpers ---- */

static bool qrtr_send_pkt(wcn_qmi_ctx_t *q, uint32_t type,
                          uint32_t src_node, uint32_t src_port,
                          uint32_t dst_node, uint32_t dst_port,
                          const uint8_t *payload, uint32_t payload_len)
{
    uint8_t frame[WCN7850_IPCR_BUF_SIZE];
    qrtr_hdr_v1_t hdr;
    uint32_t totlen = (uint32_t)sizeof(hdr) + payload_len;
    uint32_t padlen = (uint32_t)roundup4(totlen);

    if (padlen > sizeof(frame)) {
        fprintf(stderr, "[%5llu ms] ERR: QRTR TX frame too big (%u B)\n",
                wcn_elapsed_ms(q->mhi), padlen);
        return false;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.version     = QRTR_PROTO_VER_1;
    hdr.type        = type;
    hdr.src_node_id = src_node;
    hdr.src_port_id = src_port;
    hdr.confirm_rx  = 0;
    hdr.size        = payload_len;
    hdr.dst_node_id = dst_node;
    hdr.dst_port_id = dst_port;

    memcpy(frame, &hdr, sizeof(hdr));
    if (payload_len > 0)
        memcpy(frame + sizeof(hdr), payload, payload_len);
    if (padlen > totlen)
        memset(frame + totlen, 0, padlen - totlen);

    if (!wcn_mhi_ipcr_send(q->mhi, frame, padlen))
        return false;
    q->qrtr_tx_pkts++;
    return true;
}

static bool qrtr_send_hello(wcn_qmi_ctx_t *q, uint32_t dst_node)
{
    qrtr_ctrl_pkt_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_HELLO;
    q->hello_tx = true;
    printf("[%5llu ms] QRTR TX HELLO -> node=%u port=0x%x\n",
           wcn_elapsed_ms(q->mhi), dst_node, QRTR_PORT_CTRL);
    return qrtr_send_pkt(q, QRTR_TYPE_HELLO,
                         QRTR_HOST_NODE_ID, QRTR_PORT_CTRL,
                         dst_node, QRTR_PORT_CTRL,
                         (const uint8_t *)&pkt, (uint32_t)sizeof(pkt));
}

static bool qrtr_send_resume_tx(wcn_qmi_ctx_t *q, uint32_t dst_node, uint32_t dst_port)
{
    qrtr_ctrl_pkt_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd           = QRTR_TYPE_RESUME_TX;
    pkt.u.client.node = QRTR_HOST_NODE_ID;
    pkt.u.client.port = QRTR_HOST_CLIENT_PORT;
    q->qrtr_resume_tx_cnt++;
    if (q->verbose) {
        printf("[%5llu ms] QRTR TX RESUME_TX -> node=%u port=%u\n",
               wcn_elapsed_ms(q->mhi), dst_node, dst_port);
    }
    return qrtr_send_pkt(q, QRTR_TYPE_RESUME_TX,
                         QRTR_HOST_NODE_ID, QRTR_HOST_CLIENT_PORT,
                         dst_node, dst_port,
                         (const uint8_t *)&pkt, (uint32_t)sizeof(pkt));
}

/* ---- QMI TLV decoders ---- */

static bool qmi_find_resp_tlv(const uint8_t *body, uint16_t body_len,
                              uint16_t *out_result, uint16_t *out_error)
{
    size_t off = 0;
    *out_result = QMI_RESULT_FAILURE_V01;
    *out_error = 0xFFFFU;

    while (off + 3U <= body_len) {
        uint8_t  tag  = body[off];
        uint16_t tlen = rd_le16(body + off + 1);
        off += 3U;
        if (off + tlen > body_len)
            return false;
        if (tag == 0x02U && tlen >= 4U) {
            *out_result = rd_le16(body + off);
            *out_error  = rd_le16(body + off + 2);
            return true;
        }
        off += tlen;
    }
    return false;
}

static void qmi_parse_request_mem_ind(wcn_qmi_ctx_t *q, const uint8_t *body, uint16_t body_len)
{
    size_t off = 0;

    while (off + 3U <= body_len) {
        uint8_t  tag  = body[off];
        uint16_t tlen = rd_le16(body + off + 1);
        off += 3U;
        if (off + tlen > body_len) {
            fprintf(stderr, "[%5llu ms] ERR: REQUEST_MEM_IND truncated TLV 0x%02x\n",
                    wcn_elapsed_ms(q->mhi), tag);
            return;
        }

        if (tag == 0x01U && tlen >= 1U) {
            const uint8_t *p = body + off;
            size_t rem = tlen;
            uint8_t count = p[0];
            p++;
            rem--;

            if (count > WCN_QMI_MAX_MEM_SEGS) {
                fprintf(stderr, "[%5llu ms] ERR: REQUEST_MEM_IND count=%u > max %u\n",
                        wcn_elapsed_ms(q->mhi), count, WCN_QMI_MAX_MEM_SEGS);
                return;
            }

            q->req_mem_count = 0;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t sz;
                int32_t  mtype;
                uint8_t  cfg_len;
                size_t   cfg_bytes;

                if (rem < 9U) {
                    fprintf(stderr, "[%5llu ms] ERR: REQUEST_MEM_IND seg[%u] short (rem=%zu)\n",
                            wcn_elapsed_ms(q->mhi), i, rem);
                    return;
                }
                sz      = rd_le32(p);
                mtype   = (int32_t)rd_le32(p + 4);
                cfg_len = p[8];
                p += 9U;
                rem -= 9U;

                cfg_bytes = (size_t)cfg_len * 13U; /* u64 offset + u32 size + u8 secure_flag */
                if (rem < cfg_bytes) {
                    fprintf(stderr, "[%5llu ms] ERR: REQUEST_MEM_IND seg[%u] cfg short\n",
                            wcn_elapsed_ms(q->mhi), i);
                    return;
                }
                p += cfg_bytes;
                rem -= cfg_bytes;

                q->req_mem_segs[i].size = sz;
                q->req_mem_segs[i].type = mtype;
                q->req_mem_segs[i].mem_cfg_len = cfg_len;
                q->req_mem_count = i + 1U;
            }

            q->req_mem_pending = true;
            printf("[%5llu ms] QMI IND REQUEST_MEM (0x0035): %u segments requested\n",
                   wcn_elapsed_ms(q->mhi), q->req_mem_count);
            for (uint32_t i = 0; i < q->req_mem_count; i++) {
                printf("           seg[%u]: size=%u (0x%x) type=%d (%s) cfg_len=%u\n",
                       i, q->req_mem_segs[i].size, q->req_mem_segs[i].size,
                       q->req_mem_segs[i].type, qmi_mem_type_name(q->req_mem_segs[i].type),
                       q->req_mem_segs[i].mem_cfg_len);
            }
            return;
        }
        off += tlen;
    }
}

static void qmi_dispatch_rx(wcn_qmi_ctx_t *q, const uint8_t *data, uint32_t size)
{
    qmi_hdr_t hdr;
    const uint8_t *body;

    if (size < sizeof(hdr)) {
        fprintf(stderr, "[%5llu ms] WARN: QMI packet too short (%u B)\n",
                wcn_elapsed_ms(q->mhi), size);
        return;
    }
    memcpy(&hdr, data, sizeof(hdr));
    if (sizeof(hdr) + hdr.msg_len > size) {
        fprintf(stderr, "[%5llu ms] WARN: QMI msg_len=%u exceeds payload size=%u\n",
                wcn_elapsed_ms(q->mhi), hdr.msg_len, size);
        return;
    }
    body = data + sizeof(hdr);

    if (q->verbose) {
        printf("[%5llu ms] QMI RX type=%u txn=%u msg=0x%04x len=%u\n",
               wcn_elapsed_ms(q->mhi), hdr.type, hdr.txn_id, hdr.msg_id, hdr.msg_len);
    }

    if (hdr.type == QMI_TYPE_RESPONSE) {
        uint16_t res = QMI_RESULT_FAILURE_V01;
        uint16_t err = 0xFFFFU;
        (void)qmi_find_resp_tlv(body, hdr.msg_len, &res, &err);

        q->resp_txn_id   = hdr.txn_id;
        q->resp_msg_id   = hdr.msg_id;
        q->resp_result   = res;
        q->resp_error    = err;
        q->resp_body_len = (hdr.msg_len <= WCN_QMI_MAX_RESP_BYTES)
                           ? hdr.msg_len : (uint16_t)WCN_QMI_MAX_RESP_BYTES;
        if (q->resp_body_len > 0)
            memcpy(q->resp_body, body, q->resp_body_len);
        q->resp_ready = true;
    } else if (hdr.type == QMI_TYPE_INDICATION) {
        switch (hdr.msg_id) {
        case QMI_WLFW_REQUEST_MEM_IND:
            qmi_parse_request_mem_ind(q, body, hdr.msg_len);
            break;
        case QMI_WLFW_FW_MEM_READY_IND:
            printf("[%5llu ms] QMI IND FW_MEM_READY (0x0037)\n", wcn_elapsed_ms(q->mhi));
            q->fw_mem_ready = true;
            break;
        case QMI_WLFW_FW_READY_IND:
            printf("[%5llu ms] QMI IND FW_READY (0x0038) !!!\n", wcn_elapsed_ms(q->mhi));
            q->fw_ready = true;
            break;
        case QMI_WLFW_FW_INIT_DONE_IND:
            printf("[%5llu ms] QMI IND FW_INIT_DONE (0x0044)\n", wcn_elapsed_ms(q->mhi));
            q->fw_init_done = true;
            break;
        case QMI_WLFW_CAL_DONE_IND:
            printf("[%5llu ms] QMI IND CAL_DONE (0x0041)\n", wcn_elapsed_ms(q->mhi));
            q->cal_done = true;
            break;
        default:
            printf("[%5llu ms] QMI IND unknown msg=0x%04x len=%u\n",
                   wcn_elapsed_ms(q->mhi), hdr.msg_id, hdr.msg_len);
            break;
        }
    }
}

/* ---- QRTR RX callback (registered with wcn_mhi_start_ipcr) ---- */

void wcn_qmi_ipcr_rx_cb(void *user_ctx, const uint8_t *data, uint32_t len)
{
    wcn_qmi_ctx_t *q = (wcn_qmi_ctx_t *)user_ctx;
    uint8_t  ver;
    uint32_t type = 0, size = 0, hdrsize = 0;
    uint32_t src_node = 0, src_port = 0;
    bool     confirm_rx = false;
    const uint8_t *payload;

    if (!q || !data || len < 4U)
        return;

    q->qrtr_rx_pkts++;
    ver = data[0];

    if (ver == QRTR_PROTO_VER_1) {
        qrtr_hdr_v1_t v1;
        if (len < sizeof(v1))
            return;
        memcpy(&v1, data, sizeof(v1));
        type       = v1.type;
        size       = v1.size;
        src_node   = v1.src_node_id;
        src_port   = v1.src_port_id;
        confirm_rx = (v1.confirm_rx != 0);
        hdrsize    = (uint32_t)sizeof(v1);
    } else if (ver == QRTR_PROTO_VER_2) {
        qrtr_hdr_v2_t v2;
        if (len < sizeof(v2))
            return;
        memcpy(&v2, data, sizeof(v2));
        type       = v2.type;
        size       = v2.size;
        src_node   = v2.src_node_id;
        src_port   = v2.src_port_id;
        confirm_rx = ((v2.flags & QRTR_FLAGS_CONFIRM_RX) != 0);
        hdrsize    = (uint32_t)sizeof(v2) + v2.optlen;
    } else {
        fprintf(stderr, "[%5llu ms] WARN: unsupported QRTR version %u (len=%u)\n",
                wcn_elapsed_ms(q->mhi), ver, len);
        return;
    }

    if (hdrsize + size > len) {
        fprintf(stderr, "[%5llu ms] WARN: QRTR size %u + hdr %u > rx len %u\n",
                wcn_elapsed_ms(q->mhi), size, hdrsize, len);
        return;
    }
    payload = data + hdrsize;

    switch (type) {
    case QRTR_TYPE_HELLO:
        q->hello_rx = true;
        if (src_node != 0)
            q->peer_node = src_node;
        printf("[%5llu ms] QRTR RX HELLO (ver=%u src=%u:%u)\n",
               wcn_elapsed_ms(q->mhi), ver, src_node, src_port);
        (void)qrtr_send_hello(q, q->peer_node ? q->peer_node : QRTR_DEFAULT_PEER_NODE);
        break;

    case QRTR_TYPE_NEW_SERVER:
        if (size >= sizeof(qrtr_ctrl_pkt_t)) {
            qrtr_ctrl_pkt_t pkt;
            memcpy(&pkt, payload, sizeof(pkt));
            printf("[%5llu ms] QRTR RX NEW_SERVER: svc=0x%x inst=0x%x node=%u port=%u\n",
                   wcn_elapsed_ms(q->mhi), pkt.u.server.service,
                   pkt.u.server.instance, pkt.u.server.node, pkt.u.server.port);
            if (pkt.u.server.service == QMI_WLFW_SERVICE_ID_V01) {
                q->srv_found    = true;
                q->srv_service  = pkt.u.server.service;
                q->srv_instance = pkt.u.server.instance;
                q->srv_node     = pkt.u.server.node;
                q->srv_port     = pkt.u.server.port;
            }
        }
        break;

    case QRTR_TYPE_DATA:
        qmi_dispatch_rx(q, payload, size);
        break;

    default:
        printf("[%5llu ms] QRTR RX type=%u (src=%u:%u size=%u)\n",
               wcn_elapsed_ms(q->mhi), type, src_node, src_port, size);
        break;
    }

    if (confirm_rx) {
        uint32_t dnode = src_node ? src_node : (q->srv_found ? q->srv_node : QRTR_DEFAULT_PEER_NODE);
        uint32_t dport = src_port ? src_port : (q->srv_found ? q->srv_port : QRTR_DEFAULT_PEER_PORT);
        (void)qrtr_send_resume_tx(q, dnode, dport);
    }
}

/* ---- Synchronous QMI request/response helper ---- */

static bool qmi_send_and_wait(wcn_qmi_ctx_t *q, uint16_t msg_id,
                              const uint8_t *tlv_body, uint16_t tlv_len,
                              uint32_t timeout_ms)
{
    uint8_t msg[WCN7850_IPCR_BUF_SIZE - 64];
    qmi_hdr_t hdr;
    uint16_t txn;
    uint64_t deadline;

    if (sizeof(hdr) + tlv_len > sizeof(msg)) {
        fprintf(stderr, "[%5llu ms] ERR: QMI TX msg 0x%04x too big (%u B)\n",
                wcn_elapsed_ms(q->mhi), msg_id, tlv_len);
        return false;
    }

    txn = q->next_txn_id++;
    if (q->next_txn_id == 0)
        q->next_txn_id = 1;

    hdr.type    = QMI_TYPE_REQUEST;
    hdr.txn_id  = txn;
    hdr.msg_id  = msg_id;
    hdr.msg_len = tlv_len;

    memcpy(msg, &hdr, sizeof(hdr));
    if (tlv_len > 0)
        memcpy(msg + sizeof(hdr), tlv_body, tlv_len);

    q->resp_ready = false;
    q->resp_msg_id = 0;
    q->resp_result = QMI_RESULT_FAILURE_V01;
    q->resp_error  = 0xFFFFU;
    q->resp_body_len = 0;

    if (q->verbose) {
        printf("[%5llu ms] QMI TX REQ txn=%u msg=0x%04x len=%u\n",
               wcn_elapsed_ms(q->mhi), txn, msg_id, tlv_len);
    }

    if (!qrtr_send_pkt(q, QRTR_TYPE_DATA,
                       QRTR_HOST_NODE_ID, QRTR_HOST_CLIENT_PORT,
                       q->srv_node, q->srv_port,
                       msg, (uint32_t)(sizeof(hdr) + tlv_len))) {
        return false;
    }

    deadline = wcn_now_ms() + timeout_ms;
    while (wcn_now_ms() < deadline) {
        wcn_mhi_poll(q->mhi, 5, false);
        if (q->mhi->fatal_error) {
            fprintf(stderr, "[%5llu ms] ERR: MHI fatal error while waiting for QMI 0x%04x\n",
                    wcn_elapsed_ms(q->mhi), msg_id);
            return false;
        }
        if (q->resp_ready && q->resp_msg_id == msg_id)
            return true;
    }

    fprintf(stderr, "[%5llu ms] WARN: QMI 0x%04x (txn=%u) timed out after %u ms\n",
            wcn_elapsed_ms(q->mhi), msg_id, txn, timeout_ms);
    return false;
}

/* ---- Individual QMI WLFW steps ---- */

static bool qmi_wait_server(wcn_qmi_ctx_t *q, uint32_t timeout_ms)
{
    uint64_t start = wcn_now_ms();
    uint64_t deadline = start + timeout_ms;
    bool nudged = false;

    while (wcn_now_ms() < deadline) {
        wcn_mhi_poll(q->mhi, 5, false);
        if (q->mhi->fatal_error)
            return false;
        if (q->srv_found) {
            printf("[%5llu ms] QRTR WLFW server ready (svc=0x%x inst=0x%x node=%u port=%u)\n",
                   wcn_elapsed_ms(q->mhi), q->srv_service, q->srv_instance,
                   q->srv_node, q->srv_port);
            return true;
        }
        /* Fallback nudge if firmware waits for host HELLO first */
        if (!nudged && !q->hello_tx && (wcn_now_ms() - start) >= 1000ULL) {
            nudged = true;
            (void)qrtr_send_hello(q, QRTR_DEFAULT_PEER_NODE);
        }
    }

    fprintf(stderr, "[%5llu ms] ERR: timed out waiting for QRTR WLFW server 0x45\n",
            wcn_elapsed_ms(q->mhi));
    return false;
}

static bool qmi_step_phy_cap(wcn_qmi_ctx_t *q)
{
    size_t off = 0;

    if (!qmi_send_and_wait(q, QMI_WLFW_PHY_CAP_REQ, NULL, 0, 1500)) {
        printf("[%5llu ms] QMI PHY_CAP: timeout (non-fatal, continuing)\n",
               wcn_elapsed_ms(q->mhi));
        return true;
    }
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        printf("[%5llu ms] QMI PHY_CAP: result=%u err=0x%x (non-fatal, continuing)\n",
               wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
        return true;
    }

    q->target.phy_cap_ok = true;
    while (off + 3U <= q->resp_body_len) {
        uint8_t  tag  = q->resp_body[off];
        uint16_t tlen = rd_le16(q->resp_body + off + 1);
        off += 3U;
        if (off + tlen > q->resp_body_len)
            break;
        if (tag == 0x10U && tlen >= 1U)
            q->target.num_phy = q->resp_body[off];
        else if (tag == 0x11U && tlen >= 4U)
            q->target.phy_board_id = rd_le32(q->resp_body + off);
        else if (tag == 0x13U && tlen >= 1U)
            q->target.single_chip_mlo_support = q->resp_body[off];
        off += tlen;
    }

    printf("[%5llu ms] QMI PHY_CAP_RESP: SUCCESS (num_phy=%u board_id=0x%x single_chip_mlo=%u)\n",
           wcn_elapsed_ms(q->mhi), q->target.num_phy,
           q->target.phy_board_id, q->target.single_chip_mlo_support);
    return true;
}

static bool qmi_step_ind_register(wcn_qmi_ctx_t *q)
{
    uint8_t buf[128];
    qmi_tlv_builder_t b;
    size_t off = 0;

    tlv_init(&b, buf, sizeof(buf));
    tlv_put_u8(&b,  0x10U, 1U);                /* fw_ready_enable */
    tlv_put_u32(&b, 0x15U, QMI_WLFW_CLIENT_ID);/* client_id = 0x4b4e454c */
    tlv_put_u8(&b,  0x16U, 1U);                /* request_mem_enable */
    tlv_put_u8(&b,  0x17U, 1U);                /* fw_mem_ready_enable */
    tlv_put_u8(&b,  0x18U, 1U);                /* fw_init_done_enable */
    tlv_put_u8(&b,  0x1BU, 1U);                /* cal_done_enable */
    if (b.overflow)
        return false;

    if (!qmi_send_and_wait(q, QMI_WLFW_IND_REGISTER_REQ, buf, (uint16_t)b.len, 3000))
        return false;
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        fprintf(stderr, "[%5llu ms] ERR: IND_REGISTER failed result=%u err=0x%x\n",
                wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
        return false;
    }

    while (off + 3U <= q->resp_body_len) {
        uint8_t  tag  = q->resp_body[off];
        uint16_t tlen = rd_le16(q->resp_body + off + 1);
        off += 3U;
        if (off + tlen > q->resp_body_len)
            break;
        if (tag == 0x10U && tlen >= 8U)
            q->target.fw_status = rd_le64(q->resp_body + off);
        off += tlen;
    }

    printf("[%5llu ms] QMI IND_REGISTER_RESP: SUCCESS (fw_status=0x%llx)\n",
           wcn_elapsed_ms(q->mhi), q->target.fw_status);
    return true;
}

static bool qmi_step_host_cap(wcn_qmi_ctx_t *q)
{
    uint8_t buf[128];
    qmi_tlv_builder_t b;
    uint8_t nm_modem = (uint8_t)(WCN_NM_MODEM_SLEEP_CLK_INT |
                                 WCN_NM_MODEM_HOST_CSTATE |
                                 WCN_NM_MODEM_PCIE_GLOBAL_RST);
    uint64_t feat = WCN_CNSS_FEAT_QDSS_CFG_MISS | WCN_CNSS_FEAT_PERST_NO_PULL;

    tlv_init(&b, buf, sizeof(buf));
    tlv_put_u32(&b, 0x10U, 1U);        /* num_clients = 1 */
    tlv_put_u8(&b,  0x13U, nm_modem);  /* nm_modem = 0x0E */
    tlv_put_u8(&b,  0x14U, 1U);        /* bdf_support = 1 */
    tlv_put_u8(&b,  0x16U, 1U);        /* m3_support = 1 */
    tlv_put_u8(&b,  0x17U, 1U);        /* m3_cache_support = 1 */
    tlv_put_u8(&b,  0x1AU, 0U);        /* cal_done = 0 */
    tlv_put_u8(&b,  0x1CU, 0U);        /* mem_cfg_mode = DEFAULT (0) */
    tlv_put_u64(&b, 0x27U, feat);      /* feature_list = BIT(3)|BIT(4) */
    if (b.overflow)
        return false;

    if (!qmi_send_and_wait(q, QMI_WLFW_HOST_CAP_REQ, buf, (uint16_t)b.len, 3000))
        return false;
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        fprintf(stderr, "[%5llu ms] ERR: HOST_CAP failed result=%u err=0x%x\n",
                wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
        return false;
    }

    printf("[%5llu ms] QMI HOST_CAP_RESP: SUCCESS (nm_modem=0x%02x feat=0x%llx)\n",
           wcn_elapsed_ms(q->mhi), nm_modem, feat);
    return true;
}

static void qmi_free_fwmem_only(wcn_qmi_ctx_t *q)
{
    for (uint32_t i = 0; i < q->fwmem_count; i++)
        wcn_dma_free(q->mhi, &q->fwmem[i]);
    q->fwmem_count = 0;
}

static bool qmi_step_target_mem(wcn_qmi_ctx_t *q)
{
    for (uint32_t attempt = 0; attempt < 3U; attempt++) {
        uint64_t deadline = wcn_now_ms() + 10000ULL;
        uint32_t nseg;
        bool alloc_ok = true;
        uint8_t tlv_payload[1 + WCN_QMI_MAX_MEM_SEGS * sizeof(qmi_mem_seg_resp_wire_t)];
        uint8_t req_buf[sizeof(tlv_payload) + 16];
        qmi_tlv_builder_t b;

        while (!q->req_mem_pending && wcn_now_ms() < deadline) {
            wcn_mhi_poll(q->mhi, 5, false);
            if (q->mhi->fatal_error)
                return false;
        }
        if (!q->req_mem_pending) {
            fprintf(stderr, "[%5llu ms] ERR: timed out waiting for REQUEST_MEM_IND (attempt %u)\n",
                    wcn_elapsed_ms(q->mhi), attempt + 1U);
            return false;
        }
        q->req_mem_pending = false;
        nseg = q->req_mem_count;

        /* Free any previous attempt allocations */
        qmi_free_fwmem_only(q);

        if (nseg == 0 || nseg > WCN_QMI_MAX_MEM_SEGS) {
            alloc_ok = false;
        } else {
            for (uint32_t i = 0; i < nseg; i++) {
                uint32_t sz = q->req_mem_segs[i].size;
                uint32_t align = 4096U;

                if (sz == 0) {
                    alloc_ok = false;
                    break;
                }
                while (align < sz && align < WCN_MAX_DMA_ALIGN)
                    align <<= 1;

                /* If required power-of-two alignment exceeds driver cap (4 MB),
                 * reply mem_seg_len=0 so firmware splits into <=2 MB chunks! */
                if (align < sz || align > WCN_MAX_DMA_ALIGN) {
                    printf("[%5llu ms] QMI MEM: seg[%u] size=%u exceeds 4MB power-of-2 align cap -> requesting FW chunk split\n",
                           wcn_elapsed_ms(q->mhi), i, sz);
                    alloc_ok = false;
                    break;
                }

                /* max_phys=0 -> <4GB preferred with automatic 36-bit fallback */
                if (!wcn_dma_alloc(q->mhi, sz, align, 0, &q->fwmem[i])) {
                    printf("[%5llu ms] QMI MEM: seg[%u] alloc(%u B, align=%u) failed -> requesting FW chunk split\n",
                           wcn_elapsed_ms(q->mhi), i, sz, align);
                    alloc_ok = false;
                    break;
                }

                q->fwmem_types[i]     = q->req_mem_segs[i].type;
                q->fwmem_req_sizes[i] = sz;
                q->fwmem_count        = i + 1U;
            }
        }

        if (!alloc_ok) {
            /* Free partial allocations before returning empty mem_seg_len=0 */
            qmi_free_fwmem_only(q);
            tlv_payload[0] = 0;
            tlv_init(&b, req_buf, sizeof(req_buf));
            tlv_put_raw(&b, 0x01U, tlv_payload, 1U);

            printf("[%5llu ms] QMI RESPOND_MEM_REQ: sending mem_seg_len=0 (asking FW to split chunks)\n",
                   wcn_elapsed_ms(q->mhi));
            if (!qmi_send_and_wait(q, QMI_WLFW_RESPOND_MEM_REQ, req_buf, (uint16_t)b.len, 3000))
                return false;
            printf("[%5llu ms] QMI RESPOND_MEM_RESP (empty): result=%u err=0x%x (expecting retry IND)\n",
                   wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
            continue;
        }

        /* Build TLV 0x01: u8 count + count * 17B entries */
        tlv_payload[0] = (uint8_t)nseg;
        for (uint32_t i = 0; i < nseg; i++) {
            uint8_t *dst = tlv_payload + 1U + (size_t)i * sizeof(qmi_mem_seg_resp_wire_t);
            wr_le64(dst + 0,  q->fwmem[i].phys);
            wr_le32(dst + 8,  q->fwmem_req_sizes[i]);
            wr_le32(dst + 12, (uint32_t)q->fwmem_types[i]);
            dst[16] = 0; /* restore = 0 */
            printf("[%5llu ms] QMI MEM seg[%u]: phys=0x%09llx size=%u type=%d (%s)\n",
                   wcn_elapsed_ms(q->mhi), i, q->fwmem[i].phys,
                   q->fwmem_req_sizes[i], q->fwmem_types[i],
                   qmi_mem_type_name(q->fwmem_types[i]));
        }

        MemoryBarrier();
        tlv_init(&b, req_buf, sizeof(req_buf));
        tlv_put_raw(&b, 0x01U, tlv_payload,
                    (uint16_t)(1U + nseg * sizeof(qmi_mem_seg_resp_wire_t)));
        if (b.overflow)
            return false;

        if (!qmi_send_and_wait(q, QMI_WLFW_RESPOND_MEM_REQ, req_buf, (uint16_t)b.len, 3000))
            return false;
        if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
            fprintf(stderr, "[%5llu ms] ERR: RESPOND_MEM_RESP failed result=%u err=0x%x\n",
                    wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
            return false;
        }

        printf("[%5llu ms] QMI RESPOND_MEM_RESP: SUCCESS (%u segments committed)\n",
               wcn_elapsed_ms(q->mhi), nseg);

        /* Wait for FW_MEM_READY_IND (0x0037) */
        deadline = wcn_now_ms() + 10000ULL;
        while (!q->fw_mem_ready && wcn_now_ms() < deadline) {
            wcn_mhi_poll(q->mhi, 5, false);
            if (q->mhi->fatal_error)
                return false;
        }
        if (!q->fw_mem_ready) {
            fprintf(stderr, "[%5llu ms] ERR: timed out waiting for FW_MEM_READY_IND (0x0037)\n",
                    wcn_elapsed_ms(q->mhi));
            return false;
        }
        return true;
    }

    fprintf(stderr, "[%5llu ms] ERR: failed target memory negotiation after 3 attempts\n",
            wcn_elapsed_ms(q->mhi));
    return false;
}

static bool qmi_step_target_cap(wcn_qmi_ctx_t *q)
{
    size_t off = 0;
    bool have_board_id = false;

    if (!qmi_send_and_wait(q, QMI_WLFW_CAP_REQ, NULL, 0, 3000))
        return false;
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        fprintf(stderr, "[%5llu ms] ERR: CAP_RESP failed result=%u err=0x%x\n",
                wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
        return false;
    }

    while (off + 3U <= q->resp_body_len) {
        uint8_t  tag  = q->resp_body[off];
        uint16_t tlen = rd_le16(q->resp_body + off + 1);
        const uint8_t *v;
        off += 3U;
        if (off + tlen > q->resp_body_len)
            break;
        v = q->resp_body + off;

        switch (tag) {
        case 0x10U: /* chip_info */
            if (tlen >= 8U) {
                q->target.chip_id     = rd_le32(v);
                q->target.chip_family = rd_le32(v + 4);
            }
            break;
        case 0x11U: /* board_info */
            if (tlen >= 4U) {
                q->target.board_id = rd_le32(v);
                have_board_id = true;
            }
            break;
        case 0x12U: /* soc_info */
            if (tlen >= 4U)
                q->target.soc_id = rd_le32(v);
            break;
        case 0x13U: /* fw_version_info: u32 fw_version + nested u8 len + char[] */
            if (tlen >= 5U) {
                uint8_t slen = v[4];
                size_t copy_len;
                q->target.fw_version = rd_le32(v);
                if (5U + slen <= tlen) {
                    copy_len = slen;
                    if (copy_len >= sizeof(q->target.fw_build_timestamp))
                        copy_len = sizeof(q->target.fw_build_timestamp) - 1U;
                    memcpy(q->target.fw_build_timestamp, v + 5, copy_len);
                    q->target.fw_build_timestamp[copy_len] = '\0';
                }
            }
            break;
        case 0x14U: { /* fw_build_id: top-level QMI string (raw tlen bytes) */
            size_t copy_len = tlen;
            if (copy_len >= sizeof(q->target.fw_build_id))
                copy_len = sizeof(q->target.fw_build_id) - 1U;
            memcpy(q->target.fw_build_id, v, copy_len);
            q->target.fw_build_id[copy_len] = '\0';
            break;
        }
        case 0x15U:
            if (tlen >= 1U)
                q->target.num_macs = v[0];
            break;
        case 0x16U:
            if (tlen >= 4U)
                q->target.voltage_mv = rd_le32(v);
            break;
        case 0x17U:
            if (tlen >= 4U)
                q->target.time_freq_hz = rd_le32(v);
            break;
        case 0x18U:
            if (tlen >= 4U)
                q->target.otp_version = rd_le32(v);
            break;
        case 0x19U:
            if (tlen >= 4U)
                q->target.eeprom_read_timeout = rd_le32(v);
            break;
        case 0x1AU:
            if (tlen >= 8U)
                q->target.fw_caps = rd_le64(v);
            break;
        case 0x1BU:
            if (tlen >= 4U)
                q->target.rd_card_chain_cap = rd_le32(v);
            break;
        case 0x1CU: { /* dev_mem static array of { u64 start, u64 size } */
            uint32_t cnt = (uint32_t)(tlen / 16U);
            if (cnt > WCN_QMI_MAX_DEV_MEM)
                cnt = WCN_QMI_MAX_DEV_MEM;
            q->target.dev_mem_count = cnt;
            for (uint32_t i = 0; i < cnt; i++) {
                q->target.dev_mem[i].start = rd_le64(v + (size_t)i * 16U);
                q->target.dev_mem[i].size  = rd_le64(v + (size_t)i * 16U + 8U);
            }
            break;
        }
        default:
            break;
        }
        off += tlen;
    }

    if (!have_board_id)
        q->target.board_id = 0xFFU;

    printf("[%5llu ms] QMI CAP_RESP: chip_id=0x%x chip_family=0x%x board_id=0x%x soc_id=0x%x num_macs=%u\n",
           wcn_elapsed_ms(q->mhi), q->target.chip_id, q->target.chip_family,
           q->target.board_id, q->target.soc_id, q->target.num_macs);
    printf("           fw_version=0x%08x ts='%s'\n",
           q->target.fw_version, q->target.fw_build_timestamp);
    printf("           fw_build_id='%s'\n", q->target.fw_build_id);
    if (q->target.fw_caps != 0 || q->target.otp_version != 0) {
        printf("           fw_caps=0x%llx otp=0x%x chain_cap=%u voltage=%u mV freq=%u Hz\n",
               q->target.fw_caps, q->target.otp_version, q->target.rd_card_chain_cap,
               q->target.voltage_mv, q->target.time_freq_hz);
    }
    for (uint32_t i = 0; i < q->target.dev_mem_count; i++) {
        if (q->target.dev_mem[i].size != 0) {
            printf("           dev_mem[%u]: start=0x%llx size=0x%llx\n",
                   i, q->target.dev_mem[i].start, q->target.dev_mem[i].size);
        }
    }
    return true;
}

/* ---- board-2.bin parser & chunked BDF_DOWNLOAD_REQ ---- */

static bool board2_parse_subies(const uint8_t *buf, size_t len, const char *target_name,
                                const uint8_t **out_data, size_t *out_len)
{
    size_t target_len = strlen(target_name);
    bool matched = false;

    while (len > sizeof(board_fw_ie_hdr_t)) {
        board_fw_ie_hdr_t hdr;
        size_t padded;
        memcpy(&hdr, buf, sizeof(hdr));
        buf += sizeof(hdr);
        len -= sizeof(hdr);
        padded = roundup4(hdr.len);
        if (len < padded)
            return false;

        if (hdr.id == WCN_BD_SUBIE_NAME) {
            if (hdr.len == target_len && memcmp(buf, target_name, target_len) == 0)
                matched = true;
        } else if (hdr.id == WCN_BD_SUBIE_DATA) {
            if (matched) {
                *out_data = buf;
                *out_len  = hdr.len;
                return true;
            }
        }

        buf += padded;
        len -= padded;
    }
    return false;
}

static bool board2_find_entry(const uint8_t *file_buf, size_t file_len,
                              uint32_t top_ie_id, const char *target_name,
                              const uint8_t **out_data, size_t *out_len)
{
    size_t magic_raw = strlen(WCN_BOARD_MAGIC) + 1U; /* includes NUL */
    size_t magic_pad = roundup4(magic_raw);
    const uint8_t *p;
    size_t rem;

    *out_data = NULL;
    *out_len  = 0;

    if (file_len < magic_pad || memcmp(file_buf, WCN_BOARD_MAGIC, magic_raw) != 0) {
        fprintf(stderr, "ERR: invalid board-2.bin magic\n");
        return false;
    }

    p   = file_buf + magic_pad;
    rem = file_len - magic_pad;

    while (rem > sizeof(board_fw_ie_hdr_t)) {
        board_fw_ie_hdr_t hdr;
        size_t padded;
        memcpy(&hdr, p, sizeof(hdr));
        p   += sizeof(hdr);
        rem -= sizeof(hdr);
        padded = roundup4(hdr.len);
        if (rem < padded)
            return false;

        if (hdr.id == top_ie_id) {
            if (board2_parse_subies(p, hdr.len, target_name, out_data, out_len))
                return true;
        }

        p   += padded;
        rem -= padded;
    }
    return false;
}

static bool qmi_upload_bdf_blob(wcn_qmi_ctx_t *q, const uint8_t *data, size_t len,
                                uint8_t bdf_type, const char *label)
{
    uint32_t total = (uint32_t)((len > WCN_WCN7850_BOARD_SIZE_CAP)
                                ? WCN_WCN7850_BOARD_SIZE_CAP : len);
    uint32_t remaining = total;
    uint32_t seg_id = 0;
    const uint8_t *p = data;
    uint8_t req_buf[WCN_BDF_MAX_CHUNK + 128];

    if (total == 0) {
        fprintf(stderr, "[%5llu ms] ERR: empty %s blob\n", wcn_elapsed_ms(q->mhi), label);
        return false;
    }

    while (remaining > 0) {
        uint16_t chunk = (remaining > WCN_BDF_MAX_CHUNK)
                         ? (uint16_t)WCN_BDF_MAX_CHUNK : (uint16_t)remaining;
        uint8_t  is_end = (remaining <= WCN_BDF_MAX_CHUNK) ? 1U : 0U;
        qmi_tlv_builder_t b;

        tlv_init(&b, req_buf, sizeof(req_buf));
        tlv_put_u8(&b,  0x01U, 1U);                  /* valid = 1 */
        tlv_put_u32(&b, 0x10U, q->target.board_id);  /* file_id = board_id */
        tlv_put_u32(&b, 0x11U, remaining);           /* total_size = remaining (ath12k/qwz exact) */
        tlv_put_u32(&b, 0x12U, seg_id);              /* seg_id */
        tlv_put_u16len_bytes(&b, 0x13U, p, chunk);   /* data (u16 len + bytes) */
        tlv_put_u8(&b,  0x14U, is_end);              /* end */
        tlv_put_u8(&b,  0x15U, bdf_type);            /* bdf_type */
        if (b.overflow)
            return false;

        if (!qmi_send_and_wait(q, QMI_WLFW_BDF_DOWNLOAD_REQ, req_buf, (uint16_t)b.len, 3000)) {
            fprintf(stderr, "[%5llu ms] ERR: %s seg %u timed out\n",
                    wcn_elapsed_ms(q->mhi), label, seg_id);
            return false;
        }
        if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
            fprintf(stderr, "[%5llu ms] ERR: %s seg %u failed result=%u err=0x%x\n",
                    wcn_elapsed_ms(q->mhi), label, seg_id, q->resp_result, q->resp_error);
            return false;
        }

        remaining -= chunk;
        p         += chunk;
        seg_id++;
    }

    printf("[%5llu ms] QMI BDF_DOWNLOAD (%s, type=%u): OK (%u B in %u chunks)\n",
           wcn_elapsed_ms(q->mhi), label, bdf_type, total, seg_id);
    return true;
}

static bool qmi_step_bdf_and_regdb(wcn_qmi_ctx_t *q, const char *board2_path)
{
    uint8_t *file_buf = NULL;
    size_t file_len = 0;
    char primary_name[200];
    char fallback_board[128];
    const uint8_t *blob = NULL;
    size_t blob_len = 0;
    uint8_t bdf_type;
    bool ok = false;

    file_buf = wcn_read_file(board2_path, &file_len);
    if (!file_buf)
        return false;

    snprintf(primary_name, sizeof(primary_name),
             "bus=pci,vendor=%04x,device=%04x,subsystem-vendor=%04x,subsystem-device=%04x,"
             "qmi-chip-id=%u,qmi-board-id=%u",
             q->mhi->pci.VendorId, q->mhi->pci.DeviceId,
             q->mhi->pci.SubsysVendorId, q->mhi->pci.SubsysDeviceId,
             q->target.chip_id, q->target.board_id);
    snprintf(fallback_board, sizeof(fallback_board),
             "bus=pci,qmi-chip-id=%u,qmi-board-id=%u",
             q->target.chip_id, q->target.board_id);

    /* 1. Upload REGDB first (exact ath12k/qwz order) */
    if (!board2_find_entry(file_buf, file_len, WCN_BD_IE_REGDB, primary_name, &blob, &blob_len)) {
        if (!board2_find_entry(file_buf, file_len, WCN_BD_IE_REGDB, "bus=pci", &blob, &blob_len)) {
            fprintf(stderr, "[%5llu ms] ERR: REGDB not found in %s\n",
                    wcn_elapsed_ms(q->mhi), board2_path);
            goto out;
        }
        printf("[%5llu ms] board-2.bin: matched REGDB 'bus=pci' (%zu B)\n",
               wcn_elapsed_ms(q->mhi), blob_len);
    } else {
        printf("[%5llu ms] board-2.bin: matched REGDB '%s' (%zu B)\n",
               wcn_elapsed_ms(q->mhi), primary_name, blob_len);
    }
    q->target.regdb_size = (uint32_t)blob_len;
    if (!qmi_upload_bdf_blob(q, blob, blob_len, WCN_BDF_TYPE_REGDB, "REGDB"))
        goto out;

    /* 2. Upload BOARD (BDF) second */
    if (board2_find_entry(file_buf, file_len, WCN_BD_IE_BOARD, primary_name, &blob, &blob_len)) {
        snprintf(q->target.bdf_matched_name, sizeof(q->target.bdf_matched_name), "%s", primary_name);
    } else if (board2_find_entry(file_buf, file_len, WCN_BD_IE_BOARD, fallback_board, &blob, &blob_len)) {
        snprintf(q->target.bdf_matched_name, sizeof(q->target.bdf_matched_name), "%s", fallback_board);
    } else {
        fprintf(stderr, "[%5llu ms] ERR: BDF not found for '%s' in %s\n",
                wcn_elapsed_ms(q->mhi), primary_name, board2_path);
        goto out;
    }

    bdf_type = (blob_len >= 4U && memcmp(blob, "\x7F" "ELF", 4U) == 0)
               ? WCN_BDF_TYPE_ELF : WCN_BDF_TYPE_BIN;
    q->target.bdf_size = (uint32_t)blob_len;
    q->target.bdf_type = bdf_type;
    printf("[%5llu ms] board-2.bin: matched BOARD '%s' (%zu B, %s)\n",
           wcn_elapsed_ms(q->mhi), q->target.bdf_matched_name, blob_len,
           (bdf_type == WCN_BDF_TYPE_ELF) ? "ELF" : "BIN");

    if (!qmi_upload_bdf_blob(q, blob, blob_len, bdf_type, "BDF"))
        goto out;

    ok = true;
out:
    free(file_buf);
    return ok;
}

static bool qmi_step_m3_info(wcn_qmi_ctx_t *q, const char *m3_path)
{
    uint8_t *m3_file = NULL;
    size_t m3_len = 0;
    uint8_t req_buf[64];
    qmi_tlv_builder_t b;

    m3_file = wcn_read_file(m3_path, &m3_len);
    if (!m3_file || m3_len == 0 || m3_len > 0xFFFFFFFFULL) {
        free(m3_file);
        return false;
    }

    if (!wcn_dma_alloc(q->mhi, (uint32_t)m3_len, 65536U, 0, &q->m3_dma)) {
        free(m3_file);
        return false;
    }
    memcpy(q->m3_dma.va, m3_file, m3_len);
    MemoryBarrier();
    free(m3_file);

    q->target.m3_size = (uint32_t)m3_len;

    tlv_init(&b, req_buf, sizeof(req_buf));
    tlv_put_u64(&b, 0x01U, q->m3_dma.phys);
    tlv_put_u32(&b, 0x02U, (uint32_t)m3_len);
    if (b.overflow)
        return false;

    if (!qmi_send_and_wait(q, QMI_WLFW_M3_INFO_REQ, req_buf, (uint16_t)b.len, 5000))
        return false;
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        fprintf(stderr, "[%5llu ms] ERR: M3_INFO_RESP failed result=%u err=0x%x\n",
                wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
        return false;
    }

    printf("[%5llu ms] QMI M3_INFO_RESP: SUCCESS (phys=0x%09llx size=%u B)\n",
           wcn_elapsed_ms(q->mhi), q->m3_dma.phys, q->target.m3_size);
    return true;
}

static bool qmi_step_wait_fw_ready(wcn_qmi_ctx_t *q, uint32_t timeout_ms)
{
    uint64_t deadline = wcn_now_ms() + timeout_ms;
    while (!q->fw_ready && wcn_now_ms() < deadline) {
        wcn_mhi_poll(q->mhi, 5, false);
        if (q->mhi->fatal_error) {
            fprintf(stderr, "[%5llu ms] ERR: MHI fatal error while waiting for FW_READY_IND\n",
                    wcn_elapsed_ms(q->mhi));
            return false;
        }
    }
    if (!q->fw_ready) {
        fprintf(stderr, "[%5llu ms] ERR: timed out waiting for FW_READY_IND (0x0038)\n",
                wcn_elapsed_ms(q->mhi));
        return false;
    }
    return true;
}

static bool qmi_step_wlan_ini(wcn_qmi_ctx_t *q)
{
    uint8_t req_buf[32];
    qmi_tlv_builder_t b;

    tlv_init(&b, req_buf, sizeof(req_buf));
    tlv_put_u8(&b, 0x10U, 1U); /* enablefwlog = 1 */
    if (b.overflow)
        return false;

    if (!qmi_send_and_wait(q, QMI_WLFW_WLAN_INI_REQ, req_buf, (uint16_t)b.len, 3000))
        return false;
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        fprintf(stderr, "[%5llu ms] ERR: WLAN_INI_RESP failed result=%u err=0x%x\n",
                wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
        return false;
    }

    printf("[%5llu ms] QMI WLAN_INI_RESP (0x002F): SUCCESS (enablefwlog=1)\n",
           wcn_elapsed_ms(q->mhi));
    return true;
}

/* ---- Public API ---- */

void wcn_qmi_init(wcn_qmi_ctx_t *q, wcn_mhi_ctx_t *mhi, bool verbose)
{
    memset(q, 0, sizeof(*q));
    q->mhi         = mhi;
    q->verbose     = verbose;
    q->peer_node   = QRTR_DEFAULT_PEER_NODE;
    q->next_txn_id = 1;
}

bool wcn_qmi_boot(wcn_qmi_ctx_t *q, const char *board2_path,
                  const char *m3_path, bool send_wlan_ini)
{
    if (!qmi_wait_server(q, 5000))
        return false;
    if (!qmi_step_phy_cap(q))
        return false;
    if (!qmi_step_ind_register(q))
        return false;
    if (!qmi_step_host_cap(q))
        return false;
    if (!qmi_step_target_mem(q))
        return false;
    if (!qmi_step_target_cap(q))
        return false;
    if (!qmi_step_bdf_and_regdb(q, board2_path))
        return false;
    if (!qmi_step_m3_info(q, m3_path))
        return false;
    if (!qmi_step_wait_fw_ready(q, 10000))
        return false;
    if (send_wlan_ini) {
        if (!qmi_step_wlan_ini(q))
            return false;
    }
    return true;
}

bool wcn_qmi_wlan_ini_send(wcn_qmi_ctx_t *q)
{
    return qmi_step_wlan_ini(q);
}

bool wcn_qmi_wlan_cfg_send(wcn_qmi_ctx_t *q,
                           const wcn_qmi_ce_tgt_cfg_t *tgt_cfg, uint32_t tgt_cnt,
                           const wcn_qmi_ce_svc_cfg_t *svc_cfg, uint32_t svc_cnt,
                           const uint32_t *shadow_v3, uint32_t shadow_cnt)
{
    uint8_t req_buf[1024];
    uint8_t tmp[512];
    qmi_tlv_builder_t b;
    const char *host_ver = "WIN";

    if (tgt_cnt > 12U || svc_cnt > 24U || shadow_cnt > 60U)
        return false;

    tlv_init(&b, req_buf, sizeof(req_buf));

    /* TLV 0x10: host_version (top-level QMI string, no NUL) */
    tlv_put_raw(&b, 0x10U, host_ver, (uint16_t)strlen(host_ver));

    /* TLV 0x11: tgt_cfg (u8 len + len * 20B) */
    tmp[0] = (uint8_t)tgt_cnt;
    for (uint32_t i = 0; i < tgt_cnt; i++) {
        uint8_t *p = tmp + 1U + (size_t)i * 20U;
        wr_le32(p + 0,  tgt_cfg[i].pipe_num);
        wr_le32(p + 4,  (uint32_t)tgt_cfg[i].pipe_dir);
        wr_le32(p + 8,  tgt_cfg[i].nentries);
        wr_le32(p + 12, tgt_cfg[i].nbytes_max);
        wr_le32(p + 16, tgt_cfg[i].flags);
    }
    tlv_put_raw(&b, 0x11U, tmp, (uint16_t)(1U + tgt_cnt * 20U));

    /* TLV 0x12: svc_cfg (u8 len + len * 12B) */
    tmp[0] = (uint8_t)svc_cnt;
    for (uint32_t i = 0; i < svc_cnt; i++) {
        uint8_t *p = tmp + 1U + (size_t)i * 12U;
        wr_le32(p + 0, svc_cfg[i].service_id);
        wr_le32(p + 4, (uint32_t)svc_cfg[i].pipe_dir);
        wr_le32(p + 8, svc_cfg[i].pipe_num);
    }
    tlv_put_raw(&b, 0x12U, tmp, (uint16_t)(1U + svc_cnt * 12U));

    /* TLV 0x17: shadow_reg_v3 (u8 len + len * 4B) */
    if (shadow_v3 && shadow_cnt > 0) {
        tmp[0] = (uint8_t)shadow_cnt;
        for (uint32_t i = 0; i < shadow_cnt; i++)
            wr_le32(tmp + 1U + (size_t)i * 4U, shadow_v3[i]);
        tlv_put_raw(&b, 0x17U, tmp, (uint16_t)(1U + shadow_cnt * 4U));
    }

    if (b.overflow)
        return false;

    if (!qmi_send_and_wait(q, QMI_WLFW_WLAN_CFG_REQ, req_buf, (uint16_t)b.len, 3000))
        return false;
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        fprintf(stderr, "[%5llu ms] ERR: WLAN_CFG_RESP failed result=%u err=0x%x\n",
                wcn_elapsed_ms(q->mhi), q->resp_result, q->resp_error);
        return false;
    }

    printf("[%5llu ms] QMI WLAN_CFG_RESP (0x0023): SUCCESS (ce=%u svc=%u shadow_v3=%u, %zu B)\n",
           wcn_elapsed_ms(q->mhi), tgt_cnt, svc_cnt, shadow_cnt, b.len);
    return true;
}

bool wcn_qmi_wlan_mode_send(wcn_qmi_ctx_t *q, uint32_t mode)
{
    uint8_t req_buf[32];
    qmi_tlv_builder_t b;

    tlv_init(&b, req_buf, sizeof(req_buf));
    tlv_put_u32(&b, 0x01U, mode); /* mode */
    tlv_put_u8(&b,  0x10U, 0U);   /* hw_debug = 0 */
    if (b.overflow)
        return false;

    if (!qmi_send_and_wait(q, QMI_WLFW_WLAN_MODE_REQ, req_buf, (uint16_t)b.len, 3000)) {
        if (mode == WCN_QMI_FW_MODE_OFF) {
            printf("[%5llu ms] QMI WLAN_MODE_REQ (OFF): timeout ignored during shutdown\n",
                   wcn_elapsed_ms(q->mhi));
            return true;
        }
        return false;
    }
    if (q->resp_result != QMI_RESULT_SUCCESS_V01) {
        fprintf(stderr, "[%5llu ms] ERR: WLAN_MODE_RESP(mode=%u) failed result=%u err=0x%x\n",
                wcn_elapsed_ms(q->mhi), mode, q->resp_result, q->resp_error);
        return false;
    }

    printf("[%5llu ms] QMI WLAN_MODE_RESP (0x0022, mode=%u): SUCCESS\n",
           wcn_elapsed_ms(q->mhi), mode);
    return true;
}

void wcn_qmi_free_dma(wcn_qmi_ctx_t *q)
{
    if (!q || !q->mhi)
        return;
    wcn_dma_free(q->mhi, &q->m3_dma);
    qmi_free_fwmem_only(q);
}
