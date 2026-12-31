#pragma once

#include <stdint.h>

#define TR_SETTLE_STEPS 12u

static inline int64_t tr_refresh_delay_us(unsigned step) {
    static const uint16_t ms[TR_SETTLE_STEPS + 1] = {
        35, 50, 70, 95, 120, 150, 180, 200, 210, 220, 250, 280, 2000
    };
    return (int64_t)ms[step] * 1000;
}

static inline uint32_t tr_refresh_fps(unsigned step, uint32_t fps) {
    return step >= 3 && fps > 6 ? 6 : fps;
}
