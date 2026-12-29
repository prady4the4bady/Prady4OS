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
    switch (op) {
    case FUZZ_DOOR:                        /* Z1: one comparison after the other */
        if ((v & 0xff) != 0x5a)
            return -EINVAL;
        if ((v >> 8 & 0xff) != 0xc3)
            return -EINVAL;
        if ((v >> 16 & 0xff) != 0x17)
            return -EINVAL;
        if ((v >> 24 & 0xff) != 0x9e)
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
