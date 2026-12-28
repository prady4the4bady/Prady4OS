/* kernel/arch/x86_64/arch_console.h: COM1 for console.c (DDR-1260 P3). */
#pragma once
#include "io.h"

#define COM1 0x3F8

#define CON_TX_BUSY()    ((inb(COM1 + 5) & 0x20) == 0)
#define CON_TX(c)        outb(COM1, (uint8_t)(c))
#define CON_RX_READY()   (inb(COM1 + 5) & 0x01)            /* LSR bit 0 */
#define CON_RX()         inb(COM1)
#define CON_RX_ARM(handler) \
    outb(COM1 + 2, 0x07);              /* FCR: enable FIFO + clear RX/TX  */ \
    outb(COM1 + 1, 0x01);              /* IER: Received Data Available IRQ */ \
    irq_register(4, handler);          /* COM1 = IRQ4 */ \
    pic_unmask(4)
