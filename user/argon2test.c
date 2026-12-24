/* user/argon2test.c: BLAKE2b and Argon2id against published results, gate
 * smoke-argon2 (DDR-1234).
 *
 * It is linked with kernel/crypto/blake2b.c and argon2.c, the files the kernel
 * will use. The expected results are in argon2_kat.h; tools/ci/argon2_ref.py
 * says where they come from.
 *
 * The program reports and the gate judges. QEMU only, not verified on real
 * hardware. */
#include <stdint.h>
#include "argon2.h"
#include "argon2_kat.h"
#include "uline.h"

#define SYS_EXIT   4
#define SYS_WRITE  6
#define SYS_MMAP  12

#define KIB   128u                      /* 64-bit words in a KiB */
#define MARK  0x5AA5C33C0FF01EE1ULL
#define GAP   8u                        /* marked words between two pieces */
#define PART  4u                        /* KiB in each of arm F's eight pieces */

/* A test program has no writable data, so all of it is mapped. */
struct area {
    argon2_work w;
    uint64_t out[16];
    uint64_t text[128];
    uint64_t *piece[8];
    uint64_t mem[4096 * KIB];           /* arm D fills it */
};

static long nsi(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

static void emit(uline *u) {
    const char *l = ul_end(u);
    long n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n, 0, 0, 0);
}

static void say(char arm, const char *a, long x, const char *b, long y) {
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_ARGON2_");
    ul_c(&u, arm);
    ul_c(&u, ' ');
    ul_s(&u, a);
    ul_d(&u, x);
    if (b) { ul_s(&u, b); ul_d(&u, y); }
    ul_s(&u, " .\n");
    emit(&u);
}

static int same(const uint8_t *a, const uint8_t *b, unsigned n) {
    unsigned d = 0;
    for (unsigned i = 0; i < n; i++) d |= (unsigned)(a[i] ^ b[i]);
    return d == 0;
}

static void mark(uint64_t *p, uint64_t n) {
    while (n--) *p++ = MARK;
}

static long differ(const uint64_t *p, uint64_t n, uint64_t from) {
    long c = 0;
    while (n--) c += *p++ != from;
    return c;
}

/* RFC 7693, appendix E: numbers to hash. */
static void sequence(uint8_t *p, uint32_t n, uint32_t seed) {
    uint32_t a = 0xDEAD4BADu * seed, b = 1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t t = a + b;
        a = b;
        b = t;
        p[i] = (uint8_t)(t >> 24);
    }
}

static void once(blake2b_ctx *c, uint8_t *out, uint32_t n, const uint8_t *key, uint32_t keylen,
                 const uint8_t *in, uint32_t len) {
    blake2b_init(c, n, key, keylen);
    blake2b_update(c, in, len);
    blake2b_final(c, out);
}

/* The self-test of appendix E: the hash of 48 hashes. */
static int blake2b_self(struct area *a) {
    static const uint8_t sizes[4] = { 20, 32, 48, 64 };
    static const uint16_t lens[6] = { 0, 3, 128, 129, 255, 1024 };
    blake2b_ctx *all = &a->w.h, one;
    uint8_t md[64], key[64], *text = (uint8_t *)a->text;
    blake2b_init(all, 32, 0, 0);
    for (unsigned i = 0; i < 4; i++) {
        for (unsigned k = 0; k < 6; k++) {
            sequence(text, lens[k], lens[k]);
            sequence(key, sizes[i], sizes[i]);
            once(&one, md, sizes[i], 0, 0, text, lens[k]);
            blake2b_update(all, md, sizes[i]);
            once(&one, md, sizes[i], key, sizes[i], text, lens[k]);
            blake2b_update(all, md, sizes[i]);
        }
    }
    blake2b_final(all, md);
    return same(md, kat_self, 32);
}

/* The inputs of a case, without the memory. The RFC's are 32 times 1, 16 times
 * 2, 8 times 3 and 12 times 4. */
static argon2_in input(const struct argon2_kat *t) {
    static const uint8_t ones[32] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                      1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
    static const uint8_t twos[16] = { 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2 };
    static const uint8_t threes[8] = { 3, 3, 3, 3, 3, 3, 3, 3 };
    static const uint8_t fours[12] = { 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 };
    argon2_in in = {
        .pwd = (const uint8_t *)"password", .pwdlen = 8,
        .salt = (const uint8_t *)"somesalt", .saltlen = 8,
        .passes = t->passes, .lanes = t->lanes, .kib = t->kib
    };
    if (t->rfc) {
        in.pwd = ones;      in.pwdlen = 32;
        in.salt = twos;     in.saltlen = 16;
        in.secret = threes; in.secretlen = 8;
        in.ad = fours;      in.adlen = 12;
    }
    return in;
}

static int tag_right(struct area *a, const argon2_in *in, const struct argon2_kat *t) {
    return argon2id(in, (uint8_t *)a->out, 32, &a->w) == 0 &&
           same((uint8_t *)a->out, t->tag, 32);
}

/* B once more, in eight pieces that lie in reverse order with marked words
 * around them; then what is left in the memory and the working area. */
static void pieces(struct area *a) {
    uint32_t whole = PART * KIB + GAP;
    long over = 0, left = 0;
    mark(a->mem, 8 * whole + GAP);
    for (unsigned i = 0; i < 8; i++) a->piece[i] = a->mem + GAP + (7 - i) * whole;
    argon2_in in = input(&kat[0]);
    in.piece = a->piece;
    in.pieces = 8;
    in.piece_kib = PART;
    int right = tag_right(a, &in, &kat[0]);
    for (unsigned i = 0; i < 9; i++) over += differ(a->mem + i * whole, GAP, MARK);
    for (unsigned i = 0; i < 8; i++) left += differ(a->piece[i], PART * KIB, 0);
    left += differ((const uint64_t *)&a->w, sizeof a->w / 8, 0);
    say('F', "tag=", right, " over=", over);
    say('G', "left=", left, 0, 0);
}

/* Settings that have to be refused, each with one thing wrong. */
static void refused(struct area *a) {
    long no = 0;
    uint64_t *all = (uint64_t *)&a->w;
    a->piece[0] = a->mem;
    mark(all, sizeof a->w / 8 + 16);                    /* the working area and out */
    mark(a->mem, 64 * KIB);
    for (unsigned i = 0; i < 7; i++) {
        argon2_in in = input(&kat[0]);
        uint32_t outlen = 32;
        in.kib = 64;
        in.piece = a->piece;
        in.pieces = 1;
        in.piece_kib = 64;
        if (i == 0) in.passes = 0;
        if (i == 1) in.lanes = 0;
        if (i == 2) in.kib = 31;                        /* four lanes need 32 */
        if (i == 3) outlen = 3;
        if (i == 4) outlen = 65;
        if (i == 5) in.saltlen = 7;
        if (i == 6) in.piece_kib = 63;
        no += argon2id(&in, (uint8_t *)a->out, outlen, &a->w) == -1;
    }
    say('H', "no=", no, " wrote=",
        differ(all, sizeof a->w / 8 + 16, MARK) + differ(a->mem, 64 * KIB, MARK));
}

__attribute__((force_align_arg_pointer))
void _start(void) {
    uint8_t md[64];
    long m = nsi(SYS_MMAP, 0, sizeof(struct area), 3, 0x22, -1, 0);
    if (m < 0) {
        static const char f[] = "ARGON2TEST FAIL: no memory\n";
        nsi(SYS_WRITE, 1, (long)f, sizeof f - 1, 0, 0, 0);
        nsi(SYS_EXIT, 1, 0, 0, 0, 0, 0);
    }
    struct area *a = (struct area *)m;
    once(&a->w.h, md, 64, 0, 0, (const uint8_t *)"abc", 3);
    int abc = same(md, kat_abc, 64);
    say('A', "abc=", abc, " self=", blake2b_self(a));
    a->piece[0] = a->mem;
    for (unsigned i = 0; i < sizeof kat / sizeof kat[0]; i++) {
        argon2_in in = input(&kat[i]);
        in.piece = a->piece;
        in.pieces = 1;
        in.piece_kib = 4096;
        say(kat[i].arm, "tag=", tag_right(a, &in, &kat[i]), 0, 0);
    }
    pieces(a);
    refused(a);
    nsi(SYS_EXIT, 0, 0, 0, 0, 0, 0);
    for (;;) { }
}
