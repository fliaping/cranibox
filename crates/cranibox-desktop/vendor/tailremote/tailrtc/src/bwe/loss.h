#ifndef TAILRTC_BWE_LOSS_H
#define TAILRTC_BWE_LOSS_H

#include "../tailrtc_internal.h"

static void bwe_advance_loss_win(tailrtc_bwe_t *bwe)
{
    bwe->loss_win_id = (bwe->loss_win_id == UINT32_MAX) ? 1u : (bwe->loss_win_id + 1u);
}

static int bwe_is_sym_osc_delay(const tailrtc_bwe_t *bwe)
{
    if (bwe->rtt_ms <= 0.0 || bwe->min_rtt_ms <= 0.0) return 0;
    double rtt_delta_ms = bwe->rtt_ms - bwe->min_rtt_ms;
    return (bwe->last_min_q_ms > 15.0 && bwe->last_min_q_ms < 48.0 &&
            rtt_delta_ms >= 1.65 * bwe->last_min_q_ms &&
            rtt_delta_ms <= 2.35 * bwe->last_min_q_ms &&
            (rtt_delta_ms - bwe->last_min_q_ms) >= 20.0 &&
            (bwe->acked_bps <= 0.0 || bwe->acked_bps >= 0.80 * bwe->sent_bps));
}

static void loss_controller_update(tailrtc_bwe_t *bwe, int64_t now_us, uint32_t recv_cnt, uint32_t lost_cnt)
{
    if (bwe->loss_win_start_us == 0) {
        bwe->loss_win_start_us = now_us;
    }
    bwe->loss_win_recv = bwe_add_u32(bwe->loss_win_recv, recv_cnt);
    bwe->loss_win_lost = bwe_add_u32(bwe->loss_win_lost, lost_cnt);

    uint64_t total = (uint64_t)bwe->loss_win_recv + (uint64_t)bwe->loss_win_lost;
    int64_t elapsed_us = bwe_sub_i64(now_us, bwe->loss_win_start_us);
    int ready = (total >= 100u) ||
                (total >= 20u && elapsed_us >= 250000LL) ||
                (total >= 20u && bwe->loss_win_lost >= 10u) ||
                (bwe->loss_target_bps < bwe->max_bps && total >= 8u &&
                 bwe->loss_win_lost == 0u && elapsed_us >= 250000LL) ||
                (elapsed_us >= 500000LL);
    if (!ready) {
        return;
    }

    if (total > 0u) {
        double loss_rate = (double)bwe->loss_win_lost / (double)total;
        int sparse_sample = (total < 15u || bwe->loss_win_lost < 3u);
        int is_idle_alr = bwe_is_idle_alr(bwe);
        if (!sparse_sample || loss_rate < bwe->last_loss_rate || loss_rate < 0.02) {
            bwe->last_loss_rate = loss_rate;
        }
        int queue_loss = (loss_rate > 0.06 && bwe->qdelay_ms >= 30.0 &&
                          bwe->sent_bps >= 0.55 * (double)bwe->target_bps);
        int empty_queue_sparse = (bwe->has_owd && bwe->qdelay_ms < 10.0 &&
                                  bwe->acked_bps >= 0.55 * bwe->sent_bps &&
                                  bwe->loss_win_lost < 5u && total < 25u);
        int rtt_drop_reorder = (bwe->owd_drop_us > 0 &&
                                bwe_sub_i64(now_us, bwe->owd_drop_us) < 350000LL &&
                                bwe->qdelay_ms < 15.0);
        if ((loss_rate > 0.10 || queue_loss) && !sparse_sample &&
            !empty_queue_sparse && !rtt_drop_reorder && !is_idle_alr) {
            int64_t since_any_dec = (bwe->last_decrease_us > 0) ? bwe_sub_i64(now_us, bwe->last_decrease_us) : 1000000LL;
            if ((bwe->last_loss_decrease_us == 0 || bwe_sub_i64(now_us, bwe->last_loss_decrease_us) >= 300000LL) &&
                since_any_dec >= 200000LL) {
                double factor = 1.0 - 0.5 * loss_rate;
                if (factor < 0.72) factor = 0.72;
                if (factor > 0.88) factor = 0.88;
                int asym_fwd_q = (bwe->qdelay_ms >= 15.0 &&
                                  bwe->rtt_ms > 0.0 && bwe->min_rtt_ms > 0.0 &&
                                  (bwe->rtt_ms - bwe->min_rtt_ms) < 1.50 * bwe->qdelay_ms);
                int saturated = (bwe->acked_bps > 0.0) &&
                                (bwe->sent_bps >= 0.55 * (double)bwe->target_bps) &&
                                (bwe->qdelay_ms >= 30.0 ||
                                 (loss_rate >= 0.15 && asym_fwd_q) ||
                                 (loss_rate >= 0.30 && bwe->acked_bps < 0.55 * bwe->sent_bps));
                double base = (saturated && bwe->acked_bps < (double)bwe->target_bps)
                    ? bwe->acked_bps
                    : (double)bwe->target_bps;
                bwe->loss_target_bps = clamp_u32(base * factor, bwe->min_bps, bwe->max_bps);
                if (bwe->loss_target_bps < bwe->delay_target_bps) {
                    bwe->delay_target_bps = bwe->loss_target_bps;
                }
                bwe->had_overuse = 1;
                bwe->overuse_ep_start_us = 0;
                bwe->rate_state = 2; /* DECREASE */
                bwe->last_decrease_us = now_us;
                bwe->last_loss_decrease_us = now_us;
            }
        } else if (loss_rate < 0.02) {
            if (bwe->qdelay_ms < 30.0) {
                int was_loss_limited = (bwe->loss_target_bps < bwe->max_bps);
                bwe->loss_target_bps = bwe->max_bps;
                if (was_loss_limited && bwe->qdelay_ms < 25.0 &&
                    (bwe->last_delay_max_us == 0 || bwe_sub_i64(now_us, bwe->last_delay_max_us) >= 2500000LL)) {
                    bwe->had_overuse = 0;
                    bwe->rate_state = 0; /* INCREASE */
                }
            } else if (bwe->loss_target_bps < bwe->max_bps) {
                double recovered = (double)bwe->loss_target_bps * 1.35 + 500000.0;
                bwe->loss_target_bps = clamp_u32(recovered, bwe->min_bps, bwe->max_bps);
            }
        } else if (loss_rate <= 0.05 && bwe->loss_target_bps < bwe->max_bps &&
                   bwe->qdelay_ms < 25.0) {
            double recovered = (double)bwe->loss_target_bps * 1.35 + 500000.0;
            bwe->loss_target_bps = clamp_u32(recovered, bwe->min_bps, bwe->max_bps);
        }
    }

    bwe->loss_win_recv = 0;
    bwe->loss_win_lost = 0;
    bwe->loss_win_start_us = now_us;
    bwe_advance_loss_win(bwe);
}

#endif
