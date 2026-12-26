#include "tr_host_internal.h"
#include "tr_settings.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TR_SESSION_CONNECT_TIMEOUT_MS 30000ULL
#define TR_SESSION_REAP_DISCONN_MS    5000ULL
#define TR_IDLE_VDISP_CLEANUP_MS      3000ULL

static const char *detect_device_type(void) {
    DIR *dir = opendir("/sys/class/power_supply");
    if (!dir) return "desktop";
    const char *result = "desktop";
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strncmp(ent->d_name, "BAT", 3) == 0) {
            result = "laptop";
            break;
        }
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type", ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(path)) continue;
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[32] = {0};
        bool is_battery = fgets(buf, sizeof(buf), f) && strncmp(buf, "Battery", 7) == 0;
        fclose(f);
        if (!is_battery) continue;
        n = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/scope", ent->d_name);
        if (n > 0 && (size_t)n < sizeof(path)) {
            FILE *sf = fopen(path, "r");
            if (sf) {
                char scope[32] = {0};
                bool is_device = fgets(scope, sizeof(scope), sf) && strncmp(scope, "Device", 6) == 0;
                fclose(sf);
                if (is_device) continue;
            }
        }
        result = "laptop";
        break;
    }
    closedir(dir);
    return result;
}

uint64_t tr_host_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

void tr_host_generate_random_hex(char *out, size_t nbytes) {
    uint8_t raw[32];
    if (nbytes > sizeof(raw)) nbytes = sizeof(raw);
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < nbytes) {
            ssize_t r = read(fd, raw + got, nbytes - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    if (got < nbytes) {
        uint64_t s = tr_host_now_ms() ^ ((uint64_t)getpid() << 16);
        for (size_t i = got; i < nbytes; ++i) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            raw[i] = (uint8_t)(s >> 32);
        }
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        out[i * 2]     = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0xF];
    }
    out[nbytes * 2] = '\0';
}

void tr_host_refresh_idle_inhibit_locked(tr_host_t *host) {
    if (!host) return;
    bool any_connected = false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] && atomic_load(&host->sessions[i]->connected)) {
            any_connected = true;
            break;
        }
    }
    if (host->input) {
        tr_input_set_idle_inhibit(host->input, any_connected);
    }
    tr_sleep_inhibit_set(&host->sleep_inhibit, any_connected);
}

bool tr_host_detach_session_locked(tr_host_t *host, tr_session_t *s) {
    if (!host || !s) return false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] == s) {
            host->sessions[i] = NULL;
            atomic_store(&s->tearing_down, true);
            atomic_store(&s->connected, false);
            return true;
        }
    }
    return false;
}

void tr_host_wake_reaper(tr_host_t *host) {
    if (!host) return;
    pthread_mutex_lock(&host->reaper_mu);
    pthread_cond_signal(&host->reaper_cv);
    pthread_mutex_unlock(&host->reaper_mu);
}

bool tr_host_update_idle_state_locked(tr_host_t *host) {
    if (!host) return false;
    bool any_active = (host->pending_offers > 0);
    for (int i = 0; !any_active && i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            any_active = true;
        }
    }
    if (any_active) {
        host->idle_since_ms = 0;
        return false;
    }
    if (host->dynamic_headless && host->headless_name[0] != '\0') {
        uint64_t now = tr_host_now_ms();
        if (host->vdisp_lease_until_ms > now) {
            host->idle_since_ms = 0;
            return true;
        }
        if (host->idle_since_ms == 0) {
            host->idle_since_ms = now;
            return true;
        }
    } else {
        host->idle_since_ms = 0;
        host->vdisp_lease_until_ms = 0;
    }
    return false;
}

void tr_host_reap_stale_sessions(tr_host_t *host) {
    if (!host) return;
    uint64_t now = tr_host_now_ms();
    tr_session_t *dead[TR_MAX_SESSIONS];
    int dead_count = 0;
    bool need_wake = false;

    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (!s || atomic_load(&s->connected)) continue;
        uint64_t disc = atomic_load(&s->disconnected_ms);
        bool expired = false;
        if (disc > 0) {
            expired = (now >= disc && (now - disc) >= TR_SESSION_REAP_DISCONN_MS);
        } else {
            expired = (now >= s->created_ms && (now - s->created_ms) >= TR_SESSION_CONNECT_TIMEOUT_MS);
        }
        if (expired) {
            host->sessions[i] = NULL;
            atomic_store(&s->tearing_down, true);
            atomic_store(&s->connected, false);
            dead[dead_count++] = s;
        }
    }
    if (dead_count > 0) {
        tr_host_refresh_idle_inhibit_locked(host);
        need_wake = tr_host_update_idle_state_locked(host);
    }
    pthread_mutex_unlock(&host->mu);

    for (int i = 0; i < dead_count; ++i) {
        tr_host_teardown_session_resources(dead[i]);
    }
    if (need_wake) {
        tr_host_wake_reaper(host);
    }
}

static bool refresh_tailscale_state(tr_host_t *host, bool force_query) {
    if (!host || host->cfg.direct_mode) return false;

    pthread_mutex_lock(&host->mu);
    bool stopping = host->stopping;
    bool serve_started = host->serve_started;
    bool no_serve = host->cfg.no_serve;
    uint16_t bound_port = host->http ? tailhttp_port(host->http) : host->cfg.port;
    uint16_t https_port = host->cfg.https_port;
    bool was_ready = host->ts.running && host->ts.url[0] != '\0' &&
                     (no_serve || serve_started) && host->ts.error[0] == '\0';
    pthread_mutex_unlock(&host->mu);

    if (stopping) return false;
    if (was_ready && !force_query) return false;

    tr_ts_status_t fresh;
    tr_tailscale_query(&fresh, https_port);
    if (fresh.running && fresh.url[0] == '\0' && fresh.error[0] == '\0') {
        snprintf(fresh.error, sizeof(fresh.error), "Tailscale MagicDNS URL unavailable");
    }

    pthread_mutex_lock(&host->mu);
    stopping = host->stopping;
    serve_started = host->serve_started;
    pthread_mutex_unlock(&host->mu);
    if (stopping) return false;

    if (fresh.running && fresh.url[0] != '\0') {
        if (!no_serve && !serve_started) {
            char serr[256] = {0};
            int serve_rc = tr_tailscale_serve_start(bound_port, https_port, serr, sizeof(serr));

            pthread_mutex_lock(&host->mu);
            if (host->stopping) {
                pthread_mutex_unlock(&host->mu);
                if (serve_rc == 0) {
                    tr_tailscale_serve_stop(https_port);
                }
                return false;
            }
            host->ts = fresh;
            if (fresh.hostname[0]) {
                snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
            }
            if (serve_rc == 0) {
                host->serve_started = true;
                host->serve_owned = true;
                snprintf(host->url, sizeof(host->url), "%s", fresh.url);
                pthread_mutex_unlock(&host->mu);
                if (!was_ready) {
                    char note[384];
                    snprintf(note, sizeof(note), "Listening at %s", fresh.url);
                    tr_omarchy_notify("TailRemote ready", note);
                }
                return false;
            }
            snprintf(host->ts.error, sizeof(host->ts.error), "%s",
                     serr[0] ? serr : "tailscale serve failed");
            host->serve_started = false;
            snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
            pthread_mutex_unlock(&host->mu);
            return true;
        }

        pthread_mutex_lock(&host->mu);
        if (!host->stopping) {
            host->ts = fresh;
            snprintf(host->url, sizeof(host->url), "%s", fresh.url);
            if (fresh.hostname[0]) {
                snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
            }
        }
        pthread_mutex_unlock(&host->mu);
        return false;
    }

    pthread_mutex_lock(&host->mu);
    if (!host->stopping) {
        host->ts = fresh;
        host->serve_started = false;
        snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
        if (fresh.hostname[0]) {
            snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
        }
    }
    pthread_mutex_unlock(&host->mu);
    return true;
}

static void cleanup_idle_virtual_display(tr_host_t *host) {
    if (!host) return;
    char vdisp[64] = {0};
    uint64_t now = tr_host_now_ms();

    pthread_mutex_lock(&host->vdisp_mu);
    pthread_mutex_lock(&host->mu);
    bool any_active = (host->pending_offers > 0);
    for (int i = 0; !any_active && i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            any_active = true;
        }
    }
    if (any_active) {
        host->idle_since_ms = 0;
    } else if (host->dynamic_headless && host->headless_name[0] != '\0') {
        if (host->vdisp_lease_until_ms > now) {
            host->idle_since_ms = 0;
        } else if (host->idle_since_ms == 0) {
            host->idle_since_ms = now;
        } else if (now >= host->idle_since_ms &&
                   (now - host->idle_since_ms) >= TR_IDLE_VDISP_CLEANUP_MS) {
            snprintf(vdisp, sizeof(vdisp), "%s", host->headless_name);
            host->headless_name[0] = '\0';
            host->dynamic_headless = false;
            host->idle_since_ms = 0;
            host->vdisp_lease_until_ms = 0;
        }
    } else {
        host->idle_since_ms = 0;
        host->vdisp_lease_until_ms = 0;
    }
    pthread_mutex_unlock(&host->mu);

    if (vdisp[0]) {
        tr_capture_remove_headless(vdisp);
    }
    pthread_mutex_unlock(&host->vdisp_mu);
}

static void *reaper_thread_main(void *arg) {
    tr_host_t *host = (tr_host_t *)arg;
    uint64_t last_ts_check_ms = tr_host_now_ms();
    bool ts_needs_recovery = false;

    pthread_mutex_lock(&host->mu);
    if (!host->cfg.direct_mode) {
        ts_needs_recovery = !host->ts.running || !host->ts.url[0] ||
                            (!host->cfg.no_serve && !host->serve_started) ||
                            host->ts.error[0] != '\0';
    }
    pthread_mutex_unlock(&host->mu);

    pthread_mutex_lock(&host->reaper_mu);
    while (!host->reaper_stop) {
        pthread_mutex_unlock(&host->reaper_mu);
        pthread_mutex_lock(&host->mu);
        bool idle_pending = host->dynamic_headless && host->headless_name[0] != '\0' &&
                            (host->idle_since_ms > 0 || host->vdisp_lease_until_ms > 0);
        pthread_mutex_unlock(&host->mu);
        pthread_mutex_lock(&host->reaper_mu);
        if (host->reaper_stop) break;

        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += idle_pending ? 1 : (ts_needs_recovery ? 4 : 5);
        pthread_cond_timedwait(&host->reaper_cv, &host->reaper_mu, &ts);
        if (host->reaper_stop) break;
        pthread_mutex_unlock(&host->reaper_mu);

        tr_host_reap_stale_sessions(host);
        cleanup_idle_virtual_display(host);
        uint64_t now = tr_host_now_ms();
        bool periodic_check = (now >= last_ts_check_ms && (now - last_ts_check_ms) >= 30000ULL);
        if (ts_needs_recovery || periodic_check) {
            last_ts_check_ms = now;
            ts_needs_recovery = refresh_tailscale_state(host, periodic_check);
        }

        pthread_mutex_lock(&host->reaper_mu);
    }
    pthread_mutex_unlock(&host->reaper_mu);
    return NULL;
}

tr_host_t *tr_host_create(const tr_host_config_t *cfg) {
    if (!cfg) return NULL;
    tr_host_t *host = (tr_host_t *)calloc(1, sizeof(*host));
    if (!host) return NULL;

    host->cfg = *cfg;
    if (host->cfg.https_port == 0) host->cfg.https_port = TR_TS_DEFAULT_HTTPS_PORT;
    if (host->cfg.port == 0) host->cfg.port = 7442;

    if (cfg->web_dir && cfg->web_dir[0]) {
        snprintf(host->web_dir, sizeof(host->web_dir), "%s", cfg->web_dir);
    } else {
        snprintf(host->web_dir, sizeof(host->web_dir), "web");
    }

    if (gethostname(host->hostname, sizeof(host->hostname) - 1) != 0 || !host->hostname[0]) {
        snprintf(host->hostname, sizeof(host->hostname), "linux-host");
    }
    host->device_type = detect_device_type();

    host->direct_port = TR_DIRECT_DEFAULT_PORT;
    if (!cfg->direct_mode) {
        tr_direct_settings_t ds;
        tr_settings_load_direct(&ds);
        host->direct_want_enabled = ds.enabled;
        if (tr_settings_is_valid_direct_port((int)ds.port, cfg->port)) {
            host->direct_port = ds.port;
        }
        if (ds.token[0]) {
            snprintf(host->direct_token, sizeof(host->direct_token), "%s", ds.token);
        }
    }
    if (cfg->direct_token && cfg->direct_token[0]) {
        snprintf(host->direct_token, sizeof(host->direct_token), "%s", cfg->direct_token);
    } else if (!host->direct_token[0]) {
        tr_host_generate_random_hex(host->direct_token, 16);
    }

    pthread_mutex_init(&host->mu, NULL);
    pthread_mutex_init(&host->direct_ctrl_mu, NULL);
    pthread_mutex_init(&host->vdisp_mu, NULL);
    pthread_mutex_init(&host->reaper_mu, NULL);
    pthread_condattr_t cv_attr;
    pthread_condattr_init(&cv_attr);
    pthread_condattr_setclock(&cv_attr, CLOCK_MONOTONIC);
    pthread_cond_init(&host->reaper_cv, &cv_attr);
    pthread_condattr_destroy(&cv_attr);
    tr_sleep_inhibit_init(&host->sleep_inhibit);
    host->transfer = tr_transfer_create();
    host->input = tr_input_create();
    tr_omarchy_read_theme(&host->omarchy);
    return host;
}

int tr_host_start(tr_host_t *host) {
    if (!host) return -1;

    pthread_mutex_lock(&host->mu);
    host->stopping = false;
    pthread_mutex_unlock(&host->mu);

    if (host->cfg.headless) {
        tr_display_t d[4];
        if (tr_capture_list_displays(d, 4) <= 0) {
            tr_capture_ensure_headless(1920, 1080, 60, 1.0f,
                                       host->headless_name, sizeof(host->headless_name));
        }
    }

    tr_tailscale_query(&host->ts, host->cfg.https_port);
    if (host->ts.hostname[0]) {
        snprintf(host->hostname, sizeof(host->hostname), "%s", host->ts.hostname);
    }

    if (tr_host_start_http(host) != 0) return -1;

    uint16_t bound_port = tailhttp_port(host->http);
    if (host->cfg.direct_mode) {
        char ips[4][64];
        size_t n = tr_tailscale_local_ipv4s(ips, 4);
        snprintf(host->url, sizeof(host->url), "http://%s:%u/?token=%s",
                 n > 0 ? ips[0] : "127.0.0.1", (unsigned)bound_port, host->direct_token);
    } else if (host->ts.running && host->ts.url[0] && !host->cfg.no_serve) {
        char serr[256] = {0};
        if (tr_tailscale_serve_start(bound_port, host->cfg.https_port, serr, sizeof(serr)) == 0) {
            host->serve_started = true;
            host->serve_owned = true;
            snprintf(host->url, sizeof(host->url), "%s", host->ts.url);
        } else {
            snprintf(host->ts.error, sizeof(host->ts.error), "%s", serr);
            snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
        }
    } else if (host->ts.running && host->ts.url[0]) {
        snprintf(host->url, sizeof(host->url), "%s", host->ts.url);
    } else {
        if (host->ts.running && !host->ts.url[0] && !host->ts.error[0]) {
            snprintf(host->ts.error, sizeof(host->ts.error), "Tailscale MagicDNS URL unavailable");
        }
        snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
    }

    if (!host->cfg.direct_mode && host->direct_want_enabled) {
        uint16_t dp = host->direct_port ? host->direct_port : TR_DIRECT_DEFAULT_PORT;
        tailhttp_server_t *srv = tr_host_start_direct_listener(host, dp);
        pthread_mutex_lock(&host->mu);
        if (srv) {
            host->direct_http = srv;
            host->direct_port = tailhttp_port(srv);
            host->direct_error[0] = '\0';
        } else {
            snprintf(host->direct_error, sizeof(host->direct_error),
                     "Failed to bind Direct Network port %u.", (unsigned)dp);
        }
        pthread_mutex_unlock(&host->mu);
    }

    host->reaper_stop = false;
    if (pthread_create(&host->reaper_thread, NULL, reaper_thread_main, host) == 0) {
        host->reaper_started = true;
    }

    char note[384];
    snprintf(note, sizeof(note), "Listening at %s", host->url);
    tr_omarchy_notify("TailRemote ready", note);
    return 0;
}

void tr_host_stop(tr_host_t *host) {
    if (!host) return;
    pthread_mutex_lock(&host->mu);
    host->stopping = true;
    pthread_mutex_unlock(&host->mu);
    if (host->reaper_started) {
        pthread_mutex_lock(&host->reaper_mu);
        host->reaper_stop = true;
        pthread_cond_broadcast(&host->reaper_cv);
        pthread_mutex_unlock(&host->reaper_mu);
        pthread_join(host->reaper_thread, NULL);
        host->reaper_started = false;
    }
    /* Stop main control server before direct_http */
    if (host->http) {
        tailhttp_stop(host->http);
        tailhttp_destroy(host->http);
        host->http = NULL;
    }
    if (host->direct_http) {
        tailhttp_stop(host->direct_http);
        tailhttp_destroy(host->direct_http);
        host->direct_http = NULL;
        host->direct_port = 0;
    }
    if (host->serve_owned || host->serve_started) {
        tr_tailscale_serve_stop(host->cfg.https_port);
        host->serve_started = false;
        host->serve_owned = false;
    }
    tr_session_t *to_close[TR_MAX_SESSIONS];
    int close_count = 0;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            tr_session_t *s = host->sessions[i];
            tr_host_detach_session_locked(host, s);
            to_close[close_count++] = s;
        }
    }
    tr_host_refresh_idle_inhibit_locked(host);
    pthread_mutex_unlock(&host->mu);

    for (int i = 0; i < close_count; ++i) {
        tr_host_teardown_session_resources(to_close[i]);
    }

    if (host->headless_name[0]) {
        tr_capture_remove_headless(host->headless_name);
        host->headless_name[0] = '\0';
    }
}

void tr_host_destroy(tr_host_t *host) {
    if (!host) return;
    tr_host_stop(host);
    if (host->input) tr_input_destroy(host->input);
    if (host->transfer) tr_transfer_destroy(host->transfer);
    pthread_cond_destroy(&host->reaper_cv);
    pthread_mutex_destroy(&host->reaper_mu);
    pthread_mutex_destroy(&host->vdisp_mu);
    pthread_mutex_destroy(&host->direct_ctrl_mu);
    pthread_mutex_destroy(&host->mu);
    free(host);
}

uint16_t tr_host_http_port(const tr_host_t *host) {
    return (host && host->http) ? tailhttp_port(host->http) : 0;
}

const char *tr_host_url(const tr_host_t *host) {
    return host ? host->url : "";
}

const char *tr_host_direct_token(const tr_host_t *host) {
    return host ? host->direct_token : "";
}
