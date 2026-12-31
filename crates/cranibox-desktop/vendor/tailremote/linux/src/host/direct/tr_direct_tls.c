#include "host/tr_host_internal.h"
#include "tr_settings.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/ssl.h>
#include <sys/stat.h>
#include <unistd.h>

static bool generate_identity(const char *path) {
    EVP_PKEY *key = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "prime256v1");
    X509 *cert = X509_new();
    X509_NAME *name = X509_NAME_new();
    BIO *pem = BIO_new(BIO_s_mem());
    bool ok = key && cert && name && pem &&
        X509_set_version(cert, 2) &&
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) &&
        X509_gmtime_adj(X509_getm_notBefore(cert), -86400L) &&
        X509_gmtime_adj(X509_getm_notAfter(cert), 86400L * 365 * 30) &&
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                  (const unsigned char *)"TailRemote", -1, -1, 0) &&
        X509_set_subject_name(cert, name) && X509_set_issuer_name(cert, name) &&
        X509_set_pubkey(cert, key) && X509_sign(cert, key, EVP_sha256()) > 0 &&
        PEM_write_bio_PrivateKey(pem, key, NULL, NULL, 0, NULL, NULL) &&
        PEM_write_bio_X509(pem, cert);
    if (ok) {
        char *data = NULL;
        long len = BIO_get_mem_data(pem, &data);
        ok = len > 0 && tr_settings_write_atomic_0600(path, data, (size_t)len);
    }
    BIO_free(pem);
    X509_NAME_free(name);
    X509_free(cert);
    EVP_PKEY_free(key);
    return ok;
}

static bool load_identity(SSL_CTX *ctx, char host_key[44]) {
    char path[PATH_MAX];
    if (!tr_settings_file_path(path, sizeof(path), "direct.pem")) return false;
    int lock = tr_settings_lock_acquire(path);
    if (lock < 0) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT && generate_identity(path))
        fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    tr_settings_lock_release(lock);
    if (fd < 0) return false;
    struct stat st;
    BIO *pem = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() && fchmod(fd, 0600) == 0)
        pem = BIO_new_fd(fd, BIO_NOCLOSE);
    EVP_PKEY *key = pem ? PEM_read_bio_PrivateKey(pem, NULL, NULL, NULL) : NULL;
    X509 *cert = key ? PEM_read_bio_X509(pem, NULL, NULL, NULL) : NULL;
    BIO_free(pem);
    close(fd);
    unsigned char *der = NULL, digest[32], encoded[45];
    int len = key ? i2d_PUBKEY(key, &der) : -1;
    bool ok = cert && SSL_CTX_use_certificate(ctx, cert) == 1 &&
        SSL_CTX_use_PrivateKey(ctx, key) == 1 && SSL_CTX_check_private_key(ctx) == 1 &&
        len > 0 && EVP_Digest(der, (size_t)len, digest, NULL, EVP_sha256(), NULL) &&
        EVP_EncodeBlock(encoded, digest, sizeof(digest)) == 44;
    if (ok) {
        for (int i = 0; i < 43; ++i)
            host_key[i] = encoded[i] == '+' ? '-' : encoded[i] == '/' ? '_' : (char)encoded[i];
        host_key[43] = '\0';
    }
    OPENSSL_free(der);
    X509_free(cert);
    EVP_PKEY_free(key);
    return ok;
}

bool tr_direct_tls_init(tr_host_t *host) {
    if (!tr_settings_load_or_create_device_id(host->device_id, sizeof(host->device_id))) return false;
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx || !SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) ||
        !SSL_CTX_set_cipher_list(ctx, "ECDHE-ECDSA-AES128-GCM-SHA256") ||
        !load_identity(ctx, host->host_key)) {
        SSL_CTX_free(ctx);
        return false;
    }
    host->tls = ctx;
    return true;
}
