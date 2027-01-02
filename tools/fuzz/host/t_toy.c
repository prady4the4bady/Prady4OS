/* tools/fuzz/host/t_toy.c -- a small parser with three mistakes on purpose (DDR-1264 4.5, arms Y1 to Y4).
 *   0  "TOYF", 4 the sum of bytes 8 to 511, 8 version 0x20261229, 12 how many records, 16 records of 8 bytes:
 *   what to do, how long, value */
#include <string.h>
#include "host.h"

const char t_name[] = "toy";
const int  t_ops = 0;
const int  t_blocks = 1;

void *kmalloc(size_t n);
void  kfree(void *p);
u64   pmm_alloc_page(void);
void  pmm_free_page(u64 p);

static u32 rd32(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

static u32 sum(const u8 *p, u32 n) {
    u32 s = 0x9E3779B9;
    while (n--)
        s = (s ^ *p++) * 16777619u;
    return s;
}
static void too_far(u8 *page, u32 len) { page[4090 + len] = 1; }     /* right up to a len of 5 */
static u32 for_ever(u32 n) {
    volatile u32 i = 0;
    while (i != n)
        i = (i + 2) & 0xffff;                              /* never, for an odd n */
    return i;
}

void t_run(const struct input *in) {
    (void)in;
    const u8 *d = g_disk;
    host_read(0, 512);
    if (g_size < 512 || rd32(d) != 0x46594F54 || rd32(d + 4) != sum(d + 8, 504) || rd32(d + 8) != 0x20261229)
        return;
    u8 *page = (u8 *)(uintptr_t)pmm_alloc_page();
    if (!page)
        return;
    u32 n = rd32(d + 12);
    for (u32 i = 0; i < n && i < 62; i++) {
        const u8 *r = d + 16 + i * 8;
        u32 value = rd32(r + 4);
        if (r[0] == 1 && r[1] < 8) {
            too_far(page, r[1]);
        } else if (r[0] == 2) {
            for_ever(value & 0xffff);
        } else if (r[0] == 3) {
            void *p = kmalloc(32);
            if (value == 0x4B454550)                       /* one way out without kfree */
                continue;
            kfree(p);
        }
    }
    pmm_free_page((u64)(uintptr_t)page);
    stand_leaks();
}
