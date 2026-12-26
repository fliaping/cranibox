#include "capture/tr_portal_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef TAILREMOTE_HAS_SDBUS
static void sd_bus_read_variant_str(sd_bus_message *m, char *out, size_t cap) {
    const char *val = NULL;
    if (sd_bus_message_enter_container(m, 'v', "s") > 0) {
        if (sd_bus_message_read(m, "s", &val) > 0 && val) {
            snprintf(out, cap, "%s", val);
        }
        sd_bus_message_exit_container(m);
    } else {
        sd_bus_message_skip(m, "v");
    }
}

void tr_portal_parse_streams(sd_bus_message *m, tr_portal_stream_t **streams, size_t *count) {
    if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") <= 0) {
        return;
    }
    while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
        uint32_t node_id = 0;
        if (sd_bus_message_read(m, "u", &node_id) < 0) {
            sd_bus_message_exit_container(m);
            break;
        }
        int32_t w = 0;
        int32_t h = 0;
        int32_t px = 0;
        int32_t py = 0;
        bool has_pos = false;
        char mapping_id[128] = {0}, id[64] = {0};
        uint32_t source_type = 0;
        if (sd_bus_message_enter_container(m, 'a', "{sv}") > 0) {
            while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                const char *k = NULL;
                if (sd_bus_message_read(m, "s", &k) > 0 && k) {
                    if (strcmp(k, "size") == 0) {
                        if (sd_bus_message_enter_container(m, 'v', "(ii)") > 0) {
                            (void)sd_bus_message_read(m, "(ii)", &w, &h);
                            sd_bus_message_exit_container(m);
                        } else {
                            sd_bus_message_skip(m, "v");
                        }
                    } else if (strcmp(k, "position") == 0) {
                        if (sd_bus_message_enter_container(m, 'v', "(ii)") > 0) {
                            if (sd_bus_message_read(m, "(ii)", &px, &py) >= 0) {
                                has_pos = true;
                            }
                            sd_bus_message_exit_container(m);
                        } else {
                            sd_bus_message_skip(m, "v");
                        }
                    } else if (strcmp(k, "source_type") == 0) {
                        if (sd_bus_message_enter_container(m, 'v', "u") > 0) {
                            (void)sd_bus_message_read(m, "u", &source_type);
                            sd_bus_message_exit_container(m);
                        } else {
                            sd_bus_message_skip(m, "v");
                        }
                    } else if (strcmp(k, "id") == 0) {
                        sd_bus_read_variant_str(m, id, sizeof(id));
                    } else if (strcmp(k, "mapping_id") == 0) {
                        sd_bus_read_variant_str(m, mapping_id, sizeof(mapping_id));
                    } else {
                        sd_bus_message_skip(m, "v");
                    }
                } else {
                    sd_bus_message_skip(m, "v");
                }
                sd_bus_message_exit_container(m);
            }
            sd_bus_message_exit_container(m);
        }
        if (node_id) {
            tr_portal_stream_t *next = realloc(*streams, (*count + 1) * sizeof(**streams));
            if (!next) { free(*streams); *streams = NULL; *count = 0; return; }
            *streams = next;
            tr_portal_stream_t *stream = &next[(*count)++];
            memset(stream, 0, sizeof(*stream));
            stream->node_id = node_id;
            stream->source_type = source_type;
            snprintf(stream->id, sizeof(stream->id), "%s", id);
            stream->width = w > 0 ? (uint32_t)w : 0;
            stream->height = h > 0 ? (uint32_t)h : 0;
            stream->has_logical_size = stream->width > 0 && stream->height > 0;
            atomic_init(&stream->input_size, ((uint64_t)stream->width << 32) | stream->height);
            stream->has_pos = has_pos;
            stream->pos_x = px;
            stream->pos_y = py;
            snprintf(stream->mapping_id, sizeof(stream->mapping_id), "%s", mapping_id);
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}

#endif
