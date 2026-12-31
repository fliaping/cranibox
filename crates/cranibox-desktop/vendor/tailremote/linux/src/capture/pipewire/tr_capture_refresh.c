#include "../tr_capture_pipewire.h"

#ifdef TAILREMOTE_HAS_PIPEWIRE
#include "../tr_capture_pipewire_internal.h"
#include "tr_capture_refresh.h"
#include <time.h>

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void arm_timer(tr_capture_pw_t *pw) {
    struct timespec due = {
        .tv_sec = pw->refresh_us / 1000000,
        .tv_nsec = (pw->refresh_us % 1000000) * 1000,
    };
    pw_loop_update_timer(pw_thread_loop_get_loop(pw->loop), pw->refresh_timer, &due, NULL, true);
}

static void schedule_refresh(tr_capture_pw_t *pw, unsigned step) {
    int64_t due = now_us() + tr_refresh_delay_us(step);
    bool pending = pw->refresh_us && pw->refresh_us <= due;
    pw->refresh_step = step;
    pw->refresh_us = due;
    if (!pending) arm_timer(pw);
}

static bool can_refresh(tr_capture_pw_t *pw) {
    return pw->last_buffer && !atomic_load(&pw->stopping) &&
           pw_stream_get_state(pw->stream, NULL) == PW_STREAM_STATE_STREAMING &&
           tr_portal_session_is_open(pw->portal);
}

static void on_refresh(void *userdata, uint64_t count) {
    (void)count;
    tr_capture_pw_t *pw = userdata;
    int64_t deadline = pw->refresh_us;
    pw->refresh_us = 0;
    if (!can_refresh(pw)) return;
    if (now_us() < deadline) {
        pw->refresh_us = deadline;
        arm_timer(pw);
        return;
    }
    unsigned step = pw->refresh_step;
    tr_pw_emit_frame(pw, false, (uint8_t)(step + 1));
    schedule_refresh(pw, step < TR_SETTLE_STEPS ? step + 1 : step);
}

static void on_settle(void *userdata, uint64_t count) {
    (void)count;
    tr_capture_pw_t *pw = userdata;
    if (!can_refresh(pw)) return;
    tr_pw_emit_frame(pw, false, 1);
    schedule_refresh(pw, 1);
}

bool tr_pw_refresh_start(tr_capture_pw_t *pw) {
    struct pw_loop *loop = pw_thread_loop_get_loop(pw->loop);
    pw->refresh_timer = pw_loop_add_timer(loop, on_refresh, pw);
    pw->settle_event = pw_loop_add_event(loop, on_settle, pw);
    return pw->refresh_timer && pw->settle_event;
}

void tr_pw_refresh_stop(tr_capture_pw_t *pw, struct pw_loop *loop) {
    if (pw->settle_event) pw_loop_destroy_source(loop, pw->settle_event);
    if (pw->refresh_timer) pw_loop_destroy_source(loop, pw->refresh_timer);
    pw->settle_event = NULL;
    pw->refresh_timer = NULL;
}

void tr_pw_on_process(void *userdata) {
    tr_capture_pw_t *pw = (tr_capture_pw_t *)userdata;
    if (!pw || !pw->stream || atomic_load(&pw->stopping) ||
        !tr_portal_session_is_open(pw->portal)) {
        return;
    }
    if (!atomic_load_explicit(&pw->has_loop_tid, memory_order_relaxed)) {
        pw->loop_tid = pthread_self();
        atomic_store_explicit(&pw->has_loop_tid, true, memory_order_release);
    }

    bool captured = false;
    struct pw_buffer *b;
    while ((b = pw_stream_dequeue_buffer(pw->stream))) {
        if (!pw->has_format || !pw->on_frame || !b->buffer || b->buffer->n_datas < 1) {
            pw_stream_queue_buffer(pw->stream, b);
            continue;
        }
        tr_pw_update_cursor_meta(&pw->cursor, b->buffer,
                                 &pw->cursor_x, &pw->cursor_y, &pw->has_cursor_pos);
        struct spa_data *d = &b->buffer->datas[0];
        if (d->chunk && d->chunk->size > 0 &&
            !(d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
            if (pw->last_buffer) pw_stream_queue_buffer(pw->stream, pw->last_buffer);
            pw->last_buffer = b;
            captured = true;
        } else {
            pw_stream_queue_buffer(pw->stream, b);
        }
    }
    if (pw->last_buffer) {
        tr_pw_emit_frame(pw, captured, 0);
        schedule_refresh(pw, 0);
    }
}

#endif
