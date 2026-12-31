#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include "direct_tls.h"
#include <mbedtls/ssl.h>
#include <stdlib.h>
#include <string.h>

struct tr_tls {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config config;
    mbedtls_x509_crt cert;
    mbedtls_pk_context key;
    const uint8_t *input;
    size_t remaining;
    void *ctx;
    tr_tls_sink send, receive;
};

static int random_bytes(void *ctx, unsigned char *buf, size_t len) {
    arc4random_buf(buf, len);
    return 0;
}

static int bio_read(void *ctx, unsigned char *buf, size_t len) {
    tr_tls *tls = ctx;
    if (!tls->remaining) return MBEDTLS_ERR_SSL_WANT_READ;
    if (len > tls->remaining) len = tls->remaining;
    memcpy(buf, tls->input, len);
    tls->input += len;
    tls->remaining -= len;
    return (int)len;
}

static int bio_write(void *ctx, const unsigned char *buf, size_t len) {
    tr_tls *tls = ctx;
    tls->send(tls->ctx, buf, len);
    return (int)len;
}

void tr_tls_free(tr_tls *tls) {
    mbedtls_ssl_free(&tls->ssl);
    mbedtls_ssl_config_free(&tls->config);
    mbedtls_x509_crt_free(&tls->cert);
    mbedtls_pk_free(&tls->key);
    free(tls);
}

tr_tls *tr_tls_new(const uint8_t *key, const uint8_t *cert, size_t cert_len,
                   tr_tls_sink send, tr_tls_sink receive, void *ctx) {
    static const int suites[] = { MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, 0 };
    static const uint16_t groups[] = { 23, 0 };
    tr_tls *tls = calloc(1, sizeof(*tls));
    if (!tls) return NULL;
    tls->send = send;
    tls->receive = receive;
    tls->ctx = ctx;
    mbedtls_ssl_init(&tls->ssl);
    mbedtls_ssl_config_init(&tls->config);
    mbedtls_x509_crt_init(&tls->cert);
    mbedtls_pk_init(&tls->key);
    if (mbedtls_pk_setup(&tls->key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) goto fail;
    mbedtls_ecp_keypair *ec = mbedtls_pk_ec(tls->key);
    if (mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, ec, key + 65, 32) ||
        mbedtls_ecp_point_read_binary(&ec->grp, &ec->Q, key, 65) ||
        mbedtls_x509_crt_parse_der(&tls->cert, cert, cert_len) ||
        mbedtls_ssl_config_defaults(&tls->config, MBEDTLS_SSL_IS_SERVER,
                                     MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) goto fail;
#if defined(MBEDTLS_ECP_ALT)
    memcpy(ec->grp.cached_d, key + 65, 32);
    memcpy(ec->grp.cached_pub, key, 65);
    ec->grp.has_cached_key = 1;
#endif
    mbedtls_ssl_conf_min_tls_version(&tls->config, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&tls->config, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_ciphersuites(&tls->config, suites);
    mbedtls_ssl_conf_groups(&tls->config, groups);
    mbedtls_ssl_conf_rng(&tls->config, random_bytes, NULL);
    if (mbedtls_ssl_conf_own_cert(&tls->config, &tls->cert, &tls->key) ||
        mbedtls_ssl_setup(&tls->ssl, &tls->config)) goto fail;
    mbedtls_ssl_set_bio(&tls->ssl, tls, bio_write, bio_read, NULL);
    return tls;
fail:
    tr_tls_free(tls);
    return NULL;
}

int tr_tls_feed(tr_tls *tls, const uint8_t *src, size_t len) {
    unsigned char buf[16384];
    tls->input = src;
    tls->remaining = len;
    int n;
    while ((n = mbedtls_ssl_read(&tls->ssl, buf, sizeof(buf))) > 0)
        tls->receive(tls->ctx, buf, (size_t)n);
    size_t rem = tls->remaining;
    tls->input = NULL;
    tls->remaining = 0;
    if (n == MBEDTLS_ERR_SSL_WANT_READ && !rem) return 0;
    if (n == 0 || n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 1;
    return n;
}

int tr_tls_send(tr_tls *tls, const uint8_t *src, size_t len) {
    if (!mbedtls_ssl_is_handshake_over(&tls->ssl)) return -1;
    while (len) {
        int n = mbedtls_ssl_write(&tls->ssl, src, len);
        if (n <= 0) return -1;
        src += n;
        len -= n;
    }
    return 0;
}

int tr_tls_close(tr_tls *tls) {
    return mbedtls_ssl_close_notify(&tls->ssl);
}
