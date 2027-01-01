// Offline test of RFC 8832 section 6 send ordering. It includes the runtime
// source so synthetic SCTP events reach the real receive callback and each
// outbound send is recorded, with no peer, socket, timer or clock.
#include <assert.h>
#include <stdio.h>
#include <usrsctp.h>

static struct {
    int count;
    uint16_t sid, flags;
    uint32_t ppid;
    unsigned policy, retransmits;
} sent;

static ssize_t record_sendv(struct socket *sock, const void *data, size_t len,
                            struct sockaddr *to, int addrs, void *info,
                            socklen_t info_len, unsigned int type, int flags) {
    (void)sock; (void)data; (void)to; (void)addrs; (void)flags;
    assert(type == SCTP_SENDV_SPA && info_len == sizeof(struct sctp_sendv_spa));
    const struct sctp_sendv_spa *spa = info;
    sent.count++;
    sent.sid = spa->sendv_sndinfo.snd_sid;
    sent.flags = spa->sendv_sndinfo.snd_flags;
    sent.ppid = ntohl(spa->sendv_sndinfo.snd_ppid);
    int pr = (spa->sendv_flags & SCTP_SEND_PRINFO_VALID) != 0;
    sent.policy = pr ? spa->sendv_prinfo.pr_policy : 0;
    sent.retransmits = pr ? spa->sendv_prinfo.pr_value : 0;
    return (ssize_t)len;
}
#define usrsctp_sendv record_sendv
#include "bk_webrtc.c"

static const uint8_t ACK[] = {BK_DCEP_ACK};
static const uint8_t DATA[] = {1, 2, 3};

static bk_webrtc_session *connected(int is_client) {
    uint64_t id = bk_webrtc_create((uint8_t)is_client, 0, NULL, 0, NULL, 0, 0);
    bk_webrtc_session *s = lookup_session(id);
    assert(s);
    s->sctp_sock = (struct socket *)s; // Never dereferenced: sends are recorded.
    s->sctp_connected = 1;
    s->next_sid = is_client ? 0 : 1;
    return s;
}

static void finish(bk_webrtc_session *s) {
    s->sctp_sock = NULL;
    bk_webrtc_destroy(s->handle);
}

static void open_channel(bk_webrtc_session *s, const char *label, int reliable) {
    assert(bk_webrtc_open_datachannel(s->handle, (const uint8_t *)label,
                                      strlen(label), (uint8_t)reliable));
    assert(sent.ppid == BK_PPID_DCEP && !(sent.flags & SCTP_UNORDERED));
}

static void receive(bk_webrtc_session *s, uint16_t sid, uint32_t ppid,
                    const uint8_t *data, size_t len) {
    void *copy = malloc(len);
    assert(copy);
    memcpy(copy, data, len);
    struct sctp_rcvinfo rcv = {0};
    rcv.rcv_sid = sid;
    rcv.rcv_ppid = htonl(ppid);
    union sctp_sockstore addr;
    memset(&addr, 0, sizeof(addr));
    usrsctp_recv_cb(NULL, addr, copy, len, rcv, MSG_EOR, (void *)(uintptr_t)s->handle);
}

static void expect_send(bk_webrtc_session *s, int reliable, uint16_t sid, int unordered) {
    int before = sent.count;
    assert(bk_webrtc_send_dc(s->handle, DATA, sizeof(DATA), (uint8_t)reliable) == sizeof(DATA));
    assert(sent.count == before + 1 && sent.ppid == BK_PPID_BINARY && sent.sid == sid);
    assert(!!(sent.flags & SCTP_UNORDERED) == unordered);
    // Ordering must not change the channel's one-retransmit reliability.
    assert(sent.policy == (reliable ? 0u : (unsigned)SCTP_PR_SCTP_RTX));
    assert(sent.retransmits == (reliable ? 0u : 1u));
}

int main(void) {
    // Opener: ordered until the ACK for the lossy stream, not another stream.
    bk_webrtc_session *s = connected(0);
    open_channel(s, "_reliable", 1);
    open_channel(s, "_lossy", 0);
    expect_send(s, 0, 3, 0);
    receive(s, 1, BK_PPID_DCEP, ACK, sizeof(ACK));
    receive(s, 1, BK_PPID_BINARY, DATA, sizeof(DATA));
    expect_send(s, 0, 3, 0);
    receive(s, 3, BK_PPID_DCEP, ACK, sizeof(ACK));
    expect_send(s, 0, 3, 1);
    expect_send(s, 1, 1, 0);
    // A reopened channel uses a new stream and needs its own ACK.
    open_channel(s, "_lossy", 0);
    expect_send(s, 0, 5, 0);
    receive(s, 3, BK_PPID_DCEP, ACK, sizeof(ACK));
    expect_send(s, 0, 5, 0);
    receive(s, 5, BK_PPID_DCEP, ACK, sizeof(ACK));
    expect_send(s, 0, 5, 1);
    finish(s);

    // The DTLS client's first stream is zero, also the unused channel's initial SID.
    s = connected(1);
    open_channel(s, "_lossy", 0);
    receive(s, 0, BK_PPID_DCEP, ACK, sizeof(ACK));
    assert(bk_webrtc_dc_state(s->handle) == (1 | 4));
    assert(bk_webrtc_send_dc(s->handle, DATA, sizeof(DATA), 1) == 0);
    expect_send(s, 0, 0, 1);
    receive(s, 0, BK_PPID_BINARY, DATA, sizeof(DATA));
    uint8_t out[sizeof(DATA)], reliable = 1;
    assert(bk_webrtc_recv_dc(s->handle, out, sizeof(out), &reliable) == sizeof(DATA));
    assert(!reliable && !memcmp(out, DATA, sizeof(DATA)));
    finish(s);

    s = connected(1);
    open_channel(s, "_reliable", 1);
    receive(s, 0, BK_PPID_DCEP, ACK, sizeof(ACK));
    assert(bk_webrtc_dc_state(s->handle) == (1 | 2));
    expect_send(s, 1, 0, 0);
    finish(s);

    // Any other message on the stream also proves the peer handled the OPEN.
    s = connected(1);
    open_channel(s, "_lossy", 0);
    expect_send(s, 0, 0, 0);
    receive(s, 0, BK_PPID_BINARY, DATA, sizeof(DATA));
    expect_send(s, 0, 0, 1);
    finish(s);

    // Acceptor: the peer's OPEN is itself a received message on the stream.
    static const uint8_t OPEN[] = {BK_DCEP_OPEN, 0x81, 0, 0, 0, 0, 0, 1, 0, 6, 0, 0,
                                   '_', 'l', 'o', 's', 's', 'y'};
    s = connected(0);
    receive(s, 2, BK_PPID_DCEP, OPEN, sizeof(OPEN));
    assert(sent.ppid == BK_PPID_DCEP && sent.sid == 2 && !(sent.flags & SCTP_UNORDERED));
    expect_send(s, 0, 2, 1);
    finish(s);

    puts("PASS lossy DataChannel stays ordered until the peer answers its OPEN");
    return 0;
}
