#include "DirectTls.h"
#include "SettingsStore.h"
#include <bcrypt.h>
#include <wincrypt.h>
#include <mbedtls/ssl.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ecdsa.h>

namespace tv::http {
namespace {
int randomBytes(void*, unsigned char* bytes, size_t n) {
    return BCryptGenRandom(nullptr, bytes, ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
}

std::string der(unsigned char tag, const std::string& bytes) {
    std::string out(1, char(tag));
    if (bytes.size() > 255) {
        out += char(0x82);
        out += char(bytes.size() >> 8);
    } else if (bytes.size() > 127) {
        out += char(0x81);
    }
    out += char(bytes.size());
    return out + bytes;
}

bool generate(mbedtls_pk_context& key, std::string& identity) {
    auto* ec = mbedtls_pk_ec(key);
    unsigned char point[65], serial[16];
    size_t n = 0;
    if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, ec, randomBytes, nullptr) ||
        mbedtls_ecp_point_write_binary(&ec->MBEDTLS_PRIVATE(grp), &ec->MBEDTLS_PRIVATE(Q),
                                      MBEDTLS_ECP_PF_UNCOMPRESSED, &n, point, sizeof(point)) ||
        n != sizeof(point) || randomBytes(nullptr, serial, sizeof(serial))) return false;
    serial[0] = (serial[0] & 0x7f) | 1;
    const std::string algorithm = "\x30\x0a\x06\x08\x2a\x86\x48\xce\x3d\x04\x03\x02";
    const std::string curve = "\x30\x13\x06\x07\x2a\x86\x48\xce\x3d\x02\x01"
                              "\x06\x08\x2a\x86\x48\xce\x3d\x03\x01\x07";
    const auto name = der(0x30, der(0x31, der(0x30, "\x06\x03\x55\x04\x03" + der(0x0c, "TailRemote"))));
    const auto validity = der(0x30, der(0x17, "200101000000Z") + der(0x17, "491231235959Z"));
    const auto spki = der(0x30, curve + der(3, std::string(1, '\0') + std::string((char*)point, n)));
    const auto tbs = der(0x30, "\xa0\x03\x02\x01\x02" + der(2, std::string((char*)serial, sizeof(serial))) +
                               algorithm + name + validity + name + spki);
    unsigned char digest[32], signature[MBEDTLS_ECDSA_MAX_LEN];
    if (mbedtls_sha256((const unsigned char*)tbs.data(), tbs.size(), digest, 0) ||
        mbedtls_pk_sign(&key, MBEDTLS_MD_SHA256, digest, sizeof(digest), signature, sizeof(signature),
                        &n, randomBytes, nullptr)) return false;
    identity.reserve(512);
    identity.resize(32);
    size_t size = 0;
    if (mbedtls_ecp_write_key_ext(ec, &size, (unsigned char*)identity.data(), 32) || size != 32) return false;
    identity += der(0x30, tbs + algorithm + der(3, std::string(1, '\0') + std::string((char*)signature, n)));
    return true;
}

std::string fingerprint(const mbedtls_x509_buf& spki) {
    unsigned char digest[32];
    char result[45];
    DWORD len = sizeof(result);
    if (mbedtls_sha256(spki.p, spki.len, digest, 0) ||
        !CryptBinaryToStringA(digest, sizeof(digest), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                              result, &len)) return {};
    std::string key(result, 43);
    for (auto& c : key) {
        if (c == '+') c = '-';
        if (c == '/') c = '_';
    }
    return key;
}
}

struct DirectTls::Identity {
    mbedtls_pk_context key;
    mbedtls_x509_crt cert;
    mbedtls_ssl_config config;
    Identity() {
        mbedtls_pk_init(&key);
        mbedtls_x509_crt_init(&cert);
        mbedtls_ssl_config_init(&config);
    }
    ~Identity() {
        mbedtls_ssl_config_free(&config);
        mbedtls_x509_crt_free(&cert);
        mbedtls_pk_free(&key);
    }
};

DirectTls::DirectTls() = default;
DirectTls::~DirectTls() = default;

std::string DirectTls::load(const std::wstring& path) {
    auto id = std::make_unique<Identity>();
    auto& [key, cert, config] = *id;
    std::string data;
    struct Wipe { std::string& s; ~Wipe() { SecureZeroMemory(s.data(), s.size()); } } wipe{data};
    if (!settings::readPrivateFile(path, data) ||
        mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) return {};
    bool created = data.empty();
    if (created && !generate(key, data)) return {};
    auto bytes = (const unsigned char*)data.data();
    if (data.size() <= 32 || mbedtls_x509_crt_parse_der(&cert, bytes + 32, data.size() - 32)) return {};
    if (!created) {
        auto* ec = mbedtls_pk_ec(key);
        if (mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, ec, bytes, 32) ||
            mbedtls_pk_check_pair(&cert.pk, &key, randomBytes, nullptr) ||
            mbedtls_ecp_copy(&ec->MBEDTLS_PRIVATE(Q), &mbedtls_pk_ec(cert.pk)->MBEDTLS_PRIVATE(Q))) return {};
    }
    if (mbedtls_ssl_config_defaults(&config, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT)) return {};
    static const int suites[] = {MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, 0};
    mbedtls_ssl_conf_ciphersuites(&config, suites);
    mbedtls_ssl_conf_min_tls_version(&config, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&config, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_rng(&config, randomBytes, nullptr);
    if (mbedtls_ssl_conf_own_cert(&config, &cert, &key)) return {};
    auto pin = fingerprint(cert.pk_raw);
    if (pin.empty() || (created && !settings::writePrivateFile(path, data))) return {};
    identity = std::move(id);
    return pin;
}

struct ServerStream::Context : mbedtls_ssl_context {};
ServerStream::~ServerStream() {
    if (ssl) {
        mbedtls_ssl_free(ssl);
        delete ssl;
    }
}
bool ServerStream::handshake(DirectTls& tls) {
    if (!tls.identity) return false;
    ssl = new Context;
    mbedtls_ssl_init(ssl);
    if (mbedtls_ssl_setup(ssl, &tls.identity->config)) return false;
    mbedtls_ssl_set_bio(ssl, &fd,
        [](void* ctx, const unsigned char* p, size_t n) {
            return send(*static_cast<SOCKET*>(ctx), (const char*)p, int(n), 0);
        },
        [](void* ctx, unsigned char* p, size_t n) {
            return recv(*static_cast<SOCKET*>(ctx), (char*)p, int(n), 0);
        }, nullptr);
    return mbedtls_ssl_handshake(ssl) == 0;
}
int ServerStream::read(char* p, int n) {
    return ssl ? mbedtls_ssl_read(ssl, (unsigned char*)p, n) : recv(fd, p, n, 0);
}
int ServerStream::write(const char* p, int n) {
    return ssl ? mbedtls_ssl_write(ssl, (const unsigned char*)p, n) : send(fd, p, n, 0);
}
void ServerStream::closeNotify() {
    if (ssl) mbedtls_ssl_close_notify(ssl);
}
}
