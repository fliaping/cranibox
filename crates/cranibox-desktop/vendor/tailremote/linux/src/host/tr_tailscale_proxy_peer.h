#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    TR_PROC_LOOPBACK_NONE = 0,
    TR_PROC_LOOPBACK_V4 = 1,
    TR_PROC_LOOPBACK_V6 = 2,
    TR_PROC_LOOPBACK_V6_MAPPED = 3,
} tr_proc_loopback_kind_t;

typedef struct {
    tr_proc_loopback_kind_t loopback_kind;
    uint16_t local_port;
    uint16_t remote_port;
    uint8_t state;
    uint32_t uid;
} tr_proc_tcp_row_t;

bool tr_proc_net_tcp_parse_line(const char *line, size_t len, bool ipv6,
                                tr_proc_tcp_row_t *row_out);

bool tr_proc_net_tcp_scan_buf(const char *buf, size_t len, bool ipv6,
                              tr_proc_loopback_kind_t required_kind,
                              uint16_t client_port, uint16_t server_port,
                              uint32_t *uid_out);

bool tr_proc_net_tcp_find_loopback_uid(const char *proc_path, bool ipv6,
                                       uint16_t client_port, uint16_t server_port,
                                       uint32_t *uid_out);

bool tr_tailscale_is_trusted_loopback_proxy(const char *peer_ip, uint16_t peer_port,
                                            uint16_t server_port);
