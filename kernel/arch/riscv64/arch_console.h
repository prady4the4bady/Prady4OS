/* kernel/arch/riscv64/arch_console.h: the NS16550A of QEMU's `virt` machine for console.c (DDR-1260 P3).
 * Compiled by ci-portable-check; first used by a kernel in P6. */
#pragma once
#include <stdint.h>

#define NS16550(off)     (*(volatile uint8_t *)(0x10000000ul + (off)))
#define NS16550_IRQ      10                                /* of the interrupt controller (PLIC) */

#define CON_TX_BUSY()    ((NS16550(5) & 0x20) == 0)
#define CON_TX(c)        (NS16550(0) = (uint8_t)(c))
#define CON_RX_READY()   (NS16550(5) & 0x01)
#define CON_RX()         NS16550(0)
#define CON_RX_ARM(handler) \
    NS16550(2) = 0x07;                 /* FCR: queues on and empty */ \
    NS16550(1) = 0x01;                 /* IER: data has arrived */ \
    irq_register(NS16550_IRQ, handler); \
    pic_unmask(NS16550_IRQ)
