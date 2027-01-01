#ifndef BK_WEBRTC_H
#define BK_WEBRTC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Established native WebRTC media + DataChannel transport shim:
// - ICE / STUN / TURN (UDP): libjuice
// - Passive ICE-TCP (RFC 6544 + RFC 4571 + RFC 5389 STUN HMAC-SHA1 via OpenSSL)
// - DTLS 1.2 + RFC 5764 DTLS-SRTP + ECDSA P-256 fingerprint verification: OpenSSL
// - RFC 3711 SRTP / SRTCP: Cisco libsrtp2
// - RFC 8831 / RFC 8832 WebRTC DataChannels (SCTP + DCEP): libusrsctp
// Zero custom cryptography.

// Role: 0 = DTLS server (a=setup:passive), 1 = DTLS client (a=setup:active)
// Mode: 0 = memory-pipe deterministic transport (no sockets), 1 = live libjuice ICE UDP/TURN
// Returns opaque non-zero handle on success, 0 on failure.
uint64_t bk_webrtc_create(uint8_t is_client, uint8_t use_ice,
                          const uint8_t *bind_addr_ptr, size_t bind_addr_len,
                          const uint8_t *stun_host_ptr, size_t stun_host_len,
                          uint16_t stun_port);

// Optionally override DTLS role before handshake completes (0 = server/passive, 1 = client/active).
int32_t bk_webrtc_set_dtls_role(uint64_t handle, uint8_t is_client);

// Configure optional TURN server on a live ICE session. Returns 1 on success, 0 on failure.
int32_t bk_webrtc_add_turn(uint64_t handle,
                           const uint8_t *host_ptr, size_t host_len,
                           uint16_t port,
                           const uint8_t *user_ptr, size_t user_len,
                           const uint8_t *pass_ptr, size_t pass_len);

// Enable RFC 6544 passive ICE-TCP listener on bind_addr:port (port=0 picks ephemeral).
// Set BLOODKIT_TCP_LISTEN_PORT, BLOODKIT_TCP_PUBLIC_PORT and BLOODKIT_TCP_PUBLIC_IP
// together before creating ICE sessions to share one IPv4 wildcard listener.
// Pass the advertised IPv4 as bind_addr in that mode. ICE-lite skips UDP checks
// and gathering. Returns the advertised port (otherwise the bound port), 0 on failure.
// A socket becomes active only after a valid authenticated ICE Binding request.
uint16_t bk_webrtc_enable_ice_tcp(uint64_t handle,
                                  const uint8_t *bind_addr_ptr, size_t bind_addr_len,
                                  uint16_t port);

// Enable RFC 8831/8832 libusrsctp DataChannels over DTLS (standard WebRTC ports: 5000, 5000).
// Returns 1 on success, 0 on failure.
int32_t bk_webrtc_enable_sctp(uint64_t handle, uint16_t local_port, uint16_t remote_port);

// Borrow a poll-only descriptor for the publisher until destroy, or -1 on failure.
// POLLIN means data or a media burst arrived. Service the transport, never read the fd.
int32_t bk_webrtc_dc_poll_fd(uint64_t handle);

// Host thread only. Borrow for one POLLIN wait before servicing the transport.
// Returns -1 until the selected TCP route is stable. Never read or close this fd.
int32_t bk_webrtc_tcp_poll_fd(uint64_t handle);

// Open a WebRTC DataChannel via DCEP (RFC 8832) once SCTP is connected (or queues until connected).
// reliable: 1 = ordered reliable (_reliable), 0 = unordered partial-reliable (_lossy).
// Returns 1 on success, 0 on failure.
int32_t bk_webrtc_open_datachannel(uint64_t handle,
                                   const uint8_t *label_ptr, size_t label_len,
                                   uint8_t reliable);

// Poll passive ICE-TCP listener/connection, DTLS timers, and SCTP pending opens.
// Returns 1 if transport is active/healthy, 0 on error.
int32_t bk_webrtc_poll_transport(uint64_t handle);

void bk_webrtc_destroy(uint64_t handle);

// Copy local SHA-256 certificate fingerprint ("AA:BB:...") into out_ptr. Returns length or 0.
int32_t bk_webrtc_local_fingerprint(uint64_t handle, uint8_t *out_ptr, size_t out_len);

// Set expected remote SHA-256 fingerprint ("AA:BB:...") from remote SDP. Returns 1 on success.
int32_t bk_webrtc_set_remote_fingerprint(uint64_t handle, const uint8_t *fp_ptr, size_t fp_len);

// Live ICE description / candidate operations (when use_ice == 1).
int32_t bk_webrtc_ice_gather(uint64_t handle);
int32_t bk_webrtc_ice_local_sdp(uint64_t handle, uint8_t *out_ptr, size_t out_len);
int32_t bk_webrtc_ice_set_remote_sdp(uint64_t handle, const uint8_t *sdp_ptr, size_t sdp_len);
int32_t bk_webrtc_ice_add_remote_candidate(uint64_t handle, const uint8_t *cand_ptr, size_t cand_len);
int32_t bk_webrtc_ice_remote_gathering_done(uint64_t handle);
// Pop next locally gathered ICE candidate SDP line. Returns length, 0 if empty.
int32_t bk_webrtc_ice_pop_local_candidate(uint64_t handle, uint8_t *out_ptr, size_t out_len);
// Returns juice_state_t (3 = CONNECTED, 4 = COMPLETED, 5 = FAILED), or 3 if passive ICE-TCP is active.
int32_t bk_webrtc_ice_state(uint64_t handle);
// Returns 1 if passive ICE-TCP is actively carrying traffic, 0 otherwise.
int32_t bk_webrtc_ice_tcp_active(uint64_t handle);

// Drive DTLS handshake (step). Returns:
//   2 = DTLS + SRTP ready (fingerprint verified, libsrtp2 sessions active)
//   1 = handshake in progress
//   0 = error / fingerprint mismatch / closed
int32_t bk_webrtc_dtls_step(uint64_t handle);

// Memory-pipe transport I/O (used for deterministic offline tests or custom transports):
int32_t bk_webrtc_feed_datagram(uint64_t handle, const uint8_t *data_ptr, size_t data_len);
int32_t bk_webrtc_pop_outbound(uint64_t handle, uint8_t *out_ptr, size_t out_len);

// Protect a plaintext RTP packet with libsrtp2 and send. Returns protected length or 0 on error.
int32_t bk_webrtc_send_rtp(uint64_t handle, const uint8_t *rtp_ptr, size_t rtp_len);
// Pop next decrypted inbound RTP packet. Returns length or 0 if empty.
int32_t bk_webrtc_recv_rtp(uint64_t handle, uint8_t *out_ptr, size_t out_len);

// Protect a plaintext RTCP packet with libsrtp2 (SRTCP) and send. Returns protected length or 0 on error.
int32_t bk_webrtc_send_rtcp(uint64_t handle, const uint8_t *rtcp_ptr, size_t rtcp_len);
// Pop next decrypted inbound RTCP packet (unprotected by libsrtp2). Returns length or 0 if empty.
int32_t bk_webrtc_recv_rtcp(uint64_t handle, uint8_t *out_ptr, size_t out_len);

// Send a binary WebRTC DataChannel message over libusrsctp (PPID 53).
// reliable: 1 = _reliable channel, 0 = _lossy channel. Returns bytes sent or 0 on error/not ready.
int32_t bk_webrtc_send_dc(uint64_t handle, const uint8_t *data_ptr, size_t data_len, uint8_t reliable);
// Pop next inbound WebRTC DataChannel message. Writes 1 (_reliable) or 0 (_lossy) into *out_reliable.
// Returns payload length or 0 if empty.
int32_t bk_webrtc_recv_dc(uint64_t handle, uint8_t *out_ptr, size_t out_len, uint8_t *out_reliable);
// Returns bitmask: bit 0 = SCTP connected, bit 1 = _reliable DC open, bit 2 = _lossy DC open,
// bit 3 = the inbound queue overflowed and lost a reliable message. Bit 3 is set once every message
// before the loss has been read; no later message is accepted, so the session must be ended.
int32_t bk_webrtc_dc_state(uint64_t handle);

// Query counters:
//   out_stats[0] = srtp_protected
//   out_stats[1] = srtp_unprotected
//   out_stats[2] = dtls_ready
//   out_stats[3] = fp_verified
//   out_stats[4] = srtcp_protected (if stats_len >= 8)
//   out_stats[5] = srtcp_unprotected
//   out_stats[6] = dc_sent
//   out_stats[7] = dc_received
int32_t bk_webrtc_stats(uint64_t handle, uint64_t *out_stats, size_t stats_len);

#ifdef __cplusplus
}
#endif

#endif /* BK_WEBRTC_H */
