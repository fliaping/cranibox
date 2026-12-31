#include "host/tr_host_internal.h"

#include <errno.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define TR_MAX_GRANTS 64
static const char redirect_headers[] =
    "Location: /\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\n";

typedef struct tr_grant {
    struct tr_grant *next;
    char cookie[65];
    char id[33];
    char credential_id[33];
    bool once;
    bool tls;
    char sid[40];
} grant_t;

typedef struct tr_pair {
    struct tr_pair *next;
    char ip[64];
    char name[97];
    char handle[65];
    uint64_t expires;
    pid_t pid;
    int decision;
    bool tls;
} pair_t;

typedef struct {
    char json[384];
    char headers[320];
} response_t;

static bool available(const tr_host_t *h) {
    return h->prompt_available && !h->stopping && !h->session_locked && !h->prompt_locked && !h->session_inactive;
}

static void close_prompt(pair_t *p) {
    if (p->pid > 0) {
        kill(p->pid, SIGKILL);
        TEMP_FAILURE_RETRY(waitpid(p->pid, NULL, 0));
        p->pid = 0;
    }
}

bool tr_direct_poll_locked(tr_host_t *h) {
    pair_t *p = h->pair;
    if (!p) return false;
    if (p->pid > 0) {
        int status;
        pid_t result = TEMP_FAILURE_RETRY(waitpid(p->pid, &status, WNOHANG));
        if (result > 0) {
            p->pid = 0;
            p->decision = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            if (p->decision == TR_PROMPT_DENY) {
                h->pair = NULL;
                p->next = h->denied;
                h->denied = p;
                return true;
            }
        }
    }
    if (tr_host_now_ms() >= p->expires) {
        close_prompt(p);
        free(p);
        h->pair = NULL;
    } else if (!available(h)) {
        close_prompt(p);
        p->decision = 1;
    }
    return false;
}

static bool denied(tr_host_t *h, const char *ip) {
    for (pair_t *p = h->denied; p; p = p->next)
        if (!strcmp(p->ip, ip)) return true;
    return false;
}

void tr_direct_reset_locked(tr_host_t *h) {
    tr_direct_poll_locked(h);
    if (h->pair) {
        close_prompt(h->pair);
        free(h->pair);
        h->pair = NULL;
    }
    while (h->grants) {
        grant_t *g = h->grants;
        h->grants = g->next;
        free(g);
    }
    memset(h->auth_fails, 0, sizeof(h->auth_fails));
}

void tr_direct_destroy(tr_host_t *h) {
    tr_direct_reset_locked(h);
    while (h->denied) {
        pair_t *p = h->denied;
        h->denied = p->next;
        free(p);
    }
    SSL_CTX_free(h->tls);
}

static grant_t *find_grant(tr_host_t *h, const char *id) {
    for (grant_t *g = h->grants; g; g = g->next)
        if (!strcmp(g->id, id)) return g;
    return NULL;
}

bool tr_direct_valid_locked(tr_host_t *h, const char *id, const char *ip) {
    grant_t *g = find_grant(h, id);
    return g && !denied(h, ip) && (!g->credential_id[0] || tr_credential_exists(g->credential_id));
}

bool tr_direct_can_offer_locked(tr_host_t *h, const char *id) {
    grant_t *g = find_grant(h, id);
    if (!g) return false;
    if (!g->once) return true;
    if (g->sid[0]) return false;
    for (int i = 0; i < TR_MAX_SESSIONS; i++)
        if (h->pending_offers_list[i].active && !strcmp(h->pending_offers_list[i].owner, id))
            return false;
    return true;
}

void tr_direct_bind_locked(tr_host_t *h, const char *id, const char *sid) {
    grant_t *g = find_grant(h, id);
    if (g && g->once) snprintf(g->sid, sizeof(g->sid), "%s", sid);
}

void tr_direct_end_locked(tr_host_t *h, const char *id, const char *sid) {
    for (grant_t **it = &h->grants; *it; it = &(*it)->next) {
        grant_t *g = *it;
        if (g->once && !strcmp(g->id, id) && !strcmp(g->sid, sid)) {
            *it = g->next;
            free(g);
            return;
        }
    }
}

static auth_fail_entry_t *attempts(tr_host_t *h, const char *ip) {
    uint64_t now = tr_host_now_ms();
    auth_fail_entry_t *slot = h->auth_fails;
    for (int i = 0; i < TR_MAX_AUTH_TRACK; i++) {
        auth_fail_entry_t *e = &h->auth_fails[i];
        if (!strcmp(e->ip, ip)) {
            if (now - e->window_start_ms < 60000) return e;
            slot = e;
            break;
        }
        if (!e->ip[0] || e->window_start_ms < slot->window_start_ms) slot = e;
    }
    *slot = (auth_fail_entry_t){ .window_start_ms = now };
    snprintf(slot->ip, sizeof(slot->ip), "%s", ip);
    return slot;
}

static bool browser_id(const char *cookie, char id[33]) {
    unsigned char sha[32];
    if (strlen(cookie) != 64 || !EVP_Digest(cookie, 64, sha, NULL, EVP_sha256(), NULL)) return false;
    for (int i = 0; i < 16; i++) snprintf(id + 2 * i, 3, "%02x", sha[i]);
    return true;
}

static grant_t *new_grant(bool tls) {
    grant_t *g = calloc(1, sizeof(*g));
    if (!g || !tr_host_generate_random_hex(g->id, 16)) {
        free(g);
        return NULL;
    }
    g->tls = tls;
    return g;
}

static bool grant_in_use(const tr_host_t *h, const grant_t *g) {
    if (g->sid[0]) return true;
    for (int i = 0; i < TR_MAX_SESSIONS; i++) {
        const pending_offer_t *offer = &h->pending_offers_list[i];
        if (offer->active && !strcmp(offer->owner, g->id)) return true;
        if (h->sessions[i] && !strcmp(h->sessions[i]->owner, g->id)) return true;
    }
    return false;
}

static void add_grant_locked(tr_host_t *h, grant_t *grant) {
    size_t count = 0;
    grant_t **slot = &h->grants;
    while (*slot) {
        grant_t *g = *slot;
        if (g->credential_id[0] && !tr_credential_exists(g->credential_id)) {
            *slot = g->next;
            free(g);
        } else {
            ++count;
            slot = &g->next;
        }
    }
    if (count >= TR_MAX_GRANTS) {
        _Static_assert(TR_MAX_GRANTS > 2 * TR_MAX_SESSIONS, "Reserve space for active and pending offers");
        grant_t **oldest = NULL;
        for (slot = &h->grants; *slot; slot = &(*slot)->next)
            if (!grant_in_use(h, *slot)) oldest = slot;
        grant_t *expired = *oldest;
        *oldest = expired->next;
        free(expired);
    }
    grant->next = h->grants;
    h->grants = grant;
}

static int issue(tr_host_t *h, bool tls, response_t *res, const char *id,
                 const pair_t *pair, bool redirect) {
    grant_t *g = new_grant(tls);
    if (!g || !tr_host_generate_random_hex(g->cookie, 32)) {
        free(g);
        return 500;
    }
    if (id) snprintf(g->credential_id, sizeof(g->credential_id), "%s", id);
    if (pair && pair->decision == TR_PROMPT_TRUST) {
        char secret[65];
        bool ok = tls ? tr_host_generate_random_hex(g->credential_id, 16) && tr_host_generate_random_hex(secret, 32)
                      : browser_id(g->cookie, g->credential_id);
        if (!ok || !tr_credential_store(g->credential_id, tls ? secret : g->cookie, pair->name)) {
            free(g);
            return 500;
        }
        if (tls) snprintf(res->json, sizeof(res->json),
            "{\"ok\":true,\"scope\":\"persistent\",\"credentialId\":\"%s\",\"credential\":\"%s\"}",
            g->credential_id, secret);
        else strcpy(res->json, "{\"ok\":true,\"scope\":\"persistent\"}");
    } else if (pair) {
        g->once = true;
        strcpy(res->json, "{\"ok\":true,\"scope\":\"once\"}");
    } else {
        strcpy(res->json, "{\"ok\":true}");
    }
    add_grant_locked(h, g);
    size_t offset = strlen(res->headers);
    snprintf(res->headers + offset, sizeof(res->headers) - offset,
             "Set-Cookie: tr_sess=%s; Path=/; HttpOnly; SameSite=Strict%s\r\n",
             g->cookie, tls ? "; Secure" : "");
    return redirect ? 302 : 200;
}

static bool authenticate(tr_host_t *h, tailhttp_req_t *req) {
    char cookie[65], id[33];
    if (!tailhttp_cookie(req, "tr_sess", cookie, sizeof(cookie)) || strlen(cookie) != 64) return false;
    grant_t **slot = &h->grants;
    while (*slot && CRYPTO_memcmp((*slot)->cookie, cookie, 64)) slot = &(*slot)->next;
    grant_t *g = *slot;
    if (!g) {
        if (!browser_id(cookie, id) || !tr_credential_verify(id, cookie)) return false;
        g = new_grant(false);
        if (!g) return false;
        strcpy(g->cookie, cookie);
        strcpy(g->credential_id, id);
        add_grant_locked(h, g);
    } else if (g->credential_id[0] && !tr_credential_exists(g->credential_id)) {
        *slot = g->next;
        free(g);
        return false;
    }
    if (g->tls && !req->is_tls) return false;
    strcpy(req->auth_id, g->id);
    return true;
}

static bool valid_label(const tr_jv_t *value, size_t max) {
    const char *s = tr_jv_str(value, "");
    if (!*s || tr_jv_len(value) > max || strlen(s) != tr_jv_len(value)) return false;
    for (const unsigned char *c = (const unsigned char *)s; *c; c++)
        if (*c < 32 || *c == 127) return false;
    return true;
}

static int start_pair(tr_host_t *h, const tailhttp_req_t *req, const tr_jv_t *body, response_t *res) {
    if (!available(h)) return 409;
    if (h->pair) return 429;
    const tr_jv_t *label = tr_jv_get(body, "name");
    char name[97];
    if (!valid_label(label, sizeof(name) - 1) || !valid_label(tr_jv_get(body, "platform"), 32))
        return 400;
    strcpy(name, tr_jv_str(label, ""));
    for (char *c = name; *c; ++c)
        if (*c == '"') *c = '\'';
    pair_t *p = calloc(1, sizeof(*p));
    if (!p || !tr_host_generate_random_hex(p->handle, 32)) {
        free(p);
        return 500;
    }
    strcpy(p->name, name);
    strcpy(p->ip, req->peer_ip);
    p->expires = tr_host_now_ms() + 60000;
    p->tls = req->is_tls;
    h->pair = p;
    char handle[65];
    strcpy(handle, p->handle);
    pthread_mutex_unlock(&h->mu);
    pid_t pid = tr_prompt_open(name, req->peer_ip);
    pthread_mutex_lock(&h->mu);
    if (!h->pair || strcmp(h->pair->handle, handle)) {
        close_prompt(&(pair_t){ .pid = pid });
        return 409;
    }
    p->pid = pid;
    if (pid < 0 || !available(h) || p->decision) {
        close_prompt(p);
        free(p);
        h->pair = NULL;
        return 409;
    }
    snprintf(res->json, sizeof(res->json), "{\"request\":\"%s\",\"expiresIn\":60}", handle);
    return 202;
}

static int auth_route_locked(tr_host_t *h, tailhttp_req_t *req, const tr_jv_t *body,
                             response_t *res, bool local_status, uint64_t *gen) {
    if (denied(h, req->peer_ip)) return 403;
    if (local_status) return 0;
    bool get = !strcmp(req->method, "GET"), post = !strcmp(req->method, "POST");
    if (get && !strcmp(req->path, "/api/auth-info")) {
        snprintf(res->json, sizeof(res->json),
                 "{\"deviceId\":\"%s\",\"hostKey\":\"%s\",\"methods\":[%s\"code\",\"credential\"]}",
                 h->device_id, h->host_key, available(h) ? "\"approval\"," : "");
        return 200;
    }
    bool link = get && (!strncmp(req->path, "/T/", 3) || !strncmp(req->path, "/t/", 3)) &&
                req->path[3] != '\0' && !strchr(req->path + 3, '/');
    if (link) {
        strcpy(res->headers, redirect_headers);
        if (!strcmp(req->path + 3, "pair")) return 302;
    }
    bool request = post && !strcmp(req->path, "/api/pair-request");
    bool result = post && !strcmp(req->path, "/api/pair-result");
    bool login = post && !strcmp(req->path, "/api/auth");
    if (!link && !request && !result && !login) {
        if (authenticate(h, req)) {
            if (post && !strcmp(req->path, "/api/offer") &&
                !tr_direct_can_offer_locked(h, req->auth_id)) return 403;
            *gen = h->direct_auth_gen;
        } else if (!strncmp(req->path, "/api/", 5)) return 401;
        return 0;
    }
    auth_fail_entry_t *rate = attempts(h, req->peer_ip);
    if (rate->fails >= 5) return 429;
    if (request) return start_pair(h, req, body, res);
    if (result) {
        pair_t *p = h->pair;
        const char *handle = tr_jv_str(tr_jv_get(body, "request"), "");
        if (!p || strcmp(p->ip, req->peer_ip) || req->is_tls != p->tls ||
            !tailhttp_const_time_eq(p->handle, handle)) {
            rate->fails++;
            return 410;
        }
        if (!p->decision) return 202;
        int status = p->decision == TR_PROMPT_ONCE || p->decision == TR_PROMPT_TRUST ?
            issue(h, req->is_tls, res, NULL, p, false) : 409;
        free(p);
        h->pair = NULL;
        return status;
    }
    const char *method = tr_jv_str(tr_jv_get(body, "method"), "");
    const char *id = NULL;
    bool valid = false;
    if (link || !strcmp(method, "code")) {
        const char *code = link ? req->path + 3 : tr_jv_str(tr_jv_get(body, "code"), "");
        valid = tr_host_direct_token_matches(code, h->direct_token);
    } else if (!strcmp(method, "credential")) {
        id = tr_jv_str(tr_jv_get(body, "id"), "");
        valid = tr_credential_verify(id, tr_jv_str(tr_jv_get(body, "credential"), ""));
    }
    if (!valid) {
        rate->fails++;
        return link ? 302 : 401;
    }
    rate->fails = 0;
    return issue(h, req->is_tls, res, id, NULL, link);
}

bool tr_direct_authorize(tr_host_t *h, tailhttp_conn_t *conn, tailhttp_req_t *req,
                         bool local_status, uint64_t *gen) {
    response_t res = { .json = "{}" };
    tr_jv_t *body = NULL;
    if (!strcmp(req->method, "POST") && (!strcmp(req->path, "/api/auth") ||
        !strcmp(req->path, "/api/pair-request") || !strcmp(req->path, "/api/pair-result")))
        body = tr_json_parse(req->body ? req->body : "", req->body_len);
    pthread_mutex_lock(&h->mu);
    if (tr_direct_poll_locked(h)) {
        tr_host_reap_and_unlock(h);
        pthread_mutex_lock(&h->mu);
    }
    int status = auth_route_locked(h, req, body, &res, local_status, gen);
    pthread_mutex_unlock(&h->mu);
    tr_json_free(body);
    if (!status) return true;
    if (status == 302) tailhttp_send_bytes(conn, status, "text/plain", "", 0, res.headers);
    else if (status == 401) tailhttp_send_error(conn, 401, "Authentication required.", NULL, true);
    else if (status == 429) tailhttp_send_json(conn, 429, "{}", 2, "Retry-After: 60\r\n");
    else tailhttp_send_json(conn, status, res.json, strlen(res.json), res.headers);
    return false;
}
