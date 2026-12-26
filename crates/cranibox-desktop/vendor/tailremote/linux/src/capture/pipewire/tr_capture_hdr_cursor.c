#include "../tr_capture_pipewire.h"
#include <math.h>
#include <pthread.h>
#include <string.h>

static float pq_linear[1024];
static float srgb_linear[256];
static pthread_once_t tables_once = PTHREAD_ONCE_INIT;

static void init_tables(void) {
    for (unsigned i = 0; i < 1024; i++) {
        double p = pow(i / 1023.0, 32.0 / 2523.0);
        pq_linear[i] = (float)(10000.0 * pow(fmax(p - 3424.0 / 4096.0, 0.0) /
            (2413.0 / 128.0 - 2392.0 / 128.0 * p), 16384.0 / 2610.0));
    }
    for (unsigned i = 0; i < 256; i++) {
        double s = i / 255.0;
        srgb_linear[i] = (float)(203.0 * (s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4)));
    }
}

void tr_pw_hdr_cursor_init(void) {
    pthread_once(&tables_once, init_tables);
}

static unsigned quantize(float value, unsigned min, unsigned max) {
    if (value <= min) return min;
    if (value >= max) return max;
    return (unsigned)(value + 0.5f);
}

static unsigned encode_pq(float nits) {
    unsigned lo = 0, hi = 1023;
    while (hi - lo > 1) {
        unsigned mid = (lo + hi) / 2;
        if (pq_linear[mid] < nits) lo = mid;
        else hi = mid;
    }
    return nits - pq_linear[lo] < pq_linear[hi] - nits ? lo : hi;
}

static bool blend(const tr_pw_cursor_state_t *cs, int x, int y, int left, int top, float rgb[3]) {
    int cx = x - left, cy = y - top;
    if (cx < 0 || cy < 0 || cx >= (int)cs->width || cy >= (int)cs->height) return false;
    const uint8_t *p = cs->pixels + (size_t)cy * cs->stride + (size_t)cx * 4;
    bool alpha = cs->drm_format == TR_DRM_FORMAT_ARGB8888 || cs->drm_format == TR_DRM_FORMAT_ABGR8888;
    if (alpha && !p[3]) return false;
    bool rgbx = cs->drm_format == TR_DRM_FORMAT_ABGR8888 || cs->drm_format == TR_DRM_FORMAT_XBGR8888;
    float scale = alpha ? 255.0f / p[3] : 1.0f;
    float r = srgb_linear[quantize(p[rgbx ? 0 : 2] * scale, 0, 255)];
    float g = srgb_linear[quantize(p[1] * scale, 0, 255)];
    float b = srgb_linear[quantize(p[rgbx ? 2 : 0] * scale, 0, 255)];
    float source[3] = {0.627404f*r + 0.329283f*g + 0.043313f*b,
        0.069097f*r + 0.919540f*g + 0.011362f*b,
        0.016391f*r + 0.088013f*g + 0.895595f*b};
    float a = alpha ? p[3] / 255.0f : 1.0f;
    for (unsigned c = 0; c < 3; c++)
        rgb[c] = (float)encode_pq(source[c] * a +
            pq_linear[quantize(rgb[c], 0, 1023)] * (1.0f - a));
    return true;
}

static uint16_t load16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v >> 6;
}

static void store16(uint8_t *p, unsigned v) {
    uint16_t sample = (uint16_t)(v << 6);
    memcpy(p, &sample, sizeof(sample));
}

static void yuv_to_rgb(float y, float u, float v, float rgb[3]) {
    y = (y - 64.0f) * (1023.0f / 876.0f);
    u = (u - 512.0f) * (1023.0f / 896.0f);
    v = (v - 512.0f) * (1023.0f / 896.0f);
    rgb[0] = y + 1.4746f * v;
    rgb[1] = y - 0.164553f * u - 0.571353f * v;
    rgb[2] = y + 1.8814f * u;
}

static void rgb_to_yuv(const float rgb[3], float yuv[3]) {
    float y = 0.2627f * rgb[0] + 0.6780f * rgb[1] + 0.0593f * rgb[2];
    yuv[0] = 64.0f + y * (876.0f / 1023.0f);
    yuv[1] = 512.0f + (rgb[2] - y) * (896.0f / (1023.0f * 1.8814f));
    yuv[2] = 512.0f + (rgb[0] - y) * (896.0f / (1023.0f * 1.4746f));
}

bool tr_pw_hdr_cursor_apply(tr_pw_cursor_state_t *cs, tr_frame_t *frame, int32_t x, int32_t y) {
    bool p010 = frame->drm_format == TR_DRM_FORMAT_P010;
    if (p010 && ((frame->width | frame->height) & 1u)) return false;
    if (!cs->show_cursor || !cs->cursor_visible || !cs->has_bitmap) return true;
    int left = x - cs->hot_x, top = y - cs->hot_y;
    int x0 = left > 0 ? left : 0, y0 = top > 0 ? top : 0;
    int x1 = left + (int)cs->width, y1 = top + (int)cs->height;
    if (x1 > (int)frame->width) x1 = (int)frame->width;
    if (y1 > (int)frame->height) y1 = (int)frame->height;
    if (x0 >= x1 || y0 >= y1) return true;
    size_t luma_size = (size_t)frame->stride * frame->height;
    uint32_t uv_stride = frame->shm_chroma ? frame->shm_chroma_stride : frame->stride;
    size_t uv_size = p010 ? (size_t)uv_stride * (frame->height / 2) : 0;
    if (cs->scratch_cap < luma_size + uv_size) return false;
    memcpy(cs->scratch, frame->shm_data, luma_size);
    uint8_t *uv = cs->scratch + luma_size;
    if (p010) {
        memcpy(uv, frame->shm_chroma ? frame->shm_chroma : frame->shm_data + luma_size, uv_size);
        for (int by = y0 & ~1; by < y1; by += 2) {
            for (int bx = x0 & ~1; bx < x1; bx += 2) {
                uint8_t *chroma = uv + (size_t)(by / 2) * uv_stride + (size_t)bx * 2;
                float u = load16(chroma), v = load16(chroma + 2), du = 0, dv = 0;
                bool changed = false;
                for (int dy = 0; dy < 2; dy++) {
                    for (int dx = 0; dx < 2; dx++) {
                        uint8_t *pixel = cs->scratch + (size_t)(by + dy) * frame->stride + (size_t)(bx + dx) * 2;
                        float rgb[3], yuv[3];
                        yuv_to_rgb(load16(pixel), u, v, rgb);
                        if (!blend(cs, bx + dx, by + dy, left, top, rgb)) continue;
                        changed = true;
                        rgb_to_yuv(rgb, yuv);
                        store16(pixel, quantize(yuv[0], 64, 940));
                        du += yuv[1] - u;
                        dv += yuv[2] - v;
                    }
                }
                if (changed) {
                    store16(chroma, quantize(u + du / 4, 64, 960));
                    store16(chroma + 2, quantize(v + dv / 4, 64, 960));
                }
            }
        }
        frame->shm_chroma = uv;
        frame->shm_chroma_size = uv_size;
        frame->shm_chroma_stride = uv_stride;
    } else {
        for (int cy = y0; cy < y1; cy++) {
            for (int cx = x0; cx < x1; cx++) {
                uint8_t *pixel = cs->scratch + (size_t)cy * frame->stride + (size_t)cx * 4;
                uint32_t packed;
                memcpy(&packed, pixel, sizeof(packed));
                float rgb[3] = {packed & 1023, (packed >> 10) & 1023, (packed >> 20) & 1023};
                if (!blend(cs, cx, cy, left, top, rgb)) continue;
                packed = (packed & 0xc0000000u) | (uint32_t)rgb[0] |
                    ((uint32_t)rgb[1] << 10) | ((uint32_t)rgb[2] << 20);
                memcpy(pixel, &packed, sizeof(packed));
            }
        }
    }
    frame->shm_data = cs->scratch;
    frame->shm_size = luma_size;
    return true;
}
