#ifndef TAILVISION_INTERNAL_H
#define TAILVISION_INTERNAL_H

#include "../include/tailvision.h"
#include <math.h>
#include <float.h>
#include <string.h>

#define TV_HORIZON 0.060
#define TV_ERROR_TARGET 1.25
#define TV_MAX_QUALITY 0.90
#define TV_STEP 0.01

/* Classify binary64 inputs without comparing a signaling NaN. */
_Static_assert(sizeof(double) == sizeof(uint64_t) && FLT_RADIX == 2 &&
               DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024, "TailVision requires binary64");
static inline bool tv_finite(double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    const uint64_t exponent = UINT64_C(0x7ff0000000000000);
    return (bits & exponent) != exponent;
}

static inline double tv_min(double a, double b) { return a < b ? a : b; }
static inline double tv_max(double a, double b) { return a > b ? a : b; }
static inline double tv_clip(double x, double lo, double hi) { return tv_max(lo, tv_min(x, hi)); }
static inline double tv_unit(double x) { return tv_clip(x, 0, 1); }
static inline double tv_opening_scale(uint32_t bits_per_second, double initial_price) {
    double opening = (double)bits_per_second * 0.20 / 8;
    return tv_min(1, sqrt(opening / initial_price));
}

static inline double tv_seconds(uint64_t now, uint64_t then) {
    return now > then ? (double)(now - then) * 1e-9 : 0;
}

typedef struct {
    uint64_t sequence, started_ns, tag;
    uint32_t timestamp;
    bool changed, rolling, accepted, refresh;
    double area, overhead, span, quality, moving, repaint, rising;
} tv_prediction;

typedef struct {
    double initial_price, raw_bytes;
    double repaint, movement, refinement, floor_cost, uncertainty;
    double ceiling, span, error, rate, debt, reserved;
    uint64_t last_ns, last_feedback_ns;
    uint16_t pending, cursor;
    uint32_t last_bytes;
    bool has_error, stalled, small_update;
} tv_feedback;

typedef struct {
    double quality, evidence, write_time, stable_time, changing_time;
    uint32_t average_rate, previous_rate;
} tv_actuator;

struct tailvision_session {
    tailvision_config config;
    uint64_t sequence, last_frame_ns, last_source_ns, content_ns;
    double source_interval;
    tv_feedback feedback;
    tv_actuator actuator;
    tailvision_setting previous;
    double period;
    bool awaiting_submit, finished;
    tv_prediction predictions[];
};

typedef struct {
    double allowance, ideal, sustainable, pressure, current_seconds;
    double area, overhead, scrolling, repaint, refinement, reuse;
    bool rolling, full, exposed, unchanged;
} tv_budget;

bool tv_quality_budget(const tailvision_session *s, const tailvision_frame *frame,
                       tailvision_content content, double elapsed, tv_budget *out);
bool tv_rate_budget(tailvision_session *s, const tailvision_frame *frame,
                    tailvision_content content, tailvision_decision *d, tv_prediction *prediction);
void tv_predict_quality(const tv_budget *budget, double quality, double previous,
                        tv_prediction *prediction);
bool tv_choose_quality(tailvision_session *s, const tailvision_frame *frame,
                       const tv_budget *budget, double elapsed);
uint32_t tv_rate_step(uint32_t rate, uint32_t quantum);
double tv_quality_step(double quality, uint16_t intervals);
void tv_choose_rate(tailvision_session *s, const tailvision_frame *frame,
                    uint32_t requested, double pressure);
void tv_record_write(tv_actuator *actuator, double elapsed, double period);
void tv_record_duration(tv_actuator *actuator, double duration, bool changed, double weight);

void tv_begin(tv_feedback *feedback, const tailvision_frame *frame, double span);
void tv_reserve(tailvision_session *session, tv_prediction prediction);
void tv_observe(tailvision_session *session, tv_prediction *p, const tailvision_result *result);

#endif
