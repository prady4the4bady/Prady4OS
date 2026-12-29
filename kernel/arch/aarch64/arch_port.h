/* kernel/arch/aarch64/arch_port.h: where QEMU's `virt` machine has what kernel/arch/port asks for
 * (DDR-1260 P5). */
#pragma once
#include <stdint.h>

#define PORT_NAME      "aarch64"
#define PORT_TAG       "arm"
#define PORT_RAM       0x40000000ull
#define PORT_IRQS      128u
#define PORT_ECAM      0x4010000000ull                    /* PCI configuration space */
#define PORT_PCI_LO    0x10000000ull                      /* addresses for PCI devices */
#define PORT_PCI_HI    0x3EFF0000ull
#define PORT_PCI_IRQ   35u                                /* the first of the four shared lines */

int mmu_note(uint64_t va, int write);                     /* 1: a program's page got its mark, mmu.c */
