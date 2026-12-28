/* kernel/arch/aarch64/arch_console.h: the PL011 of QEMU's `virt` machine for console.c (DDR-1260 P3). */
#pragma once
#include <stdint.h>

#define PL011(off)       (*(volatile uint32_t *)(0x09000000ul + (off)))
#define PL011_IRQ        33                                /* shared interrupt 1 */

#define CON_TX_BUSY()    (PL011(0x18) & (1u << 5))         /* FR: transmit queue full */
#define CON_TX(c)        (PL011(0x00) = (uint8_t)(c))
#define CON_RX_READY()   (!(PL011(0x18) & (1u << 4)))      /* FR: receive queue empty */
#define CON_RX()         ((uint8_t)PL011(0x00))
#define CON_RX_ARM(handler) \
    PL011(0x2C) = 0x70;                /* 8 bits, queues on */ \
    PL011(0x30) = 0x301;               /* on, both directions */ \
    PL011(0x38) = 0x50;                /* interrupt on data, and on data left waiting */ \
    irq_register(PL011_IRQ, handler); \
    pic_unmask(PL011_IRQ)
