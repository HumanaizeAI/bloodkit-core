// Inject receive events directly so these guards have no socket or timer dependency.
#include <assert.h>
#include <stdio.h>
#include <juice/juice.h>
#include <openssl/ssl.h>

static int sends;
static int record_send(juice_agent_t *agent, const char *data, size_t len) {
    (void)agent;
    if (!sends) {
        assert(len > 13 && data[0] == SSL3_RT_HANDSHAKE);
        assert(data[13] == SSL3_MT_SERVER_HELLO);
    }
    sends++;
    return JUICE_ERR_SUCCESS;
}
#define juice_send record_send
#include "bk_webrtc.c"

static void early_client_hello(juice_state_t next) {
    uint64_t client = bk_webrtc_create(1, 0, NULL, 0, NULL, 0, 0);
    uint64_t server = bk_webrtc_create(0, 0, NULL, 0, NULL, 0, 0);
    bk_webrtc_session *s = lookup_session(server);
    assert(client && s);
    s->use_ice = 1;
    s->ice = (juice_agent_t *)s; // Only record_send sees this stand-in.
    sends = 0;
    on_ice_state(s->ice, JUICE_STATE_CONNECTING, s);
    assert(bk_webrtc_dtls_step(client) == 1);
    uint8_t hello[BK_MAX_PKT];
    int n = bk_webrtc_pop_outbound(client, hello, sizeof hello);
    assert(n > 13 && hello[13] == SSL3_MT_CLIENT_HELLO);
    on_ice_recv(s->ice, (const char *)hello, n, s);
    memset(hello, 0, sizeof hello); // libjuice owns the receive buffer.
    assert(bk_webrtc_dtls_step(server) == 1);
    assert(sends == 0);

    on_ice_state(s->ice, next, s);
    if (next == JUICE_STATE_FAILED) {
        on_ice_state(s->ice, JUICE_STATE_CONNECTING, s);
        on_ice_state(s->ice, JUICE_STATE_CONNECTED, s);
        assert(sends == 0);
    } else {
        assert(sends > 0 && !s->dtls_ready && !s->fp_verified);
    }
    int flight = sends;
    on_ice_state(s->ice, JUICE_STATE_COMPLETED, s);
    assert(sends == flight);
    s->ice = NULL;
    bk_webrtc_destroy(server);
    bk_webrtc_destroy(client);
}

int main(void) {
    early_client_hello(JUICE_STATE_CONNECTED);
    early_client_hello(JUICE_STATE_COMPLETED);
    early_client_hello(JUICE_STATE_FAILED);
    bk_webrtc_session *s = calloc(1, sizeof(*s));
    assert(s && pthread_mutex_init(&s->mu, NULL) == 0);
    s->tcp.fd = -1;
    s->ice_tcp_active = 1;
    s->rbio = BIO_new(BIO_s_mem());
    assert(s->rbio);
    // A possible DTLS handshake record arriving before the UDP checks finish.
    const char handshake[14] = {22, (char)0xfe, (char)0xfd, [12] = 1, [13] = 1};
    s->ice_state = JUICE_STATE_CONNECTING;
    on_ice_recv(NULL, handshake, sizeof handshake, s);
    assert(s->ice_tcp_active);
    s->ice_state = JUICE_STATE_CONNECTED;
    on_ice_recv(NULL, handshake, 12, s);
    assert(s->ice_tcp_active);
    const char media[14] = {(char)0x80};
    on_ice_recv(NULL, media, sizeof media, s);
    assert(s->ice_tcp_active);
    s->proxy.listen_port = 7881;
    on_ice_recv(NULL, handshake, sizeof handshake, s);
    assert(s->ice_tcp_active);
    s->proxy.listen_port = 0;
    s->dtls_ready = 1;
    on_ice_recv(NULL, handshake, sizeof handshake, s);
    assert(s->ice_tcp_active);
    assert(BIO_ctrl_pending(s->rbio) == 0);
    BIO_free(s->rbio);
    pthread_mutex_destroy(&s->mu);
    free(s);
    puts("PASS active TCP survives early UDP, media, proxy traffic and late handshakes");
}
