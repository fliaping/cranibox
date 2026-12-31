#include "internal.h"

uint32_t tailvision_bitrate_limit(bool data_saver, uint32_t width, uint32_t height,
                                   uint16_t fps, uint32_t maximum_bps) {
    if (!data_saver) return maximum_bps;
    double relative = width && height && fps
        ? (double)width * height * fps / (1920.0 * 1080 * 30) : 1;
    double rate = 5000000 * sqrt(relative);
    return (uint32_t)tv_min(maximum_bps, tv_max(1, rate));
}

static double redraw(tailvision_content c) {
    return c.changed * (1 - c.moved) * (1 - c.moved);
}

static bool resolved(const tailvision_session *s) {
    const tv_feedback *q = &s->feedback;
    return q->has_error && !q->small_update && q->error <= TV_ERROR_TARGET &&
           (s->config.control == TAILVISION_BITRATE || s->actuator.quality > 0.5);
}

static double pressure(const tv_feedback *state, double period) {
    return state->debt / state->rate + 0.5 * tv_max(0, state->reserved / state->rate - period);
}

bool tv_rate_budget(tailvision_session *s, const tailvision_frame *f,
                    tailvision_content c, tailvision_decision *d, tv_prediction *p) {
    const tv_feedback *q = &s->feedback;
    double period = s->period;
    if (f->refresh && !f->keyframe &&
        (q->pending || q->debt / q->rate > period || q->stalled || resolved(s))) return false;

    bool first = s->last_frame_ns == 0;
    bool motion = !first && !f->keyframe && !f->refresh;
    double load = pressure(q, period);
    double price = f->refresh ? q->refinement / q->initial_price : 1;
    double duration = period;
    if (f->refresh && q->small_update && !f->keyframe) {
        double elapsed = tv_seconds(f->time_ns, s->last_frame_ns);
        double credit = tv_max(0, period - q->last_bytes / q->rate);
        duration = tv_max(period, tv_min(period + credit, tv_min(elapsed, TV_HORIZON)));
    }
    d->budget_bytes = q->rate * duration / (1 + load / TV_HORIZON);
    double request = 8 * d->budget_bytes / (period * tv_max(1, price));
    if (first || f->keyframe) {
        double scale = tv_opening_scale(f->bits_per_second, q->initial_price);
        double initial = f->bits_per_second * (first ? scale : sqrt(scale));
        request = tv_min(request, initial);
    }
    double exposure = c.available ? redraw(c) : 0;
    if (motion && exposure > 0) {
        double repaint = q->initial_price * exposure;
        request = tv_min(request, f->bits_per_second * tv_opening_scale(f->bits_per_second, repaint));
    }
    uint32_t wanted = (uint32_t)tv_clip(request, 1, UINT32_MAX);
    tv_choose_rate(s, f, wanted, load);
    double expected = (double)s->actuator.average_rate * period / 8 * price;
    p->rolling = motion;
    p->overhead = f->refresh ? 0 : expected;
    p->rising = f->refresh ? expected : 0;
    return true;
}

static double reserve_factor(const tv_feedback *q, bool refresh) {
    return 1 + q->uncertainty * (refresh ? 1 : 0.25);
}

static double quantum_seconds(const tailvision_session *s) {
    const tv_feedback *q = &s->feedback;
    double step = s->config.quality_intervals ? 1.0 / s->config.quality_intervals : TV_STEP;
    double quality = s->actuator.quality;
    double next = (floor(quality / step + 0.5) + 1) * step;
    if (next > tv_min(TV_MAX_QUALITY, q->ceiling) + 1e-9) return 1;
    double gain = tv_max(q->refinement, q->initial_price * 0.5) * reserve_factor(q, true);
    double from = quality * quality, to = next * next;
    return gain * (to - from) * (to + from) / q->rate;
}

bool tailvision_next_refresh(const tailvision_session *s, uint64_t now, double *seconds) {
    if (!seconds) return false;
    *seconds = 0;
    if (!s || s->awaiting_submit || !s->sequence || s->sequence == UINT64_MAX ||
        s->finished || now < s->last_frame_ns)
        return false;
    const tv_feedback *q = &s->feedback;
    double age = tv_seconds(now, s->content_ns);
    if (age >= 1 || q->rate == 0) return false;
    double elapsed = tv_seconds(now, s->last_frame_ns);
    double work = tv_max(s->actuator.stable_time, s->actuator.changing_time);
    double quiet = s->period + tv_max(s->period, work);
    double invested = tv_seconds(s->last_frame_ns, s->content_ns);
    double relative = q->has_error ? tv_max(1, q->error / TV_ERROR_TARGET) : 1;
    quiet += invested / relative;
    double wait = tv_max(0, quiet - elapsed);
    if (q->pending) {
        if (wait == 0) wait = s->period;
    } else {
        bool quality = s->config.control == TAILVISION_QUALITY;
        if (q->stalled || resolved(s)) return false;
        double service = q->debt / q->rate - tv_seconds(now, q->last_ns);
        wait = tv_max(wait, service);
        if (quality) {
            double cost = quantum_seconds(s);
            if (cost > TV_HORIZON) return false;
            wait = tv_max(wait, cost - elapsed);
        }
    }
    if (age + wait >= 1) return false;
    *seconds = wait;
    return true;
}

bool tv_quality_budget(const tailvision_session *s, const tailvision_frame *f,
                       tailvision_content c, double elapsed, tv_budget *b) {
    const tv_feedback *q = &s->feedback;
    double period = s->period, quality = s->actuator.quality;
    double ceiling = tv_min(TV_MAX_QUALITY, q->ceiling);
    bool clear = quality >= ceiling || resolved(s);
    if (f->refresh && !f->keyframe && (q->pending || q->debt / q->rate > period || clear)) return false;

    bool first = s->last_frame_ns == 0;
    b->full = first || f->keyframe;
    b->rolling = !b->full && !f->refresh && (elapsed <= TV_HORIZON || c.moved > 0.5);
    b->unchanged = c.changed == 0;
    double novelty = redraw(c);
    double revealed = tv_min(c.changed, c.distance * c.moved);
    double replaced = b->full ? 1 : tv_min(1, 2 * novelty + revealed);
    b->exposed = b->full || revealed + 0.5 * novelty > 0;
    b->reuse = tv_clip(1 - replaced, 0, 1);
    double motion = tv_min(1, c.moved * c.moved + tv_max(0, 1 - elapsed / TV_HORIZON) * (1 - c.moved));
    double frames = 1 + (b->rolling ? motion : 0) * tv_max(0, TV_HORIZON / period - 1);
    double horizon = TV_HORIZON * 0.65;
    if (f->refresh && !b->full) {
        double minimum = quantum_seconds(s);
        if (minimum > TV_HORIZON) return false;
        if (q->has_error) {
            double fraction = q->error / (q->error + TV_ERROR_TARGET);
            horizon = tv_min(elapsed, TV_HORIZON) * fraction;
        }
        horizon = tv_max(horizon, minimum);
    }
    double fresh = tv_min(horizon, elapsed);
    double demand = tv_max(period, b->rolling ? fresh * (1 - motion) : fresh);
    double duration = tv_max(frames * demand, (b->rolling ? 1 - motion : 1) * TV_HORIZON * sqrt(replaced));

    b->pressure = pressure(q, period);
    b->area = b->full ? 0 : c.changed;
    b->overhead = q->floor_cost * b->area;
    b->allowance = tv_max(0, q->rate * duration - b->overhead * frames) / (1 + b->pressure / TV_HORIZON);
    double initial = q->initial_price;
    double prior = tv_clip(q->repaint, initial / 2, initial * 2);
    double price = q->movement + (prior - q->movement) * replaced;
    b->scrolling = b->full ? 0 : revealed * price;
    b->repaint = b->full ? tv_max(initial * 0.5, q->repaint) : novelty * 0.5 * price;
    b->refinement = b->reuse * tv_max(q->refinement, initial * 0.5);

    double frame_price = b->scrolling + b->repaint;
    b->current_seconds = (b->overhead + frame_price * quality * quality) / q->rate;
    double cost = frame_price * frames;
    double forecast = b->allowance / tv_max(1, cost);
    double available = tv_min(b->allowance, q->rate * tv_max(0, TV_HORIZON - b->pressure));
    double gain = b->refinement * reserve_factor(q, f->refresh);
    double paid = available + quality * quality * (gain * quality * quality);
    double reachable = 2 * paid / tv_max(1, cost + sqrt(cost * cost + 4 * gain * paid));
    b->sustainable = tv_min(ceiling * ceiling, forecast);
    double target = tv_max(tv_min(forecast, quality * quality), reachable);
    if (first) {
        if (f->bits_per_second != s->config.bits_per_second)
            quality = tv_min(TV_MAX_QUALITY, tv_opening_scale(f->bits_per_second, initial));
        double texture = (double)s->config.width * s->config.height * 3 * c.gradient;
        b->ideal = quality;
        if (quality > TV_STEP && texture > initial * quality)
            b->ideal = tv_max(TV_STEP, quality * quality * initial / texture);
    } else {
        b->ideal = tv_max(TV_STEP, sqrt(tv_min(b->sustainable, target)));
    }
    return true;
}

void tv_predict_quality(const tv_budget *b, double quality, double previous, tv_prediction *p) {
    double level = quality * quality;
    double transfer = b->reuse * b->repaint;
    p->rolling = b->rolling;
    p->area = b->area;
    p->overhead = b->overhead;
    p->quality = quality;
    p->moving = (b->scrolling + transfer) * level;
    p->repaint = (b->repaint - transfer) * level;
    p->rising = b->refinement * tv_max(0, level - previous * previous) * (level + previous * previous);
}
