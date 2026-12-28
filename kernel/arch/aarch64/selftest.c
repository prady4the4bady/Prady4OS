/* kernel/arch/aarch64/selftest.c: the arms R1 to R6 of smoke-aarch64 (DDR-1260 P3, 5.5). */
#include "arch_ops.h"
#include "arch_pte.h"
#include "arch_mem.h"
#include "arch_arm.h"
#include "console.h"
#include "irq.h"
#include "kheap.h"
#include "pmm.h"
#include "sha256.h"
#include "string.h"
#include "vmm.h"

#define DATA_ABORT 0x25u
#define CODE_ABORT 0x21u
#define NOT_THERE  0x04u                                  /* the kind of fault, without the level */
#define NO_RIGHT   0x0Cu

extern char __text_start[];
static const uint64_t g_const = 0x1122334455667788ull;
static uint32_t g_ret = 0xD65F03C0u;                      /* `ret`, in data */

/* Did the announced fault happen, of this kind, at this address? */
static int faulted(unsigned ec, unsigned why, uint64_t addr) {
    int ok = g_expect.hit == 1 && (g_expect.esr >> 26 & 0x3F) == ec && (g_expect.esr & 0x3C) == why && g_expect.far == addr;
    g_expect.at = 0;
    g_expect.hit = 0;
    return ok;
}

static uint64_t try_read(uint64_t addr) {
    uint64_t v = 0;
    __asm__ volatile("adr x9, 1f; adr x10, 2f; stp x9, x10, [%2]; dsb sy; 1: ldr %0, [%1]; 2:"
                     : "+r"(v) : "r"(addr), "r"(&g_expect) : "x9", "x10", "memory");
    return v;
}

static void try_write(uint64_t addr, uint64_t v) {
    __asm__ volatile("adr x9, 1f; adr x10, 2f; stp x9, x10, [%2]; dsb sy; 1: str %0, [%1]; 2:"
                     :: "r"(v), "r"(addr), "r"(&g_expect) : "x9", "x10", "memory");
}

/* A jump: the fault happens at the target. Gives what the code there returned, or -1. */
static long try_call(uint64_t addr) {
    long r;
    __asm__ volatile("adr x10, 2f; stp %1, x10, [%2]; dsb sy; mov x0, #-1; blr %1; 2: mov %0, x0"
                     : "=r"(r) : "r"(addr), "r"(&g_expect)
                     : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                       "x16", "x17", "x18", "x30", "memory", "cc");
    return r;
}

static void say(kline *k, const char *name, uint64_t v) {
    kline_s(k, name);
    kline_d(k, v);
}

static void end(kline *k) {
    kline_s(k, " .\r\n");
    kline_emit(k);
}

/* R1: each part of the kernel has only the rights it needs. */
static int r1_rights(void) {
    uint64_t text = (uint64_t)(uintptr_t)__text_start, ro = (uint64_t)(uintptr_t)&g_const, data = (uint64_t)(uintptr_t)&g_ret;
    try_write(text, 0);
    int t = faulted(DATA_ABORT, NO_RIGHT, text);
    try_write(ro, 0);
    int r = faulted(DATA_ABORT, NO_RIGHT, ro) && *(const volatile uint64_t *)&g_const == 0x1122334455667788ull;
    (void)try_call(data);
    int d = faulted(CODE_ABORT, NO_RIGHT, data);
    (void)try_read(0);
    int n = faulted(DATA_ABORT, NOT_THERE, 0);
    kline k;
    kline_init(&k);
    say(&k, "[arm] R1 wx text=", (uint64_t)t);
    say(&k, " rodata=", (uint64_t)r);
    say(&k, " data=", (uint64_t)d);
    say(&k, " null=", (uint64_t)n);
    end(&k);
    return !(t && r && d && n);
}

/* R2: every page once, each with its own content, all of them back. */
static int r2_pages(uint64_t ram_end) {
    uint64_t all = pmm_free_page_count(), n = 0, good = 0, chain = 0, p;
    int size = pmm_total_page_count() == (ram_end - PMM_MIN_PHYS) / PAGE_SIZE;
    while ((p = pmm_alloc_page()) != 0) {
        uint64_t *w = (uint64_t *)(uintptr_t)p;
        w[0] = chain;
        w[1] = ~p;
        w[511] = p;
        chain = p;
        n++;
    }
    for (p = chain; p; p = ((uint64_t *)(uintptr_t)p)[0]) {
        uint64_t *w = (uint64_t *)(uintptr_t)p;
        good += w[1] == ~p && w[511] == p && p >= PMM_MIN_PHYS && p < ram_end;
        if (good > n)
            break;
    }
    while (chain) {
        p = chain;
        chain = ((uint64_t *)(uintptr_t)p)[0];
        (void)pmm_free_page(p);
    }
    uint64_t big = pmm_alloc_pages(PMM_MAX_ORDER - 1);    /* the pieces have grown together again */
    if (big)
        (void)pmm_free_pages(big, PMM_MAX_ORDER - 1);
    int ok = size && n == all && good == n && pmm_free_page_count() == all && big;
    kline k;
    kline_init(&k);
    say(&k, "[arm] R2 pages=", n);
    say(&k, " good=", good);
    kline_emit(&k);
    kline_init(&k);
    say(&k, "\r\n[arm] R2 pages ok=", (uint64_t)ok);
    end(&k);
    return !ok;
}

/* R3: the kernel heap, every size from 1 byte to 8 KiB in steps. */
static int heap_round(void) {
    static uint8_t *obj[160];
    int ok = 1;
    for (unsigned i = 0; i < 160; i++) {
        unsigned n = 1 + i * 52;
        obj[i] = kmalloc(n);
        if (!obj[i])
            return 0;
        memset(obj[i], (int)(i + 1), n);
    }
    for (unsigned i = 0; i < 160; i++) {
        unsigned n = 1 + i * 52;
        for (unsigned j = 0; j < n; j++)
            ok &= obj[i][j] == (uint8_t)(i + 1);
        kfree(obj[i]);
    }
    return ok;
}

static int r3_heap(void) {
    int a = heap_round();                                 /* the heap keeps some pages from here on */
    uint64_t before = pmm_free_page_count();
    int b = heap_round();
    int ok = a && b && pmm_free_page_count() == before;
    kline k;
    kline_init(&k);
    say(&k, "[arm] R3 heap ok=", (uint64_t)ok);
    end(&k);
    return !ok;
}

static void give_back(uint64_t phys) { (void)pmm_free_page(phys); }

/* R4: the shared page-table code, tried by using the pages. */
static int r4_map(void) {
    const uint64_t u = VMM_USER_MIN + 0x201000ull, kv = 0xFFFFE00000003000ull;
    uint64_t kernel = vmm_kernel_cr3(), as = vmm_new_address_space(), page = pmm_alloc_page(), code = pmm_alloc_page();
    if (!as || !page || !code)
        arm_stop("R4 has no memory");
    volatile uint64_t *direct = (volatile uint64_t *)(uintptr_t)page;
    direct[0] = 0xA5A5;
    int rc = vmm_map_in(as, u, page, VMM_USER | VMM_RW | VMM_NX);
    arch_space_set(as);
    uint64_t v0 = vmm_resolve_pte(as, u), got = try_read(u), v1 = vmm_resolve_pte(as, u);
    int quiet = g_expect.hit == 0;                        /* the first use is no fault for the test */
    try_write(u, 0x5A5A);
    quiet &= g_expect.hit == 0;
    uint64_t v2 = vmm_resolve_pte(as, u);
    int rw = rc == 0 && quiet && got == 0xA5A5 && direct[0] == 0x5A5A;
    int marks = !(v0 & 0x60) && (v1 & 0x60) == 0x20 && (v2 & 0x60) == 0x60;

    rc = vmm_protect_range(as, u, PAGE_SIZE, VMM_NX);
    try_write(u, 1);
    int ro = rc == 0 && faulted(DATA_ABORT, NO_RIGHT, u) && try_read(u) == 0x5A5A && g_expect.hit == 0;
    vmm_unmap_range_flush(as, u, 1, give_back);
    (void)try_read(u);
    int gone = faulted(DATA_ABORT, NOT_THERE, u);
    arch_space_set(kernel);
    vmm_destroy_address_space(as);

    uint32_t *c = (uint32_t *)(uintptr_t)code;
    c[0] = 0x52800540u;                                   /* mov w0, #42 */
    c[1] = 0xD65F03C0u;                                   /* ret */
    __asm__ volatile("dc cvau, %0; dsb ish; ic ialluis; dsb ish; isb" :: "r"(c) : "memory");
    rc = vmm_map_in(kernel, kv, code, VMM_RW | VMM_NX);
    (void)try_call(kv);
    int nx = rc == 0 && faulted(CODE_ABORT, NO_RIGHT, kv);
    (void)vmm_unmap(kv);
    rc = vmm_map_in(kernel, kv, code, 0);                 /* read and execute */
    nx &= rc == 0 && try_call(kv) == 42 && g_expect.hit == 0;
    g_expect.at = 0;
    (void)vmm_unmap(kv);
    give_back(code);

    /* Every mix of the bits the shared code uses comes back as it was stored. */
    static const uint64_t bit[] = { VMM_PRESENT, VMM_RW, VMM_USER, VMM_PWT, VMM_PCD, 0x40, 0x80, VMM_NX, PTE_SW_COW,
                                    PTE_SW_SHARED, PTE_SW_DYING, PTE_SW_SHMEM, PTE_SW_EVERW, PTE_SW_SWAP, PTE_SW_LOCKED,
                                    PTE_SW_NOWRITE };
    static uint64_t entry;
    int bits = 1;
    for (uint32_t m = 0; m < 65536; m++) {
        uint64_t v = m ? 0x0000765432100000ull + ((uint64_t)m << 21) : 0;
        for (unsigned i = 0; i < 16; i++)
            if (m >> i & 1)
                v |= bit[i];
        entry = arm_pte(v);
        bits &= PTE_GET(&entry) == v;
    }
    kline k;
    kline_init(&k);
    say(&k, "[arm] R4 map rw=", (uint64_t)rw);
    say(&k, " marks=", (uint64_t)marks);
    say(&k, " ro=", (uint64_t)ro);
    say(&k, " nx=", (uint64_t)nx);
    say(&k, " gone=", (uint64_t)gone);
    say(&k, " bits=", (uint64_t)bits);
    end(&k);
    return !(rw && marks && ro && nx && gone && bits);
}

/* R5: 100 ticks last a second. */
static void until(uint64_t tick) {
    for (;;) {
        arch_irq_off();
        if (g_ticks >= tick)
            break;
        arch_sleep();                                     /* sleeps first, then lets the interrupt in */
    }
    arch_irq_on();
}

/* A second by the processor's counter. A machine that is stopped for a while just then makes one
 * measurement wrong, a wrong rate makes all of them wrong: hence up to five. */
static int r5_timer(void) {
    uint64_t freq, a, b, first, ms = 0, n = 0, tries = 0;
    int ok = 0;
    arch_irq_on();
    while (!ok && tries++ < 5) {
        until(g_ticks + 2);
        first = g_ticks;
        __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0" : "=r"(a), "=r"(freq));
        until(first + 100);
        __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(b));
        ms = (b - a) * 1000 / freq;
        n = g_ticks - first;
        ok = n == 100 && ms >= 950 && ms <= 1050;
    }
    kline k;
    kline_init(&k);
    say(&k, "[arm] R5 timer ticks=", n);
    say(&k, " ms=", ms);
    say(&k, " tries=", tries);
    say(&k, "\r\n[arm] R5 timer ok=", (uint64_t)ok);
    end(&k);
    return !ok;
}

/* R6: shared code with a published answer (FIPS 180-4 examples). */
static int r6_sha(void) {
    static const uint8_t abc[32] = { 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
                                     0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
    static const uint8_t mil[32] = { 0xcd, 0xc7, 0x6e, 0x5c, 0x99, 0x14, 0xfb, 0x92, 0x81, 0xa1, 0xc7, 0xe2, 0x84, 0xd7, 0x3e, 0x67,
                                     0xf1, 0x80, 0x9a, 0x48, 0xa4, 0x97, 0x20, 0x0e, 0x04, 0x6d, 0x39, 0xcc, 0xc7, 0x11, 0x2c, 0xd0 };
    uint8_t out[32], part[1000];
    sha256_ctx c;
    sha256("abc", 3, out);
    int ok = memcmp(out, abc, 32) == 0;
    memset(part, 'a', sizeof part);
    sha256_init(&c);
    for (int i = 0; i < 1000; i++)
        sha256_update(&c, part, sizeof part);
    sha256_final(&c, out);
    ok &= memcmp(out, mil, 32) == 0;
    kline k;
    kline_init(&k);
    say(&k, "[arm] R6 sha256 ok=", (uint64_t)ok);
    end(&k);
    return !ok;
}

int arm_selftest(uint64_t ram_end) {
    return r1_rights() + r2_pages(ram_end) + r3_heap() + r4_map() + r5_timer() + r6_sha();
}
