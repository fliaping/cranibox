#include "tr_tailscale.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool tr_tailscale_is_installed(void)
{
    return false;
}

void tr_ts_status_free(tr_ts_status_t *status)
{
    if (!status) {
        return;
    }
    free(status->peers);
    status->peers = NULL;
    status->peer_count = 0;
}

bool tr_ts_status_copy(tr_ts_status_t *out, const tr_ts_status_t *src)
{
    if (!out || !src) {
        return false;
    }
    *out = *src;
    out->peers = NULL;
    out->peer_count = 0;
    return true;
}

int tr_tailscale_query(tr_ts_status_t *out, uint16_t https_port)
{
    (void)https_port;
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->available = false;
    out->running = false;
    snprintf(out->backend_state, sizeof(out->backend_state), "Embedded");
    snprintf(out->ipv4, sizeof(out->ipv4), "127.0.0.1");
    return -1;
}

int64_t tr_parse_rfc3339_utc(const char *s)
{
    (void)s;
    return 0;
}

int tr_tailscale_serve_start(uint16_t local_port, uint16_t https_port, char *err_out, size_t err_cap)
{
    (void)local_port;
    (void)https_port;
    if (err_out && err_cap > 0) {
        err_out[0] = '\0';
    }
    return 0;
}

int tr_tailscale_serve_stop(uint16_t https_port)
{
    (void)https_port;
    return 0;
}

bool tr_tailscale_serve_is_active(uint16_t https_port)
{
    (void)https_port;
    return false;
}

bool tr_tailscale_format_peer_path(const tr_ts_peer_t *peer, char *out, size_t out_cap)
{
    (void)peer;
    if (out && out_cap > 0) {
        snprintf(out, out_cap, "direct");
    }
    return true;
}

bool tr_tailscale_peer_network_path(const tr_ts_status_t *st, const char *peer_ip,
                                    char *out, size_t out_cap)
{
    (void)st;
    (void)peer_ip;
    if (out && out_cap > 0) {
        snprintf(out, out_cap, "direct");
    }
    return true;
}

size_t tr_tailscale_local_ipv4s(char out[][64], size_t max_out)
{
    if (!out || max_out == 0) {
        return 0;
    }
    snprintf(out[0], 64, "127.0.0.1");
    return 1;
}

size_t tr_tailscale_sanitize_hostname(const char *hostname, char *out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return 0;
    }
    if (!hostname) {
        out[0] = '\0';
        return 0;
    }
    size_t n = 0;
    for (const char *p = hostname; *p && n + 1 < out_cap; ++p) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-') {
            out[n++] = (char)tolower(c);
        } else if (c == ' ' || c == '_' || c == '.') {
            out[n++] = '-';
        }
    }
    out[n] = '\0';
    return n;
}

size_t tr_tailscale_resolve_peer_name(const char *host_name, const char *dns_name,
                                      const char *ts_host_name, char *out, size_t out_cap)
{
    const char *pick = (host_name && host_name[0]) ? host_name
                     : (ts_host_name && ts_host_name[0]) ? ts_host_name
                     : (dns_name && dns_name[0]) ? dns_name : "linux";
    if (!out || out_cap == 0) {
        return 0;
    }
    int n = snprintf(out, out_cap, "%s", pick);
    return n > 0 ? (size_t)n : 0;
}
