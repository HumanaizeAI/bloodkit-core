// A peer that vanishes sends no FIN, so only the kernel can end its socket. Loopback, no waiting.
#define _DARWIN_C_SOURCE
#include "bk_net.h"
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <sys/socket.h>

#ifdef __APPLE__
#define IDLE_OPT TCP_KEEPALIVE
#define UNACKED_OPT TCP_RXT_CONNDROPTIME
#define UNACKED_PER_S 1
#else
#define IDLE_OPT TCP_KEEPIDLE
#define UNACKED_OPT TCP_USER_TIMEOUT
#define UNACKED_PER_S 1000
#endif

#define CHECK(ok) do { if (!(ok)) { fprintf(stderr, "net_keepalive:%d: %s\n", __LINE__, #ok); return 1; } } while (0)

static int option(int fd, int level, int name) {
    int value = 0;
    socklen_t len = sizeof(value);
    return getsockopt(fd, level, name, &value, &len) == 0 ? value : -1;
}

int main(void) {
    uint16_t port = 0;
    int listener = bk_net_listen(NULL, 0, 0, &port);
    CHECK(listener >= 0);
    int peer = bk_net_connect(NULL, 0, port);
    int fd = bk_net_accept(listener, 1000);
    CHECK(peer >= 0 && fd >= 0 && bk_net_set_nonblock(fd));

    // Browsers give up on signaling after 20 s without a pong. The server must not be first.
    CHECK(option(fd, SOL_SOCKET, SO_KEEPALIVE) > 0);
    int idle = option(fd, IPPROTO_TCP, IDLE_OPT);
    int interval = option(fd, IPPROTO_TCP, TCP_KEEPINTVL);
    int count = option(fd, IPPROTO_TCP, TCP_KEEPCNT);
    CHECK(idle > 0 && interval > 0 && count > 1);
    CHECK(idle + interval * count > 20 && idle + interval * count <= 30);
    // Keepalive probes pause while sent data waits for an ACK, so that wait needs its own limit.
    int unacked = option(fd, IPPROTO_TCP, UNACKED_OPT) / UNACKED_PER_S;
    CHECK(unacked > 20 && unacked <= 30);

    // A silent peer is not an event, and its next message still arrives.
    uint8_t interest = BK_NET_READ, ready = 0, buf[4];
    CHECK(bk_net_poll_fds(&fd, 1, &interest, 1, 0, &ready, 1) == 0 && ready == 0);
    CHECK(bk_net_try_read(fd, buf, sizeof(buf)) == -1);
    CHECK(bk_net_write_all(peer, (const uint8_t *)"hi", 2) == 1);
    CHECK(bk_net_poll_fds(&fd, 1, &interest, 1, 1000, &ready, 1) == 1 && ready == BK_NET_READ);
    CHECK(bk_net_try_read(fd, buf, sizeof(buf)) == 2);

    // A reset fails the socket as a keepalive timeout does: poll wakes and the read reports it.
    struct linger reset = {1, 0};
    CHECK(setsockopt(peer, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
    bk_net_close(peer);
    CHECK(bk_net_poll_fds(&fd, 1, &interest, 1, 1000, &ready, 1) == 1 && ready == BK_NET_READ);
    CHECK(bk_net_try_read(fd, buf, sizeof(buf)) == -2);
    bk_net_close(fd);
    bk_net_close(listener);
    return 0;
}
