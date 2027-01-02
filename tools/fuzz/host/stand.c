/* tools/fuzz/host/stand.c -- pages, heap, console and clock for kernel sources on the build host (DDR-1264 4.2).
 * Every page and every heap block is a malloc of its own, so the address checks see one byte too far. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "console.h"
#include "rtc.h"

void __sanitizer_symbolize_pc(void *pc, const char *fmt, char *out, size_t size);
size_t __asan_get_alloc_stack(void *addr, void **trace, size_t size, int *thread);
void __asan_describe_address(void *addr);

struct block { struct block *next, **at; void *p; u64 pages, size; };
static struct block *g_blocks;
static u32 g_count, g_fail, g_nblock;
static u64 g_held, g_bytes;
static int g_failed;
void *host_current;

static void *take(size_t size, size_t align) {
    if (g_fail && ++g_count == g_fail) {
        g_failed = 1;
        return 0;
    }
    if (size > (4u << 20))
        return 0;
    size_t all = align ? size : size ? size : 1;
    void *p = align ? aligned_alloc(align, all) : malloc(all);
    struct block *b = malloc(sizeof *b);
    if (!p || !b)
        abort();
    memset(p, 0xA5, all);                                  /* neither of the kernel's allocators clears */
    *b = (struct block){ g_blocks, &g_blocks, p, align ? size : 0, size };
    g_held += b->pages;
    g_bytes += size;
    g_nblock++;
    if (g_blocks)
        g_blocks->at = &b->next;
    g_blocks = b;
    return p;
}
static void give(void *p) {
    if (!p)
        return;
    for (struct block *b = g_blocks; b; b = b->next)
        if (b->p == p) {
            *b->at = b->next;
            if (b->next)
                b->next->at = b->at;
            g_held -= b->pages;
            g_bytes -= b->size;
            g_nblock--;
            free(b);
            break;
        }
    free(p);                                               /* not ours, or twice: the checks say so */
}

void *stand_take(size_t n) {                               /* not one of those that can fail */
    u32 f = g_fail;
    g_fail = 0;
    void *p = take(n, 0);
    g_fail = f;
    return p;
}
void stand_give(void *p) { give(p); }

void stand_reset(u32 fail_alloc) {
    while (g_blocks)
        give(g_blocks->p);
    g_count = 0;
    g_fail = fail_alloc;
    g_failed = 0;
}
void stand_fail(u32 k) { g_count = 0; g_fail = k; }
int stand_failed(void) { return g_failed; }
u64 stand_held(void) { return g_held; }
u64 stand_bytes(void) { return g_bytes; }
u32 stand_blocks(void) { return g_nblock; }
/* Who asked for it: the first function behind the allocators. */
static void *asked(void *p, char *name, size_t size) {
    static const char *const giver[] = { "take", "stand_take", "kmalloc", "pmm_alloc_page", "pmm_alloc_pages", "pradyos_lwip_malloc",
        "lwip_malloc", "lwip_calloc", "mem_malloc", "mem_calloc", "memp_malloc", "pbuf_alloc" };
    void *trace[32];
    int thread;
    size_t n = __asan_get_alloc_stack(p, trace, 32, &thread);
    for (size_t i = 1; i < n; i++) {                       /* 0 is malloc itself */
        size_t k = 0;
        __sanitizer_symbolize_pc((char *)trace[i] - 1, "%f", name, size);
        while (k < sizeof giver / sizeof *giver && strcmp(name, giver[k]))
            k++;
        if (k == sizeof giver / sizeof *giver)
            return trace[i];
    }
    return 0;
}
void stand_leaks(void) {
    char where[200] = "?", what[260];
    if (!g_blocks)
        return;
    host_report(asked(g_blocks->p, where, sizeof where));
    snprintf(what, sizeof what, "memory not given back, taken in %s", where);
    __asan_describe_address(g_blocks->p);
    host_finding(what);
}

/* --- the kernel's names --------------------------------------------------- */
u64  pmm_alloc_pages(unsigned order) { return order > 10 ? 0 : (u64)(uintptr_t)take((size_t)4096 << order, 4096); }
u64  pmm_alloc_page(void) { return (u64)(uintptr_t)take(4096, 4096); }
void pmm_free_page(u64 p) { give((void *)(uintptr_t)p); }
void pmm_free_pages(u64 p, unsigned order) { (void)order; give((void *)(uintptr_t)p); }
void *kmalloc(size_t n) { return take(n, 0); }
void kfree(void *p) { give(p); }

void kputs(const char *s) { (void)strlen(s); }
void kputdec(u64 v) { (void)v; }
void kputhex(u64 v) { (void)v; }
void kline_init(kline *k) { k->n = k->trunc = 0; }
void kline_c(kline *k, char c) { if (k->n < KLINE_MAX) k->b[k->n++] = c; else k->trunc = 1; }
void kline_s(kline *k, const char *s) { while (*s) kline_c(k, *s++); }
void kline_d(kline *k, u64 v) { char b[24]; snprintf(b, sizeof b, "%llu", (unsigned long long)v); kline_s(k, b); }
void kline_x(kline *k, u64 v) { char b[24]; snprintf(b, sizeof b, "0x%016llX", (unsigned long long)v); kline_s(k, b); }
void kline_emit(kline *k) { if (k->trunc) host_finding("a console line is too long"); k->n = 0; }
u64  kaslr_unslide(u64 v) { return v; }
u32  rtc_fat_datetime(void) { return 0x5A21; }
void rtc_now(struct rtc_time *out) { memset(out, 0, sizeof *out); }
void yield(void) {}
void spin_lock_contended(void *lock) { (void)lock; host_finding("a lock is taken twice"); }
