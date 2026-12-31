#pragma once

#include "tr_portal_session.h"
#include "portal/tr_portal_clipboard.h"
#include "tr_capture.h"
#include "input/tr_input_xkb.h"

#include <pthread.h>
#include <stdatomic.h>

#ifdef TAILREMOTE_HAS_SDBUS
#include <systemd/sd-bus.h>

#define TR_MUTTER_REMOTE_DESKTOP "org.gnome.Mutter.RemoteDesktop"
bool tr_portal_name_has_owner(sd_bus *bus, const char *name, uint64_t timeout_us);
bool tr_portal_wake_gnome(sd_bus *bus, const atomic_bool *cancel);
#endif

#define TR_PORTAL_DEST       "org.freedesktop.portal.Desktop"
#define TR_PORTAL_PATH       "/org/freedesktop/portal/desktop"
#define TR_PORTAL_IFACE_RD   "org.freedesktop.portal.RemoteDesktop"
#define TR_PORTAL_IFACE_SC   "org.freedesktop.portal.ScreenCast"
#define TR_PORTAL_IFACE_CLIP "org.freedesktop.portal.Clipboard"
#define TR_PORTAL_IFACE_REQ  "org.freedesktop.portal.Request"
#define TR_PORTAL_IFACE_SESS "org.freedesktop.portal.Session"

#define TR_PORTAL_SRC_MONITOR    1u
#define TR_PORTAL_SRC_VIRTUAL    4u
#define TR_PORTAL_TOKEN_MAX      512
#define TR_PORTAL_MAX_CLOSED_CBS 16

typedef struct {
    tr_portal_closed_cb cb;
    void *userdata;
} tr_portal_closed_entry_t;

enum tr_portal_input {
    TR_PORTAL_ABSOLUTE, TR_PORTAL_RELATIVE, TR_PORTAL_BUTTON,
    TR_PORTAL_SCROLL, TR_PORTAL_DISCRETE, TR_PORTAL_KEYCODE, TR_PORTAL_KEYSYM,
};

enum tr_eis_device {
    TR_EIS_ABSOLUTE, TR_EIS_RELATIVE, TR_EIS_BUTTON, TR_EIS_SCROLL, TR_EIS_KEYBOARD,
    TR_EIS_DEVICE_COUNT,
};

typedef struct {
    uint32_t node_id, width, height, source_type;
    char id[64];
    atomic_uint_fast64_t input_size;
    uint32_t output_global_name;
    bool unavailable;
    bool has_logical_size;
    bool has_pos;
    int32_t pos_x, pos_y;
    char mapping_id[128];
    tr_display_t display;
} tr_portal_stream_t;

typedef struct {
    atomic_int refs;
    tr_portal_session_t *session;
    const tr_portal_stream_t *stream;
} tr_portal_route_t;

struct tr_portal_session {
    struct tr_portal_session_base base;
    atomic_int refcount;
    pthread_mutex_t mu;
    pthread_mutex_t cb_mu;
    pthread_mutex_t monitor_join_mu;
    atomic_bool open;
    bool is_virtual;
    bool uses_mutter;
    bool uses_kde;
    bool revoked;
    bool closed_notified;
    char session_handle[256];
    tr_portal_stream_t *streams;
    size_t stream_count;
    char mapping_id[128];
    bool has_stream_pos;
    int32_t stream_x;
    int32_t stream_y;
    struct ei *eis;
    struct tr_eis_absolute_device *eis_absolute_devices;
    struct ei_device *eis_devices[TR_EIS_DEVICE_COUNT];
    tr_xkb_t eis_xkb;
    uint64_t eis_keys[4];
    uint32_t eis_mod_masks[8];
    uint32_t eis_sequence;
    int pw_fd;
    uint32_t stream_node_id;
    atomic_uint_fast64_t stream_size_packed;
    tr_portal_closed_entry_t closed_cbs[TR_PORTAL_MAX_CLOSED_CBS];
    int monitor_wake_fd;
    pthread_t monitor_thread;
    bool monitor_started;
    bool monitor_joined;
    atomic_bool monitor_stop;
    tr_portal_clip_t *clip;
#ifdef TAILREMOTE_HAS_SDBUS
    sd_bus *bus;
    sd_bus_slot *closed_slot;
#endif
};

typedef struct tr_portal_output_info {
    const char *name;
    const char *xdg_name;
    bool has_logical_pos;
    int32_t logical_x;
    int32_t logical_y;
    bool has_logical_size;
    int32_t logical_w;
    int32_t logical_h;
} tr_portal_output_info_t;

void tr_portal_match_streams(const tr_portal_stream_t *streams, size_t stream_count,
                             const tr_portal_output_info_t *outputs, int count,
                             int *matches);

bool tr_portal_token_load_at(const char *path, char *out, size_t cap);
bool tr_portal_token_load_at_ex(const char *path, char *out, size_t cap, bool *clipboard_prompted_out);
bool tr_portal_token_save_at(const char *path, const char *token);
bool tr_portal_token_save_at_ex(const char *path, const char *token, bool clipboard_prompted);
void tr_portal_token_clear_at(const char *path);
bool tr_portal_virtual_token_load_ex(char *out, size_t cap, bool *clipboard_prompted_out);
bool tr_portal_virtual_token_save_ex(const char *token, bool clipboard_prompted);

void tr_portal_monitor_start(tr_portal_session_t *ps);
void tr_portal_monitor_wake(tr_portal_session_t *ps);
void tr_portal_monitor_stop(tr_portal_session_t *ps);
void tr_portal_session_notify_closed(tr_portal_session_t *ps);

#ifdef TAILREMOTE_HAS_SDBUS
void tr_portal_parse_streams(sd_bus_message *m, tr_portal_stream_t **streams, size_t *count);
extern const tr_portal_input_ops_t tr_portal_sdbus_input_ops;
#endif

void tr_portal_stream_size(tr_portal_session_t *ps, const tr_portal_stream_t *stream, uint32_t *w, uint32_t *h);

bool tr_portal_eis_open(tr_portal_session_t *ps);
void tr_portal_eis_close(tr_portal_session_t *ps);
void tr_portal_eis_dispatch(tr_portal_session_t *ps);
int tr_portal_eis_fd(tr_portal_session_t *ps);
bool tr_portal_eis_pointer_motion_abs(tr_portal_session_t *ps, const tr_portal_stream_t *stream,
                                      double x, double y);
int tr_portal_eis_input(tr_portal_session_t *ps, const tr_portal_stream_t *stream, enum tr_portal_input op,
                        double x, double y, int32_t code, uint32_t state);
