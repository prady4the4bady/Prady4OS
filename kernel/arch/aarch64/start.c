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
#include "port.h"
#include "sched.h"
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

/* Called from boot.S with a valid stack and a zeroed BSS. */
void arch_main(void);
void arch_main(void) {
    uart_puts("PRADYOS BOOT OK\n");
    uart_puts("NEXUS: entered arch_main (aarch64, EL");
    uart_putc((char)('0' + current_el()));
    uart_puts(", MMU off)\n");

    uint64_t end = tree_read((const void *)(uintptr_t)ARM_RAM, ARM_RAM);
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
    sched_idle_first();
}
