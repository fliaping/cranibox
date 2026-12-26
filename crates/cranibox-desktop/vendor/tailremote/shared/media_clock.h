#pragma once

#include <stdint.h>

enum {
    TR_AUDIO_MAX_DRIFT_SAMPLES = 2400, /* 50 ms at 48 kHz */
    TR_AUDIO_MAX_DRIFT_US      = 50000 /* 50 ms */
};

typedef struct {
    int64_t anchor_pts_us;
    uint64_t frames_since_anchor;
} tr_media_audio_clock_t;

typedef struct {
    uint32_t rtp_ts;
    uint32_t last_sent_ts;
    int anchored;
    int has_sent;
} tr_media_audio_rtp_clock_t;

static inline int64_t tr_media_audio_take(tr_media_audio_clock_t *clock,
                                         uint64_t frames, uint32_t sample_rate) {
    int64_t pts_us = clock->anchor_pts_us +
        (int64_t)(clock->frames_since_anchor * 1000000ULL / sample_rate);
    clock->frames_since_anchor += frames;
    return pts_us;
}

static inline int tr_media_audio_clock_sync(tr_media_audio_clock_t *clock,
                                            int64_t buffer_pts_us, int has_buffer_pts,
                                            int64_t last_sent_pts_us, int has_sent,
                                            uint32_t sample_rate, uint32_t frame_samples,
                                            int *anchored, int discontinuity) {
    const int64_t min_step_us = (int64_t)((uint64_t)frame_samples * 1000000ULL / sample_rate);
    if (!*anchored || discontinuity) {
        int64_t next_us = buffer_pts_us;
        if (has_sent && next_us < last_sent_pts_us + min_step_us) {
            next_us = last_sent_pts_us + min_step_us;
        }
        clock->anchor_pts_us = next_us;
        clock->frames_since_anchor = 0;
        *anchored = 1;
        return 1;
    }
    if (has_buffer_pts) {
        int64_t expected_us = clock->anchor_pts_us +
            (int64_t)(clock->frames_since_anchor * 1000000ULL / sample_rate);
        int64_t drift = buffer_pts_us - expected_us;
        int reanchor = has_sent
            ? (drift > TR_AUDIO_MAX_DRIFT_US)
            : (drift > TR_AUDIO_MAX_DRIFT_US || drift < -TR_AUDIO_MAX_DRIFT_US);
        if (reanchor) {
            int64_t next_us = buffer_pts_us;
            if (has_sent && next_us < last_sent_pts_us + min_step_us) {
                next_us = last_sent_pts_us + min_step_us;
            }
            clock->anchor_pts_us = next_us;
            clock->frames_since_anchor = 0;
            return 1;
        }
    }
    return 0;
}

static inline int tr_media_audio_rtp_sync(tr_media_audio_rtp_clock_t *clock,
                                          uint32_t buffer_ts, int has_buffer_ts,
                                          uint32_t accum_frames, uint32_t frame_samples,
                                          int discontinuity) {
    if (!clock->anchored || discontinuity) {
        uint32_t next_ts = buffer_ts;
        if (clock->has_sent && (int32_t)(next_ts - clock->last_sent_ts) < (int32_t)frame_samples) {
            next_ts = clock->last_sent_ts + frame_samples;
        }
        clock->rtp_ts = next_ts;
        clock->anchored = 1;
        return 1;
    }
    if (has_buffer_ts) {
        int32_t drift = (int32_t)(buffer_ts - (clock->rtp_ts + accum_frames));
        int reanchor = clock->has_sent
            ? (drift > TR_AUDIO_MAX_DRIFT_SAMPLES)
            : (drift > TR_AUDIO_MAX_DRIFT_SAMPLES || drift < -TR_AUDIO_MAX_DRIFT_SAMPLES);
        if (reanchor) {
            uint32_t next_ts = buffer_ts;
            if (clock->has_sent && (int32_t)(next_ts - clock->last_sent_ts) < (int32_t)frame_samples) {
                next_ts = clock->last_sent_ts + frame_samples;
            }
            clock->rtp_ts = next_ts;
            return 1;
        }
    }
    return 0;
}

static inline uint32_t tr_media_audio_rtp_commit(tr_media_audio_rtp_clock_t *clock,
                                                 uint32_t frame_samples) {
    uint32_t sent = clock->rtp_ts;
    clock->last_sent_ts = sent;
    clock->has_sent = 1;
    clock->rtp_ts += frame_samples;
    return sent;
}

static inline uint64_t tr_media_video_pts_us(uint64_t *last_pts_us, uint64_t pts_us) {
    uint64_t last_tick = *last_pts_us * 9ULL / 100ULL;
    if (pts_us * 9ULL / 100ULL <= last_tick) {
        pts_us = ((last_tick + 1ULL) * 100ULL + 8ULL) / 9ULL;
    }
    *last_pts_us = pts_us;
    return pts_us;
}
