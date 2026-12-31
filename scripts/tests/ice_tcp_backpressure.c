// Offline ICE-TCP backpressure test. The peer's socket and the clock are injected,
// so congestion is exact. The host thread drives every session: it must never wait.
#define _DARWIN_C_SOURCE
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <juice/juice.h>
#include <openssl/ssl.h>
#include <srtp2/srtp.h>
#include <usrsctp.h>

#define PEER_FD 1000000 // Never a real descriptor.

static size_t room;             // bytes the peer's socket will still accept
static size_t chunk = SIZE_MAX; // most bytes one send accepts
static int interrupts;          // sends to fail with EINTR first
static uint8_t wire[1 << 20];
static size_t wire_len;
static uint8_t incoming[1024];
static size_t incoming_len;
static uint64_t clock_ms = 1000;
static int closes;
static int peer_gone;

static ssize_t test_send(int fd, const void *data, size_t len, int flags) {
    (void)flags;
    assert(fd == PEER_FD);
    if (peer_gone) return errno = EPIPE, -1;
    if (interrupts && interrupts--) return errno = EINTR, -1;
    if (!room) return errno = EAGAIN, -1;
    size_t n = len < room ? len : room;
    if (n > chunk) n = chunk;
    assert(wire_len + n <= sizeof(wire));
    memcpy(wire + wire_len, data, n);
    wire_len += n;
    room -= n;
    return (ssize_t)n;
}

static ssize_t test_recv(int fd, void *data, size_t len, int flags) {
    (void)flags;
    assert(fd == PEER_FD);
    if (!incoming_len) return errno = EAGAIN, -1;
    size_t n = incoming_len;
    assert(n <= len);
    memcpy(data, incoming, n);
    incoming_len = 0;
    return (ssize_t)n;
}

__attribute__((unused)) static int test_poll(struct pollfd *fds, nfds_t count, int timeout) {
    (void)fds;
    (void)count;
    (void)timeout;
    assert(!"host thread waited for a congested peer");
    return 0;
}

static int test_clock(clockid_t id, struct timespec *out) {
    assert(id == CLOCK_MONOTONIC);
    out->tv_sec = (time_t)(clock_ms / 1000);
    out->tv_nsec = (long)(clock_ms % 1000) * 1000000;
    return 0;
}

static int test_close(int fd) {
    assert(fd == PEER_FD);
    closes++;
    return 0;
}

#define send test_send
#define recv test_recv
#define poll test_poll
#define shutdown(fd, how) ((void)(fd), (void)(how), 0)
#define close test_close
#define clock_gettime test_clock
#include "bk_webrtc.c"

static bk_webrtc_session *s;

static void connect_peer(void) {
    s->tcp.fd = PEER_FD;
    s->ice_tcp_active = 1;
    wire_len = 0;
    chunk = SIZE_MAX;
}

static int send_frame(uint8_t id, size_t len) {
    uint8_t data[BK_MAX_PKT];
    memset(data, id, len);
    pthread_mutex_lock(&s->mu);
    int ok = send_wire_locked(s, data, len);
    pthread_mutex_unlock(&s->mu);
    return ok;
}

// Take one whole frame off the wire and check its boundary and contents.
static size_t expect_frame(size_t at, uint8_t id, size_t len) {
    assert(at + 2 + len <= wire_len);
    assert(read_be16(wire + at) == len);
    for (size_t i = 0; i < len; i++) assert(wire[at + 2 + i] == id);
    return at + 2 + len;
}

static void poll_host(void) {
    assert(bk_webrtc_poll_transport(s->handle));
}

static void partial_writes_keep_frames_whole(void) {
    connect_peer();
    chunk = 7;
    interrupts = 1;
    room = 1; // Stop inside the length prefix.
    assert(send_frame(1, 1200));
    assert(wire_len == 1);
    room = 600; // Stop inside the payload, with another frame behind it.
    assert(send_frame(2, 300));
    assert(wire_len == 601);
    room = SIZE_MAX;
    poll_host();
    size_t at = expect_frame(0, 1, 1200);
    at = expect_frame(at, 2, 300);
    assert(at == wire_len);
}

static void congestion_drops_whole_frames(void) {
    connect_peer();
    room = 500;
    uint8_t kept[256];
    size_t count = 0;
    for (int id = 0; id < 256; id++) {
        // Mixed sizes: a small frame may fit where a large one did not.
        if (send_frame((uint8_t)id, id % 2 ? 1200 : 100)) kept[count++] = (uint8_t)id;
    }
    assert(wire_len == 500 && s->ice_tcp_active);
    assert(count > 1 && count < 256);
    room = SIZE_MAX;
    poll_host();
    assert(wire_len <= 500 + 16384); // Memory held for one peer is bounded.
    size_t at = 0;
    for (size_t i = 0; i < count; i++) at = expect_frame(at, kept[i], kept[i] % 2 ? 1200 : 100);
    assert(at == wire_len);
    assert(send_frame(9, BK_MAX_PKT)); // Sending resumes.
    assert(expect_frame(at, 9, BK_MAX_PKT) == wire_len);
}

static void queue_binding_request(void) {
    uint8_t *msg = incoming + 2;
    memset(incoming, 0, sizeof(incoming));
    msg[1] = 1;
    memcpy(msg + 4, "\x21\x12\xa4\x42", 4);
    msg[21] = 6;
    msg[23] = 9;
    memcpy(msg + 24, "host:peer", 9);
    msg[37] = 8;
    msg[39] = 20;
    msg[3] = 40; // through MESSAGE-INTEGRITY
    unsigned n = 0;
    assert(HMAC(EVP_sha1(), s->tcp.pwd, (int)strlen(s->tcp.pwd), msg, 36, msg + 40, &n) && n == 20);
    incoming[1] = 60;
    incoming_len = 62;
}

// A consent check that cannot be answered yet is lost, like one on a full UDP path.
static void consent_check_survives_congestion(void) {
    connect_peer();
    room = 0;
    while (send_frame(3, 60)) {}
    queue_binding_request();
    poll_host();
    assert(!incoming_len && s->ice_tcp_active);
    room = SIZE_MAX;
    poll_host();
    wire_len = 0;
    queue_binding_request();
    poll_host();
    assert(wire_len == 66 && !memcmp(wire, "\x00\x40\x01\x01", 4));
}

static void stalled_peer_releases_route(void) {
    connect_peer();
    closes = 0;
    room = 10;
    assert(send_frame(4, 1000));
    clock_ms += 29999;
    poll_host();
    assert(s->ice_tcp_active);
    room = 1; // Any progress restarts the limit.
    poll_host();
    clock_ms += 29999;
    poll_host();
    assert(s->ice_tcp_active && wire_len == 11);
    clock_ms += 1;
    poll_host();
    assert(!s->ice_tcp_active && s->tcp.fd == -1 && closes == 1);

    // The next connection starts on a frame boundary, with a fresh limit.
    connect_peer();
    room = 0;
    assert(send_frame(5, 50));
    poll_host();
    assert(s->ice_tcp_active);
    room = SIZE_MAX;
    poll_host();
    assert(expect_frame(0, 5, 50) == wire_len);
    clock_ms += 60000; // An idle peer owes nothing.
    poll_host();
    assert(s->ice_tcp_active);
}

static void broken_peer_releases_route(void) {
    connect_peer();
    closes = 0;
    room = 1;
    assert(send_frame(6, 50));
    peer_gone = 1;
    assert(!send_frame(7, 50));
    poll_host();
    assert(!s->ice_tcp_active && closes == 1);
    peer_gone = 0;
}

int main(void) {
    uint64_t id = bk_webrtc_create(0, 0, NULL, 0, NULL, 0, 0);
    assert(id);
    s = g_sessions[0];
    assert(s && s->handle == id);
    strcpy(s->tcp.ufrag, "host");
    strcpy(s->tcp.pwd, "localfixtureonly1234567890");
    partial_writes_keep_frames_whole();
    congestion_drops_whole_frames();
    consent_check_survives_congestion();
    stalled_peer_releases_route();
    broken_peer_releases_route();
    bk_webrtc_destroy(id);
    puts("PASS congested ICE-TCP never blocks the host, splits a frame or grows without bound");
}
