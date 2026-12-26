#include "tr_host_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TR_VDISP_CREATE_LEASE_MS      30000ULL

bool tr_host_parse_valid_fps(const tr_jv_t *v, int *out) {
    if (!tr_jv_is_int(v)) return false;
    int64_t f = tr_jv_i64(v, 0);
    if (f == 30 || f == 60 || f == 90 || f == 120) {
        *out = (int)f;
        return true;
    }
    return false;
}

bool tr_host_parse_bitrate_limit(const tr_jv_t *obj, uint32_t *out) {
    const tr_jv_t *v = tr_jv_get(obj, "maxBitrateMbps");
    if (!v || v->type == TR_JV_NULL) {
        *out = 50000000u;
        return true;
    }
    if (!tr_jv_is_num(v)) return false;
    double mbps = tr_jv_num(v, 50.0);
    if (mbps < 1.0) mbps = 1.0;
    if (mbps > 50.0) mbps = 50.0;
    *out = (uint32_t)(mbps * 1000000.0);
    return true;
}

void tr_host_handle_control_state(tr_host_t *host, tailhttp_conn_t *conn,
                                  const tailhttp_req_t *req, bool is_direct_req) {
    char caller[64];
    tr_host_get_caller_ip(host, req, is_direct_req, caller, sizeof(caller));
    bool active = false;
    bool need_wake = false;
    tr_session_t *to_close[TR_MAX_SESSIONS];
    int close_count = 0;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (s && strcmp(s->owner, caller) == 0) {
            if (strcmp(req->method, "POST") == 0) {
                if (s->rtc) tailrtc_send_datachannel(s->rtc, "direction-switched", 18);
                tr_host_detach_session_locked(host, s);
                to_close[close_count++] = s;
            } else {
                active = true;
            }
        }
        pending_offer_t *po = &host->pending_offers_list[i];
        if (po->active && !po->invalidated && strcmp(po->owner, caller) == 0) {
            if (strcmp(req->method, "POST") == 0) {
                po->invalidated = true;
            } else {
                active = true;
            }
        }
    }
    if (close_count > 0) {
        tr_host_refresh_idle_inhibit_locked(host);
        need_wake = tr_host_update_idle_state_locked(host);
    }
    pthread_mutex_unlock(&host->mu);
    for (int i = 0; i < close_count; ++i) {
        tr_host_teardown_session_resources(to_close[i]);
    }
    if (need_wake) tr_host_wake_reaper(host);
    tailhttp_send_json(conn, 200, active ? "{\"viewing\":true}" : "{\"viewing\":false}",
                      active ? 16 : 17, NULL);
}

static tr_session_t *find_session_locked(tr_host_t *host, const char *sid, const char *owner) {
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (s && strcmp(s->id, sid) == 0 && strcmp(s->owner, owner) == 0) {
            return s;
        }
    }
    return NULL;
}

void tr_host_handle_session_routes(tr_host_t *host, tailhttp_conn_t *conn,
                                   const tailhttp_req_t *req, bool is_direct_req) {
    /* Path: /api/sessions/<id>[/stats|/audio|/stream|/display] */
    const char *rest = req->path + strlen("/api/sessions/");
    const char *slash = strchr(rest, '/');
    char sid[64];
    const char *sub = "";
    if (slash) {
        size_t slen = (size_t)(slash - rest);
        if (slen == 0 || slen >= sizeof(sid)) {
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        memcpy(sid, rest, slen);
        sid[slen] = '\0';
        sub = slash;
    } else {
        snprintf(sid, sizeof(sid), "%s", rest);
    }

    char owner[64];
    tr_host_get_caller_ip(host, req, is_direct_req, owner, sizeof(owner));

    if (strcmp(req->method, "DELETE") == 0 && sub[0] == '\0') {
        bool need_wake = false;
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        tr_host_detach_session_locked(host, s);
        tr_host_refresh_idle_inhibit_locked(host);
        need_wake = tr_host_update_idle_state_locked(host);
        pthread_mutex_unlock(&host->mu);
        tr_host_teardown_session_resources(s);
        if (need_wake) tr_host_wake_reaper(host);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(sub, "/stats") == 0) {
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        tailrtc_stats_t rstats;
        memset(&rstats, 0, sizeof(rstats));
        if (s->rtc) tailrtc_get_stats(s->rtc, &rstats);
        char npath[96] = {0};
        if (!s->direct) {
            tr_tailscale_peer_network_path(&host->ts, s->owner, npath, sizeof(npath));
        }

        tr_jb_t jb;
        tr_jb_init(&jb, 512);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "encoderImplementation", s->backend[0] ? s->backend : "vaapi");
        tr_jb_kv_bool(&jb, "powerEfficientEncoder", true);
        tr_jb_kv_uint(&jb, "framesEncoded", atomic_load(&s->frames_encoded));
        tr_jb_kv_uint(&jb, "frameWidth", s->frame_width);
        tr_jb_kv_uint(&jb, "frameHeight", s->frame_height);
        tr_jb_kv_uint(&jb, "targetBitrate",
                      rstats.target_bitrate_bps ? rstats.target_bitrate_bps : s->target_bitrate_bps);
        tr_jb_kv_uint(&jb, "maxBitrate", s->max_bitrate_bps);
        tr_jb_kv_int(&jb, "captureFps", s->fps);
        tr_jb_kv_double(&jb, "totalEncodeTime", s->total_encode_sec);
        tr_jb_kv_str(&jb, "error", s->last_error);
        if (npath[0]) tr_jb_kv_str(&jb, "networkPath", npath);
        tr_jb_obj_end(&jb);
        pthread_mutex_unlock(&host->mu);

        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(sub, "/audio") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        const char *offer_sdp = tr_jv_str(tr_jv_get(body, "sdp"), NULL);
        if (!offer_sdp || !offer_sdp[0]) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Missing sdp", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s || !s->rtc) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        const char *ips[1] = { s->host_ip };
        char answer_sdp[16384];
        int rc = tailrtc_renegotiate_offer(s->rtc, offer_sdp, ips, 1, answer_sdp, sizeof(answer_sdp));
        if (rc == 0 && !s->audio) {
            tr_host_start_audio(s);
            s->audio_enabled = true;
        }
        pthread_mutex_unlock(&host->mu);
        tr_json_free(body);

        if (rc != 0) {
            tailhttp_send_error(conn, 400, "Audio renegotiation failed", NULL, false);
            return;
        }
        tr_jb_t jb;
        tr_jb_init(&jb, strlen(answer_sdp) + 64);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "sdp", answer_sdp);
        tr_jb_obj_end(&jb);
        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(sub, "/stream") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        if (!tr_jv_is_obj(body)) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Invalid JSON body", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        int new_fps = s->fps;
        const tr_jv_t *fv = tr_jv_get(body, "fps");
        if (fv && tr_host_parse_valid_fps(fv, &new_fps)) s->fps = new_fps;
        if (tr_jv_bool(tr_jv_get(body, "updateBitrate"), false)) {
            uint32_t cap = s->max_bitrate_bps;
            if (tr_host_parse_bitrate_limit(body, &cap)) {
                s->max_bitrate_bps = cap;
                if (s->rtc) tailrtc_set_bitrate_limits(s->rtc, 300000u, cap);
                pthread_mutex_lock(&s->media_mu);
                if (s->enc) tr_encoder_set_bitrate(s->enc, cap);
                pthread_mutex_unlock(&s->media_mu);
            }
        }
        const tr_jv_t *sc = tr_jv_get(body, "showCursor");
        if (tr_jv_is_bool(sc)) {
            s->show_cursor = tr_jv_bool(sc, s->show_cursor);
            pthread_mutex_lock(&s->media_mu);
            if (s->cap) tr_capture_set_show_cursor(s->cap, s->show_cursor);
            pthread_mutex_unlock(&s->media_mu);
        }
        pthread_mutex_unlock(&host->mu);
        tr_json_free(body);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(sub, "/display") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        if (!tr_jv_is_obj(body)) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Invalid JSON body", NULL, false);
            return;
        }
        const char *disp_id = tr_jv_str(tr_jv_get(body, "displayId"),
                                        tr_jv_str(tr_jv_get(body, "displayID"), ""));
        if (!disp_id[0]) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Missing displayId", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        int new_fps = s->fps;
        const tr_jv_t *fv = tr_jv_get(body, "fps");
        if (fv && tr_host_parse_valid_fps(fv, &new_fps)) s->fps = new_fps;
        pthread_mutex_lock(&s->media_mu);
        tr_capture_t *old_cap = s->cap;
        s->cap = NULL;
        pthread_mutex_unlock(&s->media_mu);
        if (old_cap) {
            tr_capture_stop(old_cap);
            tr_capture_destroy(old_cap);
        }
        snprintf(s->display_id, sizeof(s->display_id), "%s", disp_id);
        if (s->input) {
            tr_input_set_output(s->input, s->display_id);
        }
        tr_capture_t *new_cap = tr_host_create_capture(s);
        int crc = new_cap ? tr_capture_start(new_cap) : -1;
        if (crc == 0) {
            pthread_mutex_lock(&s->media_mu);
            s->cap = new_cap;
            pthread_mutex_unlock(&s->media_mu);
        } else if (new_cap) {
            tr_capture_destroy(new_cap);
        }
        atomic_store(&s->force_idr, true);
        pthread_mutex_unlock(&host->mu);
        tr_json_free(body);
        if (crc != 0) {
            tailhttp_send_error(conn, 500, "Could not switch display", NULL, false);
            return;
        }
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    tailhttp_send_error(conn, 404, "Not found", NULL, false);
}

static void compute_virtual_pixels(int logical_w, int logical_h, bool hidpi,
                                   int *pw_out, int *ph_out, float *scale_out) {
    int scale_int = hidpi ? 2 : 1;
    int pw = logical_w * scale_int;
    int ph = logical_h * scale_int;
    if (pw < 640) pw = 640;
    if (pw > 7680) pw = 7680;
    if (ph < 480) ph = 480;
    if (ph > 4320) ph = 4320;
    pw &= ~1;
    ph &= ~1;
    *pw_out = pw;
    *ph_out = ph;
    *scale_out = (float)scale_int;
}

static bool is_virtual_display_id(tr_host_t *host, const char *id) {
    if (!id || !id[0]) return false;
    if (strcmp(id, "virtual") == 0 || strcmp(id, "TAILREMOTE") == 0) return true;
    pthread_mutex_lock(&host->mu);
    bool match_headless = host->headless_name[0] && strcmp(id, host->headless_name) == 0;
    pthread_mutex_unlock(&host->mu);
    if (match_headless) return true;

    tr_display_t displays[TR_MAX_DISPLAYS];
    int n = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
    for (int i = 0; i < n; ++i) {
        if (displays[i].headless &&
            (strcmp(displays[i].id, id) == 0 || strcmp(displays[i].name, id) == 0)) {
            return true;
        }
    }
    return false;
}

static void send_virtual_display_response(tailhttp_conn_t *conn, const char *out_name,
                                          int pw, int ph, float scale) {
    tr_display_t displays[TR_MAX_DISPLAYS];
    int n = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
    for (int i = 0; i < n; ++i) {
        if (strcmp(displays[i].id, out_name) == 0 || strcmp(displays[i].name, out_name) == 0) {
            tr_jb_t jb;
            tr_jb_init(&jb, 256);
            tr_host_write_display_json(&jb, &displays[i]);
            size_t jlen = 0;
            char *json = tr_jb_take(&jb, &jlen);
            tailhttp_send_json(conn, 200, json, jlen, NULL);
            free(json);
            return;
        }
    }
    tr_display_t synth;
    memset(&synth, 0, sizeof(synth));
    snprintf(synth.id, sizeof(synth.id), "%s", out_name[0] ? out_name : "TAILREMOTE");
    snprintf(synth.name, sizeof(synth.name), "%s", synth.id);
    synth.width = pw;
    synth.height = ph;
    synth.refresh_hz = 60;
    synth.scale = scale;
    synth.headless = true;
    tr_jb_t jb;
    tr_jb_init(&jb, 256);
    tr_host_write_display_json(&jb, &synth);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

void tr_host_handle_displays(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/displays") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        int w = (int)tr_jv_i64(tr_jv_get(body, "width"), 1920);
        int h = (int)tr_jv_i64(tr_jv_get(body, "height"), 1080);
        bool hidpi = tr_jv_bool(tr_jv_get(body, "hiDPI"), false);
        tr_json_free(body);

        if (w < 640 || w > 7680 || h < 480 || h > 4320) {
            tailhttp_send_error(conn, 400, "Invalid display dimensions", NULL, false);
            return;
        }
        int pw = 0, ph = 0;
        float scale = 1.0f;
        compute_virtual_pixels(w, h, hidpi, &pw, &ph, &scale);

        char out_name[64] = {0};
        pthread_mutex_lock(&host->vdisp_mu);
        int ensure_rc = tr_capture_ensure_headless(pw, ph, 60, scale, out_name, sizeof(out_name));
        if (ensure_rc != 0) {
            pthread_mutex_unlock(&host->vdisp_mu);
            tailhttp_send_error(conn, 500, "Could not create headless virtual display.", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        snprintf(host->headless_name, sizeof(host->headless_name), "%s", out_name);
        host->dynamic_headless = true;
        host->vdisp_lease_until_ms = tr_host_now_ms() + TR_VDISP_CREATE_LEASE_MS;
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            tr_session_t *s = host->sessions[i];
            if (s && s->input && strcmp(s->display_id, out_name) == 0) {
                tr_input_set_output(s->input, s->display_id);
            }
        }
        bool need_wake = tr_host_update_idle_state_locked(host);
        pthread_mutex_unlock(&host->mu);
        pthread_mutex_unlock(&host->vdisp_mu);
        if (need_wake) tr_host_wake_reaper(host);

        send_virtual_display_response(conn, out_name, pw, ph, scale);
        return;
    }

    if (strcmp(req->method, "DELETE") == 0 && strncmp(req->path, "/api/displays/", 14) == 0) {
        const char *id = req->path + 14;
        pthread_mutex_lock(&host->vdisp_mu);
        if (tr_capture_remove_headless(id) != 0) {
            pthread_mutex_unlock(&host->vdisp_mu);
            tailhttp_send_error(conn, 404, "Virtual display not found.", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        if (host->headless_name[0] &&
            (strcmp(host->headless_name, id) == 0 ||
             strcmp(id, "virtual") == 0 ||
             strcmp(id, "TAILREMOTE") == 0)) {
            host->headless_name[0] = '\0';
            host->dynamic_headless = false;
            host->idle_since_ms = 0;
            host->vdisp_lease_until_ms = 0;
        }
        pthread_mutex_unlock(&host->mu);
        pthread_mutex_unlock(&host->vdisp_mu);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    /* /api/displays/{id}/modes or /api/displays/{id}/mode */
    if (strncmp(req->path, "/api/displays/", 14) == 0) {
        const char *rest = req->path + 14;
        const char *slash = strchr(rest, '/');
        if (slash && strcmp(slash, "/modes") == 0 && strcmp(req->method, "GET") == 0) {
            tailhttp_send_json(conn, 200, "[]", 2, NULL);
            return;
        }
        if (slash && strcmp(slash, "/mode") == 0 && strcmp(req->method, "POST") == 0) {
            char disp_id[64] = {0};
            size_t id_len = (size_t)(slash - rest);
            if (id_len >= sizeof(disp_id)) id_len = sizeof(disp_id) - 1;
            memcpy(disp_id, rest, id_len);
            disp_id[id_len] = '\0';
            if (!is_virtual_display_id(host, disp_id)) {
                tailhttp_send_error(conn, 422, "Display mode changes are only supported on virtual displays.", NULL, false);
                return;
            }

            tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
            int w = (int)tr_jv_i64(tr_jv_get(body, "width"), 1920);
            int h = (int)tr_jv_i64(tr_jv_get(body, "height"), 1080);
            bool hidpi = tr_jv_bool(tr_jv_get(body, "hiDPI"), false);
            tr_json_free(body);

            if (w < 640 || w > 7680 || h < 480 || h > 4320) {
                tailhttp_send_error(conn, 400, "Invalid display dimensions", NULL, false);
                return;
            }
            int pw = 0, ph = 0;
            float scale = 1.0f;
            compute_virtual_pixels(w, h, hidpi, &pw, &ph, &scale);

            char out_name[64] = {0};
            pthread_mutex_lock(&host->vdisp_mu);
            if (tr_capture_ensure_headless(pw, ph, 60, scale, out_name, sizeof(out_name)) != 0) {
                pthread_mutex_unlock(&host->vdisp_mu);
                tailhttp_send_error(conn, 422, "Could not apply display mode.", NULL, false);
                return;
            }
            pthread_mutex_lock(&host->mu);
            snprintf(host->headless_name, sizeof(host->headless_name), "%s", out_name);
            host->dynamic_headless = true;
            host->vdisp_lease_until_ms = tr_host_now_ms() + TR_VDISP_CREATE_LEASE_MS;
            for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
                tr_session_t *s = host->sessions[i];
                if (s && s->input && strcmp(s->display_id, out_name) == 0) {
                    tr_input_set_output(s->input, s->display_id);
                }
            }
            bool need_wake = tr_host_update_idle_state_locked(host);
            pthread_mutex_unlock(&host->mu);
            pthread_mutex_unlock(&host->vdisp_mu);
            if (need_wake) tr_host_wake_reaper(host);

            send_virtual_display_response(conn, out_name, pw, ph, scale);
            return;
        }
    }

    tailhttp_send_error(conn, 404, "Not found", NULL, false);
}
