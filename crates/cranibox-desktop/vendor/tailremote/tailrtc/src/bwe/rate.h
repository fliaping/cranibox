#ifndef TAILRTC_BWE_RATE_H
#define TAILRTC_BWE_RATE_H

#include "../tailrtc_internal.h"

#define BWE_ACK_WINDOW_US      350000LL
#define BWE_FAST_ACK_WINDOW_US 120000LL
#define BWE_SENT_BUCKET_US     20000LL

static uint32_t clamp_u32(double v, uint32_t lo, uint32_t hi)
{
    if (v < (double)lo) return lo;
    if (v > (double)hi) return hi;
    return (uint32_t)v;
}

static void rate_window_estimate(const tailrtc_bwe_ack_sample_t *ring,
                                 size_t count,
                                 int64_t now_us,
                                 int64_t window_us,
                                 int use_ema,
                                 double *io_bps)
{
    int64_t win_start_us = now_us;
    int64_t fallback_start_us = 0;
    int has_fallback = 0;
    for (size_t i = 0; i < count; i++) {
        int64_t t = ring[i].time_us;
        if (now_us > t) {
            int64_t age = now_us - t;
            if (age <= window_us) {
                if (t < win_start_us) win_start_us = t;
            } else if (age <= 1000000LL) {
                if (!has_fallback || t > fallback_start_us) {
                    fallback_start_us = t;
                    has_fallback = 1;
                }
            }
        }
    }
    if (win_start_us == now_us && !use_ema) {
        *io_bps = 0.0;
        return;
    }
    if (win_start_us == now_us && has_fallback) win_start_us = fallback_start_us;
    if (now_us <= win_start_us) return;

    int64_t span_us = now_us - win_start_us;
    if (span_us < 40000LL) return;

    uint64_t sum_bytes = 0;
    for (size_t i = 0; i < count; i++) {
        int64_t t = ring[i].time_us;
        if (t > win_start_us && t <= now_us) sum_bytes += ring[i].bytes;
    }
    if (sum_bytes > 0u) {
        if (!use_ema && sum_bytes < 2400u) {
            *io_bps = 0.0;
            return;
        }
        double inst_bps = ((double)sum_bytes * 8.0 * 1e6) / (double)span_us;
        if (!use_ema || *io_bps <= 0.0) {
            *io_bps = inst_bps;
        } else {
            double alpha = (inst_bps < *io_bps) ? 0.55 : 0.35;
            *io_bps = (1.0 - alpha) * (*io_bps) + alpha * inst_bps;
        }
    }
}

static void sent_estimator_update(tailrtc_bwe_t *bwe, int64_t send_time_us, uint32_t sent_bytes)
{
    if (sent_bytes == 0u) return;
    if (bwe->sent_rate_count > 0u &&
        send_time_us >= bwe->sent_bucket_start_us &&
        (send_time_us - bwe->sent_bucket_start_us) < BWE_SENT_BUCKET_US) {
        size_t last = (bwe->sent_rate_head + TAILRTC_BWE_ACK_WINDOW - 1u) % TAILRTC_BWE_ACK_WINDOW;
        bwe->sent_rate_ring[last].bytes += sent_bytes;
        bwe->sent_rate_ring[last].time_us = send_time_us;
        return;
    }
    bwe->sent_rate_ring[bwe->sent_rate_head].time_us = send_time_us;
    bwe->sent_rate_ring[bwe->sent_rate_head].bytes = sent_bytes;
    bwe->sent_rate_head = (bwe->sent_rate_head + 1u) % TAILRTC_BWE_ACK_WINDOW;
    if (bwe->sent_rate_count < TAILRTC_BWE_ACK_WINDOW) bwe->sent_rate_count++;
    bwe->sent_bucket_start_us = send_time_us;
    rate_window_estimate(bwe->sent_rate_ring, bwe->sent_rate_count, send_time_us,
                         BWE_ACK_WINDOW_US, 1, &bwe->sent_bps);
}

static int bwe_is_idle_alr(const tailrtc_bwe_t *bwe)
{
    return (bwe->sent_bps > 0.0 && bwe->sent_bps < 500000.0 &&
            bwe->sent_bps < 0.5 * (double)bwe->delay_target_bps &&
            bwe->sent_bps < 0.5 * (double)bwe->target_bps);
}

static int bwe_is_low_idle(const tailrtc_bwe_t *bwe)
{
    return bwe_is_idle_alr(bwe) ||
           (bwe->sent_bps > 0.0 && bwe->sent_bps < 1000000.0 &&
            bwe->sent_bps < 0.25 * (double)bwe->delay_target_bps &&
            bwe->acked_bps >= 0.50 * bwe->sent_bps &&
            bwe->last_loss_rate < 0.02);
}

static int bwe_is_semi_idle_healthy(const tailrtc_bwe_t *bwe)
{
    return (bwe->sent_bps > 0.0 &&
            bwe->sent_bps < 2500000.0 &&
            bwe->sent_bps < 0.20 * (double)bwe->delay_target_bps &&
            bwe->acked_bps >= 0.50 * bwe->sent_bps &&
            bwe->last_loss_rate < 0.02);
}

static void ack_estimator_update(tailrtc_bwe_t *bwe, int64_t now_us, uint32_t acked_bytes)
{
    if (acked_bytes == 0u) return;
    bwe->ack_ring[bwe->ack_head].time_us = now_us;
    bwe->ack_ring[bwe->ack_head].bytes = acked_bytes;
    bwe->ack_head = (bwe->ack_head + 1u) % TAILRTC_BWE_ACK_WINDOW;
    if (bwe->ack_count < TAILRTC_BWE_ACK_WINDOW) bwe->ack_count++;
    rate_window_estimate(bwe->ack_ring, bwe->ack_count, now_us,
                         BWE_ACK_WINDOW_US, 1, &bwe->acked_bps);
    rate_window_estimate(bwe->ack_ring, bwe->ack_count, now_us,
                         BWE_FAST_ACK_WINDOW_US, 0, &bwe->fast_acked_bps);
}

static int bwe_is_severe_mismatch(const tailrtc_bwe_t *bwe)
{
    return bwe->qdelay_ms > 75.0 &&
           bwe->fast_acked_bps > 0.0 &&
           bwe->sent_bps >= 2500000.0 &&
           bwe->fast_acked_bps < 0.55 * bwe->sent_bps &&
           (bwe->acked_bps <= 0.0 || bwe->acked_bps < 0.72 * bwe->sent_bps);
}

static double bwe_wan_factor(const tailrtc_bwe_t *bwe)
{
    double rtt_ms = (bwe->min_rtt_ms > 0.0) ? bwe->min_rtt_ms : bwe->rtt_ms;
    if (rtt_ms <= 20.0) return 0.0;
    if (rtt_ms >= 80.0) return 1.0;
    return (rtt_ms - 20.0) / 60.0;
}

#endif
