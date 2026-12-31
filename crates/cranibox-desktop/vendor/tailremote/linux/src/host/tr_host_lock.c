#include "tr_host_internal.h"

#include <errno.h>
#include <dlfcn.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_SDBUS
#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>

struct tr_host_lock {
    tr_host_t *host;
    sd_bus *bus;
    sd_bus_slot *slot;
    char *path;
    int wake;
    pthread_t thread;
    bool started;
    bool blocks_capture;
    atomic_bool stop;
};

static void set_locked(struct tr_host_lock *watch, bool locked) {
    tr_host_t *host = watch->host;
    tr_session_t *closed[TR_MAX_SESSIONS];
    int count = 0;
    pthread_mutex_lock(&host->mu);
    host->prompt_locked = locked;
    bool denied_peer = locked && tr_direct_poll_locked(host);
    if (!watch->blocks_capture) {
        if (denied_peer) tr_host_reap_and_unlock(host);
        else pthread_mutex_unlock(&host->mu);
        return;
    }
    bool changed = host->session_locked != locked;
    host->session_locked = locked;
    if (locked) {
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            tr_session_t *s = host->sessions[i];
            if (s && tr_host_detach_session_locked(host, s)) closed[count++] = s;
        }
    }
    tr_host_refresh_idle_inhibit_locked(host);
    bool wake = tr_host_update_idle_state_locked(host);
    pthread_mutex_unlock(&host->mu);
    if (changed) fprintf(stderr, "[logind] LockedHint=%s session=%s\n", locked ? "true" : "false", watch->path);
    for (int i = 0; i < count; ++i) {
        if (closed[i]->rtc) tailrtc_send_datachannel(closed[i]->rtc, "session-locked", 14);
        tr_host_teardown_session_resources(closed[i]);
    }
    if (count) tr_host_sync_sleep_inhibit(host);
    if (wake) tr_host_wake_reaper(host);
}

static void set_active(struct tr_host_lock *watch, bool active) {
    tr_host_t *host = watch->host;
    pthread_mutex_lock(&host->mu);
    host->session_inactive = !active;
    if (!active && tr_direct_poll_locked(host)) tr_host_reap_and_unlock(host);
    else pthread_mutex_unlock(&host->mu);
}

static void read_locked(struct tr_host_lock *watch) {
    int value = 0;
    int r = sd_bus_get_property_trivial(watch->bus, "org.freedesktop.login1", watch->path,
                                      "org.freedesktop.login1.Session", "LockedHint", NULL, 'b', &value);
    if (r >= 0) set_locked(watch, value != 0);
    else fprintf(stderr, "[logind] LockedHint Get: %s\n", strerror(-r));
    r = sd_bus_get_property_trivial(watch->bus, "org.freedesktop.login1", watch->path,
                                    "org.freedesktop.login1.Session", "Active", NULL, 'b', &value);
    if (r >= 0) set_active(watch, value != 0);
}

static int properties_changed(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)error;
    struct tr_host_lock *watch = data;
    const char *iface = NULL, *key = NULL;
    if (sd_bus_message_read(m, "s", &iface) <= 0 ||
        strcmp(iface, "org.freedesktop.login1.Session") != 0) return 0;
    if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0) return 0;
    bool found = false;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        if (sd_bus_message_read(m, "s", &key) <= 0) return 0;
        if (!strcmp(key, "LockedHint") || !strcmp(key, "Active")) {
            int value = 0;
            if (sd_bus_message_enter_container(m, 'v', "b") <= 0 ||
                sd_bus_message_read(m, "b", &value) <= 0) return 0;
            sd_bus_message_exit_container(m);
            if (!strcmp(key, "Active")) set_active(watch, value != 0);
            else set_locked(watch, value != 0);
            found = true;
        } else sd_bus_message_skip(m, "v");
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
    if (!found && sd_bus_message_enter_container(m, 'a', "s") > 0) {
        while (sd_bus_message_read(m, "s", &key) > 0)
            if (!strcmp(key, "LockedHint") || !strcmp(key, "Active")) read_locked(watch);
    }
    return 0;
}

static void *watch_main(void *data) {
    struct tr_host_lock *watch = data;
    while (!atomic_load(&watch->stop)) {
        int r;
        while ((r = sd_bus_process(watch->bus, NULL)) > 0 && !atomic_load(&watch->stop)) {}
        if (r < 0 || atomic_load(&watch->stop)) break;
        struct pollfd fds[] = {
            { .fd = sd_bus_get_fd(watch->bus), .events = (short)sd_bus_get_events(watch->bus) },
            { .fd = watch->wake, .events = POLLIN },
        };
        if (poll(fds, 2, -1) < 0 && errno != EINTR) break;
    }
    return NULL;
}
#endif

void tr_host_lock_stop(tr_host_t *host) {
#ifdef TAILREMOTE_HAS_SDBUS
    struct tr_host_lock *watch = host->lock_watch;
    if (!watch) return;
    atomic_store(&watch->stop, true);
    if (watch->started) {
        uint64_t one = 1;
        ssize_t written = write(watch->wake, &one, sizeof(one));
        (void)written;
        pthread_join(watch->thread, NULL);
    }
    sd_bus_slot_unref(watch->slot);
    sd_bus_flush_close_unref(watch->bus);
    if (watch->wake >= 0) close(watch->wake);
    free(watch->path);
    free(watch);
    host->lock_watch = NULL;
#else
    (void)host;
#endif
}

#ifdef TAILREMOTE_HAS_SDBUS
static bool session_blocks_capture_on_lock(void) {
    sd_bus *user_bus = NULL;
    sd_bus_message *reply = NULL;
    int owned = 0;
    if (sd_bus_open_user(&user_bus) < 0) return false;
    int r = sd_bus_call_method(user_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner", NULL, &reply, "s",
        "org.gnome.Mutter.RemoteDesktop");
    if (r >= 0) (void)sd_bus_message_read(reply, "b", &owned);
    sd_bus_message_unref(reply);
    sd_bus_flush_close_unref(user_bus);
    return owned != 0;
}
#endif

void tr_host_lock_start(tr_host_t *host) {
#ifdef TAILREMOTE_HAS_SDBUS
    char *session = NULL, *type = NULL;
    if (sd_uid_get_display(getuid(), &session) < 0) return;
    bool graphical = sd_session_get_type(session, &type) >= 0 &&
                     (!strcmp(type, "wayland") || !strcmp(type, "x11"));
    free(type);
    if (!graphical) { free(session); return; }
    struct tr_host_lock *watch = calloc(1, sizeof(*watch));
    if (!watch) { free(session); return; }
    watch->host = host;
    watch->blocks_capture = session_blocks_capture_on_lock();
    watch->wake = -1;
    atomic_init(&watch->stop, false);
    host->lock_watch = watch;
    sd_bus_message *reply = NULL;
    const char *path = NULL;
    int r = sd_bus_open_system(&watch->bus);
    if (r >= 0) r = sd_bus_call_method(watch->bus, "org.freedesktop.login1",
        "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "GetSession",
        NULL, &reply, "s", session);
    free(session);
    if (r >= 0 && sd_bus_message_read(reply, "o", &path) > 0) watch->path = strdup(path);
    sd_bus_message_unref(reply);
    if (!watch->path) { tr_host_lock_stop(host); return; }
    r = sd_bus_match_signal(watch->bus, &watch->slot, "org.freedesktop.login1", watch->path,
        "org.freedesktop.DBus.Properties", "PropertiesChanged", properties_changed, watch);
    if (r < 0) { tr_host_lock_stop(host); return; }
    fprintf(stderr, "[logind] Watching LockedHint session=%s\n", watch->path);
    read_locked(watch);
    watch->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (watch->wake < 0 || pthread_create(&watch->thread, NULL, watch_main, watch) != 0) {
        tr_host_lock_stop(host);
        return;
    }
    watch->started = true;
    if (!watch->blocks_capture) return;
    void *pam = dlopen("libpam.so.0", RTLD_NOW | RTLD_LOCAL);
    pthread_mutex_lock(&host->mu);
    host->can_unlock = pam && getuid() != 0 && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0 &&
        (access("/etc/pam.d/common-auth", R_OK) == 0 || access("/etc/pam.d/system-auth", R_OK) == 0);
    pthread_mutex_unlock(&host->mu);
    if (pam) dlclose(pam);
#else
    (void)host;
#endif
}

static void wipe(void *data, size_t len) {
    volatile unsigned char *p = data;
    while (len--) *p++ = 0;
}

static void skip_space(const unsigned char **p, const unsigned char *end) {
    while (*p < end && (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n')) ++*p;
}

static bool hex4(const unsigned char **p, const unsigned char *end, uint32_t *value) {
    if (end - *p < 4) return false;
    *value = 0;
    for (int i = 0; i < 4; ++i) {
        unsigned char c = *(*p)++;
        unsigned n = c >= '0' && c <= '9' ? c - '0' :
                     c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                     c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
        if (n == 16) return false;
        *value = (*value << 4) | n;
    }
    return true;
}

static bool secret_string(const unsigned char **p, const unsigned char *end,
                          char *out, size_t cap) {
    size_t len = 0;
    if (*p == end || *(*p)++ != '"') return false;
    while (*p < end) {
        uint32_t c = *(*p)++;
        if (c == '"') { out[len] = '\0'; return true; }
        if (c < 0x20) return false;
        if (c == '\\') {
            if (*p == end) return false;
            c = *(*p)++;
            switch (c) {
                case '"': case '\\': case '/': break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'u': {
                    if (!hex4(p, end, &c)) return false;
                    if (c >= 0xd800 && c <= 0xdbff) {
                        uint32_t low;
                        if (end - *p < 2 || *(*p)++ != '\\' || *(*p)++ != 'u' ||
                            !hex4(p, end, &low) || low < 0xdc00 || low > 0xdfff) return false;
                        c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
                    } else if (c >= 0xdc00 && c <= 0xdfff) return false;
                    break;
                }
                default: return false;
            }
        } else if (c >= 0x80) {
            unsigned count;
            uint32_t min;
            if (c >= 0xc2 && c <= 0xdf) { count = 1; min = 0x80; c &= 0x1f; }
            else if (c >= 0xe0 && c <= 0xef) { count = 2; min = 0x800; c &= 0x0f; }
            else if (c >= 0xf0 && c <= 0xf4) { count = 3; min = 0x10000; c &= 7; }
            else return false;
            if ((size_t)(end - *p) < count) return false;
            for (unsigned i = 0; i < count; ++i) {
                unsigned char next = *(*p)++;
                if ((next & 0xc0) != 0x80) return false;
                c = (c << 6) | (next & 0x3f);
            }
            if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return false;
        }
        if (!c) return false;
        size_t n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (len + n >= cap) return false;
        if (n == 1) out[len++] = (char)c;
        else {
            out[len++] = (char)((n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | (c >> (6 * (n - 1))));
            for (size_t i = n - 1; i > 0; --i) out[len++] = (char)(0x80 | ((c >> (6 * (i - 1))) & 0x3f));
        }
    }
    return false;
}

static bool extract_password(const tailhttp_req_t *req, char *password, size_t cap) {
    char key[9] = {0};
    bool valid = false;
    if (!req->body || req->body_len > 8192) goto done;
    const unsigned char *p = (const unsigned char *)req->body, *end = p + req->body_len;
    skip_space(&p, end);
    if (p == end || *p++ != '{') goto done;
    skip_space(&p, end);
    if (!secret_string(&p, end, key, sizeof(key)) || strcmp(key, "password")) goto done;
    skip_space(&p, end);
    if (p == end || *p++ != ':') goto done;
    skip_space(&p, end);
    if (!secret_string(&p, end, password, cap) || !password[0]) goto done;
    skip_space(&p, end);
    if (p == end || *p++ != '}') goto done;
    skip_space(&p, end);
    valid = p == end;
done:
    wipe(key, sizeof(key));
    if (req->body) wipe(req->body, req->body_len);
    if (!valid) wipe(password, cap);
    return valid;
}

#ifdef TAILREMOTE_HAS_SDBUS
static int password_conversation(int n, const struct pam_message **messages,
                                 struct pam_response **out, void *data) {
    if (n <= 0 || n > PAM_MAX_NUM_MSG) return PAM_CONV_ERR;
    struct pam_response *responses = calloc((size_t)n, sizeof(*responses));
    if (!responses) return PAM_BUF_ERR;
    for (int i = 0; i < n; ++i) {
        int style = messages[i]->msg_style;
        if (style == PAM_PROMPT_ECHO_OFF) {
            responses[i].resp = strdup(data);
            if (responses[i].resp) continue;
        } else if (style == PAM_TEXT_INFO || style == PAM_ERROR_MSG) continue;
        for (int j = 0; j <= i; ++j) {
            if (responses[j].resp) {
                wipe(responses[j].resp, strlen(responses[j].resp));
                free(responses[j].resp);
            }
        }
        free(responses);
        return PAM_CONV_ERR;
    }
    *out = responses;
    return PAM_SUCCESS;
}

static int verify_password(char *password, size_t len) {
    void *lib = dlopen("libpam.so.0", RTLD_NOW | RTLD_LOCAL);
    int result = PAM_SYSTEM_ERR;
    pam_handle_t *handle = NULL;
    int (*start)(const char *, const char *, const struct pam_conv *, pam_handle_t **) = NULL;
    int (*authenticate)(pam_handle_t *, int) = NULL;
    int (*end)(pam_handle_t *, int) = NULL;
    struct passwd entry, *user = NULL;
    char userbuf[16384];
    if (lib) {
        *(void **)(&start) = dlsym(lib, "pam_start");
        *(void **)(&authenticate) = dlsym(lib, "pam_authenticate");
        *(void **)(&end) = dlsym(lib, "pam_end");
    }
    struct pam_conv conversation = { password_conversation, password };
    const char *service = access("/etc/pam.d/common-auth", R_OK) == 0 ? "common-auth" : "system-auth";
    if (start && authenticate && end && getuid() != 0 &&
        getpwuid_r(getuid(), &entry, userbuf, sizeof(userbuf), &user) == 0 && user) {
        result = start(service, user->pw_name, &conversation, &handle);
        if (result == PAM_SUCCESS) result = authenticate(handle, PAM_DISALLOW_NULL_AUTHTOK);
    }
    wipe(password, len);
    if (handle) end(handle, result);
    if (lib) dlclose(lib);
    return result;
}

static bool unlock_session(tr_host_t *host) {
    sd_bus *bus = NULL;
    pthread_mutex_lock(&host->mu);
    struct tr_host_lock *watch = host->lock_watch;
    char *path = watch ? strdup(watch->path) : NULL;
    pthread_mutex_unlock(&host->mu);
    if (!path) return false;
    int r = sd_bus_open_system(&bus);
    if (r >= 0) r = sd_bus_call_method(bus, "org.freedesktop.login1", path,
        "org.freedesktop.login1.Session", "Unlock", NULL, NULL, "");
    uint64_t deadline = tr_host_now_ms() + 3000;
    int locked = 1;
    while (r >= 0 && locked && tr_host_now_ms() < deadline) {
        r = sd_bus_get_property_trivial(bus, "org.freedesktop.login1", path,
            "org.freedesktop.login1.Session", "LockedHint", NULL, 'b', &locked);
        if (r >= 0 && locked) usleep(20000);
    }
    sd_bus_flush_close_unref(bus);
    free(path);
    if (r >= 0 && !locked) set_locked(watch, false);
    return r >= 0 && !locked;
}
#endif

void tr_host_handle_unlock(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char password[513] = {0};
    bool valid = extract_password(req, password, sizeof(password));
    int status = 400;
    const char *message = "Enter your password.", *code = "unlock-password";
    if (!valid) goto done;
    pthread_mutex_lock(&host->mu);
    uint64_t now = tr_host_now_ms();
    if (now - host->unlock_window_ms >= 60000) {
        host->unlock_window_ms = now;
        host->unlock_failures = 0;
    }
    bool available = host->can_unlock && !host->stopping;
    bool limited = host->unlock_failures >= 5 || host->unlock_busy;
    if (available && !limited) host->unlock_busy = true;
    pthread_mutex_unlock(&host->mu);
    if (!available) {
        status = 409; message = "Unlock this desktop on the host."; code = "unlock-unavailable";
    } else if (limited) {
        status = 429; message = "Too many attempts. Try again in a minute."; code = "unlock-limited";
    } else {
#ifdef TAILREMOTE_HAS_SDBUS
        int result = verify_password(password, sizeof(password));
        bool unlocked = result == PAM_SUCCESS && unlock_session(host);
        status = unlocked ? 200 : result == PAM_SUCCESS ? 503 : 401;
        message = result == PAM_SUCCESS ? "Could not unlock. Try again." : "Incorrect password. Try again.";
        code = result == PAM_SUCCESS ? "unlock-failed" : "unlock-incorrect";
        pthread_mutex_lock(&host->mu);
        if (result != PAM_SUCCESS) host->unlock_failures++;
        else host->unlock_failures = 0;
        host->unlock_busy = false;
        pthread_mutex_unlock(&host->mu);
#else
        status = 409; message = "Unlock this desktop on the host."; code = "unlock-unavailable";
#endif
    }
done:
    wipe(password, sizeof(password));
    if (status == 200) tailhttp_send_json(conn, 200, "{}", 2, "Cache-Control: no-store\r\n");
    else tailhttp_send_error(conn, status, message, code, false);
}
