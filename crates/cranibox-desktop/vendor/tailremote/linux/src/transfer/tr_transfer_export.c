#include "tr_transfer_internal.h"
#include "tr_input.h"
#include "tr_proc.h"
#include "tailhttp/tailhttp.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

static int open_regular(const char *path, struct stat *st) {
    if (!path || path[0] != '/' || strlen(path) >= PATH_MAX) return -1;
    char copy[PATH_MAX];
    snprintf(copy, sizeof(copy), "%s", path + 1);
    int dir = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    char *save = NULL;
    char *part = strtok_r(copy, "/", &save);
    while (part && dir >= 0) {
        if (!strcmp(part, ".") || !strcmp(part, "..")) { close(dir); return -1; }
        char *next = strtok_r(NULL, "/", &save);
        int fd = openat(dir, part, O_CLOEXEC | O_NOFOLLOW |
                        (next ? O_PATH | O_DIRECTORY : O_RDONLY | O_NONBLOCK));
        close(dir);
        dir = fd;
        part = next;
    }
    if (dir >= 0 && (fstat(dir, st) != 0 || !S_ISREG(st->st_mode) || st->st_size <= 0)) {
        close(dir);
        return -1;
    }
    return dir;
}

static void put_le(uint8_t *out, uint64_t v, size_t bytes) {
    for (size_t i = 0; i < bytes; i++) out[i] = (uint8_t)(v >> (8u * i));
}

static bool make_token(char token[65]) {
    uint8_t raw[32];
    size_t n = 0;
    while (n < sizeof(raw)) {
        ssize_t r = getrandom(raw + n, sizeof(raw) - n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        n += (size_t)r;
    }
    for (size_t i = 0; i < sizeof(raw); i++) snprintf(token + 2*i, 3, "%02x", raw[i]);
    return true;
}

static size_t files_frame(tr_transfer_t *t, const uint8_t *data, size_t len, uint8_t *frame) {
    char *uris = strndup((const char *)data, len);
    if (!uris) return 0;
    size_t pos = 3, count = 0, scanned = 0;
    char *save = NULL;
    for (char *uri = strtok_r(uris, "\r\n", &save); uri && count < 16 && scanned < 64;
         uri = strtok_r(NULL, "\r\n", &save), scanned++) {
        if (strncmp(uri, "file:///", 8) != 0) continue;
        char path[PATH_MAX];
        if (!tailhttp_percent_decode(uri + 7, path, sizeof(path))) continue;
        struct stat st;
        int fd = open_regular(path, &st);
        if (fd < 0) continue;
        close(fd);
        const char *name = strrchr(path, '/');
        name = name ? name + 1 : path;
        size_t nl = strlen(name);
        if (!nl || nl > 255) continue;
        bool control = false;
        for (size_t i = 0; i < nl; i++) if ((unsigned char)name[i] < 32) control = true;
        if (control) continue;
        tr_download_t entry = {0};
        if (!make_token(entry.token)) continue;
        snprintf(entry.path, sizeof(entry.path), "%s", path);
        snprintf(entry.name, sizeof(entry.name), "%s", name);
        entry.dev = st.st_dev;
        entry.ino = st.st_ino;
        pthread_mutex_lock(&t->mu);
        t->downloads[t->download_next++ % 64] = entry;
        pthread_mutex_unlock(&t->mu);
        put_le(frame + pos, (uint64_t)st.st_size, 8); pos += 8;
        put_le(frame + pos, 64, 2); pos += 2;
        memcpy(frame + pos, entry.token, 64); pos += 64;
        put_le(frame + pos, nl, 2); pos += 2;
        memcpy(frame + pos, name, nl); pos += nl;
        count++;
    }
    free(uris);
    frame[0] = 0x13;
    put_le(frame + 1, count, 2);
    return count ? pos : 0;
}

static int snapshot(tr_transfer_t *t, uint8_t **data, size_t *len, char mime[128]) {
    strcpy(mime, "text/uri-list");
    tr_clipboard_info_t info;
    if (tr_clipboard_read_ex(mime, 128, data, len, &info) != 0) {
        bool empty = info.empty;
        if (!empty && !tr_clipboard_has_event_backend()) {
            const char *args[] = {"wl-paste", "--list-types", NULL};
            char *message = NULL;
            size_t bytes = 0;
            int status = -1;
            int rc = tr_proc_capture(args, 1000, 8192, true, &message, &bytes, &status);
            empty = rc == 0 && status == 1 && message &&
                    strcmp(message, "Nothing is copied\n") == 0;
            free(message);
        }
        if (!empty) return -1;
        free(*data);
        *data = (uint8_t *)strdup("");
        if (!*data) return -1;
        *len = 0;
        mime[0] = 0;
    }
    if (info.session_is_owner) {
        free(*data);
        return -1;
    }
    bool changed = !t->clip_seen || info.owner_gen != t->clip_owner_gen ||
                   strcmp(t->clip_mime, mime) || t->clip_len != *len ||
                   (*len && memcmp(t->clip_data, *data, *len));
    if (changed) {
        free(t->clip_frame);
        t->clip_frame = NULL;
        t->clip_frame_len = 0;
        free(t->clip_data);
        t->clip_data = *data;
        t->clip_len = *len;
        snprintf(t->clip_mime, sizeof(t->clip_mime), "%s", mime);
        t->clip_owner_gen = info.owner_gen;
        t->clip_seen = true;
    } else {
        free(*data);
    }
    *data = t->clip_data;
    return changed ? 1 : 0;
}

static size_t image_frame(tr_transfer_t *t, const uint8_t *data, size_t len, uint8_t *frame) {
    if (!data || len < 8 || len > 32 * 1024 * 1024) return 0;
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || dir[0] != '/') dir = "/tmp";
    char subdir[PATH_MAX];
    int sn = snprintf(subdir, sizeof(subdir), "%s/tailremote-clipboard-%u", dir, (unsigned)getuid());
    if (sn < 0 || (size_t)sn >= sizeof(subdir)) return 0;
    (void)mkdir(subdir, 0700);
    tr_download_t entry = {0};
    if (!make_token(entry.token)) return 0;
    int pn = snprintf(entry.path, sizeof(entry.path), "%s/tailremote-clipboard-%u/img-%s.png",
                      dir, (unsigned)getuid(), entry.token);
    if (pn < 0 || (size_t)pn >= sizeof(entry.path)) return 0;
    snprintf(entry.name, sizeof(entry.name), "%s", "clipboard.png");
    int fd = open(entry.path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); unlink(entry.path); return 0; }
        off += (size_t)w;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); unlink(entry.path); return 0; }
    close(fd);
    entry.dev = st.st_dev;
    entry.ino = st.st_ino;
    pthread_mutex_lock(&t->mu);
    t->downloads[t->download_next++ % 64] = entry;
    pthread_mutex_unlock(&t->mu);
    const size_t nl = strlen(entry.name);
    size_t pos = 0;
    frame[pos++] = 0x16;
    put_le(frame + pos, (uint64_t)len, 8); pos += 8;
    put_le(frame + pos, 64, 2); pos += 2;
    memcpy(frame + pos, entry.token, 64); pos += 64;
    put_le(frame + pos, nl, 2); pos += 2;
    memcpy(frame + pos, entry.name, nl); pos += nl;
    return pos;
}

uint8_t *tr_transfer_encode_clipboard(tr_transfer_t *t, const char *mime,
                                      const uint8_t *data, size_t len, size_t *size) {
    *size = 0;
    uint8_t *frame = malloc(65542);
    if (frame) {
        if (!strcmp(mime, "text/uri-list")) *size = files_frame(t, data, len, frame);
        if (!*size && !strcmp(mime, "image/png")) *size = image_frame(t, data, len, frame);
        if (!*size && (!len || !strncmp(mime, "text/plain", 10) || !strcmp(mime, "UTF8_STRING"))) {
            frame[0] = 0x12;
            frame[1] = len > 65536 ? 1 : 0;
            size_t bytes = len > 65536 ? 0 : len;
            put_le(frame + 2, bytes, 4);
            if (bytes) memcpy(frame + 6, data, bytes);
            *size = bytes + 6;
        }
        if (!*size) { frame[0] = 0x15; *size = 1; }
    }
    return frame;
}

static uint8_t *poll_clipboard(tr_transfer_t *t, size_t *size, uint64_t *revision) {
    *size = 0;
    pthread_mutex_lock(&t->clip_mu);
    uint8_t *data = NULL;
    size_t len = 0;
    char mime[128];
    int sr = snapshot(t, &data, &len, mime);
    if (sr < 0) {
        pthread_mutex_unlock(&t->clip_mu);
        return NULL;
    }
    if (sr > 0) t->clip_revision++;
    uint8_t *frame = NULL;
    if (t->clip_seen) {
        if (!t->clip_revision) t->clip_revision = 1;
        if (!t->clip_frame)
            t->clip_frame = tr_transfer_encode_clipboard(t, t->clip_mime, t->clip_data,
                                                        t->clip_len, &t->clip_frame_len);
        if (t->clip_frame) {
            frame = malloc(t->clip_frame_len);
            if (frame) {
                *size = t->clip_frame_len;
                memcpy(frame, t->clip_frame, *size);
                *revision = t->clip_revision;
            }
        }
    }
    pthread_mutex_unlock(&t->clip_mu);
    return frame;
}

void tr_transfer_clipboard_begin(tr_transfer_t *t) {
    pthread_mutex_lock(&t->clip_mu);
}

void tr_transfer_clipboard_suppress(tr_transfer_t *t) {
    uint8_t *data = NULL;
    size_t len = 0;
    char mime[128];
    if (atomic_load(&t->clip_polling) && !tr_clipboard_has_event_backend())
        (void)snapshot(t, &data, &len, mime);
    pthread_mutex_unlock(&t->clip_mu);
}

static void wake_monitor_cb(void *ctx) {
    tr_transfer_t *t = (tr_transfer_t *)ctx;
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    t->clip_wake++;
    pthread_cond_signal(&t->clip_cv);
    pthread_mutex_unlock(&t->mu);
}

static void detach_monitor_watch(tr_transfer_t *t) {
    if (!t) return;
    tr_clipboard_clear_change_cb(wake_monitor_cb, t);
}

static void *monitor(void *arg) {
    tr_transfer_t *t = arg;
    uint64_t probed = 0;
    bool can_poll = false;
    pthread_mutex_lock(&t->mu);
    while (!t->monitor_stop) {
        uint64_t wake = t->clip_wake;
        tr_clipboard_event_cb cb = t->clip_cb;
        void *ctx = t->clip_ctx;
        pthread_mutex_unlock(&t->mu);
        bool active = cb(ctx, NULL, 0, 0);
        bool event_backend = active && tr_clipboard_has_event_backend();
        if (active && !event_backend && wake != probed) {
            can_poll = tr_clipboard_can_poll();
            probed = wake;
        }
        pthread_mutex_lock(&t->mu);
        if (t->monitor_stop || wake != t->clip_wake) continue;
        bool monitoring = active && (event_backend || can_poll);
        atomic_store(&t->clip_polling, monitoring);
        if (!monitoring) {
            while (!t->monitor_stop && wake == t->clip_wake)
                pthread_cond_wait(&t->clip_cv, &t->mu);
            continue;
        }
        pthread_mutex_unlock(&t->mu);

        size_t len = 0;
        uint64_t revision = 0;
        uint8_t *frame = poll_clipboard(t, &len, &revision);

        pthread_mutex_lock(&t->mu);
        if (t->monitor_stop || wake != t->clip_wake) {
            free(frame);
            continue;
        }
        if (frame) {
            pthread_mutex_unlock(&t->mu);
            (void)cb(ctx, frame, len, revision);
            free(frame);
            pthread_mutex_lock(&t->mu);
            if (t->monitor_stop || wake != t->clip_wake) continue;
        }
        if (event_backend) {
            while (!t->monitor_stop && wake == t->clip_wake)
                pthread_cond_wait(&t->clip_cv, &t->mu);
            continue;
        }
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 500000000;
        if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&t->clip_cv, &t->mu, &deadline);
    }
    pthread_mutex_unlock(&t->mu);
    return NULL;
}

void tr_transfer_monitor_clipboard(tr_transfer_t *t, tr_clipboard_event_cb cb, void *ctx) {
    if (!t) return;
    tr_clipboard_set_change_cb(wake_monitor_cb, t);
    pthread_mutex_lock(&t->mu);
    t->clip_detach = detach_monitor_watch;
    t->clip_wake++;
    atomic_store(&t->clip_polling, false);
    t->clip_cb = cb;
    t->clip_ctx = ctx;
    if (!t->monitor_started && pthread_create(&t->clip_thread, NULL, monitor, t) == 0)
        t->monitor_started = true;
    pthread_cond_signal(&t->clip_cv);
    pthread_mutex_unlock(&t->mu);
}

void tr_transfer_download(tr_transfer_t *t, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char token[65];
    tr_download_t entry = {0};
    if (tailhttp_query_param(req, "token", token, sizeof(token)) && strlen(token) == 64) {
        bool valid = true;
        for (size_t i = 0; i < 64; i++) if (!isdigit((unsigned char)token[i]) &&
            !(token[i] >= 'a' && token[i] <= 'f')) valid = false;
        if (valid) {
            pthread_mutex_lock(&t->mu);
            for (size_t i = 0; i < 64; i++) if (!strcmp(token, t->downloads[i].token)) {
                entry = t->downloads[i]; break;
            }
            pthread_mutex_unlock(&t->mu);
        }
    }
    struct stat st;
    int fd = entry.path[0] ? open_regular(entry.path, &st) : -1;
    if (fd < 0 || st.st_dev != entry.dev || st.st_ino != entry.ino) {
        if (fd >= 0) close(fd);
        tailhttp_send_error(conn, 404, "File is no longer available.", NULL, false);
        return;
    }
    char ascii[256], encoded[766];
    size_t pos = 0;
    size_t n = strlen(entry.name);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)entry.name[i];
        ascii[i] = c >= 32 && c < 127 && c != '"' && c != '\\' ? (char)c : '_';
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            encoded[pos++] = (char)c;
        else { snprintf(encoded + pos, 4, "%%%02X", c); pos += 3; }
    }
    ascii[n] = 0; encoded[pos] = 0;
    char headers[1200], path[64];
    snprintf(headers, sizeof(headers), "X-Frame-Options: DENY\r\nContent-Disposition: attachment; "
             "filename=\"%s\"; filename*=UTF-8''%s\r\n", ascii, encoded);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    (void)tailhttp_send_file(conn, path, "application/octet-stream", headers);
    close(fd);
}
