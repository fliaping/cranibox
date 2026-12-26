#include "tailrtc_internal.h"

#include <string.h>

#define STUN_MAGIC_COOKIE 0x2112A442u
#define STUN_FINGERPRINT_XOR 0x5354554Eu

#define STUN_METHOD_BINDING_REQUEST        0x0001u
#define STUN_METHOD_BINDING_RESPONSE       0x0101u
#define STUN_METHOD_BINDING_ERROR_RESPONSE 0x0111u

#define STUN_ATTR_USERNAME                 0x0006u
#define STUN_ATTR_MESSAGE_INTEGRITY        0x0008u
#define STUN_ATTR_ERROR_CODE               0x0009u
#define STUN_ATTR_MESSAGE_INTEGRITY_SHA256 0x001Cu
#define STUN_ATTR_XOR_MAPPED_ADDRESS       0x0020u
#define STUN_ATTR_PRIORITY                 0x0024u
#define STUN_ATTR_USE_CANDIDATE            0x0025u
#define STUN_ATTR_FINGERPRINT              0x8028u
#define STUN_ATTR_ICE_CONTROLLED           0x8029u

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void wr_be64(uint8_t *p, uint64_t v)
{
    wr_be32(p, (uint32_t)(v >> 32));
    wr_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

uint32_t tailrtc_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

tailrtc_pkt_kind_t tailrtc_demux_packet(const uint8_t *buf, size_t len)
{
    if (!buf || len < 2) {
        return TAILRTC_PKT_UNKNOWN;
    }
    uint8_t b0 = buf[0];
    if (b0 <= 3u) {
        return TAILRTC_PKT_STUN;
    }
    if (b0 >= 20u && b0 <= 63u) {
        return TAILRTC_PKT_DTLS;
    }
    if (b0 >= 128u && b0 <= 191u) {
        /* RFC 5761 §4: RTCP packet types 192..223 (do not mask M bit) */
        if (buf[1] >= 192u && buf[1] <= 223u) {
            return TAILRTC_PKT_RTCP;
        }
        return TAILRTC_PKT_RTP;
    }
    return TAILRTC_PKT_UNKNOWN;
}

static int hmac_sha1(const char *key, const uint8_t *data, size_t len, uint8_t out[20])
{
    return tailrtc_hmac_sha1((const uint8_t *)key, strlen(key), data, len, out);
}

static int hmac_sha256(const char *key, const uint8_t *data, size_t len, uint8_t out[32])
{
    return tailrtc_hmac_sha256((const uint8_t *)key, strlen(key), data, len, out);
}

static int ct_memeq(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

int tailrtc_sockaddr_eq(const struct sockaddr *a, const struct sockaddr *b)
{
    if (!a || !b) {
        return 0;
    }

    uint32_t a_v4 = 0, b_v4 = 0;
    uint16_t a_port = 0, b_port = 0;
    int a_is_v4 = 0, b_is_v4 = 0;

    if (a->sa_family == AF_INET) {
        const struct sockaddr_in *sa = (const struct sockaddr_in *)a;
        a_v4 = sa->sin_addr.s_addr;
        a_port = sa->sin_port;
        a_is_v4 = 1;
    } else if (a->sa_family == AF_INET6) {
        const struct sockaddr_in6 *sa6 = (const struct sockaddr_in6 *)a;
        a_port = sa6->sin6_port;
        if (IN6_IS_ADDR_V4MAPPED(&sa6->sin6_addr)) {
            memcpy(&a_v4, sa6->sin6_addr.s6_addr + 12, 4);
            a_is_v4 = 1;
        }
    } else {
        return 0;
    }

    if (b->sa_family == AF_INET) {
        const struct sockaddr_in *sb = (const struct sockaddr_in *)b;
        b_v4 = sb->sin_addr.s_addr;
        b_port = sb->sin_port;
        b_is_v4 = 1;
    } else if (b->sa_family == AF_INET6) {
        const struct sockaddr_in6 *sb6 = (const struct sockaddr_in6 *)b;
        b_port = sb6->sin6_port;
        if (IN6_IS_ADDR_V4MAPPED(&sb6->sin6_addr)) {
            memcpy(&b_v4, sb6->sin6_addr.s6_addr + 12, 4);
            b_is_v4 = 1;
        }
    } else {
        return 0;
    }

    if (a_port != b_port) {
        return 0;
    }
    if (a_is_v4 && b_is_v4) {
        return a_v4 == b_v4;
    }
    if (!a_is_v4 && !b_is_v4) {
        const struct sockaddr_in6 *sa6 = (const struct sockaddr_in6 *)a;
        const struct sockaddr_in6 *sb6 = (const struct sockaddr_in6 *)b;
        return memcmp(&sa6->sin6_addr, &sb6->sin6_addr, sizeof(struct in6_addr)) == 0 &&
               sa6->sin6_scope_id == sb6->sin6_scope_id;
    }
    return 0;
}

static int verify_stun_mi(const uint8_t *pkt, size_t offset, size_t val_off, const char *pwd)
{
    uint8_t tmp[1500];
    if (!pwd || pwd[0] == '\0' || offset > sizeof(tmp) || offset < 20u) {
        return 0;
    }
    memcpy(tmp, pkt, offset);
    wr_be16(tmp + 2, (uint16_t)(offset - 20u + 24u));
    uint8_t expected[20];
    if (hmac_sha1(pwd, tmp, offset, expected) != 0) {
        return 0;
    }
    return ct_memeq(expected, pkt + val_off, 20);
}

static int verify_stun_mi_sha256(const uint8_t *pkt, size_t offset, size_t val_off, const char *pwd)
{
    uint8_t tmp[1500];
    if (!pwd || pwd[0] == '\0' || offset > sizeof(tmp) || offset < 20u) {
        return 0;
    }
    memcpy(tmp, pkt, offset);
    wr_be16(tmp + 2, (uint16_t)(offset - 20u + 36u));
    uint8_t expected[32];
    if (hmac_sha256(pwd, tmp, offset, expected) != 0) {
        return 0;
    }
    return ct_memeq(expected, pkt + val_off, 32);
}

static int verify_stun_fingerprint(const uint8_t *pkt, size_t offset, size_t val_off)
{
    uint32_t expected_fp = tailrtc_crc32(pkt, offset) ^ STUN_FINGERPRINT_XOR;
    uint32_t actual_fp = rd_be32(pkt + val_off);
    return actual_fp == expected_fp;
}

static int is_zero_tx_id(const uint8_t id[12])
{
    uint8_t acc = 0;
    for (size_t i = 0; i < 12; i++) {
        acc |= id[i];
    }
    return acc == 0;
}

int tailrtc_stun_build_binding_response(const uint8_t tx_id[12],
                                        const struct sockaddr *mapped_addr,
                                        const char *local_pwd,
                                        int use_sha256,
                                        uint8_t *out_buf,
                                        size_t out_cap)
{
    if (!tx_id || !mapped_addr || !local_pwd || local_pwd[0] == '\0' || !out_buf) {
        return -1;
    }

    int is_v6 = 0;
    uint16_t host_port = 0;
    uint32_t host_ip4 = 0;
    uint8_t ip6[16];

    if (mapped_addr->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)mapped_addr;
        host_port = ntohs(sin->sin_port);
        host_ip4 = ntohl(sin->sin_addr.s_addr);
    } else if (mapped_addr->sa_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)mapped_addr;
        host_port = ntohs(sin6->sin6_port);
        if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
            uint32_t addr_be = 0;
            memcpy(&addr_be, sin6->sin6_addr.s6_addr + 12, 4);
            host_ip4 = ntohl(addr_be);
        } else {
            is_v6 = 1;
            memcpy(ip6, sin6->sin6_addr.s6_addr, 16);
        }
    } else {
        return -1;
    }

    size_t xma_attr_len = is_v6 ? 24u : 12u;
    size_t mi_attr_len = use_sha256 ? 36u : 24u;
    size_t needed = 20u + xma_attr_len + mi_attr_len + 8u;
    if (out_cap < needed) {
        return -1;
    }

    /* Build STUN Binding Success Response (RFC 5389 §15.2 / RFC 8489 §9.1.3):
     * 20 B header
     * 12 B (IPv4) or 24 B (IPv6) XOR-MAPPED-ADDRESS
     * 24 B MESSAGE-INTEGRITY or 36 B MESSAGE-INTEGRITY-SHA256
     *  8 B FINGERPRINT (CRC32 XOR 0x5354554e)
     */
    memset(out_buf, 0, needed);
    wr_be16(out_buf + 0, STUN_METHOD_BINDING_RESPONSE);
    wr_be32(out_buf + 4, STUN_MAGIC_COOKIE);
    memcpy(out_buf + 8, tx_id, 12);

    size_t pos = 20u;
    wr_be16(out_buf + pos, STUN_ATTR_XOR_MAPPED_ADDRESS);
    if (!is_v6) {
        wr_be16(out_buf + pos + 2u, 8u);
        out_buf[pos + 4u] = 0x00u;
        out_buf[pos + 5u] = 0x01u; /* IPv4 */
        wr_be16(out_buf + pos + 6u, (uint16_t)(host_port ^ (uint16_t)(STUN_MAGIC_COOKIE >> 16)));
        wr_be32(out_buf + pos + 8u, host_ip4 ^ STUN_MAGIC_COOKIE);
        pos += 12u;
    } else {
        wr_be16(out_buf + pos + 2u, 20u);
        out_buf[pos + 4u] = 0x00u;
        out_buf[pos + 5u] = 0x02u; /* IPv6 */
        wr_be16(out_buf + pos + 6u, (uint16_t)(host_port ^ (uint16_t)(STUN_MAGIC_COOKIE >> 16)));
        uint8_t xor_mask[16];
        wr_be32(xor_mask, STUN_MAGIC_COOKIE);
        memcpy(xor_mask + 4u, tx_id, 12u);
        for (size_t i = 0; i < 16u; i++) {
            out_buf[pos + 8u + i] = (uint8_t)(ip6[i] ^ xor_mask[i]);
        }
        pos += 24u;
    }

    if (use_sha256) {
        wr_be16(out_buf + 2, (uint16_t)(pos - 20u + 36u));
        uint8_t mi256[32];
        if (hmac_sha256(local_pwd, out_buf, pos, mi256) != 0) {
            return -1;
        }
        wr_be16(out_buf + pos, STUN_ATTR_MESSAGE_INTEGRITY_SHA256);
        wr_be16(out_buf + pos + 2u, 32u);
        memcpy(out_buf + pos + 4u, mi256, 32u);
        pos += 36u;
    } else {
        wr_be16(out_buf + 2, (uint16_t)(pos - 20u + 24u));
        uint8_t mi[20];
        if (hmac_sha1(local_pwd, out_buf, pos, mi) != 0) {
            return -1;
        }
        wr_be16(out_buf + pos, STUN_ATTR_MESSAGE_INTEGRITY);
        wr_be16(out_buf + pos + 2u, 20u);
        memcpy(out_buf + pos + 4u, mi, 20u);
        pos += 24u;
    }

    /* FINGERPRINT */
    wr_be16(out_buf + 2, (uint16_t)(pos - 20u + 8u));
    uint32_t fp = tailrtc_crc32(out_buf, pos) ^ STUN_FINGERPRINT_XOR;
    wr_be16(out_buf + pos, STUN_ATTR_FINGERPRINT);
    wr_be16(out_buf + pos + 2u, 4u);
    wr_be32(out_buf + pos + 4u, fp);
    pos += 8u;

    return (int)pos;
}

int tailrtc_stun_handle_packet(const uint8_t *pkt,
                               size_t pkt_len,
                               const struct sockaddr *from,
                               const char *local_ufrag,
                               const char *local_pwd,
                               const char *remote_ufrag,
                               const char *remote_pwd,
                               const tailrtc_stun_tx_t *expected_txs,
                               size_t expected_tx_count,
                               uint8_t *resp_buf,
                               size_t resp_cap,
                               int *out_is_binding_request,
                               int *out_use_candidate,
                               int *out_is_binding_response,
                               int *out_matched_tx_idx,
                               int *out_error_code)
{
    if (out_is_binding_request) *out_is_binding_request = 0;
    if (out_use_candidate) *out_use_candidate = 0;
    if (out_is_binding_response) *out_is_binding_response = 0;
    if (out_matched_tx_idx) *out_matched_tx_idx = -1;
    if (out_error_code) *out_error_code = 0;

    if (!pkt || pkt_len < 20) {
        return -1;
    }
    if (rd_be32(pkt + 4) != STUN_MAGIC_COOKIE) {
        return -1;
    }

    uint16_t msg_type = rd_be16(pkt);
    uint16_t msg_len = rd_be16(pkt + 2);
    if ((size_t)msg_len + 20u > pkt_len || (msg_len & 3u) != 0) {
        return -1;
    }

    size_t end = 20u + (size_t)msg_len;

    if (msg_type == STUN_METHOD_BINDING_RESPONSE ||
        msg_type == STUN_METHOD_BINDING_ERROR_RESPONSE) {
        /* Authenticate STUN Binding Response / Error Response:
         * matching transaction ID for this source address + valid MI / MI-SHA256 */
        if (!from || !remote_pwd || remote_pwd[0] == '\0' ||
            !expected_txs || expected_tx_count == 0) {
            return -5;
        }
        int matched_idx = -1;
        for (size_t i = 0; i < expected_tx_count; i++) {
            if (is_zero_tx_id(expected_txs[i].id)) {
                continue;
            }
            if (ct_memeq(pkt + 8, expected_txs[i].id, 12) &&
                tailrtc_sockaddr_eq(from, (const struct sockaddr *)&expected_txs[i].dest)) {
                matched_idx = (int)i;
                break;
            }
        }
        if (matched_idx < 0) {
            return -5;
        }

        int saw_mi = 0;
        int mi_valid = 0;
        int saw_mi256 = 0;
        int mi256_valid = 0;
        int saw_fp = 0;
        int error_code = 0;
        size_t offset = 20;
        while (offset + 4 <= end) {
            uint16_t attr_type = rd_be16(pkt + offset);
            uint16_t attr_len = rd_be16(pkt + offset + 2);
            size_t val_off = offset + 4;
            if (attr_len > end - val_off) {
                return -1;
            }
            if (saw_fp) {
                return -4;
            }
            if (attr_type == STUN_ATTR_MESSAGE_INTEGRITY) {
                if (saw_mi || saw_mi256 || attr_len != 20) {
                    return -3;
                }
                saw_mi = 1;
                mi_valid = verify_stun_mi(pkt, offset, val_off, remote_pwd);
                if (!mi_valid) {
                    return -3;
                }
            } else if (attr_type == STUN_ATTR_MESSAGE_INTEGRITY_SHA256) {
                if (saw_mi256 || attr_len != 32) {
                    return -3;
                }
                saw_mi256 = 1;
                mi256_valid = verify_stun_mi_sha256(pkt, offset, val_off, remote_pwd);
                if (!mi256_valid) {
                    return -3;
                }
            } else if (attr_type == STUN_ATTR_FINGERPRINT) {
                if ((!saw_mi && !saw_mi256) || attr_len != 4 ||
                    !verify_stun_fingerprint(pkt, offset, val_off)) {
                    return -4;
                }
                saw_fp = 1;
            } else if (msg_type == STUN_METHOD_BINDING_ERROR_RESPONSE &&
                       !saw_mi && !saw_mi256 &&
                       attr_type == STUN_ATTR_ERROR_CODE) {
                if (attr_len < 4) {
                    return -1;
                }
                uint8_t err_class = pkt[val_off + 2] & 0x07u;
                uint8_t err_num = pkt[val_off + 3];
                if (err_class < 3u || err_class > 6u || err_num > 99u) {
                    return -1;
                }
                error_code = (int)err_class * 100 + (int)err_num;
            }
            size_t padded = (size_t)((attr_len + 3u) & ~3u);
            if (padded > end - val_off) {
                return -1;
            }
            offset = val_off + padded;
        }

        if (!((saw_mi && mi_valid) || (saw_mi256 && mi256_valid))) {
            return -3;
        }
        if (msg_type == STUN_METHOD_BINDING_ERROR_RESPONSE) {
            if (error_code == 0) {
                return -1;
            }
            if (out_error_code) {
                *out_error_code = error_code;
            }
        } else {
            if (out_is_binding_response) {
                *out_is_binding_response = 1;
            }
        }
        if (out_matched_tx_idx) {
            *out_matched_tx_idx = matched_idx;
        }
        return 0;
    }

    if (msg_type != STUN_METHOD_BINDING_REQUEST) {
        return 0;
    }

    if (!local_ufrag || local_ufrag[0] == '\0' ||
        !local_pwd || local_pwd[0] == '\0' ||
        !remote_ufrag || remote_ufrag[0] == '\0') {
        return -1;
    }

    char expected_uname[520];
    size_t ulen = strlen(local_ufrag);
    size_t rulen = strlen(remote_ufrag);
    if (ulen + 1u + rulen >= sizeof(expected_uname)) {
        return -1;
    }
    memcpy(expected_uname, local_ufrag, ulen);
    expected_uname[ulen] = ':';
    memcpy(expected_uname + ulen + 1u, remote_ufrag, rulen);
    size_t expected_uname_len = ulen + 1u + rulen;

    /* Parse attributes: require full USERNAME + valid MESSAGE-INTEGRITY and/or
     * MESSAGE-INTEGRITY-SHA256; stop accepting USERNAME/USE-CANDIDATE after integrity. */
    int use_candidate = 0;
    int saw_username = 0;
    int saw_mi = 0;
    int mi_valid = 0;
    int saw_mi256 = 0;
    int mi256_valid = 0;
    int saw_fp = 0;
    size_t offset = 20;

    while (offset + 4 <= end) {
        uint16_t attr_type = rd_be16(pkt + offset);
        uint16_t attr_len = rd_be16(pkt + offset + 2);
        size_t val_off = offset + 4;
        if (attr_len > end - val_off) {
            return -1;
        }
        if (saw_fp) {
            return -4;
        }
        if (attr_type == STUN_ATTR_MESSAGE_INTEGRITY) {
            if (saw_mi || saw_mi256 || attr_len != 20) {
                return -3;
            }
            saw_mi = 1;
            mi_valid = verify_stun_mi(pkt, offset, val_off, local_pwd);
            if (!mi_valid) {
                return -3;
            }
        } else if (attr_type == STUN_ATTR_MESSAGE_INTEGRITY_SHA256) {
            if (saw_mi256 || attr_len != 32) {
                return -3;
            }
            saw_mi256 = 1;
            mi256_valid = verify_stun_mi_sha256(pkt, offset, val_off, local_pwd);
            if (!mi256_valid) {
                return -3;
            }
        } else if (attr_type == STUN_ATTR_FINGERPRINT) {
            if ((!saw_mi && !saw_mi256) || attr_len != 4 ||
                !verify_stun_fingerprint(pkt, offset, val_off)) {
                return -4;
            }
            saw_fp = 1;
        } else if (!saw_mi && !saw_mi256) {
            if (attr_type == STUN_ATTR_USE_CANDIDATE) {
                use_candidate = 1;
            } else if (attr_type == STUN_ATTR_USERNAME) {
                if (attr_len != expected_uname_len ||
                    !ct_memeq(pkt + val_off, (const uint8_t *)expected_uname, expected_uname_len)) {
                    return -2;
                }
                saw_username = 1;
            }
        }
        size_t padded = (size_t)((attr_len + 3u) & ~3u);
        if (padded > end - val_off) {
            return -1;
        }
        offset = val_off + padded;
    }

    if (!saw_username || !((saw_mi && mi_valid) || (saw_mi256 && mi256_valid))) {
        return -3;
    }

    if (out_is_binding_request) *out_is_binding_request = 1;
    if (out_use_candidate) *out_use_candidate = use_candidate;

    if (!from || !resp_buf || resp_cap == 0) {
        return 0;
    }

    int rlen = tailrtc_stun_build_binding_response(
        pkt + 8, from, local_pwd, saw_mi256, resp_buf, resp_cap);
    return (rlen < 0) ? 0 : rlen;
}

int tailrtc_stun_build_binding_request(const char *remote_ufrag,
                                       const char *local_ufrag,
                                       const char *remote_pwd,
                                       uint64_t tie_breaker,
                                       const uint8_t tx_id[12],
                                       uint8_t *out_buf,
                                       size_t out_cap)
{
    if (!remote_ufrag || !local_ufrag || !remote_pwd || !tx_id || !out_buf) {
        return -1;
    }

    char uname[520];
    size_t rlen = strlen(remote_ufrag);
    size_t llen = strlen(local_ufrag);
    if (rlen + 1u + llen >= sizeof(uname)) {
        return -1;
    }
    memcpy(uname, remote_ufrag, rlen);
    uname[rlen] = ':';
    memcpy(uname + rlen + 1u, local_ufrag, llen);
    size_t uname_len = rlen + 1u + llen;
    size_t uname_padded = (uname_len + 3u) & ~3u;

    /* Header(20) + USERNAME(4+padded) + PRIORITY(8) + ICE-CONTROLLED(12) + MI(24) + FP(8) */
    size_t mi_off = 20u + 4u + uname_padded + 8u + 12u;
    size_t fp_off = mi_off + 24u;
    size_t total = fp_off + 8u;
    if (total > out_cap) {
        return -1;
    }

    memset(out_buf, 0, total);
    wr_be16(out_buf + 0, STUN_METHOD_BINDING_REQUEST);
    wr_be16(out_buf + 2, (uint16_t)(mi_off - 20u + 24u));
    wr_be32(out_buf + 4, STUN_MAGIC_COOKIE);
    memcpy(out_buf + 8, tx_id, 12);

    size_t pos = 20;
    /* USERNAME */
    wr_be16(out_buf + pos, STUN_ATTR_USERNAME);
    wr_be16(out_buf + pos + 2, (uint16_t)uname_len);
    memcpy(out_buf + pos + 4, uname, uname_len);
    pos += 4u + uname_padded;

    /* PRIORITY */
    wr_be16(out_buf + pos, STUN_ATTR_PRIORITY);
    wr_be16(out_buf + pos + 2, 4);
    wr_be32(out_buf + pos + 4, 0x6E0001FFu);
    pos += 8;

    /* ICE-CONTROLLED */
    wr_be16(out_buf + pos, STUN_ATTR_ICE_CONTROLLED);
    wr_be16(out_buf + pos + 2, 8);
    wr_be64(out_buf + pos + 4, tie_breaker);
    pos += 12;

    /* MESSAGE-INTEGRITY */
    uint8_t mi[20];
    if (hmac_sha1(remote_pwd, out_buf, pos, mi) != 0) {
        return -1;
    }
    wr_be16(out_buf + pos, STUN_ATTR_MESSAGE_INTEGRITY);
    wr_be16(out_buf + pos + 2, 20);
    memcpy(out_buf + pos + 4, mi, 20);
    pos += 24;

    /* FINGERPRINT */
    wr_be16(out_buf + 2, (uint16_t)(total - 20u));
    uint32_t fp = tailrtc_crc32(out_buf, pos) ^ STUN_FINGERPRINT_XOR;
    wr_be16(out_buf + pos, STUN_ATTR_FINGERPRINT);
    wr_be16(out_buf + pos + 2, 4);
    wr_be32(out_buf + pos + 4, fp);

    return (int)total;
}
