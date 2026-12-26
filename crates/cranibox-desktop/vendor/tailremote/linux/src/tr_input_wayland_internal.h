#pragma once

#include "tr_input.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

enum {
    TR_XKB_MOD_SHIFT = 1u << 0,
    TR_XKB_MOD_LOCK  = 1u << 1,
    TR_XKB_MOD_CTRL  = 1u << 2,
    TR_XKB_MOD_MOD1  = 1u << 3, /* Alt */
    TR_XKB_MOD_MOD2  = 1u << 4, /* NumLock */
    TR_XKB_MOD_MOD4  = 1u << 6, /* Super / Meta */
};

/* Linux evdev keycodes for modifier tracking */
enum {
    TR_KEY_LEFTCTRL   = 29,
    TR_KEY_LEFTSHIFT  = 42,
    TR_KEY_RIGHTSHIFT = 54,
    TR_KEY_LEFTALT    = 56,
    TR_KEY_CAPSLOCK   = 58,
    TR_KEY_NUMLOCK    = 69,
    TR_KEY_RIGHTCTRL  = 97,
    TR_KEY_RIGHTALT   = 100,
    TR_KEY_LEFTMETA   = 125,
    TR_KEY_RIGHTMETA  = 126,
};

#define TR_INPUT_MAX_OUTPUTS 16

typedef struct tr_input_output {
    bool in_use;
    struct tr_input *owner;
    uint32_t global_name;
    uint32_t version;
    struct wl_output *output;
    char name[64];
} tr_input_output_t;

struct tr_input {
    pthread_mutex_t lock;

    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_seat *seat;
    struct wl_compositor *compositor;

    struct zwlr_virtual_pointer_manager_v1 *vptr_mgr;
    uint32_t vptr_mgr_version;
    struct zwlr_virtual_pointer_v1 *vptr;

    tr_input_output_t outputs[TR_INPUT_MAX_OUTPUTS];
    char target_output_name[64];
    bool bound_to_output;
    uint32_t bound_output_global;
    bool outputs_dirty;
    bool new_output_added;

    struct zwp_virtual_keyboard_manager_v1 *vkbd_mgr;
    struct zwp_virtual_keyboard_v1 *vkbd;

    struct zwp_idle_inhibit_manager_v1 *idle_mgr;
    struct wl_surface *idle_surface;
    struct zwp_idle_inhibitor_v1 *idle_inhibitor;

    uint32_t held_buttons;      /* bitmask by DOM button_index (0..4) */
    uint64_t pressed_keys[4];   /* bitset for Linux evdev keycodes 0..255 */
    uint32_t mods_depressed;
    uint32_t mods_locked;
};

uint32_t tr_input_now_ms(void);
bool tr_input_key_bitset_get(const uint64_t bits[4], uint32_t keycode);
void tr_input_key_bitset_set(uint64_t bits[4], uint32_t keycode, bool down);
int tr_input_upload_xkb_keymap(struct zwp_virtual_keyboard_v1 *vkbd);
