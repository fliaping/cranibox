#ifndef INPUT_STATE_H
#define INPUT_STATE_H

#include "wire_frames.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TR_INPUT_NO_CTRL_KEY 0xFFFFu

typedef struct {
    void (*on_key)(void *ctx, uint8_t key, bool down);
    void (*on_mouse_button)(void *ctx, uint8_t button, bool down);
    void (*on_pen)(void *ctx, uint8_t phase, uint8_t flags,
                   uint16_t x, uint16_t y, uint16_t pressure);
} tr_input_state_ops_t;

typedef struct {
    uint64_t keys[4];
    uint16_t ctrl_key;
    uint8_t buttons;
    bool magnify_active;
    bool magnify_synth_ctrl;
    bool pen_in_range;
    bool pen_tip_down;
    uint8_t pen_flags;
    uint16_t pen_x;
    uint16_t pen_y;
    tr_wire_seq_t pointer_seq;
} tr_input_state_t;

static inline void tr_input_state_init(tr_input_state_t *st, uint16_t ctrl_key) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->ctrl_key = ctrl_key;
}

static inline bool tr_input_state_key_held(const tr_input_state_t *st, uint8_t key) {
    if (!st) return false;
    return (st->keys[key >> 6u] & (1ULL << (key & 63u))) != 0ULL;
}

static inline void tr_input_state_set_key_bit(tr_input_state_t *st, uint8_t key, bool down) {
    uint64_t mask = 1ULL << (key & 63u);
    if (down) {
        st->keys[key >> 6u] |= mask;
    } else {
        st->keys[key >> 6u] &= ~mask;
    }
}

static inline bool tr_input_state_ctrl_effective(const tr_input_state_t *st) {
    if (!st || st->ctrl_key >= 256u) return false;
    return st->magnify_synth_ctrl || tr_input_state_key_held(st, (uint8_t)st->ctrl_key);
}

static inline bool tr_input_state_is_clean(const tr_input_state_t *st) {
    if (!st) return true;
    return st->keys[0] == 0ULL &&
           st->keys[1] == 0ULL &&
           st->keys[2] == 0ULL &&
           st->keys[3] == 0ULL &&
           st->buttons == 0u &&
           !st->magnify_active &&
           !st->magnify_synth_ctrl &&
           !st->pen_in_range &&
           !st->pen_tip_down &&
           st->pen_flags == 0u;
}

static inline void tr_input_state_release_magnify_locked(
    tr_input_state_t *st, const tr_input_state_ops_t *ops, void *ctx) {
    st->magnify_active = false;
    if (st->magnify_synth_ctrl) {
        st->magnify_synth_ctrl = false;
        if (st->ctrl_key < 256u && !tr_input_state_key_held(st, (uint8_t)st->ctrl_key)) {
            if (ops && ops->on_key) {
                ops->on_key(ctx, (uint8_t)st->ctrl_key, false);
            }
        }
    }
}

static inline void tr_input_state_release_buttons_locked(
    tr_input_state_t *st, const tr_input_state_ops_t *ops, void *ctx) {
    uint8_t held = st->buttons;
    st->buttons = 0u;
    if (held != 0u && ops && ops->on_mouse_button) {
        for (uint8_t b = 0u; b < TR_WIRE_MOUSE_BUTTON_COUNT; ++b) {
            if ((held & (uint8_t)(1u << b)) != 0u) {
                ops->on_mouse_button(ctx, b, false);
            }
        }
    }
}

static inline void tr_input_state_preempt_pen(
    tr_input_state_t *st, const tr_input_state_ops_t *ops, void *ctx) {
    if (!st) return;
    if (st->pen_tip_down) {
        uint8_t up_flags = (uint8_t)((st->pen_flags & ~TR_WIRE_PEN_FLAG_PHASE_MASK) |
                                     TR_WIRE_PEN_UP);
        uint16_t x = st->pen_x;
        uint16_t y = st->pen_y;
        st->pen_tip_down = false;
        st->pen_in_range = false;
        st->pen_flags = 0u;
        if (ops && ops->on_pen) {
            ops->on_pen(ctx, TR_WIRE_PEN_UP, up_flags, x, y, 0u);
        }
    } else if (st->pen_in_range) {
        st->pen_in_range = false;
        st->pen_flags = 0u;
    }
}

static inline bool tr_input_state_mouse_move(
    tr_input_state_t *st, uint32_t seq, const tr_input_state_ops_t *ops, void *ctx) {
    if (!st || st->pen_tip_down) return false;
    if (!tr_wire_seq_accept_move(&st->pointer_seq, seq)) return false;
    tr_input_state_preempt_pen(st, ops, ctx);
    return true;
}

static inline bool tr_input_state_begin_mouse_button(
    tr_input_state_t *st, uint8_t button, uint32_t seq,
    const tr_input_state_ops_t *ops, void *ctx) {
    if (!st || button >= TR_WIRE_MOUSE_BUTTON_COUNT) return false;
    tr_wire_seq_note_ordered(&st->pointer_seq, seq);
    tr_input_state_preempt_pen(st, ops, ctx);
    return true;
}

static inline bool tr_input_state_commit_mouse_button(
    tr_input_state_t *st, uint8_t button, bool down,
    const tr_input_state_ops_t *ops, void *ctx) {
    if (!st || button >= TR_WIRE_MOUSE_BUTTON_COUNT) return false;
    uint8_t mask = (uint8_t)(1u << button);
    if (down) {
        if ((st->buttons & mask) != 0u) return false;
        st->buttons |= mask;
        if (ops && ops->on_mouse_button) ops->on_mouse_button(ctx, button, true);
        return true;
    }
    if ((st->buttons & mask) == 0u) return false;
    st->buttons &= (uint8_t)~mask;
    if (ops && ops->on_mouse_button) ops->on_mouse_button(ctx, button, false);
    return true;
}

static inline bool tr_input_state_mouse_button(
    tr_input_state_t *st, uint8_t button, bool down, uint32_t seq,
    const tr_input_state_ops_t *ops, void *ctx) {
    if (!tr_input_state_begin_mouse_button(st, button, seq, ops, ctx)) return false;
    return tr_input_state_commit_mouse_button(st, button, down, ops, ctx);
}

static inline void tr_input_state_wheel(
    tr_input_state_t *st, const tr_input_state_ops_t *ops, void *ctx) {
    tr_input_state_preempt_pen(st, ops, ctx);
}

static inline bool tr_input_state_key(
    tr_input_state_t *st, uint8_t key, bool down,
    const tr_input_state_ops_t *ops, void *ctx) {
    if (!st) return false;
    bool phys_held = tr_input_state_key_held(st, key);
    if (down) {
        if ((uint16_t)key == st->ctrl_key && st->magnify_synth_ctrl) {
            st->magnify_synth_ctrl = false;
        }
        tr_input_state_set_key_bit(st, key, true);
        if (ops && ops->on_key) ops->on_key(ctx, key, true);
        return true;
    }
    if (!phys_held) return false;
    tr_input_state_set_key_bit(st, key, false);
    if (ops && ops->on_key) ops->on_key(ctx, key, false);
    return true;
}

static inline bool tr_input_state_magnify(
    tr_input_state_t *st, uint8_t phase,
    const tr_input_state_ops_t *ops, void *ctx) {
    if (!st || phase > TR_WIRE_MAGNIFY_END) return false;
    if (phase == TR_WIRE_MAGNIFY_END) {
        tr_input_state_release_magnify_locked(st, ops, ctx);
        return true;
    }
    tr_input_state_preempt_pen(st, ops, ctx);
    st->magnify_active = true;
    if (st->ctrl_key < 256u && !st->magnify_synth_ctrl &&
        !tr_input_state_key_held(st, (uint8_t)st->ctrl_key)) {
        st->magnify_synth_ctrl = true;
        if (ops && ops->on_key) ops->on_key(ctx, (uint8_t)st->ctrl_key, true);
    }
    return true;
}

static inline bool tr_input_state_pen(
    tr_input_state_t *st, const tr_wire_pen_t *pen,
    const tr_input_state_ops_t *ops, void *ctx) {
    if (!st || !pen || (pen->flags & TR_WIRE_PEN_FLAG_RESERVED) != 0u) return false;
    uint8_t phase = (uint8_t)(pen->flags & TR_WIRE_PEN_FLAG_PHASE_MASK);
    uint8_t clean_flags = (uint8_t)(pen->flags & ~TR_WIRE_PEN_FLAG_PHASE_MASK);

    switch (phase) {
    case TR_WIRE_PEN_HOVER:
        if (st->pen_tip_down || st->buttons != 0u || st->magnify_active) return false;
        if (!tr_wire_seq_accept_move(&st->pointer_seq, pen->seq)) return false;
        st->pen_in_range = true;
        st->pen_flags = clean_flags;
        st->pen_x = pen->x;
        st->pen_y = pen->y;
        if (ops && ops->on_pen) {
            ops->on_pen(ctx, TR_WIRE_PEN_HOVER,
                        (uint8_t)(clean_flags | TR_WIRE_PEN_HOVER),
                        pen->x, pen->y, 0u);
        }
        return true;

    case TR_WIRE_PEN_DOWN: {
        tr_wire_seq_note_ordered(&st->pointer_seq, pen->seq);
        if (st->buttons != 0u) {
            tr_input_state_release_buttons_locked(st, ops, ctx);
        }
        if (st->magnify_active || st->magnify_synth_ctrl) {
            tr_input_state_release_magnify_locked(st, ops, ctx);
        }
        st->pen_in_range = true;
        st->pen_flags = clean_flags;
        st->pen_x = pen->x;
        st->pen_y = pen->y;
        uint8_t emit_phase = st->pen_tip_down ? TR_WIRE_PEN_MOVE : TR_WIRE_PEN_DOWN;
        st->pen_tip_down = true;
        if (ops && ops->on_pen) {
            ops->on_pen(ctx, emit_phase,
                        (uint8_t)(clean_flags | emit_phase),
                        pen->x, pen->y, pen->pressure);
        }
        return true;
    }

    case TR_WIRE_PEN_MOVE:
        if (!st->pen_tip_down) return false;
        if (!tr_wire_seq_accept_move(&st->pointer_seq, pen->seq)) return false;
        st->pen_in_range = true;
        st->pen_flags = clean_flags;
        st->pen_x = pen->x;
        st->pen_y = pen->y;
        if (ops && ops->on_pen) {
            ops->on_pen(ctx, TR_WIRE_PEN_MOVE,
                        (uint8_t)(clean_flags | TR_WIRE_PEN_MOVE),
                        pen->x, pen->y, pen->pressure);
        }
        return true;

    case TR_WIRE_PEN_UP: {
        tr_wire_seq_note_ordered(&st->pointer_seq, pen->seq);
        st->pen_in_range = false;
        if (!st->pen_tip_down) {
            st->pen_flags = 0u;
            return false;
        }
        st->pen_tip_down = false;
        st->pen_flags = 0u;
        st->pen_x = pen->x;
        st->pen_y = pen->y;
        if (ops && ops->on_pen) {
            ops->on_pen(ctx, TR_WIRE_PEN_UP,
                        (uint8_t)(clean_flags | TR_WIRE_PEN_UP),
                        pen->x, pen->y, 0u);
        }
        return true;
    }

    default:
        return false;
    }
}

static inline void tr_input_state_release_all(
    tr_input_state_t *st, const tr_input_state_ops_t *ops, void *ctx) {
    if (!st) return;
    tr_input_state_preempt_pen(st, ops, ctx);
    tr_input_state_release_buttons_locked(st, ops, ctx);
    tr_input_state_release_magnify_locked(st, ops, ctx);
    for (unsigned w = 0u; w < 4u; ++w) {
        uint64_t bits = st->keys[w];
        st->keys[w] = 0ULL;
        if (bits != 0ULL && ops && ops->on_key) {
            for (unsigned b = 0u; b < 64u; ++b) {
                if ((bits & (1ULL << b)) != 0ULL) {
                    ops->on_key(ctx, (uint8_t)(w * 64u + b), false);
                }
            }
        }
    }
}

#ifdef __cplusplus
}
#endif

#endif
