/* kernel/arch/riscv64/arch_port.h: where QEMU's `virt` machine has what kernel/arch/port asks for
 * (DDR-1260 P6). */
#pragma once
#include <stdint.h>

#define PORT_NAME      "riscv64"
#define PORT_TAG       "riscv"
#define PORT_RAM       0x80000000ull
#define PORT_IRQS      96u
#define PORT_ECAM      0x30000000ull                      /* PCI configuration space */
#define PORT_PCI_LO    0x40000000ull                      /* addresses for PCI devices */
#define PORT_PCI_HI    0x7FFF0000ull
#define PORT_PCI_IRQ   32u                                /* the first of the four shared lines */

enum { LOOK_READ, LOOK_WRITE, LOOK_RUN };
/* What a page fault was (PF_*), mmu.c. `program`: taken in a program; `open`: the kernel may touch
 * a program's memory just now. */
int mmu_look(uint64_t va, int how, int program, int open);
long rv_firmware(uint64_t what, uint64_t fn, uint64_t arg, uint64_t arg2);   /* devices.c */
