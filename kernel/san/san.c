/* kernel/san/san.c — two bits for every byte of memory (DDR-1262 part 1).
 *
 * `may`: the byte belongs to somebody. `wr`: something was stored in it since then. Clang puts a call to
 * __asan_loadN/__asan_storeN before every access; here is what those calls do. This file is compiled
 * without them. */
#include "san.h"
#include "console.h"
#include "kreloc.h"
#include "kheap.h"
#include "pmm.h"
#include "string.h"
#include "errno.h"

#if SAN_ADDR
SAN_FILE_EXEMPT

#define SITES 64

void *fast_memset(void *d, int c, size_t n);   /* arch: no calls to this file */
void *fast_memcpy(void *d, const void *s, size_t n);

static uint8_t *may, *wr;
static uint64_t top;                       /* addresses from here on are not checked */
static uint64_t g_checks;                  /* counted without a lock: a size, not a number */
static uint64_t g_sites[SITES];
static unsigned g_reports;
static uint64_t g_want;                    /* the self-test waits for a report at this address */
static int g_got;                          /* and this is its kind */
static volatile int g_busy;

static const char k_name[][10] = { "none", "gap", "freed", "page", "unwritten", "leak" };

static inline uint32_t peek(const uint8_t *map, uint64_t a) {
    uint32_t v;
    __asm__ volatile("movl (%1), %0" : "=r"(v) : "r"(map + (a >> 3)));
    return v >> (a & 7);
}

static inline void or8(uint8_t *p, uint8_t v) {
    if ((*(volatile uint8_t *)p & v) != v)
        __asm__ volatile("lock orb %1, %0" : "+m"(*p) : "q"(v));
}

static inline void and8(uint8_t *p, uint8_t v) {
    __asm__ volatile("lock andb %1, %0" : "+m"(*p) : "q"(v));
}

/* n > 0 bytes from a: set or clear their bits. */
static void put(uint8_t *map, uint64_t a, uint64_t n, int on) {
    uint64_t e = a + n;
    while (a < e && ((a & 7) || e - a < 8)) {
        if (on) or8(&map[a >> 3], (uint8_t)(1u << (a & 7)));
        else    and8(&map[a >> 3], (uint8_t)~(1u << (a & 7)));
        a++;
    }
    if (e - a >= 8) {
        fast_memset(&map[a >> 3], on ? 0xFF : 0, (e - a) >> 3);
        a += (e - a) & ~7ull;
    }
    for (; a < e; a++) {
        if (on) or8(&map[a >> 3], (uint8_t)(1u << (a & 7)));
        else    and8(&map[a >> 3], (uint8_t)~(1u << (a & 7)));
    }
}

/* The first byte whose bit is clear, or ~0. */
static uint64_t hole(const uint8_t *map, uint64_t a, uint64_t n) {
    for (uint64_t e = a + n; a < e; ) {
        if (!(a & 7) && e - a >= 8 && map[a >> 3] == 0xFF) {
            a += 8;
            continue;
        }
        if (!(map[a >> 3] >> (a & 7) & 1))
            return a;
        a++;
    }
    return ~0ull;
}

static int inside(uint64_t a, uint64_t n) { return a < top && n <= top - a; }

/* A stack is in the memory below 1 GiB or, the first one, in the kernel's image. */
static int on_stack(const uint64_t *fp) {
    uint64_t a = (uint64_t)(uintptr_t)fp;
    return !(a & 7) && (a - 0x1000 < 0x3FFFF000ull || a >= 0xFFFFFFFF80000000ull);
}

/* Who called the function that `ip` is in: the return address in the frame above. */
static uint64_t caller_of(uint64_t ip) {
    const uint64_t *fp = (const uint64_t *)__builtin_frame_address(0);
    for (int i = 0; i < 6 && on_stack(fp); i++) {
        int here = fp[1] == ip;
        fp = (const uint64_t *)(uintptr_t)fp[0];
        if (here)
            return on_stack(fp) ? fp[1] : 0;
    }
    return 0;
}

static void report(int kind, uint64_t a, uint64_t n, int write, uint64_t ip) {
    if (__atomic_load_n(&g_want, __ATOMIC_ACQUIRE) == a) {
        g_got = kind;
        __atomic_store_n(&g_want, 0, __ATOMIC_RELEASE);
        return;
    }
    if (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE))
        return;                            /* the report itself, or another processor's */
    uint64_t by = caller_of(ip);
    ip = kaslr_unslide(ip);
    unsigned i = 0;
    while (i < g_reports && i < SITES && g_sites[i] != ip)
        i++;
    if (i == g_reports && i < SITES) {
        g_sites[i] = ip;
        g_reports = i + 1;
        kline k;
        kline_init(&k);
        kline_s(&k, "[san] BUG kind=");  kline_s(&k, k_name[kind]);
        kline_s(&k, " write=");          kline_d(&k, (uint64_t)write);
        kline_s(&k, " size=");           kline_d(&k, n);
        kline_s(&k, " addr=");           kline_x(&k, a);
        kline_s(&k, " ip=");             kline_x(&k, ip);
        kline_s(&k, " by=");             kline_x(&k, by ? kaslr_unslide(by) : 0);
        kline_s(&k, " .\r\n");
        kline_emit(&k);
    }
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
}

void        san_expect(uint64_t a) { g_got = 0; __atomic_store_n(&g_want, a, __ATOMIC_RELEASE); }
int         san_got(void)          { __atomic_store_n(&g_want, 0, __ATOMIC_RELEASE); return g_got; }
unsigned    san_reports(void)      { return g_reports; }
const char *san_kind(int kind)     { return k_name[kind]; }

void san_beat(void) {
    static int told;
    if (told || g_checks < 1000000)
        return;
    told = 1;
    kputs("[san] S11 more than a million accesses checked .\r\n");
}

static int kind_of(uint64_t a) {
    int w = kheap_where(a);
    return w == 1 ? SAN_FREED : w == 2 ? SAN_GAP_ : SAN_PAGE;
}

static __attribute__((noinline)) void bad(uint64_t a, uint64_t n, int write, uint64_t ip) {
    uint64_t h = hole(may, a, n);
    if (h != ~0ull)
        report(kind_of(h), h, n, write, ip);
    else if (!write && (h = hole(wr, a, n)) != ~0ull)
        report(SAN_UNWRITTEN, h, n, 0, ip);
}

static inline __attribute__((always_inline)) void load(uint64_t a, unsigned n, uint64_t ip) {
    if (a >= top)
        return;
    uint32_t m = (1u << n) - 1;
    g_checks++;
    if ((peek(may, a) & peek(wr, a) & m) != m)
        bad(a, n, 0, ip);
}

static inline __attribute__((always_inline)) void store(uint64_t a, unsigned n, uint64_t ip) {
    if (a >= top)
        return;
    uint32_t m = (1u << n) - 1;
    g_checks++;
    if ((peek(may, a) & m) != m)
        bad(a, n, 1, ip);
    else if ((peek(wr, a) & m) != m)
        put(wr, a, n, 1);
}

#define IP ((uint64_t)(uintptr_t)__builtin_return_address(0))
#define BOTH(n)                                                                                   \
    void __asan_load##n##_noabort(uint64_t a);                                                    \
    void __asan_store##n##_noabort(uint64_t a);                                                   \
    void __asan_load##n##_noabort(uint64_t a)  { load(a, n, IP); }                                \
    void __asan_store##n##_noabort(uint64_t a) { store(a, n, IP); }
BOTH(1) BOTH(2) BOTH(4) BOTH(8) BOTH(16)

static int range(uint64_t a, uint64_t n, int write, uint64_t ip) {
    if (!n || !inside(a, n))
        return 1;
    g_checks++;
    uint64_t h = hole(may, a, n);
    if (h != ~0ull) {
        report(kind_of(h), h, n, write, ip);
        return 0;
    }
    return 1;
}

void __asan_loadN_noabort(uint64_t a, uint64_t n);
void __asan_storeN_noabort(uint64_t a, uint64_t n);
void __asan_loadN_noabort(uint64_t a, uint64_t n) {
    if (n && inside(a, n))
        bad(a, n, 0, IP);
}
void __asan_storeN_noabort(uint64_t a, uint64_t n) {
    if (range(a, n, 1, IP) && n && inside(a, n))
        put(wr, a, n, 1);
}
void __asan_handle_no_return(void);
void __asan_handle_no_return(void) { }

/* ---- what the kernel says ---- */

uint64_t san_start(uint64_t base, uint64_t end) {
    uint64_t each = (end + 7) >> 3, a = (end - 2 * (each + 8)) & ~(uint64_t)(PAGE_SIZE - 1);
    if (a <= base)
        return end;
    fast_memset((void *)(uintptr_t)a, 0xFF, end - a);   /* until the allocator says otherwise */
    may = (uint8_t *)(uintptr_t)a;
    wr = may + each + 8;
    top = a;
    return a;
}

void san_give(uint64_t a, uint64_t n) {
    if (!n || !inside(a, n))
        return;
    put(wr, a, n, 0);
    put(may, a, n, 1);
}
void san_take(uint64_t a, uint64_t n) {
    if (n && inside(a, n))
        put(may, a, n, 0);
}
void san_written(const volatile void *p, uint64_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (n && inside(a, n))
        put(wr, a, n, 1);
}

/* ---- the copies, checked as a whole ---- */

void *memset(void *d, int c, size_t n) {
    uint64_t a = (uint64_t)(uintptr_t)d;
    if (range(a, n, 1, IP) && n && inside(a, n))
        put(wr, a, n, 1);
    return fast_memset(d, c, n);
}

void *memcpy(void *d, const void *s, size_t n) {
    range((uint64_t)(uintptr_t)s, n, 0, IP);
    range((uint64_t)(uintptr_t)d, n, 1, IP);
    san_copy(d, s, n);
    return fast_memcpy(d, s, n);
}

void *memmove(void *dp, const void *sp, size_t n) {
    unsigned char *d = (unsigned char *)dp;
    const unsigned char *s = (const unsigned char *)sp;
    range((uint64_t)(uintptr_t)s, n, 0, IP);
    range((uint64_t)(uintptr_t)d, n, 1, IP);
    if (d + n <= s || s + n <= d)
        san_copy(d, s, n);
    else
        san_written(d, n);             /* overlapping: taken as written */
    if (d < s)
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    else
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    return dp;
}

int memcmp(const void *xp, const void *yp, size_t n) {
    const unsigned char *x = (const unsigned char *)xp, *y = (const unsigned char *)yp;
    for (size_t i = 0; i < n; i++) {
        load((uint64_t)(uintptr_t)(x + i), 1, IP);
        load((uint64_t)(uintptr_t)(y + i), 1, IP);
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    }
    return 0;
}

int san_may(uint64_t a) { return a >= top || (may[a >> 3] >> (a & 7) & 1); }

__attribute__((noinline)) void san_read_out(const void *p, uint64_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p, h;
    if (!range(a, n, 0, IP) || !n || !inside(a, n))
        return;
    if ((h = hole(wr, a, n)) != ~0ull)
        report(SAN_LEAK, h, n, 0, IP);
}

void san_copy(void *dp, const void *sp, uint64_t n) {
    uint64_t d = (uint64_t)(uintptr_t)dp, s = (uint64_t)(uintptr_t)sp;
    if (!n || !inside(d, n))
        return;
    if (!inside(s, n) || hole(wr, s, n) == ~0ull) {
        put(wr, d, n, 1);
        return;
    }
    for (uint64_t i = 0; i < n; i++)
        put(wr, d + i, 1, wr[(s + i) >> 3] >> ((s + i) & 7) & 1);
}

SAN_FILE_END
#endif
