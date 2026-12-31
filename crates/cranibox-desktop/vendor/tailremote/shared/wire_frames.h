#ifndef WIRE_FRAMES_H
#define WIRE_FRAMES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    TR_WIRE_OP_MOUSE_MOVE = 0x01u,
    TR_WIRE_OP_MOUSE_DOWN = 0x02u,
    TR_WIRE_OP_MOUSE_UP   = 0x03u,
    TR_WIRE_OP_WHEEL      = 0x04u,
    TR_WIRE_OP_KEY_DOWN   = 0x05u,
    TR_WIRE_OP_KEY_UP     = 0x06u,
    TR_WIRE_OP_TEXT       = 0x07u,
    TR_WIRE_OP_MAGNIFY    = 0x08u,
    TR_WIRE_OP_PEN        = 0x09u,

    TR_WIRE_OP_CURSOR_EMBEDDED = 0x10u,
    TR_WIRE_OP_CURSOR_SHAPE    = 0x11u,
    TR_WIRE_OP_CLIPBOARD_TEXT  = 0x12u,
    TR_WIRE_OP_CLIPBOARD_FILE  = 0x13u,
    TR_WIRE_OP_SAS_RESULT      = 0x14u,
    TR_WIRE_OP_CLIPBOARD_RICH  = 0x15u,
    TR_WIRE_OP_HOST_UPDATE     = 0x16u,
};

enum {
    TR_WIRE_MOUSE_BUTTON_COUNT    = 5u,
    TR_WIRE_WHEEL_FLAG_PIXEL      = 0x01u,
    TR_WIRE_WHEEL_FLAG_HAS_COORDS = 0x02u,
    TR_WIRE_MAGNIFY_BEGIN         = 0u,
    TR_WIRE_MAGNIFY_CHANGE        = 1u,
    TR_WIRE_MAGNIFY_END           = 2u,
    TR_WIRE_MAGNIFY_FLAG_HAS_POS  = 0x01u,
    TR_WIRE_PEN_HOVER             = 0u,
    TR_WIRE_PEN_DOWN              = 1u,
    TR_WIRE_PEN_MOVE              = 2u,
    TR_WIRE_PEN_UP                = 3u,
    TR_WIRE_PEN_FLAG_PHASE_MASK   = 0x03u,
    TR_WIRE_PEN_FLAG_BARREL       = 0x04u,
    TR_WIRE_PEN_FLAG_ERASER       = 0x08u,
    TR_WIRE_PEN_FLAG_HAS_TILT     = 0x10u,
    TR_WIRE_PEN_FLAG_HAS_ROLL     = 0x20u,
    TR_WIRE_PEN_FLAG_RESERVED     = 0xC0u,
    TR_WIRE_PEN_MAX_TILT          = 9000,
    TR_WIRE_PEN_ANGLE_LIMIT       = 36000u,
    TR_WIRE_CLIP_TEXT_FLAG_FETCH  = 0x01u,
    TR_WIRE_CLIP_RICH_FLAG_IMAGE  = 0x01u,
    TR_WIRE_MAX_HOST_UPDATE_STATE = 6u,
};

#define TR_WIRE_MAX_CLIPBOARD_FILES 32u

typedef struct { uint32_t last_seq; bool has_seq; } tr_wire_seq_t;
typedef struct { uint8_t mods; uint16_t x, y; uint32_t seq; } tr_wire_mouse_move_t;
typedef struct { bool down; uint8_t mods, button; uint16_t x, y; uint32_t seq; } tr_wire_mouse_button_t;
typedef struct { uint8_t mods, flags; bool is_pixel, has_coords; uint16_t x, y; float dx, dy; } tr_wire_wheel_t;
typedef struct { bool down; uint8_t mods; bool is_repeat; uint8_t code_len; const uint8_t *code; } tr_wire_key_t;
typedef struct { uint16_t byte_len; const uint8_t *utf8; } tr_wire_text_t;
typedef struct { uint8_t phase, flags; bool has_pos; uint16_t x, y; float amount; } tr_wire_magnify_t;

typedef struct {
    uint8_t flags, phase;
    bool barrel, eraser, has_tilt, has_roll;
    uint16_t x, y, pressure;
    int16_t tilt_x, tilt_y;
    uint16_t azimuth, roll;
    uint32_t seq;
} tr_wire_pen_t;

typedef struct {
    uint8_t op;
    union {
        tr_wire_mouse_move_t mouse_move;
        tr_wire_mouse_button_t mouse_button;
        tr_wire_wheel_t wheel;
        tr_wire_key_t key;
        tr_wire_text_t text;
        tr_wire_magnify_t magnify;
        tr_wire_pen_t pen;
    } u;
} tr_wire_input_t;

typedef struct {
    uint64_t size;
    uint16_t token_len;
    const uint8_t *token;
    uint16_t name_len;
    const uint8_t *name;
} tr_wire_clip_file_t;

typedef struct {
    uint8_t state_code, progress_pct;
    uint16_t avail_len; const uint8_t *avail;
    uint16_t err_len;   const uint8_t *err;
    uint16_t notes_len; const uint8_t *notes;
} tr_wire_host_update_t;

typedef struct {
    uint8_t op;
    union {
        bool cursor_embedded;
        struct { uint8_t len; const uint8_t *utf8; } cursor_shape;
        struct { bool fetch; uint32_t len; const uint8_t *utf8; } clipboard_text;
        struct { uint16_t count; tr_wire_clip_file_t files[TR_WIRE_MAX_CLIPBOARD_FILES]; } clipboard_file;
        bool sas_ok;
        struct { bool is_image; } clipboard_rich;
        tr_wire_host_update_t host_update;
    } u;
} tr_wire_control_t;

static inline uint16_t tr_wire_read_u16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static inline int16_t tr_wire_read_i16le(const uint8_t *p) {
    uint16_t u = tr_wire_read_u16le(p);
    int16_t v = 0;
    memcpy(&v, &u, sizeof(v));
    return v;
}

static inline uint32_t tr_wire_read_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t tr_wire_read_u64le(const uint8_t *p) {
    return (uint64_t)tr_wire_read_u32le(p) | ((uint64_t)tr_wire_read_u32le(p + 4) << 32);
}

static inline void tr_wire_write_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void tr_wire_write_i16le(uint8_t *p, int16_t v) {
    uint16_t u = 0;
    memcpy(&u, &v, sizeof(u));
    tr_wire_write_u16le(p, u);
}

static inline void tr_wire_write_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void tr_wire_write_u64le(uint8_t *p, uint64_t v) {
    tr_wire_write_u32le(p, (uint32_t)(v & 0xFFFFFFFFu));
    tr_wire_write_u32le(p + 4, (uint32_t)(v >> 32));
}

static inline bool tr_wire_f32_bits_finite(uint32_t bits) {
    return (bits & 0x7F800000u) != 0x7F800000u;
}

static inline bool tr_wire_f32_finite(float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return tr_wire_f32_bits_finite(bits);
}

static inline bool tr_wire_f64_finite(double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
}

static inline bool tr_wire_read_f32le_finite(const uint8_t *p, float *out) {
    uint32_t bits = tr_wire_read_u32le(p);
    if (!tr_wire_f32_bits_finite(bits)) return false;
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    *out = v;
    return true;
}

static inline void tr_wire_write_f32le(uint8_t *p, float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    tr_wire_write_u32le(p, bits);
}

static inline double tr_wire_clamp_norm(double v) {
    if (!tr_wire_f64_finite(v) || v <= 0.0) return 0.0;
    if (v >= 1.0) return 1.0;
    return v;
}

static inline uint16_t tr_wire_norm_to_u16(double v) {
    double c = tr_wire_clamp_norm(v);
    uint32_t q = (uint32_t)(c * 65535.0 + 0.5);
    return q > 65535u ? (uint16_t)65535u : (uint16_t)q;
}

static inline double tr_wire_u16_to_norm(uint16_t raw) {
    return (double)raw / 65535.0;
}

static inline uint8_t tr_wire_progress_to_pct(double progress) {
    if (!tr_wire_f64_finite(progress)) return 255u;
    double c = progress <= 0.0 ? 0.0 : (progress >= 1.0 ? 1.0 : progress);
    uint32_t pct = (uint32_t)(c * 100.0 + 0.5);
    return pct > 100u ? (uint8_t)100u : (uint8_t)pct;
}

static inline void tr_wire_copy(uint8_t *dst, const uint8_t *src, size_t len) {
    for (size_t i = 0u; i < len; ++i) dst[i] = src[i];
}

static inline bool tr_wire_has_no_nul(const uint8_t *s, size_t len) {
    if (!s && len > 0u) return false;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] == 0u) return false;
    }
    return true;
}

static inline bool tr_wire_is_valid_utf8(const uint8_t *s, size_t len) {
    if (!s && len > 0u) return false;
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = s[i];
        if (b0 <= 0x7Fu) {
            i += 1u;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (len - i < 2u || (s[i + 1u] & 0xC0u) != 0x80u) return false;
            i += 2u;
        } else if (b0 == 0xE0u) {
            if (len - i < 3u || s[i + 1u] < 0xA0u || s[i + 1u] > 0xBFu ||
                (s[i + 2u] & 0xC0u) != 0x80u) return false;
            i += 3u;
        } else if ((b0 >= 0xE1u && b0 <= 0xECu) || (b0 >= 0xEEu && b0 <= 0xEFu)) {
            if (len - i < 3u || (s[i + 1u] & 0xC0u) != 0x80u ||
                (s[i + 2u] & 0xC0u) != 0x80u) return false;
            i += 3u;
        } else if (b0 == 0xEDu) {
            if (len - i < 3u || s[i + 1u] < 0x80u || s[i + 1u] > 0x9Fu ||
                (s[i + 2u] & 0xC0u) != 0x80u) return false;
            i += 3u;
        } else if (b0 == 0xF0u) {
            if (len - i < 4u || s[i + 1u] < 0x90u || s[i + 1u] > 0xBFu ||
                (s[i + 2u] & 0xC0u) != 0x80u || (s[i + 3u] & 0xC0u) != 0x80u) return false;
            i += 4u;
        } else if (b0 >= 0xF1u && b0 <= 0xF3u) {
            if (len - i < 4u || (s[i + 1u] & 0xC0u) != 0x80u ||
                (s[i + 2u] & 0xC0u) != 0x80u || (s[i + 3u] & 0xC0u) != 0x80u) return false;
            i += 4u;
        } else if (b0 == 0xF4u) {
            if (len - i < 4u || s[i + 1u] < 0x80u || s[i + 1u] > 0x8Fu ||
                (s[i + 2u] & 0xC0u) != 0x80u || (s[i + 3u] & 0xC0u) != 0x80u) return false;
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}

static inline void tr_wire_seq_reset(tr_wire_seq_t *st) {
    if (!st) return;
    st->last_seq = 0u;
    st->has_seq = false;
}

static inline bool tr_wire_seq_is_newer(uint32_t seq, uint32_t last_seq) {
    uint32_t diff = seq - last_seq;
    return diff != 0u && (diff & 0x80000000u) == 0u;
}

static inline bool tr_wire_seq_accept_move(tr_wire_seq_t *st, uint32_t seq) {
    if (!st) return false;
    if (seq != 0u) {
        if (st->has_seq && !tr_wire_seq_is_newer(seq, st->last_seq)) {
            return false;
        }
        st->last_seq = seq;
        st->has_seq = true;
    }
    return true;
}

static inline void tr_wire_seq_note_ordered(tr_wire_seq_t *st, uint32_t seq) {
    if (!st || seq == 0u) return;
    if (!st->has_seq || tr_wire_seq_is_newer(seq, st->last_seq)) {
        st->last_seq = seq;
        st->has_seq = true;
    }
}

static inline bool tr_wire_parse_input(const uint8_t *data, size_t len, tr_wire_input_t *out) {
    if (!data || !out || len == 0u) return false;
    memset(out, 0, sizeof(*out));
    uint8_t op = data[0];
    out->op = op;

    switch (op) {
    case TR_WIRE_OP_MOUSE_MOVE:
        if (len != 10u) return false;
        out->u.mouse_move.mods = data[1];
        out->u.mouse_move.x = tr_wire_read_u16le(data + 2);
        out->u.mouse_move.y = tr_wire_read_u16le(data + 4);
        out->u.mouse_move.seq = tr_wire_read_u32le(data + 6);
        return true;

    case TR_WIRE_OP_MOUSE_DOWN:
    case TR_WIRE_OP_MOUSE_UP:
        if (len != 11u || data[2] >= TR_WIRE_MOUSE_BUTTON_COUNT) return false;
        out->u.mouse_button.down = (op == TR_WIRE_OP_MOUSE_DOWN);
        out->u.mouse_button.mods = data[1];
        out->u.mouse_button.button = data[2];
        out->u.mouse_button.x = tr_wire_read_u16le(data + 3);
        out->u.mouse_button.y = tr_wire_read_u16le(data + 5);
        out->u.mouse_button.seq = tr_wire_read_u32le(data + 7);
        return true;

    case TR_WIRE_OP_WHEEL: {
        if (len != 15u) return false;
        float dx = 0.0f, dy = 0.0f;
        if (!tr_wire_read_f32le_finite(data + 7, &dx) ||
            !tr_wire_read_f32le_finite(data + 11, &dy)) {
            return false;
        }
        out->u.wheel.mods = data[1];
        out->u.wheel.flags = data[2];
        out->u.wheel.is_pixel = (data[2] & TR_WIRE_WHEEL_FLAG_PIXEL) != 0u;
        out->u.wheel.has_coords = (data[2] & TR_WIRE_WHEEL_FLAG_HAS_COORDS) != 0u;
        out->u.wheel.x = tr_wire_read_u16le(data + 3);
        out->u.wheel.y = tr_wire_read_u16le(data + 5);
        out->u.wheel.dx = dx;
        out->u.wheel.dy = dy;
        return true;
    }

    case TR_WIRE_OP_KEY_DOWN:
    case TR_WIRE_OP_KEY_UP: {
        if (len < 4u) return false;
        uint8_t code_len = data[3];
        if (code_len == 0u || len - 4u != (size_t)code_len) return false;
        const uint8_t *code = data + 4;
        if (!tr_wire_has_no_nul(code, code_len) || !tr_wire_is_valid_utf8(code, code_len)) {
            return false;
        }
        out->u.key.down = (op == TR_WIRE_OP_KEY_DOWN);
        out->u.key.mods = data[1];
        out->u.key.is_repeat = (data[2] != 0u);
        out->u.key.code_len = code_len;
        out->u.key.code = code;
        return true;
    }

    case TR_WIRE_OP_TEXT: {
        if (len < 3u) return false;
        uint16_t byte_len = tr_wire_read_u16le(data + 1);
        if (byte_len == 0u || len - 3u < (size_t)byte_len) return false;
        if (!tr_wire_is_valid_utf8(data + 3, byte_len)) return false;
        out->u.text.byte_len = byte_len;
        out->u.text.utf8 = data + 3;
        return true;
    }

    case TR_WIRE_OP_MAGNIFY: {
        if (len != 11u || data[1] > TR_WIRE_MAGNIFY_END) return false;
        float amount = 0.0f;
        if (!tr_wire_read_f32le_finite(data + 7, &amount)) {
            if (data[1] != TR_WIRE_MAGNIFY_END) return false;
            amount = 0.0f;
        }
        out->u.magnify.phase = data[1];
        out->u.magnify.flags = data[2];
        out->u.magnify.has_pos = (data[2] & TR_WIRE_MAGNIFY_FLAG_HAS_POS) != 0u;
        out->u.magnify.x = tr_wire_read_u16le(data + 3);
        out->u.magnify.y = tr_wire_read_u16le(data + 5);
        out->u.magnify.amount = amount;
        return true;
    }

    case TR_WIRE_OP_PEN: {
        if (len != 20u) return false;
        uint8_t flags = data[1];
        if ((flags & TR_WIRE_PEN_FLAG_RESERVED) != 0u) return false;
        int16_t tilt_x = tr_wire_read_i16le(data + 8);
        int16_t tilt_y = tr_wire_read_i16le(data + 10);
        uint16_t azimuth = tr_wire_read_u16le(data + 12);
        uint16_t roll = tr_wire_read_u16le(data + 14);
        if (tilt_x < -TR_WIRE_PEN_MAX_TILT || tilt_x > TR_WIRE_PEN_MAX_TILT ||
            tilt_y < -TR_WIRE_PEN_MAX_TILT || tilt_y > TR_WIRE_PEN_MAX_TILT ||
            azimuth >= TR_WIRE_PEN_ANGLE_LIMIT || roll >= TR_WIRE_PEN_ANGLE_LIMIT) {
            return false;
        }
        out->u.pen.flags = flags;
        out->u.pen.phase = (uint8_t)(flags & TR_WIRE_PEN_FLAG_PHASE_MASK);
        out->u.pen.barrel = (flags & TR_WIRE_PEN_FLAG_BARREL) != 0u;
        out->u.pen.eraser = (flags & TR_WIRE_PEN_FLAG_ERASER) != 0u;
        out->u.pen.has_tilt = (flags & TR_WIRE_PEN_FLAG_HAS_TILT) != 0u;
        out->u.pen.has_roll = (flags & TR_WIRE_PEN_FLAG_HAS_ROLL) != 0u;
        out->u.pen.x = tr_wire_read_u16le(data + 2);
        out->u.pen.y = tr_wire_read_u16le(data + 4);
        out->u.pen.pressure = tr_wire_read_u16le(data + 6);
        out->u.pen.tilt_x = tilt_x;
        out->u.pen.tilt_y = tilt_y;
        out->u.pen.azimuth = azimuth;
        out->u.pen.roll = roll;
        out->u.pen.seq = tr_wire_read_u32le(data + 16);
        return true;
    }

    default:
        return false;
    }
}

static inline bool tr_wire_encode_input(const tr_wire_input_t *in, uint8_t *dst,
                                        size_t dst_cap, size_t *out_len) {
    if (!in || !dst || !out_len) return false;
    *out_len = 0u;

    switch (in->op) {
    case TR_WIRE_OP_MOUSE_MOVE:
        if (dst_cap < 10u) return false;
        dst[0] = TR_WIRE_OP_MOUSE_MOVE;
        dst[1] = in->u.mouse_move.mods;
        tr_wire_write_u16le(dst + 2, in->u.mouse_move.x);
        tr_wire_write_u16le(dst + 4, in->u.mouse_move.y);
        tr_wire_write_u32le(dst + 6, in->u.mouse_move.seq);
        *out_len = 10u;
        return true;

    case TR_WIRE_OP_MOUSE_DOWN:
    case TR_WIRE_OP_MOUSE_UP:
        if (dst_cap < 11u || in->u.mouse_button.button >= TR_WIRE_MOUSE_BUTTON_COUNT ||
            in->u.mouse_button.down != (in->op == TR_WIRE_OP_MOUSE_DOWN)) return false;
        dst[0] = in->op;
        dst[1] = in->u.mouse_button.mods;
        dst[2] = in->u.mouse_button.button;
        tr_wire_write_u16le(dst + 3, in->u.mouse_button.x);
        tr_wire_write_u16le(dst + 5, in->u.mouse_button.y);
        tr_wire_write_u32le(dst + 7, in->u.mouse_button.seq);
        *out_len = 11u;
        return true;

    case TR_WIRE_OP_WHEEL:
        if (dst_cap < 15u || !tr_wire_f32_finite(in->u.wheel.dx) ||
            !tr_wire_f32_finite(in->u.wheel.dy)) return false;
        dst[0] = TR_WIRE_OP_WHEEL;
        dst[1] = in->u.wheel.mods;
        dst[2] = in->u.wheel.flags;
        tr_wire_write_u16le(dst + 3, in->u.wheel.x);
        tr_wire_write_u16le(dst + 5, in->u.wheel.y);
        tr_wire_write_f32le(dst + 7, in->u.wheel.dx);
        tr_wire_write_f32le(dst + 11, in->u.wheel.dy);
        *out_len = 15u;
        return true;

    case TR_WIRE_OP_KEY_DOWN:
    case TR_WIRE_OP_KEY_UP: {
        uint8_t clen = in->u.key.code_len;
        if (clen == 0u || !in->u.key.code || dst_cap < 4u + (size_t)clen ||
            in->u.key.down != (in->op == TR_WIRE_OP_KEY_DOWN) ||
            !tr_wire_has_no_nul(in->u.key.code, clen) ||
            !tr_wire_is_valid_utf8(in->u.key.code, clen)) return false;
        dst[0] = in->op;
        dst[1] = in->u.key.mods;
        dst[2] = in->u.key.is_repeat ? 1u : 0u;
        dst[3] = clen;
        tr_wire_copy(dst + 4, in->u.key.code, clen);
        *out_len = 4u + (size_t)clen;
        return true;
    }

    case TR_WIRE_OP_TEXT: {
        uint16_t blen = in->u.text.byte_len;
        if (blen == 0u || !in->u.text.utf8 || dst_cap < 3u || dst_cap - 3u < (size_t)blen ||
            !tr_wire_is_valid_utf8(in->u.text.utf8, blen)) return false;
        dst[0] = TR_WIRE_OP_TEXT;
        tr_wire_write_u16le(dst + 1, blen);
        tr_wire_copy(dst + 3, in->u.text.utf8, blen);
        *out_len = 3u + (size_t)blen;
        return true;
    }

    case TR_WIRE_OP_MAGNIFY:
        if (dst_cap < 11u || in->u.magnify.phase > TR_WIRE_MAGNIFY_END ||
            !tr_wire_f32_finite(in->u.magnify.amount)) return false;
        dst[0] = TR_WIRE_OP_MAGNIFY;
        dst[1] = in->u.magnify.phase;
        dst[2] = in->u.magnify.flags;
        tr_wire_write_u16le(dst + 3, in->u.magnify.x);
        tr_wire_write_u16le(dst + 5, in->u.magnify.y);
        tr_wire_write_f32le(dst + 7, in->u.magnify.amount);
        *out_len = 11u;
        return true;

    case TR_WIRE_OP_PEN:
        if (dst_cap < 20u || (in->u.pen.flags & TR_WIRE_PEN_FLAG_RESERVED) != 0u ||
            in->u.pen.tilt_x < -TR_WIRE_PEN_MAX_TILT || in->u.pen.tilt_x > TR_WIRE_PEN_MAX_TILT ||
            in->u.pen.tilt_y < -TR_WIRE_PEN_MAX_TILT || in->u.pen.tilt_y > TR_WIRE_PEN_MAX_TILT ||
            in->u.pen.azimuth >= TR_WIRE_PEN_ANGLE_LIMIT ||
            in->u.pen.roll >= TR_WIRE_PEN_ANGLE_LIMIT) return false;
        dst[0] = TR_WIRE_OP_PEN;
        dst[1] = in->u.pen.flags;
        tr_wire_write_u16le(dst + 2, in->u.pen.x);
        tr_wire_write_u16le(dst + 4, in->u.pen.y);
        tr_wire_write_u16le(dst + 6, in->u.pen.pressure);
        tr_wire_write_i16le(dst + 8, in->u.pen.tilt_x);
        tr_wire_write_i16le(dst + 10, in->u.pen.tilt_y);
        tr_wire_write_u16le(dst + 12, in->u.pen.azimuth);
        tr_wire_write_u16le(dst + 14, in->u.pen.roll);
        tr_wire_write_u32le(dst + 16, in->u.pen.seq);
        *out_len = 20u;
        return true;

    default:
        return false;
    }
}

static inline bool tr_wire_parse_control(const uint8_t *data, size_t len, tr_wire_control_t *out) {
    if (!data || !out || len == 0u) return false;
    memset(out, 0, sizeof(*out));
    uint8_t op = data[0];
    out->op = op;

    switch (op) {
    case TR_WIRE_OP_CURSOR_EMBEDDED:
        if (len < 2u) return false;
        out->u.cursor_embedded = (data[1] != 0u);
        return true;

    case TR_WIRE_OP_CURSOR_SHAPE: {
        if (len < 2u || len - 2u < (size_t)data[1] ||
            !tr_wire_is_valid_utf8(data + 2, data[1])) return false;
        out->u.cursor_shape.len = data[1];
        out->u.cursor_shape.utf8 = data + 2;
        return true;
    }

    case TR_WIRE_OP_CLIPBOARD_TEXT: {
        if (len < 6u) return false;
        uint32_t tlen = tr_wire_read_u32le(data + 2);
        if ((data[1] & TR_WIRE_CLIP_TEXT_FLAG_FETCH) != 0u) {
            out->u.clipboard_text.fetch = true;
            out->u.clipboard_text.utf8 = data + 6;
            return true;
        }
        if ((uint64_t)tlen > (uint64_t)(len - 6u) ||
            !tr_wire_is_valid_utf8(data + 6, (size_t)tlen)) return false;
        out->u.clipboard_text.len = tlen;
        out->u.clipboard_text.utf8 = data + 6;
        return true;
    }

    case TR_WIRE_OP_CLIPBOARD_FILE: {
        if (len < 3u) return false;
        uint16_t raw_count = tr_wire_read_u16le(data + 1);
        uint16_t count = raw_count > TR_WIRE_MAX_CLIPBOARD_FILES
            ? (uint16_t)TR_WIRE_MAX_CLIPBOARD_FILES : raw_count;
        if (count == 0u) return false;
        size_t off = 3u;
        for (uint16_t i = 0u; i < count; ++i) {
            if (len - off < 10u) return false;
            uint64_t fsize = tr_wire_read_u64le(data + off);
            uint16_t tok_len = tr_wire_read_u16le(data + off + 8u);
            off += 10u;
            if (len - off < (size_t)tok_len + 2u) return false;
            const uint8_t *tok = data + off;
            if (!tr_wire_is_valid_utf8(tok, tok_len)) return false;
            off += tok_len;
            uint16_t name_len = tr_wire_read_u16le(data + off);
            off += 2u;
            if (len - off < (size_t)name_len) return false;
            const uint8_t *name = data + off;
            if (!tr_wire_is_valid_utf8(name, name_len)) return false;
            off += name_len;
            out->u.clipboard_file.files[i].size = fsize;
            out->u.clipboard_file.files[i].token_len = tok_len;
            out->u.clipboard_file.files[i].token = tok;
            out->u.clipboard_file.files[i].name_len = name_len;
            out->u.clipboard_file.files[i].name = name;
        }
        out->u.clipboard_file.count = count;
        return true;
    }

    case TR_WIRE_OP_SAS_RESULT:
        if (len < 2u) return false;
        out->u.sas_ok = (data[1] != 0u);
        return true;

    case TR_WIRE_OP_CLIPBOARD_RICH:
        out->u.clipboard_rich.is_image =
            (len >= 2u) && ((data[1] & TR_WIRE_CLIP_RICH_FLAG_IMAGE) != 0u);
        return true;

    case TR_WIRE_OP_HOST_UPDATE: {
        if (len < 9u) return false;
        uint8_t state_code = data[1];
        uint8_t progress_pct = data[2];
        if (state_code > TR_WIRE_MAX_HOST_UPDATE_STATE) return false;
        if (progress_pct > 100u && progress_pct != 255u) return false;
        size_t off = 3u;
        uint16_t avail_len = tr_wire_read_u16le(data + off);
        off += 2u;
        if (len - off < (size_t)avail_len + 2u ||
            !tr_wire_is_valid_utf8(data + off, avail_len)) return false;
        const uint8_t *avail = data + off;
        off += avail_len;
        uint16_t err_len = tr_wire_read_u16le(data + off);
        off += 2u;
        if (len - off < (size_t)err_len + 2u ||
            !tr_wire_is_valid_utf8(data + off, err_len)) return false;
        const uint8_t *err = data + off;
        off += err_len;
        uint16_t notes_len = tr_wire_read_u16le(data + off);
        off += 2u;
        if (len - off < (size_t)notes_len ||
            !tr_wire_is_valid_utf8(data + off, notes_len)) return false;
        out->u.host_update.state_code = state_code;
        out->u.host_update.progress_pct = progress_pct;
        out->u.host_update.avail_len = avail_len;
        out->u.host_update.avail = avail;
        out->u.host_update.err_len = err_len;
        out->u.host_update.err = err;
        out->u.host_update.notes_len = notes_len;
        out->u.host_update.notes = data + off;
        return true;
    }

    default:
        return false;
    }
}

static inline size_t tr_wire_encode_cursor_embedded(bool embedded, uint8_t out[2]) {
    out[0] = TR_WIRE_OP_CURSOR_EMBEDDED;
    out[1] = embedded ? 1u : 0u;
    return 2u;
}

static inline size_t tr_wire_encode_cursor_shape(const uint8_t *utf8, size_t len,
                                                 uint8_t *dst, size_t dst_cap) {
    if ((!utf8 && len > 0u) || !dst) return 0u;
    if (len > 255u) len = 255u;
    if (dst_cap < 2u + len || !tr_wire_is_valid_utf8(utf8, len)) return 0u;
    dst[0] = TR_WIRE_OP_CURSOR_SHAPE;
    dst[1] = (uint8_t)len;
    if (len > 0u) tr_wire_copy(dst + 2, utf8, len);
    return 2u + len;
}

static inline size_t tr_wire_encode_sas_result(bool ok, uint8_t out[2]) {
    out[0] = TR_WIRE_OP_SAS_RESULT;
    out[1] = ok ? 1u : 0u;
    return 2u;
}

static inline size_t tr_wire_encode_clipboard_rich(bool is_image, uint8_t out[2]) {
    out[0] = TR_WIRE_OP_CLIPBOARD_RICH;
    if (is_image) {
        out[1] = TR_WIRE_CLIP_RICH_FLAG_IMAGE;
        return 2u;
    }
    return 1u;
}

static inline bool tr_wire_encode_control(const tr_wire_control_t *ctrl, uint8_t *dst,
                                          size_t dst_cap, size_t *out_len) {
    if (!ctrl || !dst || !out_len) return false;
    *out_len = 0u;

    switch (ctrl->op) {
    case TR_WIRE_OP_CURSOR_EMBEDDED:
        if (dst_cap < 2u) return false;
        *out_len = tr_wire_encode_cursor_embedded(ctrl->u.cursor_embedded, dst);
        return true;

    case TR_WIRE_OP_CURSOR_SHAPE: {
        uint8_t slen = ctrl->u.cursor_shape.len;
        if (dst_cap < 2u + (size_t)slen || (slen > 0u && !ctrl->u.cursor_shape.utf8) ||
            !tr_wire_is_valid_utf8(ctrl->u.cursor_shape.utf8, slen)) return false;
        dst[0] = TR_WIRE_OP_CURSOR_SHAPE;
        dst[1] = slen;
        if (slen > 0u) tr_wire_copy(dst + 2, ctrl->u.cursor_shape.utf8, slen);
        *out_len = 2u + (size_t)slen;
        return true;
    }

    case TR_WIRE_OP_CLIPBOARD_TEXT: {
        if (dst_cap < 6u) return false;
        if (ctrl->u.clipboard_text.fetch) {
            dst[0] = TR_WIRE_OP_CLIPBOARD_TEXT;
            dst[1] = TR_WIRE_CLIP_TEXT_FLAG_FETCH;
            tr_wire_write_u32le(dst + 2, 0u);
            *out_len = 6u;
            return true;
        }
        uint32_t tlen = ctrl->u.clipboard_text.len;
        if ((uint64_t)tlen > (uint64_t)(dst_cap - 6u) ||
            (tlen > 0u && !ctrl->u.clipboard_text.utf8) ||
            !tr_wire_is_valid_utf8(ctrl->u.clipboard_text.utf8, (size_t)tlen)) return false;
        dst[0] = TR_WIRE_OP_CLIPBOARD_TEXT;
        dst[1] = 0u;
        tr_wire_write_u32le(dst + 2, tlen);
        if (tlen > 0u) tr_wire_copy(dst + 6, ctrl->u.clipboard_text.utf8, (size_t)tlen);
        *out_len = 6u + (size_t)tlen;
        return true;
    }

    case TR_WIRE_OP_CLIPBOARD_FILE: {
        uint16_t count = ctrl->u.clipboard_file.count;
        if (count == 0u || count > TR_WIRE_MAX_CLIPBOARD_FILES || dst_cap < 3u) return false;
        size_t off = 3u;
        for (uint16_t i = 0u; i < count; ++i) {
            const tr_wire_clip_file_t *f = &ctrl->u.clipboard_file.files[i];
            if ((f->token_len > 0u && !f->token) || (f->name_len > 0u && !f->name) ||
                !tr_wire_is_valid_utf8(f->token, f->token_len) ||
                !tr_wire_is_valid_utf8(f->name, f->name_len)) return false;
            size_t need = 12u + (size_t)f->token_len + (size_t)f->name_len;
            if (dst_cap - off < need) return false;
            tr_wire_write_u64le(dst + off, f->size);
            tr_wire_write_u16le(dst + off + 8u, f->token_len);
            off += 10u;
            if (f->token_len > 0u) tr_wire_copy(dst + off, f->token, f->token_len);
            off += f->token_len;
            tr_wire_write_u16le(dst + off, f->name_len);
            off += 2u;
            if (f->name_len > 0u) tr_wire_copy(dst + off, f->name, f->name_len);
            off += f->name_len;
        }
        dst[0] = TR_WIRE_OP_CLIPBOARD_FILE;
        tr_wire_write_u16le(dst + 1, count);
        *out_len = off;
        return true;
    }

    case TR_WIRE_OP_SAS_RESULT:
        if (dst_cap < 2u) return false;
        *out_len = tr_wire_encode_sas_result(ctrl->u.sas_ok, dst);
        return true;

    case TR_WIRE_OP_CLIPBOARD_RICH:
        if (dst_cap < (ctrl->u.clipboard_rich.is_image ? 2u : 1u)) return false;
        *out_len = tr_wire_encode_clipboard_rich(ctrl->u.clipboard_rich.is_image, dst);
        return true;

    case TR_WIRE_OP_HOST_UPDATE: {
        const tr_wire_host_update_t *u = &ctrl->u.host_update;
        if (u->state_code > TR_WIRE_MAX_HOST_UPDATE_STATE ||
            (u->progress_pct > 100u && u->progress_pct != 255u) ||
            (u->avail_len > 0u && !u->avail) || (u->err_len > 0u && !u->err) ||
            (u->notes_len > 0u && !u->notes) ||
            !tr_wire_is_valid_utf8(u->avail, u->avail_len) ||
            !tr_wire_is_valid_utf8(u->err, u->err_len) ||
            !tr_wire_is_valid_utf8(u->notes, u->notes_len)) return false;
        size_t need = 9u + (size_t)u->avail_len + (size_t)u->err_len + (size_t)u->notes_len;
        if (dst_cap < need) return false;
        dst[0] = TR_WIRE_OP_HOST_UPDATE;
        dst[1] = u->state_code;
        dst[2] = u->progress_pct;
        size_t off = 3u;
        tr_wire_write_u16le(dst + off, u->avail_len);
        off += 2u;
        if (u->avail_len > 0u) tr_wire_copy(dst + off, u->avail, u->avail_len);
        off += u->avail_len;
        tr_wire_write_u16le(dst + off, u->err_len);
        off += 2u;
        if (u->err_len > 0u) tr_wire_copy(dst + off, u->err, u->err_len);
        off += u->err_len;
        tr_wire_write_u16le(dst + off, u->notes_len);
        off += 2u;
        if (u->notes_len > 0u) tr_wire_copy(dst + off, u->notes, u->notes_len);
        *out_len = off + u->notes_len;
        return true;
    }

    default:
        return false;
    }
}

#ifdef __cplusplus
}
#endif

#endif
