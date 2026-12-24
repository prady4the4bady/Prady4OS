/* kernel/crypto/argon2.c: Argon2id (RFC 9106, version 0x13), DDR-1234.
 *
 * The names follow the RFC: a block is 1 KiB, the blocks form a table with one
 * row for each lane, and every lane is cut into four slices. */
#include "argon2.h"

#define WORDS 128u      /* 64-bit words in a block */

static inline uint64_t rotr64(uint64_t x, unsigned n) {
    return (x >> n) | (x << (64u - n));
}

static uint64_t *block(const argon2_in *a, uint32_t i) {
    return a->piece[i / a->piece_kib] + (uint64_t)(i % a->piece_kib) * WORDS;
}

/* BLAKE2b's addition with a multiplication, so that hardware gains less. */
static inline uint64_t muladd(uint64_t x, uint64_t y) {
    return x + y + 2 * (uint64_t)(uint32_t)x * (uint32_t)y;
}

static inline void gb(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) {
    *a = muladd(*a, *b);
    *d = rotr64(*d ^ *a, 32);
    *c = muladd(*c, *d);
    *b = rotr64(*b ^ *c, 24);
    *a = muladd(*a, *b);
    *d = rotr64(*d ^ *a, 16);
    *c = muladd(*c, *d);
    *b = rotr64(*b ^ *c, 63);
}

/* The permutation P on eight pairs of words, `step` words apart. */
static inline void permute(uint64_t *z, unsigned step) {
#define V(n) &z[((n) / 2) * step + (n) % 2]
    gb(V(0), V(4), V(8),  V(12));
    gb(V(1), V(5), V(9),  V(13));
    gb(V(2), V(6), V(10), V(14));
    gb(V(3), V(7), V(11), V(15));
    gb(V(0), V(5), V(10), V(15));
    gb(V(1), V(6), V(11), V(12));
    gb(V(2), V(7), V(8),  V(13));
    gb(V(3), V(4), V(9),  V(14));
#undef V
}

/* The compression function G. x may be 0 for a block of zeros. With `add` the
 * result is combined with what is in `out`, otherwise it replaces it. */
static void compress(argon2_work *w, uint64_t *out, const uint64_t *x, const uint64_t *y, int add) {
    for (unsigned i = 0; i < WORDS; i++) w->z[i] = w->r[i] = (x ? x[i] : 0) ^ y[i];
    for (unsigned i = 0; i < 8; i++) permute(&w->z[16 * i], 2);     /* rows */
    for (unsigned i = 0; i < 8; i++) permute(&w->z[2 * i], 16);     /* columns */
    for (unsigned i = 0; i < WORDS; i++) out[i] = (add ? out[i] : 0) ^ w->z[i] ^ w->r[i];
}

static void hash_le32(argon2_work *w, uint32_t x) {
    for (unsigned k = 0; k < 4; k++) w->le[k] = (uint8_t)(x >> (8 * k));
    blake2b_update(&w->h, w->le, 4);
}

static void hash_field(argon2_work *w, const uint8_t *p, uint32_t n) {
    hash_le32(w, n);
    blake2b_update(&w->h, p, n);
}

/* H', the hash of any length. `in` may be the place `out` points to. */
static void hash_long(argon2_work *w, uint8_t *out, uint32_t n, const uint8_t *in, uint32_t inlen) {
    blake2b_init(&w->h, n < 64 ? n : 64, 0, 0);
    hash_le32(w, n);
    blake2b_update(&w->h, in, inlen);
    blake2b_final(&w->h, w->v);
    while (n > 64) {
        for (unsigned k = 0; k < 32; k++) *out++ = w->v[k];
        n -= 32;
        blake2b_init(&w->h, n < 64 ? n : 64, 0, 0);
        blake2b_update(&w->h, w->v, 64);
        blake2b_final(&w->h, w->v);
    }
    for (unsigned k = 0; k < n; k++) out[k] = w->v[k];
}

/* The first two blocks of a lane. */
static void first_blocks(const argon2_in *a, argon2_work *w, uint32_t lane, uint32_t cols) {
    for (uint32_t j = 0; j < 2; j++) {
        uint64_t *b = block(a, lane * cols + j);
        for (unsigned k = 0; k < 4; k++) {
            w->h0[64 + k] = (uint8_t)(j >> (8 * k));
            w->h0[68 + k] = (uint8_t)(lane >> (8 * k));
        }
        hash_long(w, w->bytes, 1024, w->h0, 72);
        for (unsigned i = 0; i < WORDS; i++) {
            uint64_t x = 0;
            for (unsigned k = 0; k < 8; k++) x |= (uint64_t)w->bytes[8 * i + k] << (8 * k);
            b[i] = x;
        }
    }
}

/* One slice of one lane in one pass. */
static void fill(const argon2_in *a, argon2_work *w, uint32_t cols,
                 uint32_t pass, uint32_t slice, uint32_t lane) {
    uint32_t seg = cols / 4;
    /* The first half of the first pass picks its blocks without looking at the
     * data, as Argon2i does; the rest lets the data decide. */
    int fixed = pass == 0 && slice < 2;
    if (fixed) {
        for (unsigned i = 0; i < WORDS; i++) w->in[i] = 0;
        w->in[0] = pass;
        w->in[1] = lane;
        w->in[2] = slice;
        w->in[3] = (uint64_t)cols * a->lanes;
        w->in[4] = a->passes;
        w->in[5] = 2;                               /* Argon2id */
    }
    for (uint32_t k = 0; k < seg; k++) {
        uint32_t j = slice * seg + k;
        uint64_t *before = block(a, lane * cols + (j ? j - 1 : cols - 1));
        if (fixed && k % WORDS == 0) {
            w->in[6]++;
            compress(w, w->pick, 0, w->in, 0);
            compress(w, w->pick, 0, w->pick, 0);
        }
        if (pass == 0 && j < 2) continue;           /* first_blocks() made these */
        uint64_t pick = fixed ? w->pick[k % WORDS] : before[0];
        uint64_t j1 = (uint32_t)pick;
        uint32_t from = pass == 0 && slice == 0 ? lane : (uint32_t)(pick >> 32) % a->lanes;
        /* The blocks that may be used: `count` of them, beginning at `start`. */
        uint32_t start = pass == 0 ? 0 : (slice + 1) % 4 * seg;
        uint32_t count = pass == 0 ? slice * seg : 3 * seg;
        if (from == lane) count += k;
        if (from == lane || k == 0) count--;
        uint32_t back = (uint32_t)((count * (j1 * j1 >> 32)) >> 32);
        uint32_t z = (uint32_t)(((uint64_t)start + count - 1 - back) % cols);
        compress(w, block(a, lane * cols + j), before, block(a, from * cols + z), pass != 0);
    }
}

static void wipe(volatile uint64_t *p, uint64_t words) {
    while (words--) *p++ = 0;
}

int argon2id(const argon2_in *a, uint8_t *out, uint32_t outlen, argon2_work *w) {
    if (a->passes < 1 || a->lanes < 1 || a->lanes > 0xFFFFFFu) return -1;
    if (a->kib < 8 * a->lanes || a->saltlen < 8 || outlen < 4 || outlen > 64) return -1;
    uint32_t cols = a->kib / (4 * a->lanes) * 4;    /* rounded down to whole slices */
    uint32_t blocks = cols * a->lanes;
    if ((uint64_t)a->pieces * a->piece_kib < blocks) return -1;

    blake2b_init(&w->h, 64, 0, 0);
    hash_le32(w, a->lanes);
    hash_le32(w, outlen);
    hash_le32(w, a->kib);
    hash_le32(w, a->passes);
    hash_le32(w, 0x13);                             /* the version */
    hash_le32(w, 2);                                /* Argon2id */
    hash_field(w, a->pwd, a->pwdlen);
    hash_field(w, a->salt, a->saltlen);
    hash_field(w, a->secret, a->secretlen);
    hash_field(w, a->ad, a->adlen);
    blake2b_final(&w->h, w->h0);

    for (uint32_t lane = 0; lane < a->lanes; lane++) first_blocks(a, w, lane, cols);
    for (uint32_t pass = 0; pass < a->passes; pass++)
        for (uint32_t slice = 0; slice < 4; slice++)
            for (uint32_t lane = 0; lane < a->lanes; lane++)
                fill(a, w, cols, pass, slice, lane);

    for (unsigned i = 0; i < WORDS; i++) {
        uint64_t x = 0;
        for (uint32_t lane = 0; lane < a->lanes; lane++) x ^= block(a, lane * cols + cols - 1)[i];
        for (unsigned k = 0; k < 8; k++) w->bytes[8 * i + k] = (uint8_t)(x >> (8 * k));
    }
    hash_long(w, out, outlen, w->bytes, 1024);

    for (uint32_t i = 0; i < blocks; i++) wipe(block(a, i), WORDS);
    wipe((volatile uint64_t *)w, sizeof *w / sizeof(uint64_t));
    return 0;
}

_Static_assert(sizeof(argon2_work) % sizeof(uint64_t) == 0, "wipe() covers whole words only");
