#ifndef TAILHTTP_PARSE_H
#define TAILHTTP_PARSE_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TAILHTTP_MAX_METHOD_LEN 15u

typedef enum {
    TAILHTTP_LINE_INCOMPLETE = 0,
    TAILHTTP_LINE_OK = 1,
    TAILHTTP_LINE_TOO_LONG = 2,
    TAILHTTP_LINE_BAD = 3
} tailhttp_line_status_t;

typedef struct {
    size_t len;
    uint8_t saw_cr;
} tailhttp_line_accum_t;

typedef struct {
    size_t method_off;
    size_t method_len;
    size_t target_off;
    size_t target_len;
    size_t path_off;
    size_t path_len;
    size_t query_off;
    size_t query_len;
    uint8_t has_query;
    uint8_t http_minor;
} tailhttp_req_line_t;

typedef struct {
    size_t name_off;
    size_t name_len;
    size_t val_off;
    size_t val_len;
} tailhttp_hdr_line_t;

typedef struct {
    uint64_t content_length;
    uint8_t has_content_length;
    uint8_t chunked;
    uint8_t has_host;
    uint8_t close_requested;
    uint8_t keep_alive_requested;
} tailhttp_framing_t;

static inline bool tailhttp_is_tchar(uint8_t c) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        return true;
    }
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
    case '+': case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
    default:
        return false;
    }
}

static inline bool tailhttp_is_bad_ctl(uint8_t c) {
    return (c < 0x20u && c != '\t') || c == 0x7Fu;
}

static inline int tailhttp_hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
    return -1;
}

static inline uint8_t tailhttp_ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32u) : c;
}

static inline bool tailhttp_slice_ieq(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; ++i) {
        if (tailhttp_ascii_lower((uint8_t)a[i]) != tailhttp_ascii_lower((uint8_t)b[i])) {
            return false;
        }
    }
    return true;
}

static inline tailhttp_line_status_t tailhttp_scan_line_chunk(
    const uint8_t *src, size_t src_len, uint8_t *saw_cr,
    size_t *src_used, size_t *payload_len, size_t *budget) {
    *src_used = 0;
    *payload_len = 0;
    if (src_len == 0) return TAILHTTP_LINE_INCOMPLETE;

    if (*saw_cr) {
        if (budget) {
            if (*budget == 0) return TAILHTTP_LINE_TOO_LONG;
            (*budget)--;
        }
        *saw_cr = 0;
        *src_used = 1;
        return src[0] == '\n' ? TAILHTTP_LINE_OK : TAILHTTP_LINE_BAD;
    }

    for (size_t i = 0; i < src_len; ++i) {
        if (budget) {
            if (*budget == 0) {
                *src_used = i;
                *payload_len = i;
                return TAILHTTP_LINE_TOO_LONG;
            }
            (*budget)--;
        }
        uint8_t b = src[i];
        if (b == 0u || b == '\n') {
            *src_used = i + 1;
            *payload_len = i;
            return TAILHTTP_LINE_BAD;
        }
        if (b == '\r') {
            *payload_len = i;
            if (i + 1 < src_len) {
                if (budget) {
                    if (*budget == 0) {
                        *src_used = i + 1;
                        return TAILHTTP_LINE_TOO_LONG;
                    }
                    (*budget)--;
                }
                *src_used = i + 2;
                return src[i + 1] == '\n' ? TAILHTTP_LINE_OK : TAILHTTP_LINE_BAD;
            }
            *saw_cr = 1;
            *src_used = src_len;
            return TAILHTTP_LINE_INCOMPLETE;
        }
    }
    *src_used = src_len;
    *payload_len = src_len;
    return TAILHTTP_LINE_INCOMPLETE;
}

static inline tailhttp_line_status_t tailhttp_line_push(
    tailhttp_line_accum_t *acc, char *dst, size_t dst_cap,
    const uint8_t *src, size_t src_len, size_t *src_used, size_t *budget) {
    if (!acc || !dst || dst_cap == 0) return TAILHTTP_LINE_BAD;
    size_t pay_len = 0;
    tailhttp_line_status_t st = tailhttp_scan_line_chunk(
        src, src_len, &acc->saw_cr, src_used, &pay_len, budget);
    if (pay_len > 0) {
        if (pay_len >= dst_cap || acc->len >= dst_cap - pay_len) {
            return TAILHTTP_LINE_TOO_LONG;
        }
        memcpy(dst + acc->len, src, pay_len);
        acc->len += pay_len;
    }
    if (st == TAILHTTP_LINE_OK) {
        dst[acc->len] = '\0';
    }
    return st;
}

static inline bool tailhttp_parse_request_line(
    const char *line, size_t len, bool allow_http10, tailhttp_req_line_t *out) {
    if (!line || !out || len < 12) return false;
    memset(out, 0, sizeof(*out));

    size_t sp1 = 0;
    while (sp1 < len && line[sp1] != ' ') sp1++;
    if (sp1 == 0 || sp1 > TAILHTTP_MAX_METHOD_LEN || sp1 + 1 >= len) return false;
    for (size_t i = 0; i < sp1; ++i) {
        if (!tailhttp_is_tchar((uint8_t)line[i])) return false;
    }

    size_t tstart = sp1 + 1;
    size_t sp2 = tstart;
    while (sp2 < len && line[sp2] != ' ') sp2++;
    if (sp2 == tstart || sp2 + 1 >= len) return false;
    if (line[tstart] != '/') return false;

    size_t qpos = sp2;
    for (size_t i = tstart; i < sp2; ++i) {
        uint8_t uc = (uint8_t)line[i];
        if (uc <= 0x20u || uc == 0x7Fu) return false;
        if (uc == '?' && qpos == sp2) qpos = i;
    }

    size_t voff = sp2 + 1;
    size_t vlen = len - voff;
    if (vlen != 8 || memcmp(line + voff, "HTTP/1.", 7) != 0) return false;
    char minor_c = line[voff + 7];
    if (minor_c == '1') {
        out->http_minor = 1u;
    } else if (minor_c == '0' && allow_http10) {
        out->http_minor = 0u;
    } else {
        return false;
    }

    out->method_off = 0;
    out->method_len = sp1;
    out->target_off = tstart;
    out->target_len = sp2 - tstart;
    out->path_off = tstart;
    out->path_len = qpos - tstart;
    if (qpos < sp2) {
        out->has_query = 1u;
        out->query_off = qpos + 1;
        out->query_len = sp2 - (qpos + 1);
    }
    return true;
}

static inline bool tailhttp_parse_header_line(
    const char *line, size_t len, tailhttp_hdr_line_t *out) {
    if (!line || !out || len == 0) return false;
    size_t colon = 0;
    while (colon < len && line[colon] != ':') colon++;
    if (colon == 0 || colon >= len) return false;
    for (size_t i = 0; i < colon; ++i) {
        if (!tailhttp_is_tchar((uint8_t)line[i])) return false;
    }
    size_t vs = colon + 1;
    size_t ve = len;
    while (vs < ve && (line[vs] == ' ' || line[vs] == '\t')) vs++;
    while (ve > vs && (line[ve - 1] == ' ' || line[ve - 1] == '\t')) ve--;
    for (size_t i = vs; i < ve; ++i) {
        if (tailhttp_is_bad_ctl((uint8_t)line[i])) return false;
    }
    out->name_off = 0;
    out->name_len = colon;
    out->val_off = vs;
    out->val_len = ve - vs;
    return true;
}

static inline bool tailhttp_parse_decimal_u63(const char *s, size_t len, uint64_t *out) {
    if (!s || len == 0 || !out) return false;
    const uint64_t k_max_div10 = (uint64_t)INT64_MAX / 10u;
    const uint64_t k_max_mod10 = (uint64_t)INT64_MAX % 10u;
    uint64_t n = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = (uint8_t)s[i];
        if (c < '0' || c > '9') return false;
        uint64_t d = (uint64_t)(c - '0');
        if (n > k_max_div10 || (n == k_max_div10 && d > k_max_mod10)) return false;
        n = n * 10u + d;
    }
    *out = n;
    return true;
}

static inline bool tailhttp_valid_host_value(const char *val, size_t vlen) {
    if (!val || vlen == 0) return false;
    for (size_t i = 0; i < vlen; ++i) {
        uint8_t c = (uint8_t)val[i];
        if (c <= 0x20u || c == 0x7Fu || c == '/' || c == '\\' ||
            c == '@' || c == '?' || c == '#') {
            return false;
        }
    }
    return true;
}

static inline bool tailhttp_framing_on_header(
    tailhttp_framing_t *f, const char *name, size_t nlen, const char *val, size_t vlen) {
    if (!f || !name || (vlen > 0 && !val)) return false;

    if (tailhttp_slice_ieq(name, nlen, "Content-Length", 14)) {
        if (f->chunked || vlen == 0) return false;
        size_t pos = 0;
        for (;;) {
            size_t comma = pos;
            while (comma < vlen && val[comma] != ',') comma++;
            size_t s = pos, e = comma;
            while (s < e && (val[s] == ' ' || val[s] == '\t')) s++;
            while (e > s && (val[e - 1] == ' ' || val[e - 1] == '\t')) e--;
            uint64_t n = 0;
            if (!tailhttp_parse_decimal_u63(val + s, e - s, &n)) return false;
            if (f->has_content_length && n != f->content_length) return false;
            f->content_length = n;
            f->has_content_length = 1u;
            if (comma >= vlen) break;
            pos = comma + 1;
        }
        return true;
    }

    if (tailhttp_slice_ieq(name, nlen, "Transfer-Encoding", 17)) {
        if (f->chunked || f->has_content_length) return false;
        if (!tailhttp_slice_ieq(val, vlen, "chunked", 7)) return false;
        f->chunked = 1u;
        return true;
    }

    if (tailhttp_slice_ieq(name, nlen, "Host", 4)) {
        if (f->has_host || !tailhttp_valid_host_value(val, vlen)) return false;
        f->has_host = 1u;
        return true;
    }

    if (tailhttp_slice_ieq(name, nlen, "Connection", 10)) {
        size_t pos = 0;
        while (pos < vlen) {
            while (pos < vlen && (val[pos] == ' ' || val[pos] == '\t' || val[pos] == ',')) pos++;
            if (pos >= vlen) break;
            size_t end = pos;
            while (end < vlen && val[end] != ',') end++;
            size_t te = end;
            while (te > pos && (val[te - 1] == ' ' || val[te - 1] == '\t')) te--;
            if (tailhttp_slice_ieq(val + pos, te - pos, "close", 5)) {
                f->close_requested = 1u;
            } else if (tailhttp_slice_ieq(val + pos, te - pos, "keep-alive", 10)) {
                f->keep_alive_requested = 1u;
            }
            pos = end + 1;
        }
        return true;
    }

    return true;
}

static inline bool tailhttp_should_keep_alive(const tailhttp_framing_t *f, uint8_t http_minor) {
    if (!f || f->close_requested) return false;
    return http_minor >= 1u ? true : (f->keep_alive_requested != 0u);
}

static inline bool tailhttp_parse_chunk_line(const char *line, size_t len, uint64_t *out_size) {
    if (!line || !out_size) return false;
    size_t semi = 0;
    while (semi < len && line[semi] != ';') semi++;
    size_t size_end = semi;
    while (size_end > 0 && (line[size_end - 1] == ' ' || line[size_end - 1] == '\t')) {
        size_end--;
    }
    if (size_end == 0) return false;

    uint64_t n = 0;
    for (size_t i = 0; i < size_end; ++i) {
        int d = tailhttp_hex_val((uint8_t)line[i]);
        if (d < 0) return false;
        if (n > ((uint64_t)INT64_MAX >> 4)) return false;
        n = (n << 4) | (uint64_t)d;
    }

    if (semi < len) {
        bool in_quotes = false;
        bool escaped = false;
        for (size_t i = semi + 1; i < len; ++i) {
            uint8_t c = (uint8_t)line[i];
            if (c == 0u || c == '\r' || c == '\n' || tailhttp_is_bad_ctl(c)) return false;
            if (in_quotes) {
                if (escaped) escaped = false;
                else if (c == '\\') escaped = true;
                else if (c == '"') in_quotes = false;
            } else if (c == '"') {
                in_quotes = true;
            }
        }
        if (in_quotes) return false;
    }

    *out_size = n;
    return true;
}

static inline bool tailhttp_percent_decode_slice(
    const char *src, size_t src_len, char *dst, size_t dst_cap, size_t *out_len,
    bool strict_pct, bool plus_space, bool reject_ctl) {
    if ((!src && src_len > 0) || !dst || dst_cap == 0) return false;
    size_t out = 0;
    for (size_t i = 0; i < src_len; ++i) {
        uint8_t c = (uint8_t)src[i];
        if (c == '%') {
            if (i + 2 < src_len) {
                int hi = tailhttp_hex_val((uint8_t)src[i + 1]);
                int lo = tailhttp_hex_val((uint8_t)src[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    c = (uint8_t)((hi << 4) | lo);
                    if (c == 0u || (reject_ctl && (c < 0x20u || c == 0x7Fu))) return false;
                    if (out + 1 >= dst_cap) return false;
                    dst[out++] = (char)c;
                    i += 2;
                    continue;
                }
            }
            if (strict_pct) return false;
        } else if (plus_space && c == '+') {
            c = ' ';
        }
        if (c == 0u || (reject_ctl && (c < 0x20u || c == 0x7Fu))) return false;
        if (out + 1 >= dst_cap) return false;
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
    if (out_len) *out_len = out;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif
