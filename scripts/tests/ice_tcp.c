// Offline loopback test. Compile with runtime/c/bk_webrtc.c and the runtime's
// normal include/library paths plus -lz for independent STUN fingerprint checks.
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "bk_webrtc.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <openssl/hmac.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define LOOPBACK "127.0.0.1"
#define ADVERTISED "192.0.2.10"
#define ADDRESS(s) (const uint8_t *)(s), strlen(s)
#define PUBLIC_PORT 39001

typedef struct {
    uint64_t id;
    char user[257], pwd[257];
    uint16_t port;
} pc;

static uint64_t now_ms(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static pc create_pc(const char *ip, int signal_peer) {
    pc p = {0};
    p.id = bk_webrtc_create(0, 1, ADDRESS(ip), NULL, 0, 0);
    assert(p.id);
    p.port = bk_webrtc_enable_ice_tcp(p.id, ADDRESS(ip), 0);
    assert(p.port && p.port == bk_webrtc_enable_ice_tcp(p.id, ADDRESS(ip), 0));
    assert(bk_webrtc_ice_gather(p.id));
    char desc[4097] = {0};
    assert(bk_webrtc_ice_local_sdp(p.id, (uint8_t *)desc, sizeof(desc) - 1) > 0);
    const char *user = strstr(desc, "a=ice-ufrag:"), *pwd = strstr(desc, "a=ice-pwd:");
    assert(user && pwd);
    assert(sscanf(user + 12, "%256s", p.user) == 1);
    assert(sscanf(pwd + 10, "%256s", p.pwd) == 1);
    if (!strcmp(ip, ADVERTISED)) {
        assert(!strncmp(desc, "a=ice-lite\r\n", 12));
        assert(p.port == PUBLIC_PORT && !strstr(desc, "candidate:"));
        uint8_t candidate[1024];
        assert(!bk_webrtc_ice_pop_local_candidate(p.id, candidate, sizeof(candidate)));
    } else {
        assert(!strstr(desc, "a=ice-lite"));
    }
    if (!signal_peer) return p;
    const char *remote = "a=ice-ufrag:peer\r\na=ice-pwd:localfixtureonly1234567890\r\n";
    assert(bk_webrtc_ice_set_remote_sdp(p.id, ADDRESS(remote)));
    if (!strcmp(ip, ADVERTISED)) {
        const char *udp = "a=candidate:1 1 UDP 2122260223 127.0.0.1 9 typ host";
        assert(bk_webrtc_ice_add_remote_candidate(p.id, ADDRESS(udp)));
        assert(bk_webrtc_ice_remote_gathering_done(p.id));
        assert(!bk_webrtc_ice_tcp_active(p.id));
    }
    return p;
}

static int dial(uint16_t port) {
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port) };
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    assert(fd >= 0);
    assert(!setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
    assert(!connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
    return fd;
}

static void put16(uint8_t *p, uint16_t n) {
    p[0] = (uint8_t)(n >> 8);
    p[1] = (uint8_t)n;
}

static uint32_t fingerprint(const uint8_t *p, size_t len) {
    return htonl((uint32_t)crc32(0, p, (uInt)len) ^ 0x5354554e);
}

static void sign_message(const char *pwd, const uint8_t *msg, size_t len, uint8_t *out) {
    unsigned n = 0;
    assert(HMAC(EVP_sha1(), pwd, (int)strlen(pwd), msg, len, out, &n) && n == 20);
}

static size_t binding_with(uint8_t *frame, pc p, const char *remote, uint8_t tx,
                           const uint8_t *extra, size_t extra_len) {
    uint8_t *msg = frame + 2;
    memset(msg, 0, 512);
    msg[1] = 1;
    memcpy(msg + 4, "\x21\x12\xa4\x42", 4);
    memset(msg + 8, tx, 12);
    int n = snprintf((char *)msg + 24, 480, "%s:%s", p.user, remote);
    assert(n > 0 && n < 440);
    put16(msg + 20, 6);
    put16(msg + 22, (uint16_t)n);
    size_t pos = 24 + ((n + 3) & ~3);
    assert(pos + extra_len <= 480);
    if (extra_len) memcpy(msg + pos, extra, extra_len);
    pos += extra_len;
    put16(msg + 2, (uint16_t)(pos + 24 - 20));
    put16(msg + pos, 8);
    put16(msg + pos + 2, 20);
    sign_message(p.pwd, msg, pos, msg + pos + 4);
    pos += 24;
    put16(msg + 2, (uint16_t)(pos + 8 - 20));
    put16(msg + pos, 0x8028);
    put16(msg + pos + 2, 4);
    uint32_t fp = fingerprint(msg, pos);
    memcpy(msg + pos + 4, &fp, 4);
    put16(frame, (uint16_t)(pos + 8));
    return pos + 10;
}

static size_t binding(uint8_t *frame, pc p, const char *remote, uint8_t tx) {
    return binding_with(frame, p, remote, tx, NULL, 0);
}

static void send_bytes(int fd, const uint8_t *data, size_t size) {
    while (size) {
        ssize_t n = send(fd, data, size, 0);
        assert(n > 0);
        data += n;
        size -= (size_t)n;
    }
}

// Poll the real host API until an entire response or an explicit rejection.
static void expect_result(pc p, int fd, uint8_t tx) {
    uint8_t frame[66];
    size_t used = 0;
    uint64_t end = now_ms() + 2000;
    while (used < sizeof(frame)) {
        assert(now_ms() < end);
        assert(bk_webrtc_poll_transport(p.id));
        ssize_t n = recv(fd, frame + used, sizeof(frame) - used, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (!tx) {
            assert(n == 0 || (n < 0 && errno == ECONNRESET));
            return;
        }
        assert(n > 0);
        used += (size_t)n;
    }
    assert(tx && bk_webrtc_ice_tcp_active(p.id));
    assert(!memcmp(frame, "\x00\x40\x01\x01\x00\x2c\x21\x12\xa4\x42", 10));
    for (int i = 10; i < 22; i++) assert(frame[i] == tx);
    assert(!memcmp(frame + 34, "\x00\x08\x00\x14", 4));
    assert(!memcmp(frame + 58, "\x80\x28\x00\x04", 4));
    uint32_t fp = fingerprint(frame + 2, 56);
    assert(!memcmp(frame + 62, &fp, 4));
    frame[5] = 36;
    uint8_t mac[EVP_MAX_MD_SIZE];
    sign_message(p.pwd, frame + 2, 32, mac);
    assert(!memcmp(frame + 38, mac, 20));
}

static void reject(pc p, uint16_t port, const uint8_t *frame, size_t len) {
    int fd = dial(port);
    send_bytes(fd, frame, len);
    expect_result(p, fd, 0);
    close(fd);
}

static void reject_bad_requests(pc p, uint16_t port) {
    uint8_t buf[514];
    const uint8_t dtls[] = {0, 4, 22, 0xfe, 0xfd, 0};
    reject(p, port, dtls, sizeof(dtls));
    const uint8_t huge[] = {0xff, 0xff};
    reject(p, port, huge, sizeof(huge));
    size_t len = binding(buf, p, "peer", 1);
    put16(buf, 20);
    put16(buf + 4, 0);
    reject(p, port, buf, 22);
    len = binding(buf, p, "peer", 1);
    put16(buf + 24, 0xffff);
    reject(p, port, buf, len);
    len = binding(buf, p, "peer", 1);
    buf[len - 1] ^= 1;
    reject(p, port, buf, len);
    len = binding(buf, p, "other", 1);
    reject(p, port, buf, len);
    pc wrong = p;
    strcpy(wrong.pwd, "wrongpassword");
    len = binding(buf, wrong, "peer", 1);
    reject(p, port, buf, len);
    wrong = p;
    strcpy(wrong.user, "unknown");
    len = binding(buf, wrong, "peer", 1);
    reject(p, port, buf, len);
    assert(!bk_webrtc_ice_tcp_active(p.id));
}

static void signal_pc(uint64_t to, uint64_t from) {
    uint8_t sdp[4096], fp[95];
    int32_t n = bk_webrtc_ice_local_sdp(from, sdp, sizeof(sdp));
    assert(n > 0 && bk_webrtc_local_fingerprint(from, fp, sizeof(fp)) == sizeof(fp));
    assert(bk_webrtc_set_remote_fingerprint(to, fp, sizeof(fp)));
    assert(bk_webrtc_ice_set_remote_sdp(to, sdp, (size_t)n));
}

static int trickle(uint64_t to, uint64_t from) {
    uint8_t candidate[1024];
    int32_t n = bk_webrtc_ice_pop_local_candidate(from, candidate, sizeof(candidate));
    return n > 0 && bk_webrtc_ice_add_remote_candidate(to, candidate, (size_t)n);
}

static int dtls_ready(uint64_t id) {
    uint64_t stats[4] = {0};
    assert(bk_webrtc_poll_transport(id));
    assert(bk_webrtc_stats(id, stats, 4));
    return stats[2] != 0;
}

// A peer checks UDP and TCP together, then sends on the pair it nominates. Its TCP check
// can land first, so the host must still follow the peer when its DTLS arrives over UDP.
static void follow_peer_to_udp(void) {
    pc host = create_pc(LOOPBACK, 0), peer = {0};
    peer.id = bk_webrtc_create(1, 1, ADDRESS(LOOPBACK), NULL, 0, 0);
    assert(peer.id);
    signal_pc(host.id, peer.id);
    signal_pc(peer.id, host.id);
    char sdp[4097] = {0};
    assert(bk_webrtc_ice_local_sdp(peer.id, (uint8_t *)sdp, sizeof(sdp) - 1) > 0);
    const char *user = strstr(sdp, "a=ice-ufrag:");
    assert(user && sscanf(user + 12, "%256s", peer.user) == 1);

    // The peer has not gathered, so no UDP check can precede this one.
    uint8_t buf[514];
    int fd = dial(host.port);
    send_bytes(fd, buf, binding(buf, host, peer.user, 9));
    expect_result(host, fd, 9);

    assert(bk_webrtc_ice_gather(peer.id));
    uint64_t end = now_ms() + 5000;
    for (;;) {
        // Poll both sides on every iteration so either can retransmit.
        int host_ready = dtls_ready(host.id);
        int peer_ready = dtls_ready(peer.id);
        if (host_ready && peer_ready) break;
        assert(now_ms() < end && "host ignored DTLS on the UDP pair its peer nominated");
        while (trickle(peer.id, host.id) || trickle(host.id, peer.id)) {}
    }
    assert(!bk_webrtc_ice_tcp_active(host.id));
    close(fd);
    bk_webrtc_destroy(peer.id);
    bk_webrtc_destroy(host.id);
}

// No gathering or sockets. Exercise the checklist before connectivity checks start.
static void test_trickle_address_family(void) {
    const char *remote = "a=ice-ufrag:peer\r\na=ice-pwd:localfixtureonly1234567890\r\n";
    const char *v6 = "a=candidate:1 1 udp 2122260223 ::1 5000 typ host";
    const char *v4 = "a=candidate:2 1 UDP 2122260223 127.0.0.1 5001 typ host";
    uint64_t ipv4 = bk_webrtc_create(0, 1, ADDRESS(LOOPBACK), NULL, 0, 0);
    uint64_t ipv6 = bk_webrtc_create(0, 1, ADDRESS("::1"), NULL, 0, 0);
    assert(ipv4 && ipv6);
    assert(bk_webrtc_ice_set_remote_sdp(ipv4, ADDRESS(remote)));
    assert(bk_webrtc_ice_set_remote_sdp(ipv6, ADDRESS(remote)));
    assert(!bk_webrtc_ice_add_remote_candidate(ipv4, ADDRESS(v6)));
    assert(bk_webrtc_ice_add_remote_candidate(ipv4, ADDRESS(v4)));
    assert(bk_webrtc_ice_add_remote_candidate(ipv6, ADDRESS(v6)));
    bk_webrtc_destroy(ipv6);
    bk_webrtc_destroy(ipv4);
}

// An answerer receives the offer before it gathers, like the publisher connection.
static pc answer_over_udp(int *fd) {
    pc p = {0};
    p.id = bk_webrtc_create(0, 1, ADDRESS(LOOPBACK), NULL, 0, 0);
    assert(p.id);
    const char *offer = "a=ice-ufrag:peer\r\na=ice-pwd:localfixtureonly1234567890\r\n";
    assert(bk_webrtc_ice_set_remote_sdp(p.id, ADDRESS(offer)));
    assert(bk_webrtc_ice_gather(p.id));
    char desc[4097] = {0}, candidate[1024] = {0};
    assert(bk_webrtc_ice_local_sdp(p.id, (uint8_t *)desc, sizeof(desc) - 1) > 0);
    const char *user = strstr(desc, "a=ice-ufrag:"), *pwd = strstr(desc, "a=ice-pwd:");
    assert(user && sscanf(user + 12, "%256s", p.user) == 1);
    assert(pwd && sscanf(pwd + 10, "%256s", p.pwd) == 1);
    assert(bk_webrtc_ice_pop_local_candidate(p.id, (uint8_t *)candidate, sizeof(candidate) - 1) > 0);
    assert(sscanf(candidate, "a=candidate:%*s 1 UDP %*s " LOOPBACK " %hu", &p.port) == 1);

    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(p.port) };
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    *fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(*fd >= 0 && !connect(*fd, (struct sockaddr *)&addr, sizeof(addr)));
    return p;
}

// Send the offerer's check. Return the type of the next STUN message from the host.
static int check_as_offerer(pc p, int fd, uint8_t tx, uint8_t tiebreaker) {
    uint8_t controlling[12] = {0x80, 0x2a, 0, 8}, frame[514], reply[1500];
    memset(controlling + 4, tiebreaker, 8);
    size_t n = binding_with(frame, p, "peer", tx, controlling, sizeof(controlling));
    assert(send(fd, frame + 2, n - 2, 0) == (ssize_t)(n - 2));
    struct pollfd ready = { .fd = fd, .events = POLLIN };
    assert(poll(&ready, 1, 2000) == 1 && "host dropped the offerer's check");
    assert(recv(fd, reply, sizeof(reply), 0) >= 20);
    return reply[0] << 8 | reply[1];
}

// The offerer controls. A host that also claims control rejects a low tiebreaker with
// 487 and silently drops a high one. Either way the peer waits to check again.
static void test_answerer_is_controlled(void) {
    for (int tiebreaker = 0; tiebreaker <= 0xff; tiebreaker += 0xff) {
        int fd;
        pc host = answer_over_udp(&fd);
        assert(check_as_offerer(host, fd, 1, (uint8_t)tiebreaker) == 0x0101);
        close(fd);
        bk_webrtc_destroy(host.id);
    }
}

// Peers such as Pion drop a packet larger than their MTU, on TCP as well as UDP.
static void test_dtls_packets_fit_mtu(void) {
    uint64_t peer[2] = {bk_webrtc_create(1, 0, NULL, 0, NULL, 0, 0),
                        bk_webrtc_create(0, 0, NULL, 0, NULL, 0, 0)};
    assert(peer[0] && peer[1]);
    for (int i = 0; i < 2; i++) {
        uint8_t fp[96];
        int n = bk_webrtc_local_fingerprint(peer[i], fp, sizeof(fp));
        assert(n > 0 && bk_webrtc_set_remote_fingerprint(peer[!i], fp, (size_t)n));
    }
    int ready = 0;
    for (int turn = 0; turn < 20 && ready != 3; turn++) {
        int i = turn % 2, n;
        int state = bk_webrtc_dtls_step(peer[i]);
        assert(state);
        if (state == 2) ready |= 1 << i;
        uint8_t packet[4096];
        while ((n = bk_webrtc_pop_outbound(peer[i], packet, sizeof(packet))) > 0) {
            assert(n <= 1200);
            assert(bk_webrtc_feed_datagram(peer[!i], packet, (size_t)n));
        }
    }
    assert(ready == 3);
    bk_webrtc_destroy(peer[0]);
    bk_webrtc_destroy(peer[1]);
}

int main(void) {
    unsetenv("BLOODKIT_TCP_LISTEN_PORT");
    unsetenv("BLOODKIT_TCP_PUBLIC_IP");
    unsetenv("BLOODKIT_TCP_PUBLIC_PORT");
    test_trickle_address_family();
    test_dtls_packets_fit_mtu();
    test_answerer_is_controlled();
    pc local = create_pc(LOOPBACK, 1);
    reject_bad_requests(local, local.port);
    uint8_t buf[1028];
    size_t n = binding(buf, local, "peer", 1);
    int fd = dial(local.port);
    send_bytes(fd, buf, n);
    expect_result(local, fd, 1);
    close(fd);
    uint16_t port = local.port;
    bk_webrtc_destroy(local.id);
    follow_peer_to_udp();

    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%u", port);
    assert(!setenv("BLOODKIT_TCP_LISTEN_PORT", portstr, 1));
    assert(!bk_webrtc_create(0, 1, ADDRESS(ADVERTISED), NULL, 0, 0));
    assert(!setenv("BLOODKIT_TCP_PUBLIC_IP", ADVERTISED, 1));
    assert(!setenv("BLOODKIT_TCP_PUBLIC_PORT", "65536", 1));
    assert(!bk_webrtc_create(0, 1, ADDRESS(ADVERTISED), NULL, 0, 0));
    assert(!setenv("BLOODKIT_TCP_PUBLIC_PORT", "39001", 1));
    pc a = create_pc(ADVERTISED, 1), b = create_pc(ADVERTISED, 1);
    assert(strcmp(a.user, b.user));
    int slow = dial(port);
    send_bytes(slow, (const uint8_t *)"\0", 1);
    reject_bad_requests(a, port);

    int fa = dial(port), fb = dial(port);
    n = binding(buf, a, "peer", 2);
    send_bytes(fa, buf, 1);
    assert(bk_webrtc_poll_transport(b.id));
    send_bytes(fa, buf + 1, 24);
    assert(bk_webrtc_poll_transport(a.id));
    assert(!bk_webrtc_ice_tcp_active(a.id));
    uint8_t other[514];
    size_t m = binding(other, b, "peer", 3);
    send_bytes(fb, other, m);
    assert(bk_webrtc_poll_transport(a.id));
    expect_result(b, fb, 3);
    assert(!bk_webrtc_ice_tcp_active(a.id));
    m = binding(buf + n, a, "peer", 4);
    send_bytes(fa, buf + 25, n + m - 25);
    expect_result(a, fa, 2);
    expect_result(a, fa, 4);

    // A second valid socket cannot replace an established transport.
    reject(a, port, buf, n);
    send_bytes(fa, buf + n, m);
    expect_result(a, fa, 4);
    // A request for another session on this stream cannot cross routes.
    send_bytes(fa, other, binding(other, b, "peer", 5));
    expect_result(a, fa, 0);
    assert(!bk_webrtc_ice_tcp_active(a.id));
    close(fa);
    bk_webrtc_destroy(a.id);
    reject(b, port, buf, n);
    send_bytes(fb, other, binding(other, b, "peer", 6));
    expect_result(b, fb, 6);
    close(fb);
    bk_webrtc_destroy(b.id);
    // The listener closes on destroy. Wait for its FIN to reach the peer,
    // then still require orderly EOF rather than a timeout or a reset.
    struct pollfd closing = { .fd = slow, .events = POLLIN };
    assert(poll(&closing, 1, 2000) == 1);
    assert(recv(slow, buf, 1, MSG_DONTWAIT) == 0);
    close(slow);
    // A signed check may precede the answer. An incompatible answer must
    // release that route before the signaled peer connects.
    pc fresh = create_pc(ADVERTISED, 0);
    fd = dial(port);
    n = binding(buf, fresh, "early", 7);
    send_bytes(fd, buf, n);
    expect_result(fresh, fd, 7);
    const char *answer = "a=ice-ufrag:late\r\na=ice-pwd:localfixtureonly1234567890\r\n";
    assert(bk_webrtc_ice_set_remote_sdp(fresh.id, ADDRESS(answer)));
    expect_result(fresh, fd, 0);
    assert(!bk_webrtc_ice_tcp_active(fresh.id));
    close(fd);
    reject(fresh, port, buf, n);
    fd = dial(port);
    n = binding(buf, fresh, "late", 8);
    send_bytes(fd, buf, n);
    expect_result(fresh, fd, 8);
    close(fd);
    bk_webrtc_destroy(fresh.id);
    puts("PASS authenticated private and shared ICE-TCP loopback, and UDP nominated after TCP");
    return 0;
}
