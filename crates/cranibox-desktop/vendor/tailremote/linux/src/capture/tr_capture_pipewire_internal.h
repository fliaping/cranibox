#pragma once

#include "tr_capture_pipewire.h"
#include <pthread.h>
#include <stdatomic.h>
#include <pipewire/pipewire.h>

enum {
    TR_SPA_VIDEO_TRANSFER_SMPTE2084 = 14u,
};

struct tr_capture_pw {
    atomic_int refcount;
    tr_portal_session_t *portal;
    uint32_t node_id;
    atomic_int target_fps;
    tr_frame_cb on_frame;
    void *userdata;
    atomic_bool dmabuf_disabled;
    atomic_bool show_cursor;
    atomic_bool stopping;

    pthread_mutex_t ctrl_mu;
    pthread_mutex_t size_mu;
    pthread_cond_t size_cv;
    uint32_t req_width;
    uint32_t req_height;
    uint32_t cur_width;
    uint32_t cur_height;
    uint64_t format_gen;

    struct pw_thread_loop *loop;
    pthread_t loop_tid;
    atomic_bool has_loop_tid;
    struct pw_context *ctx;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_source *revoke_event;
    struct spa_source *settle_event;
    struct spa_source *refresh_timer;
    int64_t refresh_us;
    unsigned refresh_step;
    struct pw_buffer *last_buffer;
    uint64_t last_video_pts_us;
    int64_t last_emit_us;

    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint64_t drm_modifier;
    atomic_bool hdr_requested;
    bool hdr;
    bool has_format;
    bool has_modifier;

    tr_cursor_theme_t theme;
    pthread_t shape_thread;
    bool shape_thread_started;
    tr_pw_cursor_state_t cursor;
    int32_t cursor_x;
    int32_t cursor_y;
    bool has_cursor_pos;
};

void tr_pw_shape_start(tr_capture_pw_t *pw);
void tr_pw_shape_stop(tr_capture_pw_t *pw);

void tr_pw_emit_frame(tr_capture_pw_t *pw, bool captured, uint8_t step);
void tr_pw_on_process(void *userdata);
bool tr_pw_refresh_start(tr_capture_pw_t *pw);
void tr_pw_refresh_stop(tr_capture_pw_t *pw, struct pw_loop *loop);
