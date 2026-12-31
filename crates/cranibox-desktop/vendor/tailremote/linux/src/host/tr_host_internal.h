#pragma once

#include "tr_host.h"
#include "direct/tr_direct.h"
#include "tr_capture_fit.h"
#include "../../../shared/video_budget.h"
#include "../../../shared/wire_frames.h"
#include "tr_vdisp_state.h"
#include "tr_audio.h"
#include "tr_capture.h"
#include "capture/tr_portal_session.h"
#include "tr_encoder.h"
#include "tailhttp/tailhttp.h"
#include "tr_input.h"
#include "input/tr_stylus_uinput.h"
#include "tr_json.h"
#include "tr_omarchy.h"
#include "tr_tailscale.h"
#include "mdns/tr_mdns.h"
#include "transfer/tr_transfer.h"
#include "tailrtc.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>

#define TR_MAX_SESSIONS              8
#define TR_MAX_DISPLAYS              16
#define TR_MAX_AUTH_TRACK            64

typedef struct {
    bool active;
    uint64_t id;
    char owner[64];
    char client_id[65];
    bool invalidated;
    bool replaced;
} pending_offer_t;

typedef struct {
    char ip[64];
    int fails;
    uint64_t window_start_ms;
} auth_fail_entry_t;

typedef struct tr_session {
    struct tr_focus_worker *focus;
    bool in_use;
    char id[40];
    char owner[64];
    char client_id[65];
    char peer_ip[64];
    bool tailscale_only;
    char display_id[64];
    char host_ips[8][64];
    size_t host_ip_count;
    bool direct;
    int fps;
    tr_video_budget_t budget;
    uint32_t max_bitrate_bps;
    bool show_cursor;
    bool clipboard_ready;
    atomic_bool clipboard_reset;
    uint64_t clipboard_revision;
    atomic_uchar cursor_shape;
    bool audio_enabled;
    tr_codec_t codec;
    bool hdr_requested;
    bool hdr;
    tr_capture_limits_t capture_limits;
    uint32_t kwin_width, kwin_height;
    uint32_t max_capture_width;
    uint32_t max_capture_height;
    int enc_fps;

    struct tr_host *host;
    tailrtc_t *rtc;
    tr_capture_t *cap;
    tr_encoder_t *enc;
    uint64_t last_content_us;
    tr_audio_t *audio;
    tr_input_t *input;
    tr_wire_seq_t pointer_seq;

    pthread_mutex_t media_mu;
    pthread_mutex_t capture_mu;
    pthread_cond_t capture_idle;
    unsigned captures_draining;
    pthread_t startup_thread;
    bool startup_started;
    bool startup_done;
    atomic_bool startup_failed;
    atomic_bool force_idr;
    atomic_bool connected;
    atomic_bool pacer_active;
    atomic_bool tearing_down;
    atomic_bool capture_dmabuf;
    atomic_bool codec_mismatch;
    atomic_uint_least32_t pending_bitrate_bps;
    atomic_bool pending_bitrate_dirty;
    atomic_uint_fast64_t frames_encoded;
    atomic_uint_fast64_t disconnected_ms;
    uint64_t created_ms;
    double total_encode_sec;
    uint32_t frame_width;
    uint32_t frame_height;
    uint32_t target_bitrate_bps;
    char backend[64];
    char last_error[128];
    bool codec_renegotiate_sent;
    tr_stylus_uinput_t stylus;
} tr_session_t;

static inline void tr_host_set_capture_locked(tr_session_t *s, tr_capture_t *cap) {
    pthread_mutex_lock(&s->capture_mu);
    s->cap = cap;
    pthread_mutex_unlock(&s->capture_mu);
}

struct tr_host_lock;
void tr_host_lock_start(tr_host_t *host);
void tr_host_lock_stop(tr_host_t *host);
void tr_host_handle_unlock(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req);

struct tr_host {
    struct tr_host_lock *lock_watch;
    bool session_locked;
    bool can_unlock;
    unsigned unlock_failures;
    uint64_t unlock_window_ms;
    bool unlock_busy;
    tr_host_config_t cfg;
    bool tailvision;
    char web_dir[PATH_MAX];
    char hostname[128];
    const char *device_type;
    SSL_CTX *tls;
    char device_id[64];
    char host_key[44];
    struct tr_grant *grants;
    struct tr_pair *pair;
    struct tr_pair *denied;
    bool prompt_available;
    bool prompt_locked;
    bool session_inactive;
    char direct_token[65];
    char local_key[65];
    bool local_key_written;
    char url[320];
    tr_vdisp_state_t vdisp;
    bool serve_started;
    bool serve_owned;

    tailhttp_server_t *http;
    tailhttp_server_t *direct_http;
    tr_mdns_t *direct_mdns;
    uint16_t direct_port;
    bool direct_want_enabled;
    char direct_error[192];
    tr_transfer_t *transfer;
    tr_input_t *input;
    tr_ts_status_t ts;
    void *peer_cache;
    tr_omarchy_theme_t omarchy;
    tr_sleep_inhibit_t sleep_inhibit;

    pthread_mutex_t mu;
    pthread_mutex_t direct_ctrl_mu;
    pthread_mutex_t vdisp_mu;
    pthread_mutex_t sleep_inhibit_mu;
    bool stopping;
    uint64_t direct_auth_gen;
    int pending_offers;
    uint64_t next_pending_offer_id;
    pending_offer_t pending_offers_list[TR_MAX_SESSIONS];
    tr_session_t *sessions[TR_MAX_SESSIONS];
    auth_fail_entry_t auth_fails[TR_MAX_AUTH_TRACK];
    char last_session_error[256];

    pthread_t reaper_thread;
    bool reaper_started;
    pthread_mutex_t reaper_mu;
    pthread_cond_t reaper_cv;
    bool reaper_stop;
    bool reaper_wake;
};

/* tr_host.c */
uint64_t tr_host_now_ms(void);
int tr_host_generate_direct_token(char *out, size_t cap);
bool tr_host_is_short_direct_token(const char *token);
bool tr_host_direct_token_matches(const char *candidate, const char *expected);
void tr_host_format_direct_share_url(const char *ip, uint16_t port, const char *token,
                                     char *out, size_t cap);
bool tr_host_refresh_tailscale_state(tr_host_t *host, bool force_query);
void tr_host_refresh_idle_inhibit_locked(tr_host_t *host);
void tr_host_sync_sleep_inhibit(tr_host_t *host);
bool tr_host_detach_session_locked(tr_host_t *host, tr_session_t *s);
void tr_host_wake_reaper(tr_host_t *host);
bool tr_host_update_idle_state_locked(tr_host_t *host);
void tr_host_reap_stale_sessions(tr_host_t *host);
void tr_host_reap_and_unlock(tr_host_t *host);

/* tr_host_http.c */
void tr_host_get_owner(const tr_host_t *host, const tailhttp_req_t *req, bool is_direct_req,
                       char *out, size_t cap);
bool tr_host_is_local_request(const tr_host_t *host, const tailhttp_req_t *req, bool is_direct_req);
tailhttp_server_t *tr_host_start_direct_listener(tr_host_t *host, uint16_t port);
void tr_host_sync_direct_mdns(tr_host_t *host);
int tr_host_start_http(tr_host_t *host);

/* tr_host_status.c */
void tr_host_write_display_json(tr_jb_t *jb, const tr_display_t *d, bool hdr, tr_capture_backend_t backend);
void tr_host_request_update_refresh(tr_host_t *host);
void tr_host_handle_status(tr_host_t *host, tailhttp_conn_t *conn,
                           const tailhttp_req_t *req, bool is_direct_req);
void tr_host_handle_index_html(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req,
                               bool is_direct_req, bool inline_status, const char *extra_headers);
void tr_host_handle_device(tr_host_t *host, tailhttp_conn_t *conn,
                           const tailhttp_req_t *req, bool is_direct_req);
void tr_host_handle_wake(tr_host_t *host, tailhttp_conn_t *conn,
                         const tailhttp_req_t *req, bool is_direct_req, bool local);

/* tr_host_peers.c */
void tr_host_peers_cancel(tr_host_t *host);
void tr_host_peers_stop(tr_host_t *host);
void tr_host_handle_peers(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req);

/* tr_host_media.c */
void tr_host_media_on_datachannel_open(tr_session_t *s, const char *label);
void tr_host_media_on_datachannel_message(tr_session_t *s, const uint8_t *data, size_t len);
tailrtc_t *tr_host_create_rtc(tr_session_t *s);
tr_capture_t *tr_host_create_capture(tr_session_t *s);
void tr_host_start_audio(tr_session_t *s);
void *tr_host_start_media(void *userdata);
void tr_host_teardown_session_resources(tr_session_t *s);

/* tr_host_offer.c */
void tr_host_handle_offer(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req,
                          bool is_direct_req, uint64_t offer_direct_gen);

/* tr_host_sessions.c */
bool tr_host_parse_valid_fps(const tr_jv_t *v, int *out);
bool tr_host_parse_budget(const tr_jv_t *body, bool enabled, tr_video_budget_t *budget);
void tr_host_update_limit(tr_session_t *s, uint32_t width, uint32_t height);
void tr_host_handle_control_state(tr_host_t *host, tailhttp_conn_t *conn,
                                  const tailhttp_req_t *req, bool is_direct_req);
void tr_host_handle_session_routes(tr_host_t *host, tailhttp_conn_t *conn,
                                   const tailhttp_req_t *req, bool is_direct_req);
void tr_host_handle_displays(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req);

/* tr_host_transfer.c */
void tr_host_handle_drop_target(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req);
void tr_host_handle_clipboard(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req);
void tr_host_handle_upload(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req);

void tr_host_media_cursor_shape(tr_session_t *s, uint8_t shape);

void tr_host_focus_start(tr_session_t *s);
void tr_host_focus_request(tr_session_t *s);
void tr_host_focus_stop(tr_session_t *s);
void tr_host_focus_destroy(tr_session_t *s);
