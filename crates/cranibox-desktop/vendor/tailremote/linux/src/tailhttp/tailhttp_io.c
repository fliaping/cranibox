#include "tailhttp_request_internal.h"

#include <openssl/err.h>
#include <openssl/ssl.h>

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static bool running(tailhttp_conn_t *conn) {
    return !conn->srv || atomic_load_explicit(&conn->srv->running, memory_order_relaxed);
}

static bool wait_io(tailhttp_conn_t *conn, short events, int64_t deadline) {
    struct pollfd pfd = { .fd = conn->fd, .events = events };
    while (running(conn)) {
        int64_t left = deadline - monotonic_ms();
        if (left <= 0) break;
        int slice = left > TAILHTTP_POLL_SLICE_MS ? TAILHTTP_POLL_SLICE_MS : (int)left;
        int rc = poll(&pfd, 1, slice);
        if (rc < 0 && errno != EINTR) break;
        if (rc > 0) return (pfd.revents & (events | POLLHUP)) != 0;
    }
    return false;
}

static bool wait_tls(tailhttp_conn_t *conn, int rc, int64_t deadline) {
    switch (SSL_get_error(conn->ssl, rc)) {
    case SSL_ERROR_WANT_READ: return wait_io(conn, POLLIN, deadline);
    case SSL_ERROR_WANT_WRITE: return wait_io(conn, POLLOUT, deadline);
    default: return false;
    }
}

static int peek_byte(tailhttp_conn_t *conn, int64_t deadline) {
    unsigned char b;
    while (running(conn)) {
        ssize_t n = recv(conn->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 1) return b;
        if (!n) break;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) break;
        if (!wait_io(conn, POLLIN, deadline)) break;
    }
    return -1;
}

bool tailhttp_negotiate(tailhttp_conn_t *conn) {
    int64_t deadline = monotonic_ms() + TAILHTTP_INITIAL_IDLE_MS;
    int b = peek_byte(conn, deadline);
    if (b < 0) return false;
    if (b != 0x16) return true;
    if (fcntl(conn->fd, F_SETFL, O_NONBLOCK) < 0) return false;
    conn->ssl = SSL_new(conn->srv->tls);
    if (!conn->ssl || SSL_set_fd(conn->ssl, conn->fd) != 1) return false;
    for (;;) {
        ERR_clear_error();
        int rc = SSL_accept(conn->ssl);
        if (rc == 1) return true;
        if (!wait_tls(conn, rc, deadline)) return false;
    }
}

ssize_t tailhttp_tls_write(tailhttp_conn_t *conn, const void *buf, size_t len) {
    int64_t deadline = monotonic_ms() + TAILHTTP_RECV_TIMEOUT_MS;
    for (;;) {
        size_t n;
        ERR_clear_error();
        int rc = SSL_write_ex(conn->ssl, buf, len, &n);
        if (rc == 1) return (ssize_t)n;
        if (!wait_tls(conn, rc, deadline)) {
            errno = EIO;
            return -1;
        }
    }
}

ssize_t tailhttp_recv_interruptible(tailhttp_conn_t *conn, void *buf, size_t len, int timeout_ms) {
    int64_t deadline = monotonic_ms() + timeout_ms;
    while (running(conn)) {
        if (conn->ssl) {
            size_t n;
            ERR_clear_error();
            int rc = SSL_read_ex(conn->ssl, buf, len, &n);
            if (rc == 1) return (ssize_t)n;
            if (!wait_tls(conn, rc, deadline)) break;
        } else {
            ssize_t n = recv(conn->fd, buf, len, MSG_DONTWAIT);
            if (n >= 0) return n;
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) break;
            if (!wait_io(conn, POLLIN, deadline)) break;
        }
    }
    return -1;
}
