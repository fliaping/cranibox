#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_portal_clipboard.h"
#include "capture/tr_portal_internal.h"
#include "tr_input.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

enum {
    TR_PORTAL_CLIP_MAX_BYTES        = 16 * 1024 * 1024,
    TR_PORTAL_CLIP_IO_TIMEOUT_MS    = 1500,
    TR_PORTAL_CLIP_DBUS_TIMEOUT_MS  = 1500,
    TR_PORTAL_CLIP_DBUS_TIMEOUT_US  = 1500000ULL,
    TR_PORTAL_CLIP_OWN_GRACE_MS     = 1000,
    TR_PORTAL_CLIP_QUEUE_CAP        = 32,
    TR_PORTAL_CLIP_ABORT_CAP        = 64,
    TR_PORTAL_CLIP_PENDING_CAP      = 8,
};

#ifdef TAILREMOTE_HAS_SDBUS

typedef struct {
    uint32_t serial;
    char mime[128];
} tr_clip_xfer_t;

typedef struct clip_async_req {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
    bool ok;
    bool expect_fd;
    int fd;
    sd_bus_slot *slot;
    bool is_set_selection;
    uint64_t write_gen;
    uint32_t out_mask;
    uint32_t out_mime_count;
    tr_portal_clip_t *clip;
} clip_async_req_t;

struct tr_portal_clip {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_mutex_t read_mu;
    pthread_mutex_t write_mu;
    pthread_mutex_t join_mu;
    pthread_t worker_thread;
    bool worker_started;
    bool worker_joined;
    bool stop;
    bool owner_notify_pending;
    atomic_bool active;
    int stop_evfd;
    uint64_t owner_gen;
    uint64_t write_gen;
    bool set_selection_inflight;
    bool awaiting_own_owner;
    int64_t awaiting_own_deadline_ms;
    bool saw_own_owner_change;
    bool saw_external_after_own;
    bool has_stale_pre_write_owner;
    tr_portal_clip_owner_t stale_pre_write_owner;

    tr_portal_clip_owner_t owner;

    char out_mime[128];
    tr_clip_buf_t *out_buf;
    tr_clip_buf_t *out_alt_buf;

    tr_clip_xfer_t queue[TR_PORTAL_CLIP_QUEUE_CAP];
    size_t q_head;
    size_t q_count;

    uint32_t abort_q[TR_PORTAL_CLIP_ABORT_CAP];
    size_t abort_head;
    size_t abort_count;

    clip_async_req_t *pending_reqs[TR_PORTAL_CLIP_PENDING_CAP];
    size_t pending_count;

    sd_bus_slot *owner_slot;
    sd_bus_slot *transfer_slot;
};

static void wake_pending_reqs_locked(tr_portal_clip_t *clip) {
    for (size_t i = 0; i < clip->pending_count; ++i) {
        clip_async_req_t *r = clip->pending_reqs[i];
        if (!r) continue;
        pthread_mutex_lock(&r->mu);
        pthread_cond_broadcast(&r->cv);
        pthread_mutex_unlock(&r->mu);
    }
}

static void remove_pending_req_locked(tr_portal_clip_t *clip, clip_async_req_t *req) {
    for (size_t i = 0; i < clip->pending_count; ++i) {
        if (clip->pending_reqs[i] != req) continue;
        clip->pending_reqs[i] = clip->pending_reqs[clip->pending_count - 1];
        clip->pending_reqs[--clip->pending_count] = NULL;
        break;
    }
}

static void portal_clip_write_done(tr_portal_session_t *ps, uint32_t serial, bool success) {
    pthread_mutex_lock(&ps->mu);
    tr_portal_clipboard_send_write_done_locked(ps, serial, success);
    pthread_mutex_unlock(&ps->mu);
    tr_portal_monitor_wake(ps);
}

static int on_selection_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    tr_portal_session_t *ps = (tr_portal_session_t *)userdata;
    if (!ps || !ps->clip) return 0;
    tr_portal_clip_owner_t parsed;
    if (!tr_portal_clipboard_parse_owner_msg(m, ps->session_handle, &parsed)) return 0;

    tr_portal_clip_t *clip = ps->clip;
    tr_clip_buf_t *old_out = NULL;
    tr_clip_buf_t *old_alt = NULL;
    pthread_mutex_lock(&clip->mu);
    clip->owner_gen++;
    if (parsed.session_is_owner) {
        clip->owner = parsed;
        clip->saw_own_owner_change = true;
        clip->awaiting_own_owner = false;
        clip->has_stale_pre_write_owner = false;
    } else if ((clip->set_selection_inflight ||
                (clip->awaiting_own_owner &&
                 tr_portal_clipboard_mono_ms() < clip->awaiting_own_deadline_ms)) &&
               !clip->saw_own_owner_change) {
        if (clip->set_selection_inflight) {
            clip->stale_pre_write_owner = parsed;
            clip->has_stale_pre_write_owner = true;
        }
    } else {
        clip->awaiting_own_owner = false;
        clip->owner = parsed;
        if (clip->set_selection_inflight) {
            clip->saw_external_after_own = true;
        }
        old_out = clip->out_buf;
        old_alt = clip->out_alt_buf;
        clip->out_buf = NULL;
        clip->out_alt_buf = NULL;
        clip->out_mime[0] = '\0';
        clip->owner_notify_pending = true;
        pthread_cond_signal(&clip->cv);
    }
    pthread_mutex_unlock(&clip->mu);
    tr_portal_clip_buf_unref(old_out);
    tr_portal_clip_buf_unref(old_alt);
    return 0;
}

static int on_selection_transfer(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    tr_portal_session_t *ps = (tr_portal_session_t *)userdata;
    if (!ps || !ps->clip) return 0;
    const char *handle = NULL;
    const char *mime = NULL;
    uint32_t serial = 0;
    if (sd_bus_message_read(m, "osu", &handle, &mime, &serial) <= 0 ||
        !handle || !mime || strcmp(handle, ps->session_handle) != 0) {
        return 0;
    }

    tr_portal_clip_t *clip = ps->clip;
    bool fallback_done = false;
    uint32_t fallback_serial = 0;
    pthread_mutex_lock(&clip->mu);
    if (clip->q_count == TR_PORTAL_CLIP_QUEUE_CAP) {
        uint32_t evicted_serial = clip->queue[clip->q_head].serial;
        clip->q_head = (clip->q_head + 1) % TR_PORTAL_CLIP_QUEUE_CAP;
        clip->q_count--;
        if (clip->abort_count < TR_PORTAL_CLIP_ABORT_CAP) {
            size_t aidx = (clip->abort_head + clip->abort_count) % TR_PORTAL_CLIP_ABORT_CAP;
            clip->abort_q[aidx] = evicted_serial;
            clip->abort_count++;
        } else {
            fallback_done = true;
            fallback_serial = evicted_serial;
        }
    }
    size_t idx = (clip->q_head + clip->q_count) % TR_PORTAL_CLIP_QUEUE_CAP;
    clip->queue[idx].serial = serial;
    snprintf(clip->queue[idx].mime, sizeof(clip->queue[idx].mime), "%s", mime);
    clip->q_count++;
    pthread_cond_signal(&clip->cv);
    pthread_mutex_unlock(&clip->mu);

    if (fallback_done) {
        tr_portal_clipboard_abort_async_locked(ps, fallback_serial);
    }
    return 0;
}

static void revert_failed_write_locked(tr_portal_clip_t *clip, tr_clip_buf_t **old_out,
                                       tr_clip_buf_t **old_alt) {
    clip->awaiting_own_owner = false;
    *old_out = clip->out_buf;
    *old_alt = clip->out_alt_buf;
    clip->out_buf = NULL;
    clip->out_alt_buf = NULL;
    clip->out_mime[0] = '\0';
    if (clip->has_stale_pre_write_owner) {
        clip->owner = clip->stale_pre_write_owner;
        clip->owner_gen++;
        clip->has_stale_pre_write_owner = false;
        clip->owner_notify_pending = true;
        pthread_cond_signal(&clip->cv);
    }
}

static int on_async_reply(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    clip_async_req_t *req = (clip_async_req_t *)userdata;
    if (!req) return 0;

    bool ok = m && !sd_bus_message_is_method_error(m, NULL);
    int dup_fd = -1;
    if (ok && req->expect_fd) {
        int raw_fd = -1;
        if (sd_bus_message_read(m, "h", &raw_fd) >= 0 && raw_fd >= 0) {
            dup_fd = fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
        }
        if (dup_fd < 0) ok = false;
    }

    if (req->is_set_selection && req->clip) {
        tr_portal_clip_t *clip = req->clip;
        tr_clip_buf_t *old_out = NULL, *old_alt = NULL;
        pthread_mutex_lock(&clip->mu);
        if (clip->write_gen == req->write_gen) {
            clip->set_selection_inflight = false;
            if (ok) {
                if (!clip->saw_external_after_own) {
                    clip->owner.seen = true;
                    clip->owner.session_is_owner = true;
                    clip->owner.mime_mask = req->out_mask;
                    clip->owner.mime_count = req->out_mime_count;
                    clip->owner_gen++;
                }
                clip->awaiting_own_owner = !(clip->saw_own_owner_change || clip->saw_external_after_own);
                if (clip->awaiting_own_owner) {
                    clip->awaiting_own_deadline_ms = tr_portal_clipboard_mono_ms() + TR_PORTAL_CLIP_OWN_GRACE_MS;
                }
                clip->has_stale_pre_write_owner = false;
            } else {
                revert_failed_write_locked(clip, &old_out, &old_alt);
            }
        }
        pthread_mutex_unlock(&clip->mu);
        tr_portal_clip_buf_unref(old_out);
        tr_portal_clip_buf_unref(old_alt);
    }

    pthread_mutex_lock(&req->mu);
    req->ok = ok;
    req->fd = dup_fd;
    req->done = true;
    pthread_cond_broadcast(&req->cv);
    pthread_mutex_unlock(&req->mu);
    return 0;
}

static bool portal_clip_await_req(tr_portal_session_t *ps, clip_async_req_t *req) {
    tr_portal_clip_t *clip = ps->clip;
    struct timespec deadline = tr_portal_clipboard_mono_deadline_ms(TR_PORTAL_CLIP_DBUS_TIMEOUT_MS);

    pthread_mutex_lock(&req->mu);
    while (!req->done && atomic_load(&ps->open) && atomic_load(&clip->active)) {
        if (pthread_cond_timedwait(&req->cv, &req->mu, &deadline) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&req->mu);

    tr_clip_buf_t *old_out = NULL;
    tr_clip_buf_t *old_alt = NULL;
    pthread_mutex_lock(&ps->mu);
    if (req->slot) {
        sd_bus_slot_unref(req->slot);
        req->slot = NULL;
    }
    pthread_mutex_lock(&clip->mu);
    remove_pending_req_locked(clip, req);
    if (req->is_set_selection && !req->done &&
        clip->set_selection_inflight && clip->write_gen == req->write_gen) {
        clip->set_selection_inflight = false;
        revert_failed_write_locked(clip, &old_out, &old_alt);
    }
    pthread_mutex_unlock(&clip->mu);
    pthread_mutex_unlock(&ps->mu);
    tr_portal_clip_buf_unref(old_out);
    tr_portal_clip_buf_unref(old_alt);

    bool ok = req->done && req->ok;
    if (!ok && req->fd >= 0) {
        close(req->fd);
        req->fd = -1;
    }
    pthread_cond_destroy(&req->cv);
    pthread_mutex_destroy(&req->mu);
    return ok;
}

static int portal_clip_call_fd(tr_portal_session_t *ps, const char *method,
                               const char *mime, uint32_t serial) {
    tr_portal_clip_t *clip = ps->clip;
    if (!clip) return -1;

    clip_async_req_t req;
    memset(&req, 0, sizeof(req));
    req.expect_fd = true;
    req.fd = -1;
    pthread_mutex_init(&req.mu, NULL);
    tr_portal_clipboard_init_mono_cond(&req.cv);

    bool queued = false;
    pthread_mutex_lock(&ps->mu);
    if (atomic_load(&ps->open) && ps->bus && atomic_load(&clip->active)) {
        sd_bus_message *call = tr_portal_clipboard_new_fd_call_msg(
            ps->bus, ps->session_handle, method, mime, serial);
        pthread_mutex_lock(&clip->mu);
        if (call && clip->pending_count < TR_PORTAL_CLIP_PENDING_CAP &&
            sd_bus_call_async(ps->bus, &req.slot, call, on_async_reply, &req,
                              TR_PORTAL_CLIP_DBUS_TIMEOUT_US) >= 0) {
            clip->pending_reqs[clip->pending_count++] = &req;
            queued = true;
        }
        pthread_mutex_unlock(&clip->mu);
        sd_bus_message_unref(call);
    }
    pthread_mutex_unlock(&ps->mu);

    if (!queued) {
        pthread_cond_destroy(&req.cv);
        pthread_mutex_destroy(&req.mu);
        return -1;
    }
    tr_portal_monitor_wake(ps);
    if (!portal_clip_await_req(ps, &req)) return -1;
    return req.fd;
}

static tr_clip_buf_t *match_outgoing_locked(tr_portal_clip_t *clip, const char *mime) {
    if (!clip || !mime || !mime[0]) return NULL;
    if (clip->out_buf) {
        if (strcmp(clip->out_mime, mime) == 0) return tr_portal_clip_buf_ref(clip->out_buf);
        if (tr_portal_clipboard_is_text_mime(clip->out_mime) &&
            tr_portal_clipboard_is_text_mime(mime)) return tr_portal_clip_buf_ref(clip->out_buf);
    }
    if (clip->out_alt_buf && tr_portal_clipboard_is_text_mime(mime)) {
        return tr_portal_clip_buf_ref(clip->out_alt_buf);
    }
    return NULL;
}

static void portal_clip_abort_transfer(tr_portal_session_t *ps, uint32_t serial) {
    int fd = portal_clip_call_fd(ps, "SelectionWrite", NULL, serial);
    if (fd >= 0) close(fd);
    portal_clip_write_done(ps, serial, false);
}

static void *portal_clip_worker_main(void *arg) {
    tr_portal_session_t *ps = (tr_portal_session_t *)arg;
    tr_portal_clip_t *clip = ps->clip;

    for (;;) {
        bool notify = false;
        bool has_abort = false;
        bool has_xfer = false;
        uint32_t abort_serial = 0;
        tr_clip_xfer_t xfer;
        tr_clip_buf_t *buf = NULL;

        pthread_mutex_lock(&clip->mu);
        while (!clip->stop && !clip->owner_notify_pending &&
               clip->q_count == 0 && clip->abort_count == 0) {
            pthread_cond_wait(&clip->cv, &clip->mu);
        }
        if (clip->stop) {
            pthread_mutex_unlock(&clip->mu);
            break;
        }
        if (clip->owner_notify_pending) {
            clip->owner_notify_pending = false;
            notify = true;
        }
        if (clip->abort_count > 0) {
            abort_serial = clip->abort_q[clip->abort_head];
            clip->abort_head = (clip->abort_head + 1) % TR_PORTAL_CLIP_ABORT_CAP;
            clip->abort_count--;
            has_abort = true;
        } else if (clip->q_count > 0) {
            xfer = clip->queue[clip->q_head];
            clip->q_head = (clip->q_head + 1) % TR_PORTAL_CLIP_QUEUE_CAP;
            clip->q_count--;
            has_xfer = true;
            buf = match_outgoing_locked(clip, xfer.mime);
        }
        pthread_mutex_unlock(&clip->mu);

        if (notify) tr_clipboard_notify_changed();
        if (has_abort) {
            portal_clip_abort_transfer(ps, abort_serial);
        } else if (has_xfer) {
            if (!buf) {
                portal_clip_abort_transfer(ps, xfer.serial);
            } else {
                int fd = portal_clip_call_fd(ps, "SelectionWrite", NULL, xfer.serial);
                bool ok = (fd >= 0) &&
                          tr_portal_clipboard_write_fd(fd, buf->data, buf->len,
                                                       TR_PORTAL_CLIP_IO_TIMEOUT_MS,
                                                       clip->stop_evfd);
                portal_clip_write_done(ps, xfer.serial, ok);
                tr_portal_clip_buf_unref(buf);
            }
        }
    }
    return NULL;
}

static bool session_clip_active(const tr_portal_session_t *ps) {
    return ps && ps->clip && atomic_load(&ps->clip->active);
}

static tr_portal_session_t *acquire_active_session(void) {
    return tr_portal_clipboard_reg_acquire(session_clip_active);
}

static bool portal_clip_backend_is_active(void *ctx) {
    (void)ctx;
    tr_portal_session_t *ps = acquire_active_session();
    if (!ps) return false;
    tr_portal_session_unref(ps);
    return true;
}

static int portal_clip_backend_read(void *ctx, char *mime_out, size_t mime_cap,
                                    uint8_t **data_out, size_t *len_out, tr_clipboard_info_t *info) {
    (void)ctx;
    if (!data_out || !len_out) return -1;
    *data_out = NULL;
    *len_out = 0;
    tr_portal_session_t *ps = acquire_active_session();
    if (!ps) return -1;
    tr_portal_clip_t *clip = ps->clip;
    pthread_mutex_lock(&clip->read_mu);
    const char *hint = (mime_out && mime_cap > 0 && mime_out[0]) ? mime_out : NULL;
    char chosen[128] = {0};
    bool probe_initial = false;

    pthread_mutex_lock(&clip->mu);
    if (info) {
        info->session_is_owner = clip->owner.session_is_owner;
        info->owner_gen = clip->owner_gen;
    }
    if (clip->owner.session_is_owner && (clip->out_buf || clip->out_alt_buf)) {
        tr_clip_buf_t *self_buf = NULL;
        char self_mime[128] = {0};
        if (hint) {
            self_buf = match_outgoing_locked(clip, hint);
            if (self_buf) snprintf(self_mime, sizeof(self_mime), "%s", hint);
        }
        if (!self_buf && clip->out_alt_buf) {
            self_buf = tr_portal_clip_buf_ref(clip->out_alt_buf);
            snprintf(self_mime, sizeof(self_mime), "%s", "text/plain;charset=utf-8");
        }
        if (!self_buf && clip->out_buf) {
            self_buf = tr_portal_clip_buf_ref(clip->out_buf);
            snprintf(self_mime, sizeof(self_mime), "%s", clip->out_mime);
        }
        pthread_mutex_unlock(&clip->mu);
        int rc = -1;
        if (self_buf) {
            uint8_t *copy = (uint8_t *)malloc(self_buf->len + 1);
            if (copy) {
                if (self_buf->len > 0) memcpy(copy, self_buf->data, self_buf->len);
                copy[self_buf->len] = '\0';
                *data_out = copy;
                *len_out = self_buf->len;
                tr_portal_clipboard_normalize_mime(mime_out, mime_cap, self_mime);
                rc = 0;
            }
            tr_portal_clip_buf_unref(self_buf);
        }
        pthread_mutex_unlock(&clip->read_mu);
        tr_portal_session_unref(ps);
        return rc;
    }

    uint64_t snap_gen = clip->owner_gen;
    if (clip->owner.seen) {
        if (clip->owner.mime_mask & TR_CLIP_MIME_PASSWORD_HINT) {
            pthread_mutex_unlock(&clip->mu);
            pthread_mutex_unlock(&clip->read_mu);
            tr_portal_session_unref(ps);
            return -1;
        }
        const char *picked = tr_portal_clipboard_choose_mime(clip->owner.mime_mask, hint);
        if (!picked) {
            if (info) info->empty = true;
            pthread_mutex_unlock(&clip->mu);
            pthread_mutex_unlock(&clip->read_mu);
            tr_portal_session_unref(ps);
            return -1;
        }
        snprintf(chosen, sizeof(chosen), "%s", picked);
    } else {
        probe_initial = true;
    }
    pthread_mutex_unlock(&clip->mu);

    int rc = -1;
    const char *used_mime = NULL;
    if (probe_initial) {
        static const char *const k_probes[] = { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING" };
        for (size_t i = 0; i < 3; ++i) {
            int fd = portal_clip_call_fd(ps, "SelectionRead", k_probes[i], 0u);
            if (fd >= 0 && tr_portal_clipboard_read_fd(fd, TR_PORTAL_CLIP_MAX_BYTES,
                    TR_PORTAL_CLIP_IO_TIMEOUT_MS, clip->stop_evfd, data_out, len_out) == 0) {
                used_mime = k_probes[i];
                rc = 0;
                break;
            }
        }
    } else {
        int fd = portal_clip_call_fd(ps, "SelectionRead", chosen, 0u);
        if (fd >= 0 && tr_portal_clipboard_read_fd(fd, TR_PORTAL_CLIP_MAX_BYTES,
                TR_PORTAL_CLIP_IO_TIMEOUT_MS, clip->stop_evfd, data_out, len_out) == 0) {
            used_mime = chosen;
            rc = 0;
        }
    }

    if (rc == 0) {
        pthread_mutex_lock(&clip->mu);
        bool stale = (clip->owner_gen != snap_gen) ||
                     (clip->owner.seen && (clip->owner.mime_mask & TR_CLIP_MIME_PASSWORD_HINT));
        pthread_mutex_unlock(&clip->mu);
        if (stale) {
            free(*data_out);
            *data_out = NULL;
            *len_out = 0;
            rc = -1;
        } else {
            tr_portal_clipboard_normalize_mime(mime_out, mime_cap, used_mime);
        }
    } else if (probe_initial) {
        pthread_mutex_lock(&clip->mu);
        bool owner_changed = (clip->owner_gen != snap_gen);
        pthread_mutex_unlock(&clip->mu);
        if (!owner_changed && info) info->empty = true;
    }

    pthread_mutex_unlock(&clip->read_mu);
    tr_portal_session_unref(ps);
    return rc;
}

static int portal_clip_set_selection_impl(tr_portal_session_t *ps,
                                          const char *primary_mime,
                                          const uint8_t *primary_data, size_t primary_len,
                                          const uint8_t *alt_text, size_t alt_len) {
    if (!ps || !ps->clip || primary_len > TR_PORTAL_CLIP_MAX_BYTES ||
        alt_len > TR_PORTAL_CLIP_MAX_BYTES) {
        return -1;
    }
    const char *eff_mime = (primary_mime && primary_mime[0]) ? primary_mime
                                                             : "text/plain;charset=utf-8";
    tr_clip_buf_t *pbuf = tr_portal_clip_buf_new(primary_data, primary_len);
    if (!pbuf) return -1;
    tr_clip_buf_t *abuf = NULL;
    if (alt_text && alt_len > 0) {
        abuf = tr_portal_clip_buf_new(alt_text, alt_len);
        if (!abuf) {
            tr_portal_clip_buf_unref(pbuf);
            return -1;
        }
    }

    const char *mimes[4];
    uint32_t mask = 0;
    size_t mime_count = tr_portal_clipboard_build_mimes(eff_mime, abuf != NULL, mimes, &mask);

    tr_portal_clip_t *clip = ps->clip;
    pthread_mutex_lock(&clip->write_mu);

    clip_async_req_t req;
    memset(&req, 0, sizeof(req));
    req.fd = -1;
    req.is_set_selection = true;
    req.out_mask = mask;
    req.out_mime_count = (uint32_t)mime_count;
    req.clip = clip;
    pthread_mutex_init(&req.mu, NULL);
    tr_portal_clipboard_init_mono_cond(&req.cv);

    bool queued = false;
    tr_clip_buf_t *old_out = NULL;
    tr_clip_buf_t *old_alt = NULL;
    pthread_mutex_lock(&ps->mu);
    if (atomic_load(&ps->open) && ps->bus && atomic_load(&clip->active)) {
        sd_bus_message *call = tr_portal_clipboard_new_set_selection_msg(
            ps->bus, ps->session_handle, mimes, mime_count);
        pthread_mutex_lock(&clip->mu);
        if (call && clip->pending_count < TR_PORTAL_CLIP_PENDING_CAP) {
            req.write_gen = ++clip->write_gen;
            int r = sd_bus_call_async(ps->bus, &req.slot, call, on_async_reply, &req,
                                      TR_PORTAL_CLIP_DBUS_TIMEOUT_US);
            if (r >= 0) {
                old_out = clip->out_buf;
                old_alt = clip->out_alt_buf;
                clip->out_buf = pbuf;
                clip->out_alt_buf = abuf;
                snprintf(clip->out_mime, sizeof(clip->out_mime), "%s", eff_mime);
                clip->set_selection_inflight = true;
                clip->awaiting_own_owner = true;
                clip->awaiting_own_deadline_ms = tr_portal_clipboard_mono_ms() + TR_PORTAL_CLIP_OWN_GRACE_MS;
                clip->saw_own_owner_change = false;
                clip->saw_external_after_own = false;
                clip->has_stale_pre_write_owner = false;
                clip->pending_reqs[clip->pending_count++] = &req;
                queued = true;
            }
        }
        pthread_mutex_unlock(&clip->mu);
        sd_bus_message_unref(call);
    }
    pthread_mutex_unlock(&ps->mu);
    tr_portal_clip_buf_unref(old_out);
    tr_portal_clip_buf_unref(old_alt);

    int rc = -1;
    if (!queued) {
        tr_portal_clip_buf_unref(pbuf);
        tr_portal_clip_buf_unref(abuf);
        pthread_cond_destroy(&req.cv);
        pthread_mutex_destroy(&req.mu);
    } else {
        tr_portal_monitor_wake(ps);
        rc = portal_clip_await_req(ps, &req) ? 0 : -1;
    }

    pthread_mutex_unlock(&clip->write_mu);
    return rc;
}

static int portal_clip_backend_write(void *ctx, const char *mime, const uint8_t *data, size_t len) {
    (void)ctx;
    if (!data && len > 0) return -1;
    tr_portal_session_t *ps = acquire_active_session();
    if (!ps) return -1;
    int rc = portal_clip_set_selection_impl(ps, mime, data, len, NULL, 0);
    tr_portal_session_unref(ps);
    return rc;
}

static int portal_clip_backend_write_html(void *ctx, const char *html, size_t html_len,
                                          const char *fallback_text, size_t text_len) {
    (void)ctx;
    if (!html) return -1;
    tr_portal_session_t *ps = acquire_active_session();
    if (!ps) return -1;
    int rc = portal_clip_set_selection_impl(ps, "text/html", (const uint8_t *)html, html_len,
                                            (const uint8_t *)fallback_text, text_len);
    tr_portal_session_unref(ps);
    return rc;
}

static const tr_clipboard_backend_t k_portal_clip_ops = {
    .is_active  = portal_clip_backend_is_active,
    .read       = portal_clip_backend_read,
    .write      = portal_clip_backend_write,
    .write_html = portal_clip_backend_write_html,
};

bool tr_portal_clipboard_attach(tr_portal_session_t *ps, const tr_portal_clip_owner_t *initial_owner,
                                sd_bus_slot **early_slot) {
    if (!ps || !ps->bus || ps->clip) return false;
    tr_portal_clip_t *clip = (tr_portal_clip_t *)calloc(1, sizeof(*clip));
    if (!clip) return false;

    pthread_mutex_init(&clip->mu, NULL);
    pthread_cond_init(&clip->cv, NULL);
    pthread_mutex_init(&clip->read_mu, NULL);
    pthread_mutex_init(&clip->write_mu, NULL);
    pthread_mutex_init(&clip->join_mu, NULL);
    atomic_init(&clip->active, false);
    clip->stop_evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ps->clip = clip;

    int r1 = sd_bus_match_signal(ps->bus, &clip->owner_slot, TR_PORTAL_DEST, TR_PORTAL_PATH,
                                 TR_PORTAL_IFACE_CLIP, "SelectionOwnerChanged",
                                 on_selection_owner_changed, ps);
    int r2 = sd_bus_match_signal(ps->bus, &clip->transfer_slot, TR_PORTAL_DEST, TR_PORTAL_PATH,
                                 TR_PORTAL_IFACE_CLIP, "SelectionTransfer",
                                 on_selection_transfer, ps);
    while (sd_bus_process(ps->bus, NULL) > 0) {
    }
    if (early_slot && *early_slot) {
        sd_bus_slot_unref(*early_slot);
        *early_slot = NULL;
    }
    if (r1 < 0 || r2 < 0) {
        tr_portal_clipboard_destroy(ps);
        return false;
    }
    if (initial_owner && initial_owner->seen && !clip->owner.seen) {
        clip->owner = *initial_owner;
    }
    return true;
}

bool tr_portal_clipboard_activate(tr_portal_session_t *ps) {
    if (!ps || !ps->clip || !ps->monitor_started || !atomic_load(&ps->open)) return false;
    tr_portal_clip_t *clip = ps->clip;
    atomic_store(&clip->active, true);
    if (pthread_create(&clip->worker_thread, NULL, portal_clip_worker_main, ps) != 0) {
        atomic_store(&clip->active, false);
        return false;
    }
    clip->worker_started = true;
    tr_portal_clipboard_reg_add(ps);
    tr_clipboard_set_backend(&k_portal_clip_ops, NULL);
    tr_clipboard_notify_changed();
    return true;
}

void tr_portal_clipboard_notify_closed(tr_portal_session_t *ps) {
    if (!ps || !ps->clip) return;
    tr_portal_clip_t *clip = ps->clip;
    atomic_store(&clip->active, false);
    tr_portal_clipboard_signal_stop_fd(clip->stop_evfd);
    pthread_mutex_lock(&clip->mu);
    clip->owner_notify_pending = true;
    pthread_cond_signal(&clip->cv);
    wake_pending_reqs_locked(clip);
    pthread_mutex_unlock(&clip->mu);
}

void tr_portal_clipboard_close(tr_portal_session_t *ps) {
    if (!ps || !ps->clip) return;
    tr_portal_clip_t *clip = ps->clip;
    tr_portal_clipboard_reg_remove(ps);
    bool was_active = atomic_exchange(&clip->active, false);
    tr_portal_clipboard_signal_stop_fd(clip->stop_evfd);
    pthread_mutex_lock(&clip->mu);
    bool pending_notify = clip->owner_notify_pending;
    clip->owner_notify_pending = false;
    clip->stop = true;
    pthread_cond_broadcast(&clip->cv);
    wake_pending_reqs_locked(clip);
    pthread_mutex_unlock(&clip->mu);
    pthread_mutex_lock(&clip->join_mu);
    if (clip->worker_started && !clip->worker_joined) {
        pthread_join(clip->worker_thread, NULL);
        clip->worker_joined = true;
    }
    pthread_mutex_unlock(&clip->join_mu);
    if (was_active || pending_notify) tr_clipboard_notify_changed();
}

void tr_portal_clipboard_destroy(tr_portal_session_t *ps) {
    if (!ps || !ps->clip) return;
    tr_portal_clipboard_close(ps);
    tr_portal_clip_t *clip = ps->clip;
    ps->clip = NULL;
    if (clip->stop_evfd >= 0) close(clip->stop_evfd);
    if (clip->owner_slot) sd_bus_slot_unref(clip->owner_slot);
    if (clip->transfer_slot) sd_bus_slot_unref(clip->transfer_slot);
    tr_portal_clip_buf_unref(clip->out_buf);
    tr_portal_clip_buf_unref(clip->out_alt_buf);
    pthread_mutex_destroy(&clip->join_mu);
    pthread_mutex_destroy(&clip->write_mu);
    pthread_mutex_destroy(&clip->read_mu);
    pthread_cond_destroy(&clip->cv);
    pthread_mutex_destroy(&clip->mu);
    free(clip);
}

#else

void tr_portal_clipboard_notify_closed(tr_portal_session_t *ps) { (void)ps; }
void tr_portal_clipboard_close(tr_portal_session_t *ps) { (void)ps; }
void tr_portal_clipboard_destroy(tr_portal_session_t *ps) { (void)ps; }

#endif /* TAILREMOTE_HAS_SDBUS */
