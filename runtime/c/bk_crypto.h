#ifndef BK_CRYPTO_H
#define BK_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Established OpenSSL crypto helpers (zero custom crypto).
// All functions return 1 on success, 0 on failure.
int32_t bk_hmac_sha256(const uint8_t *key_ptr, size_t key_len,
                       const uint8_t *msg_ptr, size_t msg_len,
                       uint8_t *out_ptr, size_t out_len);

int32_t bk_sha256(const uint8_t *msg_ptr, size_t msg_len,
                  uint8_t *out_ptr, size_t out_len);

int32_t bk_sha1(const uint8_t *msg_ptr, size_t msg_len,
                uint8_t *out_ptr, size_t out_len);

int32_t bk_random_bytes(uint8_t *out_ptr, size_t out_len);

// Constant-time byte equality via OpenSSL CRYPTO_memcmp (1 = equal, 0 = not equal).
int32_t bk_const_time_eq(const uint8_t *a_ptr, size_t a_len,
                         const uint8_t *b_ptr, size_t b_len);

// Base64 standard encoding (for RFC 6455 Sec-WebSocket-Accept) using OpenSSL EVP_EncodeBlock.
// Returns output length (>0) or 0 on error.
int32_t bk_base64_encode(const uint8_t *in_ptr, size_t in_len,
                         uint8_t *out_ptr, size_t out_len);

#ifdef __cplusplus
}
#endif

#endif /* BK_CRYPTO_H */
