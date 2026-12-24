/* kernel/crypto/blake2b.h: BLAKE2b (RFC 7693), DDR-1234.
 *
 * Argon2id is built on it. Everything derived from the input stays in the
 * context, also the working values, so that the caller can wipe it. */
#pragma once
#include <stdint.h>

typedef struct {
    uint64_t h[8];          /* the state */
    uint64_t v[16], m[16];  /* working values of one block */
    uint64_t lo, hi;        /* bytes hashed so far */
    uint8_t  buf[128];
    uint32_t len;           /* bytes in buf */
    uint32_t outlen;
} blake2b_ctx;

/* outlen: 1 to 64 bytes. keylen: 0 to 64 bytes. 0, or -1 for other lengths. */
int  blake2b_init(blake2b_ctx *c, uint32_t outlen, const uint8_t *key, uint32_t keylen);
void blake2b_update(blake2b_ctx *c, const uint8_t *in, uint64_t n);
void blake2b_final(blake2b_ctx *c, uint8_t *out);
