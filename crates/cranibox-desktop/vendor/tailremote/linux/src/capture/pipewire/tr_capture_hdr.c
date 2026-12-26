#include "../tr_capture_pipewire.h"

#ifdef TAILREMOTE_HAS_PIPEWIRE
#include "../tr_capture_pipewire_internal.h"
#include <spa/param/video/format-utils.h>
#include <spa/buffer/buffer.h>
#include <spa/pod/builder.h>

_Static_assert((uint32_t)TR_PW_SPA_FMT_P010 == (uint32_t)SPA_VIDEO_FORMAT_P010_10LE, "P010 ABI");
_Static_assert((uint32_t)TR_PW_SPA_FMT_ABGR10 == (uint32_t)SPA_VIDEO_FORMAT_ABGR_210LE, "ABGR10 ABI");
_Static_assert((uint32_t)TR_PW_SPA_FMT_XBGR10 == (uint32_t)SPA_VIDEO_FORMAT_xBGR_210LE, "XBGR10 ABI");

uint32_t tr_pw_build_hdr_params(struct spa_pod_builder *b, const struct spa_pod **params,
                                 uint32_t fps, bool dmabuf, bool fixated, uint64_t mod,
                                 enum spa_video_format fmt, const struct spa_rectangle *size,
                                 const struct spa_fraction *rate, uint32_t w, uint32_t h, bool hdr) {
    uint32_t n = 0;
    bool hdr_fixed = fixated && (fmt == SPA_VIDEO_FORMAT_ABGR_210LE ||
        fmt == SPA_VIDEO_FORMAT_xBGR_210LE || fmt == SPA_VIDEO_FORMAT_P010_10LE);
    if (hdr && (!fixated || hdr_fixed)) {
        struct spa_rectangle def = size ? *size : SPA_RECTANGLE(w ? w : 1920, h ? h : 1080);
        struct spa_rectangle min = SPA_RECTANGLE(2, 2), max = SPA_RECTANGLE(16384, 16384);
        struct spa_fraction fr = rate && rate->denom ? *rate : SPA_FRACTION(fps, 1);
        struct spa_fraction zero = SPA_FRACTION(0, 1);
        unsigned count = hdr_fixed ? 1 : (dmabuf ? 4 : 2);
        for (unsigned i = 0; i < count; i++) {
            bool p010 = hdr_fixed ? fmt == SPA_VIDEO_FORMAT_P010_10LE : (i & 1) != 0;
            struct spa_pod_frame obj;
            spa_pod_builder_push_object(b, &obj, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
            spa_pod_builder_add(b,
                SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&fr, &zero, &fr), 0);
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_colorPrimaries, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_id(b, SPA_VIDEO_COLOR_PRIMARIES_BT2020);
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_transferFunction, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_id(b, TR_SPA_VIDEO_TRANSFER_SMPTE2084);
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_colorMatrix, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_id(b, p010 ? SPA_VIDEO_COLOR_MATRIX_BT2020 : SPA_VIDEO_COLOR_MATRIX_RGB);
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_colorRange, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_id(b, p010 ? SPA_VIDEO_COLOR_RANGE_16_235 : SPA_VIDEO_COLOR_RANGE_0_255);
            if (hdr_fixed || p010)
                spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format,
                    SPA_POD_Id(hdr_fixed ? fmt : SPA_VIDEO_FORMAT_P010_10LE), 0);
            else
                spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3,
                    SPA_VIDEO_FORMAT_ABGR_210LE, SPA_VIDEO_FORMAT_ABGR_210LE, SPA_VIDEO_FORMAT_xBGR_210LE), 0);
            if (hdr_fixed || (w && h))
                spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&def), 0);
            else
                spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &min, &max), 0);
            if ((hdr_fixed && dmabuf) || (!hdr_fixed && dmabuf && i < 2)) {
                spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier,
                    SPA_POD_PROP_FLAG_MANDATORY | (hdr_fixed ? 0 : SPA_POD_PROP_FLAG_DONT_FIXATE));
                spa_pod_builder_long(b, hdr_fixed ? (int64_t)mod : 0);
            }
            params[n++] = spa_pod_builder_pop(b, &obj);
        }
    }
    return n + tr_pw_build_enum_format_params(b, params + n, fps, dmabuf, fixated && !hdr_fixed, mod,
                                              fmt, size, rate, w, h);
}

bool tr_pw_read_shm(tr_capture_pw_t *pw, struct spa_buffer *buffer, tr_frame_t *frame) {
    struct spa_data *d = &buffer->datas[0];
    uint32_t stride = 0;
    size_t minimum = 0;
    if (pw->drm_format == TR_DRM_FORMAT_P010 &&
        (!pw->width || !pw->height || pw->width > 16384 || pw->height > 16384 ||
         ((pw->width | pw->height) & 1u))) return false;
    bool planes = pw->drm_format == TR_DRM_FORMAT_P010 && buffer->n_datas == 2;
    if (!d->chunk || !tr_pw_calc_frame_layout(planes ? TR_DRM_FORMAT_XRGB8888 : pw->drm_format,
        planes ? pw->width / 2 : pw->width, pw->height,
        d->chunk->stride > 0 ? (uint32_t)d->chunk->stride : 0,
        d->chunk->offset, d->chunk->size, d->maxsize, &stride, &minimum)) return false;
    frame->shm_data = (const uint8_t *)d->data + d->chunk->offset;
    frame->shm_size = d->chunk->size;
    frame->stride = stride;
    if (planes) {
        struct spa_data *uv = &buffer->datas[1];
        if (!uv->chunk || !uv->data || (uv->type != SPA_DATA_MemFd && uv->type != SPA_DATA_MemPtr) ||
            uv->chunk->stride < (int32_t)(pw->width * 2) || uv->chunk->offset > uv->maxsize ||
            uv->chunk->size > uv->maxsize - uv->chunk->offset ||
            uv->chunk->size < (uint64_t)uv->chunk->stride * pw->height / 2) return false;
        frame->shm_chroma = (const uint8_t *)uv->data + uv->chunk->offset;
        frame->shm_chroma_size = uv->chunk->size;
        frame->shm_chroma_stride = (uint32_t)uv->chunk->stride;
    }
    if (atomic_load(&pw->show_cursor) && pw->has_cursor_pos) {
        if (pw->hdr) {
            if (!tr_pw_hdr_cursor_apply(&pw->cursor, frame, pw->cursor_x, pw->cursor_y)) return false;
        } else {
            frame->shm_data = tr_pw_cursor_state_apply(&pw->cursor, frame->shm_data, frame->shm_size,
                pw->width, pw->height, stride, pw->drm_format, pw->cursor_x, pw->cursor_y);
        }
    }
    return true;
}

bool tr_pw_complete_dmabuf(tr_frame_t *frame) {
    if (frame->drm_format != TR_DRM_FORMAT_P010 || frame->dmabuf_num_planes == 2) return true;
    if (frame->dmabuf_num_planes != 1 || frame->drm_modifier != 0) return false;
    frame->dmabuf_num_planes = 2;
    frame->dmabuf_plane_fds[1] = frame->dmabuf_plane_fds[0];
    frame->dmabuf_plane_strides[1] = frame->stride;
    frame->dmabuf_plane_offsets[1] = frame->dmabuf_plane_offsets[0] + frame->stride * frame->height;
    return true;
}

void tr_capture_pw_set_hdr(tr_capture_pw_t *pw, bool hdr) {
    if (!pw || atomic_exchange(&pw->hdr_requested, hdr) == hdr) return;
    if (atomic_load(&pw->has_loop_tid) && pthread_equal(pthread_self(), pw->loop_tid)) {
        tr_pw_renegotiate_format(pw);
        return;
    }
    pthread_mutex_lock(&pw->ctrl_mu);
    if (pw->loop && !atomic_load(&pw->stopping)) {
        pw_thread_loop_lock(pw->loop);
        tr_pw_renegotiate_format(pw);
        pw_thread_loop_unlock(pw->loop);
    }
    pthread_mutex_unlock(&pw->ctrl_mu);
}
#else
void tr_capture_pw_set_hdr(tr_capture_pw_t *pw, bool hdr) { (void)pw; (void)hdr; }
#endif
