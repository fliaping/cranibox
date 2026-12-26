#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"

#include <stdlib.h>
#include <string.h>

/* NVENC backend entrypoints (tr_encoder_nvenc.c) */
extern void *tr_nvenc_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_nvenc_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_nvenc_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_nvenc_backend_name(const void *ctx);
extern void tr_nvenc_destroy(void *ctx);
extern bool tr_nvenc_supports_hevc(void);
extern bool tr_nvenc_probe(bool *has_h264, bool *has_hevc);

#ifdef TAILREMOTE_HAS_VAAPI
/* VA-API backend entrypoints */
extern void *tr_vaapi_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_vaapi_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_vaapi_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_vaapi_backend_name(const void *ctx);
extern void tr_vaapi_destroy(void *ctx);
extern bool tr_vaapi_supports_hevc(void);
extern bool tr_vaapi_probe(bool *has_h264, bool *has_hevc, char *vendor_out, size_t vendor_cap);
#endif

typedef struct tr_encoder_ops {
    void *(*create)(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
    int (*encode)(void *ctx, const tr_frame_t *frame, bool force_idr);
    int (*set_bitrate)(void *ctx, uint32_t bitrate_bps);
    const char *(*backend_name)(const void *ctx);
    void (*destroy)(void *ctx);
    bool (*supports_hevc)(void);
} tr_encoder_ops_t;

static const tr_encoder_ops_t k_nvenc_ops = {
    .create        = tr_nvenc_create,
    .encode        = tr_nvenc_encode,
    .set_bitrate   = tr_nvenc_set_bitrate,
    .backend_name  = tr_nvenc_backend_name,
    .destroy       = tr_nvenc_destroy,
    .supports_hevc = tr_nvenc_supports_hevc,
};

#ifdef TAILREMOTE_HAS_VAAPI
static const tr_encoder_ops_t k_vaapi_ops = {
    .create        = tr_vaapi_create,
    .encode        = tr_vaapi_encode,
    .set_bitrate   = tr_vaapi_set_bitrate,
    .backend_name  = tr_vaapi_backend_name,
    .destroy       = tr_vaapi_destroy,
    .supports_hevc = tr_vaapi_supports_hevc,
};
#endif

static const tr_encoder_ops_t *const k_backends[] = {
    &k_nvenc_ops,
#ifdef TAILREMOTE_HAS_VAAPI
    &k_vaapi_ops,
#endif
};

struct tr_encoder {
    const tr_encoder_ops_t *ops;
    void                   *impl;
};

tr_encoder_t *tr_encoder_create(const tr_encoder_cfg_t *cfg,
                                tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt) {
        return NULL;
    }

    size_t count = sizeof(k_backends) / sizeof(k_backends[0]);
    for (size_t i = 0; i < count; i++) {
        void *impl = k_backends[i]->create(cfg, on_pkt, userdata);
        if (impl) {
            tr_encoder_t *enc = (tr_encoder_t *)calloc(1, sizeof(*enc));
            if (!enc) {
                k_backends[i]->destroy(impl);
                return NULL;
            }
            enc->ops  = k_backends[i];
            enc->impl = impl;
            return enc;
        }
    }
    return NULL;
}

int tr_encoder_encode(tr_encoder_t *enc, const tr_frame_t *frame, bool force_idr) {
    if (!enc || !enc->ops || !enc->impl) {
        return -1;
    }
    return enc->ops->encode(enc->impl, frame, force_idr);
}

int tr_encoder_set_bitrate(tr_encoder_t *enc, uint32_t bitrate_bps) {
    if (!enc || !enc->ops || !enc->impl) {
        return -1;
    }
    return enc->ops->set_bitrate(enc->impl, bitrate_bps);
}

const char *tr_encoder_backend_name(const tr_encoder_t *enc) {
    if (!enc || !enc->ops || !enc->impl) {
        return "none";
    }
    return enc->ops->backend_name(enc->impl);
}

bool tr_encoder_supports_hevc(void) {
    size_t count = sizeof(k_backends) / sizeof(k_backends[0]);
    for (size_t i = 0; i < count; i++) {
        if (k_backends[i]->supports_hevc && k_backends[i]->supports_hevc()) {
            return true;
        }
    }
    return false;
}

void tr_encoder_probe(tr_encoder_probe_t *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->backend = "none";

    if (tr_nvenc_probe(&out->h264, &out->hevc)) {
        out->backend = "nvenc";
        return;
    }
#ifdef TAILREMOTE_HAS_VAAPI
    if (tr_vaapi_probe(&out->h264, &out->hevc, out->vendor, sizeof(out->vendor))) {
        out->backend = "vaapi";
        return;
    }
#endif
}

void tr_encoder_destroy(tr_encoder_t *enc) {
    if (!enc) {
        return;
    }
    if (enc->ops && enc->impl) {
        enc->ops->destroy(enc->impl);
    }
    free(enc);
}
