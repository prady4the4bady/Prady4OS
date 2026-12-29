/* kernel/arch/riscv64/mmu.c: page tables (DDR-1260 P6, 8.2).
 *
 * A table is a pair of pages: the one the processor reads and, right behind it, the entries in the
 * x86-64 format that the shared code keeps. This is for one processor: a change is whole because
 * interrupts are off. */
#include "arch_ops.h"
#include "arch_pte.h"
#include "arch_mem.h"
#include "arch_port.h"
#include "pmm.h"
#include "port.h"
#include "string.h"
#include "trap.h"
#include "vmm.h"

#define BLOCK (1ull << 21)
#define LEAF  0x80ull                                     /* a 2 MiB leaf in the shared format */
#define KERN  4u
#define VMM_ADDR 0x000FFFFFFFFFF000ull

/* The processor's bits. */
#define RV_V  1ull
#define RV_R  2ull
#define RV_W  4ull
#define RV_X  8ull
#define RV_U  16ull
#define RV_A  64ull
#define RV_D  128ull

typedef uint64_t table[1024] __attribute__((aligned(8192)));
static struct {
    table root, low, io, page0, ram, kern[KERN];
} g_boot;

/* Which pages of the memory are tables: one bit each. */
static uint8_t g_is_table[(PMM_MAX_PHYS - RV_RAM) / 4096 / 8];

static int is_table(uint64_t pa) {
    uint64_t boot = (uint64_t)(uintptr_t)&g_boot, n = (pa - RV_RAM) >> 12;
    if (pa >= boot && pa < boot + sizeof g_boot)
        return 1;
    return pa >= RV_RAM && pa < PMM_MAX_PHYS && (g_is_table[n / 8] >> (n % 8) & 1);
}

void *arch_table_alloc(void) {
    uint64_t pa = pmm_alloc_pages(1), n = (pa - RV_RAM) >> 12, f;
    if (!pa)
        return 0;
    memset((void *)(uintptr_t)pa, 0, 2 * 4096);
    arch_irq_save(f);
    g_is_table[n / 8] |= (uint8_t)(1u << (n % 8));
    arch_irq_restore(f);
    return (void *)(uintptr_t)pa;
}

void arch_table_free(void *p) {
    uint64_t pa = (uint64_t)(uintptr_t)p, n = (pa - RV_RAM) >> 12, f;
    if (!p)
        return;
    arch_irq_save(f);
    g_is_table[n / 8] &= (uint8_t)~(1u << (n % 8));
    arch_irq_restore(f);
    (void)pmm_free_pages(pa, 1);
}

/* The entry for the processor. The kernel's own pages are always marked, so it never faults there. */
static uint64_t hard(uint64_t v) {
    uint64_t e = (v & VMM_ADDR) >> 2;
    if (!(v & VMM_PRESENT))
        return 0;
    if (!(v & (LEAF | VMM_NX)) && is_table(v & VMM_ADDR))
        return e | RV_V;
    e |= RV_V | RV_R;
    if (v & VMM_RW)      e |= RV_W;
    if (!(v & VMM_NX))   e |= RV_X;
    if (v & VMM_USER)    e |= RV_U | (v & 0x20 ? RV_A : 0) | (v & 0x40 ? RV_D : 0);
    else                 e |= RV_A | RV_D;
    return e;
}

/* "Used" and "written" may have been set by the processor since. */
static uint64_t both(const uint64_t *p) {
    uint64_t v = __atomic_load_n(p + 512, __ATOMIC_RELAXED), e = __atomic_load_n(p, __ATOMIC_ACQUIRE);
    if ((v & (VMM_PRESENT | VMM_USER)) == (VMM_PRESENT | VMM_USER))
        v |= (e & RV_A ? 0x20 : 0) | (e & RV_D ? 0x40 : 0);
    return v;
}

static void put(uint64_t *p, uint64_t v) {
    __atomic_store_n(p + 512, v, __ATOMIC_RELAXED);
    __atomic_store_n(p, hard(v), __ATOMIC_RELEASE);
}

uint64_t rv_pte_get(const uint64_t *p) {
    uint64_t f, v;
    arch_irq_save(f);
    v = both(p);
    arch_irq_restore(f);
    return v;
}
void rv_pte_put(uint64_t *p, uint64_t v) {
    uint64_t f;
    if ((v & (VMM_PRESENT | VMM_USER | VMM_NX)) == (VMM_PRESENT | VMM_USER))
        __asm__ volatile("fence rw, rw; fence.i" ::: "memory");   /* a program's new code */
    arch_irq_save(f);
    put(p, v);
    arch_irq_restore(f);
}
uint64_t rv_pte_change(uint64_t *p, uint64_t keep, uint64_t set) {
    uint64_t f, v;
    arch_irq_save(f);
    v = both(p);
    put(p, (v & keep) | set);
    arch_irq_restore(f);
    return v;
}

static uint64_t at(const void *p) { return (uint64_t)(uintptr_t)p; }

extern char __text_start[], __text_end[], __rodata_end[], __kernel_end[];

void mmu_start(uint64_t ram_end) {
    if (at(__kernel_end) > RV_RAM + (1 + KERN) * BLOCK)
        port_stop("the kernel is larger than its 8 MiB");
    const uint64_t rw = VMM_PRESENT | VMM_RW, dev = rw | VMM_PCD | VMM_NX;

    put(&g_boot.root[0], at(g_boot.low) | rw);
    put(&g_boot.low[0], at(g_boot.io) | rw);              /* the first GiB: devices */
    put(&g_boot.low[2], at(g_boot.ram) | rw);             /* the third: memory */
    put(&g_boot.io[0], at(g_boot.page0) | rw);
    put(&g_boot.page0[0x101], 0x101000ull | dev);         /* the clock; address 0 stays empty */
    put(&g_boot.io[0x0C000000ull / BLOCK], 0x0C000000ull | dev | LEAF);       /* PLIC */
    put(&g_boot.io[0x0C200000ull / BLOCK], 0x0C200000ull | dev | LEAF);
    put(&g_boot.io[0x10000000ull / BLOCK], 0x10000000ull | dev | LEAF);       /* the serial line */
    /* The first 2 MiB belong to the firmware and stay out. */
    for (uint64_t pa = RV_RAM + BLOCK; pa + BLOCK <= ram_end; pa += BLOCK)
        put(&g_boot.ram[(pa - RV_RAM) / BLOCK], pa | rw | VMM_NX | LEAF);
    for (unsigned i = 0; i < KERN; i++)
        put(&g_boot.ram[1 + i], at(g_boot.kern[i]) | rw);
    for (unsigned i = 0; i < KERN * 512; i++) {
        uint64_t pa = RV_RAM + BLOCK + i * 4096ull, how = VMM_RW | VMM_NX;
        if (pa >= at(__text_start) && pa < at(__text_end))
            how = 0;                                      /* code: read and execute */
        else if (pa >= at(__text_end) && pa < at(__rodata_end))
            how = VMM_NX;                                 /* constants: read */
        put(&g_boot.kern[i / 512][i % 512], pa | VMM_PRESENT | how);
    }
    arch_space_set(at(g_boot.root));
    uint64_t back;
    __asm__ volatile("csrr %0, satp" : "=r"(back));
    if (back >> 60 != 9)
        port_stop("this processor has no 48-bit addresses");
}

/* What a page fault was: the processor does not say. A missing mark is set here. */
int mmu_look(uint64_t va, int how, int program, int open) {
    uint64_t as, v = 0, *p = 0;
    if ((uint64_t)((int64_t)(va << 16) >> 16) != va)
        return PF_ABSENT;
    arch_space_get(as);
    uint64_t *t = (uint64_t *)(uintptr_t)as;
    for (int shift = 39; shift >= 12; shift -= 9) {
        p = &t[(va >> shift) & 511];
        v = rv_pte_get(p);
        if (!(v & VMM_PRESENT))
            return PF_ABSENT;
        if (shift == 12 || (v & LEAF))
            break;
        t = (uint64_t *)(uintptr_t)(v & VMM_ADDR);
    }
    int user = (v & VMM_USER) != 0;
    if (program != user && (program || how == LOOK_RUN || !open))
        return PF_RIGHT;
    if ((how == LOOK_WRITE && !(v & VMM_RW)) || (how == LOOK_RUN && (v & VMM_NX)))
        return PF_RIGHT;
    uint64_t want = how == LOOK_WRITE ? 0x60 : 0x20;
    if (user && (v & want) != want)
        (void)rv_pte_change(p, ~0ull, want);
    arch_tlb_page(va);                                    /* also when only an old translation was in the way */
    return PF_AGAIN;
}
