#if defined(_WIN32)

#define MBEDTLS_ALLOW_PRIVATE_ACCESS

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <string.h>

#include <mbedtls/aes.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>

#ifndef STATUS_AUTH_TAG_MISMATCH
#define STATUS_AUTH_TAG_MISMATCH ((NTSTATUS)0xC000A002L)
#endif

_Static_assert(sizeof(void *) == sizeof(BCRYPT_KEY_HANDLE), "BCRYPT_KEY_HANDLE size mismatch");
_Static_assert(sizeof(void *) == sizeof(BCRYPT_HASH_HANDLE), "BCRYPT_HASH_HANDLE size mismatch");

int tailrtc_cng_random(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    while (len > 0u) {
        ULONG chunk = len > 0x7FFFFFFFu ? 0x7FFFFFFFu : (ULONG)len;
        if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, buf, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
            return -0x006C; /* MBEDTLS_ERR_ENTROPY_SOURCE_FAILED / negative error */
        }
        buf += chunk;
        len -= chunk;
    }
    return 0;
}

/* =========================================================================
 * AES (MBEDTLS_AES_ALT) backed by Windows CNG BCRYPT_AES_ECB_ALG_HANDLE
 * ========================================================================= */
#if defined(MBEDTLS_AES_ALT)

void mbedtls_aes_init(mbedtls_aes_context *ctx)
{
    if (ctx) {
        ctx->key = NULL;
    }
}

void mbedtls_aes_free(mbedtls_aes_context *ctx)
{
    if (ctx && ctx->key) {
        BCryptDestroyKey((BCRYPT_KEY_HANDLE)ctx->key);
        ctx->key = NULL;
    }
}

int mbedtls_aes_setkey_enc(mbedtls_aes_context *ctx,
                           const unsigned char *key,
                           unsigned int keybits)
{
    if (!ctx || !key || (keybits != 128u && keybits != 192u && keybits != 256u)) {
        return MBEDTLS_ERR_AES_INVALID_KEY_LENGTH;
    }
    mbedtls_aes_free(ctx);

    BCRYPT_KEY_HANDLE h = NULL;
    NTSTATUS st = BCryptGenerateSymmetricKey(
        BCRYPT_AES_ECB_ALG_HANDLE, &h, NULL, 0,
        (PUCHAR)key, keybits / 8u, 0);
    if (!BCRYPT_SUCCESS(st)) {
        return MBEDTLS_ERR_AES_INVALID_KEY_LENGTH;
    }
    ctx->key = h;
    return 0;
}

int mbedtls_aes_crypt_ecb(mbedtls_aes_context *ctx,
                          int mode,
                          const unsigned char input[16],
                          unsigned char output[16])
{
    if (!ctx || !ctx->key || !input || !output || mode != MBEDTLS_AES_ENCRYPT) {
        return MBEDTLS_ERR_AES_BAD_INPUT_DATA;
    }
    ULONG cb = 0;
    NTSTATUS st = BCryptEncrypt(
        (BCRYPT_KEY_HANDLE)ctx->key, (PUCHAR)input, 16u,
        NULL, NULL, 0, output, 16u, &cb, 0);
    return (BCRYPT_SUCCESS(st) && cb == 16u) ? 0 : MBEDTLS_ERR_AES_BAD_INPUT_DATA;
}

int mbedtls_internal_aes_encrypt(mbedtls_aes_context *ctx,
                                 const unsigned char input[16],
                                 unsigned char output[16])
{
    return mbedtls_aes_crypt_ecb(ctx, MBEDTLS_AES_ENCRYPT, input, output);
}

#if defined(MBEDTLS_CIPHER_MODE_CTR)
static void cng_ctr_inc(unsigned char nonce_counter[16])
{
    for (int i = 15; i >= 0; i--) {
        if (++nonce_counter[i] != 0u) {
            break;
        }
    }
}

int mbedtls_aes_crypt_ctr(mbedtls_aes_context *ctx,
                          size_t length,
                          size_t *nc_off,
                          unsigned char nonce_counter[16],
                          unsigned char stream_block[16],
                          const unsigned char *input,
                          unsigned char *output)
{
    if (!ctx || !ctx->key || !nc_off || !nonce_counter || !stream_block ||
        *nc_off >= 16u || (length > 0u && (!input || !output))) {
        return MBEDTLS_ERR_AES_BAD_INPUT_DATA;
    }

    size_t n = *nc_off;
    while (length > 0u && n != 0u) {
        *output++ = (unsigned char)(*input++ ^ stream_block[n]);
        n = (n + 1u) & 15u;
        length--;
    }

    /* Encrypt up to 16 counter blocks (256 B) per BCryptEncrypt ECB call. */
    unsigned char ks[256];
    while (length >= 16u) {
        size_t blocks = length >> 4;
        if (blocks > sizeof(ks) / 16u) {
            blocks = sizeof(ks) / 16u;
        }
        size_t bytes = blocks << 4;
        for (size_t b = 0; b < blocks; b++) {
            memcpy(ks + (b << 4), nonce_counter, 16u);
            cng_ctr_inc(nonce_counter);
        }
        ULONG cb = 0;
        NTSTATUS st = BCryptEncrypt(
            (BCRYPT_KEY_HANDLE)ctx->key, ks, (ULONG)bytes,
            NULL, NULL, 0, ks, (ULONG)bytes, &cb, 0);
        if (!BCRYPT_SUCCESS(st) || cb != (ULONG)bytes) {
            mbedtls_platform_zeroize(ks, sizeof(ks));
            return MBEDTLS_ERR_AES_BAD_INPUT_DATA;
        }
        for (size_t i = 0; i < bytes; i++) {
            output[i] = (unsigned char)(input[i] ^ ks[i]);
        }
        input += bytes;
        output += bytes;
        length -= bytes;
    }
    mbedtls_platform_zeroize(ks, sizeof(ks));

    if (length > 0u) {
        int rc = mbedtls_aes_crypt_ecb(ctx, MBEDTLS_AES_ENCRYPT, nonce_counter, stream_block);
        if (rc != 0) {
            return rc;
        }
        cng_ctr_inc(nonce_counter);
        for (size_t i = 0; i < length; i++) {
            output[i] = (unsigned char)(input[i] ^ stream_block[i]);
        }
        n = length;
    }

    *nc_off = n;
    return 0;
}
#endif /* MBEDTLS_CIPHER_MODE_CTR */

#endif /* MBEDTLS_AES_ALT */

/* =========================================================================
 * AES-GCM (MBEDTLS_GCM_ALT) backed by Windows CNG BCRYPT_AES_GCM_ALG_HANDLE
 * ========================================================================= */
#if defined(MBEDTLS_GCM_ALT)

void mbedtls_gcm_init(mbedtls_gcm_context *ctx)
{
    if (ctx) {
        ctx->key = NULL;
    }
}

void mbedtls_gcm_free(mbedtls_gcm_context *ctx)
{
    if (ctx && ctx->key) {
        BCryptDestroyKey((BCRYPT_KEY_HANDLE)ctx->key);
        ctx->key = NULL;
    }
}

int mbedtls_gcm_setkey(mbedtls_gcm_context *ctx,
                       mbedtls_cipher_id_t cipher,
                       const unsigned char *key,
                       unsigned int keybits)
{
    if (!ctx || !key || cipher != MBEDTLS_CIPHER_ID_AES ||
        (keybits != 128u && keybits != 192u && keybits != 256u)) {
        return MBEDTLS_ERR_GCM_BAD_INPUT;
    }
    mbedtls_gcm_free(ctx);

    BCRYPT_KEY_HANDLE h = NULL;
    NTSTATUS st = BCryptGenerateSymmetricKey(
        BCRYPT_AES_GCM_ALG_HANDLE, &h, NULL, 0,
        (PUCHAR)key, keybits / 8u, 0);
    if (!BCRYPT_SUCCESS(st)) {
        return MBEDTLS_ERR_GCM_BAD_INPUT;
    }
    ctx->key = h;
    return 0;
}

int mbedtls_gcm_crypt_and_tag(mbedtls_gcm_context *ctx,
                              int mode,
                              size_t length,
                              const unsigned char *iv,
                              size_t iv_len,
                              const unsigned char *add,
                              size_t add_len,
                              const unsigned char *input,
                              unsigned char *output,
                              size_t tag_len,
                              unsigned char *tag)
{
    if (!ctx || !ctx->key || mode != MBEDTLS_GCM_ENCRYPT ||
        !iv || iv_len != 12u || !tag || tag_len < 12u || tag_len > 16u ||
        length > 0x7FFFFFFFu || add_len > 0x7FFFFFFFu ||
        (length > 0u && (!input || !output)) ||
        (add_len > 0u && !add)) {
        return MBEDTLS_ERR_GCM_BAD_INPUT;
    }

    unsigned char dummy = 0;
    PUCHAR in_ptr = length ? (PUCHAR)input : &dummy;
    PUCHAR out_ptr = length ? (PUCHAR)output : &dummy;

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = (PUCHAR)iv;
    info.cbNonce = (ULONG)iv_len;
    info.pbAuthData = add_len ? (PUCHAR)add : NULL;
    info.cbAuthData = (ULONG)add_len;
    info.pbTag = tag;
    info.cbTag = (ULONG)tag_len;

    ULONG cb = 0;
    NTSTATUS st = BCryptEncrypt(
        (BCRYPT_KEY_HANDLE)ctx->key, in_ptr, (ULONG)length,
        &info, NULL, 0, out_ptr, (ULONG)length, &cb, 0);
    return (BCRYPT_SUCCESS(st) && cb == (ULONG)length) ? 0 : MBEDTLS_ERR_GCM_BAD_INPUT;
}

int mbedtls_gcm_auth_decrypt(mbedtls_gcm_context *ctx,
                             size_t length,
                             const unsigned char *iv,
                             size_t iv_len,
                             const unsigned char *add,
                             size_t add_len,
                             const unsigned char *tag,
                             size_t tag_len,
                             const unsigned char *input,
                             unsigned char *output)
{
    if (!ctx || !ctx->key || !iv || iv_len != 12u ||
        !tag || tag_len < 12u || tag_len > 16u ||
        length > 0x7FFFFFFFu || add_len > 0x7FFFFFFFu ||
        (length > 0u && (!input || !output)) ||
        (add_len > 0u && !add)) {
        return MBEDTLS_ERR_GCM_BAD_INPUT;
    }

    unsigned char tag_buf[16];
    memcpy(tag_buf, tag, tag_len);

    unsigned char dummy = 0;
    PUCHAR in_ptr = length ? (PUCHAR)input : &dummy;
    PUCHAR out_ptr = length ? (PUCHAR)output : &dummy;

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = (PUCHAR)iv;
    info.cbNonce = (ULONG)iv_len;
    info.pbAuthData = add_len ? (PUCHAR)add : NULL;
    info.cbAuthData = (ULONG)add_len;
    info.pbTag = tag_buf;
    info.cbTag = (ULONG)tag_len;

    ULONG cb = 0;
    NTSTATUS st = BCryptDecrypt(
        (BCRYPT_KEY_HANDLE)ctx->key, in_ptr, (ULONG)length,
        &info, NULL, 0, out_ptr, (ULONG)length, &cb, 0);
    mbedtls_platform_zeroize(tag_buf, sizeof(tag_buf));

    if (st == STATUS_AUTH_TAG_MISMATCH) {
        if (length > 0u) {
            mbedtls_platform_zeroize(output, length);
        }
        return MBEDTLS_ERR_GCM_AUTH_FAILED;
    }
    if (!BCRYPT_SUCCESS(st) || cb != (ULONG)length) {
        if (length > 0u) {
            mbedtls_platform_zeroize(output, length);
        }
        return MBEDTLS_ERR_GCM_BAD_INPUT;
    }
    return 0;
}

int mbedtls_gcm_starts(mbedtls_gcm_context *ctx, int mode, const unsigned char *iv, size_t iv_len)
{
    (void)ctx; (void)mode; (void)iv; (void)iv_len;
    return MBEDTLS_ERR_GCM_BAD_INPUT;
}

int mbedtls_gcm_update_ad(mbedtls_gcm_context *ctx, const unsigned char *add, size_t add_len)
{
    (void)ctx; (void)add; (void)add_len;
    return MBEDTLS_ERR_GCM_BAD_INPUT;
}

int mbedtls_gcm_update(mbedtls_gcm_context *ctx,
                       const unsigned char *input, size_t input_length,
                       unsigned char *output, size_t output_size,
                       size_t *output_length)
{
    (void)ctx; (void)input; (void)input_length;
    (void)output; (void)output_size; (void)output_length;
    return MBEDTLS_ERR_GCM_BAD_INPUT;
}

int mbedtls_gcm_finish(mbedtls_gcm_context *ctx,
                       unsigned char *output, size_t output_size,
                       size_t *output_length,
                       unsigned char *tag, size_t tag_len)
{
    (void)ctx; (void)output; (void)output_size;
    (void)output_length; (void)tag; (void)tag_len;
    return MBEDTLS_ERR_GCM_BAD_INPUT;
}

#endif /* MBEDTLS_GCM_ALT */

/* =========================================================================
 * SHA-1 & SHA-256 (MBEDTLS_SHA1_ALT / MBEDTLS_SHA256_ALT) via Windows CNG
 * ========================================================================= */
#if defined(MBEDTLS_SHA1_ALT) || defined(MBEDTLS_SHA256_ALT)

static void cng_hash_free(void **ph, unsigned char *ready)
{
    if (*ph) {
        BCryptDestroyHash((BCRYPT_HASH_HANDLE)*ph);
        *ph = NULL;
    }
    *ready = 0;
}

static void cng_hash_clone(void **dst_h, unsigned char *dst_ready,
                           void *src_h, unsigned char src_ready)
{
    cng_hash_free(dst_h, dst_ready);
    if (src_h != NULL) {
        BCRYPT_HASH_HANDLE dup = NULL;
        if (BCRYPT_SUCCESS(BCryptDuplicateHash((BCRYPT_HASH_HANDLE)src_h, &dup, NULL, 0, 0))) {
            *dst_h = dup;
            *dst_ready = src_ready;
        }
    }
}

static int cng_hash_starts(void **ph, unsigned char *ready, BCRYPT_ALG_HANDLE alg, int err_code)
{
    if (*ph != NULL && *ready) {
        *ready = 0;
        return 0;
    }
    cng_hash_free(ph, ready);
    BCRYPT_HASH_HANDLE h = NULL;
    NTSTATUS st = BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, BCRYPT_HASH_REUSABLE_FLAG);
    if (!BCRYPT_SUCCESS(st)) {
        return err_code;
    }
    *ph = h;
    *ready = 0;
    return 0;
}

static int cng_hash_update(void *h, const unsigned char *input, size_t ilen, int err_code)
{
    if (ilen == 0u) {
        return 0;
    }
    if (!h || !input) {
        return err_code;
    }
    while (ilen > 0u) {
        ULONG chunk = ilen > 0x7FFFFFFFu ? 0x7FFFFFFFu : (ULONG)ilen;
        if (!BCRYPT_SUCCESS(BCryptHashData((BCRYPT_HASH_HANDLE)h, (PUCHAR)input, chunk, 0))) {
            return err_code;
        }
        input += chunk;
        ilen -= chunk;
    }
    return 0;
}

static int cng_hash_finish(void *h, unsigned char *ready,
                           unsigned char *output, ULONG out_len, int err_code)
{
    if (!h || !output) {
        return err_code;
    }
    if (!BCRYPT_SUCCESS(BCryptFinishHash((BCRYPT_HASH_HANDLE)h, output, out_len, 0))) {
        return err_code;
    }
    *ready = 1;
    return 0;
}

#endif /* MBEDTLS_SHA1_ALT || MBEDTLS_SHA256_ALT */

#if defined(MBEDTLS_SHA1_ALT)

void mbedtls_sha1_init(mbedtls_sha1_context *ctx)
{
    if (ctx) {
        ctx->hash = NULL;
        ctx->reusable_ready = 0;
    }
}

void mbedtls_sha1_free(mbedtls_sha1_context *ctx)
{
    if (ctx) {
        cng_hash_free(&ctx->hash, &ctx->reusable_ready);
    }
}

void mbedtls_sha1_clone(mbedtls_sha1_context *dst, const mbedtls_sha1_context *src)
{
    if (dst && src && dst != src) {
        cng_hash_clone(&dst->hash, &dst->reusable_ready, src->hash, src->reusable_ready);
    }
}

int mbedtls_sha1_starts(mbedtls_sha1_context *ctx)
{
    if (!ctx) {
        return MBEDTLS_ERR_SHA1_BAD_INPUT_DATA;
    }
    return cng_hash_starts(&ctx->hash, &ctx->reusable_ready,
                           BCRYPT_SHA1_ALG_HANDLE, MBEDTLS_ERR_SHA1_BAD_INPUT_DATA);
}

int mbedtls_sha1_update(mbedtls_sha1_context *ctx, const unsigned char *input, size_t ilen)
{
    if (!ctx) {
        return MBEDTLS_ERR_SHA1_BAD_INPUT_DATA;
    }
    return cng_hash_update(ctx->hash, input, ilen, MBEDTLS_ERR_SHA1_BAD_INPUT_DATA);
}

int mbedtls_sha1_finish(mbedtls_sha1_context *ctx, unsigned char output[20])
{
    if (!ctx) {
        return MBEDTLS_ERR_SHA1_BAD_INPUT_DATA;
    }
    return cng_hash_finish(ctx->hash, &ctx->reusable_ready,
                           output, 20u, MBEDTLS_ERR_SHA1_BAD_INPUT_DATA);
}

int mbedtls_internal_sha1_process(mbedtls_sha1_context *ctx, const unsigned char data[64])
{
    (void)ctx; (void)data;
    return MBEDTLS_ERR_SHA1_BAD_INPUT_DATA;
}

#endif /* MBEDTLS_SHA1_ALT */

#if defined(MBEDTLS_SHA256_ALT)

void mbedtls_sha256_init(mbedtls_sha256_context *ctx)
{
    if (ctx) {
        ctx->hash = NULL;
        ctx->reusable_ready = 0;
    }
}

void mbedtls_sha256_free(mbedtls_sha256_context *ctx)
{
    if (ctx) {
        cng_hash_free(&ctx->hash, &ctx->reusable_ready);
    }
}

void mbedtls_sha256_clone(mbedtls_sha256_context *dst, const mbedtls_sha256_context *src)
{
    if (dst && src && dst != src) {
        cng_hash_clone(&dst->hash, &dst->reusable_ready, src->hash, src->reusable_ready);
    }
}

int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224)
{
    if (!ctx || is224 != 0) {
        return MBEDTLS_ERR_SHA256_BAD_INPUT_DATA;
    }
    return cng_hash_starts(&ctx->hash, &ctx->reusable_ready,
                           BCRYPT_SHA256_ALG_HANDLE, MBEDTLS_ERR_SHA256_BAD_INPUT_DATA);
}

int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const unsigned char *input, size_t ilen)
{
    if (!ctx) {
        return MBEDTLS_ERR_SHA256_BAD_INPUT_DATA;
    }
    return cng_hash_update(ctx->hash, input, ilen, MBEDTLS_ERR_SHA256_BAD_INPUT_DATA);
}

int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, unsigned char *output)
{
    if (!ctx) {
        return MBEDTLS_ERR_SHA256_BAD_INPUT_DATA;
    }
    return cng_hash_finish(ctx->hash, &ctx->reusable_ready,
                           output, 32u, MBEDTLS_ERR_SHA256_BAD_INPUT_DATA);
}

int mbedtls_internal_sha256_process(mbedtls_sha256_context *ctx, const unsigned char data[64])
{
    (void)ctx; (void)data;
    return MBEDTLS_ERR_SHA256_BAD_INPUT_DATA;
}

#endif /* MBEDTLS_SHA256_ALT */

/* =========================================================================
 * P-256 ECP / ECDH / ECDSA backed by Windows CNG (bcrypt.dll)
 * ========================================================================= */
#if defined(MBEDTLS_ECP_ALT)

static const mbedtls_ecp_curve_info k_cng_p256_curves[] = {
    { MBEDTLS_ECP_DP_SECP256R1, 23, 256, "secp256r1" },
    { MBEDTLS_ECP_DP_NONE,       0,   0, NULL }
};

static const mbedtls_ecp_group_id k_cng_p256_grp_ids[] = {
    MBEDTLS_ECP_DP_SECP256R1,
    MBEDTLS_ECP_DP_NONE
};

const mbedtls_ecp_curve_info *mbedtls_ecp_curve_list(void)
{
    return k_cng_p256_curves;
}

const mbedtls_ecp_group_id *mbedtls_ecp_grp_id_list(void)
{
    return k_cng_p256_grp_ids;
}

const mbedtls_ecp_curve_info *mbedtls_ecp_curve_info_from_grp_id(mbedtls_ecp_group_id grp_id)
{
    return (grp_id == MBEDTLS_ECP_DP_SECP256R1) ? &k_cng_p256_curves[0] : NULL;
}

const mbedtls_ecp_curve_info *mbedtls_ecp_curve_info_from_tls_id(uint16_t tls_id)
{
    return (tls_id == 23u) ? &k_cng_p256_curves[0] : NULL;
}

const mbedtls_ecp_curve_info *mbedtls_ecp_curve_info_from_name(const char *name)
{
    return (name && strcmp(name, "secp256r1") == 0) ? &k_cng_p256_curves[0] : NULL;
}

mbedtls_ecp_curve_type mbedtls_ecp_get_type(const mbedtls_ecp_group *grp)
{
    return (grp && grp->id == MBEDTLS_ECP_DP_SECP256R1)
               ? MBEDTLS_ECP_TYPE_SHORT_WEIERSTRASS
               : MBEDTLS_ECP_TYPE_NONE;
}

void mbedtls_ecp_point_init(mbedtls_ecp_point *pt)
{
    if (!pt) {
        return;
    }
    mbedtls_mpi_init(&pt->X);
    mbedtls_mpi_init(&pt->Y);
    mbedtls_mpi_init(&pt->Z);
}

void mbedtls_ecp_point_free(mbedtls_ecp_point *pt)
{
    if (!pt) {
        return;
    }
    mbedtls_mpi_free(&pt->X);
    mbedtls_mpi_free(&pt->Y);
    mbedtls_mpi_free(&pt->Z);
}

void mbedtls_ecp_group_init(mbedtls_ecp_group *grp)
{
    if (grp) {
        memset(grp, 0, sizeof(*grp));
    }
}

void mbedtls_ecp_group_free(mbedtls_ecp_group *grp)
{
    if (!grp) {
        return;
    }
    mbedtls_mpi_free(&grp->P);
    mbedtls_mpi_free(&grp->A);
    mbedtls_mpi_free(&grp->B);
    mbedtls_ecp_point_free(&grp->G);
    mbedtls_mpi_free(&grp->N);
    memset(grp, 0, sizeof(*grp));
}

void mbedtls_ecp_keypair_init(mbedtls_ecp_keypair *key)
{
    if (!key) {
        return;
    }
    mbedtls_ecp_group_init(&key->grp);
    mbedtls_mpi_init(&key->d);
    mbedtls_ecp_point_init(&key->Q);
}

void mbedtls_ecp_keypair_free(mbedtls_ecp_keypair *key)
{
    if (!key) {
        return;
    }
    mbedtls_ecp_group_free(&key->grp);
    mbedtls_mpi_free(&key->d);
    mbedtls_ecp_point_free(&key->Q);
}

int mbedtls_ecp_group_load(mbedtls_ecp_group *grp, mbedtls_ecp_group_id id)
{
    if (!grp) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    mbedtls_ecp_group_free(grp);
    if (id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_FEATURE_UNAVAILABLE;
    }
    grp->id = MBEDTLS_ECP_DP_SECP256R1;
    grp->pbits = 256u;
    grp->nbits = 256u;
    return 0;
}

int mbedtls_ecp_group_copy(mbedtls_ecp_group *dst, const mbedtls_ecp_group *src)
{
    if (!dst || !src) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (src->id == MBEDTLS_ECP_DP_NONE) {
        mbedtls_ecp_group_free(dst);
        return 0;
    }
    return mbedtls_ecp_group_load(dst, src->id);
}

int mbedtls_ecp_copy(mbedtls_ecp_point *P, const mbedtls_ecp_point *Q)
{
    int ret;
    if (!P || !Q) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if ((ret = mbedtls_mpi_copy(&P->X, &Q->X)) != 0 ||
        (ret = mbedtls_mpi_copy(&P->Y, &Q->Y)) != 0 ||
        (ret = mbedtls_mpi_copy(&P->Z, &Q->Z)) != 0) {
        return ret;
    }
    return 0;
}

int mbedtls_ecp_set_zero(mbedtls_ecp_point *pt)
{
    int ret;
    if (!pt) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if ((ret = mbedtls_mpi_lset(&pt->X, 1)) != 0 ||
        (ret = mbedtls_mpi_lset(&pt->Y, 1)) != 0 ||
        (ret = mbedtls_mpi_lset(&pt->Z, 0)) != 0) {
        return ret;
    }
    return 0;
}

int mbedtls_ecp_is_zero(mbedtls_ecp_point *pt)
{
    return (!pt || mbedtls_mpi_cmp_int(&pt->Z, 0) == 0) ? 1 : 0;
}

int mbedtls_ecp_point_cmp(const mbedtls_ecp_point *P, const mbedtls_ecp_point *Q)
{
    if (!P || !Q) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (mbedtls_mpi_cmp_mpi(&P->X, &Q->X) == 0 &&
        mbedtls_mpi_cmp_mpi(&P->Y, &Q->Y) == 0 &&
        mbedtls_mpi_cmp_mpi(&P->Z, &Q->Z) == 0) {
        return 0;
    }
    return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
}

int mbedtls_ecp_point_read_binary(const mbedtls_ecp_group *grp,
                                  mbedtls_ecp_point *pt,
                                  const unsigned char *buf,
                                  size_t ilen)
{
    int ret;
    if (!grp || !pt || !buf || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (ilen == 1u && buf[0] == 0x00u) {
        return mbedtls_ecp_set_zero(pt);
    }
    if (ilen != 65u || buf[0] != 0x04u) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if ((ret = mbedtls_mpi_read_binary(&pt->X, buf + 1u, 32u)) != 0 ||
        (ret = mbedtls_mpi_read_binary(&pt->Y, buf + 33u, 32u)) != 0 ||
        (ret = mbedtls_mpi_lset(&pt->Z, 1)) != 0) {
        return ret;
    }
    return 0;
}

int mbedtls_ecp_point_write_binary(const mbedtls_ecp_group *grp,
                                   const mbedtls_ecp_point *pt,
                                   int format,
                                   size_t *olen,
                                   unsigned char *buf,
                                   size_t buflen)
{
    int ret;
    if (!grp || !pt || !olen || !buf || grp->id != MBEDTLS_ECP_DP_SECP256R1 ||
        format != MBEDTLS_ECP_PF_UNCOMPRESSED) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (mbedtls_mpi_cmp_int(&pt->Z, 0) == 0) {
        *olen = 1u;
        if (buflen < 1u) {
            return MBEDTLS_ERR_ECP_BUFFER_TOO_SMALL;
        }
        buf[0] = 0x00u;
        return 0;
    }
    *olen = 65u;
    if (buflen < 65u) {
        return MBEDTLS_ERR_ECP_BUFFER_TOO_SMALL;
    }
    buf[0] = 0x04u;
    if ((ret = mbedtls_mpi_write_binary(&pt->X, buf + 1u, 32u)) != 0 ||
        (ret = mbedtls_mpi_write_binary(&pt->Y, buf + 33u, 32u)) != 0) {
        return ret;
    }
    return 0;
}

int mbedtls_ecp_tls_read_point(const mbedtls_ecp_group *grp,
                               mbedtls_ecp_point *pt,
                               const unsigned char **buf,
                               size_t buf_len)
{
    if (!grp || !pt || !buf || !*buf || buf_len < 2u) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    size_t plen = (*buf)[0];
    if (plen == 0u || 1u + plen > buf_len) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    const unsigned char *p = *buf + 1u;
    *buf += 1u + plen;
    return mbedtls_ecp_point_read_binary(grp, pt, p, plen);
}

int mbedtls_ecp_tls_write_point(const mbedtls_ecp_group *grp,
                                const mbedtls_ecp_point *pt,
                                int format,
                                size_t *olen,
                                unsigned char *buf,
                                size_t blen)
{
    if (!olen || !buf || blen < 1u) {
        return MBEDTLS_ERR_ECP_BUFFER_TOO_SMALL;
    }
    size_t plen = 0u;
    int ret = mbedtls_ecp_point_write_binary(grp, pt, format, &plen, buf + 1u, blen - 1u);
    if (ret != 0) {
        return ret;
    }
    buf[0] = (unsigned char)plen;
    *olen = plen + 1u;
    return 0;
}

int mbedtls_ecp_tls_read_group_id(mbedtls_ecp_group_id *grp,
                                  const unsigned char **buf,
                                  size_t len)
{
    if (!grp || !buf || !*buf || len < 3u) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if ((*buf)[0] != MBEDTLS_ECP_TLS_NAMED_CURVE) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    uint16_t tls_id = (uint16_t)(((uint16_t)(*buf)[1] << 8) | (*buf)[2]);
    *buf += 3u;
    const mbedtls_ecp_curve_info *ci = mbedtls_ecp_curve_info_from_tls_id(tls_id);
    if (!ci) {
        return MBEDTLS_ERR_ECP_FEATURE_UNAVAILABLE;
    }
    *grp = ci->grp_id;
    return 0;
}

int mbedtls_ecp_tls_read_group(mbedtls_ecp_group *grp,
                               const unsigned char **buf,
                               size_t len)
{
    mbedtls_ecp_group_id id = MBEDTLS_ECP_DP_NONE;
    int ret = mbedtls_ecp_tls_read_group_id(&id, buf, len);
    if (ret != 0) {
        return ret;
    }
    return mbedtls_ecp_group_load(grp, id);
}

int mbedtls_ecp_tls_write_group(const mbedtls_ecp_group *grp,
                                size_t *olen,
                                unsigned char *buf,
                                size_t blen)
{
    if (!grp || !olen || !buf || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (blen < 3u) {
        return MBEDTLS_ERR_ECP_BUFFER_TOO_SMALL;
    }
    buf[0] = MBEDTLS_ECP_TLS_NAMED_CURVE;
    buf[1] = 0u;
    buf[2] = 23u;
    *olen = 3u;
    return 0;
}

static int cng_p256_import_pub(BCRYPT_ALG_HANDLE alg,
                               ULONG magic,
                               const mbedtls_ecp_point *Q,
                               BCRYPT_KEY_HANDLE *out_key)
{
    if (!Q || !out_key || mbedtls_mpi_cmp_int(&Q->Z, 1) != 0 ||
        mbedtls_mpi_cmp_int(&Q->X, 0) < 0 || mbedtls_mpi_cmp_int(&Q->Y, 0) < 0 ||
        mbedtls_mpi_size(&Q->X) > 32u || mbedtls_mpi_size(&Q->Y) > 32u) {
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64u];
    BCRYPT_ECCKEY_BLOB *hdr = (BCRYPT_ECCKEY_BLOB *)blob;
    hdr->dwMagic = magic;
    hdr->cbKey = 32u;
    if (mbedtls_mpi_write_binary(&Q->X, blob + sizeof(*hdr), 32u) != 0 ||
        mbedtls_mpi_write_binary(&Q->Y, blob + sizeof(*hdr) + 32u, 32u) != 0) {
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    BCRYPT_KEY_HANDLE h = NULL;
    NTSTATUS st = BCryptImportKeyPair(alg, NULL, BCRYPT_ECCPUBLIC_BLOB, &h, blob, sizeof(blob), 0);
    if (!BCRYPT_SUCCESS(st)) {
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    *out_key = h;
    return 0;
}

static int cng_p256_import_priv(BCRYPT_ALG_HANDLE alg,
                                ULONG magic,
                                const mbedtls_mpi *d,
                                BCRYPT_KEY_HANDLE *out_key)
{
    if (!d || !out_key || mbedtls_mpi_cmp_int(d, 1) < 0 || mbedtls_mpi_size(d) > 32u) {
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 96u];
    memset(blob, 0, sizeof(blob));
    BCRYPT_ECCKEY_BLOB *hdr = (BCRYPT_ECCKEY_BLOB *)blob;
    hdr->dwMagic = magic;
    hdr->cbKey = 32u;
    if (mbedtls_mpi_write_binary(d, blob + sizeof(*hdr) + 64u, 32u) != 0) {
        mbedtls_platform_zeroize(blob, sizeof(blob));
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    BCRYPT_KEY_HANDLE h = NULL;
    NTSTATUS st = BCryptImportKeyPair(alg, NULL, BCRYPT_ECCPRIVATE_BLOB, &h, blob, sizeof(blob), 0);
    mbedtls_platform_zeroize(blob, sizeof(blob));
    if (!BCRYPT_SUCCESS(st)) {
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    *out_key = h;
    return 0;
}

static int cng_p256_gen_keypair(mbedtls_mpi *d, mbedtls_ecp_point *Q)
{
    if (!d || !Q) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    BCRYPT_KEY_HANDLE h = NULL;
    NTSTATUS st = BCryptGenerateKeyPair(BCRYPT_ECDH_P256_ALG_HANDLE, &h, 256u, 0);
    if (!BCRYPT_SUCCESS(st)) {
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    }
    st = BCryptFinalizeKeyPair(h, 0);
    if (!BCRYPT_SUCCESS(st)) {
        BCryptDestroyKey(h);
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    }
    unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 96u];
    ULONG cb = 0;
    st = BCryptExportKey(h, NULL, BCRYPT_ECCPRIVATE_BLOB, blob, sizeof(blob), &cb, 0);
    BCryptDestroyKey(h);
    if (!BCRYPT_SUCCESS(st) || cb != sizeof(blob)) {
        mbedtls_platform_zeroize(blob, sizeof(blob));
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    }
    int ret = mbedtls_mpi_read_binary(&Q->X, blob + sizeof(BCRYPT_ECCKEY_BLOB), 32u);
    if (ret == 0) ret = mbedtls_mpi_read_binary(&Q->Y, blob + sizeof(BCRYPT_ECCKEY_BLOB) + 32u, 32u);
    if (ret == 0) ret = mbedtls_mpi_lset(&Q->Z, 1);
    if (ret == 0) ret = mbedtls_mpi_read_binary(d, blob + sizeof(BCRYPT_ECCKEY_BLOB) + 64u, 32u);
    mbedtls_platform_zeroize(blob, sizeof(blob));
    return ret;
}

int mbedtls_ecp_check_pubkey(const mbedtls_ecp_group *grp, const mbedtls_ecp_point *pt)
{
    if (!grp || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    BCRYPT_KEY_HANDLE h = NULL;
    int ret = cng_p256_import_pub(BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_PUBLIC_P256_MAGIC, pt, &h);
    if (h) {
        BCryptDestroyKey(h);
    }
    return ret;
}

int mbedtls_ecp_check_privkey(const mbedtls_ecp_group *grp, const mbedtls_mpi *d)
{
    if (!grp || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    BCRYPT_KEY_HANDLE h = NULL;
    int ret = cng_p256_import_priv(BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_PRIVATE_P256_MAGIC, d, &h);
    if (h) {
        BCryptDestroyKey(h);
    }
    return ret;
}

int mbedtls_ecp_gen_keypair(mbedtls_ecp_group *grp,
                            mbedtls_mpi *d,
                            mbedtls_ecp_point *Q,
                            int (*f_rng)(void *, unsigned char *, size_t),
                            void *p_rng)
{
    (void)f_rng; (void)p_rng;
    if (!grp || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    return cng_p256_gen_keypair(d, Q);
}

int mbedtls_ecp_gen_key(mbedtls_ecp_group_id grp_id,
                        mbedtls_ecp_keypair *key,
                        int (*f_rng)(void *, unsigned char *, size_t),
                        void *p_rng)
{
    int ret = mbedtls_ecp_group_load(&key->grp, grp_id);
    if (ret != 0) {
        return ret;
    }
    return mbedtls_ecp_gen_keypair(&key->grp, &key->d, &key->Q, f_rng, p_rng);
}

int mbedtls_ecp_check_pub_priv(const mbedtls_ecp_keypair *pub,
                               const mbedtls_ecp_keypair *prv,
                               int (*f_rng)(void *, unsigned char *, size_t),
                               void *p_rng)
{
    (void)f_rng; (void)p_rng;
    if (!pub || !prv || pub->grp.id != MBEDTLS_ECP_DP_SECP256R1 ||
        prv->grp.id != MBEDTLS_ECP_DP_SECP256R1 ||
        mbedtls_mpi_cmp_int(&pub->Q.Z, 1) != 0) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    BCRYPT_KEY_HANDLE h = NULL;
    int ret = cng_p256_import_priv(BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_PRIVATE_P256_MAGIC, &prv->d, &h);
    if (ret != 0) {
        return ret;
    }
    unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64u];
    ULONG cb = 0;
    NTSTATUS st = BCryptExportKey(h, NULL, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof(blob), &cb, 0);
    BCryptDestroyKey(h);
    if (!BCRYPT_SUCCESS(st) || cb != sizeof(blob)) {
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    unsigned char pub_xy[64];
    if (mbedtls_mpi_write_binary(&pub->Q.X, pub_xy, 32u) != 0 ||
        mbedtls_mpi_write_binary(&pub->Q.Y, pub_xy + 32u, 32u) != 0) {
        return MBEDTLS_ERR_ECP_INVALID_KEY;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < 64u; i++) {
        diff |= (unsigned char)(pub_xy[i] ^ blob[sizeof(BCRYPT_ECCKEY_BLOB) + i]);
    }
    return (diff == 0u) ? 0 : MBEDTLS_ERR_ECP_INVALID_KEY;
}

int mbedtls_ecp_read_key(mbedtls_ecp_group_id grp_id,
                         mbedtls_ecp_keypair *key,
                         const unsigned char *buf,
                         size_t buflen)
{
    if (!key || !buf || grp_id != MBEDTLS_ECP_DP_SECP256R1 || buflen != 32u) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    int ret = mbedtls_ecp_group_load(&key->grp, grp_id);
    if (ret == 0) ret = mbedtls_mpi_read_binary(&key->d, buf, buflen);
    if (ret == 0) ret = mbedtls_ecp_check_privkey(&key->grp, &key->d);
    return ret;
}

int mbedtls_ecp_write_key_ext(const mbedtls_ecp_keypair *key,
                              size_t *olen,
                              unsigned char *buf,
                              size_t buflen)
{
    if (!key || !olen || !buf || key->grp.id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (buflen < 32u) {
        return MBEDTLS_ERR_ECP_BUFFER_TOO_SMALL;
    }
    *olen = 32u;
    return mbedtls_mpi_write_binary(&key->d, buf, 32u);
}

int mbedtls_ecp_mul(mbedtls_ecp_group *grp,
                    mbedtls_ecp_point *R,
                    const mbedtls_mpi *m,
                    const mbedtls_ecp_point *P,
                    int (*f_rng)(void *, unsigned char *, size_t),
                    void *p_rng)
{
    (void)grp; (void)R; (void)m; (void)P; (void)f_rng; (void)p_rng;
    return MBEDTLS_ERR_ECP_FEATURE_UNAVAILABLE;
}

#endif /* MBEDTLS_ECP_ALT */

#if defined(MBEDTLS_ECDH_GEN_PUBLIC_ALT)
int mbedtls_ecdh_gen_public(mbedtls_ecp_group *grp,
                            mbedtls_mpi *d,
                            mbedtls_ecp_point *Q,
                            int (*f_rng)(void *, unsigned char *, size_t),
                            void *p_rng)
{
    return mbedtls_ecp_gen_keypair(grp, d, Q, f_rng, p_rng);
}
#endif

#if defined(MBEDTLS_ECDH_COMPUTE_SHARED_ALT)
int mbedtls_ecdh_compute_shared(mbedtls_ecp_group *grp,
                                mbedtls_mpi *z,
                                const mbedtls_ecp_point *Q,
                                const mbedtls_mpi *d,
                                int (*f_rng)(void *, unsigned char *, size_t),
                                void *p_rng)
{
    (void)f_rng; (void)p_rng;
    if (!grp || !z || !Q || !d || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    BCRYPT_KEY_HANDLE hPriv = NULL;
    BCRYPT_KEY_HANDLE hPub = NULL;
    BCRYPT_SECRET_HANDLE hSecret = NULL;
    int ret = cng_p256_import_priv(BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_PRIVATE_P256_MAGIC, d, &hPriv);
    if (ret == 0) {
        ret = cng_p256_import_pub(BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_PUBLIC_P256_MAGIC, Q, &hPub);
    }
    if (ret == 0) {
        NTSTATUS st = BCryptSecretAgreement(hPriv, hPub, &hSecret, 0);
        if (!BCRYPT_SUCCESS(st)) {
            ret = MBEDTLS_ERR_ECP_INVALID_KEY;
        }
    }
    if (ret == 0) {
        unsigned char raw_le[32], raw_be[32];
        ULONG cb = 0;
        NTSTATUS st = BCryptDeriveKey(hSecret, BCRYPT_KDF_RAW_SECRET, NULL, raw_le, sizeof(raw_le), &cb, 0);
        if (!BCRYPT_SUCCESS(st) || cb != 32u) {
            ret = MBEDTLS_ERR_ECP_INVALID_KEY;
        } else {
            for (size_t i = 0; i < 32u; i++) {
                raw_be[i] = raw_le[31u - i];
            }
            ret = mbedtls_mpi_read_binary(z, raw_be, 32u);
        }
        mbedtls_platform_zeroize(raw_le, sizeof(raw_le));
        mbedtls_platform_zeroize(raw_be, sizeof(raw_be));
    }
    if (hSecret) BCryptDestroySecret(hSecret);
    if (hPub) BCryptDestroyKey(hPub);
    if (hPriv) BCryptDestroyKey(hPriv);
    return ret;
}
#endif

#if defined(MBEDTLS_ECDSA_GENKEY_ALT)
int mbedtls_ecdsa_genkey(mbedtls_ecdsa_context *ctx,
                         mbedtls_ecp_group_id gid,
                         int (*f_rng)(void *, unsigned char *, size_t),
                         void *p_rng)
{
    return mbedtls_ecp_gen_key(gid, ctx, f_rng, p_rng);
}
#endif

#if defined(MBEDTLS_ECDSA_SIGN_ALT)
int mbedtls_ecdsa_sign(mbedtls_ecp_group *grp,
                       mbedtls_mpi *r,
                       mbedtls_mpi *s,
                       const mbedtls_mpi *d,
                       const unsigned char *buf,
                       size_t blen,
                       int (*f_rng)(void *, unsigned char *, size_t),
                       void *p_rng)
{
    (void)f_rng; (void)p_rng;
    if (!grp || !r || !s || !d || !buf || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    BCRYPT_KEY_HANDLE hPriv = NULL;
    int ret = cng_p256_import_priv(BCRYPT_ECDSA_P256_ALG_HANDLE, BCRYPT_ECDSA_PRIVATE_P256_MAGIC, d, &hPriv);
    if (ret != 0) {
        return ret;
    }
    unsigned char sig[64];
    ULONG cb = 0;
    ULONG use_len = blen > 32u ? 32u : (ULONG)blen;
    NTSTATUS st = BCryptSignHash(hPriv, NULL, (PUCHAR)buf, use_len, sig, sizeof(sig), &cb, 0);
    BCryptDestroyKey(hPriv);
    if (!BCRYPT_SUCCESS(st) || cb != 64u) {
        mbedtls_platform_zeroize(sig, sizeof(sig));
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    }
    ret = mbedtls_mpi_read_binary(r, sig, 32u);
    if (ret == 0) {
        ret = mbedtls_mpi_read_binary(s, sig + 32u, 32u);
    }
    mbedtls_platform_zeroize(sig, sizeof(sig));
    return ret;
}
#endif

#if defined(MBEDTLS_ECDSA_VERIFY_ALT)
int mbedtls_ecdsa_verify(mbedtls_ecp_group *grp,
                         const unsigned char *buf,
                         size_t blen,
                         const mbedtls_ecp_point *Q,
                         const mbedtls_mpi *r,
                         const mbedtls_mpi *s)
{
    if (!grp || !buf || !Q || !r || !s || grp->id != MBEDTLS_ECP_DP_SECP256R1) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (mbedtls_mpi_cmp_int(r, 1) < 0 || mbedtls_mpi_cmp_int(s, 1) < 0 ||
        mbedtls_mpi_size(r) > 32u || mbedtls_mpi_size(s) > 32u) {
        return MBEDTLS_ERR_ECP_VERIFY_FAILED;
    }
    BCRYPT_KEY_HANDLE hPub = NULL;
    int ret = cng_p256_import_pub(BCRYPT_ECDSA_P256_ALG_HANDLE, BCRYPT_ECDSA_PUBLIC_P256_MAGIC, Q, &hPub);
    if (ret != 0) {
        return MBEDTLS_ERR_ECP_VERIFY_FAILED;
    }
    unsigned char sig[64];
    if (mbedtls_mpi_write_binary(r, sig, 32u) != 0 ||
        mbedtls_mpi_write_binary(s, sig + 32u, 32u) != 0) {
        BCryptDestroyKey(hPub);
        return MBEDTLS_ERR_ECP_VERIFY_FAILED;
    }
    ULONG use_len = blen > 32u ? 32u : (ULONG)blen;
    NTSTATUS st = BCryptVerifySignature(hPub, NULL, (PUCHAR)buf, use_len, sig, sizeof(sig), 0);
    BCryptDestroyKey(hPub);
    return BCRYPT_SUCCESS(st) ? 0 : MBEDTLS_ERR_ECP_VERIFY_FAILED;
}
#endif

#else
typedef int tailrtc_cng_alt_unused_t;
#endif /* _WIN32 */
