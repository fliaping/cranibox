#include "tr_wol_internal.h"

#include <ctype.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int64_t wol_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

enum {
    WOL_CURL_GLOBAL_DEFAULT       = 3,
    WOL_CURLOPT_POST              = 47,
    WOL_CURLOPT_FOLLOWLOCATION    = 52,
    WOL_CURLOPT_POSTFIELDSIZE     = 60,
    WOL_CURLOPT_NOSIGNAL          = 99,
    WOL_CURLOPT_TIMEOUT_MS        = 155,
    WOL_CURLOPT_CONNECTTIMEOUT_MS = 156,
    WOL_CURLOPT_WRITEDATA         = 10001,
    WOL_CURLOPT_URL               = 10002,
    WOL_CURLOPT_PROXY             = 10004,
    WOL_CURLOPT_POSTFIELDS        = 10015,
    WOL_CURLOPT_HTTPHEADER        = 10023,
    WOL_CURLOPT_PRIVATE           = 10103,
    WOL_CURLOPT_WRITEFUNCTION     = 20011,
    WOL_CURLINFO_PRIVATE          = 1048597,
    WOL_CURLINFO_RESPONSE_CODE    = 2097154,
    WOL_CURLMOPT_MAX_TOTAL_CONNS  = 13,
    WOL_CURLMSG_DONE              = 1,
};

typedef struct {
    int msg;
    void *easy_handle;
    union {
        void *whatever;
        int result;
    } data;
} wol_curl_msg_t;

typedef struct {
    void *handle;
    int (*global_init)(long);
    void *(*easy_init)(void);
    int (*easy_setopt)(void *, int, ...);
    int (*easy_perform)(void *);
    int (*easy_getinfo)(void *, int, ...);
    void (*easy_cleanup)(void *);
    void *(*slist_append)(void *, const char *);
    void (*slist_free_all)(void *);
    void *(*multi_init)(void);
    int (*multi_add_handle)(void *, void *);
    int (*multi_remove_handle)(void *, void *);
    int (*multi_perform)(void *, int *);
    int (*multi_poll)(void *, void *, unsigned int, int, int *);
    wol_curl_msg_t *(*multi_info_read)(void *, int *);
    int (*multi_cleanup)(void *);
    int (*multi_setopt)(void *, int, ...);
} wol_curl_t;

static bool wol_curl_sym(void *h, void *dst, const char *name) {
    void *sym = dlsym(h, name);
    if (!sym) return false;
    memcpy(dst, &sym, sizeof(sym));
    return true;
}

static bool wol_curl_load(wol_curl_t *c) {
    memset(c, 0, sizeof(*c));
    c->handle = dlopen("libcurl.so.4", RTLD_LAZY | RTLD_LOCAL);
    if (!c->handle) c->handle = dlopen("libcurl.so", RTLD_LAZY | RTLD_LOCAL);
    if (!c->handle) return false;
    bool ok = wol_curl_sym(c->handle, &c->global_init, "curl_global_init") &&
              wol_curl_sym(c->handle, &c->easy_init, "curl_easy_init") &&
              wol_curl_sym(c->handle, &c->easy_setopt, "curl_easy_setopt") &&
              wol_curl_sym(c->handle, &c->easy_perform, "curl_easy_perform") &&
              wol_curl_sym(c->handle, &c->easy_getinfo, "curl_easy_getinfo") &&
              wol_curl_sym(c->handle, &c->easy_cleanup, "curl_easy_cleanup") &&
              wol_curl_sym(c->handle, &c->slist_append, "curl_slist_append") &&
              wol_curl_sym(c->handle, &c->slist_free_all, "curl_slist_free_all") &&
              wol_curl_sym(c->handle, &c->multi_init, "curl_multi_init") &&
              wol_curl_sym(c->handle, &c->multi_add_handle, "curl_multi_add_handle") &&
              wol_curl_sym(c->handle, &c->multi_remove_handle, "curl_multi_remove_handle") &&
              wol_curl_sym(c->handle, &c->multi_perform, "curl_multi_perform") &&
              wol_curl_sym(c->handle, &c->multi_poll, "curl_multi_poll") &&
              wol_curl_sym(c->handle, &c->multi_info_read, "curl_multi_info_read") &&
              wol_curl_sym(c->handle, &c->multi_cleanup, "curl_multi_cleanup") &&
              wol_curl_sym(c->handle, &c->multi_setopt, "curl_multi_setopt");
    if (!ok) {
        dlclose(c->handle);
        memset(c, 0, sizeof(*c));
        return false;
    }
    (void)c->global_init(WOL_CURL_GLOBAL_DEFAULT);
    return true;
}

static void wol_curl_unload(wol_curl_t *c) {
    if (c && c->handle) {
        dlclose(c->handle);
        memset(c, 0, sizeof(*c));
    }
}

typedef struct {
    char buf[8192];
    size_t len;
} wol_http_buf_t;

static size_t wol_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    wol_http_buf_t *b = (wol_http_buf_t *)userdata;
    size_t total = size * nmemb;
    if (!b || total == 0) return total;
    size_t avail = sizeof(b->buf) - 1 - b->len;
    size_t copy = total < avail ? total : avail;
    if (copy > 0) {
        memcpy(b->buf + b->len, ptr, copy);
        b->len += copy;
        b->buf[b->len] = '\0';
    }
    return total;
}

static bool is_valid_relay_host(const char *dns) {
    if (!dns || !dns[0]) return false;
    for (const char *p = dns; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '.' || c == '-')) return false;
    }
    return true;
}

int tr_wol_relay_https_timeout(const char *peer_dns, const char *mac, const char *broadcast,
                               int timeout_ms,
                               char *via_out, size_t via_cap,
                               char *err_buf, size_t err_cap) {
    if (via_out && via_cap > 0) via_out[0] = '\0';
    if (!is_valid_relay_host(peer_dns)) {
        wol_set_error(err_buf, err_cap, NULL, 502, "Invalid relay host name.");
        return -1;
    }
    if (timeout_ms <= 0) {
        wol_set_error(err_buf, err_cap, NULL, 502, "Wake-on-LAN relay timed out.");
        return -1;
    }
    long total_ms = timeout_ms > 5000 ? 5000L : (long)timeout_ms;
    long conn_ms = total_ms < 2000L ? total_ms : 2000L;

    wol_curl_t curl;
    if (!wol_curl_load(&curl)) {
        wol_set_error(err_buf, err_cap, NULL, 502, "libcurl is not available for WoL relay.");
        return -1;
    }

    void *easy = curl.easy_init();
    if (!easy) {
        wol_curl_unload(&curl);
        wol_set_error(err_buf, err_cap, NULL, 502, "Could not initialize HTTP client for WoL relay.");
        return -1;
    }

    tr_jb_t jb;
    tr_jb_init(&jb, 128);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "mac", mac);
    if (broadcast && broadcast[0]) {
        tr_jb_kv_str(&jb, "broadcast", broadcast);
    }
    tr_jb_obj_end(&jb);
    size_t blen = 0;
    char *body = tr_jb_take(&jb, &blen);

    char url[340];
    char origin_hdr[340];
    snprintf(url, sizeof(url), "https://%s:7443/api/wake", peer_dns);
    snprintf(origin_hdr, sizeof(origin_hdr), "Origin: https://%s:7443", peer_dns);

    void *hdrs = NULL;
    hdrs = curl.slist_append(hdrs, origin_hdr);
    hdrs = curl.slist_append(hdrs, "Content-Type: application/json");

    wol_http_buf_t resp;
    memset(&resp, 0, sizeof(resp));

    (void)curl.easy_setopt(easy, WOL_CURLOPT_URL, url);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_POST, 1L);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_POSTFIELDS, body ? body : "{}");
    (void)curl.easy_setopt(easy, WOL_CURLOPT_POSTFIELDSIZE, (long)blen);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_HTTPHEADER, hdrs);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_FOLLOWLOCATION, 0L);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_NOSIGNAL, 1L);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_PROXY, "");
    (void)curl.easy_setopt(easy, WOL_CURLOPT_CONNECTTIMEOUT_MS, conn_ms);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_TIMEOUT_MS, total_ms);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_WRITEFUNCTION, wol_write_cb);
    (void)curl.easy_setopt(easy, WOL_CURLOPT_WRITEDATA, &resp);

    int rc = curl.easy_perform(easy);
    long code = 0;
    (void)curl.easy_getinfo(easy, WOL_CURLINFO_RESPONSE_CODE, &code);

    curl.slist_free_all(hdrs);
    curl.easy_cleanup(easy);
    wol_curl_unload(&curl);
    free(body);

    if (rc != 0) {
        wol_set_error(err_buf, err_cap, NULL, 502, "Relay peer did not respond.");
        return -1;
    }

    tr_jv_t *parsed = tr_json_parse(resp.buf, resp.len);
    if (code != 200) {
        const char *e = tr_jv_is_obj(parsed) ? tr_jv_str(tr_jv_get(parsed, "error"), NULL) : NULL;
        if (e && e[0]) {
            wol_set_error(err_buf, err_cap, NULL, 502, e);
        } else {
            char msg[96];
            snprintf(msg, sizeof(msg), "Relay peer returned HTTP %ld.", code);
            wol_set_error(err_buf, err_cap, NULL, 502, msg);
        }
        tr_json_free(parsed);
        return -1;
    }

    const char *via = tr_jv_is_obj(parsed) ? tr_jv_str(tr_jv_get(parsed, "via"), NULL) : NULL;
    if (via_out && via_cap > 0) {
        snprintf(via_out, via_cap, "%s", (via && via[0]) ? via : peer_dns);
    }
    tr_json_free(parsed);
    return 0;
}

int tr_wol_relay_https(const char *peer_dns, const char *mac, const char *broadcast,
                       char *via_out, size_t via_cap,
                       char *err_buf, size_t err_cap) {
    return tr_wol_relay_https_timeout(peer_dns, mac, broadcast, 5000,
                                      via_out, via_cap, err_buf, err_cap);
}

typedef struct {
    char id[128];
    char name[128];
    char dns[256];
    char url[340];
    wol_http_buf_t resp;
    long code;
    bool ok;
    void *easy;
} wol_probe_job_t;

size_t tr_wol_probe_online_peers_deadline(const char *const *peer_ids,
                                          const char *const *peer_names,
                                          const char *const *peer_dns,
                                          size_t peer_count,
                                          int64_t deadline_ms,
                                          tr_wol_online_peer_t *out, size_t cap) {
    if (!out || cap == 0 || !peer_dns || peer_count == 0) return 0;
    if (deadline_ms > 0 && wol_now_ms() >= deadline_ms) return 0;

    wol_curl_t curl;
    if (!wol_curl_load(&curl)) return 0;
    void *multi = curl.multi_init();
    if (!multi) {
        wol_curl_unload(&curl);
        return 0;
    }

    wol_probe_job_t jobs[TR_WOL_MAX_CACHED_PEERS];
    size_t job_count = 0;
    for (size_t i = 0; i < peer_count && job_count < TR_WOL_MAX_CACHED_PEERS; ++i) {
        if (!is_valid_relay_host(peer_dns[i])) continue;
        wol_probe_job_t *j = &jobs[job_count++];
        memset(j, 0, sizeof(*j));
        snprintf(j->id, sizeof(j->id), "%s", (peer_ids && peer_ids[i]) ? peer_ids[i] : "");
        snprintf(j->name, sizeof(j->name), "%s", (peer_names && peer_names[i]) ? peer_names[i] : "");
        snprintf(j->dns, sizeof(j->dns), "%s", peer_dns[i]);
        snprintf(j->url, sizeof(j->url), "https://%s:7443/api/device", peer_dns[i]);
    }

    enum { kMaxConc = 16 };
    (void)curl.multi_setopt(multi, WOL_CURLMOPT_MAX_TOTAL_CONNS, (long)kMaxConc);
    size_t next = 0, in_flight = 0;
    while (next < job_count || in_flight > 0) {
        int64_t rem = (deadline_ms > 0) ? (deadline_ms - wol_now_ms()) : 2200;
        if (deadline_ms > 0 && rem <= 0) break;

        while (next < job_count && in_flight < kMaxConc) {
            int64_t hrem = (deadline_ms > 0) ? (deadline_ms - wol_now_ms()) : 2200;
            if (deadline_ms > 0 && hrem <= 0) break;
            long to_ms = (hrem < 2200) ? (long)hrem : 2200L;
            long cto_ms = (to_ms < 1500L) ? to_ms : 1500L;
            wol_probe_job_t *j = &jobs[next++];
            void *easy = curl.easy_init();
            if (!easy) continue;
            j->easy = easy;
            (void)curl.easy_setopt(easy, WOL_CURLOPT_URL, j->url);
            (void)curl.easy_setopt(easy, WOL_CURLOPT_WRITEFUNCTION, wol_write_cb);
            (void)curl.easy_setopt(easy, WOL_CURLOPT_WRITEDATA, &j->resp);
            (void)curl.easy_setopt(easy, WOL_CURLOPT_PRIVATE, j);
            (void)curl.easy_setopt(easy, WOL_CURLOPT_FOLLOWLOCATION, 0L);
            (void)curl.easy_setopt(easy, WOL_CURLOPT_NOSIGNAL, 1L);
            (void)curl.easy_setopt(easy, WOL_CURLOPT_PROXY, "");
            (void)curl.easy_setopt(easy, WOL_CURLOPT_CONNECTTIMEOUT_MS, cto_ms);
            (void)curl.easy_setopt(easy, WOL_CURLOPT_TIMEOUT_MS, to_ms);
            if (curl.multi_add_handle(multi, easy) == 0) {
                in_flight++;
            } else {
                curl.easy_cleanup(easy);
                j->easy = NULL;
            }
        }
        if (in_flight == 0) break;

        int running = 0;
        (void)curl.multi_perform(multi, &running);
        int msgs = 0;
        wol_curl_msg_t *m = NULL;
        while ((m = curl.multi_info_read(multi, &msgs)) != NULL) {
            if (m->msg != WOL_CURLMSG_DONE) continue;
            wol_probe_job_t *j = NULL;
            (void)curl.easy_getinfo(m->easy_handle, WOL_CURLINFO_PRIVATE, &j);
            if (j) {
                j->ok = (m->data.result == 0);
                (void)curl.easy_getinfo(m->easy_handle, WOL_CURLINFO_RESPONSE_CODE, &j->code);
                (void)curl.multi_remove_handle(multi, j->easy);
                curl.easy_cleanup(j->easy);
                j->easy = NULL;
                if (in_flight > 0) in_flight--;
            }
        }
        if (in_flight > 0) {
            int poll_ms = 50;
            if (deadline_ms > 0) {
                int64_t prem = deadline_ms - wol_now_ms();
                if (prem <= 0) break;
                if (prem < poll_ms) poll_ms = (int)prem;
            }
            (void)curl.multi_poll(multi, NULL, 0, poll_ms, NULL);
        }
    }

    for (size_t i = 0; i < job_count; ++i) {
        if (jobs[i].easy) {
            (void)curl.multi_remove_handle(multi, jobs[i].easy);
            curl.easy_cleanup(jobs[i].easy);
            jobs[i].easy = NULL;
        }
    }

    (void)curl.multi_cleanup(multi);
    wol_curl_unload(&curl);

    tr_wol_cached_peer_t pending_updates[TR_WOL_MAX_CACHED_PEERS];
    size_t pending_n = 0;
    int64_t now_sec = (int64_t)time(NULL);

    size_t out_n = 0;
    for (size_t i = 0; i < job_count && out_n < cap; ++i) {
        wol_probe_job_t *j = &jobs[i];
        if (!j->ok || j->code != 200 || j->resp.len == 0) continue;
        tr_jv_t *root = tr_json_parse(j->resp.buf, j->resp.len);
        if (!tr_jv_is_obj(root)) {
            tr_json_free(root);
            continue;
        }
        const char *svc = tr_jv_str(tr_jv_get(root, "service"), "");
        if (strcmp(svc, "tailremote") != 0) {
            tr_json_free(root);
            continue;
        }
        const char *name = tr_jv_str(tr_jv_get(root, "name"), "");
        char dev_type_buf[32];
        snprintf(dev_type_buf, sizeof(dev_type_buf), "%s",
                 tr_jv_str(tr_jv_get(root, "deviceType"), "desktop"));

        tr_wol_online_peer_t *op = &out[out_n];
        memset(op, 0, sizeof(*op));
        snprintf(op->id, sizeof(op->id), "%s", j->id);
        snprintf(op->name, sizeof(op->name), "%s",
                 name[0] ? name : (j->name[0] ? j->name : j->dns));
        snprintf(op->dns, sizeof(op->dns), "%s", j->dns);
        op->available = true;
        tr_wol_parse_lan_array(tr_jv_get(root, "lan"), op->lans, &op->lan_count, TR_WOL_MAX_PEER_LANS);
        tr_json_free(root);

        if (op->lan_count > 0 && pending_n < TR_WOL_MAX_CACHED_PEERS) {
            tr_wol_cached_peer_t *ce = &pending_updates[pending_n++];
            memset(ce, 0, sizeof(*ce));
            snprintf(ce->id, sizeof(ce->id), "%s", op->id);
            snprintf(ce->dns, sizeof(ce->dns), "%s", op->dns);
            snprintf(ce->name, sizeof(ce->name), "%s", op->name);
            snprintf(ce->device_type, sizeof(ce->device_type), "%s", dev_type_buf);
            ce->lan_count = op->lan_count;
            memcpy(ce->lans, op->lans, op->lan_count * sizeof(op->lans[0]));
            ce->updated_at = now_sec;
        }
        out_n++;
    }

    if (pending_n > 0) {
        (void)tr_wol_cache_merge_and_save(pending_updates, pending_n);
    }
    return out_n;
}

size_t tr_wol_probe_online_peers(const char *const *peer_ids,
                                 const char *const *peer_names,
                                 const char *const *peer_dns,
                                 size_t peer_count,
                                 tr_wol_online_peer_t *out, size_t cap) {
    return tr_wol_probe_online_peers_deadline(peer_ids, peer_names, peer_dns, peer_count,
                                              wol_now_ms() + (TR_WOL_WAKE_DEADLINE_MS / 2),
                                              out, cap);
}

static const tr_lan_iface_t *find_matching_lan(const tr_lan_iface_t *ifaces, size_t count,
                                               const char *subnet, const char *ip) {
    if (!ifaces || count == 0) return NULL;
    bool has_sub = (subnet && subnet[0] != '\0');
    bool has_ip = (ip && ip[0] != '\0');
    if (!has_sub && !has_ip) return NULL;

    for (size_t i = 0; i < count; ++i) {
        const tr_lan_iface_t *l = &ifaces[i];
        if (!l->subnet[0]) continue;
        if (has_ip) {
            if (tr_wol_ip_in_subnet(ip, l->subnet)) return l;
        } else if (has_sub) {
            if (tr_wol_subnets_match(l->subnet, subnet)) return l;
        }
    }
    return NULL;
}

bool tr_wol_matches_subnet(const tr_lan_iface_t *ifaces, size_t count,
                           const char *subnet, const char *ip) {
    return find_matching_lan(ifaces, count, subnet, ip) != NULL;
}

static int default_local_send(const char *mac, const char *broadcast,
                              const tr_lan_iface_t *local_lans, size_t local_lan_count,
                              char *err_buf, size_t err_cap, int *http_status_out,
                              void *ctx) {
    (void)ctx;
    return tr_wol_send_magic_packet(mac, broadcast, local_lans, local_lan_count,
                                    err_buf, err_cap, http_status_out);
}

void tr_wol_wake_interfaces_deadline(const tr_lan_iface_t *interfaces, size_t iface_count,
                                     const char *broadcast_override,
                                     const tr_wol_online_peer_t *online_peers, size_t online_peer_count,
                                     const char *local_device_name,
                                     const tr_lan_iface_t *local_lans, size_t local_lan_count,
                                     tr_wol_local_send_fn local_fn,
                                     tr_wol_relay_send_fn relay_fn,
                                     void *fn_ctx,
                                     int64_t deadline_ms,
                                     tr_wol_wake_result_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    if (!interfaces || iface_count == 0) {
        out->http_status = 404;
        snprintf(out->error, sizeof(out->error),
                 "No cached LAN interfaces available for Wake-on-LAN.");
        return;
    }

    if (broadcast_override && broadcast_override[0] &&
        !tr_wol_is_valid_broadcast_ipv4(broadcast_override)) {
        out->http_status = 400;
        snprintf(out->error, sizeof(out->error), "Invalid broadcast IPv4 address.");
        return;
    }

    tr_lan_iface_t discovered[16];
    const tr_lan_iface_t *lans = local_lans;
    size_t lan_n = local_lan_count;
    if (!lans) {
        lan_n = tr_wol_active_lan_interfaces(discovered, 16);
        lans = discovered;
    }

    tr_wol_local_send_fn send_local = local_fn ? local_fn : default_local_send;

    bool sent_any = false;
    bool timed_out = false;
    int last_local_status = 0;
    char last_local_err[192] = {0};
    char last_relay_err[192] = {0};

    for (size_t i = 0; i < iface_count; ++i) {
        const tr_lan_iface_t *iface = &interfaces[i];
        bool no_subnet_info = (!iface->subnet[0] && !iface->ip[0]);
        const tr_lan_iface_t *matched =
            no_subnet_info ? NULL : find_matching_lan(lans, lan_n, iface->subnet, iface->ip);
        if (no_subnet_info || matched != NULL) {
            const char *bcast = NULL;
            if (broadcast_override && broadcast_override[0]) {
                bcast = broadcast_override;
            } else if (matched && matched->broadcast[0]) {
                bcast = matched->broadcast;
            }
            int status = 500;
            char err[192] = {0};
            if (send_local(iface->mac, bcast, lans, lan_n, err, sizeof(err), &status, fn_ctx) == 0) {
                if (!sent_any) {
                    sent_any = true;
                    out->ok = true;
                    out->relayed = false;
                    out->http_status = 200;
                    snprintf(out->mac, sizeof(out->mac), "%s", iface->mac);
                    snprintf(out->via, sizeof(out->via), "%s",
                             (local_device_name && local_device_name[0]) ? local_device_name : "This PC");
                }
            } else if (!last_local_err[0]) {
                last_local_status = status;
                snprintf(last_local_err, sizeof(last_local_err), "%s",
                         err[0] ? err : "Could not send Wake-on-LAN packet.");
            }
            continue;
        }

        if (timed_out) continue;
        const char *bcast = (broadcast_override && broadcast_override[0])
                                ? broadcast_override
                                : NULL;
        for (size_t p = 0; p < online_peer_count; ++p) {
            const tr_wol_online_peer_t *peer = &online_peers[p];
            if (!peer->available || !peer->dns[0]) continue;
            if (!tr_wol_matches_subnet(peer->lans, peer->lan_count, iface->subnet, iface->ip)) {
                continue;
            }
            int64_t rem = (deadline_ms > 0) ? (deadline_ms - wol_now_ms()) : 5000;
            if (deadline_ms > 0 && rem <= 0) {
                if (!last_relay_err[0]) {
                    snprintf(last_relay_err, sizeof(last_relay_err), "Wake-on-LAN relay timed out.");
                }
                timed_out = true;
                break;
            }
            char via[128] = {0};
            char err[192] = {0};
            int rc = 0;
            if (relay_fn) {
                rc = relay_fn(peer->dns, iface->mac, bcast, via, sizeof(via),
                              err, sizeof(err), fn_ctx);
            } else {
                int tms = (rem < 5000) ? (int)rem : 5000;
                rc = tr_wol_relay_https_timeout(peer->dns, iface->mac, bcast, tms,
                                                via, sizeof(via), err, sizeof(err));
            }
            if (rc == 0) {
                if (!sent_any) {
                    sent_any = true;
                    out->ok = true;
                    out->relayed = true;
                    out->http_status = 200;
                    snprintf(out->mac, sizeof(out->mac), "%s", iface->mac);
                    snprintf(out->via, sizeof(out->via), "%s",
                             via[0] ? via : (peer->name[0] ? peer->name : peer->dns));
                }
                break;
            }
            if (err[0]) snprintf(last_relay_err, sizeof(last_relay_err), "%s", err);
        }
    }

    if (sent_any) return;

    if (last_local_err[0]) {
        out->http_status = last_local_status ? last_local_status : 500;
        snprintf(out->error, sizeof(out->error), "%s", last_local_err);
        return;
    }

    if (last_relay_err[0]) {
        out->http_status = 502;
        snprintf(out->error, sizeof(out->error), "%s", last_relay_err);
        return;
    }

    char subnets[128] = {0};
    size_t slen = 0;
    for (size_t i = 0; i < iface_count && slen + 2 < sizeof(subnets); ++i) {
        const char *label = interfaces[i].subnet[0] ? interfaces[i].subnet : interfaces[i].ip;
        if (!label[0]) continue;
        int n = snprintf(subnets + slen, sizeof(subnets) - slen, "%s%s",
                         slen > 0 ? ", " : "", label);
        if (n > 0) slen += (size_t)n;
    }
    out->http_status = 409;
    snprintf(out->error, sizeof(out->error),
             "Not on %s and no online TailRemote peer on that LAN is available to relay Wake-on-LAN.",
             subnets[0] ? subnets : "target LAN");
}

void tr_wol_wake_interfaces(const tr_lan_iface_t *interfaces, size_t iface_count,
                            const char *broadcast_override,
                            const tr_wol_online_peer_t *online_peers, size_t online_peer_count,
                            const char *local_device_name,
                            const tr_lan_iface_t *local_lans, size_t local_lan_count,
                            tr_wol_local_send_fn local_fn,
                            tr_wol_relay_send_fn relay_fn,
                            void *fn_ctx,
                            tr_wol_wake_result_t *out) {
    tr_wol_wake_interfaces_deadline(interfaces, iface_count, broadcast_override,
                                    online_peers, online_peer_count, local_device_name,
                                    local_lans, local_lan_count, local_fn, relay_fn, fn_ctx,
                                    wol_now_ms() + TR_WOL_WAKE_DEADLINE_MS, out);
}
