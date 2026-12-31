#pragma once

#include "../tailvision/include/tailvision.h"

typedef struct {
    uint32_t maximum_bps;
    bool data_saver;
} tr_video_budget_t;

static inline uint32_t tr_video_limit(tr_video_budget_t budget, uint32_t width,
                                      uint32_t height, uint16_t fps) {
    if (!budget.data_saver) return budget.maximum_bps;
    uint32_t maximum = budget.maximum_bps < 3000000u ? budget.maximum_bps : 3000000u;
    uint32_t cap = tailvision_bitrate_limit(true, width, height, fps, maximum);
    return cap < 300000u ? 300000u : cap;
}

static inline uint32_t tr_video_motion_limit(uint32_t cap) {
    uint32_t rate = (uint32_t)((uint64_t)cap * 4u / 5u);
    return rate < 300000u ? 300000u : rate;
}

static inline uint32_t tr_video_frame_rate(uint64_t *last_us, uint64_t now_us, uint32_t fps,
                                           uint32_t target, uint32_t motion_limit, bool key) {
    uint64_t prev = *last_us;
    *last_us = now_us;
    if (!key && fps && motion_limit && target > motion_limit && prev && now_us > prev &&
        now_us - prev <= 2000000u / fps) return motion_limit;
    return target;
}
