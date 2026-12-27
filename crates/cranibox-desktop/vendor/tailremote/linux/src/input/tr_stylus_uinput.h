#pragma once

#include "tr_input.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t phase;
    bool barrel;
    bool eraser;
    bool has_hover_tilt;
    bool has_roll;
    uint16_t x;
    uint16_t y;
    uint16_t pressure;
    int16_t tilt_x;
    int16_t tilt_y;
    uint16_t azimuth;
    uint16_t roll;
    uint32_t seq;
} tr_stylus_frame_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t timer_cv;
    pthread_t timer_thread;
    bool initialized;
    bool timer_started;
    bool timer_armed;
    bool timer_stop;
    uint64_t inactivity_timeout_ns;
    uint64_t last_activity_ns;
    int fd;
    bool has_fd;
    bool is_uinput_dev;
    bool disable_uinput;
    bool in_range;
    bool in_contact;
    bool tool_rubber;
    bool barrel_down;
    bool fallback_btn_down;
    bool has_seq;
    uint32_t last_seq;
    char display_id[64];
    bool geom_valid;
    bool geom_identity;
    uint64_t geom_updated_ns;
    double target_lx;
    double target_ly;
    double target_lw;
    double target_lh;
    double union_min_x;
    double union_min_y;
    double union_w;
    double union_h;
} tr_stylus_uinput_t;

bool tr_stylus_uinput_available(void);
bool tr_stylus_decode(const uint8_t *data, size_t len, tr_stylus_frame_t *out);

void tr_stylus_uinput_init(tr_stylus_uinput_t *st);
void tr_stylus_uinput_init_with_fd(tr_stylus_uinput_t *st, int fd);
void tr_stylus_uinput_set_timeout_ns(tr_stylus_uinput_t *st, uint64_t timeout_ns);
void tr_stylus_uinput_set_display(tr_stylus_uinput_t *st, const char *display_id);
void tr_stylus_uinput_open(tr_stylus_uinput_t *st);
void tr_stylus_uinput_handle(tr_stylus_uinput_t *st, const uint8_t *data, size_t len,
                             tr_input_t *fallback_in, bool *out_pen_up);
bool tr_stylus_uinput_leave_proximity(tr_stylus_uinput_t *st, tr_input_t *fallback_in, bool preserve_contact);
void tr_stylus_uinput_release(tr_stylus_uinput_t *st, tr_input_t *fallback_in);
void tr_stylus_uinput_close(tr_stylus_uinput_t *st, tr_input_t *fallback_in);
void tr_stylus_uinput_destroy(tr_stylus_uinput_t *st, tr_input_t *fallback_in);

#ifdef __cplusplus
}
#endif
