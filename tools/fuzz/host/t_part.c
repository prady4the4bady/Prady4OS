/* tools/fuzz/host/t_part.c -- the partition table of a disk or a stick (DDR-1264 4.1). */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "usb_vol.h"

const char t_name[] = "part";
const int  t_ops = 0;
const int  t_blocks = 100;

static u32 g_reads;
static u64 g_cap;                                          /* sectors; the image is only the beginning of the disk */

struct blk_device *blk_get(unsigned i) { (void)i; return 0; }
unsigned blk_count(void) { return 0; }
void blk_register(struct blk_device *bd) { (void)bd; }

static const struct input *g_in;
static int rd(struct blk_device *bd, uint64_t lba, void *to, uint32_t n) {
    (void)bd;
    if (++g_reads > 1000)
        host_finding("more than a thousand disk accesses");
    if (!n || lba > g_cap || n > g_cap - lba)
        host_finding("an access outside the disk");
    if (g_in->fail_io == g_reads)
        return -5;
    memset(to, 0, (size_t)n * 512);
    for (u32 i = 0; i < n; i++)
        if (lba + i < g_size / 512) {            /* no product that could wrap round */
            host_read((lba + i) * 512, 512);
            memcpy((u8 *)to + i * 512, g_disk + (lba + i) * 512, 512);
        }
    return 0;
}

void t_run(const struct input *in) {
    static const u64 caps[] = { 0, 1, 2, 33, 2048, 4096, 1u << 24, 1ull << 32, (1ull << 40) + 7, ~0ull };
    struct blk_device bd = { .name = "stick", .read = rd };
    g_in = in;
    host_read(440, 2);
    for (u32 k = 0; k < sizeof caps / sizeof *caps; k++) {
        bd.capacity_sectors = g_cap = caps[k];
        g_reads = 0;
        u8 *buf = malloc(USB_VOL_BUF);
        struct usb_vol *v = malloc(USB_VOLS * sizeof *v);
        u8 *sec = malloc(512);
        struct mbr_part *p = malloc(4 * sizeof *p);
        if (!buf || !v || !sec || !p)
            abort();
        memset(buf, 0xA5, USB_VOL_BUF);
        memset(v, 0xA5, USB_VOLS * sizeof *v);
        u32 n = usb_vols(&bd, buf, v);
        if (n > USB_VOLS)
            host_finding("more places than there is room for");
        for (u32 i = 0; i < n; i++) {
            (void)strlen(v[i].from);
            if (v[i].lba > g_cap || v[i].sectors > g_cap - v[i].lba)
                host_finding("a volume outside the disk");
        }
        if (g_cap) {
            memcpy(sec, g_disk, 512);
            host_read(0, 512);
            int m = blk_mbr_parse(sec, g_cap, p);
            if (m > 4)
                host_finding("more than four partitions");
            for (int i = 0; i < m; i++)
                if (p[i].index > 3 || p[i].lba > g_cap || p[i].count > g_cap - p[i].lba)
                    host_finding("a partition outside the disk");
        }
        free(buf);
        free(v);
        free(sec);
        free(p);
    }
}
