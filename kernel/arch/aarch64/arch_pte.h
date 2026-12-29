/* kernel/arch/aarch64/arch_pte.h: access to a page-table entry (DDR-1260 P3, 5.1).
 *
 * The shared code keeps entries in the x86-64 format; the ARMv8.0 hardware reads its own. These
 * functions translate, so that the shared code never sees the difference.
 *
 *   x86-64 format                       here
 *   present 0                           valid 0 (and bit 1: a table or a page, not a block)
 *   write 1                             11 (nG, without address space numbers it is ours)
 *   user 2                              6 (AP[1])
 *   write-through 3, no cache 4         2, 3 (which attributes, see MAIR in mmu.c)
 *   used 5                              10 (AF)
 *   written 6                           55
 *   2 MiB leaf 7                        bit 1 clear
 *   9, 10, 11, 52, 53, 54, 55, 56       56, 57, 58, 59, 60, 61, 62, 63
 *   no execute 63                       54 (UXN) for a program's page, 53 (PXN) for the kernel's
 *
 * Bits 55 to 63 of a leaf are ignored by the processor. In an entry that points to a table, 59 to
 * 63 restrict what is below; the shared code never sets their counterparts there.
 *
 * ARMv8.0 does not note by itself that a page was used or written. A program's page starts as "not
 * there" for the first use and as read-only for the first write; mmu_note() sets the marks. The
 * kernel's own pages are always marked used and are writable at once. */
#pragma once
#include <stdint.h>

#define ARM_VALID   1ull
#define ARM_TABLE   2ull
#define ARM_USER    (1ull << 6)
#define ARM_RO      (1ull << 7)
#define ARM_SHARE   (3ull << 8)
#define ARM_USED    (1ull << 10)
#define ARM_WRITE   (1ull << 11)
#define ARM_PXN     (1ull << 53)
#define ARM_UXN     (1ull << 54)
#define ARM_WRITTEN (1ull << 55)
#define ARM_ADDR    0x0000FFFFFFFFF000ull

static inline uint64_t arm_pte(uint64_t v) {
    if (!v)
        return 0;
    uint64_t e = (v & ARM_ADDR) | ARM_SHARE;
    int user = (v & 4) != 0, write = (v & 2) != 0, written = (v & 0x40) != 0;
    e |= v & 1;
    if (!(v & 0x80)) e |= ARM_TABLE;
    if (write)       e |= ARM_WRITE;
    if (user)        e |= ARM_USER;
    e |= (v >> 3 & 3) << 2;
    if (!user || (v & 0x20))         e |= ARM_USED;
    if (written)                     e |= ARM_WRITTEN;
    if (!write || (user && !written)) e |= ARM_RO;
    if (user || (v >> 63))           e |= ARM_PXN;
    if (!user || (v >> 63))          e |= ARM_UXN;
    e |= (v >> 9 & 7) << 56;
    e |= (v >> 52 & 0x1F) << 59;
    return e;
}

static inline uint64_t arm_pte_back(uint64_t e) {
    if (!e)
        return 0;
    uint64_t v = (e & ARM_ADDR) | (e & 1);
    int user = (e & ARM_USER) != 0;
    if (!(e & ARM_TABLE))                 v |= 0x80;
    if (e & ARM_WRITE)                    v |= 2;
    if (user)                             v |= 4;
    v |= (e >> 2 & 3) << 3;
    if (user && (e & ARM_USED))           v |= 0x20;
    if (e & ARM_WRITTEN)                  v |= 0x40;
    if (e & (user ? ARM_UXN : ARM_PXN))   v |= 1ull << 63;
    v |= (e >> 56 & 7) << 9;
    v |= (e >> 59 & 0x1F) << 52;
    return v;
}

/* Another page, or a table in place of a block, needs a moment without any entry: otherwise the
 * processor may hold both translations (ARM DDI 0487, "break-before-make"). */
static inline int arm_must_break(uint64_t was, uint64_t now) {
    return (was & 1) && (now & 1) && ((was ^ now) & (ARM_ADDR | ARM_TABLE | 0x0Cull));
}

/* New code reaches the instruction side only when the data side was written back. QEMU keeps both
 * alike, so no gate sees whether this is here. */
void arm_code_page(uint64_t pa);

static inline void arm_pte_put(uint64_t *p, uint64_t v) {
    uint64_t e = arm_pte(v);
    if ((v & 5) == 5 && !(v >> 63) && !(v & 0x80) && (e & ARM_UXN) == 0 && (v & 0x20) == 0)
        arm_code_page(v & ARM_ADDR);                      /* a program's code page, before its first use */
    if (arm_must_break(__atomic_load_n(p, __ATOMIC_RELAXED), e)) {
        __atomic_store_n(p, 0, __ATOMIC_RELEASE);
        __asm__ volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory");
    }
    __atomic_store_n(p, e, __ATOMIC_RELEASE);
    __asm__ volatile("dsb ishst; isb" ::: "memory");
}

/* One entry, changed as a whole: *p = (old & keep) | set, in the shared format. Gives the old one. */
static inline uint64_t arm_pte_change(uint64_t *p, uint64_t keep, uint64_t set) {
    uint64_t was = __atomic_load_n(p, __ATOMIC_ACQUIRE), v;
    do {
        v = arm_pte_back(was);
    } while (!__atomic_compare_exchange_n(p, &was, arm_pte((v & keep) | set), 0, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE));
    __asm__ volatile("dsb ishst; isb" ::: "memory");
    return v;
}

#define PTE_GET(p)               arm_pte_back(__atomic_load_n(p, __ATOMIC_RELAXED))
#define PTE_PUT(p, v)            arm_pte_put(p, v)
#define PTE_OR(p, v)             ((void)arm_pte_change(p, ~0ull, v))
#define PTE_AND(p, v)            ((void)arm_pte_change(p, v, 0))
#define PTE_LOAD(p, mo)          arm_pte_back(__atomic_load_n(p, mo))
#define PTE_STORE(p, v, mo)      arm_pte_put(p, v)
#define PTE_FETCH_AND(p, v, mo)  arm_pte_change(p, v, 0)
#define PTE_FETCH_OR(p, v, mo)   arm_pte_change(p, ~0ull, v)

/* A table: one page (kheap.h). */
#define arch_table_alloc()       ptnode_alloc()
#define arch_table_free(p)       ptnode_free(p)
