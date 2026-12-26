#include "tr_portal_internal.h"

#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_LIBEI
#include <libei.h>

static const enum ei_device_capability capabilities[TR_EIS_DEVICE_COUNT] = {
    EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_BUTTON,
    EI_DEVICE_CAP_SCROLL, EI_DEVICE_CAP_KEYBOARD,
};
static const uint32_t modifier_keys[] = {42, 54, 29, 97, 56, 100, 125, 126};

struct tr_eis_absolute_device {
    struct ei_device *device;
    struct tr_eis_absolute_device *next;
};

bool tr_portal_eis_open(tr_portal_session_t *ps) {
    ps->eis = ei_new_sender(NULL);
    if (!ps->eis) return false;
    ei_configure_name(ps->eis, "TailRemote");
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(ps->bus, TR_PORTAL_DEST, TR_PORTAL_PATH,
                               TR_PORTAL_IFACE_RD, "ConnectToEIS", &err, &reply,
                               "oa{sv}", ps->session_handle, 0);
    sd_bus_error_free(&err);
    int fd = -1;
    if (r >= 0 && sd_bus_message_read(reply, "h", &fd) > 0)
        fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    sd_bus_message_unref(reply);
    if (fd >= 0) {
        if (ei_setup_backend_fd(ps->eis, fd) == 0) return true;
        close(fd);
    }
    ps->eis = ei_unref(ps->eis);
    return false;
}

static struct ei_region *mapped_region(const tr_portal_session_t *ps,
                                        const tr_portal_stream_t *stream, struct ei_device *device) {
    for (size_t i = 0;; ++i) {
        struct ei_region *region = ei_device_get_region(device, i);
        if (!region) return NULL;
        const char *id = ei_region_get_mapping_id(region);
        if (id && id[0]) {
            if (stream->mapping_id[0] && strcmp(id, stream->mapping_id) == 0) return region;
        } else if (ps->uses_kde && !ps->is_virtual && stream->has_pos &&
                   (int32_t)ei_region_get_x(region) == stream->pos_x &&
                   (int32_t)ei_region_get_y(region) == stream->pos_y) {
            return region;
        } else if (!stream->mapping_id[0] && ps->stream_count == 1 && i == 0 &&
                   !ei_device_get_region(device, 1)) {
            return region;
        }
    }
}

static void load_keymap(tr_portal_session_t *ps, struct ei_device *device) {
    tr_xkb_destroy(&ps->eis_xkb);
    tr_xkb_init(&ps->eis_xkb);
    memset(ps->eis_keys, 0, sizeof(ps->eis_keys));
    memset(ps->eis_mod_masks, 0, sizeof(ps->eis_mod_masks));
    struct ei_keymap *km = ei_device_keyboard_get_keymap(device);
    if (!km || ei_keymap_get_type(km) != EI_KEYMAP_TYPE_XKB) return;
    size_t size = ei_keymap_get_size(km);
    if (!size || size > TR_XKB_MAX_KEYMAP_BYTES) return;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, ei_keymap_get_fd(km), 0);
    if (data == MAP_FAILED) return;
    int r = tr_xkb_load_keymap(&ps->eis_xkb, data, size, NULL);
    munmap(data, size);
    if (r < 0) return;
    tr_xkb_t *xkb = &ps->eis_xkb;
    for (size_t i = 0; i < sizeof(modifier_keys) / sizeof(modifier_keys[0]); ++i) {
        tr_xkb_update_key(xkb, modifier_keys[i], true);
        ps->eis_mod_masks[i] = xkb->api.state_serialize_mods(xkb->state, TR_XKB_STATE_MODS_DEPRESSED);
        tr_xkb_update_key(xkb, modifier_keys[i], false);
    }
}

static void drop_device(tr_portal_session_t *ps, struct ei_device *device) {
    struct tr_eis_absolute_device **entry = &ps->eis_absolute_devices;
    while (*entry) {
        struct tr_eis_absolute_device *current = *entry;
        if (current->device == device) {
            *entry = current->next;
            ei_device_unref(current->device);
            free(current);
            break;
        }
        entry = &current->next;
    }
    for (size_t i = 0; i < TR_EIS_DEVICE_COUNT; ++i) {
        if (ps->eis_devices[i] == device) {
            ps->eis_devices[i] = ei_device_unref(ps->eis_devices[i]);
            if (i == TR_EIS_KEYBOARD) memset(ps->eis_keys, 0, sizeof(ps->eis_keys));
        }
    }
}

void tr_portal_eis_dispatch(tr_portal_session_t *ps) {
    if (!ps->eis) return;
    ei_dispatch(ps->eis);
    struct ei_event *event;
    while ((event = ei_get_event(ps->eis))) {
        struct ei_device *device = ei_event_get_device(event);
        switch (ei_event_get_type(event)) {
        case EI_EVENT_SEAT_ADDED:
            ei_seat_bind_capabilities(ei_event_get_seat(event), EI_DEVICE_CAP_POINTER,
                                      EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON,
                                      EI_DEVICE_CAP_SCROLL, EI_DEVICE_CAP_KEYBOARD, NULL);
            break;
        case EI_EVENT_DEVICE_RESUMED: {
            bool retained = false;
            if (ei_device_has_capability(device, EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
                struct tr_eis_absolute_device *entry = malloc(sizeof(*entry));
                if (entry) {
                    *entry = (struct tr_eis_absolute_device){ei_device_ref(device),
                                                            ps->eis_absolute_devices};
                    ps->eis_absolute_devices = entry;
                    retained = true;
                }
            }
            for (size_t i = 0; i < TR_EIS_DEVICE_COUNT; ++i) {
                if (!ei_device_has_capability(device, capabilities[i])) continue;
                if (ps->eis_devices[i]) continue;
                ps->eis_devices[i] = ei_device_ref(device);
                retained = true;
                if (i == TR_EIS_KEYBOARD) load_keymap(ps, device);
            }
            if (retained) ei_device_start_emulating(device, ++ps->eis_sequence);
            break;
        }
        case EI_EVENT_DEVICE_PAUSED:
        case EI_EVENT_DEVICE_REMOVED:
            drop_device(ps, device);
            break;
        case EI_EVENT_KEYBOARD_MODIFIERS:
            if (device == ps->eis_devices[TR_EIS_KEYBOARD] && ps->eis_xkb.state) {
                tr_xkb_t *xkb = &ps->eis_xkb;
                xkb->active_group = ei_event_keyboard_get_xkb_group(event);
                xkb->api.state_update_mask(xkb->state,
                    ei_event_keyboard_get_xkb_mods_depressed(event),
                    ei_event_keyboard_get_xkb_mods_latched(event),
                    ei_event_keyboard_get_xkb_mods_locked(event), 0, 0, xkb->active_group);
            }
            break;
        case EI_EVENT_DISCONNECT:
            while (ps->eis_absolute_devices)
                drop_device(ps, ps->eis_absolute_devices->device);
            for (size_t i = 0; i < TR_EIS_DEVICE_COUNT; ++i) {
                if (ps->eis_devices[i]) drop_device(ps, ps->eis_devices[i]);
            }
            break;
        default: break;
        }
        ei_event_unref(event);
    }
}

int tr_portal_eis_fd(tr_portal_session_t *ps) {
    return ps->eis ? ei_get_fd(ps->eis) : -1;
}

bool tr_portal_eis_pointer_motion_abs(tr_portal_session_t *ps, const tr_portal_stream_t *stream,
                                      double x, double y) {
    tr_portal_eis_dispatch(ps);
    uint32_t w, h;
    tr_portal_stream_size(ps, stream, &w, &h);
    if (!w || !h) return false;
    for (struct tr_eis_absolute_device *entry = ps->eis_absolute_devices; entry; entry = entry->next) {
        struct ei_region *region = mapped_region(ps, stream, entry->device);
        if (!region) continue;
        int32_t ox = (int32_t)ei_region_get_x(region), oy = (int32_t)ei_region_get_y(region);
        double rw = ei_region_get_width(region), rh = ei_region_get_height(region);
        double rx = (double)ox + fmax(0, fmin(x / w * rw, rw - 1));
        double ry = (double)oy + fmax(0, fmin(y / h * rh, rh - 1));
        ei_device_pointer_motion_absolute(entry->device, rx, ry);
        ei_device_frame(entry->device, ei_now(ps->eis));
        return true;
    }
    return false;
}

static void send_key(tr_portal_session_t *ps, struct ei_device *device,
                     uint32_t key, bool down) {
    ei_device_keyboard_key(device, key, down);
    ei_device_frame(device, ei_now(ps->eis));
}

static bool resolve_caps_mods(const tr_xkb_t *xkb, uint32_t evdev, uint32_t cp,
                              uint32_t locked, uint32_t *mods_out) {
    if (!xkb->api.state_key_get_utf32) return false;
    struct xkb_state *tmp = xkb->api.state_new(xkb->keymap);
    if (!tmp) return false;
    uint32_t cands[2] = { *mods_out, *mods_out ^ xkb->shift_mask };
    size_t n = xkb->shift_mask ? 2u : 1u;
    bool ok = false;
    for (size_t i = 0; i < n; ++i) {
        xkb->api.state_update_mask(tmp, cands[i], 0, locked, 0, 0, xkb->active_group);
        if (xkb->api.state_key_get_utf32(tmp, evdev + 8u) == cp) {
            *mods_out = cands[i];
            ok = true;
            break;
        }
    }
    xkb->api.state_unref(tmp);
    return ok;
}

static int send_keysym(tr_portal_session_t *ps, struct ei_device *device, uint32_t sym) {
    tr_xkb_t *xkb = &ps->eis_xkb;
    tr_xkb_char_key_t mapped = {0};
    bool is_control = (sym == 0xff08u || sym == 0xff1bu);
    uint32_t cp = 0;
    if (sym == 0xff08u) {
        mapped.evdev_keycode = 14u;
    } else if (sym == 0xff1bu) {
        mapped.evdev_keycode = 1u;
    } else {
        if (!xkb->keymap || !xkb->api.has_reverse_lookup) return -1;
        cp = xkb->api.keysym_to_utf32(sym);
        if (!cp || !tr_xkb_lookup_char(xkb, cp, &mapped) || mapped.group != xkb->active_group)
            return -1;
    }
    uint32_t mods = mapped.mods_mask;
    if (!is_control && cp != '\n' && cp != '\r' && cp != '\t' && xkb->state) {
        uint32_t locked = xkb->api.state_serialize_mods(xkb->state, TR_XKB_STATE_MODS_LOCKED);
        if ((locked & xkb->lock_mask) != 0u &&
            !resolve_caps_mods(xkb, mapped.evdev_keycode, cp, locked, &mods)) {
            return -1;
        }
    }
    bool held[8], wanted[8];
    for (size_t i = 0; i < 8; ++i) {
        uint32_t key = modifier_keys[i], mask = ps->eis_mod_masks[i];
        held[i] = (ps->eis_keys[key / 64] & (1ULL << (key % 64))) != 0;
        wanted[i] = mask && (mods & mask) == mask;
        if (wanted[i]) mods &= ~mask;
    }
    if (mods) return -1;
    bool key_held = mapped.evdev_keycode < 256 &&
                    (ps->eis_keys[mapped.evdev_keycode / 64] & (1ULL << (mapped.evdev_keycode % 64))) != 0;
    if (key_held) send_key(ps, device, mapped.evdev_keycode, false);
    for (size_t i = 0; i < 8; ++i)
        if (held[i] != wanted[i]) send_key(ps, device, modifier_keys[i], wanted[i]);
    send_key(ps, device, mapped.evdev_keycode, true);
    send_key(ps, device, mapped.evdev_keycode, false);
    for (size_t i = 8; i-- > 0;)
        if (held[i] != wanted[i]) send_key(ps, device, modifier_keys[i], held[i]);
    if (key_held) send_key(ps, device, mapped.evdev_keycode, true);
    return 0;
}

int tr_portal_eis_input(tr_portal_session_t *ps, const tr_portal_stream_t *stream, enum tr_portal_input op,
                        double x, double y, int32_t code, uint32_t state) {
    tr_portal_eis_dispatch(ps);
    enum tr_eis_device slot = op == TR_PORTAL_ABSOLUTE ? TR_EIS_ABSOLUTE :
        op == TR_PORTAL_RELATIVE ? TR_EIS_RELATIVE : op == TR_PORTAL_BUTTON ? TR_EIS_BUTTON :
        op == TR_PORTAL_SCROLL || op == TR_PORTAL_DISCRETE ? TR_EIS_SCROLL : TR_EIS_KEYBOARD;
    struct ei_device *device = ps->eis_devices[slot];
    for (struct tr_eis_absolute_device *entry = ps->eis_absolute_devices;
         slot != TR_EIS_KEYBOARD && entry; entry = entry->next) {
        if (ei_device_has_capability(entry->device, capabilities[slot]) &&
            mapped_region(ps, stream, entry->device)) {
            device = entry->device;
            break;
        }
    }
    if (!device) return -1;
    switch (op) {
    case TR_PORTAL_ABSOLUTE:
        return tr_portal_eis_pointer_motion_abs(ps, stream, x, y) ? 0 : -1;
    case TR_PORTAL_RELATIVE: ei_device_pointer_motion(device, x, y); break;
    case TR_PORTAL_BUTTON: ei_device_button_button(device, (uint32_t)code, state != 0); break;
    case TR_PORTAL_SCROLL: ei_device_scroll_delta(device, x, y); break;
    case TR_PORTAL_DISCRETE:
        if (state > 1 || code > INT32_MAX / 120 || code < INT32_MIN / 120) return -1;
        ei_device_scroll_discrete(device, state == 1 ? code * 120 : 0, state == 0 ? code * 120 : 0);
        break;
    case TR_PORTAL_KEYCODE: {
        if (code < 0 || code >= 256) return -1;
        uint64_t bit = 1ULL << (code % 64);
        bool down = state != 0;
        bool held = (ps->eis_keys[code / 64] & bit) != 0;
        if (held == down) return 0;
        ei_device_keyboard_key(device, (uint32_t)code, down);
        tr_xkb_update_key(&ps->eis_xkb, (uint32_t)code, down);
        if (down) ps->eis_keys[code / 64] |= bit;
        else ps->eis_keys[code / 64] &= ~bit;
        break;
    }
    case TR_PORTAL_KEYSYM:
        return state ? send_keysym(ps, device, (uint32_t)code) : 0;
    }
    ei_device_frame(device, ei_now(ps->eis));
    return 0;
}

void tr_portal_eis_close(tr_portal_session_t *ps) {
    while (ps->eis_absolute_devices)
        drop_device(ps, ps->eis_absolute_devices->device);
    for (size_t i = 0; i < TR_EIS_DEVICE_COUNT; ++i) {
        if (ps->eis_devices[i]) drop_device(ps, ps->eis_devices[i]);
    }
    if (ps->eis) ps->eis = ei_unref(ps->eis);
    memset(ps->eis_keys, 0, sizeof(ps->eis_keys));
    tr_xkb_destroy(&ps->eis_xkb);
}
#else
bool tr_portal_eis_open(tr_portal_session_t *ps) { (void)ps; return false; }
void tr_portal_eis_close(tr_portal_session_t *ps) { (void)ps; }
void tr_portal_eis_dispatch(tr_portal_session_t *ps) { (void)ps; }
int tr_portal_eis_fd(tr_portal_session_t *ps) { (void)ps; return -1; }
bool tr_portal_eis_pointer_motion_abs(tr_portal_session_t *ps, const tr_portal_stream_t *stream,
                                      double x, double y) {
    (void)ps; (void)stream; (void)x; (void)y; return false;
}
int tr_portal_eis_input(tr_portal_session_t *ps, const tr_portal_stream_t *stream, enum tr_portal_input op,
                        double x, double y, int32_t code, uint32_t state) {
    (void)ps; (void)stream; (void)op; (void)x; (void)y; (void)code; (void)state; return -1;
}
#endif
