#ifdef TAILREMOTE_HAS_PIPEWIRE
#include "tr_capture_pipewire_internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void *watch_theme(void *userdata) {
    tr_capture_pw_t *pw = userdata;
    tr_cursor_theme_t previous = pw->theme;
    while (!atomic_load(&pw->stopping)) {
        struct timespec deadline;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec++;
        pthread_mutex_lock(&pw->size_mu);
        int rc = 0;
        while (!atomic_load(&pw->stopping) && rc != ETIMEDOUT)
            rc = pthread_cond_timedwait(&pw->size_cv, &pw->size_mu, &deadline);
        pthread_mutex_unlock(&pw->size_mu);
        if (atomic_load(&pw->stopping)) break;
        tr_cursor_theme_t next;
        tr_cursor_theme_settings(&next);
        if (!memcmp(&next, &previous, sizeof(next))) continue;
        tr_cursor_hash_t *table = malloc(sizeof(*table));
        if (!table) continue;
        tr_cursor_hash_load(table, &next);
        pw_thread_loop_lock(pw->loop);
        tr_cursor_hash_t *old = pw->cursor.shapes;
        pw->cursor.shapes = table;
        if (pw->cursor.shape != 1)
            pw->cursor.shape = tr_cursor_hash_lookup(table, pw->cursor.bitmap_hash);
        tr_capture_pw_request_settle(pw);
        pw_thread_loop_unlock(pw->loop);
        free(old);
        previous = next;
    }
    return NULL;
}

void tr_pw_shape_start(tr_capture_pw_t *pw) {
    pw->shape_thread_started = pthread_create(&pw->shape_thread, NULL, watch_theme, pw) == 0;
}

void tr_pw_shape_stop(tr_capture_pw_t *pw) {
    pthread_mutex_lock(&pw->size_mu);
    pthread_cond_broadcast(&pw->size_cv);
    pthread_mutex_unlock(&pw->size_mu);
    if (pw->shape_thread_started) pthread_join(pw->shape_thread, NULL);
}

#endif
