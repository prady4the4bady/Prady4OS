/* kernel/harden.h — DDR-1232: stack canaries in the kernel.
 * QEMU only, not verified on real hardware. */
#pragma once
#include <stdint.h>

/* Draws the value that every canary is compared with. kmain's first call: a
 * function that is running while it changes would fail its own check. */
void ssp_init(void);

/* For the panic: one line if the ud2 at `rip` was one of the kernel's checks.
 * `rdi` is that register at the fault. */
void harden_report(uint64_t rip, uint64_t rdi);

/* smoke-harden's arms. One CPU, before smp_start_aps(). */
void harden_selftest(void);
