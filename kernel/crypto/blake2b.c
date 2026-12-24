/* kernel/crypto/blake2b.c: BLAKE2b (RFC 7693), DDR-1234.
 *
 * Bytes are combined with shifts, so the machine's byte order does not matter.
 * No branch and no table index depends on the data. */
#include "blake2b.h"

static const uint64_t iv[8] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL
};

static const uint8_t sigma[10][16] = {
    {  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15 },
    { 14, 10,  4,  8,  9, 15, 13,  6,  1, 12,  0,  2, 11,  7,  5,  3 },
    { 11,  8, 12,  0,  5,  2, 15, 13, 10, 14,  3,  6,  7,  1,  9,  4 },
    {  7,  9,  3,  1, 13, 12, 11, 14,  2,  6,  5, 10,  4,  0, 15,  8 },
    {  9,  0,  5,  7,  2,  4, 10, 15, 14,  1, 11, 12,  6,  8,  3, 13 },
    {  2, 12,  6, 10,  0, 11,  8,  3,  4, 13,  7,  5, 15, 14,  1,  9 },
    { 12,  5,  1, 15, 14, 13,  4, 10,  0,  7,  6,  3,  9,  2,  8, 11 },
    { 13, 11,  7, 14, 12,  1,  3,  9,  5,  0, 15,  4,  8,  6,  2, 10 },
    {  6, 15, 14,  9, 11,  3,  0,  8, 12,  2, 13,  7,  1,  4, 10,  5 },
    { 10,  2,  8,  4,  7,  6,  1,  5, 15, 11,  9, 14,  3, 12, 13,  0 }
};

static inline uint64_t rotr64(uint64_t x, unsigned n) {
    return (x >> n) | (x << (64u - n));
}

static inline void mix(uint64_t *v, unsigned a, unsigned b, unsigned c, unsigned d,
                       uint64_t x, uint64_t y) {
    v[a] += v[b] + x;
    v[d] = rotr64(v[d] ^ v[a], 32);
    v[c] += v[d];
    v[b] = rotr64(v[b] ^ v[c], 24);
    v[a] += v[b] + y;
    v[d] = rotr64(v[d] ^ v[a], 16);
    v[c] += v[d];
    v[b] = rotr64(v[b] ^ v[c], 63);
}

static void compress(blake2b_ctx *c, int last) {
    uint64_t *v = c->v, *m = c->m;
    for (unsigned i = 0; i < 16; i++) {
        uint64_t w = 0;
        for (unsigned k = 0; k < 8; k++) w |= (uint64_t)c->buf[8 * i + k] << (8 * k);
        m[i] = w;
    }
    for (unsigned i = 0; i < 8; i++) { v[i] = c->h[i]; v[i + 8] = iv[i]; }
    v[12] ^= c->lo;
    v[13] ^= c->hi;
    if (last) v[14] = ~v[14];
    for (unsigned r = 0; r < 12; r++) {
        const uint8_t *s = sigma[r % 10];
        mix(v, 0, 4,  8, 12, m[s[0]],  m[s[1]]);
        mix(v, 1, 5,  9, 13, m[s[2]],  m[s[3]]);
        mix(v, 2, 6, 10, 14, m[s[4]],  m[s[5]]);
        mix(v, 3, 7, 11, 15, m[s[6]],  m[s[7]]);
        mix(v, 0, 5, 10, 15, m[s[8]],  m[s[9]]);
        mix(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);
        mix(v, 2, 7,  8, 13, m[s[12]], m[s[13]]);
        mix(v, 3, 4,  9, 14, m[s[14]], m[s[15]]);
    }
    for (unsigned i = 0; i < 8; i++) c->h[i] ^= v[i] ^ v[i + 8];
}

int blake2b_init(blake2b_ctx *c, uint32_t outlen, const uint8_t *key, uint32_t keylen) {
    if (outlen < 1 || outlen > 64 || keylen > 64) return -1;
    for (unsigned i = 0; i < 8; i++) c->h[i] = iv[i];
    c->h[0] ^= 0x01010000u ^ (keylen << 8) ^ outlen;
    c->lo = c->hi = 0;
    c->len = 0;
    c->outlen = outlen;
    if (keylen) {                       /* a block of its own, filled up with zeros */
        for (unsigned i = 0; i < 128; i++) c->buf[i] = i < keylen ? key[i] : 0;
        c->len = 128;
    }
    return 0;
}

/* A full block waits in buf until more input arrives, because the last block is
 * compressed differently. */
void blake2b_update(blake2b_ctx *c, const uint8_t *in, uint64_t n) {
    while (n--) {
        if (c->len == 128) {
            c->lo += 128;
            c->hi += c->lo < 128;
            compress(c, 0);
            c->len = 0;
        }
        c->buf[c->len++] = *in++;
    }
}

void blake2b_final(blake2b_ctx *c, uint8_t *out) {
    c->lo += c->len;
    c->hi += c->lo < c->len;
    while (c->len < 128) c->buf[c->len++] = 0;
    compress(c, 1);
    for (unsigned i = 0; i < c->outlen; i++) out[i] = (uint8_t)(c->h[i / 8] >> (8 * (i % 8)));
}
