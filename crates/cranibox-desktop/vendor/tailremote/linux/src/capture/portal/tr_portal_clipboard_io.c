#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_portal_clipboard.h"
#include "capture/tr_portal_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

bool tr_portal_clipboard_is_text_mime(const char *mime) {
    return mime && (strcmp(mime, "text/plain;charset=utf-8") == 0 ||
                    strcmp(mime, "text/plain") == 0 ||
                    strcmp(mime, "UTF8_STRING") == 0);
}

uint32_t tr_portal_clipboard_mime_bit(const char *mime) {
    if (!mime) return 0u;
    if (strcmp(mime, "text/uri-list") == 0) return TR_CLIP_MIME_URI_LIST;
    if (strcmp(mime, "text/plain;charset=utf-8") == 0) return TR_CLIP_MIME_TEXT_UTF8;
    if (strcmp(mime, "text/plain") == 0) return TR_CLIP_MIME_TEXT_PLAIN;
    if (strcmp(mime, "UTF8_STRING") == 0) return TR_CLIP_MIME_UTF8_STRING;
    if (strcmp(mime, "image/png") == 0) return TR_CLIP_MIME_IMAGE_PNG;
    if (strcmp(mime, "text/html") == 0) return TR_CLIP_MIME_TEXT_HTML;
    if (strcmp(mime, "x-kde-passwordManagerHint") == 0) return TR_CLIP_MIME_PASSWORD_HINT;
    return 0u;
}

const char *tr_portal_clipboard_choose_mime(uint32_t mask, const char *hint) {
    if (hint && hint[0]) {
        uint32_t bit = tr_portal_clipboard_mime_bit(hint);
        if (bit && (mask & bit)) return hint;
    }
    if (mask & TR_CLIP_MIME_TEXT_UTF8) return "text/plain;charset=utf-8";
    if (mask & TR_CLIP_MIME_TEXT_PLAIN) return "text/plain";
    if (mask & TR_CLIP_MIME_UTF8_STRING) return "UTF8_STRING";
    if (mask & TR_CLIP_MIME_IMAGE_PNG) return "image/png";
    return NULL;
}

void tr_portal_clipboard_normalize_mime(char *mime_out, size_t mime_cap, const char *chosen) {
    if (!mime_out || mime_cap == 0 || !chosen) return;
    if (strcmp(chosen, "UTF8_STRING") == 0 || strcmp(chosen, "text/plain") == 0) {
        snprintf(mime_out, mime_cap, "%s", "text/plain;charset=utf-8");
    } else {
        snprintf(mime_out, mime_cap, "%s", chosen);
    }
}

int64_t tr_portal_clipboard_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void clip_set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && !(flags & O_NONBLOCK)) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

int tr_portal_clipboard_read_fd(int fd, size_t max_bytes, int timeout_ms, int stop_fd,
                                uint8_t **data_out, size_t *len_out) {
    if (data_out) *data_out = NULL;
    if (len_out) *len_out = 0;
    if (fd < 0 || !data_out || !len_out) {
        if (fd >= 0) close(fd);
        return -1;
    }
    clip_set_nonblock(fd);

    size_t cap = 4096;
    if (cap > max_bytes + 1) cap = max_bytes + 1;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        close(fd);
        return -1;
    }

    size_t len = 0;
    int64_t deadline = tr_portal_clipboard_mono_ms() + timeout_ms;
    bool ok = false;

    for (;;) {
        int64_t rem = deadline - tr_portal_clipboard_mono_ms();
        if (rem <= 0) break;
        struct pollfd pfds[2] = {
            { .fd = fd, .events = POLLIN, .revents = 0 },
            { .fd = stop_fd, .events = POLLIN, .revents = 0 },
        };
        nfds_t nfds = (stop_fd >= 0) ? 2 : 1;
        int pr = poll(pfds, nfds, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) break;
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            break;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            for (;;) {
                if (len == max_bytes) {
                    uint8_t probe = 0;
                    ssize_t r = read(fd, &probe, 1);
                    if (r == 0) {
                        ok = true;
                        goto done;
                    }
                    if (r < 0 && errno == EINTR) continue;
                    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                    goto done;
                }
                if (len + 1 >= cap) {
                    size_t next = cap * 2;
                    if (next > max_bytes + 1) next = max_bytes + 1;
                    uint8_t *nb = (uint8_t *)realloc(buf, next);
                    if (!nb) goto done;
                    buf = nb;
                    cap = next;
                }
                ssize_t r = read(fd, buf + len, cap - 1 - len);
                if (r > 0) {
                    len += (size_t)r;
                    continue;
                }
                if (r == 0) {
                    ok = true;
                    goto done;
                }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                goto done;
            }
        } else if (pfds[0].revents & (POLLERR | POLLNVAL)) {
            break;
        }
    }

done:
    close(fd);
    if (!ok) {
        free(buf);
        return -1;
    }
    buf[len] = '\0';
    *data_out = buf;
    *len_out = len;
    return 0;
}

bool tr_portal_clipboard_write_fd(int fd, const uint8_t *data, size_t len, int timeout_ms,
                                  int stop_fd) {
    if (fd < 0) return false;
    if (!data && len > 0) {
        close(fd);
        return false;
    }
    clip_set_nonblock(fd);

    sigset_t sigpipe_set, old_mask;
    sigemptyset(&sigpipe_set);
    sigaddset(&sigpipe_set, SIGPIPE);
    bool masked = (pthread_sigmask(SIG_BLOCK, &sigpipe_set, &old_mask) == 0);

    int64_t deadline = tr_portal_clipboard_mono_ms() + timeout_ms;
    size_t written = 0;
    bool ok = true;

    while (written < len) {
        int64_t rem = deadline - tr_portal_clipboard_mono_ms();
        if (rem <= 0) {
            ok = false;
            break;
        }
        struct pollfd pfds[2] = {
            { .fd = fd, .events = POLLOUT, .revents = 0 },
            { .fd = stop_fd, .events = POLLIN, .revents = 0 },
        };
        nfds_t nfds = (stop_fd >= 0) ? 2 : 1;
        int pr = poll(pfds, nfds, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (pr == 0) {
            ok = false;
            break;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            ok = false;
            break;
        }
        if (pfds[0].revents & POLLOUT) {
            ssize_t n = write(fd, data + written, len - written);
            if (n > 0) {
                written += (size_t)n;
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                ok = false;
                break;
            }
        } else if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            ok = false;
            break;
        }
    }

    close(fd);
    if (masked) {
        struct timespec zero = { 0, 0 };
        while (sigtimedwait(&sigpipe_set, NULL, &zero) > 0) {
        }
        (void)pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    }
    return ok;
}

#ifdef TAILREMOTE_HAS_SDBUS

static void parse_mime_array(sd_bus_message *m, tr_portal_clip_owner_t *out) {
    if (sd_bus_message_enter_container(m, 'a', "s") <= 0) return;
    const char *mime = NULL;
    while (sd_bus_message_read(m, "s", &mime) > 0) {
        if (out->mime_count < UINT32_MAX) out->mime_count++;
        out->mime_mask |= tr_portal_clipboard_mime_bit(mime);
    }
    sd_bus_message_exit_container(m);
}

bool tr_portal_clipboard_parse_owner_msg(sd_bus_message *m, const char *expected_handle,
                                         tr_portal_clip_owner_t *out) {
    const char *handle = NULL;
    if (sd_bus_message_read(m, "o", &handle) <= 0 || !handle ||
        !expected_handle || strcmp(handle, expected_handle) != 0) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->seen = true;
    if (sd_bus_message_enter_container(m, 'a', "{sv}") > 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL;
            if (sd_bus_message_read(m, "s", &key) <= 0 || !key) {
                sd_bus_message_skip(m, "v");
                sd_bus_message_exit_container(m);
                continue;
            }
            if (strcmp(key, "session_is_owner") == 0) {
                int v = 0;
                if (sd_bus_message_enter_container(m, 'v', "b") > 0) {
                    if (sd_bus_message_read(m, "b", &v) > 0) out->session_is_owner = (v != 0);
                    sd_bus_message_exit_container(m);
                } else {
                    sd_bus_message_skip(m, "v");
                }
            } else if (strcmp(key, "mime_types") == 0) {
                char vtype = 0;
                const char *vcontents = NULL;
                if (sd_bus_message_peek_type(m, &vtype, &vcontents) > 0 && vtype == 'v' && vcontents) {
                    if (strcmp(vcontents, "as") == 0) {
                        if (sd_bus_message_enter_container(m, 'v', "as") > 0) {
                            parse_mime_array(m, out);
                            sd_bus_message_exit_container(m);
                        }
                    } else if (strcmp(vcontents, "(as)") == 0) {
                        if (sd_bus_message_enter_container(m, 'v', "(as)") > 0) {
                            if (sd_bus_message_enter_container(m, 'r', "as") > 0) {
                                parse_mime_array(m, out);
                                sd_bus_message_exit_container(m);
                            }
                            sd_bus_message_exit_container(m);
                        }
                    } else {
                        sd_bus_message_skip(m, "v");
                    }
                } else {
                    sd_bus_message_skip(m, "v");
                }
            } else {
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    return true;
}

static int on_early_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    tr_portal_clip_early_t *early = (tr_portal_clip_early_t *)userdata;
    tr_portal_clip_owner_t parsed;
    if (early && tr_portal_clipboard_parse_owner_msg(m, early->session_handle, &parsed)) {
        early->owner = parsed;
    }
    return 0;
}

bool tr_portal_clipboard_request(sd_bus *bus, const char *session_handle) {
    if (!bus || !session_handle || !session_handle[0]) return false;
    sd_bus_message *m = NULL;
    if (sd_bus_message_new_method_call(bus, &m, TR_PORTAL_DEST, TR_PORTAL_PATH,
                                       TR_PORTAL_IFACE_CLIP, "RequestClipboard") < 0) {
        return false;
    }
    int r = sd_bus_message_append(m, "oa{sv}", session_handle, 0);
    if (r >= 0) {
        r = sd_bus_call(bus, m, 3000000ULL, NULL, NULL);
    }
    sd_bus_message_unref(m);
    return r >= 0;
}

sd_bus_slot *tr_portal_clipboard_watch_early(sd_bus *bus, tr_portal_clip_early_t *early) {
    if (!bus || !early) return NULL;
    sd_bus_slot *slot = NULL;
    if (sd_bus_match_signal(bus, &slot, TR_PORTAL_DEST, TR_PORTAL_PATH,
                            TR_PORTAL_IFACE_CLIP, "SelectionOwnerChanged",
                            on_early_owner_changed, early) < 0) {
        return NULL;
    }
    return slot;
}

sd_bus_message *tr_portal_clipboard_new_set_selection_msg(sd_bus *bus, const char *session_handle,
                                                          const char *const *mimes, size_t mime_count) {
    sd_bus_message *call = NULL;
    int r = sd_bus_message_new_method_call(bus, &call, TR_PORTAL_DEST, TR_PORTAL_PATH,
                                           TR_PORTAL_IFACE_CLIP, "SetSelection");
    if (r >= 0) r = sd_bus_message_append(call, "o", session_handle);
    if (r >= 0) r = sd_bus_message_open_container(call, 'a', "{sv}");
    if (r >= 0) r = sd_bus_message_open_container(call, 'e', "sv");
    if (r >= 0) r = sd_bus_message_append(call, "s", "mime_types");
    if (r >= 0) r = sd_bus_message_open_container(call, 'v', "as");
    if (r >= 0) r = sd_bus_message_open_container(call, 'a', "s");
    for (size_t i = 0; i < mime_count && r >= 0; ++i) {
        r = sd_bus_message_append(call, "s", mimes[i]);
    }
    if (r >= 0) r = sd_bus_message_close_container(call);
    if (r >= 0) r = sd_bus_message_close_container(call);
    if (r >= 0) r = sd_bus_message_close_container(call);
    if (r >= 0) r = sd_bus_message_close_container(call);
    if (r < 0) {
        sd_bus_message_unref(call);
        return NULL;
    }
    return call;
}

sd_bus_message *tr_portal_clipboard_new_fd_call_msg(sd_bus *bus, const char *session_handle,
                                                    const char *method, const char *mime,
                                                    uint32_t serial) {
    sd_bus_message *call = NULL;
    int r = sd_bus_message_new_method_call(bus, &call, TR_PORTAL_DEST, TR_PORTAL_PATH,
                                           TR_PORTAL_IFACE_CLIP, method);
    if (r >= 0) {
        r = mime ? sd_bus_message_append(call, "os", session_handle, mime)
                 : sd_bus_message_append(call, "ou", session_handle, serial);
    }
    if (r < 0) {
        sd_bus_message_unref(call);
        return NULL;
    }
    return call;
}

size_t tr_portal_clipboard_build_mimes(const char *eff_mime, bool has_alt_text,
                                       const char *mimes_out[4], uint32_t *mask_out) {
    size_t n = 0;
    if (has_alt_text) {
        mimes_out[n++] = eff_mime;
        mimes_out[n++] = "text/plain;charset=utf-8";
        mimes_out[n++] = "text/plain";
        mimes_out[n++] = "UTF8_STRING";
    } else if (tr_portal_clipboard_is_text_mime(eff_mime)) {
        mimes_out[n++] = "text/plain;charset=utf-8";
        mimes_out[n++] = "text/plain";
        mimes_out[n++] = "UTF8_STRING";
    } else {
        mimes_out[n++] = eff_mime;
    }
    uint32_t mask = 0;
    for (size_t i = 0; i < n; ++i) mask |= tr_portal_clipboard_mime_bit(mimes_out[i]);
    if (mask_out) *mask_out = mask;
    return n;
}

void tr_portal_clipboard_send_write_done_locked(tr_portal_session_t *ps, uint32_t serial, bool success) {
    if (!atomic_load(&ps->open) || !ps->bus) return;
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(ps->bus, &m, TR_PORTAL_DEST, TR_PORTAL_PATH,
                                           TR_PORTAL_IFACE_CLIP, "SelectionWriteDone");
    if (r >= 0) r = sd_bus_message_append(m, "oub", ps->session_handle, serial, success ? 1 : 0);
    if (r >= 0) {
        (void)sd_bus_message_set_expect_reply(m, 0);
        (void)sd_bus_send(ps->bus, m, NULL);
    }
    sd_bus_message_unref(m);
}

typedef struct {
    tr_portal_session_t *ps;
    uint32_t serial;
} clip_abort_ctx_t;

static int on_async_abort_write_reply(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)m;
    (void)ret_err;
    clip_abort_ctx_t *ctx = (clip_abort_ctx_t *)userdata;
    if (ctx && ctx->ps) {
        tr_portal_clipboard_send_write_done_locked(ctx->ps, ctx->serial, false);
    }
    return 0;
}

void tr_portal_clipboard_abort_async_locked(tr_portal_session_t *ps, uint32_t serial) {
    if (!ps || !atomic_load(&ps->open) || !ps->bus) return;
    sd_bus_message *call = tr_portal_clipboard_new_fd_call_msg(
        ps->bus, ps->session_handle, "SelectionWrite", NULL, serial);
    if (!call) {
        tr_portal_clipboard_send_write_done_locked(ps, serial, false);
        return;
    }
    clip_abort_ctx_t *ctx = (clip_abort_ctx_t *)malloc(sizeof(*ctx));
    sd_bus_slot *slot = NULL;
    if (!ctx) {
        sd_bus_message_unref(call);
        tr_portal_clipboard_send_write_done_locked(ps, serial, false);
        return;
    }
    ctx->ps = ps;
    ctx->serial = serial;
    if (sd_bus_call_async(ps->bus, &slot, call, on_async_abort_write_reply, ctx, 1500000ULL) < 0) {
        free(ctx);
        sd_bus_message_unref(call);
        tr_portal_clipboard_send_write_done_locked(ps, serial, false);
        return;
    }
    sd_bus_message_unref(call);
    (void)sd_bus_slot_set_destroy_callback(slot, free);
    (void)sd_bus_slot_set_floating(slot, 1);
    sd_bus_slot_unref(slot);
}

void tr_portal_clipboard_init_mono_cond(pthread_cond_t *cv) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    (void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(cv, &attr);
    pthread_condattr_destroy(&attr);
}

struct timespec tr_portal_clipboard_mono_deadline_ms(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

void tr_portal_clipboard_signal_stop_fd(int fd) {
    if (fd < 0) return;
    uint64_t one = 1;
    ssize_t n = write(fd, &one, sizeof(one));
    (void)n;
}

static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_portal_session_t *g_reg_sessions[4];
static int g_reg_count = 0;

void tr_portal_clipboard_reg_add(tr_portal_session_t *ps) {
    pthread_mutex_lock(&g_reg_mu);
    if (g_reg_count < 4) g_reg_sessions[g_reg_count++] = ps;
    pthread_mutex_unlock(&g_reg_mu);
}

void tr_portal_clipboard_reg_remove(tr_portal_session_t *ps) {
    pthread_mutex_lock(&g_reg_mu);
    for (int i = 0; i < g_reg_count; ++i) {
        if (g_reg_sessions[i] == ps) {
            for (int j = i; j + 1 < g_reg_count; ++j) g_reg_sessions[j] = g_reg_sessions[j + 1];
            g_reg_sessions[--g_reg_count] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_reg_mu);
}

tr_portal_session_t *tr_portal_clipboard_reg_acquire(bool (*is_active_fn)(const tr_portal_session_t *)) {
    pthread_mutex_lock(&g_reg_mu);
    tr_portal_session_t *found = NULL;
    for (int i = g_reg_count - 1; i >= 0; --i) {
        tr_portal_session_t *cand = g_reg_sessions[i];
        if (!cand || !tr_portal_session_is_open(cand) || !is_active_fn(cand)) continue;
        int cur = atomic_load(&cand->refcount);
        while (cur > 0) {
            if (atomic_compare_exchange_weak(&cand->refcount, &cur, cur + 1)) {
                found = cand;
                break;
            }
        }
        if (found) break;
    }
    pthread_mutex_unlock(&g_reg_mu);
    return found;
}

tr_clip_buf_t *tr_portal_clip_buf_new(const uint8_t *data, size_t len) {
    tr_clip_buf_t *b = (tr_clip_buf_t *)malloc(sizeof(*b) + len + 1);
    if (!b) return NULL;
    atomic_init(&b->refs, 1);
    b->len = len;
    if (len > 0 && data) memcpy(b->data, data, len);
    b->data[len] = '\0';
    return b;
}

tr_clip_buf_t *tr_portal_clip_buf_ref(tr_clip_buf_t *b) {
    if (b) atomic_fetch_add(&b->refs, 1);
    return b;
}

void tr_portal_clip_buf_unref(tr_clip_buf_t *b) {
    if (b && atomic_fetch_sub(&b->refs, 1) == 1) free(b);
}

#endif
