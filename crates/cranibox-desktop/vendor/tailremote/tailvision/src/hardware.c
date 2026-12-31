#include "internal.h"

tailvision_control tailvision_select_control(bool bitrate_available, uint32_t low_bytes,
                                            uint32_t high_bytes) {
    if (low_bytes && high_bytes > low_bytes) return TAILVISION_QUALITY;
    return bitrate_available ? TAILVISION_BITRATE : TAILVISION_NONE;
}

bool tailvision_has_headroom(uint64_t pixels, double minimum_interval, double pixel_rate) {
    if (!pixels || !tv_finite(minimum_interval) || !tv_finite(pixel_rate) ||
        minimum_interval <= 0 || pixel_rate <= 0) return false;
    if (minimum_interval > 1 && pixel_rate >= DBL_MAX / minimum_interval) return true;
    return (double)pixels < pixel_rate * minimum_interval;
}

void tailvision_consider_motion(tailvision_motion_mode *best, int32_t id,
                                uint32_t horizontal, uint32_t vertical, bool cached) {
    uint64_t area = (uint64_t)horizontal * vertical;
    if (!best || cached || area <= best->area) return;
    best->area = area;
    best->id = id;
}
