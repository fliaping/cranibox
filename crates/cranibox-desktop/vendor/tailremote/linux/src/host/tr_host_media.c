#include "tr_host_internal.h"
#include "transfer_pacer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float read_le_f32(const uint8_t *p) {
    uint32_t u = read_le32(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void on_encoded_packet(const tr_encoded_pkt_t *pkt, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !pkt || !pkt->data || pkt->size == 0) return;

    if (s->first_video_pts_us == 0) s->first_video_pts_us = pkt->pts_us;
    int64_t delta_us = pkt->pts_us - s->first_video_pts_us;
    if (delta_us < 0) delta_us = 0;
    uint32_t rtp_ts = (uint32_t)(((uint64_t)delta_us * 90ULL) / 1000ULL);

    tailrtc_video_frame_t vf;
    memset(&vf, 0, sizeof(vf));
    vf.codec = (s->codec == TR_CODEC_HEVC) ? TAILRTC_CODEC_H265 : TAILRTC_CODEC_H264;
    vf.data = pkt->data;
    vf.len = pkt->size;
    vf.is_avcc = 0; /* Annex-B bitstream from tr_encoder */
    vf.rtp_timestamp_90khz = rtp_ts;
    vf.is_keyframe = pkt->is_keyframe ? 1 : 0;

    tailrtc_send_video_frame_ex(s->rtc, &vf);
    atomic_fetch_add(&s->frames_encoded, 1);
    s->total_encode_sec += pkt->encode_ms / 1000.0;
}

static void on_capture_frame(const tr_frame_t *frame, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !frame || frame->width == 0 || frame->height == 0) return;
    if (!atomic_load(&s->connected) || atomic_load(&s->tearing_down)) return;

    pthread_mutex_lock(&s->media_mu);
    int cur_fps = s->fps > 0 ? s->fps : 60;
    uint32_t enc_w = frame->width;
    uint32_t enc_h = frame->height;
    tr_capture_fit_size(frame->width, frame->height, cur_fps,
                        &s->capture_limits, s->max_capture_width, s->max_capture_height,
                        &enc_w, &enc_h);

    if (!s->enc || s->frame_width != enc_w || s->frame_height != enc_h || s->enc_fps != cur_fps) {
        if (s->enc) {
            tr_encoder_destroy(s->enc);
            s->enc = NULL;
        }
        tr_encoder_cfg_t ecfg;
        memset(&ecfg, 0, sizeof(ecfg));
        ecfg.codec = s->codec;
        ecfg.width = enc_w;
        ecfg.height = enc_h;
        ecfg.fps = (uint32_t)cur_fps;
        ecfg.bitrate_bps = s->target_bitrate_bps > 0 ? s->target_bitrate_bps : s->max_bitrate_bps;
        ecfg.h264_profile_idc = 100; /* High profile */
        ecfg.h264_profile_iop = 0;

        s->enc = tr_encoder_create(&ecfg, on_encoded_packet, s);
        if (!s->enc) {
            snprintf(s->last_error, sizeof(s->last_error), "Hardware encoder initialization failed");
            pthread_mutex_unlock(&s->media_mu);
            return;
        }
        s->frame_width = enc_w;
        s->frame_height = enc_h;
        s->enc_fps = cur_fps;
        const char *bname = tr_encoder_backend_name(s->enc);
        snprintf(s->backend, sizeof(s->backend), "%s", bname ? bname : "hw");
        atomic_store(&s->force_idr, true);
    }

    bool idr = atomic_exchange(&s->force_idr, false);
    if (tr_encoder_encode(s->enc, frame, idr) != 0) {
        if (frame->is_dmabuf && s->cap) {
            atomic_store(&s->capture_dmabuf, false);
            tr_capture_disable_dmabuf(s->cap);
        } else {
            snprintf(s->last_error, sizeof(s->last_error), "Frame encode error");
        }
    } else {
        atomic_store(&s->capture_dmabuf, frame->is_dmabuf);
    }
    pthread_mutex_unlock(&s->media_mu);
}

static void on_capture_cursor(const tr_cursor_t *cursor, void *userdata) {
    (void)cursor;
    (void)userdata;
    /* Wayland cursor shape updates can be mapped to CSS cursor-shape JSON messages as needed. */
}

static void on_audio_packet(const uint8_t *opus_data, size_t opus_len,
                            int64_t pts_us, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !opus_data || opus_len == 0) return;
    if (s->first_audio_pts_us == 0) s->first_audio_pts_us = pts_us;
    int64_t delta_us = pts_us - s->first_audio_pts_us;
    if (delta_us < 0) delta_us = 0;
    uint32_t rtp_ts = (uint32_t)(((uint64_t)delta_us * 48ULL) / 1000ULL);
    tailrtc_send_audio_packet(s->rtc, opus_data, opus_len, rtp_ts);
}

static void on_rtc_connected(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || atomic_load(&s->tearing_down)) return;
    atomic_store(&s->connected, true);
    atomic_store(&s->disconnected_ms, 0);
    atomic_store(&s->force_idr, true);
    pthread_mutex_lock(&s->media_mu);
    if (!atomic_load(&s->tearing_down)) {
        if (!atomic_exchange(&s->pacer_active, true)) {
            tailhttp_pacer_session_started();
        }
        if (s->cap) {
            tr_capture_request_settle(s->cap);
        }
    }
    pthread_mutex_unlock(&s->media_mu);
    pthread_mutex_lock(&s->host->mu);
    tr_host_refresh_idle_inhibit_locked(s->host);
    pthread_mutex_unlock(&s->host->mu);
}

static void on_rtc_disconnected(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    atomic_store(&s->connected, false);
    atomic_store(&s->disconnected_ms, tr_host_now_ms());
    pthread_mutex_lock(&s->media_mu);
    if (atomic_exchange(&s->pacer_active, false)) {
        tailhttp_pacer_session_ended();
    }
    pthread_mutex_unlock(&s->media_mu);
    if (atomic_load(&s->tearing_down)) return;
    tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);
    if (in) {
        tr_input_release_all(in);
    }
    pthread_mutex_lock(&s->host->mu);
    tr_host_refresh_idle_inhibit_locked(s->host);
    pthread_mutex_unlock(&s->host->mu);
}

static void on_rtc_request_keyframe(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    atomic_store(&s->force_idr, true);
}

static void on_rtc_target_bitrate(void *userdata, uint32_t bitrate_bps) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    pthread_mutex_lock(&s->media_mu);
    uint32_t cap = s->max_bitrate_bps > 0 ? s->max_bitrate_bps : bitrate_bps;
    uint32_t clamped = bitrate_bps < 300000u ? 300000u : bitrate_bps;
    if (cap > 0 && clamped > cap) {
        clamped = cap;
    }
    uint32_t effective_prev = (cap > 0 && s->target_bitrate_bps > cap) ? cap : s->target_bitrate_bps;
    const bool congested = tr_pacer_bitrate_dropped(effective_prev, clamped);
    s->target_bitrate_bps = clamped;
    if (s->enc) {
        tr_encoder_set_bitrate(s->enc, clamped);
    }
    pthread_mutex_unlock(&s->media_mu);
    if (congested) {
        tailhttp_pacer_note_congestion();
    }
}

static void on_rtc_datachannel_open(void *userdata, const char *label) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !label) return;
    if (strcmp(label, "input") == 0) {
        const char *msg = "{\"type\":\"cursor-embedded\",\"embedded\":false}";
        tailrtc_send_datachannel(s->rtc, msg, strlen(msg));
    }
}

static void handle_json_input(tr_session_t *s, const char *data, size_t len) {
    tr_jv_t *root = tr_json_parse(data, len);
    if (!tr_jv_is_obj(root)) {
        tr_json_free(root);
        return;
    }
    tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);
    const char *type = tr_jv_str(tr_jv_get(root, "type"), "");
    if (strcmp(type, "pointer") == 0 && in) {
        const char *action = tr_jv_str(tr_jv_get(root, "action"), "");
        double x = tr_jv_num(tr_jv_get(root, "x"), 0.5);
        double y = tr_jv_num(tr_jv_get(root, "y"), 0.5);
        uint32_t btn = (uint32_t)tr_jv_i64(tr_jv_get(root, "button"), 0);
        tr_input_mouse_move(in, x, y);
        if (strcmp(action, "down") == 0) tr_input_mouse_button(in, btn, true);
        else if (strcmp(action, "up") == 0) tr_input_mouse_button(in, btn, false);
    } else if (strcmp(type, "wheel") == 0 && in) {
        const tr_jv_t *jx = tr_jv_get(root, "x");
        const tr_jv_t *jy = tr_jv_get(root, "y");
        if (tr_jv_is_num(jx) && tr_jv_is_num(jy)) {
            tr_input_mouse_move(in, tr_jv_num(jx, 0.5), tr_jv_num(jy, 0.5));
        }
        double dx = tr_jv_num(tr_jv_get(root, "dx"), 0.0);
        double dy = tr_jv_num(tr_jv_get(root, "dy"), 0.0);
        tr_input_mouse_wheel(in, dx, dy);
    } else if (strcmp(type, "key") == 0 && in) {
        const char *action = tr_jv_str(tr_jv_get(root, "action"), "");
        const char *code = tr_jv_str(tr_jv_get(root, "code"), "");
        uint8_t mods = (uint8_t)tr_jv_i64(tr_jv_get(root, "modifiers"), 0);
        if (code[0]) {
            tr_input_key(in, code, strcmp(action, "down") == 0, mods);
        }
    }
    tr_json_free(root);
}

static void on_rtc_datachannel_message(void *userdata, const uint8_t *data, size_t len) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !data || len == 0) return;

    /* Binary input frames from web/input-sender.js (opcodes 0x01..0x06) */
    uint8_t op = data[0];
    tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);

    if (op == 0x01 && len == 10 && in) {
        /* BIN_MOUSE_MOVE: [0]=1, [1]=mods, [2..3]=u16 x, [4..5]=u16 y, [6..9]=u32 seq */
        uint32_t seq = read_le32(data + 6);
        if (seq != 0 && s->last_pointer_seq != 0 && (int32_t)(seq - s->last_pointer_seq) <= 0) {
            return;
        }
        s->last_pointer_seq = seq;
        double nx = (double)read_le16(data + 2) / 65535.0;
        double ny = (double)read_le16(data + 4) / 65535.0;
        tr_input_mouse_move(in, nx, ny);
        return;
    }
    if ((op == 0x02 || op == 0x03) && len == 11 && in) {
        /* BIN_MOUSE_DOWN / UP: [0]=2/3, [1]=mods, [2]=button, [3..4]=u16 x, [5..6]=u16 y, [7..10]=u32 seq */
        uint8_t button = data[2];
        double nx = (double)read_le16(data + 3) / 65535.0;
        double ny = (double)read_le16(data + 5) / 65535.0;
        s->last_pointer_seq = read_le32(data + 7);
        tr_input_mouse_move(in, nx, ny);
        tr_input_mouse_button(in, button, op == 0x02);
        return;
    }
    if (op == 0x04 && len == 15 && in) {
        /* BIN_WHEEL: [0]=4, [1]=mods, [2]=flags, [3..4]=u16 x, [5..6]=u16 y, [7..10]=f32 dx, [11..14]=f32 dy */
        uint8_t flags = data[2];
        if (flags & 0x02) {
            double nx = (double)read_le16(data + 3) / 65535.0;
            double ny = (double)read_le16(data + 5) / 65535.0;
            tr_input_mouse_move(in, nx, ny);
        }
        float dx = read_le_f32(data + 7);
        float dy = read_le_f32(data + 11);
        tr_input_mouse_wheel(in, (double)dx, (double)dy);
        return;
    }
    if ((op == 0x05 || op == 0x06) && len >= 5 && in) {
        /* BIN_KEY_DOWN / UP: [0]=5/6, [1]=mods, [2]=repeat, [3]=code_len, [4..]=code */
        uint8_t mods = data[1];
        uint8_t code_len = data[3];
        if ((size_t)4 + code_len <= len) {
            char code[256];
            memcpy(code, data + 4, code_len);
            code[code_len] = '\0';
            tr_input_key(in, code, op == 0x05, mods);
        }
        return;
    }

    /* Plain text control messages */
    if (len == 16 && memcmp(data, "request-keyframe", 16) == 0) {
        atomic_store(&s->force_idr, true);
        pthread_mutex_lock(&s->media_mu);
        if (s->cap) tr_capture_request_settle(s->cap);
        pthread_mutex_unlock(&s->media_mu);
        return;
    }
    if (len == 11 && memcmp(data, "video-ready", 11) == 0) {
        return;
    }

    /* JSON control / input payload */
    if (data[0] == '{') {
        handle_json_input(s, (const char *)data, len);
    }
}

tailrtc_t *tr_host_create_rtc(tr_session_t *s) {
    tailrtc_config_t rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.user_data = s;
    rcfg.on_connected = on_rtc_connected;
    rcfg.on_disconnected = on_rtc_disconnected;
    rcfg.on_request_keyframe = on_rtc_request_keyframe;
    rcfg.on_target_bitrate = on_rtc_target_bitrate;
    rcfg.on_datachannel_open = on_rtc_datachannel_open;
    rcfg.on_datachannel_message = on_rtc_datachannel_message;
    rcfg.max_bitrate_bps = s->max_bitrate_bps;
    rcfg.min_bitrate_bps = 300000u;
    rcfg.mtu = 1200;
    rcfg.tailscale_only = (!s->direct && !s->host->cfg.allow_local_offer) ? 1 : 0;

    return tailrtc_create(&rcfg);
}

tr_capture_t *tr_host_create_capture(tr_session_t *s) {
    tr_capture_t *new_cap = tr_capture_create(s->display_id, s->fps, on_capture_frame, on_capture_cursor, s);
    if (new_cap) tr_capture_set_show_cursor(new_cap, s->show_cursor);
    return new_cap;
}

void tr_host_start_audio(tr_session_t *s) {
    s->audio = tr_audio_create(on_audio_packet, s);
    if (s->audio) tr_audio_start(s->audio);
}

void tr_host_teardown_session_resources(tr_session_t *s) {
    if (!s) return;
    atomic_store(&s->tearing_down, true);
    atomic_store(&s->connected, false);
    if (s->audio) {
        tr_audio_stop(s->audio);
        tr_audio_destroy(s->audio);
        s->audio = NULL;
    }
    pthread_mutex_lock(&s->media_mu);
    tr_capture_t *cap = s->cap;
    s->cap = NULL;
    pthread_mutex_unlock(&s->media_mu);
    if (cap) {
        tr_capture_stop(cap);
        tr_capture_destroy(cap);
    }
    if (s->rtc) {
        tailrtc_destroy(s->rtc);
        s->rtc = NULL;
    }
    if (s->input) {
        tr_input_destroy(s->input);
        s->input = NULL;
    }
    pthread_mutex_lock(&s->media_mu);
    if (atomic_exchange(&s->pacer_active, false)) {
        tailhttp_pacer_session_ended();
    }
    if (s->enc) {
        tr_encoder_destroy(s->enc);
        s->enc = NULL;
    }
    pthread_mutex_unlock(&s->media_mu);
    pthread_mutex_destroy(&s->media_mu);
    free(s);
}
