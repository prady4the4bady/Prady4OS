/* kernel/san/race.c — finds races in the test kernel built with SAN=race (DDR-1262 part 3).
 *
 * Clang calls one of the functions below before every load and store. One in some thousands leaves a note
 * in g_watch, waits, and looks whether the value changed; every other one looks for such a note. This file
 * is compiled without the calls. No lock: it runs inside everything. */
#include "race.h"
#include "console.h"
#include "kreloc.h"
#include "string.h"

#if SAN_RACE
#pragma clang attribute push(__attribute__((no_sanitize("thread"))), apply_to = function)

#define NOTES 64u
#define PAIRS 128u
#define EVERY 3000u                        /* mean number of accesses from one wait to the next */
#define WAIT  60000ull                     /* length of a wait in TSC steps */
#define ONCE  10000u                       /* R11: so many waits by themselves */

/* A note: write 1 bit, length 5 bits, address 58 bits. Length 0: somebody met it, and the rest is where. */
static uint64_t g_watch[NOTES];
static uint64_t g_pair[PAIRS];             /* the two places' low halves; the high halves are all ones */
static uint32_t g_told[PAIRS];
static uint32_t g_left[64], g_seed = 1, g_waits;
static int g_on;

static struct { uint64_t a, n; const uint32_t *done; struct race_seen *out; } g_force;

#define ADDR(x)  ((uint64_t)(uintptr_t)(x) & ((1ull << 58) - 1))
#define IP       ((uint64_t)(uintptr_t)__builtin_return_address(0) - 1)     /* in the call, not after it */

static inline uint64_t now(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static void found(uint64_t a, uint64_t ip, uint64_t with) {
    if (g_force.out && a - g_force.a < g_force.n) {
        g_force.out->ip = ip;
        g_force.out->with = with;
        __atomic_add_fetch(&g_force.out->reports, 1, __ATOMIC_RELAXED);
        return;
    }
    uint64_t pair = ip << 32 | (uint32_t)with;
    for (unsigned i = 0; i < PAIRS; i++) {
        uint64_t have = 0;
        if (__atomic_compare_exchange_n(&g_pair[i], &have, pair, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || have == pair)
            return;
    }
}

/* Does this access meet a note? */
static inline __attribute__((always_inline)) void meet(uint64_t *slot, uint64_t a, uint64_t n, int write, uint64_t ip) {
    uint64_t w = __atomic_load_n(slot, __ATOMIC_ACQUIRE), size = w >> 58 & 31;
    if (!size || (!write && !(w >> 63)))
        return;
    uint64_t at = w & ((1ull << 58) - 1);
    if (at < a + n && a < at + size)
        __atomic_compare_exchange_n(slot, &w, ip & ((1ull << 58) - 1), 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

static uint64_t value(uint64_t a, unsigned n) {
    const volatile void *p = (const volatile void *)(uintptr_t)a;
    switch (n) {
    case 1:  return *(const volatile uint8_t *)p;
    case 2:  return *(const volatile uint16_t *)p;
    case 4:  return *(const volatile uint32_t *)p;
    case 8:  return *(const volatile uint64_t *)p;
    default: return ((const volatile uint64_t *)p)[0] ^ ((const volatile uint64_t *)p)[1] * 3;
    }
}

static __attribute__((noinline)) void watch(uint64_t a, unsigned n, int write, uint64_t ip) {
    int sure = g_force.out && a == g_force.a;
    uint64_t note = (uint64_t)write << 63 | (uint64_t)n << 58 | ADDR(a);
    uint64_t *slot = 0;
    for (unsigned i = 0; i < 3 && !slot; i++) {
        uint64_t have = 0, *s = &g_watch[((a >> 12) + i) % NOTES];
        if (__atomic_compare_exchange_n(s, &have, note, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            slot = s;
    }
    if (!slot)
        return;
    uint64_t was = value(a, n), t = now();
    if (sure) {
        __atomic_store_n(&g_force.out->waited, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(g_force.done, __ATOMIC_ACQUIRE) && now() - t < 5000000000ull)
            __builtin_ia32_pause();
        t = now();                         /* and as long as any other after that */
    } else {
        __atomic_add_fetch(&g_waits, 1, __ATOMIC_RELAXED);
    }
    while (now() - t < WAIT)
        __builtin_ia32_pause();
    int changed = value(a, n) != was;
    uint64_t end = __atomic_exchange_n(slot, 0, __ATOMIC_ACQ_REL);
    if (changed)
        found(a, ip, end == note ? 0 : end | 0xFC00000000000000ull);
}

/* Whose turn is it to wait? Counters by stack: the first code of a processor does not know its number yet. */
static inline __attribute__((always_inline)) int turn(uint64_t a) {
    uint32_t *left = &g_left[(uint64_t)(uintptr_t)__builtin_frame_address(0) >> 14 & 63];
    if (__builtin_expect(g_force.out && a == g_force.a && !g_force.out->waited, 0))
        return 1;
    if (*left) {
        --*left;
        return 0;
    }
    g_seed = g_seed * 1103515245u + (uint32_t)now();
    *left = (g_seed >> 8) % (2 * EVERY);
    return 1;
}

static inline __attribute__((always_inline)) void use(uint64_t a, unsigned n, int write, uint64_t ip) {
    if (!g_on)
        return;
    for (unsigned i = 0; i < 3; i++)
        meet(&g_watch[((a >> 12) + i) % NOTES], ADDR(a), n, write, ip);
    if (turn(a))
        watch(a, n, write, ip);
}

/* Through volatile: it is meant, so it does not wait itself. */
static inline __attribute__((always_inline)) void meant(uint64_t a, unsigned n, int write, uint64_t ip) {
    for (unsigned i = 0; g_on && i < 3; i++)
        meet(&g_watch[((a >> 12) + i) % NOTES], ADDR(a), n, write, ip);
}

static void range(const void *p, uint64_t n, int write, uint64_t ip) {
    for (unsigned i = 0; g_on && n && i < NOTES; i++)
        meet(&g_watch[i], ADDR(p), n, write, ip);
}

#define CALL(name, how, n, write) \
    void __tsan_##name(void *p); \
    void __tsan_##name(void *p) { how((uint64_t)(uintptr_t)p, n, write, IP); }
#define SIZE(n, bytes) \
    CALL(read##n, use, bytes, 0)                      CALL(write##n, use, bytes, 1) \
    CALL(read_write##n, use, bytes, 1)                CALL(unaligned_read##n, use, bytes, 0) \
    CALL(unaligned_write##n, use, bytes, 1)           CALL(unaligned_read_write##n, use, bytes, 1) \
    CALL(volatile_read##n, meant, bytes, 0)           CALL(volatile_write##n, meant, bytes, 1) \
    CALL(unaligned_volatile_read##n, meant, bytes, 0) CALL(unaligned_volatile_write##n, meant, bytes, 1)
SIZE(1, 1)
SIZE(2, 2)
SIZE(4, 4)
SIZE(8, 8)
SIZE(16, 16)

void *__tsan_memcpy(void *d, const void *s, uint64_t n);
void *__tsan_memcpy(void *d, const void *s, uint64_t n) {
    range(s, n, 0, IP);
    range(d, n, 1, IP);
    return memcpy(d, s, n);
}
void *__tsan_memmove(void *d, const void *s, uint64_t n);
void *__tsan_memmove(void *d, const void *s, uint64_t n) {
    range(s, n, 0, IP);
    range(d, n, 1, IP);
    return memmove(d, s, n);
}
void *__tsan_memset(void *d, int c, uint64_t n);
void *__tsan_memset(void *d, int c, uint64_t n) {
    range(d, n, 1, IP);
    return memset(d, c, n);
}
void __tsan_init(void);
void __tsan_init(void) { }

void race_on(void) { g_on = 1; }

static void place(const char *what, uint32_t low) {
    kputs(what);
    kputhex(low ? kaslr_unslide(0xFFFFFFFF00000000ull | low) : 0);
}

void race_beat(void) {
    static int often;
    for (unsigned i = 0; i < PAIRS; i++) {
        uint64_t p = __atomic_load_n(&g_pair[i], __ATOMIC_ACQUIRE);
        if (!p || g_told[i])
            continue;
        g_told[i] = 1;
        kputs("[san] BUG kind=race");
        place(" ip=", (uint32_t)(p >> 32));
        place(" with=", (uint32_t)p);
        kputs(" .\r\n");
    }
    if (!often && g_waits >= ONCE) {
        often = 1;
        kputs("[san] R11 waited often enough ok=1 .\r\n");
    }
}

void race_force(const volatile void *a, uint64_t n, const uint32_t *done, struct race_seen *out) {
    g_force.a = (uint64_t)(uintptr_t)a;
    g_force.n = n;
    g_force.done = done;
    __atomic_store_n(&g_force.out, out, __ATOMIC_RELEASE);
}

void race_unforce(void) {
    __atomic_store_n(&g_force.out, (struct race_seen *)0, __ATOMIC_RELEASE);
}
#pragma clang attribute pop
#endif
