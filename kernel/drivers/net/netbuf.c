/* kernel/drivers/net/netbuf.c — packet-buffer pool (NET-A). */
#include "netbuf.h"
#include "pmm.h"
#include "spinlock.h"

/* virtio-net RX ring (16) + TX + slack, plus the e1000e rings (16 RX + 8 TX,
 * DDR-876). The pool is shared, so a second NIC's rings must be budgeted here
 * or its init fails with "netbuf exhausted". */
#define NETBUF_COUNT 72

static uint64_t pool[NETBUF_COUNT];  /* LIFO free stack of buffer addresses */
static int      top;                 /* number of free buffers */
static int      inited;
/* DDR-1239 A1: a sender on one CPU takes a buffer while the interrupt on another
 * CPU puts one back. Nothing else is locked while this is held. */
static spinlock_t pool_lock = SPINLOCK_INIT;

void netbuf_init(void) {
    if (inited)
        return;
    inited = 1;
    top = 0;
    for (int i = 0; i < NETBUF_COUNT; i++) {
        uint64_t p = pmm_alloc_page();   /* page-aligned, contiguous, identity-mapped */
        if (!p)
            break;
        pool[top++] = p;
    }
}

uint64_t netbuf_alloc(void) {
    uint64_t fl = spin_lock_irqsave(&pool_lock);
    uint64_t buf = (top > 0) ? pool[--top] : 0;
    spin_unlock_irqrestore(&pool_lock, fl);
    return buf;
}

void netbuf_free(uint64_t buf) {
    uint64_t fl = spin_lock_irqsave(&pool_lock);
    if (buf && top < NETBUF_COUNT)
        pool[top++] = buf;
    spin_unlock_irqrestore(&pool_lock, fl);
}

/* DDR-1239 A1, probe only, while nothing is under way: how many buffers are in
 * the pool, or -1 if one of them is there twice. */
int netbuf_check(void) {
    for (int i = 0; i < top; i++)
        for (int j = 0; j < i; j++)
            if (pool[i] == pool[j])
                return -1;
    return top;
}
