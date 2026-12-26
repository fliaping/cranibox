#pragma once

#include "tr_capture.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#define TR_MAX_OUTPUTS 16
#define TR_BUF_SLOTS 3

struct gbm_device;
struct gbm_bo;

typedef struct gbm_device *(*pfn_gbm_create_device)(int fd);
typedef void (*pfn_gbm_device_destroy)(struct gbm_device *gbm);
typedef struct gbm_bo *(*pfn_gbm_bo_create)(struct gbm_device *gbm, uint32_t width,
                                            uint32_t height, uint32_t format, uint32_t flags);
typedef void (*pfn_gbm_bo_destroy)(struct gbm_bo *bo);
typedef int (*pfn_gbm_bo_get_fd)(struct gbm_bo *bo);
typedef uint32_t (*pfn_gbm_bo_get_stride)(struct gbm_bo *bo);
typedef uint32_t (*pfn_gbm_bo_get_offset)(struct gbm_bo *bo, int plane);
typedef uint64_t (*pfn_gbm_bo_get_modifier)(struct gbm_bo *bo);

typedef struct {
    void                   *so;
    pfn_gbm_create_device   create_device;
    pfn_gbm_device_destroy  device_destroy;
    pfn_gbm_bo_create       bo_create;
    pfn_gbm_bo_destroy      bo_destroy;
    pfn_gbm_bo_get_fd       bo_get_fd;
    pfn_gbm_bo_get_stride   bo_get_stride;
    pfn_gbm_bo_get_offset   bo_get_offset;
    pfn_gbm_bo_get_modifier bo_get_modifier;
} gbm_libs_t;

typedef struct {
    struct wl_output *output;
    uint32_t          global_name;
    char              name[64];
    int               refresh_hz;
} wl_output_entry_t;

typedef struct {
    int               fd;
    uint8_t          *data;
    size_t            size;
    uint32_t          width;
    uint32_t          height;
    uint32_t          stride;
    uint32_t          wl_format;
    uint32_t          drm_format;
    struct wl_buffer *wl_buf;
} shm_buf_t;

typedef struct {
    struct gbm_bo    *bo;
    int               fd;
    uint32_t          width;
    uint32_t          height;
    uint32_t          stride;
    uint32_t          offset;
    uint32_t          drm_format;
    uint64_t          modifier;
    uint64_t          id;
    struct wl_buffer *wl_buf;
} dmabuf_buf_t;

struct tr_capture {
    char         display_id[64];
    int          target_fps;
    tr_frame_cb  on_frame;
    tr_cursor_cb on_cursor;
    void        *userdata;

    pthread_t    thread;
    bool         started;
    atomic_bool  active;
    atomic_bool  is_headless;
    bool         cursor_hidden_acquired;
    atomic_bool  stop_req;
    atomic_bool  settle_req;
    atomic_bool  show_cursor;
    atomic_bool  cursor_dirty;
    atomic_bool  dmabuf_disabled;
    int          wake_fd;

    /* Wayland objects (capture thread only) */
    struct wl_display                  *dpy;
    struct wl_registry                 *registry;
    struct wl_compositor               *compositor;
    struct zwp_idle_inhibit_manager_v1 *idle_inhibit_mgr;
    struct wl_surface                  *idle_surface;
    struct zwp_idle_inhibitor_v1       *idle_inhibitor;
    struct wl_shm                      *shm;
    struct zwp_linux_dmabuf_v1         *linux_dmabuf;
    uint32_t                            dmabuf_ver;
    struct zwlr_screencopy_manager_v1  *screencopy_mgr;
    uint32_t                            screencopy_ver;

    gbm_libs_t         gbm;
    int                drm_fd;
    struct gbm_device *gbm_dev;

    wl_output_entry_t outputs[TR_MAX_OUTPUTS];
    int               output_count;
    struct wl_output *target_output;
    int               monitor_hz;

    shm_buf_t    bufs[TR_BUF_SLOTS];
    dmabuf_buf_t dmabufs[TR_BUF_SLOTS];
    uint8_t     *flip_bufs[TR_BUF_SLOTS];
    size_t       flip_caps[TR_BUF_SLOTS];
    int          capture_idx;
    bool         active_is_dmabuf;

    pthread_t       worker_thread;
    bool            worker_started;
    pthread_mutex_t mb_mu;
    pthread_cond_t  mb_cv;
    bool            mb_stop;
    bool            mb_has_frame;
    bool            mb_has_new;
    bool            mb_is_settle;
    bool            mb_is_dmabuf;
    bool            mb_was_flipped;
    int             mb_idx;
    int             worker_idx;
    int64_t         mb_pts_us;

    struct zwlr_screencopy_frame_v1 *active_frame;
    bool     use_damage_next;
    bool     got_shm_info;
    uint32_t shm_fmt;
    uint32_t shm_w;
    uint32_t shm_h;
    uint32_t shm_stride;
    bool     got_dmabuf_info;
    uint32_t dmabuf_fmt;
    uint32_t dmabuf_w;
    uint32_t dmabuf_h;
    uint32_t frame_flags;
    bool     frame_done;
    bool     frame_failed;
};

static inline bool is_headless_display_id(const char *display_id) {
    return display_id && strcmp(display_id, "TAILREMOTE") == 0;
}

void tr_capture_wake_dpms(void);
void tr_capture_sync_cursor_hide(tr_capture_t *cap);
void tr_capture_release_cursor_hide(tr_capture_t *cap);

bool tr_capture_open_wayland(tr_capture_t *cap);
void tr_capture_close_wayland(tr_capture_t *cap);
void tr_capture_start_frame(tr_capture_t *cap);
void tr_capture_release_dmabufs(tr_capture_t *cap);
