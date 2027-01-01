// Offline test of the inbound DataChannel queue at its limit. It includes the runtime
// source so synthetic SCTP messages reach the real receive callback with no
// external peer, timer or clock.
#include <assert.h>
#include <stdio.h>
#include <poll.h>
#include "bk_webrtc.c"

#define RELIABLE 2
#define LOSSY 4
#define LOST 8 // The bk_webrtc_dc_state bit for a lost reliable message.

static bk_webrtc_session *opened(void) {
    bk_webrtc_session *s = lookup_session(bk_webrtc_create(0, 0, NULL, 0, NULL, 0, 0));
    assert(s);
    s->reliable_sid = RELIABLE;
    s->reliable_open = 1;
    s->lossy_sid = LOSSY;
    s->lossy_open = 1;
    return s;
}

// Deliver messages first..last-1, each carrying its number.
static void receive(bk_webrtc_session *s, uint16_t sid, int first, int last) {
    for (int n = first; n < last; n++) {
        uint8_t *copy = malloc(2);
        assert(copy);
        copy[0] = (uint8_t)(n >> 8);
        copy[1] = (uint8_t)n;
        struct sctp_rcvinfo rcv = {0};
        rcv.rcv_sid = sid;
        rcv.rcv_ppid = htonl(BK_PPID_BINARY);
        union sctp_sockstore addr;
        memset(&addr, 0, sizeof(addr));
        usrsctp_recv_cb(NULL, addr, copy, 2, rcv, MSG_EOR, (void *)(uintptr_t)s->handle);
    }
}

static void expect(bk_webrtc_session *s, int reliable, int first, int last) {
    uint8_t out[BK_DC_MAX_MSG];
    for (int n = first; n < last; n++) {
        uint8_t rel = 9;
        assert(bk_webrtc_recv_dc(s->handle, out, sizeof(out), &rel) == 2);
        assert(rel == reliable && ((out[0] << 8) | out[1]) == n);
    }
}

static void expect_empty(bk_webrtc_session *s, int lost) {
    uint8_t out[BK_DC_MAX_MSG], rel;
    assert(bk_webrtc_recv_dc(s->handle, out, sizeof(out), &rel) == 0);
    assert(!!(bk_webrtc_dc_state(s->handle) & LOST) == lost);
}

static void fragment(bk_webrtc_session *s, uint16_t sid, size_t len, int flags) {
    struct sctp_rcvinfo rcv = {0};
    rcv.rcv_sid = sid;
    rcv.rcv_ppid = htonl(BK_PPID_BINARY);
    union sctp_sockstore addr = {0};
    void *data = calloc(len, 1);
    assert(data);
    usrsctp_recv_cb(NULL, addr, data, len, rcv, flags, (void *)(uintptr_t)s->handle);
}

static int readable(int fd) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int n = poll(&p, 1, 0);
    assert(n >= 0 && (n == 0 || p.revents == POLLIN));
    return n;
}

static void check_tcp_wakeup(void) {
    bk_webrtc_session *s = opened();
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(set_fd_nonblock(pair[0]));
    s->tcp.fd = pair[0];
    s->ice_tcp_active = 1;
    assert(bk_webrtc_tcp_poll_fd(s->handle) == -1);
    s->dtls_ready = 1;
    int fd = bk_webrtc_tcp_poll_fd(s->handle);
    assert(fd >= 0 && !readable(fd));
    const uint8_t frame[2] = {0, 0}; // RFC 4571 null frame
    assert(write(pair[1], frame, sizeof(frame)) == sizeof(frame));
    assert(readable(fd) && "TCP input must wake the host before it polls the transport");
    assert(bk_webrtc_poll_transport(s->handle));
    assert(!readable(fd));
    close(pair[1]);
    assert(bk_webrtc_poll_transport(s->handle));
    assert(!s->ice_tcp_active);
    assert(bk_webrtc_tcp_poll_fd(s->handle) == -1);
    bk_webrtc_destroy(s->handle);
}

static void check_wakeup(void) {
    bk_webrtc_session *s = opened();
    int fd = bk_webrtc_dc_poll_fd(s->handle);
    assert(fd >= 0 && !readable(fd));
    fragment(s, RELIABLE, 1, 0);
    assert(!readable(fd));
    fragment(s, RELIABLE, 1, MSG_EOR);
    assert(readable(fd));
    expect(s, 1, 0, 1);
    assert(!readable(fd));

    // One message remains after the daemon's per-publisher budget.
    receive(s, LOSSY, 0, 65);
    assert(readable(fd));
    expect(s, 0, 0, 64);
    assert(readable(fd));
    expect(s, 0, 64, 65);
    assert(!readable(fd));
    receive(s, RELIABLE, 0, 1);
    assert(readable(fd));
    bk_webrtc_destroy(s->handle);
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);

    // Registration after the callback must also see data already waiting.
    s = opened();
    receive(s, RELIABLE, 0, 1);
    fd = bk_webrtc_dc_poll_fd(s->handle);
    assert(fd >= 0 && readable(fd));
    assert(bk_webrtc_dc_poll_fd(s->handle) == fd);
    expect(s, 1, 0, 1);
    assert(!readable(fd));
    bk_webrtc_destroy(s->handle);
}

int main(void) {
    check_tcp_wakeup();
    check_wakeup();
    // Never deliver the trailing bytes of an oversized partial message as a new one.
    for (int reliable = 0; reliable <= 1; ++reliable) {
        bk_webrtc_session *partial = opened();
        uint16_t sid = reliable ? RELIABLE : LOSSY;
        fragment(partial, sid, BK_DC_MAX_MSG, 0);
        fragment(partial, sid, 1, 0);
        fragment(partial, sid, 2, MSG_EOR);
        expect_empty(partial, reliable);
        if (!reliable) {
            receive(partial, RELIABLE, 7, 8);
            expect(partial, 1, 7, 8);
        }
        bk_webrtc_destroy(partial->handle);
    }
    bk_webrtc_session *single = opened();
    fragment(single, RELIABLE, BK_DC_MAX_MSG + 1, MSG_EOR);
    expect_empty(single, 1);
    bk_webrtc_destroy(single->handle);

    // Start each case part way round the ring so every one of them wraps.
    const int cap = BK_DC_QUEUE_CAP, turn = 50;

    // A full queue is not a loss, and it can be filled again once drained.
    bk_webrtc_session *s = opened();
    receive(s, RELIABLE, 0, turn);
    expect(s, 1, 0, turn);
    receive(s, RELIABLE, 0, cap);
    expect(s, 1, 0, cap);
    expect_empty(s, 0);

    // One more is. Everything before the gap is still read in order, then the loss
    // shows. Nothing after the gap gets in, even though there is room again.
    receive(s, RELIABLE, 0, cap + 1);
    assert(s->inbound_dc.count == (uint32_t)cap);
    assert(!(bk_webrtc_dc_state(s->handle) & LOST));
    expect(s, 1, 0, 10);
    receive(s, RELIABLE, cap + 1, cap + 5);
    expect(s, 1, 10, cap);
    expect_empty(s, 1);
    receive(s, RELIABLE, cap + 5, cap + 6);
    expect_empty(s, 1);
    bk_webrtc_destroy(s->handle);

    // Reliable messages replace the oldest lossy ones and keep both orders.
    s = opened();
    receive(s, RELIABLE, 0, turn);
    expect(s, 1, 0, turn);
    receive(s, RELIABLE, 0, 100);
    receive(s, LOSSY, 500, 505);
    receive(s, RELIABLE, 100, cap - 5);
    receive(s, RELIABLE, cap - 5, cap - 2);
    expect(s, 1, 0, 100);
    expect(s, 0, 503, 505);
    expect(s, 1, 100, cap - 2);
    expect_empty(s, 0);

    // A lossy message that does not fit is dropped, which is not a failure.
    receive(s, RELIABLE, 0, cap);
    receive(s, LOSSY, 500, 501);
    expect(s, 1, 0, cap);
    expect_empty(s, 0);
    bk_webrtc_destroy(s->handle);

    puts("PASS inbound DataChannel overflow never loses a reliable message silently");
    return 0;
}
