#include "input/tr_stylus_uinput.h"
#include "tr_capture.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define TR_STYLUS_DEFAULT_TIMEOUT_NS 1500000000ULL
#define TR_STYLUS_GEOM_TTL_NS        500000000ULL
#define TR_STYLUS_MAX_DISPLAYS       16

static uint64_t now_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int32_t clamp_tilt_deg(int16_t hundredths) {
    int32_t v = (int32_t)hundredths;
    if (v < -9000) v = -9000;
    if (v > 9000) v = 9000;
    return v >= 0 ? (v + 50) / 100 : (v - 50) / 100;
}

static void push_ev(struct input_event *evs, size_t *n, uint16_t type, uint16_t code, int32_t value) {
    struct input_event *e = &evs[*n];
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->code = code;
    e->value = value;
    (*n)++;
}

static bool write_events_locked(tr_stylus_uinput_t *st, const struct input_event *evs, size_t n) {
    if (!st->has_fd || st->fd < 0 || n == 0) return false;
    const uint8_t *ptr = (const uint8_t *)evs;
    size_t rem = n * sizeof(evs[0]);
    while (rem > 0) {
        ssize_t wr = write(st->fd, ptr, rem);
        if (wr > 0) {
            ptr += (size_t)wr;
            rem -= (size_t)wr;
        } else if (wr < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

static void close_fd_locked(tr_stylus_uinput_t *st) {
    if (st->has_fd && st->fd >= 0) {
        if (st->is_uinput_dev) {
            (void)ioctl(st->fd, UI_DEV_DESTROY);
        }
        close(st->fd);
    }
    st->fd = -1;
    st->has_fd = false;
    st->is_uinput_dev = false;
    st->in_range = false;
    st->in_contact = false;
    st->barrel_down = false;
    st->timer_armed = false;
}

static bool setup_abs_axis(int fd, uint16_t code, int32_t min_v, int32_t max_v, int32_t res) {
    if (ioctl(fd, UI_SET_ABSBIT, code) < 0) return false;
    struct uinput_abs_setup abs_cfg;
    memset(&abs_cfg, 0, sizeof(abs_cfg));
    abs_cfg.code = code;
    abs_cfg.absinfo.minimum = min_v;
    abs_cfg.absinfo.maximum = max_v;
    abs_cfg.absinfo.resolution = res;
    return ioctl(fd, UI_ABS_SETUP, &abs_cfg) == 0;
}

static bool ensure_uinput_open_locked(tr_stylus_uinput_t *st) {
    if (st->has_fd && st->fd >= 0) return true;
    if (st->disable_uinput) return false;

    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == EACCES || errno == EPERM || errno == ENOENT) st->disable_uinput = true;
        return false;
    }

    bool ok = ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0 &&
              ioctl(fd, UI_SET_EVBIT, EV_ABS) == 0 &&
              ioctl(fd, UI_SET_EVBIT, EV_SYN) == 0 &&
              ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_PEN) == 0 &&
              ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_RUBBER) == 0 &&
              ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) == 0 &&
              ioctl(fd, UI_SET_KEYBIT, BTN_STYLUS) == 0 &&
              setup_abs_axis(fd, ABS_X, 0, 65535, 40) &&
              setup_abs_axis(fd, ABS_Y, 0, 65535, 40) &&
              setup_abs_axis(fd, ABS_PRESSURE, 0, 65535, 0) &&
              setup_abs_axis(fd, ABS_TILT_X, -90, 90, 57) &&
              setup_abs_axis(fd, ABS_TILT_Y, -90, 90, 57) &&
              setup_abs_axis(fd, ABS_DISTANCE, 0, 1, 0);

    if (ok) {
        struct uinput_setup usetup;
        memset(&usetup, 0, sizeof(usetup));
        usetup.id.bustype = BUS_VIRTUAL;
        usetup.id.vendor = 0x1d6b;
        usetup.id.product = 0x0109;
        usetup.id.version = 1;
        static const char k_name[] = "TailRemote Virtual Stylus";
        memcpy(usetup.name, k_name, sizeof(k_name));
        ok = ioctl(fd, UI_DEV_SETUP, &usetup) == 0 &&
             ioctl(fd, UI_DEV_CREATE) == 0;
    }

    if (!ok) {
        close(fd);
        return false;
    }

    st->fd = fd;
    st->has_fd = true;
    st->is_uinput_dev = true;
    st->in_range = false;
    st->in_contact = false;
    st->barrel_down = false;
    return true;
}

static void refresh_display_geom_locked(tr_stylus_uinput_t *st, uint64_t now_ns) {
    if (st->geom_valid && now_ns >= st->geom_updated_ns &&
        (now_ns - st->geom_updated_ns) < TR_STYLUS_GEOM_TTL_NS) {
        return;
    }
    st->geom_updated_ns = now_ns;
    st->geom_valid = true;
    st->geom_identity = true;

    tr_display_t displays[TR_STYLUS_MAX_DISPLAYS];
    int count = tr_capture_list_displays_cached(displays, TR_STYLUS_MAX_DISPLAYS);
    if (count <= 1) return;

    int target_idx = -1;
    int primary_idx = -1;
    double min_x = 0.0, min_y = 0.0, max_x = 0.0, max_y = 0.0;
    bool have_any = false;

    for (int i = 0; i < count; ++i) {
        if (displays[i].width <= 0 || displays[i].height <= 0) continue;
        double scale = (displays[i].scale > 0.1f) ? (double)displays[i].scale : 1.0;
        double lw = (double)displays[i].width / scale;
        double lh = (double)displays[i].height / scale;
        if (lw < 1.0) lw = (double)displays[i].width;
        if (lh < 1.0) lh = (double)displays[i].height;
        double lx0 = (double)displays[i].x;
        double ly0 = (double)displays[i].y;
        double lx1 = lx0 + lw;
        double ly1 = ly0 + lh;

        if (!have_any) {
            min_x = lx0;
            min_y = ly0;
            max_x = lx1;
            max_y = ly1;
            have_any = true;
        } else {
            if (lx0 < min_x) min_x = lx0;
            if (ly0 < min_y) min_y = ly0;
            if (lx1 > max_x) max_x = lx1;
            if (ly1 > max_y) max_y = ly1;
        }

        if (st->display_id[0] && strcmp(displays[i].id, st->display_id) == 0) {
            target_idx = i;
        }
        if (displays[i].primary && primary_idx < 0) {
            primary_idx = i;
        }
    }

    if (!have_any) return;
    if (target_idx < 0) target_idx = (primary_idx >= 0) ? primary_idx : 0;
    if (displays[target_idx].width <= 0 || displays[target_idx].height <= 0) return;

    double union_w = max_x - min_x;
    double union_h = max_y - min_y;
    if (union_w <= 0.0 || union_h <= 0.0) return;

    double t_scale = (displays[target_idx].scale > 0.1f) ? (double)displays[target_idx].scale : 1.0;
    double t_lw = (double)displays[target_idx].width / t_scale;
    double t_lh = (double)displays[target_idx].height / t_scale;
    if (t_lw < 1.0) t_lw = (double)displays[target_idx].width;
    if (t_lh < 1.0) t_lh = (double)displays[target_idx].height;
    double t_lx = (double)displays[target_idx].x;
    double t_ly = (double)displays[target_idx].y;

    if (fabs(t_lx - min_x) < 0.5 && fabs(t_ly - min_y) < 0.5 &&
        fabs(t_lw - union_w) < 0.5 && fabs(t_lh - union_h) < 0.5) {
        return;
    }

    st->geom_identity = false;
    st->target_lx = t_lx;
    st->target_ly = t_ly;
    st->target_lw = t_lw;
    st->target_lh = t_lh;
    st->union_min_x = min_x;
    st->union_min_y = min_y;
    st->union_w = union_w;
    st->union_h = union_h;
}

static void map_coords_locked(tr_stylus_uinput_t *st, uint16_t raw_x, uint16_t raw_y,
                              uint64_t now_ns, int32_t *out_x, int32_t *out_y) {
    refresh_display_geom_locked(st, now_ns);
    if (st->geom_identity || st->union_w <= 0.0 || st->union_h <= 0.0) {
        *out_x = (int32_t)raw_x;
        *out_y = (int32_t)raw_y;
        return;
    }
    double nx = (double)raw_x / 65535.0;
    double ny = (double)raw_y / 65535.0;
    double span_w = st->target_lw > 1.0 ? (st->target_lw - 1.0) : 0.0;
    double span_h = st->target_lh > 1.0 ? (st->target_lh - 1.0) : 0.0;
    double px = st->target_lx + 0.5 + nx * span_w;
    double py = st->target_ly + 0.5 + ny * span_h;
    double ux = ((px - st->union_min_x) / st->union_w) * 65535.0;
    double uy = ((py - st->union_min_y) / st->union_h) * 65535.0;
    if (ux < 0.0) ux = 0.0;
    if (ux > 65535.0) ux = 65535.0;
    if (uy < 0.0) uy = 0.0;
    if (uy > 65535.0) uy = 65535.0;
    *out_x = (int32_t)lround(ux);
    *out_y = (int32_t)lround(uy);
}

static void release_uinput_locked(tr_stylus_uinput_t *st) {
    st->timer_armed = false;
    if (!st->has_fd || st->fd < 0) {
        st->in_contact = false;
        st->in_range = false;
        st->barrel_down = false;
        return;
    }
    if (!st->in_contact && !st->in_range && !st->barrel_down) return;

    struct input_event evs[8];
    size_t n = 0;
    if (st->in_contact) {
        push_ev(evs, &n, EV_KEY, BTN_TOUCH, 0);
        push_ev(evs, &n, EV_ABS, ABS_PRESSURE, 0);
    }
    if (st->barrel_down) {
        push_ev(evs, &n, EV_KEY, BTN_STYLUS, 0);
    }
    if (st->in_range) {
        push_ev(evs, &n, EV_ABS, ABS_DISTANCE, 1);
        push_ev(evs, &n, EV_KEY, st->tool_rubber ? BTN_TOOL_RUBBER : BTN_TOOL_PEN, 0);
    }
    push_ev(evs, &n, EV_SYN, SYN_REPORT, 0);
    if (!write_events_locked(st, evs, n)) {
        close_fd_locked(st);
        return;
    }
    st->in_contact = false;
    st->barrel_down = false;
    st->in_range = false;
}

static void *stylus_timer_main(void *arg) {
    tr_stylus_uinput_t *st = (tr_stylus_uinput_t *)arg;
    pthread_mutex_lock(&st->mu);
    while (!st->timer_stop) {
        if (!st->timer_armed || !st->in_range || st->in_contact || st->inactivity_timeout_ns == 0) {
            st->timer_armed = false;
            pthread_cond_wait(&st->timer_cv, &st->mu);
            continue;
        }
        uint64_t now_ns = now_monotonic_ns();
        uint64_t elapsed = now_ns >= st->last_activity_ns ? (now_ns - st->last_activity_ns) : 0;
        if (elapsed >= st->inactivity_timeout_ns) {
            release_uinput_locked(st);
            continue;
        }
        uint64_t wait_ns = st->inactivity_timeout_ns - elapsed;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t total_nsec = (uint64_t)ts.tv_nsec + wait_ns;
        ts.tv_sec += (time_t)(total_nsec / 1000000000ULL);
        ts.tv_nsec = (long)(total_nsec % 1000000000ULL);
        (void)pthread_cond_timedwait(&st->timer_cv, &st->mu, &ts);
    }
    pthread_mutex_unlock(&st->mu);
    return NULL;
}

static void arm_inactivity_timer_locked(tr_stylus_uinput_t *st) {
    if (!st->initialized || st->timer_stop || !st->in_range || st->in_contact || st->inactivity_timeout_ns == 0) {
        return;
    }
    if (!st->timer_started) {
        if (pthread_create(&st->timer_thread, NULL, stylus_timer_main, st) != 0) {
            return;
        }
        st->timer_started = true;
    }
    if (!st->timer_armed) {
        st->timer_armed = true;
        pthread_cond_signal(&st->timer_cv);
    }
}

bool tr_stylus_uinput_available(void) {
    return access("/dev/uinput", W_OK) == 0;
}

bool tr_stylus_decode(const uint8_t *data, size_t len, tr_stylus_frame_t *out) {
    if (!data || !out || len != 20u || data[0] != 0x09u) return false;
    uint8_t flags = data[1];
    out->phase = (uint8_t)(flags & 0x03u);
    out->barrel = (flags & 0x04u) != 0;
    out->eraser = (flags & 0x08u) != 0;
    out->has_hover_tilt = (flags & 0x10u) != 0;
    out->has_roll = (flags & 0x20u) != 0;
    out->x = read_le16(data + 2);
    out->y = read_le16(data + 4);
    out->pressure = read_le16(data + 6);
    out->tilt_x = (int16_t)read_le16(data + 8);
    out->tilt_y = (int16_t)read_le16(data + 10);
    out->azimuth = read_le16(data + 12);
    out->roll = read_le16(data + 14);
    out->seq = read_le32(data + 16);
    return true;
}

void tr_stylus_uinput_init(tr_stylus_uinput_t *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->fd = -1;
    st->inactivity_timeout_ns = TR_STYLUS_DEFAULT_TIMEOUT_NS;
    pthread_mutex_init(&st->mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&st->timer_cv, &attr);
    pthread_condattr_destroy(&attr);
    st->initialized = true;
}

void tr_stylus_uinput_init_with_fd(tr_stylus_uinput_t *st, int fd) {
    if (!st) return;
    tr_stylus_uinput_init(st);
    if (fd >= 0) {
        st->fd = fd;
        st->has_fd = true;
        st->is_uinput_dev = false;
    }
}

void tr_stylus_uinput_set_timeout_ns(tr_stylus_uinput_t *st, uint64_t timeout_ns) {
    if (!st) return;
    pthread_mutex_lock(&st->mu);
    st->inactivity_timeout_ns = timeout_ns;
    if (timeout_ns == 0) {
        st->timer_armed = false;
        if (st->timer_started) pthread_cond_signal(&st->timer_cv);
    }
    pthread_mutex_unlock(&st->mu);
}

void tr_stylus_uinput_set_display(tr_stylus_uinput_t *st, const char *display_id) {
    if (!st) return;
    pthread_mutex_lock(&st->mu);
    snprintf(st->display_id, sizeof(st->display_id), "%s", display_id ? display_id : "");
    st->geom_valid = false;
    pthread_mutex_unlock(&st->mu);
}

void tr_stylus_uinput_open(tr_stylus_uinput_t *st) {
    if (!st || !tr_stylus_uinput_available()) return;
    pthread_mutex_lock(&st->mu);
    if (!st->disable_uinput) {
        (void)ensure_uinput_open_locked(st);
    }
    pthread_mutex_unlock(&st->mu);
}

void tr_stylus_uinput_handle(tr_stylus_uinput_t *st, const uint8_t *data, size_t len,
                             tr_input_t *fallback_in, bool *out_pen_up) {
    if (out_pen_up) *out_pen_up = false;
    if (!st) return;

    tr_stylus_frame_t f;
    if (!tr_stylus_decode(data, len, &f)) return;

    pthread_mutex_lock(&st->mu);
    if (f.phase == 0u || f.phase == 2u) {
        if (f.seq != 0u) {
            if (st->has_seq && (int32_t)(f.seq - st->last_seq) <= 0) {
                pthread_mutex_unlock(&st->mu);
                return;
            }
            st->last_seq = f.seq;
            st->has_seq = true;
        }
    } else {
        if (f.seq != 0u && (!st->has_seq || (int32_t)(f.seq - st->last_seq) > 0)) {
            st->last_seq = f.seq;
            st->has_seq = true;
        }
    }

    if (ensure_uinput_open_locked(st) && st->in_range && st->tool_rubber != f.eraser) {
        release_uinput_locked(st);
    }

    if (st->has_fd && st->fd >= 0) {
        uint64_t now_ns = now_monotonic_ns();
        int32_t abs_x = (int32_t)f.x;
        int32_t abs_y = (int32_t)f.y;
        map_coords_locked(st, f.x, f.y, now_ns, &abs_x, &abs_y);

        struct input_event evs[12];
        size_t n = 0;
        bool next_tool_rubber = st->in_range ? st->tool_rubber : f.eraser;

        if (!st->in_range) {
            push_ev(evs, &n, EV_KEY, next_tool_rubber ? BTN_TOOL_RUBBER : BTN_TOOL_PEN, 1);
        }

        bool want_contact = false;
        if (f.phase == 1u) {
            want_contact = true;
        } else if (f.phase == 2u) {
            want_contact = st->in_contact;
        }

        int32_t tx = 0;
        int32_t ty = 0;
        if (want_contact || f.phase == 3u || f.has_hover_tilt) {
            tx = clamp_tilt_deg(f.tilt_x);
            ty = clamp_tilt_deg(f.tilt_y);
        }

        push_ev(evs, &n, EV_ABS, ABS_X, abs_x);
        push_ev(evs, &n, EV_ABS, ABS_Y, abs_y);
        push_ev(evs, &n, EV_ABS, ABS_PRESSURE, want_contact ? (int32_t)f.pressure : 0);
        push_ev(evs, &n, EV_ABS, ABS_DISTANCE, want_contact ? 0 : 1);
        push_ev(evs, &n, EV_ABS, ABS_TILT_X, tx);
        push_ev(evs, &n, EV_ABS, ABS_TILT_Y, ty);

        if (want_contact != st->in_contact) {
            push_ev(evs, &n, EV_KEY, BTN_TOUCH, want_contact ? 1 : 0);
        }
        if (f.barrel != st->barrel_down) {
            push_ev(evs, &n, EV_KEY, BTN_STYLUS, f.barrel ? 1 : 0);
        }
        push_ev(evs, &n, EV_SYN, SYN_REPORT, 0);

        if (!write_events_locked(st, evs, n)) {
            close_fd_locked(st);
            pthread_mutex_unlock(&st->mu);
            return;
        }

        if (st->in_contact && !want_contact && f.phase == 3u && out_pen_up) {
            *out_pen_up = true;
        }
        st->in_range = true;
        st->tool_rubber = next_tool_rubber;
        st->in_contact = want_contact;
        st->barrel_down = f.barrel;
        st->last_activity_ns = now_ns;
        if (st->in_contact) {
            st->timer_armed = false;
        } else {
            arm_inactivity_timer_locked(st);
        }
        pthread_mutex_unlock(&st->mu);
        return;
    }

    bool do_move = (fallback_in != NULL);
    bool do_btn = false;
    bool btn_down = false;
    if (fallback_in) {
        if (f.phase == 1u) {
            if (!st->fallback_btn_down) {
                st->fallback_btn_down = true;
                do_btn = true;
                btn_down = true;
            }
        } else if (f.phase == 0u || f.phase == 3u) {
            if (st->fallback_btn_down) {
                st->fallback_btn_down = false;
                do_btn = true;
                btn_down = false;
            }
            if (f.phase == 3u && out_pen_up) {
                *out_pen_up = true;
            }
        }
    }
    pthread_mutex_unlock(&st->mu);

    if (do_move) {
        double nx = (double)f.x / 65535.0;
        double ny = (double)f.y / 65535.0;
        tr_input_mouse_move(fallback_in, nx, ny);
        if (do_btn) {
            tr_input_mouse_button(fallback_in, 0u, btn_down);
        }
    }
}

bool tr_stylus_uinput_leave_proximity(tr_stylus_uinput_t *st, tr_input_t *fallback_in, bool preserve_contact) {
    if (!st) return true;
    bool release_fallback = false;
    pthread_mutex_lock(&st->mu);
    if (preserve_contact && (st->in_contact || st->fallback_btn_down)) {
        pthread_mutex_unlock(&st->mu);
        return false;
    }
    if (st->in_range || st->in_contact || st->barrel_down) {
        release_uinput_locked(st);
    }
    if (st->fallback_btn_down) {
        st->fallback_btn_down = false;
        release_fallback = true;
    }
    pthread_mutex_unlock(&st->mu);
    if (release_fallback && fallback_in) {
        tr_input_mouse_button(fallback_in, 0u, false);
    }
    return true;
}

void tr_stylus_uinput_release(tr_stylus_uinput_t *st, tr_input_t *fallback_in) {
    if (!st) return;
    bool release_fallback = false;
    pthread_mutex_lock(&st->mu);
    release_uinput_locked(st);
    st->has_seq = false;
    st->last_seq = 0;
    if (st->fallback_btn_down) {
        st->fallback_btn_down = false;
        release_fallback = true;
    }
    pthread_mutex_unlock(&st->mu);
    if (release_fallback && fallback_in) {
        tr_input_mouse_button(fallback_in, 0u, false);
    }
}

void tr_stylus_uinput_close(tr_stylus_uinput_t *st, tr_input_t *fallback_in) {
    if (!st) return;
    pthread_mutex_lock(&st->mu);
    bool join_timer = st->timer_started;
    pthread_t thr = st->timer_thread;
    if (join_timer) {
        st->timer_started = false;
        st->timer_stop = true;
        st->timer_armed = false;
        pthread_cond_signal(&st->timer_cv);
    }
    pthread_mutex_unlock(&st->mu);
    if (join_timer) {
        pthread_join(thr, NULL);
    }

    bool release_fallback = false;
    pthread_mutex_lock(&st->mu);
    if (join_timer) st->timer_stop = false;
    release_uinput_locked(st);
    close_fd_locked(st);
    st->has_seq = false;
    st->last_seq = 0;
    if (st->fallback_btn_down) {
        st->fallback_btn_down = false;
        release_fallback = true;
    }
    pthread_mutex_unlock(&st->mu);
    if (release_fallback && fallback_in) {
        tr_input_mouse_button(fallback_in, 0u, false);
    }
}

void tr_stylus_uinput_destroy(tr_stylus_uinput_t *st, tr_input_t *fallback_in) {
    if (!st) return;
    tr_stylus_uinput_close(st, fallback_in);
    if (st->initialized) {
        st->initialized = false;
        pthread_cond_destroy(&st->timer_cv);
        pthread_mutex_destroy(&st->mu);
    }
}
