/* kernel/arch/aarch64/mmu.c: the first page tables and the marks for used and written pages
 * (DDR-1260 P3, 5.1 and 5.2). Everything after the start is done by the shared kernel/mm/vmm.c. */
#include "arch_ops.h"
#include "arch_pte.h"
#include "arch_mem.h"
#include "arch_port.h"
#include "port.h"
#include "trap.h"
#include "vmm.h"

#define BLOCK (1ull << 21)
#define LEAF  0x80ull                                     /* a 2 MiB leaf in the shared format */

static uint64_t g_root[512]  __attribute__((aligned(4096)));
static uint64_t g_low[512]   __attribute__((aligned(4096)));  /* 512 GiB, one to one */
static uint64_t g_dev[512]   __attribute__((aligned(4096)));  /* its first GiB: devices */
static uint64_t g_ram[512]   __attribute__((aligned(4096)));  /* its second: memory */
#define KERN 4u
static uint64_t g_kern[KERN * 512] __attribute__((aligned(4096)));  /* the 8 MiB the kernel is in */

extern char __text_start[], __text_end[], __rodata_end[], __kernel_end[];

void mmu_start(uint64_t ram_end) {
    uint64_t text = (uint64_t)(uintptr_t)__text_start, text_end = (uint64_t)(uintptr_t)__text_end;
    uint64_t ro_end = (uint64_t)(uintptr_t)__rodata_end;
    if ((uint64_t)(uintptr_t)__kernel_end > ARM_RAM + (1 + KERN) * BLOCK)
        port_stop("the kernel is larger than its 8 MiB");

    PTE_PUT(&g_root[0], (uint64_t)(uintptr_t)g_low | VMM_PRESENT | VMM_RW);
    PTE_PUT(&g_low[0], (uint64_t)(uintptr_t)g_dev | VMM_PRESENT | VMM_RW);
    PTE_PUT(&g_low[1], (uint64_t)(uintptr_t)g_ram | VMM_PRESENT | VMM_RW);
    for (uint64_t pa = 0x08000000ull; pa < 0x10000000ull; pa += BLOCK)
        PTE_PUT(&g_dev[pa / BLOCK], pa | VMM_PRESENT | VMM_RW | VMM_PCD | VMM_NX | LEAF);
    for (uint64_t pa = ARM_RAM; pa + BLOCK <= ram_end; pa += BLOCK)
        PTE_PUT(&g_ram[(pa - ARM_RAM) / BLOCK], pa | VMM_PRESENT | VMM_RW | VMM_NX | LEAF);
    for (unsigned i = 0; i < KERN; i++)
        PTE_PUT(&g_ram[1 + i], (uint64_t)(uintptr_t)&g_kern[i * 512] | VMM_PRESENT | VMM_RW);
    for (unsigned i = 0; i < KERN * 512; i++) {
        uint64_t pa = ARM_RAM + BLOCK + i * 4096ull, how = VMM_RW | VMM_NX;
        if (pa >= text && pa < text_end)
            how = 0;                                      /* code: read and execute */
        else if (pa >= text_end && pa < ro_end)
            how = VMM_NX;                                 /* constants: read */
        PTE_PUT(&g_kern[i], pa | VMM_PRESENT | how);
    }

    /* Which attributes: 0 memory, 1 memory, write-through, 2 and 3 devices. */
    uint64_t mair = 0xFFull | 0xBBull << 8 | 0x04ull << 16;
    uint64_t size;                                        /* of a physical address */
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(size));
    size &= 0xF;
    if (size > 5)
        size = 5;                                         /* 48 bits, all this kernel's entries hold */
    /* 48-bit addresses and 4 KiB pages for both halves, tables in cached shared memory. */
    uint64_t tcr = 16ull | 1ull << 8 | 1ull << 10 | 3ull << 12
                 | 16ull << 16 | 1ull << 24 | 1ull << 26 | 3ull << 28 | 2ull << 30 | size << 32;
    uint64_t root = (uint64_t)(uintptr_t)g_root, sctlr;
    __asm__ volatile("dsb ish; msr mair_el1, %0; msr tcr_el1, %1; msr ttbr0_el1, %2; msr ttbr1_el1, %2; isb;"
                     "tlbi vmalle1; ic iallu; dsb nsh; isb" :: "r"(mair), "r"(tcr), "r"(root) : "memory");
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= 1ull | 1ull << 2 | 1ull << 12;               /* the MMU, the caches */
    __asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(sctlr) : "memory");
}

/* A program's page was used, or written, for the first time since the shared code cleared the mark. */
int mmu_note(uint64_t va, int write) {
    uint64_t as;
    arch_space_get(as);
    uint64_t *t = (uint64_t *)(uintptr_t)(as & ARM_ADDR), *p = 0, v = 0;
    for (int shift = 39; shift >= 12; shift -= 9) {
        p = &t[(va >> shift) & 511];
        v = PTE_LOAD(p, __ATOMIC_ACQUIRE);
        if (!(v & VMM_PRESENT))
            return 0;
        if (shift == 12 || (v & LEAF))
            break;
        t = (uint64_t *)(uintptr_t)(v & ARM_ADDR);
    }
    if (!(v & VMM_USER))
        return 0;
    /* A write to a page that may not be written, and that was not used yet, gets its first mark
     * here. Then the processor reports what is really wrong. */
    int may = write && (v & VMM_RW);
    if (!may && (v & 0x20))
        return 0;
    (void)PTE_FETCH_OR(p, may ? 0x60ull : 0x20ull, __ATOMIC_SEQ_CST);
    arch_tlb_page(va);
    return 1;
}

void arm_code_page(uint64_t pa) {
    uint64_t line = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(line));
    line = 4ull << (line >> 16 & 0xF);                    /* the smallest data cache line */
    for (uint64_t a = pa; a < pa + 4096; a += line)
        __asm__ volatile("dc cvau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish; ic ialluis; dsb ish; isb" ::: "memory");
}
