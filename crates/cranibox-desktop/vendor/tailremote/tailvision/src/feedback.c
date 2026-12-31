#include "internal.h"

static void advance(tv_feedback *q, uint64_t time_ns) {
    if (time_ns <= q->last_ns) return;
    q->debt = tv_max(0, q->debt - tv_seconds(time_ns, q->last_ns) * q->rate);
    q->last_ns = time_ns;
}

void tv_begin(tv_feedback *q, const tailvision_frame *f, double span) {
    advance(q, f->time_ns);
    q->rate = (double)f->bits_per_second / 8;
    if (!f->refresh) q->span = tv_max(1.0 / 255, span);
}

static double variable(const tv_prediction *p) {
    return p->moving + p->rising + p->repaint;
}

void tv_reserve(tailvision_session *s, tv_prediction p) {
    tv_feedback *q = &s->feedback;
    tv_prediction *slot = &s->predictions[q->cursor];
    if (slot->sequence) {
        q->pending--;
        q->reserved = tv_max(0, q->reserved - slot->moving - slot->rising - slot->repaint - slot->overhead);
    }
    *slot = p;
    q->cursor = (uint16_t)((q->cursor + 1u) % s->config.fps);
    q->reserved += variable(&p) + p.overhead;
    q->pending++;
}

static void learn_costs(tailvision_session *s, const tv_prediction *p, double observed, double interval) {
    tv_feedback *q = &s->feedback;
    double predicted = variable(p);
    if (predicted < DBL_MIN) return;
    double miss = observed - predicted - p->overhead;
    double quantum = TV_STEP * TV_STEP;
    double rigid = p->area * tv_min(1, quantum / tv_max(quantum, p->quality * p->quality));
    double floor = q->floor_cost + rigid * miss * interval / (TV_HORIZON + interval);
    q->floor_cost = tv_clip(floor, 0, q->raw_bytes);
    double denominator = predicted + q->rate * TV_HORIZON;
    double innovation = (1 - rigid) * miss / denominator;
    double change = tv_clip(innovation, -0.5, 1) / predicted;
    q->movement = tv_clip(q->movement * (1 + change * p->moving), 1, q->raw_bytes * s->config.fps);
    q->refinement = tv_clip(q->refinement * (1 + change * p->rising), 1, q->raw_bytes);
    q->repaint = tv_clip(q->repaint * (1 + change * p->repaint), 1, q->raw_bytes);
    if (p->rising > 0) {
        double risk = tv_clip(innovation * 2, 0, 2);
        q->uncertainty += (risk - q->uncertainty) * predicted / denominator;
    }
}

void tv_observe(tailvision_session *s, tv_prediction *p, const tailvision_result *result) {
    tv_feedback *q = &s->feedback;
    bool current = p->sequence == s->sequence;
    p->sequence = 0;
    q->pending--;
    q->reserved = q->pending ? tv_max(0, q->reserved - variable(p) - p->overhead) : 0;
    advance(q, result->time_ns);
    if (!result->sent) return;
    q->debt = tv_min((double)UINT64_MAX, q->debt + result->bytes);
    if (!p->accepted) return;

    bool valid = result->has_error && tv_finite(result->rms_error) &&
                 result->rms_error >= 0 && result->rms_error <= 255;
    double latest = valid ? result->rms_error / pow(p->span, 0.8) : 0;
    if (current) {
        double improvement = q->error * q->error - latest * latest;
        double work = tv_min(TV_HORIZON, tv_seconds(result->time_ns, p->started_ns));
        double cost = TV_ERROR_TARGET * TV_ERROR_TARGET * tv_max(result->bytes, work * q->rate);
        bool reliable = s->config.control == TAILVISION_BITRATE || p->quality > 0.5;
        q->last_bytes = result->bytes;
        bool brief = !p->refresh || (q->small_update &&
                     tv_seconds(result->time_ns, s->content_ns) < TV_HORIZON);
        q->small_update = s->config.control == TAILVISION_BITRATE &&
                          result->bytes < q->rate * s->period && brief;
        q->stalled = p->refresh && !q->small_update && (!valid ||
            (reliable && q->has_error && improvement * q->rate * TV_HORIZON <= cost));
        q->has_error = valid;
        q->error = latest;
    }
    double interval = q->last_feedback_ns ? tv_seconds(result->time_ns, q->last_feedback_ns) : 0;
    if (result->time_ns > q->last_feedback_ns) q->last_feedback_ns = result->time_ns;
    if (p->rolling && result->time_ns > p->started_ns) {
        double duration = tv_min(TV_HORIZON, tv_seconds(result->time_ns, p->started_ns));
        tv_record_duration(&s->actuator, duration, p->changed, interval / (TV_HORIZON + interval));
    }
    if (current && valid && p->quality > 0.5) {
        double square = latest * latest;
        double target = TV_ERROR_TARGET * TV_ERROR_TARGET;
        double delta = (square - target) / (square + target);
        double equivalent = p->quality + p->quality * (1 - p->quality) * delta;
        double limit = tv_clip(equivalent, 0.5, TV_MAX_QUALITY);
        double support = tv_min(1, (double)result->bytes / (q->rate * s->period));
        q->ceiling += (limit - q->ceiling) * support * interval / (TV_HORIZON + interval);
    }
    learn_costs(s, p, result->bytes, interval);
}
