#define _POSIX_C_SOURCE 200809L
#include "bk_webrtc.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <juice/juice.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/srtp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <srtp2/srtp.h>
#include <usrsctp.h>

#define BK_MAX_SESSIONS 128
#define BK_QUEUE_CAP 128
#define BK_MAX_PKT 4096
#define BK_DC_QUEUE_CAP 128
#define BK_DC_MAX_MSG 16384
#define BK_TCP_BUF_CAP 16384

#define BK_PPID_DCEP 50u
#define BK_PPID_STRING 51u
#define BK_PPID_BINARY 53u
#define BK_PPID_STRING_EMPTY 56u
#define BK_PPID_BINARY_EMPTY 57u

#define BK_DCEP_ACK 0x02u
#define BK_DCEP_OPEN 0x03u

typedef struct bk_pkt_slot {
    uint16_t len;
    uint8_t data[BK_MAX_PKT];
} bk_pkt_slot;

typedef struct bk_pkt_queue {
    bk_pkt_slot slots[BK_QUEUE_CAP];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint8_t pending; // Unacknowledged wake for an inbound media burst.
} bk_pkt_queue;

typedef struct bk_dc_slot {
    uint8_t reliable;
    uint16_t len;
    uint8_t data[BK_DC_MAX_MSG];
} bk_dc_slot;

typedef struct bk_dc_queue {
    bk_dc_slot *slots;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint8_t lost; // A reliable message had no slot. Nothing is accepted after that gap.
} bk_dc_queue;

// One SCTP packet waiting for its DTLS record.
typedef struct bk_sctp_pkt {
    struct bk_sctp_pkt *next;
    size_t len;
    uint8_t data[];
} bk_sctp_pkt;

typedef struct bk_pending_dc {
    uint8_t pending;
    uint8_t reliable;
    char label[64];
} bk_pending_dc;

#define BK_ICE_ATTR_CAP 257
#define BK_TCP_HANDSHAKE_MS 5000
// Give up on a peer that accepts nothing for as long as RFC 7675 consent lasts.
#define BK_TCP_STALL_MS 30000

typedef struct bk_tcp_proxy {
    uint16_t listen_port;
    uint16_t public_port;
    struct in_addr public_ip;
} bk_tcp_proxy;

// The listener owns incomplete frames. A route owns one authenticated socket
// until its session disconnects. Only the owning session drives DTLS and media.
typedef struct bk_tcp_pending {
    int fd;
    struct sockaddr_in peer;
    uint64_t deadline;
    size_t len;
    uint8_t data[2 + BK_MAX_PKT];
} bk_tcp_pending;

typedef struct bk_tcp_route {
    struct bk_tcp_route *next;
    char ufrag[BK_ICE_ATTR_CAP];
    char pwd[BK_ICE_ATTR_CAP];
    char remote[BK_ICE_ATTR_CAP];
    int fd;
    struct sockaddr_in peer;
    uint8_t transaction[12];
} bk_tcp_route;

typedef struct bk_tcp_listener {
    int fd;
    uint16_t port;
    bk_tcp_route *routes;
    size_t capacity;
    bk_tcp_pending pending[];
} bk_tcp_listener;

// Lock order is session then listener. No callbacks or writes under this lock.
static pthread_mutex_t g_tcp_mu = PTHREAD_MUTEX_INITIALIZER;
static bk_tcp_listener *g_shared_listener;

typedef struct bk_webrtc_session {
    uint64_t handle;
    pthread_mutex_t mu;
    uint32_t refs; // guarded by g_table_mu: one for the table, one per acquire_session
    int in_use;
    uint8_t is_client;
    uint8_t use_ice;
    uint8_t dtls_ready;
    uint8_t dtls_read_blocked;
    uint8_t fp_verified;
    uint8_t has_remote_fp;
    uint8_t remote_fp[32];
    uint8_t local_fp[32];
    char local_fp_str[96];

    SSL_CTX *ssl_ctx;
    SSL *ssl;
    BIO *rbio;
    BIO *wbio;

    srtp_t srtp_in;
    srtp_t srtp_out;
    uint64_t stat_protected;
    uint64_t stat_unprotected;
    uint64_t stat_rtcp_protected;
    uint64_t stat_rtcp_unprotected;
    uint64_t stat_dc_sent;
    uint64_t stat_dc_received;

    juice_agent_t *ice;
    int ice_state;
    _Atomic int direct_ipv4;
    bk_pkt_slot early_hello;

    // Passive ICE-TCP (RFC 6544 + RFC 4571)
    bk_tcp_proxy proxy;
    bk_tcp_listener *listener;
    bk_tcp_route tcp;
    uint8_t ice_tcp_active;
    uint8_t tcp_rx_buf[BK_TCP_BUF_CAP];
    size_t tcp_rx_len;
    uint8_t tcp_tx_buf[BK_TCP_BUF_CAP]; // framed bytes the socket has not accepted
    size_t tcp_tx_len;
    uint64_t tcp_tx_since; // when a congested socket last accepted bytes, else 0

    // libusrsctp over DTLS (RFC 8831 / RFC 8832)
    uint8_t sctp_enabled;
    uint8_t sctp_started;
    uint8_t sctp_connected;
    uint16_t sctp_local_port;
    uint16_t sctp_remote_port;
    struct socket *sctp_sock;
    uint16_t reliable_sid;
    uint8_t reliable_open;
    uint16_t lossy_sid;
    uint8_t lossy_open;
    uint8_t lossy_answered; // Peer has sent an ACK or any other message on lossy_sid.
    uint16_t next_sid;
    bk_pending_dc pending_dcs[4];
    uint8_t dc_reasm[BK_DC_MAX_MSG];
    size_t dc_reasm_len;
    uint8_t dc_discard;
    bk_sctp_pkt *sctp_out; // guarded by g_table_mu, not mu
    bk_sctp_pkt **sctp_out_tail;

    bk_pkt_queue local_candidates;
    bk_pkt_queue outbound_wire;
    bk_pkt_queue inbound_rtp;
    bk_pkt_queue inbound_rtcp;
    bk_dc_queue inbound_dc;
    int wake[2];
    uint8_t signaled;
} bk_webrtc_session;

static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_sctp_once = PTHREAD_ONCE_INIT;
static int g_srtp_ok = 0;
// Lock order is session, then libusrsctp's own locks, then the table. Never call
// out or take another lock under the table lock.
static pthread_mutex_t g_table_mu = PTHREAD_MUTEX_INITIALIZER;
static bk_webrtc_session *g_sessions[BK_MAX_SESSIONS];
static uint64_t g_next_handle = 1;

static int tcp_proxy_config(bk_tcp_proxy *proxy);
static void disconnect_tcp_locked(bk_webrtc_session *s);
static int usrsctp_conn_output_cb(void *addr, void *buf, size_t len, uint8_t tos, uint8_t set_df);
static int usrsctp_recv_cb(struct socket *sock, union sctp_sockstore addr, void *data,
                           size_t datalen, struct sctp_rcvinfo rcv, int flags, void *ulp_info);

static void bk_global_init(void) {
    juice_set_log_level(JUICE_LOG_LEVEL_NONE);
    g_srtp_ok = (srtp_init() == srtp_err_status_ok) ? 1 : 0;
}

// usrsctp_init starts timer threads even without an association.
static void bk_sctp_init(void) {
    usrsctp_init(0, usrsctp_conn_output_cb, NULL);
    usrsctp_sysctl_set_sctp_ecn_enable(0);
    usrsctp_sysctl_set_sctp_nrsack_enable(0);
}

static bk_webrtc_session *find_session_table_locked(uint64_t handle) {
    for (int i = 0; i < BK_MAX_SESSIONS; i++) {
        if (g_sessions[i] && g_sessions[i]->handle == handle) return g_sessions[i];
    }
    return NULL;
}

static bk_webrtc_session *lookup_session(uint64_t handle) {
    if (handle == 0) return NULL;
    pthread_mutex_lock(&g_table_mu);
    bk_webrtc_session *found = find_session_table_locked(handle);
    pthread_mutex_unlock(&g_table_mu);
    return found;
}

// Keeps the session's memory valid until release_session, even if it is destroyed.
// The holder must still lock it and check in_use before using anything else in it.
static bk_webrtc_session *acquire_session(uint64_t handle) {
    pthread_mutex_lock(&g_table_mu);
    bk_webrtc_session *found = find_session_table_locked(handle);
    if (found) found->refs++;
    pthread_mutex_unlock(&g_table_mu);
    return found;
}

// The last holder frees the session, so bk_webrtc_destroy never waits for a callback
// that is waiting for the session lock. A callback nested in a host call that holds
// that lock is never last: destroy needs the lock before it gives up its reference.
static void release_session(bk_webrtc_session *s) {
    pthread_mutex_lock(&g_table_mu);
    uint32_t left = --s->refs;
    pthread_mutex_unlock(&g_table_mu);
    if (left) return;
    pthread_mutex_destroy(&s->mu);
    free(s);
}

static int queue_push(bk_pkt_queue *q, const uint8_t *data, size_t len) {
    if (len == 0 || len > BK_MAX_PKT || q->count >= BK_QUEUE_CAP) {
        return 0;
    }
    bk_pkt_slot *s = &q->slots[q->tail];
    memcpy(s->data, data, len);
    s->len = (uint16_t)len;
    q->tail = (q->tail + 1) % BK_QUEUE_CAP;
    q->count++;
    return 1;
}

static int32_t queue_pop(bk_pkt_queue *q, uint8_t *out, size_t out_len) {
    if (q->count == 0) {
        return 0;
    }
    bk_pkt_slot *s = &q->slots[q->head];
    if (out_len < s->len) {
        return 0;
    }
    memcpy(out, s->data, s->len);
    int32_t n = (int32_t)s->len;
    q->head = (q->head + 1) % BK_QUEUE_CAP;
    q->count--;
    return n;
}

// Make room by removing the oldest lossy message. Returns 0 if every message is reliable.
static int dc_queue_evict_lossy(bk_dc_queue *q) {
    uint32_t k = 0;
    while (k < q->count && q->slots[(q->head + k) % BK_DC_QUEUE_CAP].reliable) k++;
    if (k == q->count) return 0;
    for (; k > 0; k--) { // Close the gap from the front, keeping the order.
        bk_dc_slot *to = &q->slots[(q->head + k) % BK_DC_QUEUE_CAP];
        const bk_dc_slot *from = &q->slots[(q->head + k - 1) % BK_DC_QUEUE_CAP];
        to->reliable = from->reliable;
        to->len = from->len;
        memcpy(to->data, from->data, from->len);
    }
    q->head = (q->head + 1) % BK_DC_QUEUE_CAP;
    q->count--;
    return 1;
}

static int dc_queue_push(bk_dc_queue *q, uint8_t reliable, const uint8_t *data, size_t len) {
    if (len == 0 || len > BK_DC_MAX_MSG || q->lost) return 0;
    if (!q->slots) {
        q->slots = (bk_dc_slot *)calloc(BK_DC_QUEUE_CAP, sizeof(bk_dc_slot));
    }
    if (!q->slots || (q->count >= BK_DC_QUEUE_CAP && !(reliable && dc_queue_evict_lossy(q)))) {
        if (reliable) q->lost = 1;
        return 0;
    }
    bk_dc_slot *s = &q->slots[q->tail];
    s->reliable = reliable ? 1 : 0;
    s->len = (uint16_t)len;
    memcpy(s->data, data, len);
    q->tail = (q->tail + 1) % BK_DC_QUEUE_CAP;
    q->count++;
    return 1;
}

static int32_t dc_queue_pop(bk_dc_queue *q, uint8_t *out, size_t out_len, uint8_t *out_reliable) {
    if (!q->slots || q->count == 0) return 0;
    bk_dc_slot *s = &q->slots[q->head];
    if (out_len < s->len) return 0;
    memcpy(out, s->data, s->len);
    if (out_reliable) *out_reliable = s->reliable;
    int32_t n = (int32_t)s->len;
    q->head = (q->head + 1) % BK_DC_QUEUE_CAP;
    q->count--;
    return n;
}

static int set_fd_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return 0;
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one))) return 0;
#endif
    return 1;
}

// One byte under mu. DC stays readable until drained. Media announces each
// nonempty burst once, even if a receiver is absent or its buffer is too small.
static void sync_wake_locked(bk_webrtc_session *s) {
    int ready = s->inbound_dc.count || s->inbound_rtp.pending || s->inbound_rtcp.pending;
    if (!s->in_use || s->wake[0] < 0 || ready == s->signaled) return;
    char byte = 1;
    ssize_t n;
    do {
        n = ready ? send(s->wake[1], &byte, 1, 0) : recv(s->wake[0], &byte, 1, 0);
    } while (n < 0 && errno == EINTR);
    if (n == 1) s->signaled = ready;
}

static int push_media_locked(bk_webrtc_session *s, bk_pkt_queue *q, const uint8_t *buf, size_t len) {
    if (!queue_push(q, buf, len)) return 0;
    if (q->count == 1) q->pending = 1;
    sync_wake_locked(s);
    return 1;
}

// Borrowed until destroy. The host polls this fd without reading or closing it.
int32_t bk_webrtc_dc_poll_fd(uint64_t handle) {
    bk_webrtc_session *s = acquire_session(handle);
    if (!s) return -1;
    pthread_mutex_lock(&s->mu);
    int *pair = s->wake;
    if (s->in_use && pair[0] < 0 && socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0 &&
        (!set_fd_nonblock(pair[0]) || !set_fd_nonblock(pair[1]))) {
        close(pair[0]);
        close(pair[1]);
        pair[0] = -1;
    }
    sync_wake_locked(s);
    int fd = s->in_use ? s->wake[0] : -1;
    pthread_mutex_unlock(&s->mu);
    release_session(s);
    return fd;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// Send what the socket accepts now and keep the rest. One thread drives every
// session, so never wait here. Returns 0 if the connection failed or stalled.
static int flush_tcp_locked(bk_webrtc_session *s) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    size_t sent = 0;
    while (sent < s->tcp_tx_len) {
        ssize_t n = send(s->tcp.fd, s->tcp_tx_buf + sent, s->tcp_tx_len - sent, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) return 0;
        sent += (size_t)n;
    }
    s->tcp_tx_len -= sent;
    if (!s->tcp_tx_len) {
        s->tcp_tx_since = 0;
        return 1;
    }
    memmove(s->tcp_tx_buf, s->tcp_tx_buf + sent, s->tcp_tx_len);
    uint64_t now = monotonic_ms();
    if (sent || !s->tcp_tx_since) s->tcp_tx_since = now;
    return now - s->tcp_tx_since < BK_TCP_STALL_MS;
}

static int send_wire_locked(bk_webrtc_session *s, const uint8_t *buf, size_t len) {
    if (s->ice_tcp_active) {
        // Drop a whole frame when a congested peer's buffer is full, as UDP would.
        // SCTP and DTLS retransmit, media tolerates loss. A partial frame corrupts the stream.
        size_t frame = len + 2;
        if (frame > BK_TCP_BUF_CAP) return 0;
        int ok = frame <= BK_TCP_BUF_CAP - s->tcp_tx_len || flush_tcp_locked(s);
        if (ok) {
            if (frame > BK_TCP_BUF_CAP - s->tcp_tx_len) return 0;
            uint8_t *out = s->tcp_tx_buf + s->tcp_tx_len;
            out[0] = (uint8_t)(len >> 8);
            out[1] = (uint8_t)len;
            memcpy(out + 2, buf, len);
            s->tcp_tx_len += frame;
            ok = flush_tcp_locked(s);
        }
        // Callers may still be using the route. The next poll releases it.
        if (!ok) shutdown(s->tcp.fd, SHUT_RDWR);
        return ok;
    }
    if (s->proxy.listen_port) return 0;
    if (s->use_ice && s->ice) {
        return juice_send(s->ice, (const char *)buf, len) == JUICE_ERR_SUCCESS ? 1 : 0;
    }
    return queue_push(&s->outbound_wire, buf, len);
}

static uint32_t stun_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static int ice_attribute(const char *sdp, const char *prefix, char out[BK_ICE_ATTR_CAP]) {
    size_t n = strlen(prefix);
    while (*sdp) {
        size_t len = strcspn(sdp, "\r\n");
        if (len > n && !memcmp(sdp, prefix, n)) {
            if (len - n >= BK_ICE_ATTR_CAP) return 0;
            memcpy(out, sdp + n, len - n);
            out[len - n] = '\0';
            return 1;
        }
        sdp += len;
        sdp += strspn(sdp, "\r\n");
    }
    return 0;
}

static uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static int ice_fragment(const uint8_t *p, size_t len) {
    if (len < 4 || len >= BK_ICE_ATTR_CAP) return 0;
    for (size_t i = 0; i < len; i++) {
        if (!isalnum(p[i]) && p[i] != '+' && p[i] != '/') return 0;
    }
    return 1;
}

// RFC 5389 section 15.4. The HMAC input ends before MESSAGE-INTEGRITY,
// but the header length includes it and excludes any final FINGERPRINT.
static bk_tcp_route *authenticate_binding(bk_tcp_route *routes, uint8_t *req, size_t len,
                                          int initial) {
    if (len < 20 || len > BK_MAX_PKT || read_be16(req) != 1 ||
        read_be16(req + 2) != len - 20 || (len & 3) ||
        memcmp(req + 4, "\x21\x12\xa4\x42", 4)) return NULL;

    const uint8_t *username = NULL;
    size_t username_len = 0, integrity = 0;
    for (size_t pos = 20; pos < len;) {
        uint16_t type = read_be16(req + pos);
        size_t n = read_be16(req + pos + 2);
        size_t end = pos + 4 + ((n + 3) & ~(size_t)3);
        if (end > len || (integrity && type != 0x8028)) return NULL;
        if (type == 0x0006) {
            if (username) return NULL;
            username = req + pos + 4;
            username_len = n;
        } else if (type == 0x0008) {
            if (!username || n != 20) return NULL;
            integrity = pos;
        } else if (type == 0x8028) {
            if (!integrity || n != 4 || end != len) return NULL;
            uint32_t fp = htonl(stun_crc32(req, pos) ^ 0x5354554Eu);
            if (memcmp(req + pos + 4, &fp, 4)) return NULL;
        }
        pos = end;
    }
    if (!integrity) return NULL;
    const uint8_t *sep = memchr(username, ':', username_len);
    if (!sep) return NULL;
    size_t local_len = (size_t)(sep - username);
    size_t remote_len = username_len - local_len - 1;
    if (!ice_fragment(username, local_len) || !ice_fragment(sep + 1, remote_len)) return NULL;

    bk_tcp_route *r = routes;
    while (r && (strlen(r->ufrag) != local_len || memcmp(r->ufrag, username, local_len))) {
        if (!initial) return NULL;
        r = r->next;
    }
    if (!r || (initial && r->fd >= 0) || !r->pwd[0] || (r->remote[0] &&
        (strlen(r->remote) != remote_len || memcmp(r->remote, sep + 1, remote_len)))) return NULL;

    uint16_t adjusted = htons((uint16_t)(integrity + 4));
    memcpy(req + 2, &adjusted, 2);
    uint8_t mac[EVP_MAX_MD_SIZE];
    unsigned int mac_len = 0;
    int valid = HMAC(EVP_sha1(), r->pwd, (int)strlen(r->pwd), req, integrity, mac, &mac_len) &&
                mac_len == 20 && CRYPTO_memcmp(mac, req + integrity + 4, 20) == 0;
    uint16_t original = htons((uint16_t)(len - 20));
    memcpy(req + 2, &original, 2);
    if (!valid) return NULL;
    // A connectivity check can race ahead of the signaled answer. Pin the
    // authenticated peer now and reconcile it when remote SDP arrives.
    if (!r->remote[0]) {
        memcpy(r->remote, sep + 1, remote_len);
        r->remote[remote_len] = 0;
    }
    return r;
}

static int send_binding_success_locked(bk_webrtc_session *s, const uint8_t transaction[12]) {
    uint8_t resp[128];
    memset(resp, 0, sizeof(resp));
    // Binding Success Response: 0x0101
    resp[0] = 0x01;
    resp[1] = 0x01;
    // Magic cookie + Transaction ID
    memcpy(resp + 4, "\x21\x12\xa4\x42", 4);
    memcpy(resp + 8, transaction, 12);

    size_t pos = 20;
    // Attribute: XOR-MAPPED-ADDRESS (0x0020), len 8
    uint16_t port = ntohs(s->tcp.peer.sin_port) ^ 0x2112u;
    uint32_t ip_be = s->tcp.peer.sin_addr.s_addr;
    uint32_t cookie_be = htonl(0x2112A442u);
    uint32_t xip = ip_be ^ cookie_be;
    resp[pos + 0] = 0x00;
    resp[pos + 1] = 0x20;
    resp[pos + 2] = 0x00;
    resp[pos + 3] = 0x08;
    resp[pos + 4] = 0x00;
    resp[pos + 5] = 0x01; // IPv4
    resp[pos + 6] = (uint8_t)((port >> 8) & 0xFF);
    resp[pos + 7] = (uint8_t)(port & 0xFF);
    memcpy(resp + pos + 8, &xip, 4);
    pos += 12;

    // MESSAGE-INTEGRITY (0x0008, len 20) via OpenSSL HMAC-SHA1 keyed by local ICE pwd
    resp[3] = (uint8_t)(pos + 4);
    unsigned int md_len = 0;
    uint8_t mac[EVP_MAX_MD_SIZE];
    if (!HMAC(EVP_sha1(), s->tcp.pwd, (int)strlen(s->tcp.pwd), resp, pos, mac, &md_len) ||
        md_len != 20) return 0;
    resp[pos + 1] = 0x08;
    resp[pos + 3] = 0x14;
    memcpy(resp + pos + 4, mac, 20);
    pos += 24;

    // FINGERPRINT (0x8028, len 4): CRC-32 XOR 0x5354554E
    uint16_t total_attr_len = (uint16_t)((pos - 20) + 8);
    resp[2] = (uint8_t)((total_attr_len >> 8) & 0xFF);
    resp[3] = (uint8_t)(total_attr_len & 0xFF);
    uint32_t fp = stun_crc32(resp, pos) ^ 0x5354554Eu;
    resp[pos + 0] = 0x80;
    resp[pos + 1] = 0x28;
    resp[pos + 2] = 0x00;
    resp[pos + 3] = 0x04;
    resp[pos + 4] = (uint8_t)((fp >> 24) & 0xFF);
    resp[pos + 5] = (uint8_t)((fp >> 16) & 0xFF);
    resp[pos + 6] = (uint8_t)((fp >> 8) & 0xFF);
    resp[pos + 7] = (uint8_t)(fp & 0xFF);
    pos += 8;

    return send_wire_locked(s, resp, pos);
}

static int hex_nibble(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_sha256_fp(const uint8_t *in, size_t len, uint8_t out[32]) {
    if (len != 95) return 0;
    for (int i = 0; i < 32; i++) {
        int hi = hex_nibble(in[i * 3]);
        int lo = hex_nibble(in[i * 3 + 1]);
        if (hi < 0 || lo < 0) return 0;
        if (i < 31 && in[i * 3 + 2] != ':') return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

static void format_sha256_fp(const uint8_t fp[32], char out[96]) {
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0; i < 32; i++) {
        out[i * 3] = hex[fp[i] >> 4];
        out[i * 3 + 1] = hex[fp[i] & 0x0F];
        out[i * 3 + 2] = (i < 31) ? ':' : '\0';
    }
}

static int dtls_verify_cb(int preverify_ok, X509_STORE_CTX *ctx) {
    (void)preverify_ok;
    (void)ctx;
    return 1;
}

static int generate_self_signed_ec(EVP_PKEY **pkey_out, X509 **cert_out, uint8_t fp_out[32]) {
    EVP_PKEY *pkey = EVP_EC_gen("P-256");
    if (!pkey) return 0;

    X509 *cert = X509_new();
    if (!cert) {
        EVP_PKEY_free(pkey);
        return 0;
    }
    X509_set_version(cert, 2);
    unsigned char serial_bytes[8];
    if (RAND_bytes(serial_bytes, sizeof(serial_bytes)) != 1) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        return 0;
    }
    serial_bytes[0] &= 0x7F;
    ASN1_INTEGER *serial = X509_get_serialNumber(cert);
    ASN1_INTEGER_set_uint64(serial, ((uint64_t)serial_bytes[0] << 24) |
                                        ((uint64_t)serial_bytes[1] << 16) |
                                        ((uint64_t)serial_bytes[2] << 8) |
                                        (uint64_t)serial_bytes[3] | 1ULL);
    X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert), 86400 * 30);
    X509_set_pubkey(cert, pkey);

    X509_NAME *name = X509_NAME_new();
    if (!name) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        return 0;
    }
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"bloodkit-rtc", -1, -1, 0);
    X509_set_subject_name(cert, name);
    X509_set_issuer_name(cert, name);
    X509_NAME_free(name);

    if (X509_sign(cert, pkey, EVP_sha256()) == 0) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        return 0;
    }

    unsigned int fp_len = 0;
    if (X509_digest(cert, EVP_sha256(), fp_out, &fp_len) != 1 || fp_len != 32) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        return 0;
    }

    *pkey_out = pkey;
    *cert_out = cert;
    return 1;
}

static void flush_dtls_wbio_locked(bk_webrtc_session *s) {
    uint8_t buf[BK_MAX_PKT];
    while (BIO_ctrl_pending(s->wbio) > 0) {
        int n = BIO_read(s->wbio, buf, sizeof(buf));
        if (n <= 0) break;
        send_wire_locked(s, buf, (size_t)n);
    }
}

// OpenSSL writes one datagram at a time, but a memory BIO joins them. Send the
// previous one first so a long flight never exceeds the MTU given to SSL_set_mtu.
static long keep_dtls_datagrams(BIO *bio, int op, const char *data, size_t len, int argi,
                                long argl, int ret, size_t *processed) {
    (void)data, (void)len, (void)argi, (void)argl, (void)processed;
    if (op == BIO_CB_WRITE) flush_dtls_wbio_locked((bk_webrtc_session *)BIO_get_callback_arg(bio));
    return ret;
}

// Encrypts and sends what usrsctp_conn_output_cb queued. Call it after entering
// libusrsctp with the session lock; poll_transport picks up timer packets.
static void flush_sctp_out_locked(bk_webrtc_session *s) {
    pthread_mutex_lock(&g_table_mu);
    bk_sctp_pkt *pkt = s->sctp_out;
    s->sctp_out = NULL;
    s->sctp_out_tail = &s->sctp_out;
    pthread_mutex_unlock(&g_table_mu);
    while (pkt) {
        bk_sctp_pkt *next = pkt->next;
        if (s->in_use && s->dtls_ready && s->ssl) {
            s->dtls_read_blocked = 0;
            SSL_write(s->ssl, pkt->data, (int)pkt->len);
            flush_dtls_wbio_locked(s);
        }
        free(pkt);
        pkt = next;
    }
}

static int sctp_send_raw_locked(bk_webrtc_session *s, uint16_t sid, uint32_t ppid,
                                uint8_t unordered, uint8_t partial_rexmit,
                                const uint8_t *data, size_t len) {
    if (!s->sctp_sock || !s->sctp_connected) return 0;
    struct sctp_sendv_spa spa;
    memset(&spa, 0, sizeof(spa));
    spa.sendv_flags = SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = sid;
    spa.sendv_sndinfo.snd_ppid = htonl(ppid);
    spa.sendv_sndinfo.snd_flags = SCTP_EOR | (unordered ? SCTP_UNORDERED : 0);
    if (partial_rexmit) {
        spa.sendv_flags |= SCTP_SEND_PRINFO_VALID;
        spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_RTX;
        spa.sendv_prinfo.pr_value = 1;
    }
    ssize_t rc = usrsctp_sendv(s->sctp_sock, data, len, NULL, 0,
                               &spa, (socklen_t)sizeof(spa), SCTP_SENDV_SPA, 0);
    flush_sctp_out_locked(s);
    return rc >= 0 ? 1 : 0;
}

static int send_dcep_open_locked(bk_webrtc_session *s, const char *label, uint8_t reliable) {
    if (!s->sctp_sock || !s->sctp_connected || !label) return 0;
    size_t llen = strlen(label);
    if (llen > 63) return 0;
    uint16_t sid = s->next_sid;
    s->next_sid = (uint16_t)(s->next_sid + 2);

    uint8_t msg[128];
    memset(msg, 0, sizeof(msg));
    msg[0] = BK_DCEP_OPEN;
    msg[1] = reliable ? 0x00u : 0x81u; // RELIABLE_ORDERED vs PARTIAL_RELIABLE_REXMIT_UNORDERED
    msg[2] = 0x00u;
    msg[3] = 0x00u;
    if (!reliable) {
        // Reliability parameter = 1 retransmit (big-endian uint32)
        msg[4] = 0; msg[5] = 0; msg[6] = 0; msg[7] = 1;
    }
    msg[8] = (uint8_t)((llen >> 8) & 0xFF);
    msg[9] = (uint8_t)(llen & 0xFF);
    msg[10] = 0;
    msg[11] = 0;
    memcpy(msg + 12, label, llen);

    if (!sctp_send_raw_locked(s, sid, BK_PPID_DCEP, 0, 0, msg, 12 + llen)) {
        return 0;
    }
    if (reliable) {
        s->reliable_sid = sid;
        s->reliable_open = 1; // RFC 8832 allows sending immediately after DATA_CHANNEL_OPEN
    } else {
        s->lossy_sid = sid;
        s->lossy_open = 1;
        s->lossy_answered = 0;
    }
    return 1;
}

static void flush_pending_dcs_locked(bk_webrtc_session *s) {
    if (!s->sctp_connected) return;
    for (int i = 0; i < 4; i++) {
        if (s->pending_dcs[i].pending) {
            if (send_dcep_open_locked(s, s->pending_dcs[i].label, s->pending_dcs[i].reliable)) {
                s->pending_dcs[i].pending = 0;
            }
        }
    }
}

// libusrsctp calls this with the association locked, from its timer thread too.
// Waiting for the session lock here would deadlock with a session that is
// entering libusrsctp, so only queue the packet. SCTP recovers one lost to OOM.
static int usrsctp_conn_output_cb(void *addr, void *buf, size_t len, uint8_t tos, uint8_t set_df) {
    (void)tos;
    (void)set_df;
    uint64_t handle = (uint64_t)(uintptr_t)addr;
    if (!handle || !buf || len == 0) return 0;
    bk_sctp_pkt *pkt = (bk_sctp_pkt *)malloc(sizeof(*pkt) + len);
    if (!pkt) return 0;
    pkt->next = NULL;
    pkt->len = len;
    memcpy(pkt->data, buf, len);
    pthread_mutex_lock(&g_table_mu);
    bk_webrtc_session *s = find_session_table_locked(handle);
    if (s) {
        *s->sctp_out_tail = pkt;
        s->sctp_out_tail = &pkt->next;
        pkt = NULL;
    }
    pthread_mutex_unlock(&g_table_mu);
    free(pkt);
    return 0;
}

static int usrsctp_recv_cb(struct socket *sock, union sctp_sockstore addr, void *data,
                           size_t datalen, struct sctp_rcvinfo rcv, int flags, void *ulp_info) {
    (void)sock;
    (void)addr;
    if (!data) {
        return 1;
    }
    bk_webrtc_session *s = acquire_session((uint64_t)(uintptr_t)ulp_info);
    if (!s) {
        free(data);
        return 1;
    }
    pthread_mutex_lock(&s->mu);
    if (!s->in_use) {
        pthread_mutex_unlock(&s->mu);
        release_session(s);
        free(data);
        return 1;
    }
    if (flags & MSG_NOTIFICATION) {
        union sctp_notification *notif = (union sctp_notification *)data;
        if (notif->sn_header.sn_type == SCTP_ASSOC_CHANGE) {
            uint16_t state = notif->sn_assoc_change.sac_state;
            if (state == SCTP_COMM_UP) {
                s->sctp_connected = 1;
                flush_pending_dcs_locked(s);
            } else if (state == SCTP_COMM_LOST || state == SCTP_SHUTDOWN_COMP) {
                s->sctp_connected = 0;
            }
        }
        pthread_mutex_unlock(&s->mu);
        release_session(s);
        free(data);
        return 1;
    }

    uint32_t ppid = ntohl(rcv.rcv_ppid);
    uint16_t sid = rcv.rcv_sid;
    const uint8_t *bytes = (const uint8_t *)data;
    // OPEN binds the channel. An ACK only confirms it, since an unused SID can also be zero.
    if (s->lossy_open && sid == s->lossy_sid) s->lossy_answered = 1;

    if (ppid == BK_PPID_DCEP) {
        if (datalen >= 12 && bytes[0] == BK_DCEP_OPEN) {
            uint8_t ch_type = bytes[1];
            uint16_t label_len = (uint16_t)(((uint16_t)bytes[8] << 8) | bytes[9]);
            char label[64];
            memset(label, 0, sizeof(label));
            if (12 + label_len <= datalen) {
                size_t copy_len = label_len < 63 ? label_len : 63;
                memcpy(label, bytes + 12, copy_len);
                label[copy_len] = '\0';
            }
            if (strcmp(label, "_reliable") == 0 || (ch_type == 0x00u && !s->reliable_open)) {
                s->reliable_sid = sid;
                s->reliable_open = 1;
            } else if (strcmp(label, "_lossy") == 0 || (ch_type != 0x00u && !s->lossy_open)) {
                s->lossy_sid = sid;
                s->lossy_open = 1;
                s->lossy_answered = 1;
            }
            uint8_t ack = BK_DCEP_ACK;
            s->sctp_connected = 1;
            sctp_send_raw_locked(s, sid, BK_PPID_DCEP, 0, 0, &ack, 1);
            flush_pending_dcs_locked(s);
        }
    } else if (ppid == BK_PPID_BINARY || ppid == BK_PPID_STRING) {
        uint8_t is_rel = (s->reliable_open && sid == s->reliable_sid) ? 1 : 0;
        // SCTP may split a message across callbacks. Drop the entire oversized
        // message, including its final fragment, before accepting another.
        if (s->dc_discard || datalen > BK_DC_MAX_MSG - s->dc_reasm_len) {
            if (is_rel) s->inbound_dc.lost = 1;
            s->dc_discard = !(flags & MSG_EOR);
            s->dc_reasm_len = 0;
        } else if (s->dc_reasm_len || !(flags & MSG_EOR)) {
            memcpy(s->dc_reasm + s->dc_reasm_len, bytes, datalen);
            s->dc_reasm_len += datalen;
            if (flags & MSG_EOR) {
                if (dc_queue_push(&s->inbound_dc, is_rel, s->dc_reasm, s->dc_reasm_len)) {
                    s->stat_dc_received++;
                }
                s->dc_reasm_len = 0;
            }
        } else if (dc_queue_push(&s->inbound_dc, is_rel, bytes, datalen)) {
            s->stat_dc_received++;
        }
        sync_wake_locked(s);
    }

    pthread_mutex_unlock(&s->mu);
    release_session(s);
    free(data);
    return 1;
}

static int start_sctp_locked(bk_webrtc_session *s) {
    if (!s->sctp_enabled || s->sctp_started || !s->dtls_ready) return 0;
    void *addr_key = (void *)(uintptr_t)s->handle;
    usrsctp_register_address(addr_key);

    struct socket *sock = usrsctp_socket(AF_CONN, SOCK_STREAM, IPPROTO_SCTP,
                                         usrsctp_recv_cb, NULL, 0, addr_key);
    if (!sock) {
        usrsctp_deregister_address(addr_key);
        return 0;
    }
    usrsctp_set_non_blocking(sock, 1);

    struct linger l;
    memset(&l, 0, sizeof(l));
    l.l_onoff = 1;
    l.l_linger = 0;
    usrsctp_setsockopt(sock, SOL_SOCKET, SO_LINGER, &l, sizeof(l));

    uint32_t on = 1;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_NODELAY, &on, sizeof(on));
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_RECVRCVINFO, &on, sizeof(on));

    struct sctp_initmsg initmsg;
    memset(&initmsg, 0, sizeof(initmsg));
    initmsg.sinit_num_ostreams = 64;
    initmsg.sinit_max_instreams = 64;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_INITMSG, &initmsg, sizeof(initmsg));

    struct sctp_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.se_assoc_id = SCTP_ALL_ASSOC;
    ev.se_type = SCTP_ASSOC_CHANGE;
    ev.se_on = 1;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_EVENT, &ev, sizeof(ev));

    struct sockaddr_conn laddr;
    memset(&laddr, 0, sizeof(laddr));
#if defined(__APPLE__) || defined(__Bitrig__) || defined(__DragonFly__) || \
    defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    laddr.sconn_len = sizeof(laddr);
#endif
    laddr.sconn_family = AF_CONN;
    laddr.sconn_port = htons(s->sctp_local_port ? s->sctp_local_port : 5000);
    laddr.sconn_addr = addr_key;

    if (usrsctp_bind(sock, (struct sockaddr *)&laddr, sizeof(laddr)) < 0) {
        usrsctp_close(sock);
        usrsctp_deregister_address(addr_key);
        return 0;
    }

    s->sctp_sock = sock;
    s->sctp_started = 1;
    // RFC 8832 §6: DTLS client opens even streams (0,2,...); DTLS server opens odd streams (1,3,...).
    s->next_sid = s->is_client ? 0u : 1u;

    struct sockaddr_conn raddr;
    memset(&raddr, 0, sizeof(raddr));
#if defined(__APPLE__) || defined(__Bitrig__) || defined(__DragonFly__) || \
    defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    raddr.sconn_len = sizeof(raddr);
#endif
    raddr.sconn_family = AF_CONN;
    raddr.sconn_port = htons(s->sctp_remote_port ? s->sctp_remote_port : 5000);
    raddr.sconn_addr = addr_key;

    // RFC 8831 simultaneous open works cleanly with both libusrsctp and pion/sctp.
    int rc = usrsctp_connect(sock, (struct sockaddr *)&raddr, sizeof(raddr));
    if (rc < 0 && errno != EINPROGRESS) {
        usrsctp_close(sock);
        s->sctp_sock = NULL;
        s->sctp_started = 0;
        usrsctp_deregister_address(addr_key);
        return 0;
    }
    flush_sctp_out_locked(s);
    return 1;
}

static int setup_srtp_from_dtls_locked(bk_webrtc_session *s) {
    if (s->dtls_ready) return 1;

    X509 *peer_cert = SSL_get1_peer_certificate(s->ssl);
    if (!peer_cert) return 0;

    uint8_t peer_fp[32];
    unsigned int fp_len = 0;
    int ok = (X509_digest(peer_cert, EVP_sha256(), peer_fp, &fp_len) == 1 && fp_len == 32);
    X509_free(peer_cert);
    if (!ok) return 0;

    if (s->has_remote_fp) {
        if (CRYPTO_memcmp(peer_fp, s->remote_fp, 32) != 0) {
            return 0;
        }
        s->fp_verified = 1;
    } else {
        return 0;
    }

    SRTP_PROTECTION_PROFILE *prof = SSL_get_selected_srtp_profile(s->ssl);
    if (!prof) return 0;

    size_t key_len = 16;
    size_t salt_len = 14;
    int is_gcm = 0;
    if (prof->id == SRTP_AEAD_AES_128_GCM) {
        key_len = 16;
        salt_len = 12;
        is_gcm = 1;
    } else if (prof->id == SRTP_AES128_CM_SHA1_80) {
        key_len = 16;
        salt_len = 14;
        is_gcm = 0;
    } else {
        return 0;
    }

    size_t total_len = 2 * (key_len + salt_len);
    uint8_t material[128];
    if (SSL_export_keying_material(s->ssl, material, total_len,
                                   "EXTRACTOR-dtls_srtp", 19, NULL, 0, 0) != 1) {
        return 0;
    }

    const uint8_t *client_key = material;
    const uint8_t *server_key = client_key + key_len;
    const uint8_t *client_salt = server_key + key_len;
    const uint8_t *server_salt = client_salt + salt_len;

    uint8_t local_master[64];
    uint8_t remote_master[64];
    if (s->is_client) {
        memcpy(local_master, client_key, key_len);
        memcpy(local_master + key_len, client_salt, salt_len);
        memcpy(remote_master, server_key, key_len);
        memcpy(remote_master + key_len, server_salt, salt_len);
    } else {
        memcpy(local_master, server_key, key_len);
        memcpy(local_master + key_len, server_salt, salt_len);
        memcpy(remote_master, client_key, key_len);
        memcpy(remote_master + key_len, client_salt, salt_len);
    }

    srtp_policy_t out_policy;
    srtp_policy_t in_policy;
    memset(&out_policy, 0, sizeof(out_policy));
    memset(&in_policy, 0, sizeof(in_policy));

    if (is_gcm) {
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&out_policy.rtp);
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&out_policy.rtcp);
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&in_policy.rtp);
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&in_policy.rtcp);
    } else {
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&out_policy.rtp);
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&out_policy.rtcp);
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&in_policy.rtp);
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&in_policy.rtcp);
    }

    out_policy.ssrc.type = ssrc_any_outbound;
    out_policy.key = local_master;
    out_policy.window_size = 128;
    out_policy.allow_repeat_tx = 1;

    in_policy.ssrc.type = ssrc_any_inbound;
    in_policy.key = remote_master;
    in_policy.window_size = 128;
    in_policy.allow_repeat_tx = 1;

    if (srtp_create(&s->srtp_out, &out_policy) != srtp_err_status_ok) {
        OPENSSL_cleanse(material, sizeof(material));
        OPENSSL_cleanse(local_master, sizeof(local_master));
        OPENSSL_cleanse(remote_master, sizeof(remote_master));
        return 0;
    }
    if (srtp_create(&s->srtp_in, &in_policy) != srtp_err_status_ok) {
        srtp_dealloc(s->srtp_out);
        s->srtp_out = NULL;
        OPENSSL_cleanse(material, sizeof(material));
        OPENSSL_cleanse(local_master, sizeof(local_master));
        OPENSSL_cleanse(remote_master, sizeof(remote_master));
        return 0;
    }

    OPENSSL_cleanse(material, sizeof(material));
    OPENSSL_cleanse(local_master, sizeof(local_master));
    OPENSSL_cleanse(remote_master, sizeof(remote_master));
    s->dtls_ready = 1;
    if (s->sctp_enabled && !s->sctp_started) {
        start_sctp_locked(s);
    }
    return 1;
}

static void drain_dtls_appdata_locked(bk_webrtc_session *s) {
    if (!s->dtls_ready || !s->ssl) return;
    // A drained memory BIO with no DTLS timer needs new input or an SSL_write.
    // Still flush output below, including packets queued by SCTP timers.
    uint8_t app_buf[BK_MAX_PKT];
    while (!s->dtls_read_blocked) {
        int n = SSL_read(s->ssl, app_buf, sizeof(app_buf));
        if (n <= 0) {
            struct timeval timeout;
            s->dtls_read_blocked = SSL_get_error(s->ssl, n) == SSL_ERROR_WANT_READ &&
                SSL_is_init_finished(s->ssl) && !SSL_has_pending(s->ssl) &&
                !BIO_ctrl_pending(s->rbio) && !DTLSv1_get_timeout(s->ssl, &timeout);
            break;
        }
        if (s->sctp_enabled) {
            if (!s->sctp_started) {
                start_sctp_locked(s);
            }
            if (s->sctp_started) {
                usrsctp_conninput((void *)(uintptr_t)s->handle, app_buf, (size_t)n, 0);
            }
        }
    }
    flush_sctp_out_locked(s);
    flush_dtls_wbio_locked(s);
}

static int waiting_for_client_route(const bk_webrtc_session *s) {
    if (!s->is_client || !s->use_ice || s->ice_tcp_active) return 0;
    return s->proxy.listen_port ||
           (s->ice_state != JUICE_STATE_CONNECTED && s->ice_state != JUICE_STATE_COMPLETED);
}

static int32_t drive_dtls_locked(bk_webrtc_session *s) {
    if (s->dtls_ready) {
        if (s->sctp_enabled && !s->sctp_started) {
            start_sctp_locked(s);
        }
        drain_dtls_appdata_locked(s);
        flush_pending_dcs_locked(s);
        return 2;
    }
    // Starting before ICE selects a route loses the ClientHello and waits for a retry.
    if (waiting_for_client_route(s)) return 1;
    int r = SSL_do_handshake(s->ssl);
    flush_dtls_wbio_locked(s);
    if (r == 1 || SSL_is_init_finished(s->ssl)) {
        if (!setup_srtp_from_dtls_locked(s)) return 0;
        drain_dtls_appdata_locked(s);
        return 2;
    }
    int err = SSL_get_error(s->ssl, r);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        return 1;
    }
    return 0;
}

static int handle_datagram_locked(bk_webrtc_session *s, const uint8_t *data, size_t len) {
    if (len == 0 || len > BK_MAX_PKT) return 0;
    uint8_t first = data[0];
    // RFC 7983 demultiplexing:
    // 20..63   -> DTLS (handshake + SCTP application data)
    // 128..191 -> RTP / RTCP
    if (first >= 20 && first <= 63) {
        if (!s->dtls_ready && waiting_for_client_route(s)) return 0;
        if (BIO_write(s->rbio, data, (int)len) <= 0) return 0;
        s->dtls_read_blocked = 0;
        if (s->dtls_ready) {
            drain_dtls_appdata_locked(s);
            return 1;
        }
        return drive_dtls_locked(s) > 0 ? 1 : 0;
    }
    if (first >= 128 && first <= 191) {
        if (!s->dtls_ready || !s->srtp_in || len < 12) return 0;
        uint8_t pt = data[1] & 0x7F;
        uint8_t buf[BK_MAX_PKT];
        memcpy(buf, data, len);
        int pkt_len = (int)len;
        if (pt >= 64 && pt <= 95) {
            // RFC 5761 RTCP (PT 192..223)
            if (srtp_unprotect_rtcp(s->srtp_in, buf, &pkt_len) != srtp_err_status_ok) {
                return 0;
            }
            s->stat_rtcp_unprotected++;
            return push_media_locked(s, &s->inbound_rtcp, buf, (size_t)pkt_len);
        }
        if (srtp_unprotect(s->srtp_in, buf, &pkt_len) != srtp_err_status_ok) {
            return 0;
        }
        s->stat_unprotected++;
        return push_media_locked(s, &s->inbound_rtp, buf, (size_t)pkt_len);
    }
    return 0;
}

static void on_ice_state(juice_agent_t *agent, juice_state_t state, void *user_ptr) {
    (void)agent;
    bk_webrtc_session *s = (bk_webrtc_session *)user_ptr;
    pthread_mutex_lock(&s->mu);
    s->ice_state = (int)state;
    if (state == JUICE_STATE_CONNECTED || state == JUICE_STATE_COMPLETED) {
        size_t len = s->early_hello.len;
        s->early_hello.len = 0;
        if (s->in_use && !s->dtls_ready) {
            if (s->is_client) {
                drive_dtls_locked(s);
            } else if (len && !s->ice_tcp_active && !s->proxy.listen_port) {
                handle_datagram_locked(s, s->early_hello.data, len);
            }
        }
    } else if (state == JUICE_STATE_FAILED || state == JUICE_STATE_DISCONNECTED) {
        s->early_hello.len = 0;
    }
    pthread_mutex_unlock(&s->mu);
}

static void on_ice_candidate(juice_agent_t *agent, const char *sdp, void *user_ptr) {
    (void)agent;
    bk_webrtc_session *s = (bk_webrtc_session *)user_ptr;
    if (!sdp || s->proxy.listen_port) return;
    pthread_mutex_lock(&s->mu);
    queue_push(&s->local_candidates, (const uint8_t *)sdp, strlen(sdp));
    pthread_mutex_unlock(&s->mu);
}

static void on_ice_recv(juice_agent_t *agent, const char *data, size_t size, void *user_ptr) {
    (void)agent;
    bk_webrtc_session *s = (bk_webrtc_session *)user_ptr;
    pthread_mutex_lock(&s->mu);
    if (!s->proxy.listen_port) {
        // libjuice may deliver datagrams before its checks succeed. An earlier
        // TCP check can yield to UDP only during setup on a connected ICE path.
        int connected = s->ice_state == JUICE_STATE_CONNECTED || s->ice_state == JUICE_STATE_COMPLETED;
        if (s->ice_tcp_active && !s->dtls_ready && connected &&
            size > 13 && size <= BK_MAX_PKT && data[0] == SSL3_RT_HANDSHAKE) {
            disconnect_tcp_locked(s);
        }
        // Without a selected pair libjuice can silently drop the server flight.
        // Keep one ClientHello outside OpenSSL until we can send the reply.
        if (!s->ice_tcp_active && !connected && !s->is_client && !s->dtls_ready) {
            if (!s->early_hello.len &&
                (s->ice_state == JUICE_STATE_GATHERING || s->ice_state == JUICE_STATE_CONNECTING) &&
                size > DTLS1_RT_HEADER_LENGTH + DTLS1_HM_HEADER_LENGTH && size <= BK_MAX_PKT &&
                data[0] == SSL3_RT_HANDSHAKE && data[DTLS1_RT_HEADER_LENGTH] == SSL3_MT_CLIENT_HELLO) {
                memcpy(s->early_hello.data, data, size);
                s->early_hello.len = (uint16_t)size;
            }
        } else if (!s->ice_tcp_active) {
            handle_datagram_locked(s, (const uint8_t *)data, size);
        }
    }
    pthread_mutex_unlock(&s->mu);
}

static char *dup_cstr(const uint8_t *ptr, size_t len) {
    if (!ptr || len == 0) return NULL;
    char *s = (char *)malloc(len + 1);
    if (!s) return NULL;
    memcpy(s, ptr, len);
    s[len] = '\0';
    return s;
}

uint64_t bk_webrtc_create(uint8_t is_client, uint8_t use_ice,
                          const uint8_t *bind_addr_ptr, size_t bind_addr_len,
                          const uint8_t *stun_host_ptr, size_t stun_host_len,
                          uint16_t stun_port) {
    pthread_once(&g_init_once, bk_global_init);
    if (!g_srtp_ok) return 0;

    bk_webrtc_session *s = (bk_webrtc_session *)calloc(1, sizeof(*s));
    if (!s) return 0;
    if (use_ice && !tcp_proxy_config(&s->proxy)) {
        free(s);
        return 0;
    }

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s->mu, &attr);
    pthread_mutexattr_destroy(&attr);

    s->is_client = is_client ? 1 : 0;
    s->use_ice = use_ice ? 1 : 0;
    s->tcp.fd = -1;
    s->wake[0] = -1;
    s->sctp_out_tail = &s->sctp_out;

    EVP_PKEY *pkey = NULL;
    X509 *cert = NULL;
    if (!generate_self_signed_ec(&pkey, &cert, s->local_fp)) {
        pthread_mutex_destroy(&s->mu);
        free(s);
        return 0;
    }
    format_sha256_fp(s->local_fp, s->local_fp_str);

    s->ssl_ctx = SSL_CTX_new(DTLS_method());
    if (!s->ssl_ctx ||
        SSL_CTX_use_certificate(s->ssl_ctx, cert) != 1 ||
        SSL_CTX_use_PrivateKey(s->ssl_ctx, pkey) != 1 ||
        SSL_CTX_set_tlsext_use_srtp(s->ssl_ctx, "SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80") != 0) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        if (s->ssl_ctx) SSL_CTX_free(s->ssl_ctx);
        pthread_mutex_destroy(&s->mu);
        free(s);
        return 0;
    }
    X509_free(cert);
    EVP_PKEY_free(pkey);

    SSL_CTX_set_verify(s->ssl_ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, dtls_verify_cb);
    SSL_CTX_set_min_proto_version(s->ssl_ctx, DTLS1_2_VERSION);

    s->ssl = SSL_new(s->ssl_ctx);
    s->rbio = BIO_new(BIO_s_mem());
    s->wbio = BIO_new(BIO_s_mem());
    if (!s->ssl || !s->rbio || !s->wbio) {
        if (s->ssl) SSL_free(s->ssl);
        if (s->rbio) BIO_free(s->rbio);
        if (s->wbio) BIO_free(s->wbio);
        SSL_CTX_free(s->ssl_ctx);
        pthread_mutex_destroy(&s->mu);
        free(s);
        return 0;
    }
    BIO_set_mem_eof_return(s->rbio, -1);
    BIO_set_mem_eof_return(s->wbio, -1);
    BIO_set_callback_arg(s->wbio, (char *)s);
    BIO_set_callback_ex(s->wbio, keep_dtls_datagrams);
    SSL_set_bio(s->ssl, s->rbio, s->wbio);
    SSL_set_options(s->ssl, SSL_OP_NO_QUERY_MTU);
    SSL_set_mtu(s->ssl, 1200);
    if (s->is_client) {
        SSL_set_connect_state(s->ssl);
    } else {
        SSL_set_accept_state(s->ssl);
    }

    if (s->use_ice) {
        char *bind_c = dup_cstr(bind_addr_ptr, bind_addr_len);
        char *stun_c = dup_cstr(stun_host_ptr, stun_host_len);
        juice_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.concurrency_mode = JUICE_CONCURRENCY_MODE_POLL;
        cfg.bind_address = s->proxy.listen_port ? NULL : bind_c;
        struct in_addr bind_ip;
        s->direct_ipv4 = cfg.bind_address && inet_pton(AF_INET, cfg.bind_address, &bind_ip) == 1;
        cfg.stun_server_host = s->proxy.listen_port ? NULL : stun_c;
        cfg.stun_server_port = stun_port;
        cfg.cb_state_changed = on_ice_state;
        cfg.cb_candidate = on_ice_candidate;
        cfg.cb_recv = on_ice_recv;
        cfg.user_ptr = s;
        s->ice = juice_create(&cfg);
        free(bind_c);
        free(stun_c);
        // Reading the local description here forces libjuice into the controlling
        // role before we know who sent the offer. Give TCP and UDP the same
        // credentials without choosing a role. Base64 of whole triples has no padding.
        unsigned char random[6 + 18];
        if (!s->ice || RAND_bytes(random, sizeof(random)) != 1 ||
            EVP_EncodeBlock((unsigned char *)s->tcp.ufrag, random, 6) != 8 ||
            EVP_EncodeBlock((unsigned char *)s->tcp.pwd, random + 6, 18) != 24 ||
            juice_set_local_ice_attributes(s->ice, s->tcp.ufrag, s->tcp.pwd) != JUICE_ERR_SUCCESS) {
            if (s->ice) juice_destroy(s->ice);
            SSL_free(s->ssl);
            SSL_CTX_free(s->ssl_ctx);
            pthread_mutex_destroy(&s->mu);
            free(s);
            return 0;
        }
    }

    pthread_mutex_lock(&g_table_mu);
    int slot = -1;
    for (int i = 0; i < BK_MAX_SESSIONS; i++) {
        if (!g_sessions[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_table_mu);
        if (s->ice) juice_destroy(s->ice);
        SSL_free(s->ssl);
        SSL_CTX_free(s->ssl_ctx);
        pthread_mutex_destroy(&s->mu);
        free(s);
        return 0;
    }
    uint64_t handle = g_next_handle++;
    s->handle = handle;
    s->in_use = 1;
    s->refs = 1;
    g_sessions[slot] = s;
    pthread_mutex_unlock(&g_table_mu);
    return handle;
}

int32_t bk_webrtc_set_dtls_role(uint64_t handle, uint8_t is_client) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);
    if (s->dtls_ready || !s->ssl) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    s->is_client = is_client ? 1 : 0;
    if (s->is_client) {
        SSL_set_connect_state(s->ssl);
    } else {
        SSL_set_accept_state(s->ssl);
    }
    pthread_mutex_unlock(&s->mu);
    return 1;
}

int32_t bk_webrtc_add_turn(uint64_t handle,
                           const uint8_t *host_ptr, size_t host_len,
                           uint16_t port,
                           const uint8_t *user_ptr, size_t user_len,
                           const uint8_t *pass_ptr, size_t pass_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !s->ice) return 0;
    if (s->proxy.listen_port) return 0;
    char *host = dup_cstr(host_ptr, host_len);
    char *user = dup_cstr(user_ptr, user_len);
    char *pass = dup_cstr(pass_ptr, pass_len);
    if (!host) {
        free(user);
        free(pass);
        return 0;
    }
    juice_turn_server_t srv;
    memset(&srv, 0, sizeof(srv));
    srv.host = host;
    srv.port = port;
    srv.username = user;
    srv.password = pass;
    // A relay can reach a different address family than the bound socket.
    s->direct_ipv4 = 0;
    int rc = juice_add_turn_server(s->ice, &srv);
    free(host);
    free(user);
    free(pass);
    return rc == JUICE_ERR_SUCCESS ? 1 : 0;
}

static uint16_t env_port(const char *str) {
    unsigned port = 0;
    if (!str) return 0;
    while (*str) {
        if (*str < '0' || *str > '9') return 0;
        port = port * 10 + (unsigned)(*str++ - '0');
        if (port > UINT16_MAX) return 0;
    }
    return (uint16_t)port;
}

static int tcp_proxy_config(bk_tcp_proxy *proxy) {
    const char *local = getenv("BLOODKIT_TCP_LISTEN_PORT");
    const char *external = getenv("BLOODKIT_TCP_PUBLIC_PORT");
    const char *ip = getenv("BLOODKIT_TCP_PUBLIC_IP");
    if (!local && !external && !ip) return 1;
    proxy->listen_port = env_port(local);
    proxy->public_port = env_port(external);
    return proxy->listen_port && proxy->public_port && ip &&
           inet_pton(AF_INET, ip, &proxy->public_ip) == 1 &&
           proxy->public_ip.s_addr != INADDR_ANY;
}

static bk_tcp_listener *open_listener(struct sockaddr_in addr, size_t capacity) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    socklen_t len = sizeof(addr);
    if (!set_fd_nonblock(fd) || bind(fd, (struct sockaddr *)&addr, len) ||
        listen(fd, (int)capacity) || getsockname(fd, (struct sockaddr *)&addr, &len)) {
        close(fd);
        return NULL;
    }
    bk_tcp_listener *l = calloc(1, sizeof(*l) + capacity * sizeof(bk_tcp_pending));
    if (!l) {
        close(fd);
        return NULL;
    }
    l->fd = fd;
    l->port = ntohs(addr.sin_port);
    l->capacity = capacity;
    for (size_t i = 0; i < capacity; i++) l->pending[i].fd = -1;
    return l;
}

uint16_t bk_webrtc_enable_ice_tcp(uint64_t handle,
                                  const uint8_t *bind_addr_ptr, size_t bind_addr_len,
                                  uint16_t port) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !s->ice) return 0;
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port) };
    char ip[INET_ADDRSTRLEN] = "127.0.0.1";
    if (bind_addr_len) {
        if (!bind_addr_ptr || bind_addr_len >= sizeof(ip) ||
            memchr(bind_addr_ptr, 0, bind_addr_len)) return 0;
        memcpy(ip, bind_addr_ptr, bind_addr_len);
        ip[bind_addr_len] = 0;
    }
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) return 0;
    int shared = s->proxy.listen_port != 0;
    if (shared) {
        if (addr.sin_addr.s_addr != s->proxy.public_ip.s_addr) return 0;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(s->proxy.listen_port);
    }

    pthread_mutex_lock(&s->mu);
    pthread_mutex_lock(&g_tcp_mu);
    if (!s->listener) {
        bk_tcp_listener *l = shared ? g_shared_listener : NULL;
        if (l) {
            if (l->port != s->proxy.listen_port) goto done;
            for (bk_tcp_route *r = l->routes; r; r = r->next) {
                if (!strcmp(r->ufrag, s->tcp.ufrag)) goto done;
            }
        } else {
            l = open_listener(addr, shared ? BK_MAX_SESSIONS : 8);
            if (!l) goto done;
            if (shared) g_shared_listener = l;
        }
        s->tcp.next = l->routes;
        l->routes = &s->tcp;
        s->listener = l;
    }
done:
    port = s->listener ? (shared ? s->proxy.public_port : s->listener->port) : 0;
    pthread_mutex_unlock(&g_tcp_mu);
    pthread_mutex_unlock(&s->mu);
    return port;
}

// Both s->mu and g_tcp_mu are held when relinquishing a route.
static void release_route_locked(bk_webrtc_session *s) {
    if (s->tcp.fd >= 0) close(s->tcp.fd);
    s->tcp.fd = -1;
    s->ice_tcp_active = 0;
    s->tcp_rx_len = 0;
    s->tcp_tx_len = 0;
    s->tcp_tx_since = 0;
}

static void disconnect_tcp_locked(bk_webrtc_session *s) {
    pthread_mutex_lock(&g_tcp_mu);
    release_route_locked(s);
    pthread_mutex_unlock(&g_tcp_mu);
}

static void unregister_tcp_locked(bk_webrtc_session *s) {
    bk_tcp_listener *l = s->listener;
    if (!l) return;
    pthread_mutex_lock(&g_tcp_mu);
    bk_tcp_route **link = &l->routes;
    while (*link != &s->tcp) link = &(*link)->next;
    *link = s->tcp.next;
    s->listener = NULL;
    if (!l->routes) {
        if (g_shared_listener == l) g_shared_listener = NULL;
        for (size_t i = 0; i < l->capacity; i++) {
            if (l->pending[i].fd >= 0) close(l->pending[i].fd);
        }
        close(l->fd);
        free(l);
    }
    release_route_locked(s);
    pthread_mutex_unlock(&g_tcp_mu);
}

// Read exactly one frame so pipelined DTLS bytes stay on the socket.
// Return 1 for complete, 0 for incomplete, -1 for malformed input or EOF.
static int read_binding(bk_tcp_pending *p) {
    for (;;) {
        size_t want = 2;
        if (p->len >= 2) {
            size_t frame = read_be16(p->data);
            if (frame < 20 || frame > BK_MAX_PKT || (frame & 3)) return -1;
            want += frame;
            if (p->len == want) return 1;
        }
        ssize_t n = recv(p->fd, p->data + p->len, want - p->len, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        if (n <= 0) return -1;
        p->len += (size_t)n;
    }
}

static void poll_listener_locked(bk_webrtc_session *s) {
    bk_tcp_listener *l = s->listener;
    struct timespec ts;
    if (!l || clock_gettime(CLOCK_MONOTONIC, &ts)) return;
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
    pthread_mutex_lock(&g_tcp_mu);
    int budget = 16;
    for (size_t i = 0; i < l->capacity; i++) {
        bk_tcp_pending *p = &l->pending[i];
        if (p->fd < 0 && budget > 0) {
            socklen_t plen = sizeof(p->peer);
            p->fd = accept(l->fd, (struct sockaddr *)&p->peer, &plen);
            if (p->fd < 0) {
                budget = 0;
                continue;
            }
            budget--;
            if (!set_fd_nonblock(p->fd)) {
                close(p->fd);
                p->fd = -1;
                continue;
            }
            int one = 1;
            setsockopt(p->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            p->len = 0;
            p->deadline = now + BK_TCP_HANDSHAKE_MS;
        }
        if (p->fd < 0) continue;
        int status = now >= p->deadline ? -1 : read_binding(p);
        if (status == 0) continue;
        bk_tcp_route *r = status > 0 ?
            authenticate_binding(l->routes, p->data + 2, p->len - 2, 1) : NULL;
        if (r) {
            r->fd = p->fd;
            r->peer = p->peer;
            memcpy(r->transaction, p->data + 10, 12);
        } else {
            close(p->fd);
        }
        p->fd = -1;
    }
    int ready = s->tcp.fd >= 0 && !s->ice_tcp_active;
    pthread_mutex_unlock(&g_tcp_mu);
    if (ready) {
        if (!s->proxy.listen_port &&
            (s->ice_state == JUICE_STATE_CONNECTED || s->ice_state == JUICE_STATE_COMPLETED)) {
            disconnect_tcp_locked(s);
            return;
        }
        s->early_hello.len = 0;
        s->ice_tcp_active = 1;
        if (!send_binding_success_locked(s, s->tcp.transaction)) disconnect_tcp_locked(s);
    }
}

int32_t bk_webrtc_enable_sctp(uint64_t handle, uint16_t local_port, uint16_t remote_port) {
    bk_webrtc_session *s = acquire_session(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);
    if (!s->in_use) {
        pthread_mutex_unlock(&s->mu);
        release_session(s);
        return 0;
    }
    pthread_once(&g_sctp_once, bk_sctp_init);
    s->sctp_enabled = 1;
    s->sctp_local_port = local_port ? local_port : 5000;
    s->sctp_remote_port = remote_port ? remote_port : 5000;
    if (s->dtls_ready && !s->sctp_started) {
        start_sctp_locked(s);
    }
    pthread_mutex_unlock(&s->mu);
    release_session(s);
    return 1;
}

int32_t bk_webrtc_open_datachannel(uint64_t handle,
                                   const uint8_t *label_ptr, size_t label_len,
                                   uint8_t reliable) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !label_ptr || label_len == 0 || label_len >= 64) return 0;
    pthread_mutex_lock(&s->mu);
    char label[64];
    memcpy(label, label_ptr, label_len);
    label[label_len] = '\0';
    if (s->sctp_connected) {
        int ok = send_dcep_open_locked(s, label, reliable ? 1 : 0);
        pthread_mutex_unlock(&s->mu);
        return ok;
    }
    for (int i = 0; i < 4; i++) {
        if (!s->pending_dcs[i].pending) {
            s->pending_dcs[i].pending = 1;
            s->pending_dcs[i].reliable = reliable ? 1 : 0;
            memcpy(s->pending_dcs[i].label, label, label_len + 1);
            pthread_mutex_unlock(&s->mu);
            return 1;
        }
    }
    pthread_mutex_unlock(&s->mu);
    return 0;
}

int32_t bk_webrtc_poll_transport(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);

    // The host services both media queues this turn, subject to its budgets.
    s->inbound_rtp.pending = s->inbound_rtcp.pending = 0;
    sync_wake_locked(s);
    poll_listener_locked(s);
    if (s->ice_tcp_active && !flush_tcp_locked(s)) disconnect_tcp_locked(s);
    if (s->ice_tcp_active) {
        ssize_t n = recv(s->tcp.fd, s->tcp_rx_buf + s->tcp_rx_len,
                         BK_TCP_BUF_CAP - s->tcp_rx_len, 0);
        if (n > 0) {
            s->tcp_rx_len += (size_t)n;
        } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            disconnect_tcp_locked(s);
        }
        size_t used = 0;
        while (s->tcp_rx_len - used >= 2) {
            uint8_t *frame = s->tcp_rx_buf + used + 2;
            size_t len = read_be16(frame - 2);
            if (len > BK_MAX_PKT) {
                disconnect_tcp_locked(s);
                break;
            }
            if (s->tcp_rx_len - used < len + 2) break;
            used += len + 2;
            if (!len) continue; // RFC 4571 null frame
            if (frame[0] <= 3) {
                // STUN indications do not select a transport or require a reply.
                if (len >= 2 && read_be16(frame) == 0x0011) continue;
                pthread_mutex_lock(&g_tcp_mu);
                int valid = authenticate_binding(&s->tcp, frame, len, 0) == &s->tcp;
                pthread_mutex_unlock(&g_tcp_mu);
                if (!valid) {
                    disconnect_tcp_locked(s);
                    break;
                }
                // A congested peer may miss this answer. It checks again.
                send_binding_success_locked(s, frame + 8);
            } else {
                handle_datagram_locked(s, frame, len);
            }
        }
        if (s->ice_tcp_active && used) {
            s->tcp_rx_len -= used;
            memmove(s->tcp_rx_buf, s->tcp_rx_buf + used, s->tcp_rx_len);
        }
    }

    // Drive DTLS timeout & pending DataChannels
    if (s->ssl && !s->dtls_ready) {
        if (DTLSv1_handle_timeout(s->ssl) > 0) {
            flush_dtls_wbio_locked(s);
        }
    } else if (s->dtls_ready) {
        drain_dtls_appdata_locked(s);
        flush_pending_dcs_locked(s);
    }

    pthread_mutex_unlock(&s->mu);
    return 1;
}

void bk_webrtc_destroy(uint64_t handle) {
    if (handle == 0) return;
    bk_webrtc_session *s = NULL;
    pthread_mutex_lock(&g_table_mu);
    for (int i = 0; i < BK_MAX_SESSIONS; i++) {
        if (g_sessions[i] && g_sessions[i]->handle == handle) {
            s = g_sessions[i];
            g_sessions[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_table_mu);
    if (!s) return;

    pthread_mutex_lock(&s->mu);
    s->in_use = 0;
    if (s->wake[0] >= 0) {
        close(s->wake[1]);
        close(s->wake[0]);
        s->wake[0] = -1;
    }
    unregister_tcp_locked(s);
    if (s->sctp_sock) {
        usrsctp_close(s->sctp_sock);
        s->sctp_sock = NULL;
    }
    if (s->sctp_started) {
        usrsctp_deregister_address((void *)(uintptr_t)handle);
        s->sctp_started = 0;
    }
    pthread_mutex_unlock(&s->mu);

    if (s->ice) {
        juice_destroy(s->ice);
        s->ice = NULL;
    }
    pthread_mutex_lock(&s->mu);
    if (s->srtp_in) {
        srtp_dealloc(s->srtp_in);
        s->srtp_in = NULL;
    }
    if (s->srtp_out) {
        srtp_dealloc(s->srtp_out);
        s->srtp_out = NULL;
    }
    if (s->ssl) {
        SSL_free(s->ssl);
        s->ssl = NULL;
    }
    if (s->ssl_ctx) {
        SSL_CTX_free(s->ssl_ctx);
        s->ssl_ctx = NULL;
    }
    flush_sctp_out_locked(s); // only frees: in_use is 0
    free(s->inbound_dc.slots);
    s->inbound_dc.slots = NULL;
    pthread_mutex_unlock(&s->mu);
    release_session(s);
}

int32_t bk_webrtc_local_fingerprint(uint64_t handle, uint8_t *out_ptr, size_t out_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !out_ptr || out_len < 95) return 0;
    memcpy(out_ptr, s->local_fp_str, 95);
    return 95;
}

int32_t bk_webrtc_set_remote_fingerprint(uint64_t handle, const uint8_t *fp_ptr, size_t fp_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !fp_ptr) return 0;
    uint8_t parsed[32];
    if (!parse_sha256_fp(fp_ptr, fp_len, parsed)) return 0;
    pthread_mutex_lock(&s->mu);
    memcpy(s->remote_fp, parsed, 32);
    s->has_remote_fp = 1;
    pthread_mutex_unlock(&s->mu);
    return 1;
}

int32_t bk_webrtc_ice_gather(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !s->ice) return 0;
    // Shared TCP is ICE-lite. Libjuice supplies credentials only in this mode.
    if (s->proxy.listen_port) return 1;
    return juice_gather_candidates(s->ice) == JUICE_ERR_SUCCESS ? 1 : 0;
}

int32_t bk_webrtc_ice_local_sdp(uint64_t handle, uint8_t *out_ptr, size_t out_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !s->ice || !out_ptr || out_len < 16) return 0;
    char buf[JUICE_MAX_SDP_STRING_LEN];
    if (s->proxy.listen_port) {
        // Only the passive public TCP candidate added by the host is reachable.
        int n = snprintf(buf, sizeof(buf), "a=ice-lite\r\na=ice-ufrag:%s\r\na=ice-pwd:%s\r\n",
                         s->tcp.ufrag, s->tcp.pwd);
        if (n < 0 || (size_t)n >= sizeof(buf)) return 0;
    } else if (juice_get_local_description(s->ice, buf, sizeof(buf)) != JUICE_ERR_SUCCESS) {
        return 0;
    }
    size_t n = strlen(buf);
    if (n > out_len) return 0;
    memcpy(out_ptr, buf, n);
    return (int32_t)n;
}

int32_t bk_webrtc_ice_set_remote_sdp(uint64_t handle, const uint8_t *sdp_ptr, size_t sdp_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !s->ice) return 0;
    char *sdp = dup_cstr(sdp_ptr, sdp_len);
    if (!sdp) return 0;
    char remote[BK_ICE_ATTR_CAP] = {0};
    if (!ice_attribute(sdp, "a=ice-ufrag:", remote) ||
        (s->proxy.listen_port && !ice_fragment((const uint8_t *)remote, strlen(remote)))) {
        free(sdp);
        return 0;
    }
    int rc = s->proxy.listen_port ? JUICE_ERR_SUCCESS : juice_set_remote_description(s->ice, sdp);
    if (rc == JUICE_ERR_SUCCESS) {
        pthread_mutex_lock(&s->mu);
        pthread_mutex_lock(&g_tcp_mu);
        if (s->tcp.fd >= 0 && strcmp(s->tcp.remote, remote)) release_route_locked(s);
        memcpy(s->tcp.remote, remote, sizeof(remote));
        pthread_mutex_unlock(&g_tcp_mu);
        pthread_mutex_unlock(&s->mu);
    }
    free(sdp);
    return rc == JUICE_ERR_SUCCESS ? 1 : 0;
}

// libjuice allocates a paced check even for a peer the bound socket cannot reach.
static int ipv6_udp_candidate(const char *cand) {
    char transport[5], address[47];
    struct in6_addr ip;
    return sscanf(cand, "a=candidate:%*s %*s %4s %*s %46s", transport, address) == 2 &&
           !strcasecmp(transport, "udp") && inet_pton(AF_INET6, address, &ip) == 1 &&
           !IN6_IS_ADDR_V4MAPPED(&ip);
}

int32_t bk_webrtc_ice_add_remote_candidate(uint64_t handle, const uint8_t *cand_ptr, size_t cand_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !s->ice) return 0;
    if (s->proxy.listen_port) return cand_ptr && cand_len;
    char *cand = dup_cstr(cand_ptr, cand_len);
    if (!cand) return 0;
    int rc = s->direct_ipv4 && ipv6_udp_candidate(cand)
                 ? JUICE_ERR_IGNORED : juice_add_remote_candidate(s->ice, cand);
    free(cand);
    return rc == JUICE_ERR_SUCCESS ? 1 : 0;
}

int32_t bk_webrtc_ice_remote_gathering_done(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !s->ice) return 0;
    if (s->proxy.listen_port) return 1;
    return juice_set_remote_gathering_done(s->ice) == JUICE_ERR_SUCCESS ? 1 : 0;
}

int32_t bk_webrtc_ice_pop_local_candidate(uint64_t handle, uint8_t *out_ptr, size_t out_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !out_ptr) return 0;
    pthread_mutex_lock(&s->mu);
    int32_t n = queue_pop(&s->local_candidates, out_ptr, out_len);
    pthread_mutex_unlock(&s->mu);
    return n;
}

int32_t bk_webrtc_ice_state(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);
    int tcp_active = s->ice_tcp_active;
    pthread_mutex_unlock(&s->mu);
    if (tcp_active) return (int32_t)JUICE_STATE_CONNECTED;
    if (s->proxy.listen_port) return (int32_t)JUICE_STATE_CONNECTING;
    if (!s->ice) return 0;
    return (int32_t)juice_get_state(s->ice);
}

int32_t bk_webrtc_ice_tcp_active(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);
    int active = s->ice_tcp_active ? 1 : 0;
    pthread_mutex_unlock(&s->mu);
    return active;
}

int32_t bk_webrtc_tcp_poll_fd(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s) return -1;
    pthread_mutex_lock(&s->mu);
    // During setup a UDP callback can still replace the TCP route.
    int fd = s->ice_tcp_active && s->dtls_ready ? s->tcp.fd : -1;
    pthread_mutex_unlock(&s->mu);
    return fd;
}

int32_t bk_webrtc_dtls_step(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);
    int32_t st = drive_dtls_locked(s);
    pthread_mutex_unlock(&s->mu);
    return st;
}

int32_t bk_webrtc_feed_datagram(uint64_t handle, const uint8_t *data_ptr, size_t data_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !data_ptr) return 0;
    pthread_mutex_lock(&s->mu);
    int ok = handle_datagram_locked(s, data_ptr, data_len);
    pthread_mutex_unlock(&s->mu);
    return ok ? 1 : 0;
}

int32_t bk_webrtc_pop_outbound(uint64_t handle, uint8_t *out_ptr, size_t out_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !out_ptr) return 0;
    pthread_mutex_lock(&s->mu);
    int32_t n = queue_pop(&s->outbound_wire, out_ptr, out_len);
    pthread_mutex_unlock(&s->mu);
    return n;
}

int32_t bk_webrtc_send_rtp(uint64_t handle, const uint8_t *rtp_ptr, size_t rtp_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !rtp_ptr || rtp_len < 12 || rtp_len + SRTP_MAX_TRAILER_LEN > BK_MAX_PKT) return 0;
    pthread_mutex_lock(&s->mu);
    if (!s->dtls_ready || !s->srtp_out) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    uint8_t buf[BK_MAX_PKT];
    memcpy(buf, rtp_ptr, rtp_len);
    int len = (int)rtp_len;
    if (srtp_protect(s->srtp_out, buf, &len) != srtp_err_status_ok) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    s->stat_protected++;
    int ok = send_wire_locked(s, buf, (size_t)len);
    pthread_mutex_unlock(&s->mu);
    return ok ? (int32_t)len : 0;
}

int32_t bk_webrtc_recv_rtp(uint64_t handle, uint8_t *out_ptr, size_t out_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !out_ptr) return 0;
    pthread_mutex_lock(&s->mu);
    int32_t n = queue_pop(&s->inbound_rtp, out_ptr, out_len);
    s->inbound_rtp.pending = 0;
    sync_wake_locked(s);
    pthread_mutex_unlock(&s->mu);
    return n;
}

int32_t bk_webrtc_send_rtcp(uint64_t handle, const uint8_t *rtcp_ptr, size_t rtcp_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !rtcp_ptr || rtcp_len < 8 || rtcp_len + SRTP_MAX_TRAILER_LEN + 4 > BK_MAX_PKT) return 0;
    pthread_mutex_lock(&s->mu);
    if (!s->dtls_ready || !s->srtp_out) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    uint8_t buf[BK_MAX_PKT];
    memcpy(buf, rtcp_ptr, rtcp_len);
    int len = (int)rtcp_len;
    if (srtp_protect_rtcp(s->srtp_out, buf, &len) != srtp_err_status_ok) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    s->stat_rtcp_protected++;
    int ok = send_wire_locked(s, buf, (size_t)len);
    pthread_mutex_unlock(&s->mu);
    return ok ? (int32_t)len : 0;
}

int32_t bk_webrtc_recv_rtcp(uint64_t handle, uint8_t *out_ptr, size_t out_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !out_ptr) return 0;
    pthread_mutex_lock(&s->mu);
    int32_t n = queue_pop(&s->inbound_rtcp, out_ptr, out_len);
    s->inbound_rtcp.pending = 0;
    sync_wake_locked(s);
    pthread_mutex_unlock(&s->mu);
    return n;
}

int32_t bk_webrtc_send_dc(uint64_t handle, const uint8_t *data_ptr, size_t data_len, uint8_t reliable) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !data_ptr || data_len == 0 || data_len > BK_DC_MAX_MSG) return 0;
    pthread_mutex_lock(&s->mu);
    if (!s->sctp_connected || !s->sctp_sock) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    uint16_t sid = 0;
    uint8_t unordered = 0;
    uint8_t partial_rtx = 0;
    if (reliable) {
        if (!s->reliable_open) {
            pthread_mutex_unlock(&s->mu);
            return 0;
        }
        sid = s->reliable_sid;
    } else {
        if (s->lossy_open) {
            sid = s->lossy_sid;
            // RFC 8832 section 6: until the peer answers our OPEN, data must stay
            // ordered so it cannot arrive before the OPEN.
            unordered = s->lossy_answered;
            partial_rtx = 1;
        } else if (s->reliable_open) {
            sid = s->reliable_sid;
        } else {
            pthread_mutex_unlock(&s->mu);
            return 0;
        }
    }
    int ok = sctp_send_raw_locked(s, sid, BK_PPID_BINARY, unordered, partial_rtx, data_ptr, data_len);
    if (ok) s->stat_dc_sent++;
    pthread_mutex_unlock(&s->mu);
    return ok ? (int32_t)data_len : 0;
}

int32_t bk_webrtc_recv_dc(uint64_t handle, uint8_t *out_ptr, size_t out_len, uint8_t *out_reliable) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !out_ptr) return 0;
    pthread_mutex_lock(&s->mu);
    int32_t n = dc_queue_pop(&s->inbound_dc, out_ptr, out_len, out_reliable);
    sync_wake_locked(s);
    pthread_mutex_unlock(&s->mu);
    return n;
}

int32_t bk_webrtc_dc_state(uint64_t handle) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);
    int32_t mask = 0;
    if (s->sctp_connected) mask |= 1;
    if (s->reliable_open) mask |= 2;
    if (s->lossy_open) mask |= 4;
    if (s->inbound_dc.lost && s->inbound_dc.count == 0) mask |= 8;
    pthread_mutex_unlock(&s->mu);
    return mask;
}

int32_t bk_webrtc_stats(uint64_t handle, uint64_t *out_stats, size_t stats_len) {
    bk_webrtc_session *s = lookup_session(handle);
    if (!s || !out_stats || stats_len < 4) return 0;
    pthread_mutex_lock(&s->mu);
    out_stats[0] = s->stat_protected;
    out_stats[1] = s->stat_unprotected;
    out_stats[2] = s->dtls_ready;
    out_stats[3] = s->fp_verified;
    if (stats_len >= 8) {
        out_stats[4] = s->stat_rtcp_protected;
        out_stats[5] = s->stat_rtcp_unprotected;
        out_stats[6] = s->stat_dc_sent;
        out_stats[7] = s->stat_dc_received;
    }
    pthread_mutex_unlock(&s->mu);
    return 1;
}
