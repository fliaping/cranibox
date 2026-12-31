#include "tr_host_internal.h"
#include "capture/drm/tr_capture_hdr_display.h"
#include "capture/tr_portal_session.h"
#include "capture/tr_capture_pipewire.h"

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

static bool parse_bitrate_limit(const tr_jv_t *obj, uint32_t *out) {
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

bool tr_host_parse_budget(const tr_jv_t *body, bool enabled, tr_video_budget_t *budget) {
    const tr_jv_t *mode = enabled ? tr_jv_get(body, "dataSaver") : NULL;
    if (mode && mode->type != TR_JV_NULL) {
        if (!tr_jv_is_bool(mode)) return false;
        budget->data_saver = tr_jv_bool(mode, false);
    }
    if (!budget->maximum_bps || tr_jv_is_bool(mode) || tr_jv_bool(tr_jv_get(body, "updateBitrate"), false))
        return parse_bitrate_limit(body, &budget->maximum_bps);
    return true;
}

static void set_budget(tr_session_t *s, tr_video_budget_t budget) {
    bool switched = s->budget.data_saver != budget.data_saver;
    if (switched) s->last_content_us = 0;
    uint32_t target = s->target_bitrate_bps;
    s->budget = budget;
    tr_host_update_limit(s, s->frame_width, s->frame_height);
    if (s->enc && !budget.data_saver && (switched || target != s->target_bitrate_bps))
        tr_encoder_set_bitrate(s->enc, s->target_bitrate_bps);
}

void tr_host_handle_control_state(tr_host_t *host, tailhttp_conn_t *conn,
                                  const tailhttp_req_t *req, bool is_direct_req) {
    char caller[64];
    tr_host_get_owner(host, req, is_direct_req, caller, sizeof(caller));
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
    if (close_count > 0) {
        tr_host_sync_sleep_inhibit(host);
    }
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

static bool wait_for_startup_locked(tr_host_t *host, tr_session_t *s) {
    pthread_mutex_lock(&s->media_mu);
    ++s->captures_draining;
    pthread_mutex_unlock(&host->mu);
    while (s->startup_started && !s->startup_done && !atomic_load(&s->tearing_down))
        pthread_cond_wait(&s->capture_idle, &s->media_mu);
    pthread_mutex_unlock(&s->media_mu);
    pthread_mutex_lock(&host->mu);
    bool attached = false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i)
        if (host->sessions[i] == s) attached = true;
    pthread_mutex_lock(&s->media_mu);
    --s->captures_draining;
    pthread_cond_broadcast(&s->capture_idle);
    pthread_mutex_unlock(&s->media_mu);
    return attached && !host->stopping && !atomic_load(&s->tearing_down);
}

static void drain_inactive_capture(tr_session_t *s, tr_capture_t *cap) {
    if (!cap) return;
    tr_capture_destroy(cap);
    pthread_mutex_lock(&s->media_mu);
    --s->captures_draining;
    pthread_cond_broadcast(&s->capture_idle);
    pthread_mutex_unlock(&s->media_mu);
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
    tr_host_get_owner(host, req, is_direct_req, owner, sizeof(owner));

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
        tr_host_sync_sleep_inhibit(host);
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

        char backend[sizeof(s->backend)];
        char last_error[sizeof(s->last_error)];
        uint32_t frame_width = 0;
        uint32_t frame_height = 0;
        uint32_t target_bitrate_bps = 0;
        uint32_t max_bitrate_bps = 0;
        int capture_fps = 0;
        double total_encode_sec = 0.0;
        bool hdr = false;

        pthread_mutex_lock(&s->media_mu);
        snprintf(backend, sizeof(backend), "%s", s->enc ? tr_encoder_backend_name(s->enc) : "");
        frame_width = s->frame_width;
        frame_height = s->frame_height;
        target_bitrate_bps = s->target_bitrate_bps;
        max_bitrate_bps = s->max_bitrate_bps;
        capture_fps = s->fps;
        total_encode_sec = s->total_encode_sec;
        hdr = s->hdr;
        memcpy(last_error, s->last_error, sizeof(last_error));
        last_error[sizeof(last_error) - 1] = '\0';
        pthread_mutex_unlock(&s->media_mu);

        tr_jb_t jb;
        tr_jb_init(&jb, 512);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "encoderImplementation", backend);
        tr_jb_kv_bool(&jb, "powerEfficientEncoder",
                      strncmp(backend, "vaapi_", 6) == 0 || strncmp(backend, "nvenc_", 6) == 0);
        tr_jb_kv_uint(&jb, "framesEncoded", atomic_load(&s->frames_encoded));
        tr_jb_kv_uint(&jb, "frameWidth", frame_width);
        tr_jb_kv_uint(&jb, "frameHeight", frame_height);
        tr_jb_kv_uint(&jb, "targetBitrate",
                      rstats.target_bitrate_bps ? rstats.target_bitrate_bps : target_bitrate_bps);
        tr_jb_kv_uint(&jb, "maxBitrate", max_bitrate_bps);
        if (host->tailvision) tr_jb_kv_bool(&jb, "dataSaver", s->budget.data_saver);
        tr_jb_kv_int(&jb, "captureFps", capture_fps);
        tr_jb_kv_double(&jb, "totalEncodeTime", total_encode_sec);
        tr_jb_kv_bool(&jb, "hdr", hdr);
        tr_jb_kv_str(&jb, "error", last_error);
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
        if (!wait_for_startup_locked(host, s)) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        const char *ips[8];
        size_t ip_count = s->host_ip_count < 8 ? s->host_ip_count : 8;
        for (size_t i = 0; i < ip_count; ++i) {
            ips[i] = s->host_ips[i];
        }
        char answer_sdp[16384];
        int rc = tailrtc_renegotiate_offer(s->rtc, offer_sdp, ips, ip_count, answer_sdp, sizeof(answer_sdp));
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
        if (!wait_for_startup_locked(host, s)) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        if (atomic_load(&s->codec_mismatch)) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 409, "Video codec changed", NULL, false);
            return;
        }
        int new_fps = 0;
        const tr_jv_t *fv = tr_jv_get(body, "fps");
        bool has_fps = fv && tr_host_parse_valid_fps(fv, &new_fps);

        tr_video_budget_t budget = s->budget;
        if (!tr_host_parse_budget(body, host->tailvision, &budget)) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Invalid video settings", NULL, false);
            return;
        }

        const tr_jv_t *sc = tr_jv_get(body, "showCursor");
        bool has_cursor = tr_jv_is_bool(sc);

        bool update_size = tr_jv_bool(tr_jv_get(body, "updateMaxSize"), false);
        const tr_jv_t *mw = tr_jv_get(body, "maxWidth");
        const tr_jv_t *mh = tr_jv_get(body, "maxHeight");
        int64_t width = tr_jv_i64(mw, -1), height = tr_jv_i64(mh, -1);
        if (update_size && !(tr_jv_is_int(mw) && tr_jv_is_int(mh) &&
            ((width == 0 && height == 0) ||
             (width >= 320 && width <= 16384 && height >= 320 && height <= 16384)))) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Invalid capture size", NULL, false);
            return;
        }
        tr_capture_t *cap = NULL;
        bool show_cursor = false;
        const tr_jv_t *dw = tr_jv_get(body, "desktopWidth");
        const tr_jv_t *dh = tr_jv_get(body, "desktopHeight");
        int64_t requested_w = tr_jv_i64(dw, 0), requested_h = tr_jv_i64(dh, 0);
        tr_capture_pw_t *kwin_stream = NULL;
        if (dw || dh) {
            if (!tr_jv_is_int(dw) || !tr_jv_is_int(dh) || requested_w < 640 || requested_w > 8192 ||
                requested_h < 480 || requested_h > 8192 || (requested_w & 1) || (requested_h & 1)) {
                pthread_mutex_unlock(&host->mu);
                tr_json_free(body);
                tailhttp_send_error(conn, 400, "Invalid desktop size", NULL, false);
                return;
            }
            bool exclusive = !host->pending_offers && atomic_load(&s->connected);
            for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
                if (host->sessions[i] && host->sessions[i] != s) exclusive = false;
            }
            if (exclusive) kwin_stream = tr_capture_kwin_stream_ref(s->cap);
            if (!kwin_stream) {
                pthread_mutex_unlock(&host->mu);
                tr_json_free(body);
                tailhttp_send_error(conn, 409, "Desktop is not an exclusive KWin output", NULL, false);
                return;
            }
        }
        if (has_fps || has_cursor || update_size || budget.maximum_bps != s->budget.maximum_bps ||
            budget.data_saver != s->budget.data_saver) {
            pthread_mutex_lock(&s->media_mu);
            if (update_size) {
                s->max_capture_width = (uint32_t)width;
                s->max_capture_height = (uint32_t)height;
                atomic_store(&s->force_idr, true);
            }
            if (has_fps) s->fps = new_fps;
            set_budget(s, budget);
            if (has_cursor) {
                s->show_cursor = tr_jv_bool(sc, s->show_cursor);
            }
            cap = s->cap;
            show_cursor = s->show_cursor;
            pthread_mutex_unlock(&s->media_mu);
        }
        if (cap) {
            if (has_cursor) tr_capture_set_show_cursor(cap, show_cursor);
            if (has_fps) tr_capture_set_fps(cap, new_fps);
            if (update_size && !kwin_stream) tr_capture_request_settle(cap);
        }
        pthread_mutex_unlock(&host->mu);
        tr_json_free(body);
        if (kwin_stream) {
            // Never wait on PipeWire while holding the host/session locks. A
            // concurrent disconnect stops the stream and wakes the size waiter.
            bool applied = tr_capture_pw_set_size(kwin_stream, (uint32_t)requested_w,
                                                  (uint32_t)requested_h, 0, 1500);
            tr_capture_pw_unref(kwin_stream);
            const char *result = applied ? "{\"desktopResized\":true}" : "{\"desktopResized\":false}";
            tailhttp_send_json(conn, 200, result, strlen(result), NULL);
            return;
        }
        const char *json = update_size ? "{\"maxSizeApplied\":true}" : "{}";
        tailhttp_send_json(conn, 200, json, strlen(json), NULL);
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
        if (!wait_for_startup_locked(host, s)) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        if (atomic_load(&s->codec_mismatch)) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 409, "Video codec changed", NULL, false);
            return;
        }
        int new_fps = 0;
        const tr_jv_t *fv = tr_jv_get(body, "fps");
        bool has_fps = fv && tr_host_parse_valid_fps(fv, &new_fps);
        tr_display_t displays[TR_MAX_DISPLAYS];
        int count = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
        bool found = false;
        for (int i = 0; i < count; ++i) {
            if (strcmp(displays[i].id, disp_id) == 0) found = true;
        }
        if (!found) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Display not found", NULL, false);
            return;
        }
        tr_video_budget_t budget = s->budget;
        if (!tr_host_parse_budget(body, host->tailvision, &budget)) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Invalid video settings", NULL, false);
            return;
        }
        const tr_jv_t *cursor = tr_jv_get(body, "showCursor");
        char old_display[sizeof(s->display_id)];
        memcpy(old_display, s->display_id, sizeof(old_display));
        snprintf(s->display_id, sizeof(s->display_id), "%s", disp_id);
        tr_capture_t *new_cap = tr_host_create_capture(s);
        memcpy(s->display_id, old_display, sizeof(s->display_id));
        if (new_cap) {
            if (has_fps) tr_capture_set_fps(new_cap, new_fps);
            if (tr_jv_is_bool(cursor)) tr_capture_set_show_cursor(new_cap, tr_jv_bool(cursor, false));
        }
        int crc = new_cap ? tr_capture_start(new_cap) : -1;
        if (crc != 0) {
            pthread_mutex_lock(&s->media_mu);
            if (new_cap) ++s->captures_draining;
            pthread_mutex_unlock(&s->media_mu);
            pthread_mutex_unlock(&host->mu);
            drain_inactive_capture(s, new_cap);
            tr_json_free(body);
            tailhttp_send_error(conn, 500, "Could not switch display", NULL, false);
            return;
        }
        pthread_mutex_lock(&s->media_mu);
        tr_capture_t *old_cap = s->cap;
        if (old_cap) ++s->captures_draining;
        tr_host_set_capture_locked(s, new_cap);
        snprintf(s->display_id, sizeof(s->display_id), "%s", disp_id);
        if (has_fps) s->fps = new_fps;
        if (tr_jv_is_bool(cursor)) s->show_cursor = tr_jv_bool(cursor, false);
        set_budget(s, budget);
        pthread_mutex_unlock(&s->media_mu);
        tr_stylus_uinput_release(&s->stylus, s->input ? s->input : host->input);
        tr_stylus_uinput_set_display(&s->stylus, s->display_id);
        if (s->input) {
            tr_input_set_output(s->input, s->display_id);
            tr_input_set_portal_stream(s->input, tr_capture_get_portal_session(new_cap),
                                       tr_capture_get_portal_node(new_cap));
        } else if (host->input) {
            tr_input_release_all(host->input);
        }
        atomic_store(&s->force_idr, true);
        tr_capture_request_settle(new_cap);
        pthread_mutex_unlock(&host->mu);
        drain_inactive_capture(s, old_cap);
        tr_json_free(body);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    tailhttp_send_error(conn, 404, "Not found", NULL, false);
}

static int virtual_refresh_rate(const tr_jv_t *body) {
    int64_t refresh = tr_jv_i64(tr_jv_get(body, "refreshRate"), 60);
    if (refresh <= 0) refresh = 60;
    if (refresh < 24) refresh = 24;
    if (refresh > 120) refresh = 120;
    return (int)refresh;
}

static void compute_virtual_pixels(int logical_w, int logical_h, bool hidpi,
                                   int *pw_out, int *ph_out, float *scale_out) {
    int scale_int = hidpi ? 2 : 1;
    int pw = logical_w * scale_int;
    int ph = logical_h * scale_int;
    if (pw < 640) pw = 640;
    if (pw > 8192) pw = 8192;
    if (ph < 480) ph = 480;
    if (ph > 8192) ph = 8192;
    pw &= ~1;
    ph &= ~1;
    *pw_out = pw;
    *ph_out = ph;
    *scale_out = (float)scale_int;
}

static bool is_virtual_display_id(tr_host_t *host, const char *id) {
    if (!id || !id[0]) return false;
    if (strcmp(id, "virtual") == 0 || strcmp(id, "TAILREMOTE") == 0 ||
        strcmp(id, "VIRTUAL-1") == 0) return true;
    pthread_mutex_lock(&host->mu);
    bool match_headless = host->vdisp.name[0] && strcmp(id, host->vdisp.name) == 0;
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
                                          int pw, int ph, float scale, int refresh) {
    tr_display_t displays[TR_MAX_DISPLAYS];
    int n = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
    for (int i = 0; i < n; ++i) {
        if (strcmp(displays[i].id, out_name) == 0 || strcmp(displays[i].name, out_name) == 0) {
            tr_jb_t jb;
            tr_jb_init(&jb, 256);
            tr_host_write_display_json(&jb, &displays[i],
                tr_capture_display_hdr(&displays[i]) && tr_encoder_supports_hdr10(),
                tr_capture_detect_backend());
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
    synth.refresh_hz = refresh;
    synth.scale = scale;
    synth.headless = true;
    tr_jb_t jb;
    tr_jb_init(&jb, 256);
    tr_host_write_display_json(&jb, &synth, false, TR_CAPTURE_BACKEND_NONE);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

static void apply_virtual_display_request(tr_host_t *host, tailhttp_conn_t *conn,
                                          int pw, int ph, float scale, int refresh, bool if_empty,
                                          int err_status, const char *err_msg) {
    char out_name[64] = {0};
    bool created = false;
    pthread_mutex_lock(&host->vdisp_mu);
    if (if_empty) {
        tr_display_t displays[TR_MAX_DISPLAYS];
        if (tr_capture_list_displays(displays, TR_MAX_DISPLAYS) != 0) {
            pthread_mutex_unlock(&host->vdisp_mu);
            tailhttp_send_error(conn, 409, "Display configuration changed.", NULL, false);
            return;
        }
    }
    if (tr_capture_ensure_headless(pw, ph, refresh, scale, out_name, sizeof(out_name), &created) != 0) {
        pthread_mutex_unlock(&host->vdisp_mu);
        tailhttp_send_error(conn, err_status, err_msg, NULL, false);
        return;
    }
    pthread_mutex_lock(&host->mu);
    bool has_session_on_display = false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (s && strcmp(s->display_id, out_name) == 0) {
            has_session_on_display = true;
            tr_stylus_uinput_set_display(&s->stylus, s->display_id);
            if (s->input) {
                tr_input_set_output(s->input, s->display_id);
            }
        }
    }
    tr_vdisp_record_api(&host->vdisp, out_name, created, has_session_on_display,
                        tr_host_now_ms(), TR_VDISP_CREATE_LEASE_MS);
    bool need_wake = tr_host_update_idle_state_locked(host);
    pthread_mutex_unlock(&host->mu);
    pthread_mutex_unlock(&host->vdisp_mu);
    if (need_wake) tr_host_wake_reaper(host);

    send_virtual_display_response(conn, out_name, pw, ph, scale, refresh);
}

void tr_host_handle_displays(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/displays") == 0) {
        tr_display_t displays[TR_MAX_DISPLAYS];
        int count = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
        tr_capture_backend_t backend = tr_capture_detect_backend();
        tr_jb_t jb;
        tr_jb_init(&jb, 1024);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_arr_begin(&jb, "displays");
        for (int i = 0; i < count; ++i)
            tr_host_write_display_json(&jb, &displays[i],
                tr_capture_display_hdr(&displays[i]) && tr_encoder_supports_hdr10(), backend);
        tr_jb_arr_end(&jb);
        tr_jb_obj_end(&jb);
        size_t len;
        char *json = tr_jb_take(&jb, &len);
        tailhttp_send_json(conn, 200, json, len, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "POST") == 0 &&
        (strcmp(req->path, "/api/displays") == 0 || strcmp(req->path, "/api/displays/virtual") == 0)) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        int w = (int)tr_jv_i64(tr_jv_get(body, "width"), 1920);
        int h = (int)tr_jv_i64(tr_jv_get(body, "height"), 1080);
        bool hidpi = tr_jv_bool(tr_jv_get(body, "hiDPI"), false);
        bool if_empty = tr_jv_bool(tr_jv_get(body, "ifEmpty"), false);
        int refresh = virtual_refresh_rate(body);
        tr_json_free(body);

        if (w < 640 || w > (hidpi ? 4096 : 8192) || h < 480 || h > (hidpi ? 4096 : 8192)) {
            tailhttp_send_error(conn, 400, "Invalid display dimensions", NULL, false);
            return;
        }
        int pw = 0, ph = 0;
        float scale = 1.0f;
        compute_virtual_pixels(w, h, hidpi, &pw, &ph, &scale);

        apply_virtual_display_request(host, conn, pw, ph, scale, refresh, if_empty,
                                      500, "Could not create headless virtual display.");
        return;
    }

    if (strcmp(req->method, "DELETE") == 0 && strncmp(req->path, "/api/displays/", 14) == 0) {
        const char *id = req->path + 14;
        if (!id[0] || strchr(id, '/') != NULL) {
            tailhttp_send_error(conn, 404, "Virtual display not found.", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->vdisp_mu);
        if (!is_virtual_display_id(host, id)) {
            pthread_mutex_unlock(&host->vdisp_mu);
            tailhttp_send_error(conn, 404, "Virtual display not found.", NULL, false);
            return;
        }
        if (tr_capture_remove_headless(id) != 0) {
            pthread_mutex_unlock(&host->vdisp_mu);
            tailhttp_send_error(conn, 404, "Virtual display not found.", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        tr_vdisp_clear_if_matches(&host->vdisp, id);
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
            if (tr_capture_detect_backend() == TR_CAPTURE_BACKEND_PORTAL &&
                !tr_portal_detect_vdisp_caps().display_modes) {
                tailhttp_send_error(conn, 422, "Display mode changes are not supported on this desktop.", NULL, false);
                return;
            }

            tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
            int w = (int)tr_jv_i64(tr_jv_get(body, "width"), 1920);
            int h = (int)tr_jv_i64(tr_jv_get(body, "height"), 1080);
            bool hidpi = tr_jv_bool(tr_jv_get(body, "hiDPI"), false);
            int refresh = virtual_refresh_rate(body);
            if (tr_jv_bool(tr_jv_get(body, "autoResize"), false)) {
                const char *sid = tr_jv_str(tr_jv_get(body, "sessionID"), "");
                int active = 0;
                bool matches = false;
                pthread_mutex_lock(&host->mu);
                for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
                    tr_session_t *s = host->sessions[i];
                    if (!s) continue;
                    active++;
                    if (strcmp(s->id, sid) == 0 && strcmp(s->display_id, disp_id) == 0) matches = true;
                }
                pthread_mutex_unlock(&host->mu);
                if (active != 1 || !matches) {
                    tr_json_free(body);
                    tailhttp_send_error(conn, 409, "The virtual display is no longer exclusive.", NULL, false);
                    return;
                }
            }
            tr_json_free(body);

            if (w < 640 || w > (hidpi ? 4096 : 8192) || h < 480 || h > (hidpi ? 4096 : 8192)) {
                tailhttp_send_error(conn, 400, "Invalid display dimensions", NULL, false);
                return;
            }
            int pw = 0, ph = 0;
            float scale = 1.0f;
            compute_virtual_pixels(w, h, hidpi, &pw, &ph, &scale);

            apply_virtual_display_request(host, conn, pw, ph, scale, refresh, false,
                                          422, "Could not apply display mode.");
            return;
        }
    }

    tailhttp_send_error(conn, 404, "Not found", NULL, false);
}
