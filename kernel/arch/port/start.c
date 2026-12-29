/* kernel/arch/port/start.c: from the first C function to the scheduler (ADR-034, DDR-1260 P3, P6).
 *
 * Until mmu_start() there is no MMU and no cache. The first lines go out byte by byte, waiting for
 * room: a lost byte would look like a kernel that did not boot. */
#include "arch_ops.h"
#include "arch_console.h"
#include "arch_mem.h"
#include "arch_port.h"
#include "boot_info.h"
#include "console.h"
#include "kheap.h"
#include "percpu.h"
#include "pmm.h"
#include "port.h"
#include "sched.h"
#include "string.h"
#include "trap.h"
#include "vmm.h"

static void uart_putc(char c) {
    while (CON_TX_BUSY())
        ;
    CON_TX(c);
}
static void uart_puts(const char *s) {
    for (; *s; s++) {
        if (*s == '\n')
            uart_putc('\r');                              /* the gate reads what the line carried */
        uart_putc(*s);
    }
}

/* Called from boot.S with a valid stack and a zeroed BSS. `tree` describes the machine. */
void arch_main(const void *tree);
void arch_main(const void *tree) {
    uart_puts("PRADYOS BOOT OK\n");
    uart_puts("NEXUS: entered arch_main (" PORT_NAME ", MMU off)\n");

    uint64_t end = tree_read(tree, PORT_RAM);
    percpu_init_early();                                  /* before the first lock and the first trap */
    trap_init();
    if (!end)
        port_stop("the device tree does not say how much memory there is");
    if (end > PMM_MAX_PHYS)
        end = PMM_MAX_PHYS;
    mmu_start(end);
    static struct boot_info bi;                           /* the memory map in the shared format */
    bi.magic = BOOT_INFO_MAGIC;
    bi.e820_count = 1;
    bi.e820[0].base = PORT_RAM;
    bi.e820[0].len = end - PORT_RAM;
    bi.e820[0].type = 1;
    pmm_init(&bi);
    kheap_init();
    vmm_init();
    timer_start();
    uart_puts("NEXUS KERNEL OK\n");
    int bad = port_selftest(end);
    kline k;
    kline_init(&k);
    kline_s(&k, "[" PORT_TAG "] done bad=");
    kline_d(&k, (uint64_t)bad);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
    program_start();
    sched_idle_first();
}
