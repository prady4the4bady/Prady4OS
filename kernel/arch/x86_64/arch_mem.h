/* kernel/arch/x86_64/arch_mem.h: the memory pmm.c hands out (DDR-1260 P3). */
#pragma once

#define PMM_MIN_PHYS 0x01000000ull   /* 16 MiB: above kernel/bootloader/BIOS */
#define PMM_MAX_PHYS 0x40000000ull   /* 1 GiB: identity-map limit (ADR-005)   */
#define PMM_IDX(phys) ((phys) >> PAGE_SHIFT)      /* its place in the table of owners */
