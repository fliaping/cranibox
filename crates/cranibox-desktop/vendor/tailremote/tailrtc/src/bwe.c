#include "tailrtc_internal.h"

#include <math.h>
#include <string.h>

#define BWE_DEFAULT_MIN_BPS 300000u
#define BWE_DEFAULT_MAX_BPS 25000000u

#include "bwe/rate.h"
#include "bwe/trend.h"
#include "bwe/owd.h"
#include "bwe/loss.h"

void tailrtc_bwe_init(tailrtc_bwe_t *bwe, uint32_t min_bps, uint32_t max_bps)
{
    if (!bwe) return;
    memset(bwe, 0, sizeof(*bwe));
    atomic_init(&bwe->smoothed_burst_bps, 0);
    bwe->min_bps = min_bps > 0 ? min_bps : BWE_DEFAULT_MIN_BPS;
    bwe->max_bps = max_bps > 0 ? max_bps : BWE_DEFAULT_MAX_BPS;
    if (bwe->max_bps < bwe->min_bps) bwe->max_bps = bwe->min_bps;

    uint32_t start_bps = clamp_u32(4000000.0, bwe->min_bps, bwe->max_bps);
    bwe->delay_target_bps = start_bps;
    bwe->loss_target_bps = bwe->max_bps;
    bwe->target_bps = start_bps;
    bwe->last_notified_bps = start_bps;
    bwe->threshold_ms = 12.5;
    bwe->bw_state = TAILRTC_BW_NORMAL;
    bwe->rate_state = 0; /* INCREASE */
    bwe->loss_win_id = 1u;
}

void tailrtc_bwe_set_limits(tailrtc_bwe_t *bwe, uint32_t min_bps, uint32_t max_bps)
{
    if (!bwe) return;
    if (min_bps > 0) bwe->min_bps = min_bps;
    if (max_bps > 0) bwe->max_bps = max_bps;
    if (bwe->max_bps < bwe->min_bps) bwe->max_bps = bwe->min_bps;
    bwe->delay_target_bps = clamp_u32((double)bwe->delay_target_bps, bwe->min_bps, bwe->max_bps);
    bwe->loss_target_bps = clamp_u32((double)bwe->loss_target_bps, bwe->min_bps, bwe->max_bps);
    uint32_t combined = bwe->delay_target_bps < bwe->loss_target_bps
        ? bwe->delay_target_bps : bwe->loss_target_bps;
    bwe->target_bps = clamp_u32((double)combined, bwe->min_bps, bwe->max_bps);
}

void tailrtc_bwe_on_rtt(tailrtc_bwe_t *bwe, double rtt_ms, int64_t now_us)
{
    if (!bwe || !isfinite(rtt_ms) || rtt_ms <= 0.0) return;
    bwe->rtt_ms = rtt_ms;
    if (bwe->rtt_win_cur_ms <= 0.0) {
        bwe->rtt_win_cur_ms = rtt_ms;
        bwe->rtt_win_prev_ms = rtt_ms;
        bwe->rtt_win_start_us = now_us;
    } else if (now_us > 0 && bwe->rtt_win_start_us == 0) {
        bwe->rtt_win_start_us = now_us;
        if (rtt_ms < bwe->rtt_win_cur_ms) bwe->rtt_win_cur_ms = rtt_ms;
    } else if (now_us > bwe->rtt_win_start_us &&
               bwe_sub_i64(now_us, bwe->rtt_win_start_us) >= 5000000LL) {
        if (bwe_sub_i64(now_us, bwe->rtt_win_start_us) >= 10000000LL) {
            bwe->rtt_win_prev_ms = rtt_ms;
        } else {
            bwe->rtt_win_prev_ms = bwe->rtt_win_cur_ms;
        }
        bwe->rtt_win_cur_ms = rtt_ms;
        bwe->rtt_win_start_us = now_us;
    } else if (rtt_ms < bwe->rtt_win_cur_ms) {
        bwe->rtt_win_cur_ms = rtt_ms;
    }
    bwe->min_rtt_ms = (bwe->rtt_win_prev_ms > 0.0 && bwe->rtt_win_prev_ms < bwe->rtt_win_cur_ms)
        ? bwe->rtt_win_prev_ms : bwe->rtt_win_cur_ms;
}

int tailrtc_bwe_on_initial_rtt(tailrtc_bwe_t *bwe, double rtt_ms, uint32_t *out_new_target_bps)
{
    if (!bwe || !isfinite(rtt_ms) || rtt_ms <= 0.0) return 0;
    tailrtc_bwe_on_rtt(bwe, rtt_ms, bwe->last_rate_update_us);
    if (rtt_ms >= 20.0) return 0;
    if (bwe->had_overuse || bwe->num_deltas != 0) return 0;
    double start_bps;
    if (rtt_ms < 15.0) {
        start_bps = (bwe->max_bps >= 30000000u) ? 18000000.0 : 12000000.0;
    } else {
        start_bps = 10000000.0;
    }
    uint32_t init_start = clamp_u32(start_bps, bwe->min_bps, bwe->max_bps);
    if (init_start <= bwe->delay_target_bps) return 0;
    bwe->delay_target_bps = init_start;
    uint32_t combined = bwe->delay_target_bps < bwe->loss_target_bps
        ? bwe->delay_target_bps : bwe->loss_target_bps;
    bwe->target_bps = clamp_u32((double)combined, bwe->min_bps, bwe->max_bps);
    bwe->last_notified_bps = bwe->target_bps;
    if (out_new_target_bps) *out_new_target_bps = bwe->target_bps;
    return 1;
}

static int fb_bitmap_test(const tailrtc_bwe_t *bwe, uint16_t seq)
{
    uint16_t idx = (uint16_t)(seq & TAILRTC_BWE_FB_MASK);
    return (bwe->fb_reported[idx >> 6] & (1ULL << (idx & 63u))) != 0u;
}

static void fb_bitmap_set(tailrtc_bwe_t *bwe, uint16_t seq)
{
    uint16_t idx = (uint16_t)(seq & TAILRTC_BWE_FB_MASK);
    bwe->fb_reported[idx >> 6] |= (1ULL << (idx & 63u));
}

static void fb_bitmap_clear(tailrtc_bwe_t *bwe, uint16_t seq)
{
    uint16_t idx = (uint16_t)(seq & TAILRTC_BWE_FB_MASK);
    bwe->fb_reported[idx >> 6] &= ~(1ULL << (idx & 63u));
}

void tailrtc_bwe_on_packet_sent(tailrtc_bwe_t *bwe,
                                uint16_t twcc_seq,
                                int64_t send_time_us,
                                uint16_t size_bytes,
                                int is_rtx)
{
    (void)is_rtx;
    if (!bwe) {
        return;
    }
    tailrtc_bwe_sent_pkt_t *slot = &bwe->sent_ring[twcc_seq & TAILRTC_BWE_PKT_MASK];
    slot->twcc_seq = twcc_seq;
    slot->size_bytes = size_bytes;
    slot->valid = 1u;
    slot->reported = 0u;
    slot->loss_win_id = 0u;
    slot->send_time_us = send_time_us;
    if (bwe->last_send_us > 0 && send_time_us > bwe->last_send_us &&
        bwe_sub_i64(send_time_us, bwe->last_send_us) >= BWE_OWD_SILENCE_US) {
        bwe->sender_idle_gap_us = send_time_us;
    }
    if (send_time_us > bwe->last_send_us) {
        bwe->last_send_us = send_time_us;
    }
    fb_bitmap_clear(bwe, twcc_seq);
    uint16_t seq_d = bwe_seq_diff(twcc_seq, bwe->last_sent_seq);
    if (!bwe->has_sent_seq || (seq_d != 0u && seq_d < 0x8000u)) {
        bwe->has_sent_seq = 1;
        bwe->last_sent_seq = twcc_seq;
    }
    sent_estimator_update(bwe, send_time_us, (uint32_t)size_bytes);
}

static void bwe_handle_silence_restart(tailrtc_bwe_t *bwe, int64_t now_us)
{
    trendline_reset_bursts(bwe);
    bwe->ack_head = 0;
    bwe->ack_count = 0;
    bwe->acked_bps = 0.0;
    bwe->fast_acked_bps = 0.0;
    bwe->sent_rate_head = 0;
    bwe->sent_rate_count = 0;
    bwe->sent_bps = 0.0;
    bwe->loss_win_recv = 0;
    bwe->loss_win_lost = 0;
    bwe->loss_win_start_us = now_us;
    bwe_advance_loss_win(bwe);
    bwe->last_loss_rate = 0.0;
    bwe->loss_target_bps = bwe->max_bps;
    bwe->had_overuse = 0;
    bwe->last_delay_max_us = 0;
    bwe->rate_state = 0;
    bwe->last_rate_update_us = now_us;
    uint32_t restart_bps = clamp_u32(4000000.0, bwe->min_bps, bwe->max_bps);
    if (bwe->delay_target_bps < restart_bps) {
        bwe->delay_target_bps = restart_bps;
    }
    bwe->idle_exit_us = now_us;
    bwe->burst_ramp_until_us = bwe_add_i64(now_us, 2800000LL);
    bwe->roam_pause_until_us = 0;
    bwe->last_pkt_recv_us = 0;
    bwe->last_pkt_send_us = 0;
}

static void aimd_update(tailrtc_bwe_t *bwe, int64_t now_us)
{
    if (bwe->last_rate_update_us == 0) {
        bwe->last_rate_update_us = now_us;
    }
    double dt_sec = (double)bwe_sub_i64(now_us, bwe->last_rate_update_us) / 1e6;
    if (dt_sec < 0.0) dt_sec = 0.0;
    if (dt_sec > 1.0) dt_sec = 1.0;
    double wan_t = bwe_wan_factor(bwe);

    int idle_alr = bwe_is_idle_alr(bwe);
    if (bwe_is_low_idle(bwe)) {
        bwe->was_idle_alr = 1;
        bwe->burst_ramp_until_us = 0;
    } else if (bwe->was_idle_alr &&
               (bwe->sent_bps >= 1000000.0 || bwe->sent_bps >= 0.40 * (double)bwe->delay_target_bps)) {
        bwe->was_idle_alr = 0;
        bwe->idle_exit_us = now_us;
        if (bwe->last_loss_rate < 0.02 && bwe->qdelay_ms < 25.0) {
            bwe->burst_ramp_until_us = bwe_add_i64(now_us, 2800000LL);
        }
    }
    int64_t idle_age_us = (bwe->idle_exit_us > 0) ? bwe_sub_i64(now_us, bwe->idle_exit_us) : -1LL;
    int recent_idle = (idle_age_us >= 0 && idle_age_us < 750000LL &&
                       bwe->qdelay_ms <= 135.0 && bwe->last_loss_rate < 0.05);
    int mismatch_grace = (idle_age_us >= 0 && idle_age_us < 250000LL && bwe->qdelay_ms <= 135.0);
    int roam_pause = (bwe->roam_pause_until_us > now_us && bwe->last_loss_rate < 0.05);
    int owd_active = (bwe->has_owd && bwe_sub_i64(now_us, bwe->last_owd_change_us) < 500000LL);
    int sustained_qdelay = (owd_active && bwe->qdelay_high_since_us > 0 &&
                            bwe_sub_i64(now_us, bwe->qdelay_high_since_us) >= 1000000LL);
    int semi_idle = bwe_is_semi_idle_healthy(bwe) && !sustained_qdelay;
    int rate_mismatch = owd_active && !mismatch_grace && !roam_pause && bwe_is_severe_mismatch(bwe);
    int sym_delay = bwe_is_sym_osc_delay(bwe);
    if (bwe->bw_state == TAILRTC_BW_OVERUSE && !rate_mismatch &&
        bwe->has_owd && bwe->qdelay_ms < 8.0) {
        bwe->bw_state = TAILRTC_BW_NORMAL;
    }
    if (bwe->bw_state == TAILRTC_BW_OVERUSE && !rate_mismatch &&
        bwe->has_owd && bwe->last_loss_rate < 0.03 && bwe->loss_win_lost < 2u && sym_delay) {
        bwe->bw_state = TAILRTC_BW_NORMAL;
    }
    if (bwe->bw_state != TAILRTC_BW_OVERUSE && !idle_alr && owd_active &&
        ((!semi_idle && bwe->qdelay_ms > 95.0) || rate_mismatch)) {
        bwe->bw_state = TAILRTC_BW_OVERUSE;
    }

    int isolated_overuse = (bwe->last_overuse_us == 0 || bwe_sub_i64(now_us, bwe->last_overuse_us) >= 1000000LL);
    if (bwe->bw_state == TAILRTC_BW_OVERUSE) {
        if (bwe->last_overuse_us == 0 || bwe_sub_i64(now_us, bwe->last_overuse_us) > 200000LL)
            bwe->transient_overuse_since_us = now_us;
        bwe->last_overuse_us = now_us;
    }
    if (bwe->bw_state == TAILRTC_BW_OVERUSE && bwe->qdelay_ms > 75.0 && !rate_mismatch &&
        bwe->has_owd && bwe->last_loss_rate < 0.05 &&
        bwe->sent_bps > 0.0 && bwe->sent_bps < 0.70 * (double)bwe->delay_target_bps &&
        bwe->acked_bps >= 0.50 * bwe->sent_bps &&
        bwe_sub_i64(now_us, bwe->transient_overuse_since_us) < (int64_t)(BWE_OVERUSE_TIME_MS * 1000.0)) {
        bwe->bw_state = TAILRTC_BW_NORMAL;
    }

    if (bwe->bw_state == TAILRTC_BW_OVERUSE) {
        bwe->bw_state = TAILRTC_BW_NORMAL;
        if (idle_alr) {
            bwe->last_rate_update_us = now_us;
            return;
        }
        if (isolated_overuse && semi_idle) {
            bwe->last_rate_update_us = now_us;
            return;
        }
        if (roam_pause && bwe->qdelay_ms <= 260.0) {
            bwe->last_rate_update_us = now_us;
            return;
        }
        bwe->rate_state = 2; /* DECREASE */
        bwe->had_overuse = 1;
        bwe->burst_ramp_until_us = 0;
        double ref_bps = (bwe->acked_bps > 0.0)
            ? bwe->acked_bps
            : (double)bwe->delay_target_bps;
        int high_queue = (!semi_idle && owd_active && bwe->qdelay_ms > 75.0);
        int64_t since_dec_us = (bwe->last_decrease_us > 0) ? bwe_sub_i64(now_us, bwe->last_decrease_us) : 1000000LL;
        if (rate_mismatch &&
            bwe->fast_acked_bps > 0.0 && bwe->fast_acked_bps < ref_bps) {
            ref_bps = bwe->fast_acked_bps;
        } else if (high_queue && !roam_pause &&
                   bwe->fast_acked_bps > 0.0 && bwe->fast_acked_bps < ref_bps) {
            double floor_ref = 0.60 * ref_bps;
            ref_bps = (bwe->fast_acked_bps > floor_ref) ? bwe->fast_acked_bps : floor_ref;
        }
        int post_cut_feedback = (!bwe->has_fb_max_send ||
                                 bwe->last_decrease_us == 0 ||
                                 bwe->fb_max_send_us >= bwe->last_decrease_us);
        int urgent_cut = (rate_mismatch &&
                          since_dec_us >= 120000LL &&
                          0.80 * ref_bps < 0.70 * (double)bwe->delay_target_bps);
        if ((since_dec_us >= 220000LL && post_cut_feedback) ||
            since_dec_us >= 450000LL ||
            urgent_cut) {
            int sustained_overuse = (since_dec_us < 1000000LL);
            int app_limited =
                !rate_mismatch &&
                !high_queue &&
                bwe->sent_bps > 0.0 &&
                bwe->sent_bps < 0.75 * (double)bwe->delay_target_bps &&
                (bwe->acked_bps <= 0.0 || bwe->acked_bps >= 0.50 * bwe->sent_bps) &&
                ((!sustained_overuse && (bwe->qdelay_ms <= 75.0 || semi_idle) && bwe->last_loss_rate < 0.06) ||
                 (bwe->qdelay_ms <= 75.0 && bwe->last_loss_rate < 0.05 && bwe->acked_bps >= 0.70 * bwe->sent_bps));
            double candidate;
            if (app_limited) {
                candidate = 0.80 * (double)bwe->delay_target_bps;
            } else {
                candidate = 0.80 * ref_bps;
                int floor_ok = (!rate_mismatch && bwe->last_loss_rate < 0.05 &&
                                (recent_idle || roam_pause ||
                                 (bwe->qdelay_ms <= 95.0 && bwe->sent_bps > 0.0 &&
                                  bwe->acked_bps < 0.35 * bwe->sent_bps))) ||
                               (bwe->target_bps < bwe->delay_target_bps && !rate_mismatch && !sustained_qdelay);
                if (floor_ok && candidate < 0.75 * (double)bwe->delay_target_bps) {
                    candidate = 0.75 * (double)bwe->delay_target_bps;
                }
                if (candidate > 0.80 * (double)bwe->delay_target_bps) {
                    candidate = 0.80 * (double)bwe->delay_target_bps;
                }
            }
            if (bwe->overuse_ep_start_us == 0) {
                bwe->overuse_ep_start_us = now_us;
                bwe->overuse_ep_sent_bps = bwe->sent_bps;
                bwe->overuse_ep_owd_us = bwe->last_fb_min_owd_us;
                bwe->overuse_ep_min_owd_us = bwe->last_fb_min_owd_us;
                bwe->overuse_ep_max_owd_us = bwe->last_fb_min_owd_us;
            }
            uint32_t est_ceil = (bwe->acked_bps > 0.0)
                ? clamp_u32(bwe->acked_bps * 1.15, bwe->min_bps, bwe->max_bps)
                : bwe->delay_target_bps;
            if (bwe->last_delay_max_us > 0 && bwe_sub_i64(now_us, bwe->last_delay_max_us) < 1000000LL &&
                bwe->last_delay_max_bps > est_ceil) {
                est_ceil = bwe->last_delay_max_bps;
            }
            bwe->last_delay_max_bps = est_ceil;
            bwe->last_delay_max_us = now_us;
            bwe->delay_target_bps = clamp_u32(candidate, bwe->min_bps, bwe->max_bps);
            bwe->last_decrease_us = now_us;
            bwe->last_rate_update_us = now_us;
        }
        return;
    }

    int hold_underuse = (bwe->bw_state == TAILRTC_BW_UNDERUSE &&
                         bwe->qdelay_ms >= 8.0 && !bwe->owd_base_dropped);
    int hold_queue = (!idle_alr && owd_active && bwe->qdelay_ms > 75.0);
    int hold_loss_queue = (!idle_alr && bwe->last_loss_rate >= 0.06 &&
                           bwe->qdelay_ms >= 30.0);
    if (hold_underuse || hold_queue || hold_loss_queue) {
        bwe->rate_state = 1; /* HOLD */
        bwe->last_rate_update_us = now_us;
        return;
    }

    double eff_q = owd_active ? bwe->qdelay_ms : 0.0;
    int64_t hold_us = (eff_q < 25.0 && bwe->last_loss_rate < 0.03) ? 250000LL : 400000LL;
    if (bwe->rate_state == 2 && bwe->last_decrease_us > 0 &&
        bwe_sub_i64(now_us, bwe->last_decrease_us) < hold_us) {
        bwe->last_rate_update_us = now_us;
        return;
    }
    if (bwe->rate_state == 1 || bwe->rate_state == 2) {
        bwe->rate_state = 0; /* INCREASE */
    }
    int64_t reset_us = (eff_q < 25.0 && bwe->last_loss_rate < 0.03)
        ? 1400000LL : 3500000LL;
    if (bwe->had_overuse && bwe->last_decrease_us > 0 &&
        bwe_sub_i64(now_us, bwe->last_decrease_us) > reset_us &&
        bwe->last_loss_rate < 0.04) {
        bwe->had_overuse = 0;
    }
    if (dt_sec >= 0.02) {
        int64_t near_max_us = (eff_q < 25.0 && bwe->last_loss_rate < 0.03) ? 350000LL : 750000LL;
        int near_max = (bwe->had_overuse && bwe->last_decrease_us > 0 &&
                        bwe_sub_i64(now_us, bwe->last_decrease_us) < near_max_us);
        double next_bps;
        int ceil_fresh = (bwe->last_delay_max_us > 0 &&
                          bwe_sub_i64(now_us, bwe->last_delay_max_us) < 2500000LL);
        int bottleneck_cleared = (ceil_fresh &&
                                  eff_q < 45.0 && bwe->last_loss_rate < 0.03 &&
                                  bwe->acked_bps > 1.05 * (double)bwe->last_delay_max_bps);
        int near_ceiling = (ceil_fresh &&
                            !bottleneck_cleared &&
                            (double)bwe->delay_target_bps >= 0.50 * (double)bwe->last_delay_max_bps &&
                            (double)bwe->delay_target_bps <= 1.50 * (double)bwe->last_delay_max_bps);
        int clean_link = (eff_q < 25.0 && bwe->last_loss_rate < 0.05) ||
                         (eff_q < 45.0 && bwe->last_loss_rate < 0.03);
        if (near_max && (ceil_fresh || !clean_link)) {
            next_bps = (double)bwe->delay_target_bps + 60000.0 * dt_sec;
        } else {
            double growth_per_sec;
            double add_bps_sec = 150000.0;
            if (near_ceiling) {
                if (bwe->delay_target_bps < 4000000u && eff_q < 20.0 && bwe->last_loss_rate < 0.03) {
                    growth_per_sec = 1.60;
                } else {
                    growth_per_sec = (eff_q < 45.0 && bwe->last_loss_rate < 0.03) ? 1.48 : 1.40;
                }
                add_bps_sec = 120000.0;
            } else if (!bwe->had_overuse || clean_link) {
                if (bwe->delay_target_bps < 4000000u) {
                    growth_per_sec = 3.20;
                    add_bps_sec = 350000.0;
                } else if (bwe->delay_target_bps < 12000000u) {
                    growth_per_sec = bwe->had_overuse ? 2.55 : 2.30;
                    add_bps_sec = 240000.0;
                } else {
                    growth_per_sec = 1.65 - 0.20 * wan_t;
                }
                if (bwe->burst_ramp_until_us > now_us &&
                    bwe->last_loss_rate < 0.02 && eff_q < 35.0 &&
                    bwe->delay_target_bps < 18000000u) {
                    if (growth_per_sec < 2.65) growth_per_sec = 2.65;
                    add_bps_sec = 300000.0;
                }
            } else {
                growth_per_sec = (eff_q < 25.0 && bwe->last_loss_rate < 0.05) ? 1.55 : 1.40;
                add_bps_sec = 120000.0;
            }
            double mult = pow(growth_per_sec, dt_sec);
            next_bps = (double)bwe->delay_target_bps * mult + add_bps_sec * dt_sec;
        }

        if (bwe->acked_bps > 0.0) {
            double clean_cap = (4.0 - 2.25 * wan_t) * bwe->acked_bps + (2000000.0 - 1000000.0 * wan_t);
            double low_cap_ceil = (bwe->burst_ramp_until_us > now_us) ? 18000000.0 : 13500000.0;
            double low_rate_cap = 4.0 * bwe->acked_bps + 2000000.0;
            if (low_rate_cap > low_cap_ceil) low_rate_cap = low_cap_ceil;
            if (clean_cap < low_rate_cap) clean_cap = low_rate_cap;
            double app_cap;
            if (!bwe->had_overuse && bwe->last_loss_rate < 0.04) {
                app_cap = clean_cap;
            } else if (bwe->last_loss_rate < 0.05) {
                double post_cap = 2.50 * bwe->acked_bps + 1200000.0;
                app_cap = (post_cap < clean_cap) ? post_cap : clean_cap;
            } else {
                app_cap = 1.50 * bwe->acked_bps + 500000.0;
            }
            if (next_bps > app_cap) {
                next_bps = (app_cap > (double)bwe->delay_target_bps)
                    ? app_cap
                    : (double)bwe->delay_target_bps;
            }
        }
        bwe->delay_target_bps = clamp_u32(next_bps, bwe->min_bps, bwe->max_bps);
        bwe->last_rate_update_us = now_us;
    }
}

static void reset_delivery(tailrtc_bwe_t *bwe)
{
    bwe->burst_delivery_bps = 0.0;
    atomic_store_explicit(&bwe->smoothed_burst_bps, 0, memory_order_relaxed);
}

int tailrtc_bwe_on_twcc_feedback(tailrtc_bwe_t *bwe,
                                 const uint8_t *pkt,
                                 size_t len,
                                 int64_t now_us,
                                 uint32_t *out_new_target_bps)
{
    if (!bwe || !pkt || len < 20u) {
        return -1;
    }
    uint8_t v = (uint8_t)(pkt[0] >> 6);
    uint8_t pad = (uint8_t)((pkt[0] >> 5) & 1u);
    uint8_t fmt = (uint8_t)(pkt[0] & 0x1Fu);
    uint8_t pt = pkt[1];
    if (v != 2u || pt != 205u || fmt != 15u) {
        return -1;
    }

    size_t payload_end = len;
    if (pad) {
        uint8_t pad_len = pkt[len - 1u];
        if (pad_len == 0u || (size_t)pad_len > len - 20u) {
            return -1;
        }
        payload_end = len - (size_t)pad_len;
    }

    uint16_t base_seq = tailrtc_rd_be16(pkt + 12u);
    uint16_t pkt_count = tailrtc_rd_be16(pkt + 14u);
    if (pkt_count == 0u || pkt_count > TAILRTC_BWE_PKT_RING) {
        return -1;
    }

    uint8_t statuses[TAILRTC_BWE_PKT_RING];
    uint16_t decoded = 0u;
    size_t off = 20u;
    size_t needed_delta_bytes = 0u;

    while (decoded < pkt_count) {
        if (off + 2u > payload_end) {
            return -1;
        }
        uint16_t chunk = tailrtc_rd_be16(pkt + off);
        off += 2u;

        if ((chunk & 0x8000u) == 0u) {
            uint8_t sym = (uint8_t)((chunk >> 13) & 0x03u);
            uint16_t run = (uint16_t)(chunk & 0x1FFFu);
            if (run == 0u) {
                return -1;
            }
            uint16_t rem = (uint16_t)(pkt_count - decoded);
            if (run > rem) {
                run = rem;
            }
            for (uint16_t k = 0; k < run; k++) {
                statuses[decoded++] = sym;
            }
            if (sym == 1u) {
                needed_delta_bytes += (size_t)run;
            } else if (sym == 2u) {
                needed_delta_bytes += (size_t)run * 2u;
            }
        } else if ((chunk & 0x4000u) == 0u) {
            for (int bit = 13; bit >= 0 && decoded < pkt_count; bit--) {
                uint8_t sym = (uint8_t)((chunk >> bit) & 1u);
                statuses[decoded++] = sym;
                if (sym == 1u) {
                    needed_delta_bytes += 1u;
                }
            }
        } else {
            for (int shift = 12; shift >= 0 && decoded < pkt_count; shift -= 2) {
                uint8_t sym = (uint8_t)((chunk >> shift) & 0x03u);
                statuses[decoded++] = sym;
                if (sym == 1u) {
                    needed_delta_bytes += 1u;
                } else if (sym == 2u) {
                    needed_delta_bytes += 2u;
                }
            }
        }
    }

    if (needed_delta_bytes > payload_end - off) {
        return -1;
    }

    uint32_t ref_24 = ((uint32_t)pkt[16u] << 16) | ((uint32_t)pkt[17u] << 8) | (uint32_t)pkt[18u];
    if (!bwe->has_ref_time) {
        bwe->has_ref_time = 1;
        bwe->last_ref_time_24 = (int32_t)ref_24;
        bwe->ref_time_base_us = 0;
    } else {
        uint32_t prev_24 = (uint32_t)bwe->last_ref_time_24 & 0xFFFFFFu;
        uint32_t diff_u = (ref_24 + 0x1000000u - prev_24) & 0xFFFFFFu;
        int32_t diff_s = (diff_u >= 0x800000u) ? ((int32_t)diff_u - 0x1000000) : (int32_t)diff_u;
        int64_t step = (int64_t)diff_s * 64000LL;
        if (bwe->ref_time_base_us > INT64_MAX / 8 - step ||
            bwe->ref_time_base_us < INT64_MIN / 8 - step) return -1;
        bwe->ref_time_base_us += step;
        bwe->last_ref_time_24 = (int32_t)ref_24;
    }

    int silence_restarted = 0;
    if (bwe->has_owd && now_us > bwe->last_owd_us &&
        bwe_sub_i64(now_us, bwe->last_owd_us) >= BWE_OWD_SILENCE_US) {
        reset_delivery(bwe);
        int sender_was_idle = (bwe->sender_idle_gap_us > bwe->last_owd_us) ||
                              (bwe->last_send_us > 0 && now_us > bwe->last_send_us &&
                               bwe_sub_i64(now_us, bwe->last_send_us) >= BWE_OWD_SILENCE_US);
        if (sender_was_idle) {
            bwe_handle_silence_restart(bwe, now_us);
            silence_restarted = 1;
        } else {
            trendline_reset_bursts(bwe);
            bwe->ack_head = 0;
            bwe->ack_count = 0;
            bwe->acked_bps = 0.0;
            bwe->fast_acked_bps = 0.0;
            bwe->last_rate_update_us = now_us;
            bwe->roam_pause_until_us = 0;
            bwe->last_pkt_recv_us = 0;
            bwe->last_pkt_send_us = 0;
            if (bwe->last_delay_max_us > 0) {
                bwe->last_delay_max_us = now_us;
            }
        }
    }

    int64_t recv_time_us = bwe->ref_time_base_us;
    int64_t fb_min_owd_us = 0;
    int64_t fb_last_owd_us = 0;
    int has_fb_owd = 0;
    int64_t fb_max_send_us = 0;
    int has_fb_max_send = 0;
    uint32_t acked_bytes = 0u;
    uint32_t burst_bytes = 0;
    int64_t burst_us = 0;
    uint32_t recv_cnt = 0u;
    uint32_t lost_cnt = 0u;

    for (uint16_t i = 0; i < pkt_count; i++) {
        uint8_t st = statuses[i];
        int64_t pkt_recv_us = 0;
        if (st == 1u) {
            uint8_t d = pkt[off++];
            recv_time_us = bwe_add_i64(recv_time_us, (int64_t)d * 250LL);
            pkt_recv_us = recv_time_us;
        } else if (st == 2u) {
            int16_t d = (int16_t)tailrtc_rd_be16(pkt + off);
            off += 2u;
            recv_time_us = bwe_add_i64(recv_time_us, (int64_t)d * 250LL);
            pkt_recv_us = recv_time_us;
        }

        uint16_t seq = (uint16_t)(base_seq + i);
        tailrtc_bwe_sent_pkt_t *sent = &bwe->sent_ring[seq & TAILRTC_BWE_PKT_MASK];
        if (!sent->valid || sent->twcc_seq != seq) {
            if (sent->valid && bwe->has_sent_seq) {
                uint16_t age = bwe_seq_diff(bwe->last_sent_seq, seq);
                int is_recent = (age < TAILRTC_BWE_FB_WIN);
                if (is_recent && !fb_bitmap_test(bwe, seq)) {
                    fb_bitmap_set(bwe, seq);
                    if (st == 0u) {
                        lost_cnt++;
                    } else {
                        recv_cnt++;
                    }
                }
            }
            continue;
        }

        if (st == 1u || st == 2u) {
            if (sent->reported != 2u) {
                if (sent->reported == 1u &&
                    sent->loss_win_id == bwe->loss_win_id &&
                    bwe->loss_win_lost > 0u) {
                    bwe->loss_win_lost--;
                }
                sent->reported = 2u;
                sent->loss_win_id = 0u;
                fb_bitmap_set(bwe, seq);
                acked_bytes = bwe_add_u32(acked_bytes, sent->size_bytes);
                recv_cnt++;
                int64_t owd_us = bwe_sub_i64(pkt_recv_us, sent->send_time_us);
                if (bwe->last_pkt_recv_us != 0 &&
                    sent->send_time_us >= bwe->last_pkt_send_us) {
                    int64_t send_gap = bwe_sub_i64(sent->send_time_us, bwe->last_pkt_send_us);
                    int64_t recv_gap = bwe_sub_i64(pkt_recv_us, bwe->last_pkt_recv_us);
                    uint16_t pkt_d = bwe_seq_diff(seq, bwe->last_pkt_seq);
                    if (pkt_d == 1u && send_gap < 250 && recv_gap >= 0) {
                        burst_bytes = bwe_add_u32(burst_bytes, sent->size_bytes);
                        burst_us = bwe_add_i64(burst_us, recv_gap);
                    }
                    int consec = (pkt_d <= 2u);
                    int64_t gap_diff = bwe_sub_i64(recv_gap, send_gap);
                    if ((send_gap < 100000LL && recv_gap >= 95000LL &&
                         gap_diff >= 85000LL &&
                         (consec || bwe->sent_bps >= 400000.0)) ||
                        (consec && bwe->sent_bps >= 600000.0 && send_gap < 80000LL &&
                         recv_gap >= 75000LL && gap_diff >= 65000LL)) {
                        bwe->roam_pause_until_us = bwe_add_i64(now_us, 500000LL);
                    }
                }
                if (bwe->last_pkt_recv_us == 0 || sent->send_time_us > bwe->last_pkt_send_us) {
                    bwe->last_pkt_recv_us = pkt_recv_us;
                    bwe->last_pkt_send_us = sent->send_time_us;
                    bwe->last_pkt_seq = seq;
                }
                if (!bwe->has_fb_max_send || sent->send_time_us >= bwe->fb_max_send_us) {
                    if (!has_fb_owd || owd_us < fb_min_owd_us) {
                        fb_min_owd_us = owd_us;
                    }
                    fb_last_owd_us = owd_us;
                    has_fb_owd = 1;
                }
                if (!has_fb_max_send || sent->send_time_us > fb_max_send_us) {
                    fb_max_send_us = sent->send_time_us;
                    has_fb_max_send = 1;
                }
                burst_add_packet(bwe, sent->send_time_us, pkt_recv_us);
            }
        } else if (st == 3u) {
            if (sent->reported != 2u) {
                if (sent->reported == 1u &&
                    sent->loss_win_id == bwe->loss_win_id &&
                    bwe->loss_win_lost > 0u) {
                    bwe->loss_win_lost--;
                }
                sent->reported = 2u;
                sent->loss_win_id = 0u;
                fb_bitmap_set(bwe, seq);
                acked_bytes = bwe_add_u32(acked_bytes, sent->size_bytes);
                recv_cnt++;
            }
        } else {
            if (sent->reported == 0u) {
                sent->reported = 1u;
                sent->loss_win_id = 0u;
                fb_bitmap_set(bwe, seq);
                if (!silence_restarted && (now_us <= sent->send_time_us ||
                                           bwe_sub_i64(now_us, sent->send_time_us) < 1500000LL)) {
                    sent->loss_win_id = bwe->loss_win_id;
                    lost_cnt++;
                }
            }
        }
    }

    if (has_fb_owd) owd_update(bwe, now_us, fb_min_owd_us, fb_last_owd_us, silence_restarted);
    if (has_fb_max_send) {
        bwe->fb_max_send_us = fb_max_send_us;
        bwe->has_fb_max_send = 1;
    }
    ack_estimator_update(bwe, now_us, acked_bytes);
    aimd_update(bwe, now_us);
    loss_controller_update(bwe, now_us, recv_cnt, lost_cnt);

    if (burst_bytes >= TAILRTC_BWE_BURST_BYTES) {
        bwe->burst_delivery_bps = burst_bytes * 8000000.0 / (double)bwe_add_i64(burst_us, 250LL);
        double mean = tailrtc_bwe_burst_bps(bwe);
        double sample = bwe->burst_delivery_bps;
        if (mean > 0) sample = (7 * mean + fmin(sample, 2 * mean)) / 8;
        atomic_store_explicit(&bwe->smoothed_burst_bps, clamp_u32(sample, 0, UINT32_MAX), memory_order_relaxed);
        bwe->burst_hold_us = now_us;
    } else if (bwe->burst_delivery_bps > 0) {
        if (bwe->bw_state == TAILRTC_BW_OVERUSE || bwe->qdelay_ms >= 25.0 ||
            bwe->last_loss_rate >= 0.02) {
            bwe->burst_hold_us = now_us;
        } else if (has_fb_owd && bwe_sub_i64(now_us, bwe->burst_hold_us) >= BWE_OWD_SILENCE_US) {
            reset_delivery(bwe);
        }
    }

    uint32_t combined = (bwe->delay_target_bps < bwe->loss_target_bps) ? bwe->delay_target_bps : bwe->loss_target_bps;
    int sustained_qdelay = (bwe->has_owd && bwe_sub_i64(now_us, bwe->last_owd_change_us) < 500000LL &&
                            bwe->qdelay_high_since_us > 0 &&
                            bwe_sub_i64(now_us, bwe->qdelay_high_since_us) >= 1000000LL);
    int roam_pause = (bwe->roam_pause_until_us > now_us && bwe->last_loss_rate < 0.05);
    if (!bwe_is_idle_alr(bwe) && !roam_pause && (!bwe_is_semi_idle_healthy(bwe) || sustained_qdelay) && bwe->had_overuse &&
        bwe_sub_i64(now_us, bwe->last_owd_change_us) < 500000LL &&
        (bwe->qdelay_ms > 130.0 || bwe_is_severe_mismatch(bwe))) {
        double drain_factor = (bwe->qdelay_ms > 150.0) ? 0.35 : 0.55;
        double drain_ref = (bwe->acked_bps > 0.0) ? bwe->acked_bps : (double)combined;
        if (bwe->fast_acked_bps > 0.0 && bwe->fast_acked_bps < drain_ref &&
            bwe->sent_bps >= 2500000.0 && bwe->fast_acked_bps < 0.38 * bwe->sent_bps) {
            drain_ref = bwe->fast_acked_bps;
        }
        uint32_t drain_bps = clamp_u32(drain_ref * drain_factor, bwe->min_bps, bwe->max_bps);
        uint32_t drain_floor = clamp_u32(0.55 * (double)bwe->delay_target_bps, bwe->min_bps, bwe->max_bps);
        if (drain_bps < drain_floor) drain_bps = drain_floor;
        if (drain_bps < combined) combined = drain_bps;
    }
    bwe->target_bps = clamp_u32((double)combined, bwe->min_bps, bwe->max_bps);

    uint32_t prev = bwe->last_notified_bps;
    uint32_t diff = (bwe->target_bps > prev) ? (bwe->target_bps - prev) : (prev - bwe->target_bps);
    int significant = (prev == 0u) || ((uint64_t)diff * 20u >= (uint64_t)prev);
    int periodic = (bwe->target_bps != prev) && (bwe->last_notify_us == 0 || bwe_sub_i64(now_us, bwe->last_notify_us) >= 200000LL);

    if (significant || periodic) {
        bwe->last_notified_bps = bwe->target_bps;
        bwe->last_notify_us = now_us;
        if (out_new_target_bps) *out_new_target_bps = bwe->target_bps;
        return 1;
    }
    return 0;
}
