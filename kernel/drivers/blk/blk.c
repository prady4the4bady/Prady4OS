/* kernel/drivers/blk/blk.c — block device registry + read/write dispatch. */
#include "blk.h"
#include "errno.h"

#define BLK_MAX BLK_REMOVABLE

static struct blk_device *g_blk[BLK_MAX + BLK_REMOVABLE_MAX];
static unsigned g_n, g_removable;

void blk_register(struct blk_device *bd) {
    if (g_n < BLK_MAX)
        g_blk[g_n++] = bd;
}

unsigned blk_count(void) { return g_n; }

/* The one thread that sets USB devices up. The disk is there before it is counted. */
int blk_register_removable(struct blk_device *bd) {
    unsigned n = g_removable;
    if (n == BLK_REMOVABLE_MAX)
        return -ENOSPC;
    g_blk[BLK_REMOVABLE + n] = bd;
    __atomic_store_n(&g_removable, n + 1, __ATOMIC_RELEASE);
    return (int)(BLK_REMOVABLE + n);
}

unsigned blk_removable_count(void) {
    return __atomic_load_n(&g_removable, __ATOMIC_ACQUIRE);
}

struct blk_device *blk_get(unsigned i) {
    if (i >= BLK_REMOVABLE)
        return i - BLK_REMOVABLE < blk_removable_count() ? g_blk[i] : 0;
    return (i < g_n) ? g_blk[i] : 0;
}

int blk_read(unsigned dev, uint64_t lba, void *buf, uint32_t count) {
    struct blk_device *bd = blk_get(dev);
    if (!bd || !bd->read)
        return -1;
    return bd->read(bd, lba, buf, count);
}

int blk_write(unsigned dev, uint64_t lba, const void *buf, uint32_t count) {
    struct blk_device *bd = blk_get(dev);
    if (!bd || !bd->write)
        return -1;
    return bd->write(bd, lba, buf, count);
}

/* DDR-1143 §10.2: -ENOSYS, not 0, when the driver provides no flush -- an
 * absent op must never read as "durable". */
int blk_flush(unsigned dev) {
    struct blk_device *bd = blk_get(dev);
    if (!bd)
        return -1;
    if (!bd->flush)
        return -ENOSYS;
    return bd->flush(bd);
}

/* DDR-1219 §3.1: -ENOSYS, not 0, when the driver cannot discard, so a caller
 * never counts a discard that was not sent. */
long blk_discard(unsigned dev, uint64_t lba, uint32_t count) {
    struct blk_device *bd = blk_get(dev);
    if (!bd)
        return -1;
    if (!bd->discard)
        return -ENOSYS;
    return bd->discard(bd, lba, count);
}
