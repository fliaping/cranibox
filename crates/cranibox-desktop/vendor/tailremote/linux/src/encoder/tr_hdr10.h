#pragma once

#include "tr_capture.h"
#include <string.h>

static inline bool tr_hdr10_format(uint32_t format) {
    return format == TR_DRM_FORMAT_P010 || format == TR_DRM_FORMAT_ABGR2101010 ||
           format == TR_DRM_FORMAT_XBGR2101010;
}

static inline uint16_t tr_hdr10_sample(int value, int lo, int hi) {
    return (uint16_t)((value < lo ? lo : value > hi ? hi : value) << 6);
}

static inline bool tr_hdr10_to_p010(const tr_frame_t *frame, uint32_t width, uint32_t height,
                                   uint8_t *y_plane, uint32_t y_pitch,
                                   uint8_t *uv_plane, uint32_t uv_pitch) {
    if (!width || !height || ((width | height) & 1u)) return false;
    if (!frame->shm_data || !tr_hdr10_format(frame->drm_format) ||
        !frame->width || !frame->height || (frame->width & 1) || (frame->height & 1)) return false;
    bool p010 = frame->drm_format == TR_DRM_FORMAT_P010;
    uint32_t stride = frame->stride ? frame->stride : frame->width * (p010 ? 2u : 4u);
    size_t need = (size_t)stride * frame->height * (p010 ? 3u : 2u) / 2u;
    const uint8_t *chroma = frame->shm_chroma;
    uint32_t chroma_stride = frame->shm_chroma ? frame->shm_chroma_stride : stride;
    if (p010 && frame->shm_chroma) {
        need = (size_t)stride * frame->height;
        if (chroma_stride < frame->width * 2u || frame->shm_chroma_size <
            (size_t)chroma_stride * frame->height / 2) return false;
    }
    if (stride < frame->width * (p010 ? 2u : 4u) || frame->shm_size < need) return false;
    if (p010 && !chroma) chroma = frame->shm_data + (size_t)stride * frame->height;
    if (p010 && frame->width == width && frame->height == height) {
        for (uint32_t y = 0; y < height; y++)
            memcpy(y_plane + (size_t)y * y_pitch, frame->shm_data + (size_t)y * stride, width * 2u);
        for (uint32_t y = 0; y < height / 2; y++)
            memcpy(uv_plane + (size_t)y * uv_pitch, chroma + (size_t)y * chroma_stride, width * 2u);
        return true;
    }
    for (uint32_t y = 0; y < height; y += 2) {
        uint16_t *dy[2] = {(uint16_t *)(y_plane + (size_t)y * y_pitch),
                          (uint16_t *)(y_plane + (size_t)(y + 1) * y_pitch)};
        uint16_t *duv = (uint16_t *)(uv_plane + (size_t)(y / 2) * uv_pitch);
        for (uint32_t x = 0; x < width; x += 2) {
            int rsum = 0, gsum = 0, bsum = 0;
            for (uint32_t j = 0; j < 2; j++) {
                uint32_t sy = (uint32_t)((uint64_t)(y + j) * frame->height / height);
                for (uint32_t i = 0; i < 2; i++) {
                    uint32_t sx = (uint32_t)((uint64_t)(x + i) * frame->width / width);
                    const uint8_t *src = frame->shm_data + (size_t)sy * stride;
                    if (p010) {
                        memcpy(&dy[j][x + i], src + sx * 2, 2);
                    } else {
                        uint32_t pixel;
                        memcpy(&pixel, src + sx * 4, 4);
                        int r = pixel & 1023, g = (pixel >> 10) & 1023, b = (pixel >> 20) & 1023;
                        rsum += r; gsum += g; bsum += b;
                        int luma = 64 + (int)(((int64_t)r * 230130 + (int64_t)g * 594055 +
                                             (int64_t)b * 51968 + 511500) / 1023000);
                        dy[j][x + i] = tr_hdr10_sample(luma, 64, 940);
                    }
                }
            }
            if (p010) {
                uint32_t sy = (uint32_t)((uint64_t)y * frame->height / height) / 2;
                uint32_t sx = (uint32_t)((uint64_t)x * frame->width / width) & ~1u;
                memcpy(&duv[x], chroma + (size_t)sy * chroma_stride + sx * 2, 4);
            } else {
                int cb = 512 + (int)((-(int64_t)rsum * 125108 - (int64_t)gsum * 322892 +
                                      (int64_t)bsum * 448000) / 4092000);
                int cr = 512 + (int)(((int64_t)rsum * 448000 - (int64_t)gsum * 411962 -
                                      (int64_t)bsum * 36038) / 4092000);
                duv[x] = tr_hdr10_sample(cb, 64, 960);
                duv[x + 1] = tr_hdr10_sample(cr, 64, 960);
            }
        }
    }
    return true;
}
