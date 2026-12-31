#ifndef TAILRTC_BWE_PACER_H
#define TAILRTC_BWE_PACER_H

#include <math.h>

enum { AUDIO_VIDEO_BURST_LIMIT = 16384 };

static int compute_pacer_params(const tailrtc_t *rtc,
                                uint64_t now_us,
                                double *out_pacing_bps,
                                double *out_max_burst_bytes,
                                double *out_max_debt_bytes)
{
    double target_bps = (double)(rtc->bwe.target_bps > 0 ? rtc->bwe.target_bps : 4000000u);
    int in_overuse = (rtc->bwe.bw_state == TAILRTC_BW_OVERUSE || rtc->bwe.rate_state == 2);
    int clean_lan = is_clean_lan_path(rtc, now_us);
    double pacing_mult = in_overuse ? 1.4 : (clean_lan ? 2.5 : 1.75);
    double pacing_floor = in_overuse ? 1200000.0 : (clean_lan ? 2500000.0 : 1800000.0);
    int pace_for_audio = clean_lan && rtc->last_audio_send_us;
    double pacing_bps = target_bps * pacing_mult;
    if (pace_for_audio) {
        double delivery = rtc->bwe.burst_delivery_bps;
        pacing_bps = delivery > 0.0 ? clamp_f64(delivery * 0.85, target_bps * 1.1, 240000000.0)
                                    : 240000000.0;
    }
    if (pacing_bps < pacing_floor) pacing_bps = pacing_floor;
    double max_burst_bytes;
    double max_debt_bytes;
    if (clean_lan) {
        max_debt_bytes = clamp_f64((pacing_bps / 8.0) * 0.004, 1500.0, 32768.0);
        if (pace_for_audio) {
            max_burst_bytes = clamp_f64((pacing_bps / 8.0) * 0.001, 1500.0, AUDIO_VIDEO_BURST_LIMIT);
        } else {
            max_burst_bytes = (pacing_bps / 8.0) * 0.040;
            if (max_burst_bytes < 262144.0) max_burst_bytes = 262144.0;
        }
    } else if (in_overuse) {
        max_burst_bytes = clamp_f64((pacing_bps / 8.0) * 0.010, 4096.0, 8192.0);
        max_debt_bytes = max_burst_bytes;
    } else {
        max_burst_bytes = clamp_f64((pacing_bps / 8.0) * 0.012, 6144.0, 49152.0);
        max_debt_bytes = max_burst_bytes;
    }
    int limited = 0;
    if (atomic_load_explicit(&rtc->pace_video_bursts, memory_order_relaxed) && rtc->bwe.last_send_us > 0) {
        double delivery = tailrtc_bwe_burst_bps(&rtc->bwe);
        double cap = pacing_bps;
        int opening = rtc->io_rtt_ms <= 0 || rtc->bwe.acked_bps <= 0;
        int64_t feedback = rtc->bwe.last_owd_us;
        if (rtc->bwe.sender_idle_gap_us > feedback) feedback = rtc->bwe.sender_idle_gap_us;
        int stalled = feedback > 0 && rtc->bwe.last_send_us - feedback > 100000;
        if (stalled) {
            cap = fmax(pacing_floor, fmin(target_bps, rtc->bwe.acked_bps));
        } else if (opening) {
            cap = target_bps;
        } else if (!clean_lan && delivery > 0 && delivery < 1.5 * rtc->bwe.max_bps) {
            cap = fmax(pacing_floor, delivery);
        }
        if (cap < pacing_bps) {
            limited = 1;
            pacing_bps = cap;
            max_burst_bytes = stalled ? 0 : (opening ? 1500.0 : TAILRTC_BWE_BURST_BYTES);
            max_debt_bytes = 1500.0;
        }
    }
    if (out_pacing_bps) *out_pacing_bps = pacing_bps;
    if (out_max_burst_bytes) *out_max_burst_bytes = max_burst_bytes;
    if (out_max_debt_bytes) *out_max_debt_bytes = max_debt_bytes;
    return limited;
}

static int refill_pacer_tokens(tailrtc_t *rtc,
                               double *out_pacing_bps,
                               double *out_max_burst_bytes,
                               double *out_max_debt_bytes)
{
    uint64_t now_us = tailrtc_now_us();
    double pacing_bps = 2500000.0, max_burst_bytes = 65536.0, max_debt_bytes = 16384.0;
    int limited = compute_pacer_params(rtc, now_us, &pacing_bps, &max_burst_bytes, &max_debt_bytes);
    if (rtc->pacer_last_us == 0) {
        rtc->pacer_last_us = now_us;
        rtc->pacer_tokens_bytes = max_burst_bytes;
    }
    uint64_t dt_us = (now_us > rtc->pacer_last_us) ? (now_us - rtc->pacer_last_us) : 0ULL;
    if (dt_us > 50000ULL) dt_us = 50000ULL;
    rtc->pacer_last_us = now_us;

    rtc->pacer_tokens_bytes += (pacing_bps / 8.0) * ((double)dt_us / 1e6);
    if (rtc->pacer_tokens_bytes > max_burst_bytes) rtc->pacer_tokens_bytes = max_burst_bytes;
    if (out_pacing_bps) *out_pacing_bps = pacing_bps;
    if (out_max_burst_bytes) *out_max_burst_bytes = max_burst_bytes;
    if (out_max_debt_bytes) *out_max_debt_bytes = max_debt_bytes;
    return limited;
}

#endif
