// Offline lifetime test: libusrsctp delivers events from its timer thread, so
// bk_webrtc_destroy can run between the receive callback finding its session and
// locking it. Gates park each thread at the exact point under test, so every
// interleaving is forced. SCTP time is injected; nothing sleeps.
#define _DARWIN_C_SOURCE
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <usrsctp.h>

static int test_mutex_lock(pthread_mutex_t *mu);
static void test_free(void *ptr);
static void test_close(struct socket *sock);
static ssize_t test_sendv(struct socket *sock, const void *data, size_t len,
                          struct sockaddr *to, int count, void *info, socklen_t info_len,
                          unsigned int type, int flags);

static int init_calls;
#define usrsctp_init(...) (init_calls++, usrsctp_init_nothreads(__VA_ARGS__))
#define usrsctp_close test_close
#define usrsctp_sendv test_sendv
#define pthread_mutex_lock(mu) test_mutex_lock(mu)
#define free(ptr) test_free(ptr)
#include "../../runtime/c/bk_webrtc.c"
#undef usrsctp_init
#undef usrsctp_close
#undef usrsctp_sendv
#undef pthread_mutex_lock
#undef free

static pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static bk_webrtc_session *watched; // The session under test.
static int arrived;                // Threads that have reached a gate.
static int tickets;                // Threads that may leave one.
static int before_lock;            // Callbacks that found the session but have not locked it.
static int freed;
static int closed;
static struct socket *const FAKE_SOCK = (struct socket *)&closed;
static __thread int park_before_lock, park_in_send, announce_lock;

static void arrive(void) {
    pthread_mutex_lock(&gate_mu);
    arrived++;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_mu);
}

static void wait_ticket(void) {
    pthread_mutex_lock(&gate_mu);
    while (!tickets) pthread_cond_wait(&gate_cv, &gate_mu);
    tickets--;
    pthread_mutex_unlock(&gate_mu);
}

static void await_arrivals(int count) {
    pthread_mutex_lock(&gate_mu);
    while (arrived < count) pthread_cond_wait(&gate_cv, &gate_mu);
    pthread_mutex_unlock(&gate_mu);
}

static void give_ticket(void) {
    pthread_mutex_lock(&gate_mu);
    tickets++;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_mu);
}

static void count_before_lock(int change) {
    pthread_mutex_lock(&gate_mu);
    before_lock += change;
    pthread_mutex_unlock(&gate_mu);
}

static int get(const int *counter) {
    pthread_mutex_lock(&gate_mu);
    int value = *counter;
    pthread_mutex_unlock(&gate_mu);
    return value;
}

static void watch(bk_webrtc_session *s) {
    watched = s;
    arrived = tickets = before_lock = freed = closed = 0;
}

static int test_mutex_lock(pthread_mutex_t *mu) {
    if (watched && mu == &watched->mu) {
        if (park_before_lock) {
            park_before_lock = 0;
            count_before_lock(1);
            arrive();
            wait_ticket();
            count_before_lock(-1);
        } else if (announce_lock) {
            announce_lock = 0;
            arrive();
        }
    }
    return pthread_mutex_lock(mu);
}

static void test_free(void *ptr) {
    if (ptr && ptr == watched) {
        if (get(&before_lock)) {
            fputs("FAIL: session freed while a receive callback was about to lock it\n", stderr);
            _exit(1);
        }
        if (watched->inbound_dc.slots) {
            fputs("FAIL: a receive callback used the session after teardown\n", stderr);
            _exit(1);
        }
        pthread_mutex_lock(&gate_mu);
        freed++;
        pthread_mutex_unlock(&gate_mu);
    }
    free(ptr);
}

static void test_close(struct socket *sock) {
    if (sock != FAKE_SOCK) {
        usrsctp_close(sock);
        return;
    }
    pthread_mutex_lock(&gate_mu);
    closed++;
    pthread_mutex_unlock(&gate_mu);
}

static ssize_t test_sendv(struct socket *sock, const void *data, size_t len,
                          struct sockaddr *to, int count, void *info, socklen_t info_len,
                          unsigned int type, int flags) {
    if (sock != FAKE_SOCK) {
        return usrsctp_sendv(sock, data, len, to, count, info, info_len, type, flags);
    }
    if (park_in_send) {
        park_in_send = 0;
        arrive();
        wait_ticket();
    }
    return (ssize_t)len;
}

static void deadlocked(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: teardown and a receive callback deadlocked\n";
    (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(1);
}

static uint64_t create(int is_client) {
    uint64_t id = bk_webrtc_create((uint8_t)is_client, 0, NULL, 0, NULL, 0, 0);
    assert(id);
    return id;
}

static const uint8_t DATA[] = {1, 2, 3};
static const uint8_t OPEN[] = {BK_DCEP_OPEN, 0, 0, 0, 0, 0, 0, 0, 0, 9, 0, 0,
                               '_', 'r', 'e', 'l', 'i', 'a', 'b', 'l', 'e'};

static void receive(uint64_t id, uint32_t ppid, const uint8_t *data, size_t len) {
    void *copy = malloc(len);
    assert(copy);
    memcpy(copy, data, len);
    struct sctp_rcvinfo rcv = {0};
    rcv.rcv_ppid = htonl(ppid);
    union sctp_sockstore addr;
    memset(&addr, 0, sizeof(addr));
    assert(usrsctp_recv_cb(NULL, addr, copy, len, rcv, MSG_EOR, (void *)(uintptr_t)id) == 1);
}

static void *receive_parked(void *arg) {
    park_before_lock = 1;
    receive(*(uint64_t *)arg, BK_PPID_BINARY, DATA, sizeof(DATA));
    return NULL;
}

static void *open_parked(void *arg) {
    park_in_send = 1;
    receive(*(uint64_t *)arg, BK_PPID_DCEP, OPEN, sizeof(OPEN));
    return NULL;
}

static void *destroy_main(void *arg) {
    announce_lock = 1;
    bk_webrtc_destroy(*(uint64_t *)arg);
    return NULL;
}

static pthread_t start(void *(*fn)(void *), uint64_t *id) {
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, fn, id));
    return thread;
}

static void finish(pthread_t thread) { assert(!pthread_join(thread, NULL)); }

// Two callbacks have found the session when it is destroyed.
static void destroy_before_callbacks_lock(void) {
    uint64_t id = create(0), other = create(0);
    int wake = bk_webrtc_dc_poll_fd(id);
    assert(wake >= 0);
    watch(lookup_session(id));
    pthread_t first = start(receive_parked, &id);
    pthread_t second = start(receive_parked, &id);
    await_arrivals(2);

    // A parked callback does not hold up another session's.
    uint8_t out[8], reliable;
    receive(other, BK_PPID_BINARY, DATA, sizeof(DATA));
    assert(bk_webrtc_recv_dc(other, out, sizeof(out), &reliable) == sizeof(DATA));

    bk_webrtc_destroy(id);
    assert(!lookup_session(id));
    assert(fcntl(wake, F_GETFD) == -1 && errno == EBADF);
    give_ticket();
    give_ticket();
    finish(first);
    finish(second);
    assert(get(&freed) == 1);

    // A later event for the old handle finds nothing, and a second destroy is harmless.
    receive(id, BK_PPID_BINARY, DATA, sizeof(DATA));
    bk_webrtc_destroy(id);
    assert(get(&freed) == 1);
    watch(NULL);
    bk_webrtc_destroy(other);
}

// A callback is using the session when it is destroyed. Teardown waits for it.
static void destroy_while_callback_runs(void) {
    uint64_t id = create(0);
    bk_webrtc_session *s = lookup_session(id);
    s->sctp_sock = FAKE_SOCK;
    watch(s);
    pthread_t callback = start(open_parked, &id);
    await_arrivals(1);
    pthread_t destroyer = start(destroy_main, &id);
    await_arrivals(2);
    assert(!lookup_session(id) && !get(&closed) && !get(&freed));
    give_ticket();
    finish(callback);
    finish(destroyer);
    assert(get(&closed) == 1 && get(&freed) == 1);
    watch(NULL);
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

// The peer is gone, so retransmission runs out and SCTP reports the loss.
static void *timer_main(void *arg) {
    (void)arg;
    park_before_lock = 1;
    for (int i = 0; i < 10000 && park_before_lock; i++) usrsctp_handle_timers(1000);
    assert(!park_before_lock); // Otherwise no callback ran and the test proves nothing.
    return NULL;
}

static void exchange_fingerprints(uint64_t a, uint64_t b) {
    uint8_t fp[96];
    int32_t n = bk_webrtc_local_fingerprint(a, fp, sizeof(fp));
    assert(n > 0 && bk_webrtc_set_remote_fingerprint(b, fp, (size_t)n));
    n = bk_webrtc_local_fingerprint(b, fp, sizeof(fp));
    assert(n > 0 && bk_webrtc_set_remote_fingerprint(a, fp, (size_t)n));
}

static void *enable_parked(void *arg) {
    park_before_lock = 1;
    assert(!bk_webrtc_enable_sctp(*(uint64_t *)arg, 0, 0));
    return NULL;
}

// The self-check uses only DTLS-SRTP. An enable that loses to destroy must
// also leave the process-wide SCTP timers unstarted.
static void destroy_before_enable_locks(void) {
    uint64_t a = create(1), b = create(0);
    exchange_fingerprints(a, b);
    assert(bk_webrtc_dtls_step(a) == 1);
    settle(a, b);
    uint8_t rtp[] = {0x80, 111, 0, 1, 0, 0, 3, 192, 1, 2, 3, 4, 0xf8, 0xff, 0xfe};
    uint8_t out[sizeof(rtp)];
    assert(bk_webrtc_send_rtp(a, rtp, sizeof(rtp)) > 0);
    settle(a, b);
    assert(bk_webrtc_recv_rtp(b, out, sizeof(out)) == sizeof(rtp));
    assert(!memcmp(rtp, out, sizeof(rtp)));
    bk_webrtc_destroy(b);
    assert(!bk_webrtc_enable_sctp(b, 0, 0));
    assert(init_calls == 0);

    watch(lookup_session(a));
    pthread_t thread = start(enable_parked, &a);
    await_arrivals(1);
    bk_webrtc_destroy(a);
    give_ticket();
    finish(thread);
    assert(get(&freed) == 1 && init_calls == 0);
    watch(NULL);
}

// The real library makes the callback from its timer, so this also shows that it
// holds no lock there that bk_webrtc_destroy needs to close the socket.
static void destroy_during_timer_callback(void) {
    uint64_t a = create(1), b = create(0);
    exchange_fingerprints(a, b);
    assert(init_calls == 0);
    assert(bk_webrtc_enable_sctp(a, 0, 0) && init_calls == 1);
    assert(bk_webrtc_enable_sctp(a, 5000, 5000) && bk_webrtc_enable_sctp(b, 5000, 5000));
    assert(init_calls == 1);
    assert(bk_webrtc_open_datachannel(a, (const uint8_t *)"_reliable", 9, 1));
    assert(bk_webrtc_dtls_step(a) == 1);
    settle(a, b);
    assert(bk_webrtc_poll_transport(a) && bk_webrtc_poll_transport(b));
    settle(a, b);
    assert((bk_webrtc_dc_state(a) & 3) == 3 && (bk_webrtc_dc_state(b) & 3) == 3);

    bk_webrtc_destroy(b);
    assert(bk_webrtc_send_dc(a, DATA, sizeof(DATA), 1) == sizeof(DATA));
    watch(lookup_session(a));
    pthread_t timer = start(timer_main, NULL);
    await_arrivals(1);
    bk_webrtc_destroy(a);
    give_ticket();
    finish(timer);
    assert(get(&freed) == 1);
    watch(NULL);
}

int main(void) {
    signal(SIGALRM, deadlocked);
    alarm(10); // Only bounds a deadlock; no result depends on it.
    destroy_before_enable_locks();
    destroy_while_callback_runs();
    destroy_before_callbacks_lock();
    destroy_during_timer_callback();
    puts("sctp_teardown: ok");
    return 0;
}
