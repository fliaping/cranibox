#ifndef TR_INPUT_WIRE_H
#define TR_INPUT_WIRE_H

#include "tr_input.h"
#include "../../../shared/input_state.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    void (*mouse_move)(void *ctx, double norm_x, double norm_y);
    void (*mouse_button)(void *ctx, uint32_t button_index, bool down);
    void (*mouse_wheel)(void *ctx, double dx, double dy);
    void (*magnify)(void *ctx, tr_magnify_phase_t phase,
                    bool has_pos, double norm_x, double norm_y, double amount);
    void (*key)(void *ctx, const char *dom_code, bool down, uint8_t mods);
    void (*text)(void *ctx, const char *utf8_text);
} tr_input_wire_backend_t;

typedef struct {
    const tr_input_wire_backend_t *backend;
    void *ctx;
} tr_input_wire_cb_ctx_t;

static inline void tr_input_wire_on_mouse_button(void *raw, uint8_t button, bool down) {
    tr_input_wire_cb_ctx_t *c = (tr_input_wire_cb_ctx_t *)raw;
    if (c && c->backend && c->backend->mouse_button) {
        c->backend->mouse_button(c->ctx, (uint32_t)button, down);
    }
}

static inline bool tr_input_wire_dispatch_frame_locked(
    tr_input_state_t *state,
    const tr_wire_input_t *frame,
    const tr_input_wire_backend_t *backend,
    void *ctx,
    bool *out_request_focus) {
    if (out_request_focus) *out_request_focus = false;
    if (!state || !frame || !backend) return false;
    if (state->ctrl_key == 0u) {
        state->ctrl_key = TR_INPUT_NO_CTRL_KEY;
    }

    tr_input_wire_cb_ctx_t cb_ctx = { .backend = backend, .ctx = ctx };
    const tr_input_state_ops_t state_ops = {
        .on_key = NULL,
        .on_mouse_button = tr_input_wire_on_mouse_button,
        .on_pen = NULL,
    };

    switch (frame->op) {
    case TR_WIRE_OP_MOUSE_MOVE:
        if (!tr_input_state_mouse_move(state, frame->u.mouse_move.seq, &state_ops, &cb_ctx)) {
            return false;
        }
        if (backend->mouse_move) {
            backend->mouse_move(ctx,
                                tr_wire_u16_to_norm(frame->u.mouse_move.x),
                                tr_wire_u16_to_norm(frame->u.mouse_move.y));
        }
        return true;

    case TR_WIRE_OP_MOUSE_DOWN:
    case TR_WIRE_OP_MOUSE_UP:
        if (!tr_input_state_begin_mouse_button(state, frame->u.mouse_button.button,
                                               frame->u.mouse_button.seq,
                                               &state_ops, &cb_ctx)) {
            return false;
        }
        if (backend->mouse_move) {
            backend->mouse_move(ctx,
                                tr_wire_u16_to_norm(frame->u.mouse_button.x),
                                tr_wire_u16_to_norm(frame->u.mouse_button.y));
        }
        if (tr_input_state_commit_mouse_button(state, frame->u.mouse_button.button,
                                               frame->u.mouse_button.down,
                                               &state_ops, &cb_ctx)) {
            if (!frame->u.mouse_button.down && frame->u.mouse_button.button == 0u &&
                out_request_focus) {
                *out_request_focus = true;
            }
        }
        return true;

    case TR_WIRE_OP_WHEEL:
        tr_input_state_wheel(state, &state_ops, &cb_ctx);
        if (frame->u.wheel.has_coords && backend->mouse_move) {
            backend->mouse_move(ctx,
                                tr_wire_u16_to_norm(frame->u.wheel.x),
                                tr_wire_u16_to_norm(frame->u.wheel.y));
        }
        if (backend->mouse_wheel) {
            backend->mouse_wheel(ctx, (double)frame->u.wheel.dx, (double)frame->u.wheel.dy);
        }
        return true;

    case TR_WIRE_OP_KEY_DOWN:
    case TR_WIRE_OP_KEY_UP: {
        char code[256];
        memcpy(code, frame->u.key.code, frame->u.key.code_len);
        code[frame->u.key.code_len] = '\0';
        if (backend->key) {
            backend->key(ctx, code, frame->u.key.down, frame->u.key.mods);
        }
        return true;
    }

    case TR_WIRE_OP_TEXT: {
        uint16_t byte_len = frame->u.text.byte_len;
        char stack_buf[512];
        char *buf = stack_buf;
        if ((size_t)byte_len >= sizeof(stack_buf)) {
            buf = (char *)malloc((size_t)byte_len + 1u);
            if (!buf) return false;
        }
        size_t out_len = 0u;
        for (size_t i = 0u; i < (size_t)byte_len; ++i) {
            if (frame->u.text.utf8[i] != 0u) {
                buf[out_len++] = (char)frame->u.text.utf8[i];
            }
        }
        buf[out_len] = '\0';
        if (out_len > 0u && backend->text) {
            backend->text(ctx, buf);
        }
        if (buf != stack_buf) free(buf);
        return true;
    }

    case TR_WIRE_OP_MAGNIFY: {
        if (!tr_input_state_magnify(state, frame->u.magnify.phase, &state_ops, &cb_ctx)) {
            return false;
        }
        tr_magnify_phase_t phase =
            (frame->u.magnify.phase == TR_WIRE_MAGNIFY_BEGIN) ? TR_MAGNIFY_BEGIN :
            (frame->u.magnify.phase == TR_WIRE_MAGNIFY_CHANGE) ? TR_MAGNIFY_CHANGE :
                                                                 TR_MAGNIFY_END;
        bool has_pos = frame->u.magnify.has_pos;
        double nx = has_pos ? tr_wire_u16_to_norm(frame->u.magnify.x) : 0.5;
        double ny = has_pos ? tr_wire_u16_to_norm(frame->u.magnify.y) : 0.5;
        if (backend->magnify) {
            backend->magnify(ctx, phase, has_pos, nx, ny, (double)frame->u.magnify.amount);
        }
        return true;
    }

    case TR_WIRE_OP_PEN:
        return true;

    default:
        return false;
    }
}

static inline bool tr_input_wire_dispatch_locked(
    tr_input_state_t *state, tr_wire_seq_t *seq, const tr_wire_input_t *frame,
    const tr_input_wire_backend_t *backend, void *ctx, bool *out_request_focus) {
    state->pointer_seq = *seq;
    bool ok = tr_input_wire_dispatch_frame_locked(state, frame, backend, ctx, out_request_focus);
    *seq = state->pointer_seq;
    return ok;
}

#endif
