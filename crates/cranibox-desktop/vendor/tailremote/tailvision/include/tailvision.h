#ifndef TAILVISION_H
#define TAILVISION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tailvision_session tailvision_session;
typedef struct tailvision_analyzer tailvision_analyzer;

typedef enum {
    TAILVISION_NONE = 0,
    TAILVISION_BITRATE,
    TAILVISION_QUALITY
} tailvision_control;

typedef struct {
    uint64_t stream_id;
    uint32_t width, height, bits_per_second;
    uint16_t fps;
    bool ten_bit;
    tailvision_control control;
    /* Leave zero for continuous controls. A discrete quality range has N intervals. */
    uint16_t quality_intervals;
    uint32_t bitrate_quantum;
} tailvision_config;

typedef struct {
    double changed, moved, distance, luma_span;
    bool available;
    /* Optional mean horizontal luma difference as a fraction of the code range. */
    double gradient;
} tailvision_content;

typedef struct {
    uint64_t time_ns, source_ns;
    uint32_t timestamp, bits_per_second, rate_limit_bps;
    uint16_t fps;
    bool refresh, keyframe;
    tailvision_content content;
} tailvision_frame;

typedef struct {
    uint64_t stream_id, sequence;
} tailvision_ticket;

typedef struct {
    double quality;
    uint32_t bits_per_second;
} tailvision_setting;

typedef struct {
    tailvision_ticket ticket;
    double budget_bytes, ideal_quality, period;
    tailvision_setting setting;
    bool needs_write;
} tailvision_decision;

typedef struct {
    uint64_t time_ns;
    uint32_t bytes;
    bool sent, has_error;
    /* RMS in 8-bit code values, normalized by the adapter before submission. */
    double rms_error;
} tailvision_result;

/* Estimate the session ceiling from the active capture dimensions and cadence. */
uint32_t tailvision_bitrate_limit(bool data_saver, uint32_t width, uint32_t height,
                                   uint16_t fps, uint32_t maximum_bps);

/* The caller assigns a distinct stream_id to each encoder lifetime and serializes calls.
 * Dimensions, rate and fps are positive. Area fits uint32_t.
 * Creation reserves one second of prediction slots. Reset keeps the sequence space. */
tailvision_session *tailvision_create(const tailvision_config *config);
void tailvision_reset(tailvision_session *session);
void tailvision_destroy(tailvision_session *session);
tailvision_setting tailvision_current(const tailvision_session *session);

/* Supply a positive transport rate and fps. False means no submission.
 * Pair each true decision with one submit before the next decision. The adapter
 * supplies the setter outcome, measured seconds and its own opaque frame tag.
 * Complete after send, including failed submissions. Callbacks may arrive out of order. */
bool tailvision_decide(tailvision_session *session, const tailvision_frame *frame,
                       tailvision_decision *decision);
bool tailvision_submit(tailvision_session *session, tailvision_ticket ticket,
                       bool write_succeeded, double write_seconds, uint64_t tag);
bool tailvision_tag(const tailvision_session *session, tailvision_ticket ticket, uint64_t *tag);
bool tailvision_complete(tailvision_session *session, tailvision_ticket ticket,
                         const tailvision_result *result);

/* Ask after a submission and again on wake, using the monotonic frame clock.
 * False ends optional refinement. On success, wait the returned seconds.
 * Zero means the current picture can be resubmitted as a refresh now. */
bool tailvision_next_refresh(const tailvision_session *session, uint64_t now_ns, double *seconds);

/* Optional, serialized on the capture thread. Input is a readable NV12 or
 * little-endian P010 luma plane. Other sources can supply normalized features
 * directly or set content.available to false. */
tailvision_analyzer *tailvision_analyzer_create(void);
void tailvision_analyzer_destroy(tailvision_analyzer *analyzer);
void tailvision_analyzer_reset(tailvision_analyzer *analyzer);
tailvision_content tailvision_analyze(tailvision_analyzer *analyzer, const uint8_t *luma,
                                      size_t bytes, size_t pitch, uint32_t width,
                                      uint32_t height, uint8_t sample_bytes);

/* The platform probes actual outputs on identical pictures at two quality levels. */
tailvision_control tailvision_select_control(bool bitrate_available, uint32_t low_bytes,
                                            uint32_t high_bytes);
bool tailvision_has_headroom(uint64_t pixels, double minimum_interval, double pixel_rate);
typedef struct {
    uint64_t area;
    int32_t id;
} tailvision_motion_mode;
void tailvision_consider_motion(tailvision_motion_mode *best, int32_t id,
                                uint32_t horizontal, uint32_t vertical, bool cached);

#ifdef __cplusplus
}
#endif
#endif
