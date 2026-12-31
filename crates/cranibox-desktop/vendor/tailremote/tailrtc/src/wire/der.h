#ifndef TAILRTC_DER_H
#define TAILRTC_DER_H

typedef struct der_writer_s {
    uint8_t *buf;
    size_t pos;
    int err;
} der_writer_t;

static void der_put_bytes(der_writer_t *w, const uint8_t *src, size_t len)
{
    if (w->err || len > w->pos) {
        w->err = 1;
        return;
    }
    w->pos -= len;
    if (len > 0u) {
        memcpy(w->buf + w->pos, src, len);
    }
}

static void der_put_u8(der_writer_t *w, uint8_t v)
{
    der_put_bytes(w, &v, 1u);
}

static void der_put_len(der_writer_t *w, size_t len)
{
    if (len < 0x80u) {
        der_put_u8(w, (uint8_t)len);
    } else if (len <= 0xFFu) {
        der_put_u8(w, (uint8_t)len);
        der_put_u8(w, 0x81u);
    } else if (len <= 0xFFFFu) {
        der_put_u8(w, (uint8_t)(len & 0xFFu));
        der_put_u8(w, (uint8_t)(len >> 8));
        der_put_u8(w, 0x82u);
    } else {
        w->err = 1;
    }
}

static void der_put_tlv(der_writer_t *w, uint8_t tag, const uint8_t *val, size_t len)
{
    der_put_bytes(w, val, len);
    der_put_len(w, len);
    der_put_u8(w, tag);
}

static void der_wrap(der_writer_t *w, uint8_t tag, size_t end_pos)
{
    if (w->err || end_pos < w->pos) {
        w->err = 1;
        return;
    }
    der_put_len(w, end_pos - w->pos);
    der_put_u8(w, tag);
}

static void der_put_bit_string(der_writer_t *w, const uint8_t *bits, size_t len)
{
    size_t end = w->pos;
    der_put_bytes(w, bits, len);
    der_put_u8(w, 0x00u); /* 0 unused bits */
    der_wrap(w, 0x03u, end);
}

#endif
