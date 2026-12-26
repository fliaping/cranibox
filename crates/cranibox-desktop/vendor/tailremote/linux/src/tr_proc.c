#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_proc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    TR_PROC_DEFAULT_TIMEOUT_MS = 1500,
    TR_PROC_DEFAULT_MAX_BYTES  = 1024 * 1024,
    TR_PROC_KILL_GRACE_MS      = 50,
};

#if defined(__linux__) && defined(SYS_getdents64)
struct tr_linux_dirent64 {
    uint64_t       d_ino;
    int64_t        d_off;
    unsigned short d_reclen;
    unsigned char  d_type;
    char           d_name[];
};

static bool parse_fd_name(const char *s, int *out) {
    if (!s || s[0] < '0' || s[0] > '9') {
        return false;
    }
    unsigned long v = 0;
    for (const char *p = s; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10UL + (unsigned long)(*p - '0');
        if (v > (unsigned long)INT_MAX) {
            return false;
        }
    }
    *out = (int)v;
    return true;
}
#endif

static int64_t proc_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static int probe_open_fd_upper_bound(void) {
    long upper = 0;
#if defined(__linux__) && defined(SYS_getdents64)
    int dfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        uint64_t buf[512];
        for (;;) {
            long nread = syscall(SYS_getdents64, dfd, buf, sizeof(buf));
            if (nread < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (nread == 0) {
                break;
            }
            for (long pos = 0; pos < nread; ) {
                const struct tr_linux_dirent64 *de =
                    (const struct tr_linux_dirent64 *)((const char *)buf + pos);
                if (de->d_reclen == 0) {
                    break;
                }
                int fd = -1;
                if (parse_fd_name(de->d_name, &fd) && fd != dfd && (long)fd + 1 > upper) {
                    upper = (long)fd + 1;
                }
                pos += de->d_reclen;
            }
        }
        close(dfd);
    }
#endif
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        if (rl.rlim_max != RLIM_INFINITY && (long)rl.rlim_max > upper) {
            upper = (long)rl.rlim_max;
        }
        if (rl.rlim_cur != RLIM_INFINITY && (long)rl.rlim_cur > upper) {
            upper = (long)rl.rlim_cur;
        }
    }
    long sc = sysconf(_SC_OPEN_MAX);
    if (sc > upper) {
        upper = sc;
    }
    if (upper > INT_MAX) {
        upper = INT_MAX;
    }
    return (int)upper;
}

static void close_fds_from_except(int min_fd, int keep_fd, int min_upper_bound) {
    if (min_fd < 0) {
        min_fd = 0;
    }
#if defined(__linux__) && defined(SYS_close_range)
    if (keep_fd < min_fd) {
        if (syscall(SYS_close_range, (unsigned int)min_fd, ~0U, 0U) == 0) {
            return;
        }
    } else {
        bool ok = true;
        if (keep_fd > min_fd) {
            ok = (syscall(SYS_close_range, (unsigned int)min_fd,
                          (unsigned int)(keep_fd - 1), 0U) == 0);
        }
        if (ok && syscall(SYS_close_range, (unsigned int)(keep_fd + 1), ~0U, 0U) == 0) {
            return;
        }
    }
#endif
#if defined(__linux__) && defined(SYS_getdents64)
    int dfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        uint64_t buf[512];
        bool enum_complete = false;
        for (int pass = 0; pass < 16; ++pass) {
            if (pass > 0 && lseek(dfd, 0, SEEK_SET) < 0) {
                break;
            }
            bool closed_any = false;
            bool read_err = false;
            for (;;) {
                long nread = syscall(SYS_getdents64, dfd, buf, sizeof(buf));
                if (nread < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    read_err = true;
                    break;
                }
                if (nread == 0) {
                    break;
                }
                for (long pos = 0; pos < nread; ) {
                    const struct tr_linux_dirent64 *de =
                        (const struct tr_linux_dirent64 *)((const char *)buf + pos);
                    if (de->d_reclen == 0) {
                        read_err = true;
                        break;
                    }
                    int fd = -1;
                    if (parse_fd_name(de->d_name, &fd) &&
                        fd >= min_fd && fd != dfd && fd != keep_fd) {
                        if (close(fd) == 0) {
                            closed_any = true;
                        }
                    }
                    pos += de->d_reclen;
                }
                if (read_err) {
                    break;
                }
            }
            if (read_err) {
                break;
            }
            if (!closed_any) {
                enum_complete = true;
                break;
            }
        }
        close(dfd);
        if (enum_complete) {
            return;
        }
    }
#endif
    long max_fd = (min_upper_bound > 0) ? (long)min_upper_bound : 0;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        if (rl.rlim_max != RLIM_INFINITY && (long)rl.rlim_max > max_fd) {
            max_fd = (long)rl.rlim_max;
        }
        if (rl.rlim_cur != RLIM_INFINITY && (long)rl.rlim_cur > max_fd) {
            max_fd = (long)rl.rlim_cur;
        }
    }
    long sc = sysconf(_SC_OPEN_MAX);
    if (sc > max_fd) {
        max_fd = sc;
    }
    if (max_fd < 65536) {
        max_fd = 65536;
    }
    if (max_fd > INT_MAX) {
        max_fd = INT_MAX;
    }
    for (int fd = min_fd; fd < (int)max_fd; ++fd) {
        if (fd != keep_fd) {
            (void)close(fd);
        }
    }
}

static int lift_fd_above_stdio(int *fd) {
    if (*fd >= 0 && *fd <= 2) {
        int nfd = fcntl(*fd, F_DUPFD_CLOEXEC, 3);
        if (nfd < 0) {
            return -1;
        }
        close(*fd);
        *fd = nfd;
    }
    return 0;
}

void tr_proc_close_fds_from(int min_fd) {
    close_fds_from_except(min_fd, -1, 0);
}

static bool is_exec_non_dir(const char *path) {
    struct stat sb;
    return access(path, X_OK) == 0 && stat(path, &sb) == 0 && !S_ISDIR(sb.st_mode);
}

bool tr_proc_find_in_path(const char *cmd) {
    if (!cmd || !cmd[0]) {
        return false;
    }
    if (strchr(cmd, '/') != NULL) {
        return is_exec_non_dir(cmd);
    }

    const char *path_env = getenv("PATH");
    if (!path_env) {
        return false;
    }

    char full[PATH_MAX];
    const char *p = path_env;
    for (;;) {
        const char *colon = strchr(p, ':');
        const char *dir = p;
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen == 0) {
            dir = ".";
            dlen = 1;
        }
        int n = snprintf(full, sizeof(full), "%.*s/%s", (int)dlen, dir, cmd);
        if (n > 0 && (size_t)n < sizeof(full) && is_exec_non_dir(full)) {
            return true;
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    return false;
}

static void terminate_and_reap(pid_t pid) {
    int status = 0;
    (void)kill(pid, SIGTERM);
    const int64_t grace_deadline = proc_monotonic_ms() + TR_PROC_KILL_GRACE_MS;
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 };
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            return;
        }
        if (proc_monotonic_ms() >= grace_deadline) {
            break;
        }
        nanosleep(&nap, NULL);
    }
    (void)kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

int tr_proc_capture(const char *const *argv,
                    int timeout_ms,
                    size_t max_bytes,
                    bool merge_stderr,
                    char **out_buf,
                    size_t *out_len,
                    int *out_exit_code) {
    if (out_buf) {
        *out_buf = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (!argv || !argv[0] || !argv[0][0]) {
        return -1;
    }

    if (timeout_ms <= 0) {
        timeout_ms = TR_PROC_DEFAULT_TIMEOUT_MS;
    }
    if (max_bytes == 0) {
        max_bytes = TR_PROC_DEFAULT_MAX_BYTES;
    }
    if (max_bytes == SIZE_MAX) {
        errno = EINVAL;
        return -1;
    }

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        return -1;
    }
    if (lift_fd_above_stdio(&pfd[0]) != 0 || lift_fd_above_stdio(&pfd[1]) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    int epfd[2];
    if (pipe2(epfd, O_CLOEXEC) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (lift_fd_above_stdio(&epfd[0]) != 0 || lift_fd_above_stdio(&epfd[1]) != 0) {
        close(epfd[0]);
        close(epfd[1]);
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    int fd_upper = probe_open_fd_upper_bound();

    pid_t pid = fork();
    if (pid < 0) {
        close(epfd[0]);
        close(epfd[1]);
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    if (pid == 0) {
        close(epfd[0]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            if (devnull != STDIN_FILENO) {
                (void)dup2(devnull, STDIN_FILENO);
            }
            if (!merge_stderr && devnull != STDERR_FILENO) {
                (void)dup2(devnull, STDERR_FILENO);
            }
            if (devnull > 2) {
                close(devnull);
            }
        }
        if (dup2(pfd[1], STDOUT_FILENO) < 0) {
            int err = errno ? errno : EIO;
            ssize_t ign = write(epfd[1], &err, sizeof(err));
            (void)ign;
            close(epfd[1]);
            _exit(126);
        }
        if (merge_stderr && dup2(pfd[1], STDERR_FILENO) < 0) {
            int err = errno ? errno : EIO;
            ssize_t ign = write(epfd[1], &err, sizeof(err));
            (void)ign;
            close(epfd[1]);
            _exit(126);
        }
        close_fds_from_except(3, epfd[1], fd_upper);
        execvp(argv[0], (char *const *)argv);
        int err = errno ? errno : ENOENT;
        ssize_t ign = write(epfd[1], &err, sizeof(err));
        (void)ign;
        close(epfd[1]);
        _exit(127);
    }

    close(pfd[1]);
    close(epfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    }

    size_t cap = (max_bytes < 4096) ? (max_bytes + 1) : 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        close(pfd[0]);
        close(epfd[0]);
        terminate_and_reap(pid);
        return -1;
    }

    const int64_t deadline = proc_monotonic_ms() + timeout_ms;
    bool abort_child = false;

    for (;;) {
        int64_t rem = deadline - proc_monotonic_ms();
        if (rem <= 0) {
            abort_child = true;
            break;
        }
        struct pollfd pf = { .fd = pfd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&pf, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            abort_child = true;
            break;
        }
        if (pr == 0) {
            abort_child = true;
            break;
        }
        if (pf.revents & (POLLIN | POLLHUP)) {
            char chunk[4096];
            ssize_t n = read(pfd[0], chunk, sizeof(chunk));
            if (n > 0) {
                if ((size_t)n > max_bytes - len) {
                    abort_child = true;
                    break;
                }
                size_t max_cap = max_bytes + 1;
                size_t need = len + (size_t)n + 1;
                if (need > cap) {
                    size_t ncap = cap;
                    while (ncap < need) {
                        if (ncap > max_cap / 2) {
                            ncap = max_cap;
                            break;
                        }
                        ncap *= 2;
                    }
                    char *nb = (char *)realloc(buf, ncap);
                    if (!nb) {
                        abort_child = true;
                        break;
                    }
                    buf = nb;
                    cap = ncap;
                }
                memcpy(buf + len, chunk, (size_t)n);
                len += (size_t)n;
            } else if (n == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                abort_child = true;
                break;
            }
        } else if (pf.revents & (POLLERR | POLLNVAL)) {
            abort_child = true;
            break;
        }
    }

    close(pfd[0]);

    if (abort_child) {
        close(epfd[0]);
        terminate_and_reap(pid);
        free(buf);
        return -1;
    }

    int status = 0;
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 };
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            break;
        }
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(epfd[0]);
            free(buf);
            return -1;
        }
        if (proc_monotonic_ms() >= deadline) {
            close(epfd[0]);
            terminate_and_reap(pid);
            free(buf);
            return -1;
        }
        nanosleep(&nap, NULL);
    }

    int exec_err = 0;
    ssize_t rn;
    do {
        rn = read(epfd[0], &exec_err, sizeof(exec_err));
    } while (rn < 0 && errno == EINTR);
    close(epfd[0]);

    if (rn == (ssize_t)sizeof(exec_err)) {
        free(buf);
        errno = exec_err;
        return -1;
    }

    if (!WIFEXITED(status)) {
        free(buf);
        return -1;
    }

    buf[len] = '\0';
    if (out_buf) {
        *out_buf = buf;
    } else {
        free(buf);
    }
    if (out_len) {
        *out_len = len;
    }
    if (out_exit_code) {
        *out_exit_code = WEXITSTATUS(status);
    }
    return 0;
}

static char **build_envp(const char *const *extra_env_kv) {
    size_t base_n = 0;
    if (environ) {
        while (environ[base_n]) {
            base_n++;
        }
    }
    size_t extra_n = 0;
    while (extra_env_kv[extra_n]) {
        extra_n++;
    }

    char **envp = (char **)malloc((base_n + extra_n + 1) * sizeof(char *));
    if (!envp) {
        return NULL;
    }

    size_t out_n = 0;
    for (size_t i = 0; i < base_n; ++i) {
        envp[out_n++] = environ[i];
    }

    for (size_t j = 0; j < extra_n; ++j) {
        const char *spec = extra_env_kv[j];
        if (!spec || !spec[0]) {
            continue;
        }
        const char *eq = strchr(spec, '=');
        size_t klen = eq ? (size_t)(eq - spec) : strlen(spec);
        if (klen == 0) {
            continue;
        }

        size_t write_idx = 0;
        for (size_t i = 0; i < out_n; ++i) {
            if (!(strncmp(envp[i], spec, klen) == 0 && envp[i][klen] == '=')) {
                envp[write_idx++] = envp[i];
            }
        }
        out_n = write_idx;

        if (eq != NULL) {
            envp[out_n++] = (char *)spec;
        }
    }

    envp[out_n] = NULL;
    return envp;
}

static const char *envp_lookup(char *const *envp, const char *key) {
    size_t klen = strlen(key);
    for (size_t i = 0; envp[i]; ++i) {
        if (strncmp(envp[i], key, klen) == 0 && envp[i][klen] == '=') {
            return envp[i] + klen + 1;
        }
    }
    return NULL;
}

static void free_candidates(char **cands, size_t count) {
    if (!cands) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(cands[i]);
    }
    free(cands);
}

static char **collect_exec_candidates(const char *cmd, const char *path_env, size_t *out_count) {
    *out_count = 0;
    if (strchr(cmd, '/') != NULL) {
        char **cands = (char **)malloc(sizeof(char *));
        if (!cands) {
            return NULL;
        }
        cands[0] = strdup(cmd);
        if (!cands[0]) {
            free(cands);
            return NULL;
        }
        *out_count = 1;
        return cands;
    }

    if (!path_env) {
        path_env = "/bin:/usr/bin";
    }

    size_t ncomp = 1;
    for (const char *p = path_env; *p; ++p) {
        if (*p == ':') {
            ncomp++;
        }
    }

    char **cands = (char **)calloc(ncomp, sizeof(char *));
    if (!cands) {
        return NULL;
    }

    size_t cmd_len = strlen(cmd);
    size_t count = 0;
    const char *p = path_env;
    for (;;) {
        const char *colon = strchr(p, ':');
        const char *dir = p;
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen == 0) {
            dir = ".";
            dlen = 1;
        }
        char *entry = (char *)malloc(dlen + 1 + cmd_len + 1);
        if (!entry) {
            free_candidates(cands, count);
            return NULL;
        }
        memcpy(entry, dir, dlen);
        entry[dlen] = '/';
        memcpy(entry + dlen + 1, cmd, cmd_len + 1);
        cands[count++] = entry;

        if (!colon) {
            break;
        }
        p = colon + 1;
    }

    *out_count = count;
    return cands;
}

int tr_proc_spawn_detached(const char *const *argv, const char *const *extra_env_kv) {
    if (!argv || !argv[0] || !argv[0][0]) {
        return -1;
    }

    char **envp = NULL;
    char **candidates = NULL;
    size_t cand_count = 0;
    char **sh_argv = NULL;
    if (extra_env_kv && extra_env_kv[0]) {
        envp = build_envp(extra_env_kv);
        if (!envp) {
            return -1;
        }
        candidates = collect_exec_candidates(argv[0], envp_lookup(envp, "PATH"), &cand_count);
        if (!candidates) {
            free(envp);
            return -1;
        }

        size_t argc = 0;
        while (argv[argc]) {
            argc++;
        }
        sh_argv = (char **)malloc((argc + 2) * sizeof(char *));
        if (!sh_argv) {
            free_candidates(candidates, cand_count);
            free(envp);
            return -1;
        }
        sh_argv[0] = (char *)"/bin/sh";
        sh_argv[1] = NULL;
        for (size_t i = 1; i < argc; ++i) {
            sh_argv[i + 1] = (char *)argv[i];
        }
        sh_argv[argc + 1] = NULL;
    }

    int epfd[2];
    if (pipe2(epfd, O_CLOEXEC) != 0) {
        free(sh_argv);
        free_candidates(candidates, cand_count);
        free(envp);
        return -1;
    }
    if (lift_fd_above_stdio(&epfd[0]) != 0 || lift_fd_above_stdio(&epfd[1]) != 0) {
        close(epfd[0]);
        close(epfd[1]);
        free(sh_argv);
        free_candidates(candidates, cand_count);
        free(envp);
        return -1;
    }

    int fd_upper = probe_open_fd_upper_bound();

    pid_t pid = fork();
    if (pid < 0) {
        close(epfd[0]);
        close(epfd[1]);
        free(sh_argv);
        free_candidates(candidates, cand_count);
        free(envp);
        return -1;
    }

    if (pid == 0) {
        close(epfd[0]);
        pid_t gpid = fork();
        if (gpid < 0) {
            int err = errno ? errno : ECHILD;
            ssize_t ign = write(epfd[1], &err, sizeof(err));
            (void)ign;
            _exit(1);
        }
        if (gpid > 0) {
            _exit(0);
        }

        (void)setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            if (dn != STDIN_FILENO) {
                (void)dup2(dn, STDIN_FILENO);
            }
            if (dn != STDOUT_FILENO) {
                (void)dup2(dn, STDOUT_FILENO);
            }
            if (dn != STDERR_FILENO) {
                (void)dup2(dn, STDERR_FILENO);
            }
            if (dn > 2) {
                close(dn);
            }
        }
        close_fds_from_except(3, epfd[1], fd_upper);

        int err = ENOENT;
        if (envp) {
            bool got_eacces = false;
            int last_err = 0;
            for (size_t i = 0; i < cand_count; ++i) {
                execve(candidates[i], (char *const *)argv, envp);
                if (errno == ENOEXEC && sh_argv) {
                    sh_argv[1] = candidates[i];
                    execve("/bin/sh", sh_argv, envp);
                }
                last_err = errno;
                if (last_err == EACCES) {
                    got_eacces = true;
                    continue;
                }
                if (last_err == ENOENT || last_err == ENOTDIR || last_err == ESTALE ||
                    last_err == ENODEV || last_err == ETIMEDOUT || last_err == EISDIR) {
                    continue;
                }
                break;
            }
            err = got_eacces ? EACCES : (last_err ? last_err : ENOENT);
        } else {
            execvp(argv[0], (char *const *)argv);
            err = errno ? errno : ENOENT;
        }
        ssize_t ign = write(epfd[1], &err, sizeof(err));
        (void)ign;
        close(epfd[1]);
        _exit(127);
    }

    free(sh_argv);
    free_candidates(candidates, cand_count);
    free(envp);
    close(epfd[1]);

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}

    int exec_err = 0;
    ssize_t rn;
    do {
        rn = read(epfd[0], &exec_err, sizeof(exec_err));
    } while (rn < 0 && errno == EINTR);
    close(epfd[0]);

    return (WIFEXITED(st) && WEXITSTATUS(st) == 0 && rn == 0) ? 0 : -1;
}
