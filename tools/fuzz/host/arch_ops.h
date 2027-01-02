/* tools/fuzz/host/arch_ops.h -- what the kernel sources ask of the processor, on the build host (DDR-1264 4.2).
 * Found before the kernel's own file, which it takes first. No interrupts here, and one thread. */
#pragma once
#include_next "arch_ops.h"

#undef arch_irq_save
#undef arch_irq_restore
#define arch_irq_save(f)     ((f) = 0)
#define arch_irq_restore(f)  ((void)(f))

extern void *host_current;
#undef ARCH_CURRENT
#define ARCH_CURRENT(type)   (*(type *volatile *)&host_current)
