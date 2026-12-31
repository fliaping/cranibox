#include "../tr_host_internal.h"

#include <stdio.h>

void *tr_host_start_media(void *userdata) {
    tr_session_t *s = userdata;
    if (!atomic_load(&s->tearing_down)) {
        tr_stylus_uinput_open(&s->stylus);
    }
    pthread_mutex_lock(&s->media_mu);
    tr_capture_t *cap = atomic_load(&s->tearing_down) ? NULL : tr_host_create_capture(s);
    if (cap && s->kwin_width) tr_capture_set_kwin_size(cap, s->kwin_width, s->kwin_height);
    pthread_mutex_unlock(&s->media_mu);
    int rc = cap && !atomic_load(&s->tearing_down)
        ? tr_capture_start_cancellable(cap, &s->tearing_down) : -1;
    pthread_mutex_lock(&s->media_mu);
    if (rc == 0 && !atomic_load(&s->tearing_down)) {
        tr_host_set_capture_locked(s, cap);
        snprintf(s->display_id, sizeof(s->display_id), "%s", tr_capture_get_display_id(cap));
        tr_stylus_uinput_set_display(&s->stylus, s->display_id);
        if (atomic_load(&s->connected)) tr_capture_request_settle(cap);
        if (s->input) tr_input_set_portal_stream(s->input, tr_capture_get_portal_session(cap),
                                                 tr_capture_get_portal_node(cap));
        tailrtc_stats_t stats;
        tailrtc_get_stats(s->rtc, &stats);
        if (s->audio_enabled && stats.audio_enabled && !s->audio) tr_host_start_audio(s);
        cap = NULL;
    } else if (!atomic_load(&s->tearing_down)) {
        snprintf(s->last_error, sizeof(s->last_error), "%s", tr_capture_startup_error(cap));
        atomic_store(&s->startup_failed, true);
    }
    s->startup_done = true;
    pthread_cond_broadcast(&s->capture_idle);
    pthread_mutex_unlock(&s->media_mu);
    if (cap) tr_capture_destroy(cap);
    tr_host_wake_reaper(s->host);
    return NULL;
}
