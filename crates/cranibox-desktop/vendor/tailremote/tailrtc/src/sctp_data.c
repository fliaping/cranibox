#include "sctp_internal.h"

#include <string.h>

static void sctp_advance_in_ssn(tailrtc_sctp_t *sctp, uint16_t stream_id, uint16_t completed_ssn)
{
    uint16_t *cur = &sctp->in_ssn[stream_id % SCTP_MAX_STREAMS];
    uint16_t next = (uint16_t)(completed_ssn + 1u);
    if ((int16_t)(next - *cur) > 0) {
        *cur = next;
    }
}

static int sctp_received(const tailrtc_sctp_t *sctp, uint32_t tsn)
{
    return sctp->rx_received[(uint16_t)tsn >> 3] & (1u << (tsn & 7u));
}

static uint32_t sctp_skip_run(const tailrtc_sctp_t *sctp, uint32_t d, uint32_t span, int present)
{
    while (d <= span) {
        uint32_t tsn = sctp->peer_cum_tsn + d;
        uint8_t bits = sctp->rx_received[(uint16_t)tsn >> 3];
        if (bits == (present ? 0xffu : 0u)) {
            d += 8u - (tsn & 7u);
        } else if (!!sctp_received(sctp, tsn) == present) {
            d++;
        } else {
            break;
        }
    }
    return d;
}

void sctp_send_sack(tailrtc_sctp_t *sctp)
{
    if (!sctp->has_peer_tsn || sctp->state != SCTP_STATE_ESTABLISHED) {
        return;
    }
    uint8_t chunk[1200 - 12];
    uint16_t dup_count = (uint16_t)sctp->dup_tsn_count;
    uint16_t gap_count = 0;
    size_t off = 16u;
    uint32_t span = sctp->rx_ooo_count ? sctp->rx_high_tsn - sctp->peer_cum_tsn : 0;
    for (uint32_t d = 2; d <= span && off + 4u + dup_count * 4u <= sizeof(chunk);) {
        d = sctp_skip_run(sctp, d, span, 0);
        if (d > span) break;
        sctp_wr_be16(chunk + off, (uint16_t)d);
        d = sctp_skip_run(sctp, d, span, 1);
        sctp_wr_be16(chunk + off + 2u, (uint16_t)(d - 1u));
        gap_count++;
        off += 4u;
    }
    size_t clen = off + dup_count * 4u;
    chunk[0] = SCTP_CHUNK_SACK;
    chunk[1] = 0u;
    sctp_wr_be16(chunk + 2, (uint16_t)clen);
    sctp_wr_be32(chunk + 4, sctp->peer_cum_tsn);
    uint32_t rwnd = sctp->rx_buffered < SCTP_RX_RWND ? SCTP_RX_RWND - sctp->rx_buffered : 0;
    if (rwnd > UINT16_MAX - span) rwnd = UINT16_MAX - span;
    sctp_wr_be32(chunk + 8, rwnd);
    sctp_wr_be16(chunk + 12, gap_count);
    sctp_wr_be16(chunk + 14, dup_count);
    for (uint16_t i = 0; i < dup_count; i++) {
        sctp_wr_be32(chunk + off, sctp->dup_tsns[i]);
        off += 4u;
    }

    sctp->dup_tsn_count = 0;
    sctp->rx_unacked_pkts = 0;
    sctp->sack_pending = 0;
    sctp->sack_now = 0;
    (void)sctp_send_raw_packet(sctp, sctp->peer_vtag, chunk, clen);
}

void sctp_request_sack(tailrtc_sctp_t *sctp)
{
    if (sctp->in_feed) {
        sctp->sack_now = 1;
    } else {
        sctp_send_sack(sctp);
    }
}

int sctp_send_data_chunk(tailrtc_sctp_t *sctp, const sctp_tx_chunk_t *c)
{
    uint8_t chunk[16 + SCTP_MAX_CHUNK_PAYLOAD + 4];
    size_t clen = 16u + (size_t)c->len;
    size_t padded = (clen + 3u) & ~3u;
    memset(chunk + clen, 0, padded - clen);

    chunk[0] = SCTP_CHUNK_DATA;
    chunk[1] = c->flags;
    sctp_wr_be16(chunk + 2, (uint16_t)clen);
    sctp_wr_be32(chunk + 4, c->tsn);
    sctp_wr_be16(chunk + 8, c->stream_id);
    sctp_wr_be16(chunk + 10, c->stream_seq);
    sctp_wr_be32(chunk + 12, c->ppid);
    if (c->len > 0) {
        memcpy(chunk + 16, c->data, c->len);
    }
    return sctp_send_raw_packet(sctp, sctp->peer_vtag, chunk, padded);
}

void sctp_flush_tx(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED) {
        return;
    }

    uint32_t limit = sctp->cwnd;
    if (sctp->peer_a_rwnd < limit) {
        limit = sctp->peer_a_rwnd;
    }

    while (sctp->tx_next_send != sctp->tx_head) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_next_send & SCTP_TX_MASK];
        if (sctp->peer_a_rwnd == 0u) {
            /* RFC 9260 §6.1: zero-window probe — allow at most 1 packet in flight */
            if (sctp->flight_bytes > 0u) {
                break;
            }
        } else if (sctp->flight_bytes > 0u && sctp->flight_bytes + c->len > limit) {
            break;
        }
        int rc = sctp_send_data_chunk(sctp, c);
        if (rc <= 0) {
            break;
        }
        c->sent = 1u;
        c->send_ms = now_ms;
        sctp->flight_bytes += c->len;
        sctp->tx_next_send++;
        if (!sctp->t3_active) {
            sctp->t3_active = 1;
            sctp->t3_expire_ms = now_ms + sctp->rto_ms;
        }
        if (sctp->peer_a_rwnd == 0u) {
            break; /* sent the single zero-window probe */
        }
    }
}

static sctp_tx_chunk_t *sctp_alloc_tx_chunk(tailrtc_sctp_t *sctp,
                                            uint16_t stream_id,
                                            uint16_t ssn,
                                            uint32_t ppid,
                                            uint16_t clen,
                                            uint8_t flags)
{
    sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_head & SCTP_TX_MASK];
    c->tsn = sctp->next_tsn++;
    c->ppid = ppid;
    c->stream_id = stream_id;
    c->stream_seq = ssn;
    c->len = clen;
    c->flags = flags;
    c->sent = 0u;
    c->sacked = 0u;
    c->miss_indications = 0u;
    c->send_ms = 0u;
    sctp->tx_head++;
    return c;
}

int sctp_enqueue_chunks(tailrtc_sctp_t *sctp,
                        uint16_t stream_id,
                        uint32_t ppid,
                        const uint8_t *data,
                        size_t len,
                        uint64_t now_ms)
{
    if (len > TAILRTC_SCTP_MAX_MSG_SIZE) {
        return -1;
    }
    uint8_t zero_byte = 0u;
    if (len == 0) {
        /* RFC 8831 §6.6: empty DataChannel message uses 1 zero byte with PPID 56/57 */
        data = &zero_byte;
        len = 1u;
        if (ppid == SCTP_PPID_STRING) {
            ppid = SCTP_PPID_STRING_EMPTY;
        } else if (ppid == SCTP_PPID_BINARY) {
            ppid = SCTP_PPID_BINARY_EMPTY;
        }
    }

    uint32_t n_chunks = (uint32_t)((len + SCTP_MAX_CHUNK_PAYLOAD - 1u) / SCTP_MAX_CHUNK_PAYLOAD);
    uint32_t used = sctp->tx_head - sctp->tx_tail;
    if (used + n_chunks > SCTP_TX_WINDOW) {
        return -2; /* ring temporarily full */
    }

    uint16_t ssn = sctp->out_ssn[stream_id % SCTP_MAX_STREAMS]++;
    size_t off = 0;
    for (uint32_t i = 0; i < n_chunks; i++) {
        size_t rem = len - off;
        size_t clen = rem > SCTP_MAX_CHUNK_PAYLOAD ? SCTP_MAX_CHUNK_PAYLOAD : rem;
        uint8_t flags = (uint8_t)((i == 0u ? SCTP_DATA_FLAG_B : 0u) |
                                  (i + 1u == n_chunks ? SCTP_DATA_FLAG_E : 0u));
        sctp_tx_chunk_t *c = sctp_alloc_tx_chunk(sctp, stream_id, ssn, ppid, (uint16_t)clen, flags);
        memcpy(c->data, data + off, clen);
        off += clen;
    }

    sctp_flush_tx(sctp, now_ms);
    return 0;
}

void sctp_drain_user_queue(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED) {
        return;
    }

    for (;;) {
        sctp_tx_msg_desc_t desc;
        tailrtc_mutex_lock(&sctp->tx_msg_lock);
        if (sctp->tx_msg_tail == sctp->tx_msg_head) {
            tailrtc_mutex_unlock(&sctp->tx_msg_lock);
            break;
        }
        desc = sctp->tx_msgs[sctp->tx_msg_tail % SCTP_TX_MSG_RING_CAP];

        uint32_t eff_len = desc.len == 0u ? 1u : desc.len;
        uint32_t n_chunks = (eff_len + SCTP_MAX_CHUNK_PAYLOAD - 1u) / SCTP_MAX_CHUNK_PAYLOAD;
        uint32_t used = sctp->tx_head - sctp->tx_tail;
        if (used + n_chunks > SCTP_TX_WINDOW) {
            tailrtc_mutex_unlock(&sctp->tx_msg_lock);
            break;
        }

        /* Copy directly from circular buffer into chunk ring while holding lock */
        uint16_t ssn = sctp->out_ssn[desc.stream_id % SCTP_MAX_STREAMS]++;
        uint32_t ppid = desc.ppid;
        if (desc.len == 0u) {
            uint32_t empty_ppid = (ppid == SCTP_PPID_STRING) ? SCTP_PPID_STRING_EMPTY : ppid;
            sctp_tx_chunk_t *c = sctp_alloc_tx_chunk(
                sctp, desc.stream_id, ssn, empty_ppid, 1u, SCTP_DATA_FLAG_B | SCTP_DATA_FLAG_E);
            c->data[0] = 0u;
        } else {
            uint32_t off = 0u;
            for (uint32_t i = 0u; i < n_chunks; i++) {
                uint32_t rem = desc.len - off;
                uint32_t clen = rem > SCTP_MAX_CHUNK_PAYLOAD ? SCTP_MAX_CHUNK_PAYLOAD : rem;
                uint8_t flags = (uint8_t)((i == 0u ? SCTP_DATA_FLAG_B : 0u) |
                                          (i + 1u == n_chunks ? SCTP_DATA_FLAG_E : 0u));
                sctp_tx_chunk_t *c = sctp_alloc_tx_chunk(
                    sctp, desc.stream_id, ssn, ppid, (uint16_t)clen, flags);

                uint32_t bpos = (desc.buf_offset + off) % SCTP_TX_MSG_BUF_CAP;
                uint32_t first = SCTP_TX_MSG_BUF_CAP - bpos;
                if (first >= clen) {
                    memcpy(c->data, sctp->tx_msg_buf + bpos, clen);
                } else {
                    memcpy(c->data, sctp->tx_msg_buf + bpos, first);
                    memcpy(c->data + first, sctp->tx_msg_buf, clen - first);
                }
                off += clen;
            }
        }

        sctp->tx_buf_tail += desc.len;
        sctp->tx_msg_tail++;
        tailrtc_mutex_unlock(&sctp->tx_msg_lock);

        sctp_flush_tx(sctp, now_ms);
    }
}

static void sctp_dispatch_message(tailrtc_sctp_t *sctp,
                                  uint16_t stream_id,
                                  uint32_t ppid,
                                  const uint8_t *data,
                                  size_t len,
                                  uint64_t now_ms)
{
    if (ppid == SCTP_PPID_DCEP) {
        if (len >= 12u && data[0] == DCEP_TYPE_OPEN) {
            uint16_t label_len = sctp_rd_be16(data + 8u);
            uint16_t proto_len = sctp_rd_be16(data + 10u);
            if (12u + (size_t)label_len + (size_t)proto_len <= len) {
                char label[128];
                size_t copy_n = label_len < (sizeof(label) - 1u) ? label_len : (sizeof(label) - 1u);
                memcpy(label, data + 12u, copy_n);
                label[copy_n] = '\0';

                if (stream_id < SCTP_MAX_STREAMS) {
                    if (strcmp(label, "input") == 0 || strcmp(label, "mouse") == 0) {
                        sctp->bulk_streams &= ~(UINT64_C(1) << stream_id);
                    } else {
                        sctp->bulk_streams |= UINT64_C(1) << stream_id;
                    }
                }
                if (strcmp(label, "mouse") != 0) {
                    if (!atomic_load_explicit(&sctp->dc_open_atomic, memory_order_acquire) ||
                        strcmp(label, "input") == 0) {
                        atomic_store_explicit(&sctp->dc_stream_id_atomic, stream_id, memory_order_release);
                    }
                    atomic_store_explicit(&sctp->dc_open_atomic, 1, memory_order_release);
                }

                uint8_t ack = DCEP_TYPE_ACK;
                (void)sctp_enqueue_chunks(sctp, stream_id, SCTP_PPID_DCEP, &ack, 1u, now_ms);

                if (sctp->cfg.on_dc_open) {
                    sctp->cfg.on_dc_open(sctp->cfg.cb_ctx, stream_id, label);
                }
            }
        } else if (len >= 1u && data[0] == DCEP_TYPE_ACK) {
            if (!atomic_load_explicit(&sctp->dc_open_atomic, memory_order_acquire)) {
                atomic_store_explicit(&sctp->dc_stream_id_atomic, stream_id, memory_order_release);
            }
            atomic_store_explicit(&sctp->dc_open_atomic, 1, memory_order_release);
        }
        return;
    }

    if (ppid == SCTP_PPID_STRING || ppid == SCTP_PPID_BINARY) {
        if (sctp->cfg.on_dc_message) {
            sctp->cfg.on_dc_message(sctp->cfg.cb_ctx, stream_id, ppid, data, len);
        }
    } else if (ppid == SCTP_PPID_STRING_EMPTY || ppid == SCTP_PPID_BINARY_EMPTY) {
        if (sctp->cfg.on_dc_message) {
            sctp->cfg.on_dc_message(sctp->cfg.cb_ctx, stream_id, ppid, (const uint8_t *)"", 0u);
        }
    }
}

static void sctp_deliver_ordered_chunk(tailrtc_sctp_t *sctp,
                                       uint16_t stream_id,
                                       uint16_t stream_seq,
                                       uint32_t ppid,
                                       uint8_t flags,
                                       const uint8_t *payload,
                                       size_t payload_len,
                                       uint64_t now_ms)
{
    int is_u = (flags & SCTP_DATA_FLAG_U) != 0;
    int is_b = (flags & SCTP_DATA_FLAG_B) != 0;
    int is_e = (flags & SCTP_DATA_FLAG_E) != 0;

    if (is_b && is_e) {
        /* Fast path: unfragmented single-chunk message */
        if (!is_u) {
            sctp_advance_in_ssn(sctp, stream_id, stream_seq);
        }
        sctp_dispatch_message(sctp, stream_id, ppid, payload, payload_len, now_ms);
        return;
    }

    if (is_b) {
        sctp->rx_msg_in_progress = 1;
        sctp->rx_msg_stream_id = stream_id;
        sctp->rx_msg_stream_seq = stream_seq;
        sctp->rx_msg_ppid = ppid;
        sctp->rx_msg_len = 0u;
    } else if (!sctp->rx_msg_in_progress ||
               stream_id != sctp->rx_msg_stream_id ||
               (!is_u && stream_seq != sctp->rx_msg_stream_seq)) {
        sctp->rx_msg_in_progress = 0;
        sctp->rx_msg_len = 0u;
        return;
    }
    if (sctp->rx_msg_len + payload_len > TAILRTC_SCTP_MAX_MSG_SIZE) {
        sctp->rx_msg_in_progress = 0;
        sctp->rx_msg_len = 0u;
        return;
    }
    if (payload_len > 0) {
        memcpy(sctp->rx_msg_buf + sctp->rx_msg_len, payload, payload_len);
        sctp->rx_msg_len += payload_len;
    }

    if (is_e) {
        size_t total = sctp->rx_msg_len;
        uint16_t sid = sctp->rx_msg_stream_id;
        uint16_t sseq = sctp->rx_msg_stream_seq;
        uint32_t mppid = sctp->rx_msg_ppid;
        sctp->rx_msg_in_progress = 0;
        sctp->rx_msg_len = 0u;
        if (!is_u) {
            sctp_advance_in_ssn(sctp, sid, sseq);
        }
        sctp_dispatch_message(sctp, sid, mppid, sctp->rx_msg_buf, total, now_ms);
    }
}

/* Packed records in TSN order. Delivered chunks keep only their receipt bit. */
static int sctp_buffer_chunk(tailrtc_sctp_t *sctp, sctp_rx_ooo_t record, const uint8_t *payload)
{
    size_t size = sizeof(record) + record.len;
    if (size > sizeof(sctp->rx_ooo) - sctp->rx_used) return 0;
    size_t pos = sctp->rx_used;
    if (sctp->rx_ooo_count && sctp_tsn_lt(record.tsn, sctp->rx_high_tsn)) {
        pos = 0;
        while (pos < sctp->rx_used) {
            sctp_rx_ooo_t next;
            memcpy(&next, sctp->rx_ooo + pos, sizeof(next));
            if (sctp_tsn_lt(record.tsn, next.tsn)) break;
            pos += sizeof(next) + next.len;
        }
        memmove(sctp->rx_ooo + pos + size, sctp->rx_ooo + pos, sctp->rx_used - pos);
    }
    memcpy(sctp->rx_ooo + pos, &record, sizeof(record));
    memcpy(sctp->rx_ooo + pos + sizeof(record), payload, record.len);
    sctp->rx_used += (uint32_t)size;
    sctp->rx_buffered += record.len;
    return 1;
}

static void sctp_release_stream_ooo(tailrtc_sctp_t *sctp, uint16_t stream_id, uint64_t now_ms)
{
    if (stream_id >= SCTP_MAX_STREAMS || sctp->rx_msg_in_progress) return;
    uint32_t out = 0;
    for (uint32_t pos = 0; pos < sctp->rx_used;) {
        sctp_rx_ooo_t r;
        memcpy(&r, sctp->rx_ooo + pos, sizeof(r));
        uint32_t size = (uint32_t)sizeof(r) + r.len;
        if (r.stream_id == stream_id && r.stream_seq == sctp->in_ssn[stream_id] &&
            (r.flags & 7u) == (SCTP_DATA_FLAG_B | SCTP_DATA_FLAG_E)) {
            sctp->in_ssn[stream_id]++;
            sctp->rx_buffered -= r.len;
            sctp_dispatch_message(sctp, stream_id, r.ppid, sctp->rx_ooo + pos + sizeof(r), r.len, now_ms);
        } else {
            if (out != pos) memmove(sctp->rx_ooo + out, sctp->rx_ooo + pos, size);
            out += size;
        }
        pos += size;
    }
    sctp->rx_used = out;
}

static void sctp_drain_rx_ooo(tailrtc_sctp_t *sctp, uint32_t forward, uint64_t now_ms)
{
    uint64_t ordered_streams = 0;
    uint32_t pos = 0;
    while (sctp->rx_ooo_count) {
        uint32_t tsn = sctp->peer_cum_tsn + 1u;
        if (!sctp_received(sctp, tsn)) {
            if (sctp_tsn_gt(tsn, forward)) break;
            sctp->rx_msg_in_progress = 0;
            sctp->rx_msg_len = 0;
        } else {
            sctp->rx_received[(uint16_t)tsn >> 3] &= (uint8_t)~(1u << (tsn & 7u));
            sctp->rx_ooo_count--;
            if (pos < sctp->rx_used) {
                sctp_rx_ooo_t r;
                memcpy(&r, sctp->rx_ooo + pos, sizeof(r));
                if (r.tsn == tsn) {
                    sctp_deliver_ordered_chunk(sctp, r.stream_id, r.stream_seq, r.ppid, r.flags,
                                               sctp->rx_ooo + pos + sizeof(r), r.len, now_ms);
                    pos += (uint32_t)sizeof(r) + r.len;
                    sctp->rx_buffered -= r.len;
                    if (!(r.flags & SCTP_DATA_FLAG_U) && r.stream_id < SCTP_MAX_STREAMS)
                        ordered_streams |= UINT64_C(1) << r.stream_id;
                }
            }
        }
        sctp->peer_cum_tsn = tsn;
    }
    if (sctp_tsn_gt(forward, sctp->peer_cum_tsn)) {
        sctp->peer_cum_tsn = forward;
        sctp->rx_msg_in_progress = 0;
        sctp->rx_msg_len = 0;
    }
    if (pos) {
        sctp->rx_used -= pos;
        memmove(sctp->rx_ooo, sctp->rx_ooo + pos, sctp->rx_used);
    }
    for (uint16_t sid = 0; ordered_streams; sid++) {
        if (ordered_streams & (UINT64_C(1) << sid)) {
            ordered_streams &= ~(UINT64_C(1) << sid);
            sctp_release_stream_ooo(sctp, sid, now_ms);
        }
    }
}

void sctp_handle_data(tailrtc_sctp_t *sctp,
                      uint8_t flags,
                      const uint8_t *body,
                      size_t body_len,
                      uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED || body_len < 12u) {
        return;
    }
    uint32_t tsn = sctp_rd_be32(body + 0);
    uint16_t stream_id = sctp_rd_be16(body + 4);
    uint16_t stream_seq = sctp_rd_be16(body + 6);
    uint32_t ppid = sctp_rd_be32(body + 8);
    const uint8_t *payload = body + 12u;
    size_t payload_len = body_len - 12u;

    if (!sctp->has_peer_tsn) {
        sctp->peer_cum_tsn = tsn - 1u;
        sctp->has_peer_tsn = 1;
    }

    uint32_t diff = tsn - sctp->peer_cum_tsn;
    if (sctp_tsn_le(tsn, sctp->peer_cum_tsn) || (diff <= UINT16_MAX && sctp_received(sctp, tsn))) {
        /* Duplicate TSN */
        if (sctp->dup_tsn_count < 8u) {
            sctp->dup_tsns[sctp->dup_tsn_count++] = tsn;
        }
        sctp_request_sack(sctp);
        return;
    }

    if (diff == 1u) {
        sctp->peer_cum_tsn = tsn;
        sctp_deliver_ordered_chunk(sctp, stream_id, stream_seq, ppid, flags,
                                   payload, payload_len, now_ms);
        /* Drain contiguous out-of-order buffered chunks */
        sctp_drain_rx_ooo(sctp, tsn, now_ms);
        if (!(flags & SCTP_DATA_FLAG_U) && stream_id < SCTP_MAX_STREAMS) {
            sctp_release_stream_ooo(sctp, stream_id, now_ms);
        }

        sctp->rx_unacked_pkts++;
        int is_bulk_stream = (stream_id < SCTP_MAX_STREAMS) &&
                             ((sctp->bulk_streams & (UINT64_C(1) << stream_id)) != 0u);
        int is_interactive = !is_bulk_stream && (flags & SCTP_DATA_FLAG_E) != 0u;
        if (sctp->rx_unacked_pkts >= 2u ||
            sctp->rx_ooo_count > 0u ||
            ppid == SCTP_PPID_DCEP ||
            is_interactive) {
            sctp_request_sack(sctp);
        } else if (!sctp->sack_pending) {
            sctp->sack_pending = 1;
            sctp->sack_expire_ms = now_ms + 20ULL;
        }
        return;
    }
    if (diff <= UINT16_MAX && payload_len > 0) {
        int unordered = flags & SCTP_DATA_FLAG_U;
        int complete = (flags & (SCTP_DATA_FLAG_B | SCTP_DATA_FLAG_E)) == (SCTP_DATA_FLAG_B | SCTP_DATA_FLAG_E);
        int immediate = complete && (unordered || (!sctp->rx_msg_in_progress &&
                        stream_id < SCTP_MAX_STREAMS && stream_seq == sctp->in_ssn[stream_id]));
        sctp_rx_ooo_t record = {tsn, ppid, stream_id, stream_seq, (uint16_t)payload_len, flags, 0};
        if (immediate || sctp_buffer_chunk(sctp, record, payload)) {
            if (!sctp->rx_ooo_count || sctp_tsn_gt(tsn, sctp->rx_high_tsn)) sctp->rx_high_tsn = tsn;
            sctp->rx_ooo_count++;
            sctp->rx_received[(uint16_t)tsn >> 3] |= (uint8_t)(1u << (tsn & 7u));
            if (immediate) {
                sctp_deliver_ordered_chunk(sctp, stream_id, stream_seq, ppid, flags, payload, payload_len, now_ms);
                if (!unordered) sctp_release_stream_ooo(sctp, stream_id, now_ms);
            }
        }
    }
    sctp_request_sack(sctp);
}

void sctp_handle_forward_tsn(tailrtc_sctp_t *sctp,
                             const uint8_t *body,
                             size_t body_len,
                             uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED || body_len < 4u) {
        return;
    }
    uint32_t new_cum_tsn = sctp_rd_be32(body + 0u);
    if (!sctp->has_peer_tsn) {
        sctp->peer_cum_tsn = new_cum_tsn;
        sctp->has_peer_tsn = 1;
        sctp_request_sack(sctp);
        return;
    }

    if (sctp_tsn_gt(new_cum_tsn, sctp->peer_cum_tsn)) {
        if (sctp->rx_msg_in_progress) {
            sctp->rx_msg_in_progress = 0;
            sctp->rx_msg_len = 0u;
        }
        sctp_drain_rx_ooo(sctp, new_cum_tsn, now_ms);

        /* Advance per-stream in_ssn for any skipped ordered streams (RFC 3758 §3.6) */
        for (size_t off = 4u; off + 4u <= body_len; off += 4u) {
            uint16_t sid = sctp_rd_be16(body + off);
            uint16_t sseq = sctp_rd_be16(body + off + 2u);
            sctp_advance_in_ssn(sctp, sid, sseq);
            sctp_release_stream_ooo(sctp, sid, now_ms);
        }
    }

    sctp_request_sack(sctp);
}

void sctp_handle_sack(tailrtc_sctp_t *sctp,
                      const uint8_t *body,
                      size_t body_len,
                      uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED || body_len < 12u) {
        return;
    }
    uint32_t cum_tsn = sctp_rd_be32(body + 0);
    uint32_t a_rwnd = sctp_rd_be32(body + 4);
    uint16_t num_gaps = sctp_rd_be16(body + 8);
    if (12u + (size_t)num_gaps * 4u > body_len) {
        return;
    }

    /* Ignore stale SACKs whose cumulative TSN is behind our already-acked tail */
    if (sctp->tx_tail != sctp->tx_next_send) {
        uint32_t last_cum_acked = sctp->tx_chunks[sctp->tx_tail & SCTP_TX_MASK].tsn - 1u;
        if (sctp_tsn_lt(cum_tsn, last_cum_acked)) {
            return;
        }
    }

    sctp->peer_a_rwnd = a_rwnd;

    /* Advance cumulative ack tail */
    uint32_t newly_acked_bytes = 0u;
    int cum_advanced = 0;
    while (sctp->tx_tail != sctp->tx_next_send) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_tail & SCTP_TX_MASK];
        if (!sctp_tsn_le(c->tsn, cum_tsn)) {
            break;
        }
        if (c->sent && !c->sacked) {
            if (sctp->flight_bytes >= c->len) {
                sctp->flight_bytes -= c->len;
            } else {
                sctp->flight_bytes = 0u;
            }
            newly_acked_bytes += c->len;
        }
        sctp->tx_tail++;
        cum_advanced = 1;
    }

    /* RFC 9260 §6.2: mark previously gap-acked slots as pending re-confirmation (2)
     * so any TSN withdrawn (reneged) by the peer is cleared back to sacked = 0. */
    for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send; idx++) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
        if (c->sacked == 1u) {
            c->sacked = 2u;
        }
    }

    /* Apply new SACK gap ACK blocks */
    uint32_t highest_gap_tsn = cum_tsn;
    for (uint16_t g = 0; g < num_gaps; g++) {
        uint16_t gstart = sctp_rd_be16(body + 12u + (size_t)g * 4u);
        uint16_t gend = sctp_rd_be16(body + 14u + (size_t)g * 4u);
        if (gstart == 0 || gend < gstart) {
            continue;
        }
        uint32_t lo = cum_tsn + gstart;
        uint32_t hi = cum_tsn + gend;
        if (sctp_tsn_lt(highest_gap_tsn, hi)) {
            highest_gap_tsn = hi;
        }
        for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send; idx++) {
            sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
            if (sctp_tsn_le(lo, c->tsn) && sctp_tsn_le(c->tsn, hi)) {
                if (c->sacked == 0u) {
                    if (sctp->flight_bytes >= c->len) {
                        sctp->flight_bytes -= c->len;
                    } else {
                        sctp->flight_bytes = 0u;
                    }
                    newly_acked_bytes += c->len;
                }
                c->sacked = 1u;
            }
        }
    }

    /* Any slot still at sacked == 2 was reneged by peer: clear sacked & restore flight_bytes */
    int reneged = 0;
    for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send; idx++) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
        if (c->sacked == 2u) {
            c->sacked = 0u;
            sctp->flight_bytes += c->len;
            reneged = 1;
        }
    }
    if (reneged && !sctp->t3_active && sctp->tx_tail != sctp->tx_next_send) {
        sctp->t3_active = 1;
        sctp->t3_expire_ms = now_ms + sctp->rto_ms;
    }

    if (num_gaps > 0) {
        int fast_rtx_budget = 8;
        for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send && fast_rtx_budget > 0; idx++) {
            sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
            if (!c->sacked && sctp_tsn_lt(c->tsn, highest_gap_tsn)) {
                c->miss_indications++;
                if (c->miss_indications == 3u) {
                    (void)sctp_send_data_chunk(sctp, c);
                    c->send_ms = now_ms;
                    fast_rtx_budget--;
                }
            }
        }
    }

    /* Grow cwnd on acked bytes */
    if (newly_acked_bytes > 0) {
        if (sctp->cwnd < sctp->ssthresh) {
            sctp->cwnd += newly_acked_bytes;
        } else {
            sctp->cwnd += SCTP_MAX_CHUNK_PAYLOAD;
        }
        if (sctp->cwnd > SCTP_DEFAULT_RWND) {
            sctp->cwnd = SCTP_DEFAULT_RWND;
        }
    }

    if (sctp->tx_tail == sctp->tx_next_send) {
        sctp->t3_active = 0;
        sctp->rto_ms = 200ULL;
    } else if (cum_advanced) {
        sctp->rto_ms = 200ULL;
        sctp->t3_active = 1;
        sctp->t3_expire_ms = now_ms + sctp->rto_ms;
    }

    sctp_drain_user_queue(sctp, now_ms);
    sctp_flush_tx(sctp, now_ms);
}
