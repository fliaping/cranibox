#include "capture/tr_portal_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t physical_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_portal_session_t *physical;
static unsigned physical_users;

void tr_portal_match_streams(const tr_portal_stream_t *streams, size_t stream_count,
                             const tr_portal_output_info_t *outputs, int count,
                             int *matches) {
    for (size_t i = 0; i < stream_count; ++i) {
        matches[i] = -1;
        if (streams[i].unavailable) continue;
        const char *ids[] = {streams[i].mapping_id, streams[i].display.id};
        for (size_t k = 0; k < sizeof(ids) / sizeof(ids[0]) && matches[i] < 0; ++k) {
            if (!ids[k][0]) continue;
            for (int j = 0; j < count; ++j) {
                if ((outputs[j].name && strcmp(ids[k], outputs[j].name) == 0) ||
                    (outputs[j].xdg_name && strcmp(ids[k], outputs[j].xdg_name) == 0)) {
                    matches[i] = j;
                    break;
                }
            }
        }
    }
    for (size_t i = 0; i < stream_count; ++i) {
        if (matches[i] >= 0 || streams[i].unavailable) continue;
        for (int j = 0; j < count; ++j) {
            if (!(streams[i].has_pos && outputs[j].has_logical_pos &&
                  streams[i].pos_x == outputs[j].logical_x &&
                  streams[i].pos_y == outputs[j].logical_y) &&
                !(stream_count == 1 && count == 1)) continue;
            bool claimed = false;
            for (size_t k = 0; k < stream_count; ++k) {
                if (matches[k] == j) claimed = true;
            }
            if (!claimed) {
                matches[i] = j;
                break;
            }
        }
    }
}

tr_portal_session_t *tr_portal_physical_acquire(bool show_cursor,
                                               const tr_display_t *outputs, int count, tr_portal_startup_t *startup) {
    while (pthread_mutex_trylock(&physical_mu) != 0) {
        if (startup && startup->cancel && atomic_load(startup->cancel)) return NULL;
        usleep(50000);
    }
    if (startup && startup->cancel && atomic_load(startup->cancel)) {
        pthread_mutex_unlock(&physical_mu);
        return NULL;
    }
    tr_portal_session_t *closed = NULL;
    if (physical && !tr_portal_session_is_open(physical)) {
        closed = physical;
        physical = NULL;
        physical_users = 0;
    }
    if (!physical) {
        physical = tr_portal_session_open(show_cursor, startup);
        if (physical) {
            tr_portal_output_info_t infos[count > 0 ? count : 1];
            for (int j = 0; j < count; ++j) {
                infos[j] = (tr_portal_output_info_t){.name = outputs[j].id,
                    .has_logical_pos = true, .logical_x = outputs[j].x, .logical_y = outputs[j].y};
            }
            int matches[physical->stream_count];
            pthread_mutex_lock(&physical->mu);
            tr_portal_match_streams(physical->streams, physical->stream_count, infos, count, matches);
            for (size_t i = 0; i < physical->stream_count; ++i) {
                tr_portal_stream_t *stream = &physical->streams[i];
                int match = matches[i];
                if (match >= 0) {
                    stream->display = outputs[match];
                } else {
                    if (stream->id[0])
                        snprintf(stream->display.id, sizeof(stream->display.id), "PORTAL-%.56s", stream->id);
                    else
                        snprintf(stream->display.id, sizeof(stream->display.id), "PORTAL-%zu", i + 1);
                    snprintf(stream->display.name, sizeof(stream->display.name), "Shared display %zu", i + 1);
                    stream->display.width = (int32_t)stream->width;
                    stream->display.height = (int32_t)stream->height;
                    stream->display.x = stream->pos_x;
                    stream->display.y = stream->pos_y;
                    stream->display.scale = 1;
                }
                stream->display.primary = i == 0;
            }
            pthread_mutex_unlock(&physical->mu);
        }
    }
    tr_portal_session_t *ps = physical;
    if (ps && tr_portal_session_is_open(ps)) {
        ++physical_users;
        tr_portal_session_ref(ps);
    } else {
        ps = NULL;
    }
    pthread_mutex_unlock(&physical_mu);
    tr_portal_session_unref(closed);
    return ps;
}

void tr_portal_physical_release(tr_portal_session_t *ps) {
    pthread_mutex_lock(&physical_mu);
    bool last = physical == ps && --physical_users == 0;
    if (last) physical = NULL;
    pthread_mutex_unlock(&physical_mu);
    if (last) {
        tr_portal_session_close(ps);
        tr_portal_session_unref(ps);
    }
}

int tr_portal_physical_displays(tr_display_t *out, int capacity) {
    if (pthread_mutex_trylock(&physical_mu) != 0) return -1;
    int count = -1;
    if (physical && tr_portal_session_is_open(physical)) {
        pthread_mutex_lock(&physical->mu);
        count = 0;
        for (size_t i = 0; i < physical->stream_count && count < capacity; ++i) {
            if (!physical->streams[i].unavailable)
                out[count++] = physical->streams[i].display;
        }
        pthread_mutex_unlock(&physical->mu);
    }
    pthread_mutex_unlock(&physical_mu);
    return count;
}

uint32_t tr_portal_session_display_node(tr_portal_session_t *ps, char *id, size_t capacity) {
    uint32_t node = 0;
    pthread_mutex_lock(&ps->mu);
    for (size_t i = 0; i < ps->stream_count; ++i) {
        tr_portal_stream_t *stream = &ps->streams[i];
        if (!id || !id[0] || strcmp(stream->display.id, id) != 0) continue;
        node = stream->unavailable ? 0 : stream->node_id;
        goto done;
    }
    for (size_t i = 0; i < ps->stream_count; ++i) {
        if (ps->streams[i].unavailable) continue;
        if (id) snprintf(id, capacity, "%s", ps->streams[i].display.id);
        node = ps->streams[i].node_id;
        break;
    }
done:
    pthread_mutex_unlock(&ps->mu);
    return node;
}

void *tr_portal_session_create_route(tr_portal_session_t *ps, uint32_t node) {
    for (size_t i = 0; i < ps->stream_count; ++i) {
        if (ps->streams[i].node_id != node) continue;
        tr_portal_route_t *route = calloc(1, sizeof(*route));
        if (!route) return NULL;
        atomic_init(&route->refs, 1);
        route->session = tr_portal_session_ref(ps);
        route->stream = &ps->streams[i];
        return route;
    }
    return NULL;
}

void tr_portal_stream_size(tr_portal_session_t *ps, const tr_portal_stream_t *stream,
                           uint32_t *w, uint32_t *h) {
    if (ps->is_virtual) {
        tr_portal_session_stream_size(ps, w, h);
    } else {
        uint64_t packed = atomic_load(&stream->input_size);
        *w = (uint32_t)(packed >> 32);
        *h = (uint32_t)packed;
    }
}

void tr_portal_session_update_node_size(tr_portal_session_t *ps, uint32_t node,
                                        uint32_t w, uint32_t h) {
    if (!w || !h) return;
    pthread_mutex_lock(&ps->mu);
    for (size_t i = 0; i < ps->stream_count; ++i) {
        tr_portal_stream_t *stream = &ps->streams[i];
        if (stream->node_id != node) continue;
        if (!stream->has_logical_size)
            atomic_store(&stream->input_size, ((uint64_t)w << 32) | h);
        break;
    }
    pthread_mutex_unlock(&ps->mu);
}
