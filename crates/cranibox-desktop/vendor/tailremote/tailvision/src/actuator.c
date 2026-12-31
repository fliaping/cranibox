#include "internal.h"

uint32_t tv_rate_step(uint32_t rate, uint32_t quantum) {
    if (quantum < 2) return rate;
    return rate < quantum ? quantum : rate - rate % quantum;
}

double tv_quality_step(double quality, uint16_t intervals) {
    if (!intervals) return quality;
    double top = floor(TV_MAX_QUALITY * intervals);
    return tv_clip(round(quality * intervals), 1, top) / intervals;
}

static double cost(const tv_actuator *a) {
    return tv_max(a->write_time, a->changing_time - a->stable_time);
}

void tv_choose_rate(tailvision_session *s, const tailvision_frame *f,
                    uint32_t requested, double pressure) {
    tv_actuator *a = &s->actuator;
    if (f->rate_limit_bps && requested > f->rate_limit_bps) requested = f->rate_limit_bps;
    uint32_t quantum = s->config.bitrate_quantum;
    if (f->rate_limit_bps && quantum > f->rate_limit_bps) quantum = f->rate_limit_bps;
    requested = tv_rate_step(requested, quantum);
    double relative = ((double)requested - a->average_rate) / tv_max(requested, a->average_rate);
    if (relative * a->evidence <= 0) a->evidence = 0;
    a->evidence += relative * s->period;
    bool urgent = f->bits_per_second < a->previous_rate || f->refresh || f->keyframe ||
                  (f->rate_limit_bps && a->average_rate > f->rate_limit_bps) ||
                  (pressure > TV_HORIZON && a->average_rate >= a->previous_rate);
    a->previous_rate = f->bits_per_second;
    if (urgent || fabs(a->evidence) >= cost(a)) {
        a->average_rate = requested;
        a->evidence = 0;
    }
}

bool tv_choose_quality(tailvision_session *s, const tailvision_frame *f,
                       const tv_budget *b, double elapsed) {
    tv_actuator *a = &s->actuator;
    double step = s->config.quality_intervals ? 1.0 / s->config.quality_intervals : TV_STEP;
    double quality = a->quality;
    double requested = b->ideal;
    if (b->rolling && b->exposed) {
        if (b->pressure > s->period * 2 && requested > quality) requested = quality;
        requested = round(requested / step) * step;
        bool urgent = b->current_seconds > TV_HORIZON || b->pressure > TV_HORIZON ||
                      f->bits_per_second < a->previous_rate;
        double level = quality * quality;
        double benefit = (b->sustainable - level) / tv_max(step * step, tv_max(level, b->sustainable));
        if (benefit * a->evidence <= 0 || quality == requested) a->evidence = 0;
        if (quality != requested) a->evidence += benefit * tv_min(elapsed, TV_HORIZON);
        double penalty = cost(a);
        bool late = elapsed > s->period && elapsed < TV_HORIZON && fabs(a->evidence) < penalty + s->period;
        if (!urgent && (fabs(a->evidence) < penalty || late)) requested = quality;
    } else if (!b->full) {
        a->evidence = 0;
        requested = floor(requested / step + 1e-6) * step;
        if (b->unchanged) requested = tv_max(quality, requested);
    }
    if (fabs(requested - quality) < step / 2) requested = quality;
    requested = tv_quality_step(requested, s->config.quality_intervals);
    if (f->refresh && !b->full && requested <= quality) return false;
    if (quality != requested) a->evidence = 0;
    a->previous_rate = f->bits_per_second;
    a->quality = requested;
    return true;
}

void tv_record_write(tv_actuator *a, double elapsed, double period) {
    double weight = a->write_time > 0 ? period / (TV_HORIZON + period) : 1;
    a->write_time += (tv_clip(elapsed, 0, TV_HORIZON) - a->write_time) * weight;
}

void tv_record_duration(tv_actuator *a, double duration, bool changed, double weight) {
    double *mean = changed ? &a->changing_time : &a->stable_time;
    *mean += (duration - *mean) * (*mean > 0 ? weight : 1);
}
