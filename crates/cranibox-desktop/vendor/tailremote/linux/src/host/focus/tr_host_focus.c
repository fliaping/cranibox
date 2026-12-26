#include "../tr_host_internal.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef TAILREMOTE_HAS_SDBUS
#include <systemd/sd-bus.h>

#define ACCESSIBLE "org.a11y.atspi.Accessible"
enum { ATSPI_ROLE_PASSWORD_TEXT = 40,
       ATSPI_STATE_ACTIVE = 1, ATSPI_STATE_EDITABLE = 7, ATSPI_STATE_FOCUSED = 12 };

typedef struct { char bus[256]; char path[512]; bool active; unsigned depth; } focus_object;

static sd_bus *accessibility_bus(void) {
    sd_bus *session = NULL, *bus = NULL;
    sd_bus_message *reply = NULL;
    int enabled = 0;
    if (sd_bus_open_user(&session) < 0) return NULL;
    sd_bus_set_method_call_timeout(session, 80000);
    int rc = sd_bus_get_property_trivial(session, "org.a11y.Bus", "/org/a11y/bus",
        "org.a11y.Status", "IsEnabled", NULL, 'b', &enabled);
    if (rc >= 0 && enabled)
        rc = sd_bus_call_method(session, "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus",
                                "GetAddress", NULL, &reply, "");
    const char *address = NULL;
    if (enabled && rc >= 0 && sd_bus_message_read(reply, "s", &address) > 0 &&
        sd_bus_new(&bus) >= 0) {
        if (sd_bus_set_address(bus, address) < 0 || sd_bus_set_bus_client(bus, 1) < 0 ||
            sd_bus_start(bus) < 0) bus = sd_bus_unref(bus);
        if (bus) sd_bus_set_method_call_timeout(bus, 80000);
    }
    sd_bus_message_unref(reply);
    sd_bus_unref(session);
    return bus;
}

static void probe(uint8_t frame[6], const tr_display_t *display) {
    sd_bus *bus = accessibility_bus();
    if (!bus) return;
    focus_object *objects = calloc(512, sizeof(*objects));
    if (!objects) { sd_bus_unref(bus); return; }
    strcpy(objects[0].bus, "org.a11y.atspi.Registry");
    strcpy(objects[0].path, "/org/a11y/atspi/accessible/root");
    size_t count = 1;
    const uint64_t deadline = tr_host_now_ms() + 500;
    for (size_t i = 0; i < count && tr_host_now_ms() < deadline; ++i) {
        focus_object *object = &objects[i];
        sd_bus_message *reply = NULL;
        uint32_t state = 0;
        int rc = sd_bus_call_method(bus, object->bus, object->path, ACCESSIBLE, "GetState", NULL, &reply, "");
        if (rc >= 0 && sd_bus_message_enter_container(reply, 'a', "u") > 0)
            sd_bus_message_read(reply, "u", &state);
        sd_bus_message_unref(reply);
        reply = NULL;
        bool active = object->active || (state & (1u << ATSPI_STATE_ACTIVE));
        if (object->depth >= 2 && !active) continue;
        if (active && (state & (1u << ATSPI_STATE_FOCUSED))) {
            uint32_t role = 0;
            rc = sd_bus_call_method(bus, object->bus, object->path, ACCESSIBLE, "GetRole", NULL, &reply, "");
            if (rc >= 0) sd_bus_message_read(reply, "u", &role);
            sd_bus_message_unref(reply);
            reply = NULL;
            if (role == ATSPI_ROLE_PASSWORD_TEXT || (state & (1u << ATSPI_STATE_EDITABLE))) {
                frame[1] = role == ATSPI_ROLE_PASSWORD_TEXT ? 3 : 1;
                int32_t x = 0, y = 0, w = 0, h = 0;
                rc = sd_bus_call_method(bus, object->bus, object->path, "org.a11y.atspi.Component",
                                       "GetExtents", NULL, &reply, "u", 0u);
                if (rc >= 0 && sd_bus_message_read(reply, "(iiii)", &x, &y, &w, &h) > 0 &&
                    (x != 0 || y != 0) && w > 0 && h > 0 && display->width > 0 && display->height > 0) {
                    double scale = display->scale > 0 ? display->scale : 1.0;
                    double width = display->width / scale, height = display->height / scale;
                    double cx = (double)x + w / 2.0 - display->x;
                    double cy = (double)y + h / 2.0 - display->y;
                    if (cx >= 0 && cx < width && cy >= 0 && cy < height) {
                        uint16_t nx = (uint16_t)(cx * 65535 / width + 0.5);
                        uint16_t ny = (uint16_t)(cy * 65535 / height + 0.5);
                        frame[1] |= 4;
                        frame[2] = (uint8_t)nx; frame[3] = (uint8_t)(nx >> 8);
                        frame[4] = (uint8_t)ny; frame[5] = (uint8_t)(ny >> 8);
                    }
                }
                sd_bus_message_unref(reply);
            }
            break;
        }
        rc = sd_bus_call_method(bus, object->bus, object->path, ACCESSIBLE, "GetChildren", NULL, &reply, "");
        if (rc >= 0 && sd_bus_message_enter_container(reply, 'a', "(so)") > 0) {
            const char *name, *path;
            while (count < 512 && sd_bus_message_read(reply, "(so)", &name, &path) > 0) {
                if (!*name || strlen(name) >= sizeof(objects[count].bus) ||
                    strlen(path) >= sizeof(objects[count].path)) continue;
                strcpy(objects[count].bus, name);
                objects[count].active = active;
                objects[count].depth = object->depth + 1;
                strcpy(objects[count++].path, path);
            }
        }
        sd_bus_message_unref(reply);
    }
    free(objects);
    sd_bus_unref(bus);
}
#endif

struct tr_focus_worker {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t thread;
    bool stop, pending;
    uint64_t generation;
    struct timespec deadline;
    tr_session_t *session;
};

static void *focus_worker(void *userdata) {
    struct tr_focus_worker *worker = userdata;
    pthread_mutex_lock(&worker->mu);
    while (!worker->stop) {
        while (!worker->stop && !worker->pending) pthread_cond_wait(&worker->cv, &worker->mu);
        if (worker->stop) break;
        uint64_t ticket = worker->generation;
        int rc = 0;
        while (!worker->stop && ticket == worker->generation && rc == 0)
            rc = pthread_cond_timedwait(&worker->cv, &worker->mu, &worker->deadline);
        if (worker->stop || ticket != worker->generation) continue;
        worker->pending = false;
        pthread_mutex_unlock(&worker->mu);
        uint8_t frame[6] = {0x17, 0, 0, 0, 0, 0};
        tr_session_t *s = worker->session;
#ifdef TAILREMOTE_HAS_SDBUS
        tr_display_t displays[TR_MAX_DISPLAYS], display = {0};
        char display_id[64];
        pthread_mutex_lock(&s->host->mu);
        memcpy(display_id, s->display_id, sizeof(display_id));
        pthread_mutex_unlock(&s->host->mu);
        int n = tr_capture_list_displays_cached(displays, TR_MAX_DISPLAYS);
        for (int i = 0; i < n; ++i)
            if (strcmp(display_id, displays[i].id) == 0) { display = displays[i]; break; }
        probe(frame, &display);
        pthread_mutex_lock(&s->host->mu);
        bool same_display = strcmp(display_id, s->display_id) == 0;
        pthread_mutex_unlock(&s->host->mu);
        if (!same_display) {
            pthread_mutex_lock(&worker->mu);
            continue;
        }
#endif
        pthread_mutex_lock(&worker->mu);
        if (!worker->stop && ticket == worker->generation && atomic_load(&s->connected) &&
            !atomic_load(&s->tearing_down) && s->rtc)
            tailrtc_send_datachannel_binary(s->rtc, frame, sizeof(frame));
    }
    pthread_mutex_unlock(&worker->mu);
    return NULL;
}

void tr_host_focus_start(tr_session_t *s) {
    struct tr_focus_worker *worker = calloc(1, sizeof(*worker));
    if (!worker) return;
    worker->session = s;
    pthread_mutex_init(&worker->mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&worker->cv, &attr);
    pthread_condattr_destroy(&attr);
    if (pthread_create(&worker->thread, NULL, focus_worker, worker) != 0) {
        pthread_cond_destroy(&worker->cv);
        pthread_mutex_destroy(&worker->mu);
        free(worker);
        return;
    }
    s->focus = worker;
}
void tr_host_focus_request(tr_session_t *s) {
    struct tr_focus_worker *worker = s->focus;
    if (!worker) return;
    pthread_mutex_lock(&worker->mu);
    if (worker->stop) { pthread_mutex_unlock(&worker->mu); return; }
    ++worker->generation;
    worker->pending = true;
    clock_gettime(CLOCK_MONOTONIC, &worker->deadline);
    worker->deadline.tv_nsec += 40000000;
    if (worker->deadline.tv_nsec >= 1000000000) {
        ++worker->deadline.tv_sec;
        worker->deadline.tv_nsec -= 1000000000;
    }
    pthread_cond_signal(&worker->cv);
    pthread_mutex_unlock(&worker->mu);
}
void tr_host_focus_stop(tr_session_t *s) {
    struct tr_focus_worker *worker = s->focus;
    if (!worker) return;
    pthread_mutex_lock(&worker->mu);
    worker->stop = true;
    pthread_cond_signal(&worker->cv);
    pthread_mutex_unlock(&worker->mu);
    pthread_join(worker->thread, NULL);
}
void tr_host_focus_destroy(tr_session_t *s) {
    struct tr_focus_worker *worker = s->focus;
    if (!worker) return;
    pthread_cond_destroy(&worker->cv);
    pthread_mutex_destroy(&worker->mu);
    free(worker);
    s->focus = NULL;
}
