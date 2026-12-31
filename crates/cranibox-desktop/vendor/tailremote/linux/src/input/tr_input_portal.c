#include "input/tr_input_portal.h"
#include "input/tr_input_xkb.h"

#include <math.h>
#include <string.h>

enum {
    TR_PORTAL_BTN_LEFT    = 0x110,
    TR_PORTAL_BTN_RIGHT   = 0x111,
    TR_PORTAL_BTN_MIDDLE  = 0x112,
    TR_PORTAL_BTN_SIDE    = 0x113,
    TR_PORTAL_BTN_EXTRA   = 0x114,
    TR_PORTAL_KEY_LCTRL   = 29,
};

uint32_t tr_input_portal_dom_button_to_evdev(uint32_t button_index) {
    switch (button_index) {
        case 0u: return TR_PORTAL_BTN_LEFT;
        case 1u: return TR_PORTAL_BTN_MIDDLE;
        case 2u: return TR_PORTAL_BTN_RIGHT;
        case 3u: return TR_PORTAL_BTN_SIDE;
        case 4u: return TR_PORTAL_BTN_EXTRA;
        default: return 0u;
    }
}

static void portal_emit_key(void *ctx, uint8_t key, bool down) {
    tr_input_portal_t *p = (tr_input_portal_t *)ctx;
    if (tr_input_portal_is_active(p) && p->ops->keyboard_keycode) {
        (void)p->ops->keyboard_keycode(p->ctx, (int32_t)key, down ? 1u : 0u);
    }
}

static void portal_emit_mouse_button(void *ctx, uint8_t button, bool down) {
    tr_input_portal_t *p = (tr_input_portal_t *)ctx;
    if (!tr_input_portal_is_active(p) || !p->ops->pointer_button) return;
    uint32_t code = tr_input_portal_dom_button_to_evdev(button);
    if (code != 0u) {
        (void)p->ops->pointer_button(p->ctx, (int32_t)code, down ? 1u : 0u);
    }
}

static const tr_input_state_ops_t k_portal_state_ops = {
    .on_key = portal_emit_key,
    .on_mouse_button = portal_emit_mouse_button,
    .on_pen = NULL,
};

void tr_input_portal_norm_to_stream(double norm_x, double norm_y,
                                    uint32_t stream_w, uint32_t stream_h,
                                    double *out_x, double *out_y) {
    double cx = tr_wire_clamp_norm(norm_x);
    double cy = tr_wire_clamp_norm(norm_y);
    double w = (stream_w > 0u) ? (double)stream_w : 1920.0;
    double h = (stream_h > 0u) ? (double)stream_h : 1080.0;
    if (out_x) *out_x = fmin(cx * w, w - 1.0);
    if (out_y) *out_y = fmin(cy * h, h - 1.0);
}

uint32_t tr_input_portal_codepoint_to_keysym(uint32_t cp) {
    if (cp == '\n' || cp == '\r') return 0xff0du;
    if (cp == '\t') return 0xff09u;
    if (cp == 0x08u) return 0xff08u;
    if (cp == 0x1bu) return 0xff1bu;
    if (cp >= 0x20u && cp <= 0x7eu) return cp;
    if (cp >= 0xa0u && cp <= 0xffu) return cp;
    if (cp >= 0x100u && cp <= 0x10ffffu) return 0x01000000u | cp;
    return 0u;
}

void tr_input_portal_init(tr_input_portal_t *p) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
    tr_input_state_init(&p->state, TR_PORTAL_KEY_LCTRL);
}

void tr_input_portal_attach(tr_input_portal_t *p, const tr_portal_input_ops_t *ops, void *ctx) {
    if (!p) return;
    if (p->ops == ops && p->ctx == ctx) {
        return;
    }
    tr_input_portal_detach(p);
    if (ops && ctx) {
        if (ops->ref) {
            ops->ref(ctx);
        }
        p->ops = ops;
        p->ctx = ctx;
    }
}

void tr_input_portal_detach(tr_input_portal_t *p) {
    if (!p) return;
    tr_input_portal_release_all(p);
    if (p->ops && p->ctx && p->ops->unref) {
        p->ops->unref(p->ctx);
    }
    p->ops = NULL;
    p->ctx = NULL;
}

bool tr_input_portal_is_active(const tr_input_portal_t *p) {
    return p != NULL && p->ops != NULL && p->ctx != NULL;
}

void tr_input_portal_mouse_move(tr_input_portal_t *p, double norm_x, double norm_y) {
    if (!tr_input_portal_is_active(p) || !p->ops->pointer_motion_abs) {
        return;
    }
    if (p->state.pen_tip_down) {
        return;
    }
    tr_input_state_preempt_pen(&p->state, &k_portal_state_ops, p);
    uint32_t sw = 0u, sh = 0u;
    if (p->ops->stream_size) {
        p->ops->stream_size(p->ctx, &sw, &sh);
    }
    double x = 0.0, y = 0.0;
    tr_input_portal_norm_to_stream(norm_x, norm_y, sw, sh, &x, &y);
    (void)p->ops->pointer_motion_abs(p->ctx, x, y);
}

void tr_input_portal_mouse_button(tr_input_portal_t *p, uint32_t button_index, bool down) {
    if (!tr_input_portal_is_active(p) || !p->ops->pointer_button ||
        button_index >= TR_WIRE_MOUSE_BUTTON_COUNT) {
        return;
    }
    (void)tr_input_state_mouse_button(
        &p->state, (uint8_t)button_index, down, 0u, &k_portal_state_ops, p);
}

void tr_input_portal_mouse_wheel(tr_input_portal_t *p, double dx, double dy) {
    if (!tr_input_portal_is_active(p) || !p->ops->pointer_axis) {
        return;
    }
    if (!tr_wire_f64_finite(dx)) dx = 0.0;
    if (!tr_wire_f64_finite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) {
        return;
    }
    tr_input_state_wheel(&p->state, &k_portal_state_ops, p);
    static const double k_portal_wheel_scale = 0.30;
    if (dx < -10000.0) dx = -10000.0;
    if (dx >  10000.0) dx =  10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy >  10000.0) dy =  10000.0;
    (void)p->ops->pointer_axis(p->ctx, dx * k_portal_wheel_scale, dy * k_portal_wheel_scale);
}

void tr_input_portal_magnify(tr_input_portal_t *p, tr_magnify_phase_t phase,
                             bool has_pos, double norm_x, double norm_y, double amount) {
    if (!tr_input_portal_is_active(p)) {
        return;
    }
    if (phase == TR_MAGNIFY_END) {
        (void)tr_input_state_magnify(&p->state, TR_WIRE_MAGNIFY_END,
                                     p->ops->keyboard_keycode ? &k_portal_state_ops : NULL, p);
        return;
    }
    if (phase == TR_MAGNIFY_BEGIN || phase == TR_MAGNIFY_CHANGE) {
        uint8_t wire_phase = (phase == TR_MAGNIFY_BEGIN)
            ? TR_WIRE_MAGNIFY_BEGIN
            : TR_WIRE_MAGNIFY_CHANGE;
        if (p->ops->keyboard_keycode) {
            (void)tr_input_state_magnify(&p->state, wire_phase, &k_portal_state_ops, p);
        } else {
            tr_input_state_preempt_pen(&p->state, &k_portal_state_ops, p);
            p->state.magnify_active = true;
        }
        if (has_pos && tr_wire_f64_finite(norm_x) && tr_wire_f64_finite(norm_y)) {
            tr_input_portal_mouse_move(p, norm_x, norm_y);
        }
        if (tr_wire_f64_finite(amount) && amount != 0.0 && p->ops->pointer_axis) {
            if (amount < -4.0) amount = -4.0;
            if (amount >  4.0) amount =  4.0;
            (void)p->ops->pointer_axis(p->ctx, 0.0, -amount * 100.0);
        }
    }
}

void tr_input_portal_key(tr_input_portal_t *p, uint32_t evdev_keycode, bool down) {
    if (!tr_input_portal_is_active(p) || !p->ops->keyboard_keycode ||
        evdev_keycode == 0u || evdev_keycode >= 256u) {
        return;
    }
    (void)tr_input_state_key(&p->state, (uint8_t)evdev_keycode, down, &k_portal_state_ops, p);
}

void tr_input_portal_text(tr_input_portal_t *p, const char *utf8_text) {
    if (!tr_input_portal_is_active(p) || !p->ops->keyboard_keysym ||
        !utf8_text || !utf8_text[0]) {
        return;
    }
    const char *cur = utf8_text;
    uint32_t emitted = 0u;
    while (*cur && emitted < 4096u) {
        uint32_t cp = 0u;
        if (!tr_xkb_utf8_next(&cur, &cp)) {
            continue;
        }
        if (cp == '\r' && *cur == '\n') {
            cur++;
        }
        uint32_t sym = tr_input_portal_codepoint_to_keysym(cp);
        if (sym == 0u) {
            continue;
        }
        (void)p->ops->keyboard_keysym(p->ctx, (int32_t)sym, 1u);
        (void)p->ops->keyboard_keysym(p->ctx, (int32_t)sym, 0u);
        emitted++;
    }
}

bool tr_input_portal_pen(tr_input_portal_t *p, const tr_wire_pen_t *pen) {
    if (!p || !pen) {
        return false;
    }
    const tr_input_state_ops_t *ops =
        tr_input_portal_is_active(p) ? &k_portal_state_ops : NULL;
    return tr_input_state_pen(&p->state, pen, ops, p);
}

void tr_input_portal_release_pointer(tr_input_portal_t *p) {
    tr_input_state_preempt_pen(&p->state, &k_portal_state_ops, p);
    tr_input_state_release_buttons_locked(&p->state, &k_portal_state_ops, p);
    tr_input_state_release_magnify_locked(&p->state, &k_portal_state_ops, p);
}

void tr_input_portal_release_all(tr_input_portal_t *p) {
    if (!p) {
        return;
    }
    const tr_input_state_ops_t *ops =
        tr_input_portal_is_active(p) ? &k_portal_state_ops : NULL;
    tr_input_state_release_all(&p->state, ops, p);
}
