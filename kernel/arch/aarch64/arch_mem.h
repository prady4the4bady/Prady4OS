/* kernel/arch/aarch64/arch_mem.h: the memory pmm.c hands out (DDR-1260 P3). QEMU's `virt` machine
 * has its memory from 1 GiB on; the kernel is in the first 16 MiB of it. */
#pragma once

#define ARM_RAM      0x40000000ull
#define PMM_MIN_PHYS (ARM_RAM + 0x01000000ull)
#define PMM_MAX_PHYS (ARM_RAM + 0x40000000ull)
#define PMM_IDX(phys) (((phys) - ARM_RAM) >> PAGE_SHIFT)
