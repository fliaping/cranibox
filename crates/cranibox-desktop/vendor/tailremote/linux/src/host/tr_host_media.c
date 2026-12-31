#include "tr_host_internal.h"
#include "transfer_pacer.h"
#include "capture/tr_cursor_hash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void tr_host_update_limit(tr_session_t *s, uint32_t width, uint32_t height) {
    uint32_t limit = tr_video_limit(s->budget, width, height, (uint16_t)s->fps);
    if (s->max_bitrate_bps == limit) return;
    s->max_bitrate_bps = limit;
    if (s->target_bitrate_bps > limit) s->target_bitrate_bps = limit;
    if (s->rtc) tailrtc_set_bitrate_limits(s->rtc, 300000u, limit);
}

static void on_encoded_packet(const tr_encoded_pkt_t *pkt, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !pkt || !pkt->data || pkt->size == 0) return;
    if (s->enc && tr_encoder_codec(s->enc) != s->codec) return;

    uint32_t rtp_ts = (uint32_t)(((uint64_t)pkt->pts_us * 90ULL) / 1000ULL);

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

void tr_host_media_cursor_shape(tr_session_t *s, uint8_t shape) {
    if (!s || !s->rtc || shape >= TR_CURSOR_SHAPE_COUNT ||
        atomic_load_explicit(&s->cursor_shape, memory_order_relaxed) == shape) return;
    const char *name = tr_cursor_shape_name(shape);
    uint8_t frame[32];
    size_t n = tr_wire_encode_cursor_shape((const uint8_t *)name, strlen(name),
                                           frame, sizeof(frame));
    if (n > 0u && tailrtc_send_datachannel_binary(s->rtc, frame, n) == 0) {
        atomic_store_explicit(&s->cursor_shape, shape, memory_order_relaxed);
    }
}

static void on_capture_frame(const tr_frame_t *frame, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !frame || frame->width == 0 || frame->height == 0) return;
    if (atomic_load(&s->tearing_down) || atomic_load(&s->startup_failed)) return;

    pthread_mutex_lock(&s->media_mu);
    if (frame->source_cap != s->cap || !s->cap || atomic_load(&s->tearing_down) ||
        (frame->hdr && !s->hdr_requested)) {
        pthread_mutex_unlock(&s->media_mu);
        return;
    }
    if (frame->has_cursor_shape) tr_host_media_cursor_shape(s, frame->cursor_shape);
    bool congested = false;
    bool bitrate_updated = false;
    if (atomic_exchange_explicit(&s->pending_bitrate_dirty, false, memory_order_acquire)) {
        uint32_t bitrate_bps = atomic_load_explicit(&s->pending_bitrate_bps, memory_order_relaxed);
        uint32_t cap = s->max_bitrate_bps > 0 ? s->max_bitrate_bps : bitrate_bps;
        uint32_t clamped = bitrate_bps < 300000u ? 300000u : bitrate_bps;
        if (cap > 0 && clamped > cap) {
            clamped = cap;
        }
        uint32_t effective_prev = (cap > 0 && s->target_bitrate_bps > cap) ? cap : s->target_bitrate_bps;
        congested = tr_pacer_bitrate_dropped(effective_prev, clamped);
        s->target_bitrate_bps = clamped;
        bitrate_updated = true;
    }

    int cur_fps = s->fps > 0 ? s->fps : 60;
    uint32_t enc_w = frame->width;
    uint32_t enc_h = frame->height;
    tr_capture_fit_size(frame->width, frame->height, cur_fps,
                        &s->capture_limits, s->max_capture_width, s->max_capture_height,
                        &enc_w, &enc_h);

    if (!s->enc || s->frame_width != enc_w || s->frame_height != enc_h || s->enc_fps != cur_fps || s->hdr != (s->hdr_requested && frame->hdr)) {
        if (s->enc) {
            tr_encoder_destroy(s->enc);
            s->enc = NULL;
        }
        if (s->budget.data_saver) tr_host_update_limit(s, enc_w, enc_h);
        tr_encoder_cfg_t ecfg;
        memset(&ecfg, 0, sizeof(ecfg));
        ecfg.codec = s->codec;
        ecfg.hdr = s->hdr_requested && frame->hdr;
        ecfg.width = enc_w;
        ecfg.height = enc_h;
        ecfg.fps = (uint32_t)cur_fps;
        ecfg.bitrate_bps = s->target_bitrate_bps > 0 ? s->target_bitrate_bps : s->max_bitrate_bps;
        ecfg.h264_profile_idc = 100; /* High profile */
        ecfg.h264_profile_iop = 0;
        ecfg.preferred_render_idx = s->cap ? tr_capture_get_drm_render_idx(s->cap) : 0;

        s->enc = tr_encoder_create(&ecfg, on_encoded_packet, s);
        if (!s->enc && ecfg.hdr) {
            s->hdr_requested = false;
            if (s->cap) tr_capture_set_hdr(s->cap, false);
        }
        if (!s->enc) {
            snprintf(s->last_error, sizeof(s->last_error), "Video encoder initialization failed");
            if (!ecfg.hdr) atomic_store(&s->startup_failed, true);
            pthread_mutex_unlock(&s->media_mu);
            if (congested) {
                tailhttp_pacer_note_congestion();
            }
            return;
        }
        s->hdr = ecfg.hdr;
        s->frame_width = enc_w;
        s->frame_height = enc_h;
        s->enc_fps = cur_fps;
        s->last_content_us = 0;
        const char *bname = tr_encoder_backend_name(s->enc);
        snprintf(s->backend, sizeof(s->backend), "%s", bname ? bname : "sw_h264");
        atomic_store(&s->force_idr, true);
    } else if (bitrate_updated && !s->budget.data_saver) {
        tr_encoder_set_bitrate(s->enc, s->target_bitrate_bps);
    }

    if (!atomic_load(&s->connected)) {
        pthread_mutex_unlock(&s->media_mu);
        return;
    }
    bool idr = atomic_exchange(&s->force_idr, false);
    if (s->budget.data_saver) {
        uint32_t rate = s->target_bitrate_bps;
        if (!frame->settle_step)
            rate = tr_video_frame_rate(&s->last_content_us, (uint64_t)frame->pts_us, (uint32_t)s->enc_fps,
                                       rate, tr_video_motion_limit(s->max_bitrate_bps), idr);
        tr_encoder_set_bitrate(s->enc, rate);
    }
    int enc_rc = tr_encoder_encode(s->enc, frame, idr);
    const char *cur_backend = tr_encoder_backend_name(s->enc);
    if (cur_backend && strcmp(s->backend, cur_backend) != 0) {
        snprintf(s->backend, sizeof(s->backend), "%s", cur_backend);
    }
    if (tr_encoder_codec(s->enc) != s->codec) {
        atomic_store(&s->codec_mismatch, true);
        if (!s->codec_renegotiate_sent && s->rtc) {
            static const char k_reneg[] = "display-configuration-changed";
            if (tailrtc_send_datachannel(s->rtc, k_reneg, sizeof(k_reneg) - 1u) == 0) {
                s->codec_renegotiate_sent = true;
            }
        }
    }
    if (enc_rc != 0) {
        if (frame->is_dmabuf && s->cap) {
            atomic_store(&s->capture_dmabuf, false);
            tr_capture_disable_dmabuf(s->cap);
        } else {
            if (s->hdr && s->cap) {
                s->hdr_requested = false;
                tr_capture_set_hdr(s->cap, false);
            }
            snprintf(s->last_error, sizeof(s->last_error), "Frame encode error");
        }
    } else {
        s->last_error[0] = '\0';
        atomic_store(&s->capture_dmabuf, frame->is_dmabuf);
    }
    pthread_mutex_unlock(&s->media_mu);
    if (congested) {
        tailhttp_pacer_note_congestion();
    }
}

static void on_audio_packet(const uint8_t *opus_data, size_t opus_len,
                            int64_t pts_us, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !opus_data || opus_len == 0) return;
    uint32_t rtp_ts = (uint32_t)(((uint64_t)pts_us * 48ULL) / 1000ULL);
    tailrtc_send_audio_packet(s->rtc, opus_data, opus_len, rtp_ts);
}

static bool clipboard_event(void *ctx, const uint8_t *frame, size_t len, uint64_t revision) {
    tr_host_t *host = ctx;
    bool active = false;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; i++) {
        tr_session_t *s = host->sessions[i];
        if (!s || !atomic_load(&s->connected) || atomic_load(&s->tearing_down)) continue;
        if (atomic_exchange(&s->clipboard_reset, false)) {
            s->clipboard_ready = true;
            s->clipboard_revision = 0;
        }
        if (!s->clipboard_ready) continue;
        active = true;
        if (frame && s->rtc && s->clipboard_revision != revision &&
            tailrtc_send_datachannel_binary(s->rtc, frame, len) >= 0)
            s->clipboard_revision = revision;
    }
    pthread_mutex_unlock(&host->mu);
    return active;
}

static void on_rtc_connected(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || atomic_load(&s->tearing_down)) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    tailrtc_set_media_clock(s->rtc, (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
    atomic_store(&s->connected, true);
    tr_transfer_monitor_clipboard(s->host->transfer, clipboard_event, s->host);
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
    tr_host_sync_sleep_inhibit(s->host);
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
    tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);
    tr_stylus_uinput_close(&s->stylus, in);
    if (in) {
        tr_input_release_all(in);
    }
    if (atomic_load(&s->tearing_down)) return;
    pthread_mutex_lock(&s->host->mu);
    tr_host_refresh_idle_inhibit_locked(s->host);
    pthread_mutex_unlock(&s->host->mu);
    tr_host_sync_sleep_inhibit(s->host);
}

static void request_settle(tr_session_t *s) {
    pthread_mutex_lock(&s->capture_mu);
    if (s->cap) tr_capture_request_settle(s->cap);
    pthread_mutex_unlock(&s->capture_mu);
}

static void on_rtc_request_keyframe(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    atomic_store(&s->force_idr, true);
    request_settle(s);
}

static void on_rtc_target_bitrate(void *userdata, uint32_t bitrate_bps) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    atomic_store_explicit(&s->pending_bitrate_bps, bitrate_bps, memory_order_relaxed);
    atomic_store_explicit(&s->pending_bitrate_dirty, true, memory_order_release);
}

void tr_host_media_on_datachannel_open(tr_session_t *s, const char *label) {
    if (!s || !s->rtc || !label) return;
    if (strcmp(label, "input") == 0) {
        atomic_store(&s->clipboard_reset, true);
        tr_transfer_monitor_clipboard(s->host->transfer, clipboard_event, s->host);
        uint8_t msg[2];
        size_t msg_len = tr_wire_encode_cursor_embedded(false, msg);
        tailrtc_send_datachannel_binary(s->rtc, msg, msg_len);
        atomic_store_explicit(&s->cursor_shape, UINT8_MAX, memory_order_relaxed);
        request_settle(s);
        if (atomic_load(&s->codec_mismatch)) {
            static const char k_reneg[] = "display-configuration-changed";
            pthread_mutex_lock(&s->media_mu);
            if (!s->codec_renegotiate_sent &&
                tailrtc_send_datachannel(s->rtc, k_reneg, sizeof(k_reneg) - 1u) == 0) {
                s->codec_renegotiate_sent = true;
            }
            pthread_mutex_unlock(&s->media_mu);
        }
    }
}

static void on_rtc_datachannel_open(void *userdata, const char *label) {
    tr_host_media_on_datachannel_open((tr_session_t *)userdata, label);
}

void tr_host_media_on_datachannel_message(tr_session_t *s, const uint8_t *data, size_t len) {
    if (!s || !data || len == 0 || atomic_load(&s->tearing_down)) return;

    if (data[0] == TR_WIRE_OP_PEN) {
        tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);
        bool pen_up = false;
        tr_stylus_uinput_handle(&s->stylus, data, len, in, &pen_up);
        if (pen_up) tr_host_focus_request(s);
        return;
    }
    if (data[0] >= TR_WIRE_OP_MOUSE_MOVE && data[0] < TR_WIRE_OP_PEN) {
        tr_wire_input_t frame;
        if (!tr_wire_parse_input(data, len, &frame)) return;
        tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);
        if (!in) return;
        if (frame.op == TR_WIRE_OP_MOUSE_MOVE) {
            tr_wire_seq_t probe = s->pointer_seq;
            if (!tr_wire_seq_accept_move(&probe, frame.u.mouse_move.seq)) return;
            if (!tr_stylus_uinput_leave_proximity(&s->stylus, in, true)) return;
        } else if (frame.op == TR_WIRE_OP_MOUSE_DOWN ||
                   frame.op == TR_WIRE_OP_MOUSE_UP ||
                   frame.op == TR_WIRE_OP_WHEEL ||
                   frame.op == TR_WIRE_OP_MAGNIFY) {
            tr_stylus_uinput_leave_proximity(&s->stylus, in, false);
        }
        bool request_focus = false;
        (void)tr_input_handle_wire(in, &s->pointer_seq, &frame, &request_focus);
        if (request_focus) {
            tr_host_focus_request(s);
        }
        return;
    }

    if (len == 16 && memcmp(data, "request-keyframe", 16) == 0) {
        on_rtc_request_keyframe(s);
        return;
    }
    if (len == 11 && memcmp(data, "video-ready", 11) == 0) {
        return;
    }
}

static void on_rtc_datachannel_message(void *userdata, const uint8_t *data, size_t len) {
    tr_host_media_on_datachannel_message((tr_session_t *)userdata, data, len);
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
    rcfg.tailscale_only = s->tailscale_only;

    return tailrtc_create(&rcfg);
}

tr_capture_t *tr_host_create_capture(tr_session_t *s) {
    tr_capture_t *new_cap = tr_capture_create(s->display_id, s->fps, on_capture_frame, s);
    if (new_cap) {
        tr_capture_set_show_cursor(new_cap, s->show_cursor);
        tr_capture_set_hdr(new_cap, s->hdr_requested);
    }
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
    tr_host_focus_stop(s);
    if (s->startup_started) pthread_join(s->startup_thread, NULL);
    pthread_mutex_lock(&s->media_mu);
    while (s->captures_draining > 0) pthread_cond_wait(&s->capture_idle, &s->media_mu);
    pthread_mutex_unlock(&s->media_mu);
    if (s->audio) {
        tr_audio_stop(s->audio);
        tr_audio_destroy(s->audio);
        s->audio = NULL;
    }
    pthread_mutex_lock(&s->media_mu);
    tr_capture_t *cap = s->cap;
    tr_host_set_capture_locked(s, NULL);
    pthread_mutex_unlock(&s->media_mu);
    if (cap) {
        tr_capture_stop(cap);
    }
    if (s->rtc) {
        tailrtc_destroy(s->rtc);
        s->rtc = NULL;
    }
    tr_stylus_uinput_destroy(&s->stylus, s->input ? s->input : (s->host ? s->host->input : NULL));
    if (s->input) {
        tr_input_set_portal_session(s->input, NULL);
    } else if (s->host && s->host->input) {
        tr_input_release_all(s->host->input);
    }
    if (cap) {
        tr_capture_destroy(cap);
    }
    tr_host_focus_destroy(s);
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
    pthread_cond_destroy(&s->capture_idle);
    pthread_mutex_destroy(&s->capture_mu);
    pthread_mutex_destroy(&s->media_mu);
    free(s);
}
