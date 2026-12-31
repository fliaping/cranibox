#ifndef TRANSFER_PATH_H
#define TRANSFER_PATH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_PATH_MAX_DEPTH         32u
#define TR_PATH_MAX_REL_BYTES     1024u
#define TR_PATH_MAX_WIN_SEG_BYTES 240u
#define TR_PATH_MAX_POSIX_SEG     255u

static inline size_t tr_path_bidi_utf8_len(const uint8_t *p, size_t rem) {
    if (rem >= 2u && p[0] == 0xD8u && p[1] == 0x9Cu) return 2u;
    if (rem >= 3u && p[0] == 0xE2u && p[1] == 0x80u &&
        (p[2] == 0x8Eu || p[2] == 0x8Fu || (p[2] >= 0xAAu && p[2] <= 0xAEu))) {
        return 3u;
    }
    if (rem >= 3u && p[0] == 0xE2u && p[1] == 0x81u &&
        (p[2] >= 0xA6u && p[2] <= 0xA9u)) {
        return 3u;
    }
    return 0u;
}

static inline size_t tr_path_strip_bidi_slice(const char *src, size_t src_len,
                                              char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) return 0u;
    size_t w = 0u;
    size_t i = 0u;
    while (i < src_len) {
        size_t skip = tr_path_bidi_utf8_len((const uint8_t *)(src + i), src_len - i);
        if (skip > 0u) {
            i += skip;
            continue;
        }
        if (w + 1u >= dst_cap) break;
        dst[w++] = src[i++];
        if (w >= 2u && tr_path_bidi_utf8_len((const uint8_t *)(dst + w - 2u), 2u) == 2u) {
            w -= 2u;
        } else if (w >= 3u && tr_path_bidi_utf8_len((const uint8_t *)(dst + w - 3u), 3u) == 3u) {
            w -= 3u;
        }
    }
    dst[w] = '\0';
    return w;
}

static inline void tr_path_strip_bidi_inplace(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    (void)tr_path_strip_bidi_slice(s, n, s, n + 1u);
}

static inline bool tr_path_is_valid_transfer_id(const char *id, size_t len, size_t max_len) {
    if (!id || len == 0u || len > max_len) return false;
    for (size_t i = 0u; i < len; ++i) {
        uint8_t c = (uint8_t)id[i];
        bool ok = (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') ||
                  c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static inline bool tr_path_is_windows_reserved(const char *seg, size_t len) {
    while (len > 0u && (seg[len - 1u] == ' ' || seg[len - 1u] == '.')) len--;
    for (size_t i = 0u; i < len; ++i) {
        if (seg[i] == '.') {
            len = i;
            break;
        }
    }
    while (len > 0u && seg[len - 1u] == ' ') len--;
    if (len < 3u || len > 4u) return false;

    char u[4] = {0, 0, 0, 0};
    for (size_t i = 0u; i < len; ++i) {
        uint8_t c = (uint8_t)seg[i];
        if (c >= 'a' && c <= 'z') c = (uint8_t)(c - 'a' + 'A');
        u[i] = (char)c;
    }
    if (len == 3u) {
        return memcmp(u, "CON", 3) == 0 || memcmp(u, "PRN", 3) == 0 ||
               memcmp(u, "AUX", 3) == 0 || memcmp(u, "NUL", 3) == 0;
    }
    return (memcmp(u, "COM", 3) == 0 || memcmp(u, "LPT", 3) == 0) &&
           (u[3] >= '1' && u[3] <= '9');
}

static inline bool tr_path_is_valid_windows_segment(const char *seg, size_t len) {
    if (!seg || len == 0u || len > TR_PATH_MAX_WIN_SEG_BYTES) return false;
    if ((len == 1u && seg[0] == '.') || (len == 2u && seg[0] == '.' && seg[1] == '.')) {
        return false;
    }
    if (seg[len - 1u] == ' ' || seg[len - 1u] == '.') return false;
    for (size_t i = 0u; i < len; ++i) {
        uint8_t c = (uint8_t)seg[i];
        if (c < 0x20u || c == 0x7Fu) return false;
        switch (c) {
        case '<': case '>': case ':': case '"':
        case '/': case '\\': case '|': case '?': case '*':
            return false;
        default:
            break;
        }
    }
    return !tr_path_is_windows_reserved(seg, len);
}

static inline bool tr_path_is_valid_posix_segment(const char *seg, size_t len) {
    if (!seg || len == 0u || len > TR_PATH_MAX_POSIX_SEG) return false;
    if ((len == 1u && seg[0] == '.') || (len == 2u && seg[0] == '.' && seg[1] == '.')) {
        return false;
    }
    for (size_t i = 0u; i < len; ++i) {
        uint8_t c = (uint8_t)seg[i];
        if (c < 0x20u || c == 0x7Fu || c == '/' || c == '\\') return false;
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif
