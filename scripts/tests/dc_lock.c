// Offline lock-order test: libusrsctp runs its timers, and so its packet output
// callback, with the association locked. A host thread that holds the session
// lock and enters libusrsctp needs that same association lock. The test parks
// the host thread between the two locks until the callback runs, so taking the
// session lock in the callback deadlocks on every run. SCTP time is injected.
#define _DARWIN_C_SOURCE
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <openssl/ssl.h>
#include <usrsctp.h>

typedef int (*output_fn)(void *, void *, size_t, uint8_t, uint8_t);
static void test_init(uint16_t port, output_fn output, void (*debug)(const char *, ...));
static ssize_t test_sendv(struct socket *sock, const void *data, size_t len,
                          struct sockaddr *to, int count, void *info, socklen_t info_len,
                          unsigned int type, int flags);
static void test_conninput(void *addr, const void *data, size_t len, uint8_t ecn);

static int ssl_reads;
static int counted_read(SSL *ssl, void *buf, int len) {
    ssl_reads++;
    return SSL_read(ssl, buf, len);
}

#define SSL_read counted_read
#define usrsctp_init test_init
#define usrsctp_sendv test_sendv
#define usrsctp_conninput test_conninput
#include "../../runtime/c/bk_webrtc.c"
#undef SSL_read
#undef usrsctp_init
#undef usrsctp_sendv
#undef usrsctp_conninput

static output_fn real_output;
static pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static uint64_t gated;       // session whose host thread must stop at the gate
static int host_waiting;     // the host holds the session lock, not SCTP's
static int timer_in_output;  // the timer holds SCTP's lock
static __thread int is_timer;

static int test_output(void *addr, void *buf, size_t len, uint8_t tos, uint8_t df) {
    if (is_timer && (uint64_t)(uintptr_t)addr == gated) {
        pthread_mutex_lock(&gate_mu);
        timer_in_output = 1;
        pthread_cond_broadcast(&gate_cv);
        pthread_mutex_unlock(&gate_mu);
    }
    return real_output(addr, buf, len, tos, df);
}

static void test_init(uint16_t port, output_fn output, void (*debug)(const char *, ...)) {
    real_output = output;
    usrsctp_init_nothreads(port, test_output, debug);
}

static void host_gate(void) {
    pthread_mutex_lock(&gate_mu);
    if (gated && !is_timer) {
        host_waiting = 1;
        pthread_cond_broadcast(&gate_cv);
        while (!timer_in_output) pthread_cond_wait(&gate_cv, &gate_mu);
    }
    pthread_mutex_unlock(&gate_mu);
}

static ssize_t test_sendv(struct socket *sock, const void *data, size_t len,
                          struct sockaddr *to, int count, void *info, socklen_t info_len,
                          unsigned int type, int flags) {
    host_gate();
    return usrsctp_sendv(sock, data, len, to, count, info, info_len, type, flags);
}

static void test_conninput(void *addr, const void *data, size_t len, uint8_t ecn) {
    host_gate();
    usrsctp_conninput(addr, data, len, ecn);
}

static void deadlocked(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: session lock and SCTP association lock deadlocked\n";
    (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(1);
}

static int move_packets(uint64_t from, uint64_t to) {
    uint8_t pkt[BK_MAX_PKT];
    int32_t n;
    int moved = 0;
    while ((n = bk_webrtc_pop_outbound(from, pkt, sizeof(pkt))) > 0) {
        bk_webrtc_feed_datagram(to, pkt, (size_t)n);
        moved++;
    }
    return moved;
}

static void settle(uint64_t a, uint64_t b) {
    while (move_packets(a, b) + move_packets(b, a)) {}
}

static void expect_message(uint64_t id, const char *want) {
    uint8_t got[64], reliable = 0;
    int32_t n = bk_webrtc_recv_dc(id, got, sizeof(got), &reliable);
    assert(n == (int32_t)strlen(want) && !memcmp(got, want, (size_t)n) && reliable);
}

static void send_message(uint64_t id, const char *msg) {
    assert(bk_webrtc_send_dc(id, (const uint8_t *)msg, strlen(msg), 1) == (int32_t)strlen(msg));
}

// Leaves `to` owing a delayed SACK, which only its SCTP timer will send.
static void owe_sack(uint64_t from, uint64_t to) {
    settle(from, to);
    usrsctp_handle_timers(300);
    assert(bk_webrtc_poll_transport(from) && bk_webrtc_poll_transport(to));
    settle(from, to);
    send_message(from, "ping");
    assert(move_packets(from, to));
    expect_message(to, "ping");
    assert(!bk_webrtc_pop_outbound(to, (uint8_t[BK_MAX_PKT]){0}, BK_MAX_PKT));
}

static void *timer_main(void *arg) {
    (void)arg;
    is_timer = 1;
    pthread_mutex_lock(&gate_mu);
    while (!host_waiting) pthread_cond_wait(&gate_cv, &gate_mu);
    pthread_mutex_unlock(&gate_mu);
    usrsctp_handle_timers(300);
    // Without a timer packet the host would stay parked and prove nothing.
    assert(timer_in_output);
    return NULL;
}

static pthread_t start_race(uint64_t id) {
    pthread_t timer;
    gated = id;
    host_waiting = timer_in_output = 0;
    assert(!pthread_create(&timer, NULL, timer_main, NULL));
    return timer;
}

static void end_race(pthread_t timer) {
    assert(!pthread_join(timer, NULL));
    gated = 0;
}

static int readable(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    assert(poll(&p, 1, 0) >= 0 && !(p.revents & ~POLLIN));
    return !!p.revents;
}

static void media_wake(uint64_t a, uint64_t b) {
    uint8_t rtp[] = {128, 111, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 42};
    uint8_t rr[] = {128, 201, 0, 1, 0, 0, 0, 1};
    uint8_t out[BK_MAX_PKT];
    assert(bk_webrtc_send_rtp(a, rtp, sizeof(rtp)) && move_packets(a, b));
    int fd = bk_webrtc_dc_poll_fd(b); // First packet raced registration.
    assert(fd >= 0 && readable(fd));
    assert(bk_webrtc_recv_rtp(b, out, sizeof(out)) == sizeof(rtp) && !readable(fd));
    assert(!bk_webrtc_feed_datagram(b, rtp, sizeof(rtp)) && !readable(fd));

    for (int i = 0; i < 2; i++) {
        assert(bk_webrtc_send_rtcp(a, rr, sizeof(rr)) && move_packets(a, b) && readable(fd));
        rtp[3]++;
        assert(bk_webrtc_send_rtp(a, rtp, sizeof(rtp)) && move_packets(a, b));
        assert(bk_webrtc_recv_rtcp(b, out, sizeof(out)) == sizeof(rr) && readable(fd));
        send_message(a, "data");
        settle(a, b);
        if (i) expect_message(b, "data");
        assert(readable(fd));
        assert(bk_webrtc_recv_rtp(b, out, sizeof(out)) == sizeof(rtp) && readable(fd) == !i);
        if (!i) expect_message(b, "data");
        assert(!readable(fd));
    }
    // An unserviced burst must not keep poll hot or change the FIFO.
    for (int i = 0; i < 65; i++) {
        rtp[3]++;
        assert(bk_webrtc_send_rtp(a, rtp, sizeof(rtp)) && move_packets(a, b));
    }
    assert(readable(fd) && bk_webrtc_poll_transport(b) && !readable(fd));
    assert(!bk_webrtc_recv_rtp(b, out, 1) && !readable(fd));
    for (int i = 64; i >= 0; i--)
        assert(bk_webrtc_recv_rtp(b, out, sizeof(out)) == sizeof(rtp) && out[3] == rtp[3] - i);
}

int main(void) {
    signal(SIGALRM, deadlocked);
    alarm(10); // only bounds a deadlock; no result depends on it

    uint64_t a = bk_webrtc_create(1, 0, NULL, 0, NULL, 0, 0);
    uint64_t b = bk_webrtc_create(0, 0, NULL, 0, NULL, 0, 0);
    assert(a && b);
    uint8_t fp[96];
    int32_t n = bk_webrtc_local_fingerprint(a, fp, sizeof(fp));
    assert(n > 0 && bk_webrtc_set_remote_fingerprint(b, fp, (size_t)n));
    n = bk_webrtc_local_fingerprint(b, fp, sizeof(fp));
    assert(n > 0 && bk_webrtc_set_remote_fingerprint(a, fp, (size_t)n));
    assert(bk_webrtc_enable_sctp(a, 5000, 5000) && bk_webrtc_enable_sctp(b, 5000, 5000));
    assert(bk_webrtc_open_datachannel(a, (const uint8_t *)"_reliable", 9, 1));
    assert(bk_webrtc_dtls_step(a) == 1);
    settle(a, b);
    assert(bk_webrtc_poll_transport(a) && bk_webrtc_poll_transport(b));
    settle(a, b);
    assert((bk_webrtc_dc_state(a) & 3) == 3 && (bk_webrtc_dc_state(b) & 3) == 3);

    // Repeat the host's poll/step pair with no new DTLS input.
    assert(bk_webrtc_poll_transport(b));
    ssl_reads = 0;
    assert(bk_webrtc_dtls_step(b) == 2);
    assert(bk_webrtc_poll_transport(b) && bk_webrtc_dtls_step(b) == 2);
    assert(ssl_reads == 0);

    // A packet made by a timer alone leaves on the next host poll.
    owe_sack(a, b);
    assert(ssl_reads > 0);
    usrsctp_handle_timers(300);
    assert(bk_webrtc_poll_transport(b));
    assert(move_packets(b, a));

    // bk_webrtc_send_dc against a timer.
    owe_sack(a, b);
    pthread_t timer = start_race(b);
    send_message(b, "pong");
    end_race(timer);
    settle(a, b);
    expect_message(a, "pong");

    // An arriving packet against a timer.
    owe_sack(a, b);
    send_message(a, "again");
    timer = start_race(b);
    assert(move_packets(a, b));
    end_race(timer);
    expect_message(b, "again");
    settle(a, b);

    media_wake(a, b);
    bk_webrtc_destroy(a);
    bk_webrtc_destroy(b);
    assert(bk_webrtc_dc_poll_fd(b) < 0);
    puts("dc_lock: ok");
    return 0;
}
