#include "include/video_pacing.h"
#include "../../../tailrtc/src/tailrtc_media.c"

uint32_t tailrtc_burst_delivery_bps(const tailrtc_t *rtc)
{
    return tailrtc_bwe_burst_bps(&rtc->bwe);
}

void tailrtc_set_burst_pacing(tailrtc_t *rtc, int enabled)
{
    atomic_store_explicit(&rtc->pace_video_bursts, enabled, memory_order_relaxed);
}
