#include "tailhttp_request_internal.h"
#include "tailhttp_parse.h"

static ssize_t recv_more(tailhttp_conn_t *conn, uint8_t *dst, size_t max_len) {
    if (conn->rx_pos < conn->rx_len) {
        size_t avail = conn->rx_len - conn->rx_pos;
        size_t take = avail < max_len ? avail : max_len;
        memcpy(dst, conn->rx_buf + conn->rx_pos, take);
        conn->rx_pos += take;
        return (ssize_t)take;
    }
    return tailhttp_recv_interruptible(conn, dst, max_len, TAILHTTP_RECV_TIMEOUT_MS);
}

typedef enum {
    LINE_OK = 0,
    LINE_EOF = 1,
    LINE_TOO_LONG = 2,
    LINE_INVALID = 3,
} line_status_t;

static line_status_t conn_fill_line(tailhttp_conn_t *conn, char *line, size_t cap) {
    tailhttp_line_accum_t acc = {0, 0};
    for (;;) {
        if (conn->rx_pos < conn->rx_len) {
            size_t used = 0;
            tailhttp_line_status_t st = tailhttp_line_push(
                &acc, line, cap,
                conn->rx_buf + conn->rx_pos, conn->rx_len - conn->rx_pos,
                &used, NULL);
            conn->rx_pos += used;
            if (st == TAILHTTP_LINE_OK) return LINE_OK;
            if (st == TAILHTTP_LINE_TOO_LONG) return LINE_TOO_LONG;
            if (st == TAILHTTP_LINE_BAD) return LINE_INVALID;
        }
        conn->rx_pos = 0;
        conn->rx_len = 0;
        ssize_t n = tailhttp_recv_interruptible(conn, conn->rx_buf, conn->rx_cap, TAILHTTP_RECV_TIMEOUT_MS);
        if (n <= 0) {
            return LINE_EOF;
        }
        conn->rx_len = (size_t)n;
    }
}

bool tailhttp_percent_decode(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0) return false;
    return tailhttp_percent_decode_slice(src, strlen(src), dst, dst_cap, NULL, false, false, false);
}

const char *tailhttp_header(const tailhttp_req_t *req, const char *name) {
    if (!req || !name) return NULL;
    for (size_t i = 0; i < req->header_count; ++i) {
        if (strcasecmp(req->headers[i].name, name) == 0) {
            return req->headers[i].value;
        }
    }
    return NULL;
}

bool tailhttp_query_param(const tailhttp_req_t *req, const char *key, char *out, size_t out_cap) {
    if (!req || !key || !out || out_cap == 0) return false;
    size_t klen = strlen(key);
    const char *p = req->query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', seg_len);
        if (eq) {
            size_t nlen = (size_t)(eq - p);
            if (nlen == klen && memcmp(p, key, klen) == 0) {
                size_t vlen = seg_len - nlen - 1;
                return tailhttp_percent_decode_slice(eq + 1, vlen, out, out_cap, NULL, false, true, false);
            }
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

bool tailhttp_cookie(const tailhttp_req_t *req, const char *name, char *out, size_t out_cap) {
    const char *hdr = tailhttp_header(req, "Cookie");
    if (!hdr || !name || !out || out_cap == 0) return false;
    size_t nlen = strlen(name);
    const char *p = hdr;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ';') p++;
        if (!*p) break;
        const char *semi = strchr(p, ';');
        size_t seg_len = semi ? (size_t)(semi - p) : strlen(p);
        const char *eq = memchr(p, '=', seg_len);
        if (eq) {
            size_t klen = (size_t)(eq - p);
            while (klen > 0 && (p[klen - 1] == ' ' || p[klen - 1] == '\t')) klen--;
            if (klen == nlen && memcmp(p, name, nlen) == 0) {
                const char *v = eq + 1;
                size_t vlen = seg_len - (size_t)(v - p);
                while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
                while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
                if (vlen + 1 > out_cap) return false;
                memcpy(out, v, vlen);
                out[vlen] = '\0';
                return true;
            }
        }
        if (!semi) break;
        p = semi + 1;
    }
    return false;
}

bool tailhttp_const_time_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t maxl = la > lb ? la : lb;
    volatile uint8_t diff = (uint8_t)(la ^ lb);
    for (size_t i = 0; i < maxl; ++i) {
        uint8_t ca = i < la ? (uint8_t)a[i] : 0;
        uint8_t cb = i < lb ? (uint8_t)b[i] : 0;
        diff |= (uint8_t)(ca ^ cb);
    }
    return diff == 0 && la > 0;
}

bool tailhttp_origin_matches(const char *origin_hdr, const char *expected_origin) {
    if (!origin_hdr || !origin_hdr[0]) return true;
    if (!expected_origin || !expected_origin[0]) return false;
    return strcasecmp(origin_hdr, expected_origin) == 0;
}

int tailhttp_stream_body(tailhttp_conn_t *conn, tailhttp_body_chunk_cb cb, void *userdata) {
    if (!conn || !cb) return -1;
    uint8_t buf[65536];

    if (conn->chunked) {
        char line[128];
        for (;;) {
            if (conn_fill_line(conn, line, sizeof(line)) != LINE_OK) {
                conn->keep_alive = false;
                return -1;
            }
            uint64_t chunk_size = 0;
            if (!tailhttp_parse_chunk_line(line, strlen(line), &chunk_size)) {
                conn->keep_alive = false;
                return -1;
            }
            if (chunk_size == 0) {
                size_t trailer_bytes = 0;
                for (;;) {
                    line_status_t ls = conn_fill_line(conn, line, sizeof(line));
                    if (ls != LINE_OK) {
                        conn->keep_alive = false;
                        return -1;
                    }
                    if (line[0] == '\0') {
                        conn->body_complete = true;
                        return 0;
                    }
                    size_t tlen = strlen(line);
                    trailer_bytes += tlen + 2;
                    tailhttp_hdr_line_t thdr;
                    if (trailer_bytes > TAILHTTP_MAX_HEADER_BYTES ||
                        !tailhttp_parse_header_line(line, tlen, &thdr)) {
                        conn->keep_alive = false;
                        return -1;
                    }
                }
            }
            uint64_t rem = chunk_size;
            while (rem > 0) {
                size_t want = rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
                ssize_t n = recv_more(conn, buf, want);
                if (n <= 0) {
                    conn->keep_alive = false;
                    return -1;
                }
                if (!cb(buf, (size_t)n, userdata)) {
                    conn->keep_alive = false;
                    return -1;
                }
                rem -= (uint64_t)n;
            }
            if (conn_fill_line(conn, line, sizeof(line)) != LINE_OK || line[0] != '\0') {
                conn->keep_alive = false;
                return -1;
            }
        }
    }

    if (conn->content_length <= 0) {
        conn->body_complete = true;
        return 0;
    }

    int64_t rem = conn->content_length;
    while (rem > 0) {
        size_t want = (uint64_t)rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
        ssize_t n = recv_more(conn, buf, want);
        if (n <= 0) {
            conn->keep_alive = false;
            return -1;
        }
        if (!cb(buf, (size_t)n, userdata)) {
            conn->keep_alive = false;
            return -1;
        }
        rem -= (int64_t)n;
    }
    conn->body_complete = true;
    return 0;
}

void tailhttp_free_req(tailhttp_req_t *req) {
    for (size_t i = 0; i < req->header_count; ++i) {
        free(req->headers[i].name);
        free(req->headers[i].value);
    }
    free(req->body);
    memset(req, 0, sizeof(*req));
}

parse_status_t tailhttp_parse_request_head(tailhttp_conn_t *conn, tailhttp_req_t *req) {
    memset(req, 0, sizeof(*req));
    req->content_length = -1;
    snprintf(req->peer_ip, sizeof(req->peer_ip), "%s", conn->peer_ip);
    req->peer_port = conn->peer_port;

    char line[4096];
    line_status_t rls = conn_fill_line(conn, line, sizeof(line));
    if (rls == LINE_EOF) return PARSE_EOF;
    if (rls == LINE_TOO_LONG) return PARSE_HEADER_TOO_LARGE;
    if (rls == LINE_INVALID) return PARSE_BAD_REQUEST;

    tailhttp_req_line_t rl;
    if (!tailhttp_parse_request_line(line, strlen(line), true, &rl)) {
        return PARSE_BAD_REQUEST;
    }
    if (rl.method_len >= sizeof(req->method) || rl.target_len >= sizeof(req->raw_target)) {
        return PARSE_BAD_REQUEST;
    }
    for (size_t i = 0; i < rl.method_len; ++i) {
        char mc = line[rl.method_off + i];
        if (mc < 'A' || mc > 'Z') return PARSE_BAD_REQUEST;
    }
    memcpy(req->method, line + rl.method_off, rl.method_len);
    req->method[rl.method_len] = '\0';
    memcpy(req->raw_target, line + rl.target_off, rl.target_len);
    req->raw_target[rl.target_len] = '\0';

    if (rl.has_query) {
        if (rl.query_len >= sizeof(req->query)) return PARSE_BAD_REQUEST;
        memcpy(req->query, line + rl.query_off, rl.query_len);
        req->query[rl.query_len] = '\0';
    }
    if (!tailhttp_percent_decode_slice(line + rl.path_off, rl.path_len,
                                       req->path, sizeof(req->path), NULL,
                                       true, false, true)) {
        return PARSE_BAD_REQUEST;
    }

    tailhttp_framing_t framing;
    memset(&framing, 0, sizeof(framing));
    size_t total_hdr = 0;
    for (;;) {
        line_status_t ls = conn_fill_line(conn, line, sizeof(line));
        if (ls == LINE_EOF) {
            tailhttp_free_req(req);
            return PARSE_EOF;
        }
        if (ls == LINE_TOO_LONG) {
            tailhttp_free_req(req);
            return PARSE_HEADER_TOO_LARGE;
        }
        if (ls == LINE_INVALID) {
            tailhttp_free_req(req);
            return PARSE_BAD_REQUEST;
        }
        if (line[0] == '\0') break;
        size_t llen = strlen(line);
        total_hdr += llen + 2;
        if (total_hdr > TAILHTTP_MAX_HEADER_BYTES) {
            tailhttp_free_req(req);
            return PARSE_HEADER_TOO_LARGE;
        }
        tailhttp_hdr_line_t hl;
        if (!tailhttp_parse_header_line(line, llen, &hl) ||
            !tailhttp_framing_on_header(&framing, line + hl.name_off, hl.name_len,
                                        line + hl.val_off, hl.val_len)) {
            tailhttp_free_req(req);
            return PARSE_BAD_REQUEST;
        }
        if (req->header_count >= TAILHTTP_MAX_HEADERS) {
            tailhttp_free_req(req);
            return PARSE_HEADER_TOO_LARGE;
        }
        char *hname = strndup(line + hl.name_off, hl.name_len);
        char *hval = strndup(line + hl.val_off, hl.val_len);
        if (!hname || !hval) {
            free(hname);
            free(hval);
            tailhttp_free_req(req);
            return PARSE_BAD_REQUEST;
        }
        req->headers[req->header_count].name = hname;
        req->headers[req->header_count].value = hval;
        req->header_count++;
    }

    req->content_length = framing.has_content_length ? (int64_t)framing.content_length : -1;
    req->chunked = (framing.chunked != 0u);
    conn->keep_alive = tailhttp_should_keep_alive(&framing, rl.http_minor);
    conn->content_length = req->content_length;
    conn->chunked = req->chunked;
    conn->body_complete = (!req->chunked && req->content_length <= 0);
    conn->is_head = (strcmp(req->method, "HEAD") == 0);
    return PARSE_OK;
}

