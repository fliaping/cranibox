#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct tr_portal_session tr_portal_session_t;
typedef struct tr_portal_clip tr_portal_clip_t;

typedef struct tr_portal_clip_owner {
    bool seen;
    bool session_is_owner;
    uint32_t mime_mask;
    uint32_t mime_count;
} tr_portal_clip_owner_t;

#ifdef TAILREMOTE_HAS_SDBUS
#include <systemd/sd-bus.h>

typedef struct tr_portal_clip_early {
    const char *session_handle;
    tr_portal_clip_owner_t owner;
} tr_portal_clip_early_t;

#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

typedef struct tr_clip_buf {
    atomic_int refs;
    size_t len;
    uint8_t data[];
} tr_clip_buf_t;

tr_clip_buf_t *tr_portal_clip_buf_new(const uint8_t *data, size_t len);
tr_clip_buf_t *tr_portal_clip_buf_ref(tr_clip_buf_t *b);
void tr_portal_clip_buf_unref(tr_clip_buf_t *b);

bool tr_portal_clipboard_request(sd_bus *bus, const char *session_handle);
sd_bus_slot *tr_portal_clipboard_watch_early(sd_bus *bus, tr_portal_clip_early_t *early);
bool tr_portal_clipboard_parse_owner_msg(sd_bus_message *m, const char *expected_handle,
                                         tr_portal_clip_owner_t *out);
sd_bus_message *tr_portal_clipboard_new_set_selection_msg(sd_bus *bus, const char *session_handle,
                                                          const char *const *mimes, size_t mime_count);
sd_bus_message *tr_portal_clipboard_new_fd_call_msg(sd_bus *bus, const char *session_handle,
                                                    const char *method, const char *mime,
                                                    uint32_t serial);
size_t tr_portal_clipboard_build_mimes(const char *eff_mime, bool has_alt_text,
                                       const char *mimes_out[4], uint32_t *mask_out);
void tr_portal_clipboard_send_write_done_locked(tr_portal_session_t *ps, uint32_t serial, bool success);
void tr_portal_clipboard_abort_async_locked(tr_portal_session_t *ps, uint32_t serial);
void tr_portal_clipboard_init_mono_cond(pthread_cond_t *cv);
struct timespec tr_portal_clipboard_mono_deadline_ms(int ms);
void tr_portal_clipboard_signal_stop_fd(int fd);
void tr_portal_clipboard_reg_add(tr_portal_session_t *ps);
void tr_portal_clipboard_reg_remove(tr_portal_session_t *ps);
tr_portal_session_t *tr_portal_clipboard_reg_acquire(bool (*is_active_fn)(const tr_portal_session_t *));
bool tr_portal_clipboard_attach(tr_portal_session_t *ps, const tr_portal_clip_owner_t *initial_owner,
                                sd_bus_slot **early_slot);
bool tr_portal_clipboard_activate(tr_portal_session_t *ps);
#endif

enum {
    TR_CLIP_MIME_URI_LIST      = 1u << 0,
    TR_CLIP_MIME_TEXT_UTF8     = 1u << 1,
    TR_CLIP_MIME_TEXT_PLAIN    = 1u << 2,
    TR_CLIP_MIME_UTF8_STRING   = 1u << 3,
    TR_CLIP_MIME_IMAGE_PNG     = 1u << 4,
    TR_CLIP_MIME_TEXT_HTML     = 1u << 5,
    TR_CLIP_MIME_PASSWORD_HINT = 1u << 6,
};

void tr_portal_clipboard_notify_closed(tr_portal_session_t *ps);
void tr_portal_clipboard_close(tr_portal_session_t *ps);
void tr_portal_clipboard_destroy(tr_portal_session_t *ps);
int tr_portal_clipboard_read_fd(int fd, size_t max_bytes, int timeout_ms, int stop_fd,
                                uint8_t **data_out, size_t *len_out);
bool tr_portal_clipboard_write_fd(int fd, const uint8_t *data, size_t len, int timeout_ms,
                                  int stop_fd);
int64_t tr_portal_clipboard_mono_ms(void);
bool tr_portal_clipboard_is_text_mime(const char *mime);
uint32_t tr_portal_clipboard_mime_bit(const char *mime);
const char *tr_portal_clipboard_choose_mime(uint32_t mask, const char *hint);
void tr_portal_clipboard_normalize_mime(char *mime_out, size_t mime_cap, const char *chosen);
