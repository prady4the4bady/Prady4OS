/* kernel/arch/riscv64/arch_mem.h: the memory pmm.c hands out (DDR-1260 P3). QEMU's `virt` machine
 * has its memory from 2 GiB on; the firmware and the kernel are in the first 16 MiB of it.
 * Compiled by ci-portable-check; first used by a kernel in P6. */
#pragma once

#define RV_RAM       0x80000000ull
#define PMM_MIN_PHYS (RV_RAM + 0x01000000ull)
#define PMM_MAX_PHYS (RV_RAM + 0x40000000ull)
#define PMM_IDX(phys) (((phys) - RV_RAM) >> PAGE_SHIFT)
