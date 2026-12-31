#ifndef TAILRTC_BWE_OWD_H
#define TAILRTC_BWE_OWD_H

#include "../tailrtc_internal.h"

#define BWE_OWD_WIN_US         10000000LL
#define BWE_OWD_FLOOR_EPOCH_US 800000LL
#define BWE_OWD_SILENCE_US     1200000LL

static void owd_reset_baseline(tailrtc_bwe_t *bwe, int64_t now_us, int64_t owd_us)
{
    bwe->owd_win_cur_us = owd_us;
    bwe->owd_win_prev_us = owd_us;
    bwe->owd_win_start_us = now_us;
    bwe->owd_anchor_us = owd_us;
    bwe->owd_anchor_sent_bps = bwe->sent_bps;
    bwe->owd_anchor_acked_bps = bwe->acked_bps;
    bwe->last_owd_change_us = now_us;
    bwe->owd_floor_cur_us = owd_us;
    bwe->owd_floor_prev_us = owd_us;
    bwe->owd_floor_start_us = now_us;
    bwe->owd_floor_ref_sent_bps = 0.0;
    bwe->owd_step_jump_us = 0;
    bwe->last_fb_min_owd_us = owd_us;
    bwe->owd_floor_flat_epochs = 0;
    bwe->qdelay_high_since_us = 0;
    bwe->qdelay_elev_since_us = 0;
    bwe->rev_shift_since_us = 0;
    bwe->overuse_ep_start_us = 0;
}

static void owd_update(tailrtc_bwe_t *bwe,
                       int64_t now_us,
                       int64_t fb_min_owd_us,
                       int64_t fb_last_owd_us,
                       int reset_baseline)
{
    bwe->owd_base_dropped = 0;
    if (!bwe->has_owd || reset_baseline) {
        bwe->has_owd = 1;
        bwe->last_owd_us = now_us;
        owd_reset_baseline(bwe, now_us, fb_min_owd_us);
        bwe->last_min_q_ms = 0.0;
        bwe->qdelay_ms = 0.0;
        return;
    }
    int64_t prev_owd_us = bwe->last_owd_us;
    bwe->last_owd_us = now_us;

    int64_t prev_base_us = (bwe->owd_win_cur_us < bwe->owd_win_prev_us)
        ? bwe->owd_win_cur_us : bwe->owd_win_prev_us;

    if (bwe_sub_i64(now_us, bwe->owd_win_start_us) >= 2LL * BWE_OWD_WIN_US) {
        bwe->owd_win_prev_us = fb_min_owd_us;
        bwe->owd_win_cur_us = fb_min_owd_us;
        bwe->owd_win_start_us = now_us;
    } else if (bwe_sub_i64(now_us, bwe->owd_win_start_us) >= BWE_OWD_WIN_US) {
        bwe->owd_win_prev_us = bwe->owd_win_cur_us;
        bwe->owd_win_cur_us = fb_min_owd_us;
        bwe->owd_win_start_us = now_us;
    } else if (fb_min_owd_us < bwe->owd_win_cur_us) {
        bwe->owd_win_cur_us = fb_min_owd_us;
    }

    int64_t base_us = (bwe->owd_win_cur_us < bwe->owd_win_prev_us)
        ? bwe->owd_win_cur_us : bwe->owd_win_prev_us;
    if (bwe_sub_i64(prev_base_us, base_us) > 25000LL) {
        bwe->owd_base_dropped = 1;
        bwe->owd_drop_us = now_us;
        if (bwe->last_delay_max_us == 0 || bwe_sub_i64(now_us, bwe->last_delay_max_us) >= 1500000LL) {
            trendline_reset_bursts(bwe);
        }
    }

    double new_q = (double)bwe_sub_i64(fb_last_owd_us, base_us) / 1000.0;
    if (new_q < 0.0) new_q = 0.0;

    uint64_t win_tot = (uint64_t)bwe->loss_win_recv + (uint64_t)bwe->loss_win_lost;
    int cur_win_loss = (bwe->loss_win_lost >= 3u && win_tot > 0u &&
                        (uint64_t)bwe->loss_win_lost * 25u >= win_tot);
    int congested_delivery = (bwe->last_loss_rate >= 0.025) ||
                             cur_win_loss ||
                             (bwe->acked_bps > 0.0 &&
                              bwe->sent_bps >= 600000.0 &&
                              bwe->sent_bps > 1.25 * bwe->acked_bps);

    int64_t fb_dt_us = bwe_sub_i64(now_us, prev_owd_us);
    if (fb_dt_us > 0 && fb_dt_us <= 350000LL) {
        int64_t step_us = bwe_sub_i64(fb_min_owd_us, bwe->last_fb_min_owd_us);
        if (step_us >= 25000LL && step_us >= (fb_dt_us + 3LL) / 4LL &&
            bwe->last_loss_rate < 0.025 && !cur_win_loss) {
            bwe->owd_step_jump_us = now_us;
        }
    }
    int step_onset = (bwe->owd_step_jump_us > 0 &&
                      bwe_sub_i64(now_us, bwe->owd_step_jump_us) <= 1500000LL);
    int step_recent = (bwe->owd_step_jump_us > 0 &&
                       bwe_sub_i64(now_us, bwe->owd_step_jump_us) <= 3000000LL);

    int64_t anchor_diff = bwe_abs_i64(bwe_sub_i64(fb_last_owd_us, bwe->owd_anchor_us));
    if (anchor_diff >= 3000LL) {
        bwe->owd_anchor_us = fb_last_owd_us;
        bwe->owd_anchor_sent_bps = bwe->sent_bps;
        bwe->owd_anchor_acked_bps = bwe->acked_bps;
        bwe->last_owd_change_us = now_us;
    } else {
        if (bwe->owd_anchor_sent_bps <= 0.0 && bwe->sent_bps > 0.0) {
            bwe->owd_anchor_sent_bps = bwe->sent_bps;
        }
        if (bwe->owd_anchor_acked_bps <= 0.0 && bwe->acked_bps > 0.0) {
            bwe->owd_anchor_acked_bps = bwe->acked_bps;
        }
        int rate_invariant_flat =
            (bwe->owd_anchor_sent_bps > 0.0 && bwe->owd_anchor_acked_bps > 0.0 &&
             ((bwe->sent_bps > 1.25 * bwe->owd_anchor_sent_bps &&
               bwe->acked_bps > 1.25 * bwe->owd_anchor_acked_bps) ||
              bwe->sent_bps < 0.75 * bwe->owd_anchor_sent_bps));
        if (!congested_delivery && (step_onset || rate_invariant_flat) &&
            new_q > 30.0 && bwe_sub_i64(now_us, bwe->last_owd_change_us) >= 600000LL) {
            owd_reset_baseline(bwe, now_us, fb_min_owd_us);
            new_q = 0.0;
        }
    }

    int rev_uncongested = (bwe->last_loss_rate < 0.025) &&
                          !cur_win_loss &&
                          (bwe->acked_bps <= 0.0 ||
                           bwe->sent_bps < 600000.0 ||
                           bwe->sent_bps <= 1.20 * bwe->acked_bps);
    int64_t rev_owd_drift_us = (bwe->sent_bps >= 1500000.0) ? 24000LL : 28000LL;
    double rev_rtt_drift_ms = (bwe->sent_bps >= 1500000.0) ? 28.0 : 32.0;
    double min_q = (double)bwe_sub_i64(fb_min_owd_us, base_us) / 1000.0;
    if (min_q < 0.0) min_q = 0.0;
    double sym_lo = (bwe->sent_bps >= 1500000.0) ? 1.55 : 1.40;
    double sym_hi = (bwe->sent_bps >= 1500000.0) ? 2.40 : 2.55;
    if (bwe->rtt_ms > 0.0 && bwe->min_rtt_ms > 0.0 &&
        rev_uncongested && min_q > 42.0) {
        double rtt_delta_ms = bwe->rtt_ms - bwe->min_rtt_ms;
        double rev_delta_ms = rtt_delta_ms - min_q;
        if (rtt_delta_ms >= sym_lo * min_q && rtt_delta_ms <= sym_hi * min_q && rev_delta_ms >= 22.0) {
            if (bwe->rev_shift_since_us == 0) {
                if (step_onset) {
                    bwe->rev_shift_since_us = now_us;
                    bwe->rev_shift_owd_us = fb_min_owd_us;
                    bwe->rev_shift_rtt_ms = bwe->rtt_ms;
                }
            } else if (bwe_sub_i64(fb_min_owd_us, bwe->rev_shift_owd_us) > rev_owd_drift_us ||
                       bwe->rtt_ms > bwe->rev_shift_rtt_ms + rev_rtt_drift_ms) {
                bwe->rev_shift_since_us = 0;
            } else {
                if (fb_min_owd_us < bwe->rev_shift_owd_us) {
                    bwe->rev_shift_owd_us = fb_min_owd_us;
                }
                if (bwe->rtt_ms < bwe->rev_shift_rtt_ms) {
                    bwe->rev_shift_rtt_ms = bwe->rtt_ms;
                }
                if (bwe_sub_i64(now_us, bwe->rev_shift_since_us) >= 350000LL) {
                    int64_t new_base = bwe->rev_shift_owd_us;
                    double new_min_rtt = bwe->rev_shift_rtt_ms;
                    owd_reset_baseline(bwe, now_us, new_base);
                    trendline_reset_bursts(bwe);
                    bwe->rtt_win_cur_ms = new_min_rtt;
                    bwe->rtt_win_prev_ms = new_min_rtt;
                    bwe->rtt_win_start_us = now_us;
                    bwe->min_rtt_ms = new_min_rtt;
                    bwe->had_overuse = 0;
                    bwe->last_delay_max_us = 0;
                    new_q = (double)bwe_sub_i64(fb_last_owd_us, new_base) / 1000.0;
                    if (new_q < 0.0) new_q = 0.0;
                    min_q = (double)bwe_sub_i64(fb_min_owd_us, new_base) / 1000.0;
                    if (min_q < 0.0) min_q = 0.0;
                }
            }
        } else {
            bwe->rev_shift_since_us = 0;
        }
    } else {
        bwe->rev_shift_since_us = 0;
    }

    if (fb_min_owd_us < bwe->owd_floor_cur_us) {
        bwe->owd_floor_cur_us = fb_min_owd_us;
    }
    bwe->last_fb_min_owd_us = fb_min_owd_us;
    if (bwe->overuse_ep_start_us > 0) {
        if (fb_min_owd_us < bwe->overuse_ep_min_owd_us) {
            bwe->overuse_ep_min_owd_us = fb_min_owd_us;
        }
        if (fb_last_owd_us > bwe->overuse_ep_max_owd_us) {
            bwe->overuse_ep_max_owd_us = fb_last_owd_us;
        }
        if (!congested_delivery &&
            bwe->bw_state != TAILRTC_BW_UNDERUSE &&
            bwe_sub_i64(now_us, bwe->overuse_ep_start_us) >= 750000LL) {
            int64_t ep_min = bwe->overuse_ep_min_owd_us;
            double floor_q_ms = (double)bwe_sub_i64(ep_min, base_us) / 1000.0;
            int rate_reduced = (bwe->overuse_ep_sent_bps > 0.0 &&
                                bwe->sent_bps < 0.80 * bwe->overuse_ep_sent_bps) ||
                               (bwe->sent_bps > 0.0 && bwe->sent_bps < 400000.0 &&
                                (uint64_t)bwe->delay_target_bps <= (uint64_t)bwe->min_bps * 2u);
            int not_draining = (bwe_sub_i64(ep_min, bwe->overuse_ep_owd_us) >= -20000LL &&
                                bwe_sub_i64(ep_min, bwe->overuse_ep_owd_us) <= 25000LL &&
                                bwe_sub_i64(fb_last_owd_us, bwe->overuse_ep_max_owd_us) >= -30000LL);
            if (step_onset && floor_q_ms > 30.0 && rate_reduced && not_draining) {
                owd_reset_baseline(bwe, now_us, ep_min);
                trendline_reset_bursts(bwe);
                bwe->had_overuse = 0;
                bwe->last_delay_max_us = 0;
                new_q = (double)bwe_sub_i64(fb_last_owd_us, ep_min) / 1000.0;
                if (new_q < 0.0) new_q = 0.0;
            }
        }
    }

    if (min_q > 30.0 && bwe->owd_floor_ref_sent_bps <= 0.0 && bwe->sent_bps > 0.0) {
        double ref_bps = (bwe->acked_bps > 0.0 && bwe->acked_bps < bwe->sent_bps)
            ? bwe->acked_bps : bwe->sent_bps;
        bwe->owd_floor_ref_sent_bps = ref_bps;
        bwe->owd_floor_cur_us = fb_min_owd_us;
        bwe->owd_floor_start_us = now_us;
    }
    if (bwe_sub_i64(now_us, bwe->owd_floor_start_us) >= BWE_OWD_FLOOR_EPOCH_US) {
        int64_t cur_floor = bwe->owd_floor_cur_us;
        int64_t prev_floor = bwe->owd_floor_prev_us;
        double floor_q_ms = (double)bwe_sub_i64(cur_floor, base_us) / 1000.0;
        int64_t floor_diff = bwe_sub_i64(cur_floor, prev_floor);
        int floor_flat = (floor_diff <= 12000LL && floor_diff >= -15000LL);
        int floor_not_draining = (floor_diff <= 25000LL && floor_diff >= -15000LL);
        int low_rate_or_idle = (bwe->sent_bps < 3000000.0 || bwe_is_semi_idle_healthy(bwe));
        int floor_rate_dropped = (bwe->owd_floor_ref_sent_bps > 0.0 &&
                                  bwe->sent_bps < 0.65 * bwe->owd_floor_ref_sent_bps);

        int rate_drop_ok = floor_rate_dropped &&
                           (bwe->owd_floor_flat_epochs == 0 || floor_not_draining);
        if (!congested_delivery &&
            ((step_recent && low_rate_or_idle && floor_flat) || rate_drop_ok) &&
            floor_q_ms > 30.0) {
            if (bwe->owd_floor_flat_epochs < 2) {
                bwe->owd_floor_flat_epochs++;
            }
            if (bwe->owd_floor_flat_epochs >= 2) {
                int64_t reset_owd = (prev_floor < cur_floor) ? prev_floor : cur_floor;
                owd_reset_baseline(bwe, now_us, reset_owd);
                trendline_reset_bursts(bwe);
                bwe->had_overuse = 0;
                bwe->last_delay_max_us = 0;
                new_q = (double)bwe_sub_i64(fb_last_owd_us, reset_owd) / 1000.0;
                if (new_q < 0.0) new_q = 0.0;
            }
        } else {
            bwe->owd_floor_flat_epochs = 0;
        }
        bwe->owd_floor_prev_us = cur_floor;
        bwe->owd_floor_cur_us = fb_min_owd_us;
        bwe->owd_floor_start_us = now_us;
    }

    if (new_q <= 25.0) {
        bwe->overuse_ep_start_us = 0;
        bwe->owd_floor_flat_epochs = 0;
        bwe->owd_floor_ref_sent_bps = 0.0;
    }
    if (new_q > 95.0) {
        if (bwe->qdelay_high_since_us == 0) bwe->qdelay_high_since_us = now_us;
    } else if (new_q <= 75.0) {
        bwe->qdelay_high_since_us = 0;
    }
    if (new_q > 125.0) {
        if (bwe->qdelay_elev_since_us == 0) bwe->qdelay_elev_since_us = now_us;
    } else if (new_q <= 85.0) {
        bwe->qdelay_elev_since_us = 0;
    }
    bwe->last_min_q_ms = min_q;
    bwe->qdelay_ms = new_q;
}

#endif
