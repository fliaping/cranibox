#include "tr_direct.h"
#include "tr_settings.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void hex_encode(const unsigned char *data, size_t bytes, char *out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < bytes; i++) {
        out[i * 2] = hex[data[i] >> 4];
        out[i * 2 + 1] = hex[data[i] & 15];
    }
    out[bytes * 2] = 0;
}

bool tr_host_generate_random_hex(char *out, size_t bytes) {
    unsigned char raw[32];
    if (!out || !bytes || bytes > sizeof(raw) || RAND_bytes(raw, (int)bytes) != 1) return false;
    hex_encode(raw, bytes, out);
    return true;
}

static bool credential_path(const char *id, char path[PATH_MAX]) {
    if (strlen(id) != 32 || strspn(id, "0123456789abcdef") != 32) return false;
    char name[48];
    snprintf(name, sizeof(name), "trusted-%s", id);
    return tr_settings_file_path(path, PATH_MAX, name);
}

bool tr_credential_exists(const char *id) {
    char path[PATH_MAX];
    return credential_path(id, path) && access(path, F_OK) == 0;
}

static bool digest_secret(const char *secret, char out[65]) {
    unsigned char digest[32];
    if (strlen(secret) != 64 || !EVP_Digest(secret, 64, digest, NULL, EVP_sha256(), NULL))
        return false;
    hex_encode(digest, sizeof(digest), out);
    return true;
}

bool tr_credential_store(const char *id, const char *secret, const char *name) {
    char path[PATH_MAX], data[192];
    if (!credential_path(id, path) || !digest_secret(secret, data)) return false;
    snprintf(data + 64, sizeof(data) - 64, "\n%s\n", name);
    return tr_settings_write_atomic_0600(path, data, strlen(data));
}

bool tr_credential_verify(const char *id, const char *secret) {
    char path[PATH_MAX], digest[65], stored[64];
    if (!credential_path(id, path) || !digest_secret(secret, digest)) return false;
    FILE *fp = fopen(path, "re");
    if (!fp) return false;
    bool ok = fread(stored, 1, sizeof(stored), fp) == sizeof(stored) &&
              CRYPTO_memcmp(stored, digest, sizeof(stored)) == 0;
    fclose(fp);
    return ok;
}

int tr_direct_credentials(const char *revoke) {
    char path[PATH_MAX];
    if (revoke) {
        if (!credential_path(revoke, path) || unlink(path) != 0) {
            fprintf(stderr, "Could not revoke this credential.\n");
            return 1;
        }
        return 0;
    }
    if (!tr_settings_file_path(path, sizeof(path), ".")) return 1;
    DIR *dir = opendir(path);
    if (!dir) return errno == ENOENT ? 0 : 1;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (strncmp(e->d_name, "trusted-", 8) || !credential_path(e->d_name + 8, path)) continue;
        FILE *fp = fopen(path, "re");
        if (!fp) continue;
        char name[128];
        if (!fseek(fp, 65, SEEK_SET) && fgets(name, sizeof(name), fp))
            printf("%s  %s", e->d_name + 8, name);
        fclose(fp);
    }
    closedir(dir);
    return 0;
}
