#ifndef BK_NET_H
#define BK_NET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bind IPv4 TCP listener (port=0 picks an ephemeral port written to *bound_port).
// Returns fd >= 0 on success, -1 on failure.
int32_t bk_net_listen(const uint8_t *host_ptr, size_t host_len, uint16_t port, uint16_t *bound_port);

// Poll + accept with timeout_ms. Returns client fd >= 0, -1 on timeout, -2 on error.
// Reads on the client fail with -2 about 30 s after its host or network vanishes.
int32_t bk_net_accept(int32_t listen_fd, int32_t timeout_ms);

// Connect IPv4 TCP client. Returns fd >= 0 on success, -1 on failure.
int32_t bk_net_connect(const uint8_t *host_ptr, size_t host_len, uint16_t port);

// Poll + read up to buf_len bytes. Returns >0 bytes, 0 on EOF, -1 on timeout, -2 on error.
int32_t bk_net_read(int32_t fd, uint8_t *buf_ptr, size_t buf_len, int32_t timeout_ms);

// Raise this process's soft open-file limit to want, or as near as the hard limit allows.
// Never lowers it. Returns 1 if at least want files may now be open, 0 otherwise.
int32_t bk_net_raise_fd_limit(uint32_t want);

// Set fd to non-blocking mode. Returns 1 on success, 0 on error.
int32_t bk_net_set_nonblock(int32_t fd);

// Non-blocking recv. Returns >0 bytes, 0 on EOF, -1 on EAGAIN/EWOULDBLOCK, -2 on error.
int32_t bk_net_try_read(int32_t fd, uint8_t *buf_ptr, size_t buf_len);

// Interest and readiness bits for bk_net_poll_fds.
#define BK_NET_READ 1u
#define BK_NET_WRITE 2u
#define BK_NET_MAX_POLL_FDS 1024

// Poll up to BK_NET_MAX_POLL_FDS fds. interest[i] and ready_out[i] hold BK_NET_READ | BK_NET_WRITE bits;
// a closed or failed fd is reported ready for everything in its interest.
// Returns number of ready fds >= 0, or -1 on error.
int32_t bk_net_poll_fds(const int32_t *fds, size_t fds_len, const uint8_t *interest, size_t interest_len,
                        int32_t timeout_ms, uint8_t *ready_out, size_t ready_len);

// One send on a non-blocking fd. Returns >0 bytes accepted, which may be fewer than buf_len,
// -1 when the socket cannot take any now, -2 on error. Never waits.
int32_t bk_net_try_write(int32_t fd, const uint8_t *buf_ptr, size_t buf_len);

// Write all bytes, waiting up to 1 s for each stall. Returns 1 on success, 0 on error.
// Never call this from the daemon loop: every tenant would wait with it.
int32_t bk_net_write_all(int32_t fd, const uint8_t *buf_ptr, size_t buf_len);

void bk_net_close(int32_t fd);

// Check that path is a regular file with no group/other permissions (mode & 0077 == 0).
// Returns 1 if valid 0600-or-stricter regular file, 0 otherwise.
int32_t bk_net_file_is_private(const uint8_t *path_ptr, size_t path_len);

// Current Unix epoch milliseconds (CLOCK_REALTIME).
uint64_t bk_net_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* BK_NET_H */
