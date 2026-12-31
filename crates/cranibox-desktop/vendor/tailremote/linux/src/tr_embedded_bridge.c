#include "host/tr_host.h"
#include "tailrtc.h"
#include <stdio.h>
#include <string.h>

/* [CraniBox] CraniBox owns updates; stub out TailRemote's self-update refresh hook. */
void tr_host_request_update_refresh(tr_host_t *host)
{
    (void)host;
}

static void write_err(const char *msg, char *buf, size_t cap)
{
    if (!buf || cap == 0) {
        return;
    }
    snprintf(buf, cap, "%s", msg ? msg : "unknown error");
}

void *tr_embedded_start(uint16_t port, const char *web_dir, char *err_buf, size_t err_cap)
{
    if (!web_dir || !web_dir[0]) {
        write_err("web_dir is required", err_buf, err_cap);
        return NULL;
    }
    tr_host_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = port;
    cfg.https_port = 7443;
    cfg.web_dir = web_dir;
    cfg.headless = false;
    cfg.direct_mode = false;
    cfg.embedded = true;
    cfg.no_serve = true;
    cfg.allow_local_offer = true;

    tr_host_t *host = tr_host_create(&cfg);
    if (!host) {
        write_err("tr_host_create failed", err_buf, err_cap);
        return NULL;
    }
    if (tr_host_start(host) != 0) {
        tr_host_destroy(host);
        write_err("tr_host_start failed (check Hyprland/Wayland session)", err_buf, err_cap);
        return NULL;
    }
    return host;
}

uint16_t tr_embedded_http_port(const void *handle)
{
    if (!handle) {
        return 0;
    }
    return tr_host_http_port((const tr_host_t *)handle);
}

int tr_embedded_has_udp_port(const void *handle, uint16_t udp_port)
{
    if (!handle) {
        return 0;
    }
    return tailrtc_is_active_local_port(udp_port);
}

void tr_embedded_stop(void *handle)
{
    if (!handle) {
        return;
    }
    tr_host_t *host = (tr_host_t *)handle;
    tr_host_stop(host);
    tr_host_destroy(host);
}
