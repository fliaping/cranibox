#ifndef TR_PRIV_IPC_H
#define TR_PRIV_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef TR_PRIV_IPC_MAX_FRAME_LEN
#define TR_PRIV_IPC_MAX_FRAME_LEN 131072u
#endif

#ifndef TR_PRIV_IPC_MAX_SESSION_LEN
#define TR_PRIV_IPC_MAX_SESSION_LEN 255u
#endif

#ifndef TR_PRIV_IPC_MAX_CLIENTS
#define TR_PRIV_IPC_MAX_CLIENTS 32u
#endif

#define TR_PRIV_IPC_LEN_PREFIX_BYTES 4u
#define TR_PRIV_IPC_MIN_FRAME_LEN    3u
#define TR_PRIV_IPC_FWD_HDR_LEN      6u
#define TR_PRIV_IPC_REL_HDR_LEN      2u

#define TR_PRIV_IPC_OP_FORWARD 0x01u
#define TR_PRIV_IPC_OP_RELEASE 0x02u

typedef enum {
    TR_PRIV_IPC_RX_NEED_MORE  = 0,
    TR_PRIV_IPC_RX_FRAME      = 1,
    TR_PRIV_IPC_RX_ERR_PARAM  = -1,
    TR_PRIV_IPC_RX_ERR_LEN    = -2,
    TR_PRIV_IPC_RX_ERR_OPCODE = -3,
    TR_PRIV_IPC_RX_ERR_FORMAT = -4
} tr_priv_ipc_rx_status_t;

typedef struct {
    uint8_t opcode;
    uint8_t session_len;
    uint32_t display_id;
    uint32_t session_off;
    uint32_t payload_off;
    uint32_t payload_len;
} tr_priv_ipc_msg_t;

typedef struct {
    uint8_t hdr[4];
    uint32_t frame_len;
    uint32_t body_len;
    uint8_t hdr_len;
    uint8_t failed;
} tr_priv_ipc_rx_t;

static inline uint32_t tr_priv_ipc_read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void tr_priv_ipc_write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void tr_priv_ipc_copy(uint8_t *dst, const uint8_t *src, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        dst[i] = src[i];
    }
}

static inline size_t tr_priv_ipc_forward_wire_len(
    size_t session_len, size_t payload_len, uint32_t max_frame_len) {
    if (max_frame_len < TR_PRIV_IPC_MIN_FRAME_LEN ||
        max_frame_len > TR_PRIV_IPC_MAX_FRAME_LEN) {
        return 0u;
    }
    if (session_len == 0u || session_len > TR_PRIV_IPC_MAX_SESSION_LEN) {
        return 0u;
    }
    uint32_t prefix_len = TR_PRIV_IPC_FWD_HDR_LEN + (uint32_t)session_len;
    if (payload_len == 0u || prefix_len >= max_frame_len ||
        payload_len > (size_t)(max_frame_len - prefix_len)) {
        return 0u;
    }
    uint32_t frame_len = prefix_len + (uint32_t)payload_len;
    return (size_t)TR_PRIV_IPC_LEN_PREFIX_BYTES + (size_t)frame_len;
}

static inline size_t tr_priv_ipc_release_wire_len(
    size_t session_len, uint32_t max_frame_len) {
    if (max_frame_len < TR_PRIV_IPC_MIN_FRAME_LEN ||
        max_frame_len > TR_PRIV_IPC_MAX_FRAME_LEN) {
        return 0u;
    }
    if (session_len == 0u || session_len > TR_PRIV_IPC_MAX_SESSION_LEN) {
        return 0u;
    }
    uint32_t frame_len = TR_PRIV_IPC_REL_HDR_LEN + (uint32_t)session_len;
    if (frame_len > max_frame_len) {
        return 0u;
    }
    return (size_t)TR_PRIV_IPC_LEN_PREFIX_BYTES + (size_t)frame_len;
}

static inline bool tr_priv_ipc_encode_forward(
    const uint8_t *session, size_t session_len, uint32_t display_id,
    const uint8_t *payload, size_t payload_len, uint32_t max_frame_len,
    uint8_t *out_buf, size_t out_cap, size_t *out_written) {
    if (out_written) *out_written = 0u;
    if (!session || !payload || !out_buf || !out_written) return false;
    size_t fwd_wire_len = tr_priv_ipc_forward_wire_len(session_len, payload_len, max_frame_len);
    if (fwd_wire_len == 0u || out_cap < fwd_wire_len) {
        return false;
    }
    uint32_t frame_len = (uint32_t)(fwd_wire_len - (size_t)TR_PRIV_IPC_LEN_PREFIX_BYTES);
    tr_priv_ipc_write_u32_le(out_buf, frame_len);
    out_buf[4] = (uint8_t)TR_PRIV_IPC_OP_FORWARD;
    out_buf[5] = (uint8_t)session_len;
    tr_priv_ipc_write_u32_le(out_buf + 6u, display_id);
    tr_priv_ipc_copy(out_buf + 10u, session, session_len);
    tr_priv_ipc_copy(out_buf + 10u + session_len, payload, payload_len);
    *out_written = fwd_wire_len;
    return true;
}

static inline bool tr_priv_ipc_encode_release(
    const uint8_t *session, size_t session_len, uint32_t max_frame_len,
    uint8_t *out_buf, size_t out_cap, size_t *out_written) {
    if (out_written) *out_written = 0u;
    if (!session || !out_buf || !out_written) return false;
    size_t rel_wire_len = tr_priv_ipc_release_wire_len(session_len, max_frame_len);
    if (rel_wire_len == 0u || out_cap < rel_wire_len) {
        return false;
    }
    uint32_t frame_len = (uint32_t)(rel_wire_len - (size_t)TR_PRIV_IPC_LEN_PREFIX_BYTES);
    tr_priv_ipc_write_u32_le(out_buf, frame_len);
    out_buf[4] = (uint8_t)TR_PRIV_IPC_OP_RELEASE;
    out_buf[5] = (uint8_t)session_len;
    tr_priv_ipc_copy(out_buf + 6u, session, session_len);
    *out_written = rel_wire_len;
    return true;
}

static inline void tr_priv_ipc_rx_init(tr_priv_ipc_rx_t *rx) {
    if (!rx) return;
    memset(rx, 0, sizeof(*rx));
}

static inline bool tr_priv_ipc_rx_at_clean_eof(const tr_priv_ipc_rx_t *rx) {
    return rx != NULL &&
           rx->failed == 0u &&
           rx->hdr_len == 0u &&
           rx->body_len == 0u;
}

static inline tr_priv_ipc_rx_status_t tr_priv_ipc_validate_prefix(
    const uint8_t *body, uint32_t have_len, uint32_t frame_len) {
    uint8_t op = body[0];
    if (op != TR_PRIV_IPC_OP_FORWARD && op != TR_PRIV_IPC_OP_RELEASE) {
        return TR_PRIV_IPC_RX_ERR_OPCODE;
    }
    if (op == TR_PRIV_IPC_OP_FORWARD) {
        if (frame_len < TR_PRIV_IPC_FWD_HDR_LEN + 2u) return TR_PRIV_IPC_RX_ERR_FORMAT;
    } else if (frame_len < TR_PRIV_IPC_REL_HDR_LEN + 1u ||
               frame_len > TR_PRIV_IPC_REL_HDR_LEN + TR_PRIV_IPC_MAX_SESSION_LEN) {
        return TR_PRIV_IPC_RX_ERR_FORMAT;
    }
    if (have_len >= 2u) {
        uint32_t slen = (uint32_t)body[1];
        if (slen == 0u || slen > TR_PRIV_IPC_MAX_SESSION_LEN) {
            return TR_PRIV_IPC_RX_ERR_FORMAT;
        }
        if (op == TR_PRIV_IPC_OP_FORWARD) {
            if (frame_len < TR_PRIV_IPC_FWD_HDR_LEN + slen + 1u) {
                return TR_PRIV_IPC_RX_ERR_FORMAT;
            }
        } else {
            if (frame_len != TR_PRIV_IPC_REL_HDR_LEN + slen) {
                return TR_PRIV_IPC_RX_ERR_FORMAT;
            }
        }
    }
    return TR_PRIV_IPC_RX_NEED_MORE;
}

static inline tr_priv_ipc_rx_status_t tr_priv_ipc_decode_body(
    const uint8_t *body, uint32_t frame_len, tr_priv_ipc_msg_t *out_msg) {
    if (!body || !out_msg) return TR_PRIV_IPC_RX_ERR_PARAM;
    memset(out_msg, 0, sizeof(*out_msg));
    if (frame_len < TR_PRIV_IPC_MIN_FRAME_LEN || frame_len > TR_PRIV_IPC_MAX_FRAME_LEN) {
        return TR_PRIV_IPC_RX_ERR_LEN;
    }
    tr_priv_ipc_rx_status_t pst = tr_priv_ipc_validate_prefix(body, frame_len, frame_len);
    if (pst < 0) return pst;
    uint8_t op = body[0];
    uint8_t slen = body[1];
    out_msg->opcode = op;
    out_msg->session_len = slen;
    if (op == TR_PRIV_IPC_OP_FORWARD) {
        out_msg->display_id = tr_priv_ipc_read_u32_le(body + 2u);
        out_msg->session_off = TR_PRIV_IPC_FWD_HDR_LEN;
        uint32_t payload_off = TR_PRIV_IPC_FWD_HDR_LEN + (uint32_t)slen;
        out_msg->payload_off = payload_off;
        out_msg->payload_len = frame_len - payload_off;
        return TR_PRIV_IPC_RX_FRAME;
    }
    out_msg->display_id = 0u;
    out_msg->session_off = TR_PRIV_IPC_REL_HDR_LEN;
    out_msg->payload_off = 0u;
    out_msg->payload_len = 0u;
    return TR_PRIV_IPC_RX_FRAME;
}

static inline tr_priv_ipc_rx_status_t tr_priv_ipc_rx_next(
    tr_priv_ipc_rx_t *rx, uint8_t *body_buf, uint32_t max_frame_len,
    const uint8_t *chunk, size_t chunk_len, size_t *consumed,
    tr_priv_ipc_msg_t *out_msg) {
    if (consumed) *consumed = 0u;
    if (out_msg) memset(out_msg, 0, sizeof(*out_msg));
    if (!rx || !body_buf || !consumed || !out_msg) return TR_PRIV_IPC_RX_ERR_PARAM;
    if ((chunk_len > 0u && !chunk) ||
        max_frame_len < TR_PRIV_IPC_MIN_FRAME_LEN ||
        max_frame_len > TR_PRIV_IPC_MAX_FRAME_LEN) {
        rx->failed = 1u;
        return TR_PRIV_IPC_RX_ERR_PARAM;
    }
    if (rx->failed != 0u) {
        return TR_PRIV_IPC_RX_ERR_FORMAT;
    }
    if (rx->hdr_len > 4u ||
        (rx->hdr_len == 4u && (rx->frame_len < TR_PRIV_IPC_MIN_FRAME_LEN ||
                               rx->frame_len > max_frame_len ||
                               rx->body_len >= rx->frame_len))) {
        rx->failed = 1u;
        return TR_PRIV_IPC_RX_ERR_FORMAT;
    }
    if (chunk_len == 0u) return TR_PRIV_IPC_RX_NEED_MORE;

    size_t pos = 0u;
    while (rx->hdr_len < 4u && pos < chunk_len) {
        rx->hdr[rx->hdr_len] = chunk[pos];
        rx->hdr_len += 1u;
        pos += 1u;
    }
    if (rx->hdr_len < 4u) {
        *consumed = pos;
        return TR_PRIV_IPC_RX_NEED_MORE;
    }
    if (rx->body_len == 0u) {
        uint32_t flen = tr_priv_ipc_read_u32_le(rx->hdr);
        if (flen < TR_PRIV_IPC_MIN_FRAME_LEN || flen > max_frame_len) {
            rx->failed = 1u;
            *consumed = pos;
            return TR_PRIV_IPC_RX_ERR_LEN;
        }
        rx->frame_len = flen;
    }

    uint32_t rem = rx->frame_len - rx->body_len;
    size_t avail = chunk_len - pos;
    size_t take = avail < (size_t)rem ? avail : (size_t)rem;
    if (take > 0u) {
        tr_priv_ipc_copy(body_buf + rx->body_len, chunk + pos, take);
        rx->body_len += (uint32_t)take;
        pos += take;
    }
    *consumed = pos;

    if (rx->body_len >= 1u) {
        tr_priv_ipc_rx_status_t pst =
            tr_priv_ipc_validate_prefix(body_buf, rx->body_len, rx->frame_len);
        if (pst < 0) {
            rx->failed = 1u;
            return pst;
        }
    }
    if (rx->body_len < rx->frame_len) return TR_PRIV_IPC_RX_NEED_MORE;

    tr_priv_ipc_rx_status_t dst = tr_priv_ipc_decode_body(body_buf, rx->frame_len, out_msg);
    if (dst != TR_PRIV_IPC_RX_FRAME) {
        rx->failed = 1u;
        return dst;
    }
    rx->hdr_len = 0u;
    rx->body_len = 0u;
    rx->frame_len = 0u;
    return TR_PRIV_IPC_RX_FRAME;
}

typedef struct {
    int32_t fd;
    uint32_t peer_uid;
    uint32_t gen;
    uint8_t occupied;
    uint8_t revoked;
    uint8_t holding_input;
    uint8_t release_pending;
} tr_priv_ipc_slot_t;

typedef struct {
    uint32_t slot;
    uint32_t gen;
} tr_priv_ipc_client_token_t;

typedef struct {
    tr_priv_ipc_slot_t slots[TR_PRIV_IPC_MAX_CLIENTS];
    uint32_t next_gen;
    uint8_t stopped;
} tr_priv_ipc_registry_t;

static inline bool tr_priv_ipc_uid_authorized(
    uint32_t peer_uid, uint32_t console_uid, bool has_console_user) {
    if (peer_uid == 0u) return true;
    if (!has_console_user) {
        return false;
    }
    return peer_uid == console_uid;
}

static inline void tr_priv_ipc_registry_init(tr_priv_ipc_registry_t *reg) {
    if (!reg) return;
    memset(reg, 0, sizeof(*reg));
    for (uint32_t i = 0u; i < TR_PRIV_IPC_MAX_CLIENTS; ++i) {
        reg->slots[i].fd = -1;
    }
    reg->next_gen = 1u;
}

static inline tr_priv_ipc_slot_t *tr_priv_ipc_registry_find_slot(
    tr_priv_ipc_registry_t *reg, tr_priv_ipc_client_token_t tok) {
    if (!reg || tok.gen == 0u || tok.slot >= TR_PRIV_IPC_MAX_CLIENTS) return NULL;
    tr_priv_ipc_slot_t *slot = &reg->slots[tok.slot];
    if (slot->occupied == 0u || slot->gen != tok.gen) {
        return NULL;
    }
    return slot;
}

static inline bool tr_priv_ipc_registry_register(
    tr_priv_ipc_registry_t *reg, int32_t fd, uint32_t peer_uid,
    bool uid_authorized, tr_priv_ipc_client_token_t *out_tok) {
    if (out_tok) {
        out_tok->slot = 0u;
        out_tok->gen = 0u;
    }
    if (!reg || !out_tok || fd < 0 || reg->stopped != 0u || !uid_authorized) return false;
    if (reg->next_gen == 0u || reg->next_gen == UINT32_MAX) return false;
    uint32_t free_idx = TR_PRIV_IPC_MAX_CLIENTS;
    for (uint32_t i = 0u; i < TR_PRIV_IPC_MAX_CLIENTS; ++i) {
        if (reg->slots[i].occupied != 0u) {
            if (reg->slots[i].fd == fd) return false;
        } else if (free_idx == TR_PRIV_IPC_MAX_CLIENTS) {
            free_idx = i;
        }
    }
    if (free_idx >= TR_PRIV_IPC_MAX_CLIENTS) return false;
    uint32_t gen = reg->next_gen;
    reg->next_gen = gen + 1u;
    tr_priv_ipc_slot_t *slot = &reg->slots[free_idx];
    slot->fd = fd;
    slot->peer_uid = peer_uid;
    slot->gen = gen;
    slot->occupied = 1u;
    slot->revoked = 0u;
    slot->holding_input = 0u;
    slot->release_pending = 0u;
    out_tok->slot = free_idx;
    out_tok->gen = gen;
    return true;
}

static inline bool tr_priv_ipc_registry_is_active(
    const tr_priv_ipc_registry_t *reg, tr_priv_ipc_client_token_t tok) {
    if (!reg || reg->stopped != 0u || tok.gen == 0u || tok.slot >= TR_PRIV_IPC_MAX_CLIENTS) {
        return false;
    }
    const tr_priv_ipc_slot_t *slot = &reg->slots[tok.slot];
    return slot->occupied != 0u && slot->gen == tok.gen && slot->revoked == 0u;
}

static inline bool tr_priv_ipc_registry_check_and_mark(
    tr_priv_ipc_registry_t *reg, tr_priv_ipc_client_token_t tok,
    bool uid_authorized, uint8_t opcode) {
    if (opcode != TR_PRIV_IPC_OP_FORWARD && opcode != TR_PRIV_IPC_OP_RELEASE) return false;
    tr_priv_ipc_slot_t *slot = tr_priv_ipc_registry_find_slot(reg, tok);
    if (!slot) return false;
    if (reg->stopped != 0u || slot->revoked != 0u || !uid_authorized) {
        slot->revoked = 1u;
        if (slot->holding_input != 0u) slot->release_pending = 1u;
        return false;
    }
    if (opcode == TR_PRIV_IPC_OP_FORWARD) {
        slot->holding_input = 1u;
    }
    return true;
}

static inline bool tr_priv_ipc_registry_slot_active_uid(
    const tr_priv_ipc_registry_t *reg, uint32_t slot_idx, uint32_t *out_uid) {
    if (!reg || !out_uid || slot_idx >= TR_PRIV_IPC_MAX_CLIENTS) return false;
    const tr_priv_ipc_slot_t *slot = &reg->slots[slot_idx];
    if (slot->occupied == 0u || slot->revoked != 0u) return false;
    *out_uid = slot->peer_uid;
    return true;
}

static inline bool tr_priv_ipc_registry_revoke_slot(
    tr_priv_ipc_registry_t *reg, uint32_t slot_idx, int32_t *out_fd) {
    if (out_fd) *out_fd = -1;
    if (!reg || !out_fd || slot_idx >= TR_PRIV_IPC_MAX_CLIENTS) return false;
    tr_priv_ipc_slot_t *slot = &reg->slots[slot_idx];
    if (slot->occupied == 0u || slot->revoked != 0u) return false;
    slot->revoked = 1u;
    if (slot->holding_input != 0u) slot->release_pending = 1u;
    *out_fd = slot->fd;
    return true;
}

static inline size_t tr_priv_ipc_registry_revoke_for_console(
    tr_priv_ipc_registry_t *reg, uint32_t console_uid, bool has_console_user,
    int32_t *out_fds, size_t out_cap) {
    if (!reg || (out_cap > 0u && !out_fds)) return 0u;
    size_t count = 0u;
    for (uint32_t i = 0u; i < TR_PRIV_IPC_MAX_CLIENTS; ++i) {
        uint32_t uid = 0u;
        if (tr_priv_ipc_registry_slot_active_uid(reg, i, &uid) &&
            !tr_priv_ipc_uid_authorized(uid, console_uid, has_console_user)) {
            int32_t fd = -1;
            if (tr_priv_ipc_registry_revoke_slot(reg, i, &fd)) {
                if (count < out_cap) out_fds[count] = fd;
                count += 1u;
            }
        }
    }
    return count;
}

static inline size_t tr_priv_ipc_registry_stop_all(
    tr_priv_ipc_registry_t *reg, int32_t *out_fds, size_t out_cap) {
    if (!reg || (out_cap > 0u && !out_fds)) return 0u;
    reg->stopped = 1u;
    size_t count = 0u;
    for (uint32_t i = 0u; i < TR_PRIV_IPC_MAX_CLIENTS; ++i) {
        int32_t fd = -1;
        if (tr_priv_ipc_registry_revoke_slot(reg, i, &fd)) {
            if (count < out_cap) out_fds[count] = fd;
            count += 1u;
        }
    }
    return count;
}

static inline bool tr_priv_ipc_registry_finish(
    tr_priv_ipc_registry_t *reg, tr_priv_ipc_client_token_t tok,
    bool *out_must_release_all) {
    if (out_must_release_all) *out_must_release_all = false;
    if (!out_must_release_all) return false;
    tr_priv_ipc_slot_t *slot = tr_priv_ipc_registry_find_slot(reg, tok);
    if (!slot) return false;
    *out_must_release_all = (slot->holding_input != 0u || slot->release_pending != 0u);
    slot->fd = -1;
    slot->peer_uid = 0u;
    slot->gen = 0u;
    slot->occupied = 0u;
    slot->revoked = 0u;
    slot->holding_input = 0u;
    slot->release_pending = 0u;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif
