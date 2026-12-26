#include "tr_settings.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static void ensure_parent_dirs(const char *path) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return;
    *slash = '\0';

    for (char *p = dir + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(dir, 0755);
            *p = '/';
        }
    }
    (void)mkdir(dir, 0700);
}

bool tr_settings_config_dir(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        int n = snprintf(out, cap, "%s/tailremote", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s/.config/tailremote", home);
    return n > 0 && (size_t)n < cap;
}

bool tr_settings_path(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    const char *override = getenv("TAILREMOTE_SETTINGS_PATH");
    if (override && override[0]) {
        int n = snprintf(out, cap, "%s", override);
        return n > 0 && (size_t)n < cap;
    }
    char dir[PATH_MAX];
    if (!tr_settings_config_dir(dir, sizeof(dir))) return false;
    int n = snprintf(out, cap, "%s/settings.json", dir);
    return n > 0 && (size_t)n < cap;
}

int tr_settings_lock_acquire(const char *path) {
    if (!path || !path[0]) return -1;
    ensure_parent_dirs(path);

    char lock_path[PATH_MAX];
    int n = snprintf(lock_path, sizeof(lock_path), "%s.lock", path);
    if (n <= 0 || (size_t)n >= sizeof(lock_path)) return -1;

    int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0600);

    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
    return fd;
}

void tr_settings_lock_release(int lock_fd) {
    if (lock_fd < 0) return;
    (void)flock(lock_fd, LOCK_UN);
    close(lock_fd);
}

bool tr_settings_write_atomic_0600(const char *path, const char *data, size_t len) {
    if (!path || !path[0] || (!data && len > 0)) return false;
    ensure_parent_dirs(path);

    char tmp[PATH_MAX];
    int tn = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return false;

    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        (void)unlink(tmp);
        return false;
    }

    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            (void)unlink(tmp);
            return false;
        }
        written += (size_t)n;
    }

    if (fsync(fd) != 0) {
        close(fd);
        (void)unlink(tmp);
        return false;
    }
    if (close(fd) != 0) {
        (void)unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return false;
    }
    return true;
}

bool tr_settings_is_valid_direct_port(int port, uint16_t host_port) {
    if (port < 1024 || port > 65535) return false;
    if (port == 7443 || port == 17581) return false;
    if (host_port != 0 && port == (int)host_port) return false;
    return true;
}

bool tr_settings_parse_direct_port_jv(const tr_jv_t *v, uint16_t host_port, uint16_t *port_out) {
    if (!v || v->type != TR_JV_NUMBER) return false;
    int64_t p = 0;
    if (v->u.num.is_int) {
        p = v->u.num.i;
    } else {
        double d = v->u.num.d;
        if (!(d >= 1024.0 && d <= 65535.0)) return false;
        int64_t di = (int64_t)d;
        if ((double)di != d) return false;
        p = di;
    }
    if (p < 1024 || p > 65535) return false;
    if (!tr_settings_is_valid_direct_port((int)p, host_port)) return false;
    if (port_out) *port_out = (uint16_t)p;
    return true;
}

static tr_jv_t *read_settings_doc(void) {
    char path[PATH_MAX];
    if (!tr_settings_path(path, sizeof(path))) return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    enum { kMaxBytes = 65536 };
    char *buf = (char *)malloc(kMaxBytes);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, kMaxBytes - 1, fp);
    fclose(fp);
    if (n == 0) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    tr_jv_t *root = tr_json_parse(buf, n);
    free(buf);
    if (!tr_jv_is_obj(root)) {
        tr_json_free(root);
        return NULL;
    }
    return root;
}

static void parse_direct_from_doc(const tr_jv_t *root, tr_direct_settings_t *out) {
    memset(out, 0, sizeof(*out));
    out->enabled = false;
    out->port = TR_DIRECT_DEFAULT_PORT;
    if (!root) return;

    const tr_jv_t *dn = tr_jv_get(root, "directNetwork");
    if (!tr_jv_is_obj(dn)) return;
    out->enabled = tr_jv_bool(tr_jv_get(dn, "enabled"), false);
    uint16_t p = TR_DIRECT_DEFAULT_PORT;
    if (tr_settings_parse_direct_port_jv(tr_jv_get(dn, "port"), 0, &p)) {
        out->port = p;
    }
    const char *tok = tr_jv_str(tr_jv_get(dn, "token"), NULL);
    if (tok && tok[0]) {
        snprintf(out->token, sizeof(out->token), "%s", tok);
    }
}

static bool parse_share_tab_from_doc(const tr_jv_t *root) {
    if (!root) return false;
    const char *tab = tr_jv_str(tr_jv_get(root, "shareTab"), NULL);
    return (tab && strcmp(tab, "direct") == 0);
}

static bool write_settings_state_locked(const char *path,
                                        const tr_direct_settings_t *dn,
                                        bool share_tab_direct) {
    tr_jb_t jb;
    tr_jb_init(&jb, 256);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_obj_begin(&jb, "directNetwork");
    tr_jb_kv_bool(&jb, "enabled", dn->enabled);
    tr_jb_kv_uint(&jb, "port", dn->port ? dn->port : TR_DIRECT_DEFAULT_PORT);
    tr_jb_kv_str(&jb, "token", dn->token);
    tr_jb_obj_end(&jb);
    tr_jb_kv_str(&jb, "shareTab", share_tab_direct ? "direct" : "tailscale");
    tr_jb_obj_end(&jb);

    size_t len = 0;
    char *json = tr_jb_take(&jb, &len);
    if (!json) return false;
    bool ok = tr_settings_write_atomic_0600(path, json, len);
    free(json);
    return ok;
}

void tr_settings_load_direct(tr_direct_settings_t *out) {
    if (!out) return;
    tr_jv_t *root = read_settings_doc();
    parse_direct_from_doc(root, out);
    tr_json_free(root);
}

bool tr_settings_save_direct(const tr_direct_settings_t *cfg) {
    if (!cfg) return false;
    char path[PATH_MAX];
    if (!tr_settings_path(path, sizeof(path))) return false;
    int lock_fd = tr_settings_lock_acquire(path);
    if (lock_fd < 0) return false;
    tr_jv_t *root = read_settings_doc();
    bool share_tab_direct = parse_share_tab_from_doc(root);
    tr_json_free(root);
    bool ok = write_settings_state_locked(path, cfg, share_tab_direct);
    tr_settings_lock_release(lock_fd);
    return ok;
}

bool tr_settings_load_share_tab_is_direct(void) {
    tr_jv_t *root = read_settings_doc();
    bool is_direct = parse_share_tab_from_doc(root);
    tr_json_free(root);
    return is_direct;
}

bool tr_settings_save_share_tab_is_direct(bool is_direct) {
    char path[PATH_MAX];
    if (!tr_settings_path(path, sizeof(path))) return false;
    int lock_fd = tr_settings_lock_acquire(path);
    if (lock_fd < 0) return false;
    tr_jv_t *root = read_settings_doc();
    tr_direct_settings_t dn;
    parse_direct_from_doc(root, &dn);
    tr_json_free(root);
    bool ok = write_settings_state_locked(path, &dn, is_direct);
    tr_settings_lock_release(lock_fd);
    return ok;
}
