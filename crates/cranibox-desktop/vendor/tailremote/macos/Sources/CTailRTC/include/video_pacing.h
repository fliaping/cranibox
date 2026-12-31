#pragma once

#include "../../../../tailrtc/include/tailrtc.h"

uint32_t tailrtc_burst_delivery_bps(const tailrtc_t *rtc);
void tailrtc_set_burst_pacing(tailrtc_t *rtc, int enabled);
