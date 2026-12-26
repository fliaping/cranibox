#include "tr_input_wayland_internal.h"
/* Linux evdev mouse button codes (<linux/input-event-codes.h>) */
enum {
    TR_BTN_LEFT   = 0x110,
    TR_BTN_RIGHT  = 0x111,
    TR_BTN_MIDDLE = 0x112,
    TR_BTN_SIDE   = 0x113,
    TR_BTN_EXTRA  = 0x114,
};

static void destroy_output_proxy(tr_input_output_t *e) {
    if (!e || !e->output) {
        return;
    }
    if (e->version >= 3u) {
        wl_output_release(e->output);
    } else {
        wl_output_destroy(e->output);
    }
    e->output = NULL;
    e->version = 0u;
}


uint32_t tr_input_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static uint32_t dom_button_to_evdev(uint32_t button_index) {
    switch (button_index) {
    case 0: return TR_BTN_LEFT;
    case 1: return TR_BTN_MIDDLE;
    case 2: return TR_BTN_RIGHT;
    case 3: return TR_BTN_SIDE;
    case 4: return TR_BTN_EXTRA;
    default: return 0;
    }
}

static void output_handle_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                                   int32_t pw, int32_t ph, int32_t subpixel,
                                   const char *make, const char *model, int32_t transform) {
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_handle_mode(void *data, struct wl_output *o, uint32_t flags,
                               int32_t w, int32_t h, int32_t refresh) {
    (void)data; (void)o; (void)flags; (void)w; (void)h; (void)refresh;
}

static void output_handle_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}

static void output_handle_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)data; (void)o; (void)factor;
}

static void output_handle_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    tr_input_output_t *entry = (tr_input_output_t *)data;
    if (!entry || !entry->in_use || !entry->owner || !name) {
        return;
    }
    snprintf(entry->name, sizeof(entry->name), "%s", name);
    entry->owner->outputs_dirty = true;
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

static void release_held_buttons_locked(struct tr_input *in) {
    if (!in || !in->vptr || in->held_buttons == 0) {
        return;
    }
    const uint32_t ts = tr_input_now_ms();
    for (uint32_t idx = 0; idx <= 4u; ++idx) {
        if (in->held_buttons & (1u << idx)) {
            const uint32_t code = dom_button_to_evdev(idx);
            if (code != 0) {
                zwlr_virtual_pointer_v1_button(
                    in->vptr, ts, code, WL_POINTER_BUTTON_STATE_RELEASED);
            }
        }
    }
    in->held_buttons = 0;
    zwlr_virtual_pointer_v1_frame(in->vptr);
}

static tr_input_output_t *find_target_output_locked(struct tr_input *in) {
    if (!in || !in->target_output_name[0]) {
        return NULL;
    }
    for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
        tr_input_output_t *e = &in->outputs[i];
        if (e->in_use && e->output && e->name[0] &&
            strcmp(e->name, in->target_output_name) == 0) {
            return e;
        }
    }
    return NULL;
}

static void rebind_virtual_pointer_locked(struct tr_input *in) {
    if (!in || !in->vptr_mgr) {
        return;
    }

    tr_input_output_t *target =
        (in->vptr_mgr_version >= 2u) ? find_target_output_locked(in) : NULL;
    const bool want_pinned = (target != NULL);
    const uint32_t want_global = target ? target->global_name : 0u;

    if (in->vptr && in->bound_to_output == want_pinned &&
        (!want_pinned || in->bound_output_global == want_global)) {
        return;
    }

    if (in->vptr) {
        release_held_buttons_locked(in);
        zwlr_virtual_pointer_v1_destroy(in->vptr);
        in->vptr = NULL;
        in->bound_to_output = false;
        in->bound_output_global = 0u;
    }

    if (want_pinned) {
        in->vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
            in->vptr_mgr, in->seat, target->output);
        if (in->vptr) {
            in->bound_to_output = true;
            in->bound_output_global = target->global_name;
        }
    } else {
        in->vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
            in->vptr_mgr, in->seat);
        in->bound_to_output = false;
        in->bound_output_global = 0u;
    }

    if (in->display) {
        wl_display_flush(in->display);
    }
}

static void sync_wayland_events_locked(struct tr_input *in, bool force_roundtrip) {
    if (!in || !in->display) {
        return;
    }

    if (force_roundtrip) {
        in->new_output_added = false;
        wl_display_roundtrip(in->display);
        if (in->new_output_added) {
            in->new_output_added = false;
            wl_display_roundtrip(in->display);
        }
        return;
    }

    if (wl_display_prepare_read(in->display) == 0) {
        struct pollfd pfd;
        pfd.fd = wl_display_get_fd(in->display);
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            if (wl_display_read_events(in->display) == 0) {
                wl_display_dispatch_pending(in->display);
            }
        } else {
            wl_display_cancel_read(in->display);
        }
    } else {
        wl_display_dispatch_pending(in->display);
    }

    if (in->new_output_added) {
        in->new_output_added = false;
        wl_display_roundtrip(in->display);
    }

    if (in->outputs_dirty || !in->vptr) {
        in->outputs_dirty = false;
        rebind_virtual_pointer_locked(in);
    }
}

static void registry_handle_global(void *data, struct wl_registry *registry,
                                   uint32_t name, const char *interface,
                                   uint32_t version) {
    struct tr_input *in = (struct tr_input *)data;

    if (strcmp(interface, wl_seat_interface.name) == 0 && !in->seat) {
        uint32_t v = version < 9u ? version : 9u;
        in->seat = (struct wl_seat *)wl_registry_bind(registry, name, &wl_seat_interface, v);
    } else if (strcmp(interface, wl_compositor_interface.name) == 0 && !in->compositor) {
        uint32_t v = version < 4u ? version : 4u;
        in->compositor = (struct wl_compositor *)wl_registry_bind(
            registry, name, &wl_compositor_interface, v);
    } else if (strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name) == 0 &&
               !in->vptr_mgr) {
        uint32_t v = version < 2u ? version : 2u;
        in->vptr_mgr = (struct zwlr_virtual_pointer_manager_v1 *)wl_registry_bind(
            registry, name, &zwlr_virtual_pointer_manager_v1_interface, v);
        in->vptr_mgr_version = v;
    } else if (strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name) == 0 &&
               !in->vkbd_mgr) {
        in->vkbd_mgr = (struct zwp_virtual_keyboard_manager_v1 *)wl_registry_bind(
            registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1u);
    } else if (strcmp(interface, zwp_idle_inhibit_manager_v1_interface.name) == 0 &&
               !in->idle_mgr) {
        in->idle_mgr = (struct zwp_idle_inhibit_manager_v1 *)wl_registry_bind(
            registry, name, &zwp_idle_inhibit_manager_v1_interface, 1u);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
            if (!in->outputs[i].in_use) {
                uint32_t v = version < 4u ? version : 4u;
                tr_input_output_t *e = &in->outputs[i];
                memset(e, 0, sizeof(*e));
                e->in_use = true;
                e->owner = in;
                e->global_name = name;
                e->version = v;
                e->output = (struct wl_output *)wl_registry_bind(
                    registry, name, &wl_output_interface, v);
                if (e->output) {
                    wl_output_add_listener(e->output, &k_output_listener, e);
                    in->new_output_added = true;
                    in->outputs_dirty = true;
                } else {
                    e->in_use = false;
                }
                break;
            }
        }
    }
}

static void registry_handle_global_remove(void *data, struct wl_registry *registry,
                                          uint32_t name) {
    (void)registry;
    struct tr_input *in = (struct tr_input *)data;
    if (!in) {
        return;
    }
    for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
        tr_input_output_t *e = &in->outputs[i];
        if (e->in_use && e->global_name == name) {
            if (in->bound_to_output && in->bound_output_global == name && in->vptr) {
                release_held_buttons_locked(in);
                zwlr_virtual_pointer_v1_destroy(in->vptr);
                in->vptr = NULL;
                in->bound_to_output = false;
                in->bound_output_global = 0u;
            }
            destroy_output_proxy(e);
            e->in_use = false;
            e->global_name = 0u;
            e->name[0] = '\0';
            in->outputs_dirty = true;
            break;
        }
    }
}

static const struct wl_registry_listener k_registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

tr_input_t *tr_input_create_for_display(const char *display_id) {
    struct tr_input *in = (struct tr_input *)calloc(1, sizeof(*in));
    if (!in) {
        return NULL;
    }

    if (display_id && display_id[0]) {
        snprintf(in->target_output_name, sizeof(in->target_output_name), "%s", display_id);
    }

    if (pthread_mutex_init(&in->lock, NULL) != 0) {
        free(in);
        return NULL;
    }

    in->display = wl_display_connect(NULL);
    if (!in->display) {
        pthread_mutex_destroy(&in->lock);
        free(in);
        return NULL;
    }

    in->registry = wl_display_get_registry(in->display);
    if (!in->registry) {
        wl_display_disconnect(in->display);
        pthread_mutex_destroy(&in->lock);
        free(in);
        return NULL;
    }

    wl_registry_add_listener(in->registry, &k_registry_listener, in);
    sync_wayland_events_locked(in, true);
    in->outputs_dirty = false;

    rebind_virtual_pointer_locked(in);

    if (in->vkbd_mgr && in->seat) {
        in->vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(
            in->vkbd_mgr, in->seat);
        if (in->vkbd) {
            if (tr_input_upload_xkb_keymap(in->vkbd) != 0) {
                zwp_virtual_keyboard_v1_destroy(in->vkbd);
                in->vkbd = NULL;
            }
        }
    }

    wl_display_roundtrip(in->display);
    return in;
}

tr_input_t *tr_input_create(void) {
    return tr_input_create_for_display(NULL);
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (display_id && display_id[0]) {
        snprintf(in->target_output_name, sizeof(in->target_output_name), "%s", display_id);
    } else {
        in->target_output_name[0] = '\0';
    }
    if (in->display) {
        sync_wayland_events_locked(in, true);
        in->outputs_dirty = false;
        rebind_virtual_pointer_locked(in);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) {
        return;
    }

    tr_input_release_all(in);

    pthread_mutex_lock(&in->lock);
    if (in->idle_inhibitor) {
        zwp_idle_inhibitor_v1_destroy(in->idle_inhibitor);
        in->idle_inhibitor = NULL;
    }
    if (in->idle_surface) {
        wl_surface_destroy(in->idle_surface);
        in->idle_surface = NULL;
    }
    if (in->vptr) {
        zwlr_virtual_pointer_v1_destroy(in->vptr);
        in->vptr = NULL;
    }
    in->bound_to_output = false;
    in->bound_output_global = 0u;
    for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
        if (in->outputs[i].in_use) {
            destroy_output_proxy(&in->outputs[i]);
            in->outputs[i].in_use = false;
        }
    }
    if (in->vkbd) {
        zwp_virtual_keyboard_v1_destroy(in->vkbd);
        in->vkbd = NULL;
    }
    if (in->vptr_mgr) {
        zwlr_virtual_pointer_manager_v1_destroy(in->vptr_mgr);
        in->vptr_mgr = NULL;
    }
    if (in->vkbd_mgr) {
        zwp_virtual_keyboard_manager_v1_destroy(in->vkbd_mgr);
        in->vkbd_mgr = NULL;
    }
    if (in->idle_mgr) {
        zwp_idle_inhibit_manager_v1_destroy(in->idle_mgr);
        in->idle_mgr = NULL;
    }
    if (in->compositor) {
        wl_compositor_destroy(in->compositor);
        in->compositor = NULL;
    }
    if (in->seat) {
        wl_seat_destroy(in->seat);
        in->seat = NULL;
    }
    if (in->registry) {
        wl_registry_destroy(in->registry);
        in->registry = NULL;
    }
    if (in->display) {
        wl_display_flush(in->display);
        wl_display_disconnect(in->display);
        in->display = NULL;
    }
    pthread_mutex_unlock(&in->lock);

    pthread_mutex_destroy(&in->lock);
    free(in);
}

void tr_input_mouse_move(tr_input_t *in, double norm_x, double norm_y) {
    if (!in) {
        return;
    }

    if (!isfinite(norm_x)) norm_x = 0.0;
    if (!isfinite(norm_y)) norm_y = 0.0;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    const uint32_t x = (uint32_t)(norm_x * 65535.0 + 0.5);
    const uint32_t y = (uint32_t)(norm_y * 65535.0 + 0.5);

    pthread_mutex_lock(&in->lock);
    sync_wayland_events_locked(in, false);
    if (in->vptr && in->display) {
        zwlr_virtual_pointer_v1_motion_absolute(in->vptr, tr_input_now_ms(), x, y, 65535u, 65535u);
        zwlr_virtual_pointer_v1_frame(in->vptr);
        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    if (!in || button_index > 4u) {
        return;
    }

    const uint32_t code = dom_button_to_evdev(button_index);
    if (code == 0) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    sync_wayland_events_locked(in, false);
    if (in->vptr && in->display) {
        const uint32_t bit = 1u << button_index;
        if (down) {
            in->held_buttons |= bit;
        } else {
            in->held_buttons &= ~bit;
        }
        zwlr_virtual_pointer_v1_button(
            in->vptr,
            tr_input_now_ms(),
            code,
            down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(in->vptr);
        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in) {
        return;
    }

    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) {
        return;
    }

    if (dx < -10000.0) dx = -10000.0;
    if (dx >  10000.0) dx =  10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy >  10000.0) dy =  10000.0;

    pthread_mutex_lock(&in->lock);
    sync_wayland_events_locked(in, false);
    if (in->vptr && in->display) {
        const uint32_t ts = tr_input_now_ms();
        zwlr_virtual_pointer_v1_axis_source(in->vptr, WL_POINTER_AXIS_SOURCE_CONTINUOUS);
        if (dy != 0.0) {
            zwlr_virtual_pointer_v1_axis(in->vptr, ts,
                                         WL_POINTER_AXIS_VERTICAL_SCROLL,
                                         wl_fixed_from_double(dy));
        }
        if (dx != 0.0) {
            zwlr_virtual_pointer_v1_axis(in->vptr, ts,
                                         WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                         wl_fixed_from_double(dx));
        }
        zwlr_virtual_pointer_v1_frame(in->vptr);
        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_release_all(tr_input_t *in) {
    if (!in) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (in->display) {
        const uint32_t ts = tr_input_now_ms();
        bool need_flush = false;

        if (in->vptr && in->held_buttons != 0) {
            for (uint32_t idx = 0; idx <= 4u; ++idx) {
                if (in->held_buttons & (1u << idx)) {
                    const uint32_t code = dom_button_to_evdev(idx);
                    if (code != 0) {
                        zwlr_virtual_pointer_v1_button(
                            in->vptr, ts, code, WL_POINTER_BUTTON_STATE_RELEASED);
                    }
                }
            }
            in->held_buttons = 0;
            zwlr_virtual_pointer_v1_frame(in->vptr);
            need_flush = true;
        }

        if (in->vkbd) {
            for (uint32_t keycode = 0; keycode < 256u; ++keycode) {
                if (tr_input_key_bitset_get(in->pressed_keys, keycode)) {
                    zwp_virtual_keyboard_v1_key(
                        in->vkbd, ts, keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
                    tr_input_key_bitset_set(in->pressed_keys, keycode, false);
                    need_flush = true;
                }
            }
            if (in->mods_depressed != 0 || in->mods_locked != 0) {
                in->mods_depressed = 0;
                in->mods_locked = 0;
                zwp_virtual_keyboard_v1_modifiers(in->vkbd, 0u, 0u, 0u, 0u);
                need_flush = true;
            }
        }

        if (need_flush) {
            wl_display_flush(in->display);
        }
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    if (!in) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (in->display && in->idle_mgr && in->compositor) {
        if (active) {
            if (!in->idle_inhibitor) {
                if (!in->idle_surface) {
                    in->idle_surface = wl_compositor_create_surface(in->compositor);
                }
                if (in->idle_surface) {
                    in->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
                        in->idle_mgr, in->idle_surface);
                    wl_display_flush(in->display);
                }
            }
        } else {
            if (in->idle_inhibitor) {
                zwp_idle_inhibitor_v1_destroy(in->idle_inhibitor);
                in->idle_inhibitor = NULL;
                wl_display_flush(in->display);
            }
        }
    }
    pthread_mutex_unlock(&in->lock);
}
