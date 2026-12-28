/* kernel/arch/aarch64/start.c — aarch64 boot-to-console (ADR-034).
 *
 * Reaches C, prints the sentinel the gate greps for, asks the device tree for the memory, turns
 * the MMU on and starts the shared allocators (DDR-1260 P3).
 *
 * PL011 on QEMU `virt` (ADR-034 records these as platform facts, so a later
 * reader can check them rather than trust them):
 *   base 0x0900_0000 · DR at 0x00 · FR at 0x18 · FR bit 5 = TXFF (TX FIFO full)
 *
 * Until mmu_start() there is no MMU and no cache.
 */

#include <stdint.h>
#include "arch_ops.h"
#include "arch_mem.h"
#include "arch_arm.h"
#include "boot_info.h"
#include "console.h"
#include "kheap.h"
#include "percpu.h"
#include "pmm.h"
#include "string.h"
#include "vmm.h"

#define PL011_BASE   0x09000000UL
#define PL011_DR     0x00
#define PL011_FR     0x18
#define PL011_FR_TXFF (1u << 5)

static inline volatile uint32_t *pl011(unsigned long offset) {
    return (volatile uint32_t *)(PL011_BASE + offset);
}

static void uart_putc(char c) {
    /* Busy-wait on the FIFO rather than dropping: a dropped byte here corrupts
     * the sentinel and the gate reports "kernel did not boot", which is a very
     * different investigation from "the console is slow". */
    while (*pl011(PL011_FR) & PL011_FR_TXFF) {
        /* spin */
    }
    *pl011(PL011_DR) = (uint32_t)(unsigned char)c;
}

static void uart_puts(const char *s) {
    for (; *s; s++) {
        if (*s == '\n')
            uart_putc('\r');       /* the gate reads a raw serial capture */
        uart_putc(*s);
    }
}

/* CurrentEL[3:2] holds the exception level. ADR-034 uncertainty (1) asks which
 * level QEMU's `-kernel` path actually enters at; printing the assumption would
 * have answered nothing, so this reads the register and prints what it finds. */
static unsigned current_el(void) {
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    return (unsigned)((el >> 2) & 3u);
}

/* The machine describes itself in a device tree, which QEMU puts at the start of memory for a
 * kernel in ELF format. Wanted here: how much memory there is. 0: no usable answer. */
static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t ram_end_from_tree(void) {
    const uint8_t *t = (const uint8_t *)(uintptr_t)ARM_RAM;
    if (be32(t) != 0xD00DFEEDu)
        return 0;
    uint32_t size = be32(t + 4), at = be32(t + 8), names = be32(t + 12);
    int memory = 0;
    if (size > 0x200000 || names >= size)                 /* the kernel begins 2 MiB on */
        return 0;
    while (at + 12 <= size) {
        uint32_t tag = be32(t + at);
        at += 4;
        if (tag == 1) {                                   /* a node: its name follows */
            const char *n = (const char *)t + at;
            memory = strncmp(n, "memory", 6) == 0;
            at += ((uint32_t)strlen(n) + 4) & ~3u;
        } else if (tag == 3) {                            /* a property: length, name, value */
            uint32_t len = be32(t + at), name = names + be32(t + at + 4);
            const uint8_t *v = t + at + 8;
            if (memory && name < size && strcmp((const char *)t + name, "reg") == 0 && len >= 16) {
                uint64_t base = (uint64_t)be32(v) << 32 | be32(v + 4);
                uint64_t n = (uint64_t)be32(v + 8) << 32 | be32(v + 12);
                return base == ARM_RAM ? base + n : 0;
            }
            at += 8 + ((len + 3) & ~3u);
        } else if (tag == 9) {
            break;
        }
    }
    return 0;
}

/* Called from boot.S with a valid stack and a zeroed BSS. */
void arch_main(void);
void arch_main(void) {
    uart_puts("PRADYOS BOOT OK\n");
    uart_puts("NEXUS: entered arch_main (aarch64, EL");
    uart_putc((char)('0' + current_el()));
    uart_puts(", MMU off)\n");

    uint64_t end = ram_end_from_tree();
    percpu_init_early();                                  /* before the first lock and the first trap */
    trap_init();
    if (!end)
        arm_stop("the device tree does not say how much memory there is");
    if (end > PMM_MAX_PHYS)
        end = PMM_MAX_PHYS;
    mmu_start(end);
    static struct boot_info bi;                           /* the memory map in the shared format */
    bi.magic = BOOT_INFO_MAGIC;
    bi.e820_count = 1;
    bi.e820[0].base = ARM_RAM;
    bi.e820[0].len = end - ARM_RAM;
    bi.e820[0].type = 1;
    pmm_init(&bi);
    kheap_init();
    vmm_init();
    timer_start();
    uart_puts("NEXUS KERNEL OK\n");
    int bad = arm_selftest(end);
    kline k;
    kline_init(&k);
    kline_s(&k, "[arm] done bad=");
    kline_d(&k, (uint64_t)bad);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
    program_start();
    for (;;)                                              /* the idle thread from here on */
        arch_sleep();
}
