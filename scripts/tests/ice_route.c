// Inject receive events directly so these guards have no socket or timer dependency.
#include <assert.h>
#include <stdio.h>
#include "bk_webrtc.c"

int main(void) {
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
