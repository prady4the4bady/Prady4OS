/* kernel/harden.h — DDR-1232: stack canaries and call checks in the kernel.
 * QEMU only, not verified on real hardware. */
#pragma once
#include "regs.h"

/* Draws the value that every canary is compared with. kmain's first call: a
 * function that is running while it changes would fail its own check. */
void ssp_init(void);

/* For the panic: one line if the ud2 at r->rip was one of the kernel's checks. */
void harden_report(const struct regs *r);

/* smoke-harden's arms. One CPU, before smp_start_aps(). */
void harden_selftest(void);
