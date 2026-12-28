/* kernel/arch/aarch64/arch_port.h: where QEMU's `virt` machine has what kernel/arch/port asks for
 * (DDR-1260 P5). */
#pragma once
#include "arch_arm.h"

#define PORT_ECAM      0x4010000000ull                    /* PCI configuration space */
#define PORT_PCI_LO    0x10000000ull                      /* addresses for PCI devices */
#define PORT_PCI_HI    0x3EFF0000ull
#define PORT_PCI_IRQ   35u                                /* the first of the four shared lines */

#define port_stop(why) arm_stop(why)
#define port_rate()    timer_rate()
uint64_t port_irqs(unsigned n);                           /* how often interrupt n came, trap.c */
__attribute__((noreturn)) void port_off(int restart);     /* the firmware ends or restarts it all */
