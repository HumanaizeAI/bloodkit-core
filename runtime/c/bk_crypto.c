#include "bk_crypto.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

int32_t bk_hmac_sha256(const uint8_t *key_ptr, size_t key_len,
                       const uint8_t *msg_ptr, size_t msg_len,
                       uint8_t *out_ptr, size_t out_len) {
    if (!out_ptr || out_len < 32) {
        return 0;
    }
    if ((key_len > 0 && !key_ptr) || (msg_len > 0 && !msg_ptr)) {
        return 0;
    }
    static const uint8_t empty = 0;
    const uint8_t *k = key_ptr ? key_ptr : &empty;
    const uint8_t *m = msg_ptr ? msg_ptr : &empty;
    unsigned int mac_len = 0;
    unsigned char *res = HMAC(EVP_sha256(), k, (int)key_len, m, msg_len, out_ptr, &mac_len);
    return (res != NULL && mac_len == 32) ? 1 : 0;
}

int32_t bk_sha256(const uint8_t *msg_ptr, size_t msg_len,
                  uint8_t *out_ptr, size_t out_len) {
    if (!out_ptr || out_len < 32) {
        return 0;
    }
    if (msg_len > 0 && !msg_ptr) {
        return 0;
    }
    static const uint8_t empty = 0;
    const uint8_t *m = msg_ptr ? msg_ptr : &empty;
    unsigned int digest_len = 0;
    int ok = EVP_Digest(m, msg_len, out_ptr, &digest_len, EVP_sha256(), NULL);
    return (ok == 1 && digest_len == 32) ? 1 : 0;
}

int32_t bk_sha1(const uint8_t *msg_ptr, size_t msg_len,
                uint8_t *out_ptr, size_t out_len) {
    if (!out_ptr || out_len < 20) {
        return 0;
    }
    if (msg_len > 0 && !msg_ptr) {
        return 0;
    }
    static const uint8_t empty = 0;
    const uint8_t *m = msg_ptr ? msg_ptr : &empty;
    unsigned int digest_len = 0;
    int ok = EVP_Digest(m, msg_len, out_ptr, &digest_len, EVP_sha1(), NULL);
    return (ok == 1 && digest_len == 20) ? 1 : 0;
}

int32_t bk_random_bytes(uint8_t *out_ptr, size_t out_len) {
    if (out_len == 0) {
        return 1;
    }
    if (!out_ptr) {
        return 0;
    }
    return RAND_bytes(out_ptr, (int)out_len) == 1 ? 1 : 0;
}

int32_t bk_const_time_eq(const uint8_t *a_ptr, size_t a_len,
                         const uint8_t *b_ptr, size_t b_len) {
    if (a_len != b_len) {
        return 0;
    }
    if (a_len == 0) {
        return 1;
    }
    if (!a_ptr || !b_ptr) {
        return 0;
    }
    return CRYPTO_memcmp(a_ptr, b_ptr, a_len) == 0 ? 1 : 0;
}

int32_t bk_base64_encode(const uint8_t *in_ptr, size_t in_len,
                         uint8_t *out_ptr, size_t out_len) {
    if (!out_ptr || (in_len > 0 && !in_ptr)) {
        return 0;
    }
    size_t needed = 4 * ((in_len + 2) / 3) + 1;
    if (out_len < needed) {
        return 0;
    }
    static const uint8_t empty = 0;
    const uint8_t *src = in_ptr ? in_ptr : &empty;
    int written = EVP_EncodeBlock(out_ptr, src, (int)in_len);
    return written > 0 ? (int32_t)written : 0;
}
