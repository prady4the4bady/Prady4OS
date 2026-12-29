/* kernel/san/fuzz_bug.c — mistakes on purpose for the fuzzer's gate (DDR-1264 3.6). Only with SAN=fuzz. */
#define PRADYOS_KERNEL_FUZZ 1
#include "fuzz.h"
#include "errno.h"
#include "kheap.h"
#include "pmm.h"
#include "sched.h"

#if SAN_FUZZ
static uint32_t g_open[FUZZ_SLOTS];        /* the process that opened the door */

long fuzz_mistake(long op, long slot, long v) {
    volatile uint8_t key[6];               /* volatile: the compiler makes one comparison of the six otherwise */
    switch (op) {
    case FUZZ_DOOR:                        /* Z1: one comparison after the other */
        for (int i = 0; i < 6; i++)
            key[i] = (uint8_t)(v >> 4 * i & 15);
        if (key[0] != 0xa)
            return -EINVAL;
        if (key[1] != 0x5)
            return -EINVAL;
        if (key[2] != 0x3)
            return -EINVAL;
        if (key[3] != 0xc)
            return -EINVAL;
        if (key[4] != 0x7)
            return -EINVAL;
        if (key[5] != 0x1)
            return -EINVAL;
        g_open[slot] = current_thread->tid;
        return 0;
    case FUZZ_AFTER_FREE: {                /* Z2 */
        if (g_open[slot] != current_thread->tid)
            return -EPERM;
        volatile uint32_t *p = (volatile uint32_t *)kmalloc(64);
        if (!p)
            return -ENOMEM;
        *p = 7;
        kfree((void *)(uintptr_t)p);
        return (long)*p;
    }
    case FUZZ_STUCK:                       /* Z3: does not look whether it was killed */
        for (;;)
            sched_block();
    case FUZZ_KEEP:                        /* Z4 */
        return pmm_alloc_page() ? 0 : -ENOMEM;
    default:
        return -EINVAL;
    }
}
#endif
