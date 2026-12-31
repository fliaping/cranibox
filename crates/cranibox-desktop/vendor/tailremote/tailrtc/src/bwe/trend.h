#ifndef TAILRTC_BWE_TREND_H
#define TAILRTC_BWE_TREND_H

#include "../tailrtc_internal.h"

#include <math.h>

#define BWE_BURST_GROUP_US     5000LL
#define BWE_BURST_MAX_RECV_US  35000LL
#define BWE_TREND_GAIN         4.0
#define BWE_TREND_SMOOTH       0.9
#define BWE_K_UP               0.0087
#define BWE_K_DOWN             0.00018
#define BWE_MIN_THRESH_MS      6.0
#define BWE_MAX_THRESH_MS      600.0
#define BWE_MAX_THRESH_DT_MS   100.0
#define BWE_OVERUSE_TIME_MS    85.0

static void trendline_reset_bursts(tailrtc_bwe_t *bwe)
{
    bwe->prev_burst.valid = 0;
    bwe->cur_burst.valid = 0;
    bwe->accumulated_delay_ms = 0.0;
    bwe->smoothed_delay_ms = 0.0;
    bwe->has_first_arrival = 0;
    bwe->prev_modified_trend = 0.0;
    bwe->threshold_ms = 12.5;
    bwe->trend_count = 0;
    bwe->trend_head = 0;
    bwe->overuse_time_ms = -1.0;
    bwe->overuse_counter = 0;
    bwe->bw_state = TAILRTC_BW_NORMAL;
}

static double trendline_linear_fit(const tailrtc_bwe_t *bwe)
{
    size_t count = bwe->trend_count;
    if (count > TAILRTC_BWE_TREND_WINDOW) {
        count = TAILRTC_BWE_TREND_WINDOW;
    }
    if (count < 2u) {
        return 0.0;
    }
    double sum_x = 0.0;
    double sum_y = 0.0;
    for (size_t i = 0; i < count; i++) {
        sum_x += bwe->trend_hist[i].arrival_ms;
        sum_y += bwe->trend_hist[i].smoothed_delay_ms;
    }
    double x_avg = sum_x / (double)count;
    double y_avg = sum_y / (double)count;
    double num = 0.0;
    double den = 0.0;
    for (size_t i = 0; i < count; i++) {
        double dx = bwe->trend_hist[i].arrival_ms - x_avg;
        double dy = bwe->trend_hist[i].smoothed_delay_ms - y_avg;
        num += dx * dy;
        den += dx * dx;
    }
    if (!isfinite(den) || den <= 1e-9 || !isfinite(num)) {
        return 0.0;
    }
    double slope = num / den;
    return isfinite(slope) ? slope : 0.0;
}

static void trendline_update(tailrtc_bwe_t *bwe, double recv_time_ms, double delay_delta_ms)
{
    if (!isfinite(recv_time_ms) || !isfinite(delay_delta_ms)) {
        return;
    }
    if (!bwe->has_first_arrival) {
        bwe->has_first_arrival = 1;
        bwe->first_arrival_ms = recv_time_ms;
        bwe->last_trend_arrival_ms = recv_time_ms;
    }

    double delta_t_ms = recv_time_ms - bwe->last_trend_arrival_ms;
    if (!isfinite(delta_t_ms) || delta_t_ms < 0.0) {
        delta_t_ms = 0.0;
    }
    if (delta_t_ms > 500.0) {
        delta_t_ms = 500.0;
    }
    bwe->last_trend_arrival_ms = recv_time_ms;

    if (bwe->num_deltas < 1000u) {
        bwe->num_deltas++;
    } else {
        bwe->num_deltas = 1000u;
    }

    double acc = bwe->accumulated_delay_ms + delay_delta_ms;
    if (!isfinite(acc)) {
        acc = 0.0;
    }
    bwe->accumulated_delay_ms = acc;
    double sm = BWE_TREND_SMOOTH * bwe->smoothed_delay_ms +
                (1.0 - BWE_TREND_SMOOTH) * bwe->accumulated_delay_ms;
    if (!isfinite(sm)) {
        sm = 0.0;
    }
    bwe->smoothed_delay_ms = sm;

    double rel_arrival_ms = recv_time_ms - bwe->first_arrival_ms;
    if (!isfinite(rel_arrival_ms)) {
        rel_arrival_ms = 0.0;
    }
    size_t head = bwe->trend_head % TAILRTC_BWE_TREND_WINDOW;
    bwe->trend_hist[head].arrival_ms = rel_arrival_ms;
    bwe->trend_hist[head].smoothed_delay_ms = bwe->smoothed_delay_ms;
    bwe->trend_head = (head + 1u) % TAILRTC_BWE_TREND_WINDOW;
    if (bwe->trend_count < TAILRTC_BWE_TREND_WINDOW) {
        bwe->trend_count++;
    }

    double trend = 0.0;
    if (bwe->trend_count >= 5u) {
        trend = trendline_linear_fit(bwe);
    }

    double min_deltas = bwe->num_deltas < 60u ? (double)bwe->num_deltas : 60.0;
    double modified_trend = min_deltas * trend * BWE_TREND_GAIN;
    if (!isfinite(modified_trend)) {
        modified_trend = 0.0;
    }

    if (modified_trend > bwe->threshold_ms) {
        if (bwe->overuse_time_ms < 0.0) {
            bwe->overuse_time_ms = delta_t_ms * 0.5;
        } else if (bwe->overuse_time_ms < 1e9) {
            bwe->overuse_time_ms += delta_t_ms;
        }
        if (bwe->overuse_counter < 1000) {
            bwe->overuse_counter++;
        } else {
            bwe->overuse_counter = 1000;
        }
        if (bwe->overuse_time_ms > BWE_OVERUSE_TIME_MS &&
            bwe->overuse_counter > 1 &&
            modified_trend >= bwe->prev_modified_trend) {
            bwe->overuse_time_ms = 0.0;
            bwe->overuse_counter = 0;
            bwe->bw_state = TAILRTC_BW_OVERUSE;
        }
    } else if (modified_trend < -bwe->threshold_ms) {
        bwe->overuse_time_ms = -1.0;
        bwe->overuse_counter = 0;
        bwe->bw_state = TAILRTC_BW_UNDERUSE;
    } else {
        bwe->overuse_time_ms = -1.0;
        bwe->overuse_counter = 0;
        bwe->bw_state = TAILRTC_BW_NORMAL;
    }

    double abs_trend = fabs(modified_trend);
    if (abs_trend <= bwe->threshold_ms + 15.0) {
        double thresh_dt_ms = (delta_t_ms > BWE_MAX_THRESH_DT_MS) ? BWE_MAX_THRESH_DT_MS : delta_t_ms;
        if (abs_trend < bwe->threshold_ms) {
            bwe->threshold_ms -= BWE_K_DOWN * bwe->threshold_ms * thresh_dt_ms;
        } else {
            bwe->threshold_ms += BWE_K_UP * (abs_trend - bwe->threshold_ms) * thresh_dt_ms;
        }
        if (!isfinite(bwe->threshold_ms) || bwe->threshold_ms < BWE_MIN_THRESH_MS) bwe->threshold_ms = BWE_MIN_THRESH_MS;
        if (bwe->threshold_ms > BWE_MAX_THRESH_MS) bwe->threshold_ms = BWE_MAX_THRESH_MS;
    }

    bwe->prev_modified_trend = modified_trend;
}

static void burst_add_packet(tailrtc_bwe_t *bwe, int64_t send_us, int64_t recv_us)
{
    if (!bwe->cur_burst.valid) {
        bwe->cur_burst.valid = 1;
        bwe->cur_burst.first_send_us = send_us;
        bwe->cur_burst.last_send_us = send_us;
        bwe->cur_burst.first_recv_us = recv_us;
        bwe->cur_burst.last_recv_us = recv_us;
        return;
    }

    if (send_us < bwe->cur_burst.first_send_us) {
        return;
    }

    if (bwe_sub_i64(send_us, bwe->cur_burst.first_send_us) <= BWE_BURST_GROUP_US &&
        bwe_sub_i64(recv_us, bwe->cur_burst.first_recv_us) <= BWE_BURST_MAX_RECV_US) {
        if (send_us >= bwe->cur_burst.last_send_us) {
            bwe->cur_burst.last_send_us = send_us;
            bwe->cur_burst.last_recv_us = recv_us;
        }
        return;
    }

    if (bwe->prev_burst.valid) {
        double send_delta_ms = (double)bwe_sub_i64(bwe->cur_burst.last_send_us, bwe->prev_burst.last_send_us) / 1000.0;
        double recv_delta_ms = (double)bwe_sub_i64(bwe->cur_burst.last_recv_us, bwe->prev_burst.last_recv_us) / 1000.0;
        if (send_delta_ms >= 0.0 && send_delta_ms < 1000.0 &&
            (send_delta_ms > 0.0 || recv_delta_ms > 5.0) &&
            recv_delta_ms > -1000.0 && recv_delta_ms < 2000.0) {
            double delay_delta_ms = recv_delta_ms - send_delta_ms;
            double recv_time_ms = (double)bwe->cur_burst.last_recv_us / 1000.0;
            trendline_update(bwe, recv_time_ms, delay_delta_ms);
        }
    }

    bwe->prev_burst = bwe->cur_burst;
    bwe->cur_burst.valid = 1;
    bwe->cur_burst.first_send_us = send_us;
    bwe->cur_burst.last_send_us = send_us;
    bwe->cur_burst.first_recv_us = recv_us;
    bwe->cur_burst.last_recv_us = recv_us;
}

#endif
