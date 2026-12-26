#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Close all file descriptors >= min_fd. Async-signal-safe after fork(). */
void tr_proc_close_fds_from(int min_fd);

/* Return true if cmd is an executable non-directory in PATH (or at its path if it contains '/'). */
bool tr_proc_find_in_path(const char *cmd);

/*
 * Run argv[] directly (no shell) and capture stdout (plus stderr if merge_stderr).
 * On normal child exit, writes a NUL-terminated buffer to *out_buf (if non-NULL),
 * byte count to *out_len (if non-NULL), exit status to *out_exit_code (if non-NULL),
 * and returns 0. Returns -1 on spawn error, timeout, max_bytes exceeded, I/O error,
 * or signal termination.
 */
int tr_proc_capture(const char *const *argv,
                    int timeout_ms,
                    size_t max_bytes,
                    bool merge_stderr,
                    char **out_buf,
                    size_t *out_len,
                    int *out_exit_code);

/*
 * Spawn argv[] detached via double-fork + setsid() with /dev/null stdio and closed FDs >= 3.
 * Optional NULL-terminated extra_env_kv entries of "KEY=VAL" set/override environment variables,
 * and entries of "KEY" (without '=') unset them.
 * Returns 0 if exec succeeded, -1 on fork/exec failure.
 */
int tr_proc_spawn_detached(const char *const *argv, const char *const *extra_env_kv);

#ifdef __cplusplus
}
#endif
