/* kernel/san/san_test.c — DDR-1262 part 1: each mistake once, on purpose. Compiled with the checks. */
#include "san.h"
#include "console.h"
#include "kheap.h"
#include "pmm.h"
#include "string.h"
#include "uaccess.h"
#include "vmm.h"

#if SAN_ADDR
static volatile uint8_t g_sink;

static uint64_t at(const volatile void *p) { return (uint64_t)(uintptr_t)p; }

static void say(const char *arm, int ok, int got) {
    kline k;
    kline_init(&k);
    kline_s(&k, "[san] ");      kline_s(&k, arm);
    kline_s(&k, " ok=");        kline_d(&k, (uint64_t)ok);
    kline_s(&k, " kind=");      kline_s(&k, san_kind(got));
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

struct part { uint32_t a, b, c; };

/* The arm is right if exactly this address was reported, as this kind, and nothing else was. */
#define ARM(name, addr, want, what) do {                                                          \
        unsigned before = san_reports();                                                          \
        san_expect(addr);                                                                         \
        what;                                                                                     \
        int got = san_got();                                                                      \
        say(name, got == (want) && san_reports() == before, got);                                 \
    } while (0)

void san_selftest(void) {
    volatile uint8_t *p = (volatile uint8_t *)kmalloc(40);
    if (!p) {
        kputs("[san] FAIL: no memory for the self-test\r\n");
        return;
    }
    memset((void *)p, 1, 40);
    ARM("S1 load behind an object", at(p + 40), SAN_GAP_, g_sink = p[40]);
    ARM("S2 store behind an object", at(p + 40), SAN_GAP_, p[40] = 1);
    ARM("S7 copy past an object", at(p + 40), SAN_GAP_, { uint8_t t[48]; memcpy(t, (const void *)p, 48); g_sink = t[0]; });
    kfree((void *)p);
    volatile uint8_t *q = (volatile uint8_t *)kmalloc(40);
    ARM("S3 load from a freed object", at(p + 8), SAN_FREED, g_sink = p[8]);
    kfree((void *)q);

    volatile uint8_t *pg = (volatile uint8_t *)(uintptr_t)pmm_alloc_page();
    if (pg) {
        ARM("S6 use of an unwritten byte in a page", at(pg + 100), SAN_UNWRITTEN, g_sink = pg[100]);
        pmm_free_page(at(pg));
        ARM("S4 load from a freed page", at(pg + 100), SAN_PAGE, g_sink = pg[100]);
    }

    struct part *x = (struct part *)kmalloc(sizeof *x), *y = (struct part *)kmalloc(sizeof *y);
    if (x && y) {
        x->a = 1;
        x->c = 3;
        ARM("S5 use of a field that was never set", at(&x->b), SAN_UNWRITTEN,
            g_sink = (uint8_t)*(volatile uint32_t *)&x->b);
        ARM("S8 copying it is no error", at(&x->b), 0, memcpy(y, x, sizeof *y));
        ARM("S8 using the copy is", at(&y->b), SAN_UNWRITTEN, g_sink = (uint8_t)*(volatile uint32_t *)&y->b);
        ARM("S9 giving it to a program", at(&x->b), SAN_LEAK,
            (void)copyout((void __user *)(uintptr_t)0x8000000000ull, x, sizeof *x));
    }
    kfree(x);
    kfree(y);

    uint64_t as = vmm_new_address_space(), up = pmm_alloc_page();
    if (as && up) {
        ARM("S12 giving an unwritten page to a program", up, SAN_LEAK,
            (void)vmm_map_in(as, VMM_USER_MIN, up, VMM_USER | VMM_RW | VMM_NX));
        vmm_destroy_address_space(as);     /* and the page with it */
    }

    unsigned before = san_reports(), bad = 0;
    for (unsigned i = 0; i < 1000; i++) {
        size_t n = 1 + (i * 37) % 5000;
        uint8_t *m = (uint8_t *)kmalloc(n);
        if (!m)
            continue;
        for (size_t j = 0; j < n; j++) m[j] = (uint8_t)(i + j);
        for (size_t j = 0; j < n; j++) bad += m[j] != (uint8_t)(i + j);
        kfree(m);
    }
    say("S10 nothing wrong", !bad && san_reports() == before, 0);
}
#endif
