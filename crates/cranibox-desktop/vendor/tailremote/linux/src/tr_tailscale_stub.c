#include "tr_tailscale.h"
#include <stdio.h>
#include <string.h>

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
