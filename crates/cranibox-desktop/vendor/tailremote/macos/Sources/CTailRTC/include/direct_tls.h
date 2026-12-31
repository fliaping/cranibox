#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct tr_tls tr_tls;
typedef void (*tr_tls_sink)(void *, const uint8_t *, size_t);
tr_tls *tr_tls_new(const uint8_t *key, const uint8_t *cert, size_t cert_len,
                   tr_tls_sink send, tr_tls_sink receive, void *ctx);
void tr_tls_free(tr_tls *tls);
int tr_tls_feed(tr_tls *tls, const uint8_t *src, size_t len);
int tr_tls_send(tr_tls *tls, const uint8_t *src, size_t len);
int tr_tls_close(tr_tls *tls);
