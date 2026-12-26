#include "tr_audio.h"
#include "TailOpus.h"
#include "tailrtc.h"
#include "media_clock.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef TAILREMOTE_HAS_PIPEWIRE
#include <pthread.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/buffer/meta.h>
#endif

enum {
    TR_AUDIO_SAMPLE_RATE = 48000,
    TR_AUDIO_CHANNELS    = 2,
    TR_AUDIO_FRAME_SIZE  = 960, /* 20 ms at 48 kHz */
    TR_AUDIO_BITRATE_BPS = 128000,
    TR_AUDIO_MAX_PACKET  = TAILRTC_AUDIO_MAX_PAYLOAD,
};

struct tr_audio {
    tr_audio_pkt_cb on_opus_pkt;
    void *userdata;
    TailOpusEncoder *opus;

    float pcm_accum[TR_AUDIO_FRAME_SIZE * TR_AUDIO_CHANNELS];
    size_t accum_frames;
    tr_media_audio_clock_t clock;
    int64_t frame_pts_us;
    int64_t last_sent_pts_us;
    int clock_anchored;
    int has_sent;
    bool running;

#ifdef TAILREMOTE_HAS_PIPEWIRE
    struct pw_thread_loop *loop;
    struct pw_stream *stream;
#endif
};

#ifdef TAILREMOTE_HAS_PIPEWIRE

static pthread_once_t g_pw_init_once = PTHREAD_ONCE_INIT;

static void init_pipewire_once(void) {
    pw_init(NULL, NULL);
}

static int64_t monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000LL);
}

static void on_stream_state_changed(void *userdata,
                                    enum pw_stream_state old_state,
                                    enum pw_stream_state state,
                                    const char *error) {
    (void)userdata;
    (void)old_state;
    (void)state;
    (void)error;
}

static void on_stream_process(void *userdata) {
    struct tr_audio *audio = (struct tr_audio *)userdata;
    if (!audio || !audio->stream) {
        return;
    }

    struct pw_buffer *b = pw_stream_dequeue_buffer(audio->stream);
    if (!b) {
        return;
    }

    struct spa_buffer *buf = b->buffer;
    if (!buf || buf->n_datas < 1 || !buf->datas[0].data || !buf->datas[0].chunk) {
        pw_stream_queue_buffer(audio->stream, b);
        return;
    }

    const uint32_t offset = buf->datas[0].chunk->offset;
    const uint32_t size = buf->datas[0].chunk->size;
    const size_t stride = sizeof(float) * TR_AUDIO_CHANNELS;
    if (size < stride) {
        pw_stream_queue_buffer(audio->stream, b);
        return;
    }

    const float *src = (const float *)((const uint8_t *)buf->datas[0].data + offset);
    size_t frames_left = size / stride;
    const struct spa_meta_header *header = spa_buffer_find_meta_data(
        buf, SPA_META_Header, sizeof(struct spa_meta_header));
    const bool discontinuity = header && (header->flags & SPA_META_HEADER_FLAG_DISCONT);
    const bool has_pts = header && header->pts >= 0;
    const int64_t buf_pts_us = has_pts ? header->pts / 1000LL : monotonic_us();
    if (tr_media_audio_clock_sync(&audio->clock, buf_pts_us, has_pts ? 1 : 0,
                                  audio->last_sent_pts_us, audio->has_sent,
                                  TR_AUDIO_SAMPLE_RATE, TR_AUDIO_FRAME_SIZE,
                                  &audio->clock_anchored, discontinuity ? 1 : 0)) {
        audio->accum_frames = 0;
    }

    while (frames_left > 0) {
        const size_t need = (size_t)TR_AUDIO_FRAME_SIZE - audio->accum_frames;
        const size_t take = (frames_left < need) ? frames_left : need;
        const int64_t pts_us = tr_media_audio_take(&audio->clock, take, TR_AUDIO_SAMPLE_RATE);
        if (audio->accum_frames == 0) audio->frame_pts_us = pts_us;

        memcpy(audio->pcm_accum + audio->accum_frames * TR_AUDIO_CHANNELS,
               src,
               take * stride);
        audio->accum_frames += take;
        src += take * TR_AUDIO_CHANNELS;
        frames_left -= take;

        if (audio->accum_frames == TR_AUDIO_FRAME_SIZE) {
            if (audio->opus && audio->on_opus_pkt) {
                uint8_t pkt[TR_AUDIO_MAX_PACKET];
                int pkt_len = tailopus_encode_float(audio->opus,
                                                    audio->pcm_accum,
                                                    TR_AUDIO_FRAME_SIZE,
                                                    pkt,
                                                    (int)sizeof(pkt));
                if (pkt_len > 0) {
                    audio->last_sent_pts_us = audio->frame_pts_us;
                    audio->has_sent = 1;
                    audio->on_opus_pkt(pkt, (size_t)pkt_len, audio->frame_pts_us, audio->userdata);
                }
            }
            audio->accum_frames = 0;
        }
    }

    pw_stream_queue_buffer(audio->stream, b);
}

static void on_stream_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
    struct tr_audio *audio = userdata;
    if (id != SPA_PARAM_Format || !param) return;
    uint8_t storage[128];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    const struct spa_pod *meta = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    pw_stream_update_params(audio->stream, &meta, 1);
}

static const struct pw_stream_events k_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_stream_state_changed,
    .process = on_stream_process,
    .param_changed = on_stream_param_changed,
};

#endif /* TAILREMOTE_HAS_PIPEWIRE */

tr_audio_t *tr_audio_create(tr_audio_pkt_cb on_opus_pkt, void *userdata) {
    struct tr_audio *audio = (struct tr_audio *)calloc(1, sizeof(*audio));
    if (!audio) {
        return NULL;
    }

    audio->on_opus_pkt = on_opus_pkt;
    audio->userdata = userdata;
    audio->opus = tailopus_create(TR_AUDIO_SAMPLE_RATE, TR_AUDIO_CHANNELS, TR_AUDIO_BITRATE_BPS);
    if (!audio->opus) {
        free(audio);
        return NULL;
    }

    return audio;
}

int tr_audio_start(tr_audio_t *audio) {
    if (!audio) {
        return -1;
    }
    if (audio->running) {
        return 0;
    }

#ifdef TAILREMOTE_HAS_PIPEWIRE
    pthread_once(&g_pw_init_once, init_pipewire_once);

    audio->accum_frames = 0;
    memset(&audio->clock, 0, sizeof(audio->clock));
    audio->last_sent_pts_us = 0;
    audio->clock_anchored = 0;
    audio->has_sent = 0;

    audio->loop = pw_thread_loop_new("tailremote-audio", NULL);
    if (!audio->loop) {
        /* Gracefully no-op when PipeWire is unavailable (e.g. headless cloud VM). */
        return 0;
    }

    pw_thread_loop_lock(audio->loop);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_STREAM_CAPTURE_SINK, "true",
        PW_KEY_NODE_LATENCY, "960/48000",
        NULL);

    audio->stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(audio->loop),
        "tailremote-loopback",
        props,
        &k_stream_events,
        audio);

    if (!audio->stream) {
        pw_thread_loop_unlock(audio->loop);
        pw_thread_loop_destroy(audio->loop);
        audio->loop = NULL;
        return 0;
    }

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    info.format = SPA_AUDIO_FORMAT_F32;
    info.channels = TR_AUDIO_CHANNELS;
    info.rate = TR_AUDIO_SAMPLE_RATE;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;

    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    const enum pw_stream_flags flags =
        (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT |
                               PW_STREAM_FLAG_MAP_BUFFERS |
                               PW_STREAM_FLAG_RT_PROCESS);

    int rc = pw_stream_connect(audio->stream,
                               PW_DIRECTION_INPUT,
                               PW_ID_ANY,
                               flags,
                               params,
                               1);
    if (rc < 0) {
        pw_stream_destroy(audio->stream);
        audio->stream = NULL;
        pw_thread_loop_unlock(audio->loop);
        pw_thread_loop_destroy(audio->loop);
        audio->loop = NULL;
        /* Graceful no-op when no PipeWire daemon is running. */
        return 0;
    }

    if (pw_thread_loop_start(audio->loop) < 0) {
        pw_stream_disconnect(audio->stream);
        pw_stream_destroy(audio->stream);
        audio->stream = NULL;
        pw_thread_loop_unlock(audio->loop);
        pw_thread_loop_destroy(audio->loop);
        audio->loop = NULL;
        return 0;
    }

    pw_thread_loop_unlock(audio->loop);
    audio->running = true;
    return 0;
#else
    audio->running = true;
    return 0;
#endif
}

void tr_audio_stop(tr_audio_t *audio) {
    if (!audio || !audio->running) {
        return;
    }

#ifdef TAILREMOTE_HAS_PIPEWIRE
    if (audio->loop) {
        pw_thread_loop_lock(audio->loop);
        if (audio->stream) {
            pw_stream_disconnect(audio->stream);
            pw_stream_destroy(audio->stream);
            audio->stream = NULL;
        }
        pw_thread_loop_unlock(audio->loop);
        pw_thread_loop_stop(audio->loop);
        pw_thread_loop_destroy(audio->loop);
        audio->loop = NULL;
    }
#endif

    audio->accum_frames = 0;
    memset(&audio->clock, 0, sizeof(audio->clock));
    audio->last_sent_pts_us = 0;
    audio->clock_anchored = 0;
    audio->has_sent = 0;
    audio->running = false;
}

void tr_audio_destroy(tr_audio_t *audio) {
    if (!audio) {
        return;
    }
    tr_audio_stop(audio);
    if (audio->opus) {
        tailopus_destroy(audio->opus);
        audio->opus = NULL;
    }
    free(audio);
}
