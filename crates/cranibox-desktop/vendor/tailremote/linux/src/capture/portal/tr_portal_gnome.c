#include "capture/tr_portal_internal.h"

#ifdef TAILREMOTE_HAS_SDBUS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LOGIN "org.freedesktop.login1"
#define SAVER "org.gnome.ScreenSaver"
#define SAVER_PATH "/org/gnome/ScreenSaver"
#define WAKE_TIMEOUT_US 1000000ULL

static bool unlocked(sd_bus *system, const char *path) {
    int locked = 1;
    return sd_bus_get_property_trivial(system, LOGIN, path, LOGIN ".Session",
        "LockedHint", NULL, 'b', &locked) >= 0 && !locked;
}

static bool shield_active(sd_bus *bus) {
    sd_bus_message *call = NULL, *reply = NULL;
    int active = 0;
    int r = sd_bus_message_new_method_call(bus, &call, SAVER, SAVER_PATH, SAVER, "GetActive");
    if (r >= 0) r = sd_bus_call(bus, call, WAKE_TIMEOUT_US, NULL, &reply);
    if (r >= 0) r = sd_bus_message_read(reply, "b", &active);
    sd_bus_message_unref(reply);
    sd_bus_message_unref(call);
    return r > 0 && active;
}

bool tr_portal_wake_gnome(sd_bus *bus, const atomic_bool *cancel) {
    if (!tr_portal_name_has_owner(bus, TR_MUTTER_REMOTE_DESKTOP, WAKE_TIMEOUT_US)) return false;
    sd_bus *system = NULL;
    sd_bus_message *display = NULL, *call = NULL;
    char user[64];
    snprintf(user, sizeof(user), "/org/freedesktop/login1/user/_%u", (unsigned)getuid());
    const char *id = NULL, *path = NULL;
    char *type = NULL;
    bool woke = false;
    if (sd_bus_open_system(&system) < 0 ||
        sd_bus_set_method_call_timeout(system, WAKE_TIMEOUT_US) < 0 ||
        sd_bus_get_property(system, LOGIN, user, LOGIN ".User", "Display", NULL, &display, "(so)") < 0 ||
        sd_bus_message_read(display, "(so)", &id, &path) <= 0 || !id[0] ||
        sd_bus_get_property_string(system, LOGIN, path, LOGIN ".Session", "Type", NULL, &type) < 0 ||
        strcmp(type, "wayland") || !unlocked(system, path) || !shield_active(bus) ||
        sd_bus_message_new_method_call(bus, &call, SAVER, SAVER_PATH, SAVER, "SetActive") < 0 ||
        sd_bus_message_set_auto_start(call, 0) < 0 ||
        sd_bus_message_append(call, "b", 0) < 0 ||
        !unlocked(system, path) || (cancel && atomic_load(cancel))) goto done;

    woke = sd_bus_call(bus, call, WAKE_TIMEOUT_US, NULL, NULL) >= 0;
done:
    free(type);
    sd_bus_message_unref(call);
    sd_bus_message_unref(display);
    sd_bus_unref(system);
    return woke;
}
#endif
