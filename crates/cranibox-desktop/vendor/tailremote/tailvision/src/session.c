#include "internal.h"
#include <stdlib.h>

static size_t session_bytes(uint16_t fps) {
    return sizeof(tailvision_session) + (size_t)fps * sizeof(tv_prediction);
}

tailvision_session *tailvision_create(const tailvision_config *config) {
    if (!config || !config->width || !config->height || !config->fps || !config->bits_per_second ||
        config->height > UINT32_MAX / config->width ||
        (config->control != TAILVISION_QUALITY && config->control != TAILVISION_BITRATE) ||
        (config->control == TAILVISION_QUALITY && config->quality_intervals == 1)) return NULL;
    tailvision_session *s = malloc(session_bytes(config->fps));
    if (!s) return NULL;
    s->config = *config;
    s->sequence = 0;
    tailvision_reset(s);
    return s;
}

void tailvision_reset(tailvision_session *s) {
    if (!s) return;
    uint64_t sequence = s->sequence;
    tailvision_config config = s->config;
    memset(s, 0, session_bytes(config.fps));
    s->sequence = sequence;
    s->config = config;
    double pixels = (double)config.width * config.height;
    double initial = pixels / 3;
    s->feedback = (tv_feedback) {
        .initial_price = initial, .raw_bytes = pixels * (config.ten_bit ? 3 : 1.5),
        .repaint = initial, .movement = initial, .refinement = initial,
        .ceiling = 0.85, .span = 1
    };
    double scale = tv_opening_scale(config.bits_per_second, initial);
    double quality = tv_min(TV_MAX_QUALITY, scale);
    s->actuator.quality = tv_quality_step(quality, config.quality_intervals);
    uint32_t rate = (uint32_t)tv_max(1, config.bits_per_second * scale);
    s->actuator.average_rate = tv_rate_step(rate, config.bitrate_quantum);
}

void tailvision_destroy(tailvision_session *s) { free(s); }

tailvision_setting tailvision_current(const tailvision_session *s) {
    tailvision_setting result = {0};
    if (!s) return result;
    if (s->config.control == TAILVISION_QUALITY) result.quality = s->actuator.quality;
    else result.bits_per_second = s->actuator.average_rate;
    return result;
}

static double cadence(tailvision_session *s, const tailvision_frame *f, double tick) {
    if (!f->refresh) {
        double gap = s->last_source_ns && f->source_ns > s->last_source_ns ?
                     tv_seconds(f->source_ns, s->last_source_ns) : tick;
        if (gap > TV_HORIZON || !s->last_source_ns) s->source_interval = tick;
        else s->source_interval += (gap - s->source_interval) * gap / (TV_HORIZON + gap);
        s->last_source_ns = f->source_ns;
    }
    return tick + tv_max(0, s->source_interval - tick);
}

static tailvision_content observation(const tailvision_frame *f, double period, double elapsed) {
    if (f->refresh) return (tailvision_content){ .available = true };
    tailvision_content c = f->content;
    if (!c.available || !tv_finite(c.changed) || !tv_finite(c.moved) ||
        !tv_finite(c.distance) || !tv_finite(c.luma_span) || !tv_finite(c.gradient)) {
        double share = tv_min(1, period / tv_max(period, elapsed));
        return (tailvision_content){ .changed = 1, .moved = 1, .distance = period * share, .luma_span = 1 };
    }
    c.changed = tv_unit(c.changed);
    c.moved = tv_unit(c.moved);
    c.distance = tv_unit(c.distance);
    c.luma_span = tv_unit(c.luma_span);
    c.gradient = tv_unit(c.gradient);
    return c;
}

bool tailvision_decide(tailvision_session *s, const tailvision_frame *f, tailvision_decision *out) {
    if (!out) return false;
    *out = (tailvision_decision){0};
    if (!s || !f || !f->fps || !f->bits_per_second || s->awaiting_submit ||
        s->sequence == UINT64_MAX) return false;
    double tick = 1.0 / f->fps;
    double elapsed = s->last_frame_ns && f->time_ns >= s->last_frame_ns ?
                     tv_seconds(f->time_ns, s->last_frame_ns) : tick;
    s->period = cadence(s, f, tick);
    tailvision_content c = observation(f, s->period, elapsed);
    tv_begin(&s->feedback, f, c.luma_span);

    s->previous = tailvision_current(s);
    tv_prediction p = { .timestamp = f->timestamp, .started_ns = f->time_ns, .span = s->feedback.span };
    if (s->config.control == TAILVISION_QUALITY) {
        tv_budget b;
        if (!tv_quality_budget(s, f, c, elapsed, &b) || !tv_choose_quality(s, f, &b, elapsed)) return false;
        tv_predict_quality(&b, s->actuator.quality, s->previous.quality, &p);
        out->ideal_quality = b.ideal;
        out->budget_bytes = b.allowance;
    } else if (!tv_rate_budget(s, f, c, out, &p)) return false;

    out->setting = tailvision_current(s);
    out->period = s->period;
    out->needs_write = out->setting.quality != s->previous.quality ||
                       out->setting.bits_per_second != s->previous.bits_per_second;
    if (!f->refresh || f->keyframe) s->content_ns = f->time_ns;
    s->finished = false;
    p.refresh = f->refresh && !f->keyframe;
    p.sequence = ++s->sequence;
    p.changed = out->needs_write;
    tv_reserve(s, p);
    s->awaiting_submit = true;
    s->last_frame_ns = f->time_ns;
    out->ticket = (tailvision_ticket){ s->config.stream_id, s->sequence };
    return true;
}

static bool lookup(const tailvision_session *s, tailvision_ticket t, size_t *index) {
    if (!s || !t.sequence || t.stream_id != s->config.stream_id || t.sequence > s->sequence) return false;
    uint64_t age = s->sequence - t.sequence;
    uint32_t slots = s->config.fps;
    if (age >= slots) return false;
    *index = (s->feedback.cursor + slots - 1u - (uint32_t)age) % slots;
    return s->predictions[*index].sequence == t.sequence;
}

bool tailvision_submit(tailvision_session *s, tailvision_ticket t, bool success,
                       double seconds, uint64_t tag) {
    size_t index;
    if (!lookup(s, t, &index) || !s->awaiting_submit || t.sequence != s->sequence) return false;
    tv_prediction *p = &s->predictions[index];
    s->awaiting_submit = false;
    p->tag = tag;
    p->accepted = success || !p->changed;
    if (p->changed && tv_finite(seconds) && seconds >= 0) tv_record_write(&s->actuator, seconds, s->period);
    if (!p->accepted) {
        if (s->config.control == TAILVISION_QUALITY) s->actuator.quality = s->previous.quality;
        else s->actuator.average_rate = s->previous.bits_per_second;
    }
    return true;
}

bool tailvision_tag(const tailvision_session *s, tailvision_ticket t, uint64_t *tag) {
    size_t index;
    if (!tag || !lookup(s, t, &index) || (s->awaiting_submit && s->sequence == t.sequence)) return false;
    *tag = s->predictions[index].tag;
    return true;
}

bool tailvision_complete(tailvision_session *s, tailvision_ticket t, const tailvision_result *result) {
    size_t index;
    if (!result || !lookup(s, t, &index) || (s->awaiting_submit && s->sequence == t.sequence)) return false;
    if (t.sequence == s->sequence && (!result->sent || !s->predictions[index].accepted))
        s->finished = true;
    tv_observe(s, &s->predictions[index], result);
    return true;
}
