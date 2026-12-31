#pragma once

#include "tr_transfer.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <sys/types.h>
#include "tailhttp/tailhttp.h"

#ifndef TR_MAX_PROBED_FOLDERS
#define TR_MAX_PROBED_FOLDERS   64
#endif
#ifndef TR_MAX_DOWNLOADS
#define TR_MAX_DOWNLOADS        64
#endif

typedef struct {
    bool in_use;
    char key[PATH_MAX];
    int active_count;
    uint64_t expires_at_ms;
} probed_folder_t;

typedef struct {
    char token[65], path[PATH_MAX], name[256];
    dev_t dev;
    ino_t ino;
} tr_download_t;

struct tr_transfer {
    pthread_mutex_t clip_mu;
    pthread_cond_t clip_cv;
    pthread_t clip_thread;
    atomic_bool clip_polling;
    bool monitor_started, monitor_stop, clip_seen;
    uint64_t clip_wake, clip_revision, clip_owner_gen;
    uint8_t *clip_frame;
    size_t clip_frame_len;
    tr_clipboard_event_cb clip_cb;
    void *clip_ctx;
    void (*clip_detach)(struct tr_transfer *t);
    uint8_t *clip_data;
    size_t clip_len;
    char clip_mime[128];
    tr_download_t downloads[TR_MAX_DOWNLOADS];
    size_t download_next;
    pthread_mutex_t mu;
    probed_folder_t probed[TR_MAX_PROBED_FOLDERS];
    char clipboard_dir[PATH_MAX];
};

void tr_transfer_resolve_user_dir(const char *env_override, const char *subdir, char *out, size_t cap);
int tr_transfer_open_temp(const char *dir, char *out_temp_path, size_t out_cap);
bool tr_transfer_publish_file(const char *temp_path, const char *dir, const char *leaf,
                              char *out_path, size_t out_path_cap,
                              char *out_leaf, size_t out_leaf_cap);
void tr_transfer_ensure_staging_dir(char *out, size_t cap);
void tr_transfer_prune_staging(const char *drops_dir, time_t max_age_sec, const char *skip_name);

uint8_t *tr_transfer_encode_clipboard(tr_transfer_t *t, const char *mime,
                                      const uint8_t *data, size_t len, size_t *size);

void tr_transfer_download(tr_transfer_t *t, tailhttp_conn_t *conn, const tailhttp_req_t *req);
