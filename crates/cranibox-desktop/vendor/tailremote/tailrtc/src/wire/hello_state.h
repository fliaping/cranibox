#ifndef TAILRTC_HELLO_STATE_H
#define TAILRTC_HELLO_STATE_H

#define DTLS_CH_REASM_MAX 8192u
#define DTLS_REC_HDR_LEN  13u
#define DTLS_HS_HDR_LEN   12u

/* Lazily allocated only while reassembling a fragmented DTLS ClientHello
 * (freed immediately once handed to Mbed TLS; 0 bytes steady-state overhead). */
typedef struct dtls_ch_reasm_s {
    int ready;
    uint16_t msg_seq;
    uint32_t total_len;
    uint32_t received;
    uint64_t min_rec_seq;
    size_t record_len;
    uint8_t bitmap[(DTLS_CH_REASM_MAX + 7u) / 8u];
    uint8_t record[DTLS_REC_HDR_LEN + DTLS_HS_HDR_LEN + DTLS_CH_REASM_MAX];
} dtls_ch_reasm_t;

#endif
