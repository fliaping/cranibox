#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture_internal.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

/* DRM FourCC codes */
#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

#define TR_GBM_BO_USE_RENDERING (1U << 2)
#define TR_GBM_BO_USE_LINEAR    (1U << 4)

static atomic_uint_fast64_t g_next_dmabuf_id = 1;

static uint32_t wl_shm_to_drm_format(uint32_t wl_fmt) {
    switch (wl_fmt) {
        case WL_SHM_FORMAT_ARGB8888:
            return TR_DRM_FORMAT_ARGB8888;
        case WL_SHM_FORMAT_XRGB8888:
            return TR_DRM_FORMAT_XRGB8888;
        case WL_SHM_FORMAT_ABGR8888:
            return TR_DRM_FORMAT_ABGR8888;
        case WL_SHM_FORMAT_XBGR8888:
            return TR_DRM_FORMAT_XBGR8888;
        default:
            return wl_fmt;
    }
}

static void shm_buf_destroy(shm_buf_t *b) {
    if (b->wl_buf) {
        wl_buffer_destroy(b->wl_buf);
        b->wl_buf = NULL;
    }
    if (b->data && b->data != MAP_FAILED) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
    if (b->fd >= 0) {
        close(b->fd);
        b->fd = -1;
    }
    b->size       = 0;
    b->width      = 0;
    b->height     = 0;
    b->stride     = 0;
    b->wl_format  = 0;
    b->drm_format = 0;
}

static int shm_buf_ensure(struct wl_shm *shm, shm_buf_t *b,
                          uint32_t w, uint32_t h, uint32_t stride, uint32_t wl_fmt) {
    if (b->wl_buf && b->width == w && b->height == h &&
        b->stride == stride && b->wl_format == wl_fmt) {
        return 0;
    }

    shm_buf_destroy(b);

    size_t size = (size_t)stride * (size_t)h;
    if (size == 0) {
        return -1;
    }

    int fd = memfd_create("tailremote-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return -1;
    }

    uint8_t *data = (uint8_t *)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return -1;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    if (!pool) {
        munmap(data, size);
        close(fd);
        return -1;
    }

    struct wl_buffer *wl_buf = wl_shm_pool_create_buffer(
        pool, 0, (int32_t)w, (int32_t)h, (int32_t)stride, wl_fmt);
    wl_shm_pool_destroy(pool);

    if (!wl_buf) {
        munmap(data, size);
        close(fd);
        return -1;
    }

    b->fd         = fd;
    b->data       = data;
    b->size       = size;
    b->width      = w;
    b->height     = h;
    b->stride     = stride;
    b->wl_format  = wl_fmt;
    b->drm_format = wl_shm_to_drm_format(wl_fmt);
    b->wl_buf     = wl_buf;
    return 0;
}

static bool is_supported_dmabuf_format(uint32_t fmt) {
    return fmt == TR_DRM_FORMAT_ARGB8888 || fmt == TR_DRM_FORMAT_XRGB8888 ||
           fmt == TR_DRM_FORMAT_ABGR8888 || fmt == TR_DRM_FORMAT_XBGR8888;
}

static bool drm_render_node_is_nvidia(int render_idx) {
    char sysfs_path[128];
    snprintf(sysfs_path, sizeof(sysfs_path),
             "/sys/class/drm/renderD%d/device/vendor", render_idx);
    FILE *f = fopen(sysfs_path, "r");
    if (!f) {
        return false;
    }
    char buf[32];
    bool is_nv = false;
    if (fgets(buf, sizeof(buf), f)) {
        if (strtoul(buf, NULL, 0) == 0x10deUL) {
            is_nv = true;
        }
    }
    fclose(f);
    return is_nv;
}

static bool gbm_init_device(tr_capture_t *cap) {
    memset(&cap->gbm, 0, sizeof(cap->gbm));
    cap->drm_fd = -1;
    cap->gbm_dev = NULL;

    cap->gbm.so = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!cap->gbm.so) {
        return false;
    }
    cap->gbm.create_device   = (pfn_gbm_create_device)dlsym(cap->gbm.so, "gbm_create_device");
    cap->gbm.device_destroy  = (pfn_gbm_device_destroy)dlsym(cap->gbm.so, "gbm_device_destroy");
    cap->gbm.bo_create       = (pfn_gbm_bo_create)dlsym(cap->gbm.so, "gbm_bo_create");
    cap->gbm.bo_destroy      = (pfn_gbm_bo_destroy)dlsym(cap->gbm.so, "gbm_bo_destroy");
    cap->gbm.bo_get_fd       = (pfn_gbm_bo_get_fd)dlsym(cap->gbm.so, "gbm_bo_get_fd");
    cap->gbm.bo_get_stride   = (pfn_gbm_bo_get_stride)dlsym(cap->gbm.so, "gbm_bo_get_stride");
    cap->gbm.bo_get_offset   = (pfn_gbm_bo_get_offset)dlsym(cap->gbm.so, "gbm_bo_get_offset");
    cap->gbm.bo_get_modifier = (pfn_gbm_bo_get_modifier)dlsym(cap->gbm.so, "gbm_bo_get_modifier");

    if (!cap->gbm.create_device || !cap->gbm.device_destroy ||
        !cap->gbm.bo_create || !cap->gbm.bo_destroy ||
        !cap->gbm.bo_get_fd || !cap->gbm.bo_get_stride) {
        dlclose(cap->gbm.so);
        memset(&cap->gbm, 0, sizeof(cap->gbm));
        return false;
    }

    for (int idx = 128; idx <= 135; idx++) {
        if (drm_render_node_is_nvidia(idx)) {
            continue;
        }
        char dev_path[64];
        snprintf(dev_path, sizeof(dev_path), "/dev/dri/renderD%d", idx);
        int fd = open(dev_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        struct gbm_device *dev = cap->gbm.create_device(fd);
        if (dev) {
            cap->drm_fd  = fd;
            cap->gbm_dev = dev;
            return true;
        }
        close(fd);
    }

    dlclose(cap->gbm.so);
    memset(&cap->gbm, 0, sizeof(cap->gbm));
    return false;
}

static void dmabuf_buf_destroy(tr_capture_t *cap, dmabuf_buf_t *b) {
    if (b->wl_buf) {
        wl_buffer_destroy(b->wl_buf);
        b->wl_buf = NULL;
    }
    if (b->fd >= 0) {
        close(b->fd);
        b->fd = -1;
    }
    if (b->bo && cap->gbm.bo_destroy) {
        cap->gbm.bo_destroy(b->bo);
        b->bo = NULL;
    }
    b->width      = 0;
    b->height     = 0;
    b->stride     = 0;
    b->offset     = 0;
    b->drm_format = 0;
    b->modifier   = 0;
    b->id         = 0;
}

typedef struct {
    struct wl_buffer *wl_buf;
    bool              done;
    bool              failed;
} dmabuf_create_state_t;

static void dmabuf_params_created(void *data, struct zwp_linux_buffer_params_v1 *params,
                                  struct wl_buffer *buffer) {
    (void)params;
    dmabuf_create_state_t *st = (dmabuf_create_state_t *)data;
    st->wl_buf = buffer;
    st->done   = true;
}

static void dmabuf_params_failed(void *data, struct zwp_linux_buffer_params_v1 *params) {
    (void)params;
    dmabuf_create_state_t *st = (dmabuf_create_state_t *)data;
    st->failed = true;
    st->done   = true;
}

static const struct zwp_linux_buffer_params_v1_listener k_dmabuf_params_listener = {
    .created = dmabuf_params_created,
    .failed  = dmabuf_params_failed,
};

static int dmabuf_buf_ensure(tr_capture_t *cap, dmabuf_buf_t *b,
                             uint32_t w, uint32_t h, uint32_t drm_fmt) {
    if (b->wl_buf && b->width == w && b->height == h && b->drm_format == drm_fmt) {
        return 0;
    }

    dmabuf_buf_destroy(cap, b);

    if (!cap->gbm_dev || !cap->linux_dmabuf || cap->dmabuf_ver < 1 || w == 0 || h == 0) {
        return -1;
    }

    struct gbm_bo *bo = cap->gbm.bo_create(cap->gbm_dev, w, h, drm_fmt,
                                           TR_GBM_BO_USE_RENDERING | TR_GBM_BO_USE_LINEAR);
    if (!bo) {
        return -1;
    }

    int fd = cap->gbm.bo_get_fd(bo);
    if (fd < 0) {
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    uint32_t stride = cap->gbm.bo_get_stride(bo);
    uint32_t offset = cap->gbm.bo_get_offset ? cap->gbm.bo_get_offset(bo, 0) : 0;
    uint64_t mod    = cap->gbm.bo_get_modifier ? cap->gbm.bo_get_modifier(bo) : 0;

    struct wl_event_queue *q = wl_display_create_queue(cap->dpy);
    if (!q) {
        close(fd);
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    struct zwp_linux_buffer_params_v1 *params =
        zwp_linux_dmabuf_v1_create_params(cap->linux_dmabuf);
    if (!params) {
        wl_event_queue_destroy(q);
        close(fd);
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    dmabuf_create_state_t st;
    memset(&st, 0, sizeof(st));
    wl_proxy_set_queue((struct wl_proxy *)params, q);
    zwp_linux_buffer_params_v1_add_listener(params, &k_dmabuf_params_listener, &st);
    zwp_linux_buffer_params_v1_add(params, fd, 0, offset, stride,
                                   (uint32_t)(mod >> 32),
                                   (uint32_t)(mod & 0xFFFFFFFFU));
    zwp_linux_buffer_params_v1_create(params, (int32_t)w, (int32_t)h, drm_fmt, 0);
    wl_display_roundtrip_queue(cap->dpy, q);
    zwp_linux_buffer_params_v1_destroy(params);

    if (st.wl_buf) {
        wl_proxy_set_queue((struct wl_proxy *)st.wl_buf, NULL);
    }
    wl_event_queue_destroy(q);

    if (!st.done || st.failed || !st.wl_buf) {
        if (st.wl_buf) {
            wl_buffer_destroy(st.wl_buf);
        }
        close(fd);
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    b->bo         = bo;
    b->fd         = fd;
    b->width      = w;
    b->height     = h;
    b->stride     = stride;
    b->offset     = offset;
    b->drm_format = drm_fmt;
    b->modifier   = mod;
    b->id         = (uint64_t)atomic_fetch_add(&g_next_dmabuf_id, 1);
    b->wl_buf     = st.wl_buf;
    return 0;
}

void tr_capture_release_dmabufs(tr_capture_t *cap) {
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        dmabuf_buf_destroy(cap, &cap->dmabufs[i]);
    }
}

/* wl_output listener (v4 provides output name directly) */
static void output_handle_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                                   int32_t pw, int32_t ph, int32_t subpixel,
                                   const char *make, const char *model, int32_t transform) {
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}
static void output_handle_mode(void *data, struct wl_output *o, uint32_t flags,
                               int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)w; (void)h;
    wl_output_entry_t *entry = (wl_output_entry_t *)data;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && refresh > 0) {
        entry->refresh_hz = (refresh + 500) / 1000;
    }
}
static void output_handle_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}
static void output_handle_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)data; (void)o; (void)factor;
}
static void output_handle_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    wl_output_entry_t *entry = (wl_output_entry_t *)data;
    if (name) {
        snprintf(entry->name, sizeof(entry->name), "%s", name);
    }
}
static void output_handle_description(void *data, struct wl_output *o, const char *desc) {
    (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener k_output_listener = {
    .geometry    = output_handle_geometry,
    .mode        = output_handle_mode,
    .done        = output_handle_done,
    .scale       = output_handle_scale,
    .name        = output_handle_name,
    .description = output_handle_description,
};

/* wl_registry listener */
static void registry_handle_global(void *data, struct wl_registry *reg,
                                   uint32_t name, const char *iface, uint32_t version) {
    tr_capture_t *cap = (tr_capture_t *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t bind_ver = version < 4 ? version : 4;
        cap->compositor = (struct wl_compositor *)
            wl_registry_bind(reg, name, &wl_compositor_interface, bind_ver);
    } else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
        cap->idle_inhibit_mgr = (struct zwp_idle_inhibit_manager_v1 *)
            wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        cap->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3 ? version : 3;
        cap->linux_dmabuf = (struct zwp_linux_dmabuf_v1 *)
            wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, bind_ver);
        cap->dmabuf_ver = bind_ver;
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3 ? version : 3;
        cap->screencopy_mgr = (struct zwlr_screencopy_manager_v1 *)
            wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, bind_ver);
        cap->screencopy_ver = bind_ver;
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        if (cap->output_count < TR_MAX_OUTPUTS) {
            uint32_t bind_ver = version < 4 ? version : 4;
            wl_output_entry_t *e = &cap->outputs[cap->output_count++];
            memset(e, 0, sizeof(*e));
            e->global_name = name;
            e->output = (struct wl_output *)
                wl_registry_bind(reg, name, &wl_output_interface, bind_ver);
            wl_output_add_listener(e->output, &k_output_listener, e);
        }
    }
}

static void registry_handle_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_registry_listener = {
    .global        = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

/* zwlr_screencopy_frame_v1 listener */
static void submit_frame_copy(tr_capture_t *cap) {
    if (!cap->active_frame) {
        return;
    }

    if (!atomic_load(&cap->dmabuf_disabled) &&
        cap->linux_dmabuf && cap->dmabuf_ver >= 1 &&
        cap->gbm_dev && cap->got_dmabuf_info) {
        dmabuf_buf_t *db = &cap->dmabufs[cap->capture_idx];
        if (dmabuf_buf_ensure(cap, db, cap->dmabuf_w, cap->dmabuf_h, cap->dmabuf_fmt) == 0) {
            cap->active_is_dmabuf = true;
            if (cap->use_damage_next && cap->screencopy_ver >= 2) {
                zwlr_screencopy_frame_v1_copy_with_damage(cap->active_frame, db->wl_buf);
            } else {
                zwlr_screencopy_frame_v1_copy(cap->active_frame, db->wl_buf);
            }
            return;
        }
    }

    if (!cap->got_shm_info || !cap->shm) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
        cap->frame_failed = true;
        return;
    }

    cap->active_is_dmabuf = false;
    shm_buf_t *buf = &cap->bufs[cap->capture_idx];
    if (shm_buf_ensure(cap->shm, buf, cap->shm_w, cap->shm_h,
                       cap->shm_stride, cap->shm_fmt) != 0) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
        cap->frame_failed = true;
        return;
    }

    if (cap->use_damage_next && cap->screencopy_ver >= 2) {
        zwlr_screencopy_frame_v1_copy_with_damage(cap->active_frame, buf->wl_buf);
    } else {
        zwlr_screencopy_frame_v1_copy(cap->active_frame, buf->wl_buf);
    }
}

static void frame_handle_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    cap->got_shm_info = true;
    cap->shm_fmt      = format;
    cap->shm_w        = width;
    cap->shm_h        = height;
    cap->shm_stride   = stride;

    if (cap->screencopy_ver < 3) {
        submit_frame_copy(cap);
    }
}

static void frame_handle_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t flags) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    cap->frame_flags = flags;
}

static void frame_handle_ready(void *data, struct zwlr_screencopy_frame_v1 *frame,
                               uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
    (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
    tr_capture_t *cap = (tr_capture_t *)data;
    if (cap->active_frame == frame) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
    }
    cap->frame_done = true;
}

static void frame_handle_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    tr_capture_t *cap = (tr_capture_t *)data;
    if (cap->active_frame == frame) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
    }
    cap->frame_failed = true;
}

static void frame_handle_damage(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)data; (void)frame; (void)x; (void)y; (void)w; (void)h;
}

static void frame_handle_linux_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                      uint32_t format, uint32_t width, uint32_t height) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    if (!cap->got_dmabuf_info && is_supported_dmabuf_format(format)) {
        cap->got_dmabuf_info = true;
        cap->dmabuf_fmt      = format;
        cap->dmabuf_w        = width;
        cap->dmabuf_h        = height;
    }
}

static void frame_handle_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    submit_frame_copy(cap);
}

static const struct zwlr_screencopy_frame_v1_listener k_frame_listener = {
    .buffer       = frame_handle_buffer,
    .flags        = frame_handle_flags,
    .ready        = frame_handle_ready,
    .failed       = frame_handle_failed,
    .damage       = frame_handle_damage,
    .linux_dmabuf = frame_handle_linux_dmabuf,
    .buffer_done  = frame_handle_buffer_done,
};

void tr_capture_start_frame(tr_capture_t *cap) {
    if (cap->active_frame || !cap->screencopy_mgr || !cap->target_output) {
        return;
    }
    cap->got_shm_info     = false;
    cap->got_dmabuf_info  = false;
    cap->active_is_dmabuf = false;
    cap->frame_flags      = 0;
    cap->frame_done       = false;
    cap->frame_failed     = false;

    cap->active_frame = zwlr_screencopy_manager_v1_capture_output(
        cap->screencopy_mgr, atomic_load(&cap->show_cursor) ? 1 : 0, cap->target_output);
    if (cap->active_frame) {
        zwlr_screencopy_frame_v1_add_listener(cap->active_frame, &k_frame_listener, cap);
    }
}

static struct wl_output *select_target_output(tr_capture_t *cap) {
    if (cap->output_count <= 0) {
        return NULL;
    }

    char want[64] = {0};
    if (cap->display_id[0] != '\0') {
        snprintf(want, sizeof(want), "%s", cap->display_id);
    } else {
        tr_display_t list[TR_MAX_OUTPUTS];
        int n = tr_capture_list_displays(list, TR_MAX_OUTPUTS);
        for (int i = 0; i < n; i++) {
            if (list[i].primary) {
                snprintf(want, sizeof(want), "%s", list[i].id);
                break;
            }
        }
    }

    if (want[0] != '\0') {
        for (int i = 0; i < cap->output_count; i++) {
            if (strcmp(cap->outputs[i].name, want) == 0) {
                cap->monitor_hz = cap->outputs[i].refresh_hz;
                atomic_store(&cap->is_headless, is_headless_display_id(cap->outputs[i].name));
                return cap->outputs[i].output;
            }
        }
    }
    cap->monitor_hz = cap->outputs[0].refresh_hz;
    atomic_store(&cap->is_headless, is_headless_display_id(cap->outputs[0].name));
    return cap->outputs[0].output;
}

void tr_capture_close_wayland(tr_capture_t *cap) {
    if (cap->active_frame) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
    }
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        shm_buf_destroy(&cap->bufs[i]);
        dmabuf_buf_destroy(cap, &cap->dmabufs[i]);
        free(cap->flip_bufs[i]);
        cap->flip_bufs[i] = NULL;
        cap->flip_caps[i] = 0;
    }

    if (cap->gbm_dev && cap->gbm.device_destroy) {
        cap->gbm.device_destroy(cap->gbm_dev);
        cap->gbm_dev = NULL;
    }
    if (cap->drm_fd >= 0) {
        close(cap->drm_fd);
        cap->drm_fd = -1;
    }
    if (cap->gbm.so) {
        dlclose(cap->gbm.so);
        memset(&cap->gbm, 0, sizeof(cap->gbm));
    }

    for (int i = 0; i < cap->output_count; i++) {
        if (cap->outputs[i].output) {
            wl_output_destroy(cap->outputs[i].output);
            cap->outputs[i].output = NULL;
        }
    }
    cap->output_count  = 0;
    cap->target_output = NULL;
    cap->monitor_hz    = 0;

    if (cap->idle_inhibitor) {
        zwp_idle_inhibitor_v1_destroy(cap->idle_inhibitor);
        cap->idle_inhibitor = NULL;
    }
    if (cap->idle_surface) {
        wl_surface_destroy(cap->idle_surface);
        cap->idle_surface = NULL;
    }
    if (cap->idle_inhibit_mgr) {
        zwp_idle_inhibit_manager_v1_destroy(cap->idle_inhibit_mgr);
        cap->idle_inhibit_mgr = NULL;
    }
    if (cap->compositor) {
        wl_compositor_destroy(cap->compositor);
        cap->compositor = NULL;
    }
    if (cap->screencopy_mgr) {
        zwlr_screencopy_manager_v1_destroy(cap->screencopy_mgr);
        cap->screencopy_mgr = NULL;
    }
    if (cap->linux_dmabuf) {
        zwp_linux_dmabuf_v1_destroy(cap->linux_dmabuf);
        cap->linux_dmabuf = NULL;
    }
    if (cap->shm) {
        wl_shm_destroy(cap->shm);
        cap->shm = NULL;
    }
    if (cap->registry) {
        wl_registry_destroy(cap->registry);
        cap->registry = NULL;
    }
    if (cap->dpy) {
        wl_display_disconnect(cap->dpy);
        cap->dpy = NULL;
    }
}

bool tr_capture_open_wayland(tr_capture_t *cap) {
    cap->dpy = wl_display_connect(NULL);
    if (!cap->dpy) {
        fprintf(stderr, "[capture] wl_display_connect failed\n");
        return false;
    }

    cap->registry = wl_display_get_registry(cap->dpy);
    wl_registry_add_listener(cap->registry, &k_registry_listener, cap);
    wl_display_roundtrip(cap->dpy); /* globals */
    wl_display_roundtrip(cap->dpy); /* wl_output.name and mode events */

    if (!cap->shm || !cap->screencopy_mgr) {
        fprintf(stderr, "[capture] compositor missing wl_shm or zwlr_screencopy_manager_v1\n");
        tr_capture_close_wayland(cap);
        return false;
    }

    cap->target_output = select_target_output(cap);
    if (!cap->target_output) {
        fprintf(stderr, "[capture] no Wayland outputs available\n");
        tr_capture_close_wayland(cap);
        return false;
    }
    tr_capture_sync_cursor_hide(cap);

    if (cap->compositor && cap->idle_inhibit_mgr) {
        cap->idle_surface = wl_compositor_create_surface(cap->compositor);
        if (cap->idle_surface) {
            cap->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
                cap->idle_inhibit_mgr, cap->idle_surface);
            wl_display_flush(cap->dpy);
        }
    }

    if (cap->linux_dmabuf && cap->dmabuf_ver >= 1 && !atomic_load(&cap->dmabuf_disabled)) {
        (void)gbm_init_device(cap);
    }
    return true;
}
