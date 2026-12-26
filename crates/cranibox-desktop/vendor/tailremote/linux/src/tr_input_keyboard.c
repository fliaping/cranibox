#include "tr_input_keymap.h"
#include "tr_input_wayland_internal.h"

bool tr_input_key_bitset_get(const uint64_t bits[4], uint32_t keycode) {
    if (keycode >= 256) {
        return false;
    }
    return (bits[keycode >> 6] & (1ULL << (keycode & 63u))) != 0;
}

void tr_input_key_bitset_set(uint64_t bits[4], uint32_t keycode, bool down) {
    if (keycode >= 256) {
        return;
    }
    uint64_t mask = 1ULL << (keycode & 63u);
    if (down) {
        bits[keycode >> 6] |= mask;
    } else {
        bits[keycode >> 6] &= ~mask;
    }
}

static uint32_t dom_code_to_evdev(const char *code) {
    if (!code || !code[0]) {
        return 0;
    }

    /* Fast path: KeyA..KeyZ */
    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        static const uint16_t k_letters[26] = {
            30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
            49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
        };
        return k_letters[code[3] - 'A'];
    }

    /* Fast path: Digit0..Digit9 */
    if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        return code[5] == '0' ? 11u : (uint32_t)(2 + (code[5] - '1'));
    }

    /* Fast path: Numpad0..Numpad9 */
    if (strncmp(code, "Numpad", 6) == 0 && code[6] >= '0' && code[6] <= '9' && code[7] == '\0') {
        static const uint16_t k_numpad[10] = {
            82, 79, 80, 81, 75, 76, 77, 71, 72, 73,
        };
        return k_numpad[code[6] - '0'];
    }

    /* Fast path: F1..F24 */
    if (code[0] == 'F' && code[1] >= '1' && code[1] <= '9') {
        int n = 0;
        if (code[2] == '\0') {
            n = code[1] - '0';
        } else if (code[2] >= '0' && code[2] <= '9' && code[3] == '\0') {
            n = (code[1] - '0') * 10 + (code[2] - '0');
        }
        if (n >= 1 && n <= 24) {
            static const uint16_t k_fkeys[24] = {
                59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
                183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194,
            };
            return k_fkeys[n - 1];
        }
    }

    static const struct {
        const char *name;
        uint16_t keycode;
    } k_table[] = {
        {"Escape",            1},
        {"Minus",             12},
        {"Equal",             13},
        {"Backspace",         14},
        {"Tab",               15},
        {"BracketLeft",       26},
        {"BracketRight",      27},
        {"Enter",             28},
        {"ControlLeft",       29},
        {"Semicolon",         39},
        {"Quote",             40},
        {"Backquote",         41},
        {"ShiftLeft",         42},
        {"Backslash",         43},
        {"IntlHash",          43},
        {"Comma",             51},
        {"Period",            52},
        {"Slash",             53},
        {"ShiftRight",        54},
        {"NumpadMultiply",    55},
        {"AltLeft",           56},
        {"Space",             57},
        {"CapsLock",          58},
        {"NumLock",           69},
        {"ScrollLock",        70},
        {"NumpadSubtract",    74},
        {"NumpadAdd",         78},
        {"NumpadDecimal",     83},
        {"IntlBackslash",     86},
        {"IntlRo",            89},
        {"NumpadEnter",       96},
        {"ControlRight",      97},
        {"NumpadDivide",      98},
        {"PrintScreen",       99},
        {"AltRight",          100},
        {"Home",              102},
        {"ArrowUp",           103},
        {"PageUp",            104},
        {"ArrowLeft",         105},
        {"ArrowRight",        106},
        {"End",               107},
        {"ArrowDown",         108},
        {"PageDown",          109},
        {"Insert",            110},
        {"Delete",            111},
        {"AudioVolumeMute",   113},
        {"AudioVolumeDown",   114},
        {"AudioVolumeUp",     115},
        {"NumpadEqual",       117},
        {"Pause",             119},
        {"NumpadComma",       121},
        {"IntlYen",           124},
        {"MetaLeft",          125},
        {"MetaRight",         126},
        {"ContextMenu",       127},
        {"MediaTrackNext",    163},
        {"MediaPlayPause",    164},
        {"MediaTrackPrevious",165},
        {"MediaStop",         166},
    };

    for (size_t i = 0; i < sizeof(k_table) / sizeof(k_table[0]); ++i) {
        if (strcmp(code, k_table[i].name) == 0) {
            return k_table[i].keycode;
        }
    }
    return 0;
}

static bool is_modifier_keycode(uint32_t keycode) {
    return keycode == TR_KEY_LEFTSHIFT || keycode == TR_KEY_RIGHTSHIFT ||
           keycode == TR_KEY_LEFTCTRL  || keycode == TR_KEY_RIGHTCTRL  ||
           keycode == TR_KEY_LEFTALT   || keycode == TR_KEY_RIGHTALT   ||
           keycode == TR_KEY_LEFTMETA  || keycode == TR_KEY_RIGHTMETA;
}

static uint32_t compute_mods_depressed(const struct tr_input *in, uint8_t hint_mods,
                                       uint32_t event_keycode, bool down) {
    uint32_t m = 0;
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTSHIFT) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTSHIFT)) {
        m |= TR_XKB_MOD_SHIFT;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTCTRL) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTCTRL)) {
        m |= TR_XKB_MOD_CTRL;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTALT) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTALT)) {
        m |= TR_XKB_MOD_MOD1;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTMETA) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTMETA)) {
        m |= TR_XKB_MOD_MOD4;
    }

    /* Merge browser modifier hints for non-modifier key events */
    if (!is_modifier_keycode(event_keycode) || down) {
        if (hint_mods & TR_MOD_SHIFT) m |= TR_XKB_MOD_SHIFT;
        if (hint_mods & TR_MOD_CTRL)  m |= TR_XKB_MOD_CTRL;
        if (hint_mods & TR_MOD_ALT)   m |= TR_XKB_MOD_MOD1;
        if (hint_mods & TR_MOD_META)  m |= TR_XKB_MOD_MOD4;
    }
    return m;
}

int tr_input_upload_xkb_keymap(struct zwp_virtual_keyboard_v1 *vkbd) {
    const size_t size = sizeof(k_us_evdev_keymap); /* includes trailing NUL */
    int fd = memfd_create("tailremote-xkb-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    const char *p = k_us_evdev_keymap;
    size_t remaining = size;
    while (remaining > 0) {
        ssize_t n = write(fd, p, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        p += (size_t)n;
        remaining -= (size_t)n;
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }

    zwp_virtual_keyboard_v1_keymap(vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                   fd, (uint32_t)size);
    close(fd);
    return 0;
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in || !dom_code) {
        return;
    }

    const uint32_t keycode = dom_code_to_evdev(dom_code);
    if (keycode == 0) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (in->vkbd && in->display) {
        const uint32_t ts = tr_input_now_ms();
        tr_input_key_bitset_set(in->pressed_keys, keycode, down);

        if (down && keycode == TR_KEY_CAPSLOCK) {
            in->mods_locked ^= TR_XKB_MOD_LOCK;
        } else if (down && keycode == TR_KEY_NUMLOCK) {
            in->mods_locked ^= TR_XKB_MOD_MOD2;
        }

        const uint32_t new_depressed = compute_mods_depressed(in, mods, keycode, down);
        const bool is_mod = is_modifier_keycode(keycode);

        if (!is_mod && new_depressed != in->mods_depressed) {
            in->mods_depressed = new_depressed;
            zwp_virtual_keyboard_v1_modifiers(in->vkbd, in->mods_depressed, 0u,
                                              in->mods_locked, 0u);
        }

        zwp_virtual_keyboard_v1_key(
            in->vkbd,
            ts,
            keycode,
            down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);

        if (is_mod || keycode == TR_KEY_CAPSLOCK || keycode == TR_KEY_NUMLOCK) {
            in->mods_depressed = new_depressed;
            zwp_virtual_keyboard_v1_modifiers(in->vkbd, in->mods_depressed, 0u,
                                              in->mods_locked, 0u);
        }

        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

