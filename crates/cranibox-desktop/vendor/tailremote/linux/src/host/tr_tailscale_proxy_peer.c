#include "tr_tailscale_proxy_peer.h"

#include <stdio.h>
#include <string.h>

#ifndef TR_PROC_TCP_LINE_CAP
#define TR_PROC_TCP_LINE_CAP 512u
#endif

static int proc_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static size_t proc_skip_ws(const char *s, size_t len, size_t *pos) {
    size_t start = *pos;
    while (*pos < len && (s[*pos] == ' ' || s[*pos] == '\t')) {
        (*pos)++;
    }
    return *pos - start;
}

static bool proc_require_ws(const char *s, size_t len, size_t *pos) {
    return proc_skip_ws(s, len, pos) > 0;
}

static bool proc_parse_dec_u32(const char *s, size_t len, size_t *pos, uint32_t *out) {
    if (*pos >= len || s[*pos] < '0' || s[*pos] > '9') return false;
    uint64_t val = 0;
    size_t digits = 0;
    while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') {
        if (digits >= 10u) return false;
        val = val * 10ULL + (uint64_t)(s[*pos] - '0');
        if (val > UINT32_MAX) return false;
        (*pos)++;
        digits++;
    }
    *out = (uint32_t)val;
    return true;
}

static bool proc_parse_exact_hex_u32(const char *s, size_t len, size_t *pos,
                                     size_t exact_digits, uint32_t *out) {
    if (exact_digits == 0 || exact_digits > 8u || len - *pos < exact_digits) return false;
    uint32_t val = 0;
    for (size_t i = 0; i < exact_digits; ++i) {
        int hv = proc_hex_nibble(s[*pos + i]);
        if (hv < 0) return false;
        val = (val << 4) | (uint32_t)hv;
    }
    *pos += exact_digits;
    if (*pos < len && proc_hex_nibble(s[*pos]) >= 0) return false;
    *out = val;
    return true;
}

static bool proc_skip_hex_range(const char *s, size_t len, size_t *pos,
                                size_t min_digits, size_t max_digits) {
    size_t count = 0;
    while (*pos < len && proc_hex_nibble(s[*pos]) >= 0) {
        if (count >= max_digits) return false;
        (*pos)++;
        count++;
    }
    return count >= min_digits;
}

bool tr_proc_net_tcp_parse_line(const char *line, size_t len, bool ipv6,
                                tr_proc_tcp_row_t *row_out) {
    if (!line || !row_out) return false;
    memset(row_out, 0, sizeof(*row_out));
    if (len > 0 && line[len - 1] == '\r') len--;
    if (len == 0 || len >= TR_PROC_TCP_LINE_CAP) return false;

    size_t pos = 0;
    (void)proc_skip_ws(line, len, &pos);

    uint32_t slot = 0;
    if (!proc_parse_dec_u32(line, len, &pos, &slot)) return false;
    if (pos >= len || line[pos] != ':') return false;
    pos++;
    if (!proc_require_ws(line, len, &pos)) return false;

    uint32_t lport = 0, rport = 0;
    tr_proc_loopback_kind_t kind = TR_PROC_LOOPBACK_NONE;

    if (!ipv6) {
        static const uint8_t lo4_bytes[4] = {127, 0, 0, 1};
        uint32_t lo4 = 0, laddr = 0, raddr = 0;
        memcpy(&lo4, lo4_bytes, sizeof(lo4));

        if (!proc_parse_exact_hex_u32(line, len, &pos, 8, &laddr)) return false;
        if (pos >= len || line[pos] != ':') return false;
        pos++;
        if (!proc_parse_exact_hex_u32(line, len, &pos, 4, &lport)) return false;
        if (!proc_require_ws(line, len, &pos)) return false;

        if (!proc_parse_exact_hex_u32(line, len, &pos, 8, &raddr)) return false;
        if (pos >= len || line[pos] != ':') return false;
        pos++;
        if (!proc_parse_exact_hex_u32(line, len, &pos, 4, &rport)) return false;
        if (!proc_require_ws(line, len, &pos)) return false;

        if (laddr == lo4 && raddr == lo4) {
            kind = TR_PROC_LOOPBACK_V4;
        }
    } else {
        static const uint8_t lo6_bytes[16] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
        };
        static const uint8_t lo4m_bytes[16] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1
        };
        uint32_t lo6[4], lo4m[4], la[4], ra[4];
        memcpy(lo6, lo6_bytes, sizeof(lo6));
        memcpy(lo4m, lo4m_bytes, sizeof(lo4m));

        for (size_t w = 0; w < 4; ++w) {
            if (len - pos < 8u) return false;
            uint32_t word = 0;
            for (size_t d = 0; d < 8u; ++d) {
                int hv = proc_hex_nibble(line[pos + d]);
                if (hv < 0) return false;
                word = (word << 4) | (uint32_t)hv;
            }
            la[w] = word;
            pos += 8u;
        }
        if (pos >= len || line[pos] != ':') return false;
        pos++;
        if (!proc_parse_exact_hex_u32(line, len, &pos, 4, &lport)) return false;
        if (!proc_require_ws(line, len, &pos)) return false;

        for (size_t w = 0; w < 4; ++w) {
            if (len - pos < 8u) return false;
            uint32_t word = 0;
            for (size_t d = 0; d < 8u; ++d) {
                int hv = proc_hex_nibble(line[pos + d]);
                if (hv < 0) return false;
                word = (word << 4) | (uint32_t)hv;
            }
            ra[w] = word;
            pos += 8u;
        }
        if (pos >= len || line[pos] != ':') return false;
        pos++;
        if (!proc_parse_exact_hex_u32(line, len, &pos, 4, &rport)) return false;
        if (!proc_require_ws(line, len, &pos)) return false;

        if (memcmp(la, lo6, sizeof(lo6)) == 0 && memcmp(ra, lo6, sizeof(lo6)) == 0) {
            kind = TR_PROC_LOOPBACK_V6;
        } else if (memcmp(la, lo4m, sizeof(lo4m)) == 0 && memcmp(ra, lo4m, sizeof(lo4m)) == 0) {
            kind = TR_PROC_LOOPBACK_V6_MAPPED;
        }
    }

    uint32_t state = 0;
    if (!proc_parse_exact_hex_u32(line, len, &pos, 2, &state)) return false;
    if (!proc_require_ws(line, len, &pos)) return false;

    if (!proc_skip_hex_range(line, len, &pos, 8, 16)) return false;
    if (pos >= len || line[pos] != ':') return false;
    pos++;
    if (!proc_skip_hex_range(line, len, &pos, 8, 16)) return false;
    if (!proc_require_ws(line, len, &pos)) return false;

    if (!proc_skip_hex_range(line, len, &pos, 2, 2)) return false;
    if (pos >= len || line[pos] != ':') return false;
    pos++;
    if (!proc_skip_hex_range(line, len, &pos, 8, 16)) return false;
    if (!proc_require_ws(line, len, &pos)) return false;

    if (!proc_skip_hex_range(line, len, &pos, 8, 8)) return false;
    if (!proc_require_ws(line, len, &pos)) return false;

    uint32_t uid = 0;
    if (!proc_parse_dec_u32(line, len, &pos, &uid)) return false;
    if (pos < len && line[pos] != ' ' && line[pos] != '\t') return false;
    for (size_t k = pos; k < len; ++k) {
        if (line[k] == '\0') return false;
    }

    row_out->loopback_kind = kind;
    row_out->local_port = (uint16_t)lport;
    row_out->remote_port = (uint16_t)rport;
    row_out->state = (uint8_t)state;
    row_out->uid = uid;
    return true;
}

typedef struct {
    bool ipv6;
    tr_proc_loopback_kind_t required_kind;
    uint16_t client_port;
    uint16_t server_port;
    bool invalid;
    bool seen_header;
    bool line_overflow;
    size_t line_len;
    uint32_t match_count;
    uint32_t matched_uid;
    tr_proc_loopback_kind_t matched_kind;
    char line[TR_PROC_TCP_LINE_CAP];
} tr_proc_tcp_scanner_t;

static void proc_scanner_init(tr_proc_tcp_scanner_t *sc, bool ipv6,
                              tr_proc_loopback_kind_t required_kind,
                              uint16_t client_port, uint16_t server_port) {
    memset(sc, 0, sizeof(*sc));
    sc->ipv6 = ipv6;
    sc->required_kind = required_kind;
    sc->client_port = client_port;
    sc->server_port = server_port;
    sc->invalid = (client_port == 0 || server_port == 0 || client_port == server_port);
}

static void proc_scanner_record_line(tr_proc_tcp_scanner_t *sc, const char *line, size_t len) {
    if (!sc->seen_header) {
        sc->seen_header = true;
        return;
    }
    tr_proc_tcp_row_t row;
    if (tr_proc_net_tcp_parse_line(line, len, sc->ipv6, &row) &&
        row.state == 0x01u &&
        row.loopback_kind != TR_PROC_LOOPBACK_NONE &&
        row.local_port == sc->client_port &&
        row.remote_port == sc->server_port) {
        if (sc->match_count < UINT32_MAX) sc->match_count++;
        sc->matched_uid = row.uid;
        sc->matched_kind = row.loopback_kind;
    }
}

static void proc_scanner_feed(tr_proc_tcp_scanner_t *sc, const char *buf, size_t len) {
    if (sc->invalid) return;
    size_t seg_start = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = buf[i];
        if (c == '\n') {
            if (sc->line_overflow) {
                if (!sc->seen_header) sc->seen_header = true;
            } else if (sc->line_len == 0) {
                proc_scanner_record_line(sc, buf + seg_start, i - seg_start);
            } else {
                proc_scanner_record_line(sc, sc->line, sc->line_len);
            }
            sc->line_len = 0;
            sc->line_overflow = false;
            seg_start = i + 1u;
        } else if (!sc->line_overflow) {
            if (c == '\0') {
                sc->line_overflow = true;
            } else if (sc->line_len > 0) {
                if (sc->line_len + 1u >= TR_PROC_TCP_LINE_CAP) {
                    sc->line_overflow = true;
                } else {
                    sc->line[sc->line_len++] = c;
                }
            } else if ((i - seg_start) + 1u >= TR_PROC_TCP_LINE_CAP) {
                sc->line_overflow = true;
            }
        }
    }
    if (!sc->line_overflow && sc->line_len == 0 && seg_start < len) {
        size_t rem = len - seg_start;
        if (rem + 1u >= TR_PROC_TCP_LINE_CAP) {
            sc->line_overflow = true;
        } else {
            memcpy(sc->line, buf + seg_start, rem);
            sc->line_len = rem;
        }
    }
}

static bool proc_scanner_finish(const tr_proc_tcp_scanner_t *sc, uint32_t *uid_out) {
    if (!uid_out || sc->invalid || !sc->seen_header || sc->match_count != 1u) {
        return false;
    }
    if (sc->required_kind != TR_PROC_LOOPBACK_NONE && sc->matched_kind != sc->required_kind) {
        return false;
    }
    *uid_out = sc->matched_uid;
    return true;
}

bool tr_proc_net_tcp_scan_buf(const char *buf, size_t len, bool ipv6,
                              tr_proc_loopback_kind_t required_kind,
                              uint16_t client_port, uint16_t server_port,
                              uint32_t *uid_out) {
    if (!buf || !uid_out) return false;
    tr_proc_tcp_scanner_t sc;
    proc_scanner_init(&sc, ipv6, required_kind, client_port, server_port);
    proc_scanner_feed(&sc, buf, len);
    return proc_scanner_finish(&sc, uid_out);
}

static bool proc_find_loopback_uid_kind(const char *proc_path, bool ipv6,
                                        tr_proc_loopback_kind_t required_kind,
                                        uint16_t client_port, uint16_t server_port,
                                        uint32_t *uid_out) {
    if (!proc_path || !proc_path[0] || client_port == 0 || server_port == 0 ||
        client_port == server_port || !uid_out) {
        return false;
    }
    FILE *fp = fopen(proc_path, "r");
    if (!fp) return false;

    tr_proc_tcp_scanner_t sc;
    proc_scanner_init(&sc, ipv6, required_kind, client_port, server_port);

    char chunk[512];
    size_t n = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        proc_scanner_feed(&sc, chunk, n);
    }
    bool io_err = ferror(fp) != 0;
    fclose(fp);
    if (io_err) return false;
    return proc_scanner_finish(&sc, uid_out);
}

bool tr_proc_net_tcp_find_loopback_uid(const char *proc_path, bool ipv6,
                                       uint16_t client_port, uint16_t server_port,
                                       uint32_t *uid_out) {
    return proc_find_loopback_uid_kind(proc_path, ipv6, TR_PROC_LOOPBACK_NONE,
                                       client_port, server_port, uid_out);
}

bool tr_tailscale_is_trusted_loopback_proxy(const char *peer_ip, uint16_t peer_port,
                                            uint16_t server_port) {
    if (!peer_ip || peer_port == 0 || server_port == 0 || peer_port == server_port) {
        return false;
    }

    uint32_t uid = 1;
    if (strcmp(peer_ip, "127.0.0.1") == 0) {
        if (!proc_find_loopback_uid_kind("/proc/net/tcp", false, TR_PROC_LOOPBACK_V4,
                                         peer_port, server_port, &uid)) {
            return false;
        }
        return uid == 0;
    }
    if (strcmp(peer_ip, "::1") == 0) {
        if (!proc_find_loopback_uid_kind("/proc/net/tcp6", true, TR_PROC_LOOPBACK_V6,
                                         peer_port, server_port, &uid)) {
            return false;
        }
        return uid == 0;
    }
    if (strcmp(peer_ip, "::ffff:127.0.0.1") == 0) {
        if (!proc_find_loopback_uid_kind("/proc/net/tcp6", true, TR_PROC_LOOPBACK_V6_MAPPED,
                                         peer_port, server_port, &uid)) {
            return false;
        }
        return uid == 0;
    }
    return false;
}
