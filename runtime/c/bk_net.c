#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE // TCP keepalive options on macOS
#include "bk_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// Process-wide, because the ICE-TCP sockets in bk_webrtc.c rely on it on macOS.
static void disable_sigpipe(void) {
    signal(SIGPIPE, SIG_IGN);
}

// End a connection whose peer vanished without a FIN after 30 s. The peer's kernel answers the
// probes, so a client that is connected but silent stays. Browsers stop waiting for a pong
// after 20 s, so this never ends signaling that a browser still trusts.
#define KEEPALIVE_IDLE_S 15
#define KEEPALIVE_INTERVAL_S 5
#define KEEPALIVE_PROBES 3
#define DEAD_PEER_S (KEEPALIVE_IDLE_S + KEEPALIVE_INTERVAL_S * KEEPALIVE_PROBES)

static void detect_dead_peer(int fd) {
    int on = 1, idle = KEEPALIVE_IDLE_S, interval = KEEPALIVE_INTERVAL_S, probes = KEEPALIVE_PROBES;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof(probes));
    // Probes pause while sent data is unacknowledged, so limit that wait too.
#ifdef __APPLE__
    int unacked = DEAD_PEER_S;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &unacked, sizeof(unacked));
#else
    unsigned int unacked = DEAD_PEER_S * 1000u;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &unacked, sizeof(unacked));
#endif
}

static int parse_ipv4(const uint8_t *host_ptr, size_t host_len, struct in_addr *out) {
    char buf[64];
    if (!host_ptr || host_len == 0 || host_len >= sizeof(buf)) {
        return inet_pton(AF_INET, "127.0.0.1", out) == 1 ? 1 : 0;
    }
    memcpy(buf, host_ptr, host_len);
    buf[host_len] = '\0';
    return inet_pton(AF_INET, buf, out) == 1 ? 1 : 0;
}

int32_t bk_net_listen(const uint8_t *host_ptr, size_t host_len, uint16_t port, uint16_t *bound_port) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (!parse_ipv4(host_ptr, host_len, &addr.sin_addr)) {
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    disable_sigpipe();

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 64) != 0) {
        close(fd);
        return -1;
    }
    if (bound_port) {
        socklen_t alen = sizeof(addr);
        if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
            *bound_port = ntohs(addr.sin_port);
        } else {
            *bound_port = port;
        }
    }
    return (int32_t)fd;
}

int32_t bk_net_accept(int32_t listen_fd, int32_t timeout_ms) {
    if (listen_fd < 0) return -2;
    struct pollfd pfd;
    pfd.fd = listen_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr == 0) return -1;
    if (pr < 0) return (errno == EINTR) ? -1 : -2;
    int cfd = accept(listen_fd, NULL, NULL);
    if (cfd < 0) return (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) ? -1 : -2;
    disable_sigpipe();
    detect_dead_peer(cfd);
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return (int32_t)cfd;
}

int32_t bk_net_connect(const uint8_t *host_ptr, size_t host_len, uint16_t port) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (!parse_ipv4(host_ptr, host_len, &addr.sin_addr)) {
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    disable_sigpipe();
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return (int32_t)fd;
}

int32_t bk_net_read(int32_t fd, uint8_t *buf_ptr, size_t buf_len, int32_t timeout_ms) {
    if (fd < 0 || !buf_ptr || buf_len == 0) return -2;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr == 0) return -1;
    if (pr < 0) return (errno == EINTR) ? -1 : -2;
    ssize_t n = recv(fd, buf_ptr, buf_len, 0);
    if (n < 0) return (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) ? -1 : -2;
    return (int32_t)n;
}

int32_t bk_net_raise_fd_limit(uint32_t want) {
    struct rlimit lim;
    if (getrlimit(RLIMIT_NOFILE, &lim) != 0) return 0;
    if (lim.rlim_cur >= want) return 1;
    lim.rlim_cur = lim.rlim_max < want ? lim.rlim_max : want;
    return setrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur >= want ? 1 : 0;
}

int32_t bk_net_set_nonblock(int32_t fd) {
    if (fd < 0) return 0;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return 0;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 ? 1 : 0;
}

int32_t bk_net_try_read(int32_t fd, uint8_t *buf_ptr, size_t buf_len) {
    if (fd < 0 || !buf_ptr || buf_len == 0) return -2;
    ssize_t n = recv(fd, buf_ptr, buf_len, 0);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
            return -1;
        }
        return -2;
    }
    return (int32_t)n;
}

int32_t bk_net_poll_fds(const int32_t *fds, size_t fds_len, const uint8_t *interest, size_t interest_len,
                        int32_t timeout_ms, uint8_t *ready_out, size_t ready_len) {
    if (fds_len == 0) {
        if (timeout_ms > 0) {
            poll(NULL, 0, timeout_ms);
        }
        return 0;
    }
    if (!fds || !interest || !ready_out || interest_len < fds_len || ready_len < fds_len || fds_len > BK_NET_MAX_POLL_FDS) {
        return -1;
    }
    struct pollfd pfds[BK_NET_MAX_POLL_FDS];
    for (size_t i = 0; i < fds_len; i++) {
        pfds[i].fd = fds[i];
        pfds[i].events = 0;
        if (fds[i] >= 0 && (interest[i] & BK_NET_READ)) pfds[i].events |= POLLIN;
        if (fds[i] >= 0 && (interest[i] & BK_NET_WRITE)) pfds[i].events |= POLLOUT;
        pfds[i].revents = 0;
        ready_out[i] = 0;
    }
    int pr = poll(pfds, (nfds_t)fds_len, timeout_ms);
    if (pr < 0) {
        return (errno == EINTR) ? 0 : -1;
    }
    if (pr == 0) return 0;
    int32_t count = 0;
    for (size_t i = 0; i < fds_len; i++) {
        if (pfds[i].revents & POLLIN) ready_out[i] |= BK_NET_READ;
        if (pfds[i].revents & POLLOUT) ready_out[i] |= BK_NET_WRITE;
        // A closed or failed socket is ready for whatever was asked, so the next call reports why.
        if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) ready_out[i] |= interest[i];
        if (ready_out[i]) count++;
    }
    return count;
}

int32_t bk_net_try_write(int32_t fd, const uint8_t *buf_ptr, size_t buf_len) {
    if (fd < 0 || !buf_ptr || buf_len == 0) return -2;
    if (buf_len > INT32_MAX) buf_len = INT32_MAX;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    ssize_t n = send(fd, buf_ptr, buf_len, flags);
    if (n < 0) {
        return (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) ? -1 : -2;
    }
    return n == 0 ? -1 : (int32_t)n;
}

int32_t bk_net_write_all(int32_t fd, const uint8_t *buf_ptr, size_t buf_len) {
    if (fd < 0 || (buf_len > 0 && !buf_ptr)) return 0;
    size_t sent = 0;
    int retries = 0;
    while (sent < buf_len) {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        ssize_t n = send(fd, buf_ptr + sent, buf_len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if ((errno == EAGAIN || errno == EWOULDBLOCK) && retries < 200) {
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                poll(&pfd, 1, 5);
                retries++;
                continue;
            }
            return 0;
        }
        if (n == 0) return 0;
        sent += (size_t)n;
        retries = 0;
    }
    return 1;
}

void bk_net_close(int32_t fd) {
    if (fd >= 0) {
        close(fd);
    }
}

int32_t bk_net_file_is_private(const uint8_t *path_ptr, size_t path_len) {
    if (!path_ptr || path_len == 0 || path_len >= 1024) return 0;
    char path[1024];
    memcpy(path, path_ptr, path_len);
    path[path_len] = '\0';
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    if (!S_ISREG(st.st_mode)) return 0;
    if ((st.st_mode & 0077) != 0) return 0;
    return 1;
}

uint64_t bk_net_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}
