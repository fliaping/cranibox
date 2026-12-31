#ifndef TAILRTC_HELLO_H
#define TAILRTC_HELLO_H

/* Returns: 0 = not a fragmented ClientHello (process normally),
 *          1 = fragment(s) buffered (need more fragments),
 *          2 = full ClientHello reassembled into (*state)->record (ready to step). */
static int dtls_try_reassemble_client_hello(dtls_ch_reasm_t **state,
                                            const uint8_t *buf,
                                            size_t len)
{
    if (len < DTLS_REC_HDR_LEN + DTLS_HS_HDR_LEN) {
        return 0;
    }

    int handled_any = 0;
    size_t off = 0;
    while (off + DTLS_REC_HDR_LEN <= len) {
        const uint8_t *rec = buf + off;
        uint16_t rec_len = (uint16_t)(((uint16_t)rec[11] << 8) | rec[12]);
        if ((size_t)DTLS_REC_HDR_LEN + rec_len > len - off) {
            return handled_any ? 1 : 0;
        }
        uint16_t epoch = (uint16_t)(((uint16_t)rec[3] << 8) | rec[4]);
        if (rec[0] != 0x16u || epoch != 0u || rec_len < DTLS_HS_HDR_LEN) {
            return handled_any ? 1 : 0;
        }

        /* Walk handshake messages/fragments inside this DTLS record */
        size_t hs_off = DTLS_REC_HDR_LEN;
        size_t rec_end = (size_t)DTLS_REC_HDR_LEN + rec_len;
        while (hs_off + DTLS_HS_HDR_LEN <= rec_end) {
            const uint8_t *hs = rec + hs_off;
            if (hs[0] != 0x01u) {
                return handled_any ? 1 : 0;
            }
            uint32_t total_len = ((uint32_t)hs[1] << 16) | ((uint32_t)hs[2] << 8) | hs[3];
            uint16_t msg_seq   = (uint16_t)(((uint16_t)hs[4] << 8) | hs[5]);
            uint32_t frag_off  = ((uint32_t)hs[6] << 16) | ((uint32_t)hs[7] << 8) | hs[8];
            uint32_t frag_len  = ((uint32_t)hs[9] << 16) | ((uint32_t)hs[10] << 8) | hs[11];

            if (frag_off == 0u && frag_len == total_len) {
                return handled_any ? 1 : 0;
            }
            handled_any = 1;
            if (total_len == 0u || total_len > DTLS_CH_REASM_MAX ||
                DTLS_HS_HDR_LEN + frag_len > rec_end - hs_off ||
                frag_off > total_len || frag_len > total_len - frag_off) {
                return 1; /* Malformed fragment: ignore without poisoning Mbed TLS */
            }

            uint64_t rec_seq = ((uint64_t)rec[5] << 40) | ((uint64_t)rec[6] << 32) |
                               ((uint64_t)rec[7] << 24) | ((uint64_t)rec[8] << 16) |
                               ((uint64_t)rec[9] << 8)  | (uint64_t)rec[10];

            dtls_ch_reasm_t *ch = *state;
            if (!ch) {
                ch = calloc(1, sizeof(*ch));
                if (!ch) return 1;
                *state = ch;
                ch->msg_seq = msg_seq;
                ch->total_len = total_len;
                ch->min_rec_seq = rec_seq;
            } else if (ch->ready || ch->msg_seq != msg_seq || ch->total_len != total_len) {
                memset(ch, 0, sizeof(*ch));
                ch->msg_seq = msg_seq;
                ch->total_len = total_len;
                ch->min_rec_seq = rec_seq;
            } else if (rec_seq < ch->min_rec_seq) {
                ch->min_rec_seq = rec_seq;
            }

            memcpy(ch->record + DTLS_REC_HDR_LEN + DTLS_HS_HDR_LEN + frag_off,
                   hs + DTLS_HS_HDR_LEN, frag_len);
            for (uint32_t i = frag_off; i < frag_off + frag_len; i++) {
                uint8_t mask = (uint8_t)(1u << (i & 7u));
                if ((ch->bitmap[i >> 3] & mask) == 0u) {
                    ch->bitmap[i >> 3] |= mask;
                    ch->received++;
                }
            }

            if (ch->received == ch->total_len) {
                uint16_t full_rec_len = (uint16_t)(DTLS_HS_HDR_LEN + total_len);
                memcpy(ch->record, rec, DTLS_REC_HDR_LEN);
                ch->record[5]  = (uint8_t)((ch->min_rec_seq >> 40) & 0xFFu);
                ch->record[6]  = (uint8_t)((ch->min_rec_seq >> 32) & 0xFFu);
                ch->record[7]  = (uint8_t)((ch->min_rec_seq >> 24) & 0xFFu);
                ch->record[8]  = (uint8_t)((ch->min_rec_seq >> 16) & 0xFFu);
                ch->record[9]  = (uint8_t)((ch->min_rec_seq >> 8)  & 0xFFu);
                ch->record[10] = (uint8_t)(ch->min_rec_seq & 0xFFu);
                ch->record[11] = (uint8_t)((full_rec_len >> 8) & 0xFFu);
                ch->record[12] = (uint8_t)(full_rec_len & 0xFFu);

                uint8_t *out_hs = ch->record + DTLS_REC_HDR_LEN;
                out_hs[0]  = 0x01u;
                out_hs[1]  = (uint8_t)((total_len >> 16) & 0xFFu);
                out_hs[2]  = (uint8_t)((total_len >> 8) & 0xFFu);
                out_hs[3]  = (uint8_t)(total_len & 0xFFu);
                out_hs[4]  = (uint8_t)((msg_seq >> 8) & 0xFFu);
                out_hs[5]  = (uint8_t)(msg_seq & 0xFFu);
                out_hs[6]  = 0u;
                out_hs[7]  = 0u;
                out_hs[8]  = 0u;
                out_hs[9]  = out_hs[1];
                out_hs[10] = out_hs[2];
                out_hs[11] = out_hs[3];

                ch->record_len = DTLS_REC_HDR_LEN + DTLS_HS_HDR_LEN + total_len;
                ch->ready = 1;
                return 2;
            }
            hs_off += DTLS_HS_HDR_LEN + frag_len;
        }
        off += (size_t)DTLS_REC_HDR_LEN + rec_len;
    }

    return handled_any ? 1 : 0;
}

#endif
