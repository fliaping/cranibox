#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[64];
    char name[128];
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int32_t refresh_hz;
    float scale;
    bool primary;
    bool headless;
} tr_display_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
    uint64_t drm_modifier;
    uint64_t dmabuf_id;
    int dmabuf_fd;          /* >= 0 if is_dmabuf == true, owned by caller during callback */
    const uint8_t *shm_data;/* non-NULL if is_dmabuf == false (XRGB8888 / ARGB8888) */
    size_t shm_size;
    int64_t pts_us;         /* monotonic microseconds */
    bool is_dmabuf;
    bool is_settle;         /* true for post-stop static refinement frames */
    bool y_invert;
} tr_frame_t;

typedef struct {
    bool visible;
    int32_t x;
    int32_t y;
    int32_t hot_x;
    int32_t hot_y;
    int32_t width;
    int32_t height;
    const uint8_t *rgba;    /* optional RGBA8888 bitmap when shape changes */
    size_t rgba_size;
    uint64_t shape_seq;
} tr_cursor_t;

typedef void (*tr_frame_cb)(const tr_frame_t *frame, void *userdata);
typedef void (*tr_cursor_cb)(const tr_cursor_t *cursor, void *userdata);

typedef struct tr_capture tr_capture_t;

/* Enumerate Hyprland / Wayland outputs. Returns count written (<= max_out), or < 0 on error. */
int tr_capture_list_displays(tr_display_t *out, int max_out);

/* Create or resize a headless Hyprland output (e.g. "TAILREMOTE"). Returns 0 on success. */
int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap);

/* Remove a previously created headless Hyprland output. Returns 0 on success. */
int tr_capture_remove_headless(const char *name);

/* Create a Wayland capture session targeting display_id (NULL/"" = primary or first output). */
tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                void *userdata);

int tr_capture_start(tr_capture_t *cap);
void tr_capture_stop(tr_capture_t *cap);
void tr_capture_set_show_cursor(tr_capture_t *cap, bool show);
void tr_capture_disable_dmabuf(tr_capture_t *cap);
void tr_capture_request_settle(tr_capture_t *cap);
void tr_capture_destroy(tr_capture_t *cap);

#ifdef __cplusplus
}
#endif
