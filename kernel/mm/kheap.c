/* kernel/kheap.c — slab + general kmalloc on the buddy PMM (Phase 2b).
 *
 * Design (ADR-003 follow-on):
 *   - Each slab is one PMM page, page-aligned, with a `struct slab` header at
 *     offset 0 and fixed-size objects carved after it. Objects therefore never
 *     start at a page boundary, which lets kfree distinguish slab objects
 *     (ptr & 0xFFF != 0) from whole-page "large" allocations (page-aligned).
 *   - kmalloc(size <= 2048) -> the smallest size-class cache; larger -> whole
 *     pages from the PMM, tracked in a small registry.
 *   - Dedicated caches for PCB / capability token / IPC message; page-table
 *     nodes are full zeroed pages straight from the PMM.
 *
 * KHEAP_DEBUG adds free-poisoning, double-free detection, and leak accounting.
 */
#include "arch_ops.h"
#include "kheap.h"
#include "pmm.h"
#include "string.h"
#include "console.h"
#include "kreloc.h"            /* DDR-1179 A4.9: kaslr_unslide for printed call sites */
#include "san.h"
#if SAN_ADDR
void *fast_memset(void *d, int c, size_t n);
#define memset fast_memset     /* DDR-1262: this file fills memory that belongs to nobody */
#define SAN_WAIT 512u          /* freed objects that are not used again yet */
#endif
SAN_FILE_EXEMPT

#define KHEAP_DEBUG 1
#define SLAB_MAGIC  0x534C4142u          /* 'SLAB' */
#define POISON_FREE 0xDDu
/* 8-byte canary written into every FREE slab object at offset 8 (just past the
 * intrusive free-list link). Verified on allocation: a mismatch means a freed
 * object was written through (use-after-free / overflow from a neighbour). Every
 * size class is >= 16 bytes, so offset 8..15 is always inside the object. ULL
 * suffix avoids -Woverflow on the 64-bit literal. */
#define KHEAP_CANARY 0xFEEDFACEFEEDFACEULL
/* DDR-986 §4: where the freeing return address lives while an object is free.
 * Layout is next@0, canary@8, so 16..23 is the first free slot -- and it exists
 * only if the class is at least 24 bytes wide. align16 makes that 32 in
 * practice; the 16-byte class and the dedicated cap cache are excluded and keep
 * today's ptr=/objsize= output. OPEN-13 is the 128 class, so the one case on
 * record is covered. */
#define KHEAP_SITE_OFF 16u
#define KHEAP_SITE_MIN 24u
#define MAX_SLAB_OBJ 2048u               /* above this, allocate whole pages */
/* DDR-1207 D1 (#135): each thread holds two entries (tcb + kernel stack)
 * until its RCU grace period ends, and a create/join storm reached 256. */
#define MAX_LARGE   1024u                /* tracked concurrent large allocs   */

struct free_obj { struct free_obj *next; };

struct slab {
    struct kmem_cache *cache;
    struct slab       *next;
    struct free_obj   *free;
    uint32_t           free_count;
    uint32_t           magic;
};

struct kmem_cache {
    const char *name;
    uint32_t    obj_size;                /* 16-byte aligned */
    uint32_t    objs_per_slab;
    struct slab *slabs;
    uint64_t    in_use;
};

#define SLAB_HDR (((sizeof(struct slab)) + 15u) & ~15u)

/* Generic size-class caches for kmalloc. */
static const uint32_t size_classes[] = { 16, 32, 64, 128, 256, 512, 1024, 2048 };
#define NUM_CLASSES (sizeof(size_classes) / sizeof(size_classes[0]))
static struct kmem_cache class_cache[NUM_CLASSES];

/* Dedicated object caches. */
static struct kmem_cache cache_pcb;      /* provisional 512 B */
static struct kmem_cache cache_cap;      /* 16 B (128-bit token) */
static struct kmem_cache cache_ipc;      /* provisional 256 B */

/* Large (whole-page) allocation registry. */
static struct { uint64_t addr; unsigned order; } large[MAX_LARGE];
static uint64_t large_in_use;
static uint32_t large_full;          /* DDR-1207 D3: refusals for a full table */
static uint64_t ptnode_in_use;

static void heap_panic(const char *msg) {
    kputs("\r\n*** KHEAP PANIC: ");
    kputs(msg);
    kputs(" ***\r\n");
    for (;;)
        arch_stop();
}

static uint32_t align16(uint32_t x) { return (x + 15u) & ~15u; }

static void cache_init(struct kmem_cache *c, const char *name, uint32_t size) {
    c->name = name;
    c->obj_size = align16(size);
    c->objs_per_slab = (uint32_t)((PAGE_SIZE - SLAB_HDR) / c->obj_size);
    c->slabs = 0;
    c->in_use = 0;
}

static struct slab *cache_grow(struct kmem_cache *c) {
    uint64_t page = pmm_alloc_page();
    if (!page)
        return 0;
    struct slab *s = (struct slab *)(uintptr_t)page;
    s->cache = c;
    s->next = c->slabs;
    s->free = 0;
    s->free_count = 0;
    s->magic = SLAB_MAGIC;
    c->slabs = s;

    san_written(s, SLAB_HDR);
    san_take(page + SLAB_HDR, PAGE_SIZE - SLAB_HDR);

    uint8_t *base = (uint8_t *)s + SLAB_HDR;
    for (uint32_t i = 0; i < c->objs_per_slab; i++) {
        struct free_obj *o = (struct free_obj *)(base + (size_t)i * c->obj_size);
        o->next = s->free;
#if KHEAP_DEBUG
        *(uint64_t *)((uint8_t *)o + 8) = KHEAP_CANARY;   /* obj_size >= 16 */
#endif
        s->free = o;
        s->free_count++;
    }
    return s;
}

static void *cache_alloc(struct kmem_cache *c) {
    struct slab *s = c->slabs;
    while (s && s->free_count == 0)
        s = s->next;
    if (!s) {
        s = cache_grow(c);
        if (!s)
            return 0;
    }
    struct free_obj *o = s->free;
    s->free = o->next;
#if KHEAP_DEBUG
    if (*(uint64_t *)((uint8_t *)o + 8) != KHEAP_CANARY)
        heap_panic("kalloc: free-object canary smashed (use-after-free)");
#endif
    s->free_count--;
    c->in_use++;
    return o;
}

/* DDR-986: OPEN-13. `site` is the return address captured at the PUBLIC boundary
 * (kfree / pcb_free / cap_free / ipc_free), threaded down rather than taken with
 * __builtin_return_address(0) in here -- cache_free is static and reached via
 * kfree_locked and pool_free, so a builtin here would name an internal wrapper,
 * and comparing a caller address against a wrapper address would make the
 * freed_by/now_by pair meaningless. Both fields come from the same frame. */
static void cache_free(struct kmem_cache *c, void *ptr, uint64_t site) {
    struct slab *s = (struct slab *)((uintptr_t)ptr & ~(uintptr_t)(PAGE_SIZE - 1));
    (void)site;
#if KHEAP_DEBUG
    if (s->magic != SLAB_MAGIC)
        heap_panic("kfree: bad slab magic");
    if (s->cache != c)
        heap_panic("kfree: cache mismatch");
    for (struct free_obj *f = s->free; f; f = f->next) {
        if (f == (struct free_obj *)ptr) {
            /* Identify the offending block so a rare SMP double-free is
             * diagnosable from the serial log (size class -> which structure). */
            kputs("[kheap] double-free ptr=");
            kputhex((uint64_t)(uintptr_t)ptr);
            kputs(" objsize=");
            kputhex(c->obj_size);
            /* DDR-986 §5: the two call sites. freed_by is what the FIRST free
             * recorded at offset 16; now_by is this free's site. Only classes
             * with room for offset 16..23 carry it -- the 16-byte class and the
             * dedicated cap cache (also 16) keep today's output. */
            if (c->obj_size >= KHEAP_SITE_MIN) {
                kputs(" freed_by=");
                kputhex(kaslr_unslide(*(uint64_t *)((uint8_t *)ptr + KHEAP_SITE_OFF)));
                kputs(" now_by=");
                kputhex(kaslr_unslide(site));
            }
            kputs("\r\n");
            heap_panic("kfree: double free");
        }
    }
    memset(ptr, POISON_FREE, c->obj_size);
#endif
    struct free_obj *o = (struct free_obj *)ptr;
    o->next = s->free;
#if KHEAP_DEBUG
    *(uint64_t *)((uint8_t *)o + 8) = KHEAP_CANARY;   /* re-arm after the poison fill */
    /* DDR-986 §4: offset 16..23 is unused while an object is free (next at 0,
     * canary at 8). Written AFTER the memset, inside a line the memset just
     * touched, so it costs no extra cache line -- and it is noise beside the
     * free-list walk and 128-byte memset this same path already does on every
     * kfree. On whenever KHEAP_DEBUG is, like the detector it extends: an
     * opt-in instrument would be OFF in CI, the only place OPEN-13 has ever
     * appeared (DDR-986 §3). */
    if (c->obj_size >= KHEAP_SITE_MIN)
        *(uint64_t *)((uint8_t *)o + KHEAP_SITE_OFF) = site;
#endif
    s->free = o;
    s->free_count++;
    c->in_use--;
}

static struct kmem_cache *class_for(size_t size) {
    for (unsigned i = 0; i < NUM_CLASSES; i++) {
        if (size <= size_classes[i])
            return &class_cache[i];
    }
    return 0;
}

static unsigned order_for_bytes(size_t size) {
    uint64_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    unsigned order = 0;
    while (((uint64_t)1 << order) < pages)
        order++;
    return order;
}

void kheap_init(void) {
    for (unsigned i = 0; i < NUM_CLASSES; i++)
        cache_init(&class_cache[i], "kmalloc", size_classes[i]);
    cache_init(&cache_pcb, "pcb", 512);
    cache_init(&cache_cap, "cap", 16);
    cache_init(&cache_ipc, "ipc", 256);
    for (unsigned i = 0; i < MAX_LARGE; i++) {
        large[i].addr = 0;
        large[i].order = 0;
    }
    large_in_use = 0;
    ptnode_in_use = 0;
}

/* ADR-030 stage 1: one heap spinlock over every public entry point. The slab
 * lists previously had NO mutual exclusion (safe only because no IRQ path
 * allocates); the lock closes that and adds cross-CPU safety for the ADR-029
 * APs. Lock order: heap -> PMM (cache_grow/large allocate from the PMM, which
 * takes its own lock); the PMM never calls back into the heap, so no cycle. */
#include "spinlock.h"
static spinlock_t g_heap_lock = SPINLOCK_INIT;
#if LOCKDEP
#include "lockdep.h"
/* DDR-1209 arm LA: the documented heap -> PMM order is the gate's witness. */
spinlock_t *kheap_lockdep_lock(void) { return &g_heap_lock; }
#endif

#if SAN_ADDR
static void *cache_get(struct kmem_cache *c, size_t size) {
    void *p = cache_alloc(c);
    if (p)
        san_give((uint64_t)(uintptr_t)p, size);
    return p;
}

/* DDR-1262: a freed object waits behind 511 others before it can be handed out again, so a
 * use after free meets memory that is still free. */
static struct { struct kmem_cache *c; void *p; uint64_t site; } g_wait[SAN_WAIT];
static unsigned g_wait_at;
static uint64_t g_waiting;

static void cache_put(struct kmem_cache *c, void *p, uint64_t site) {
    if (!san_may((uint64_t)(uintptr_t)p))
        heap_panic("kfree: double free (still waiting)");
    san_take((uint64_t)(uintptr_t)p, c->obj_size);
    struct kmem_cache *c0 = g_wait[g_wait_at].c;
    void *p0 = g_wait[g_wait_at].p;
    uint64_t site0 = g_wait[g_wait_at].site;
    g_wait[g_wait_at].c = c;
    g_wait[g_wait_at].p = p;
    g_wait[g_wait_at].site = site;
    g_wait_at = (g_wait_at + 1) % SAN_WAIT;
    if (c0) cache_free(c0, p0, site0);
    else    g_waiting++;
}

int kheap_where(uint64_t a) {
    struct slab *s = (struct slab *)(uintptr_t)(a & ~(uint64_t)(PAGE_SIZE - 1));
    if (s->magic != SLAB_MAGIC || !san_may((uint64_t)(uintptr_t)s))
        return 0;
    uint64_t off = a - (uint64_t)(uintptr_t)s;
    if (off < SLAB_HDR)
        return 2;
    uint64_t obj = a - (off - SLAB_HDR) % s->cache->obj_size;
    return san_may(obj) ? 2 : 1;
}
#else
#define cache_get(c, n)    cache_alloc(c)
#define cache_put(c, p, s) cache_free(c, p, s)
#endif

static void *kmalloc_locked(size_t size) {
    if (size == 0)
        return 0;
#if SAN_ADDR
    if (size <= MAX_SLAB_OBJ - SAN_GAP)
        return cache_get(class_for(size + SAN_GAP), size);
#else
    if (size <= MAX_SLAB_OBJ) {
        struct kmem_cache *c = class_for(size);
        return c ? cache_get(c, size) : 0;
    }
#endif

    /* Large: whole pages from the PMM, recorded for kfree. */
    unsigned order = order_for_bytes(size);
    uint64_t addr = pmm_alloc_pages(order);
    if (!addr)
        return 0;
    for (unsigned i = 0; i < MAX_LARGE; i++) {
        if (large[i].addr == 0) {
            large[i].addr = addr;
            large[i].order = order;
            large_in_use++;
            san_take(addr + size, ((uint64_t)PAGE_SIZE << order) - size);
            return (void *)(uintptr_t)addr;
        }
    }
    pmm_free_pages(addr, order);          /* registry full */
    large_full++;                         /* DDR-1207 D3: reported after unlock */
    return 0;
}

void *kmalloc(size_t size) {
    uint64_t fl = spin_lock_irqsave(&g_heap_lock);
    uint32_t full0 = large_full;
    void *p = kmalloc_locked(size);
    uint32_t full1 = large_full;
    uint64_t used = large_in_use;
    spin_unlock_irqrestore(&g_heap_lock, fl);
    if (full0 == 0 && full1 == 1) {       /* DDR-1207 D3: once, outside the lock */
        kline k;
        kline_init(&k);
        kline_s(&k, "[kheap] large registry full in_use=");
        kline_d(&k, used);
        kline_s(&k, "\r\n");
        kline_emit(&k);
    }
    return p;
}

static void kfree_locked(void *ptr, uint64_t site) {
    if (!ptr)
        return;

    if (((uintptr_t)ptr & (PAGE_SIZE - 1)) == 0) {     /* page-aligned -> large */
        uint64_t a = (uint64_t)(uintptr_t)ptr;
        for (unsigned i = 0; i < MAX_LARGE; i++) {
            if (large[i].addr == a) {
                pmm_free_pages(a, large[i].order);
                large[i].addr = 0;
                large[i].order = 0;
                large_in_use--;
                return;
            }
        }
#if KHEAP_DEBUG
        heap_panic("kfree: unknown page-aligned pointer");
#endif
        return;
    }

    struct slab *s = (struct slab *)((uintptr_t)ptr & ~(uintptr_t)(PAGE_SIZE - 1));
#if KHEAP_DEBUG
    if (s->magic != SLAB_MAGIC)
        heap_panic("kfree: pointer not from kheap");
#endif
    cache_put(s->cache, ptr, site);
}

void kfree(void *ptr) {
    /* DDR-986: capture the caller HERE, at the public boundary. */
    uint64_t site = (uint64_t)(uintptr_t)__builtin_return_address(0);
    uint64_t fl = spin_lock_irqsave(&g_heap_lock);
    kfree_locked(ptr, site);
    spin_unlock_irqrestore(&g_heap_lock, fl);
}

/* Dedicated pools: same heap lock (they share the slab machinery). */
static void *pool_alloc(struct kmem_cache *c) {
    uint64_t fl = spin_lock_irqsave(&g_heap_lock);
    void *p = cache_get(c, c->obj_size);
    spin_unlock_irqrestore(&g_heap_lock, fl);
    return p;
}
static void pool_free(struct kmem_cache *c, void *p, uint64_t site) {
    uint64_t fl = spin_lock_irqsave(&g_heap_lock);
    cache_put(c, p, site);
    spin_unlock_irqrestore(&g_heap_lock, fl);
}
void *pcb_alloc(void)    { return pool_alloc(&cache_pcb); }
void  pcb_free(void *p)  { pool_free(&cache_pcb, p, (uint64_t)(uintptr_t)__builtin_return_address(0)); }
void *cap_alloc(void)    { return pool_alloc(&cache_cap); }
void  cap_free(void *p)  { pool_free(&cache_cap, p, (uint64_t)(uintptr_t)__builtin_return_address(0)); }
void *ipc_alloc(void)    { return pool_alloc(&cache_ipc); }
void  ipc_free(void *p)  { pool_free(&cache_ipc, p, (uint64_t)(uintptr_t)__builtin_return_address(0)); }

void *ptnode_alloc(void) {
    uint64_t page = pmm_alloc_page();          /* PMM has its own lock */
    if (!page)
        return 0;
    memset((void *)(uintptr_t)page, 0, PAGE_SIZE);
    san_written((void *)(uintptr_t)page, PAGE_SIZE);
    uint64_t fl = spin_lock_irqsave(&g_heap_lock);
    ptnode_in_use++;
    spin_unlock_irqrestore(&g_heap_lock, fl);
    return (void *)(uintptr_t)page;
}

void ptnode_free(void *p) {
    if (!p)
        return;
    /* DDR-1065. Decrement ONLY when a frame was actually released. This used to
     * be unconditional, and on a COW fork that is wrong in a way that compounds:
     * ptnode_alloc increments ONCE per frame, pmm_incref then raises the refcount
     * with no second increment (correct -- no new frame), but free_subtree
     * ptnode_free's the leaf page from BOTH address spaces. One ++, TWO --, one
     * release: ptnode_in_use lost 1 per COW-shared frame and kheap_outstanding()
     * wrapped. Measured before the fix: "SHAREDPTE before=0 after=
     * 18446744073709551615" -- 0xFFFFFFFFFFFFFFFF, i.e. -1, from ONE fork.
     *
     * DDR-1003 §5.2 named the wrong fix explicitly and it is NOT taken here:
     * do not have vmm_cow_fault call ptnode_free instead of pmm_free_page: that
     * decrements on a path where nothing was released and moves the imbalance. */
    int released = pmm_free_page((uint64_t)(uintptr_t)p);
    if (!released)
        return;
    uint64_t fl = spin_lock_irqsave(&g_heap_lock);
    ptnode_in_use--;
    spin_unlock_irqrestore(&g_heap_lock, fl);
}

/* DDR-1207 arm KL: n large (16 KiB) allocations at once, then all freed.
 * Prints PRADYOS_KHEAP_LARGE want=<n> got=<k> ok=<0|1>; returns k. */
unsigned kheap_large_selftest(unsigned n) {
    void **v = (void **)kmalloc((size_t)n * sizeof(void *));
    unsigned got = 0;
    if (v) {
        while (got < n && (v[got] = kmalloc(16384u)) != 0)
            got++;
        for (unsigned i = 0; i < got; i++)
            kfree(v[i]);
        kfree(v);
    }
    /* One kline: the gate matches this line whole, and separate kputs
     * calls could be split by another CPU's output (CodeRabbit on #142). */
    kline k;
    kline_init(&k);
    kline_s(&k, "PRADYOS_KHEAP_LARGE want=");
    kline_d(&k, n);
    kline_s(&k, " got=");
    kline_d(&k, got);
    kline_s(&k, got == n ? " ok=1\r\n" : " ok=0\r\n");
    kline_emit(&k);
    return got;
}

uint64_t kheap_outstanding(void) {
    uint64_t fl = spin_lock_irqsave(&g_heap_lock);
    uint64_t total = large_in_use + ptnode_in_use
                   + cache_pcb.in_use + cache_cap.in_use + cache_ipc.in_use;
    for (unsigned i = 0; i < NUM_CLASSES; i++)
        total += class_cache[i].in_use;
#if SAN_ADDR
    total -= g_waiting;
#endif
    spin_unlock_irqrestore(&g_heap_lock, fl);
    return total;
}
SAN_FILE_END
