/* kernel/mm/vmm_cow.c — copy-on-write fork + #PF handler (IMP-D).
 *
 * Replaces the copy-all-pages baseline (vmm_fork.c). fork shares every present
 * user page with the child and reference-counts the frame; writable pages are
 * downgraded to read-only and tagged PTE_SW_COW in BOTH address spaces so the
 * first write traps to vmm_cow_fault. The vDSO frame (PTE_SW_SHARED) is shared
 * verbatim, never refcounted or copied (vdso teardown skips it).
 *
 * The 4-level walk constants/helpers mirror vmm.c's private ones — kept local to
 * avoid widening vmm.c's API for this consumer (as in vmm_fork.c before it).
 */
#include "arch_pte.h"
#include "vmm_cow.h"
#include "vmm.h"
#include "pmm.h"          /* PAGE_SIZE, pmm_alloc_page/free_page/incref/refcount_get */
#include "kheap.h"        /* ptnode_alloc */
#include "string.h"       /* memcpy */
#include "tlb.h"          /* DDR-1177: cross-CPU shootdown */
#include "mm.h"           /* DDR-1190 A2.2: the faulting thread's mm */
#include "swap.h"         /* swap_frame_alloc */
#include "vdso_page.h"   /* DDR-1267: ktime_mono_ns */
#include "sched.h"       /* DDR-1267: sched_breathe */

#define PG_PS    0x80ull
#define PG_ADDR  0x000FFFFFFFFFF000ull

static inline uint64_t *table_at(uint64_t phys) {
    return (uint64_t *)(uintptr_t)(phys & PG_ADDR);
}
static inline unsigned pte_idx(uint64_t va, unsigned level) {  /* 4=PML4 .. 1=PT */
    return (unsigned)((va >> (12 + 9 * (level - 1))) & 0x1FF);
}
static inline void invlpg(uint64_t va) {
    arch_tlb_page(va);
}

/* Pointer to the present 4 KiB leaf PTE for `va` in `cr3`, or NULL. */
static uint64_t *leaf_pte(uint64_t cr3, uint64_t va) {
    uint64_t *t = table_at(cr3);
    uint64_t e = PTE_GET(&t[pte_idx(va, 4)]);
    if (!(e & VMM_PRESENT) || (e & PG_PS)) return 0;
    t = table_at(e);
    e = PTE_GET(&t[pte_idx(va, 3)]);
    if (!(e & VMM_PRESENT) || (e & PG_PS)) return 0;
    t = table_at(e);
    e = PTE_GET(&t[pte_idx(va, 2)]);
    if (!(e & VMM_PRESENT) || (e & PG_PS)) return 0;
    t = table_at(e);
    return &t[pte_idx(va, 1)];
}

uint64_t vmm_fork_address_space_cow(uint64_t parent_cr3) {
    uint64_t child = vmm_new_address_space();
    if (!child)
        return 0;

    uint64_t *ppml4 = table_at(parent_cr3);
    uint64_t *kpml4 = table_at(vmm_kernel_cr3());
    uint64_t since = ktime_mono_ns();

    for (unsigned i4 = 0; i4 < 512; i4++) {
        uint64_t e4 = PTE_GET(&ppml4[i4]);
        if (!(e4 & VMM_PRESENT) || (e4 & PG_PS) || e4 == PTE_GET(&kpml4[i4]))
            continue;                          /* absent or shared kernel entry */
        uint64_t *pdpt = table_at(e4);
        for (unsigned i3 = 0; i3 < 512; i3++) {
            uint64_t e3 = PTE_GET(&pdpt[i3]);
            if (!(e3 & VMM_PRESENT) || (e3 & PG_PS)) continue;
            uint64_t *pd = table_at(e3);
            for (unsigned i2 = 0; i2 < 512; i2++) {
                uint64_t e2 = PTE_GET(&pd[i2]);
                if (!(e2 & VMM_PRESENT)) continue;
                if (e2 & PG_PS) {
                    /* DDR-1190 A6.3: a 2 MiB user leaf is copied now, into a
                     * block of the child's own; never shared, never COW (M24c). */
                    if (!(e2 & VMM_USER))
                        continue;
                    uint64_t hva = ((uint64_t)i4 << 39) | ((uint64_t)i3 << 30) |
                                   ((uint64_t)i2 << 21);
                    uint64_t nb = pmm_alloc_pages(9);
                    if (!nb || vmm_map_huge_in(child, hva, nb,
                                               (e2 & 0xFFFull) | (e2 & VMM_NX)) != 0) {
                        if (nb)
                            pmm_free_pages(nb, 9);
                        vmm_destroy_address_space(child);
                        return 0;
                    }
                    memcpy((void *)(uintptr_t)nb,
                           (const void *)(uintptr_t)(e2 & PG_ADDR & ~VMM_HUGE_MASK),
                           (size_t)VMM_HUGE_SIZE);
                    continue;
                }
                (void)sched_breathe(&since);       /* DDR-1267 */
                uint64_t *pt = table_at(e2);
                for (unsigned i1 = 0; i1 < 512; i1++) {
                    uint64_t e1 = PTE_GET(&pt[i1]);
                    if (!(e1 & VMM_PRESENT) || !(e1 & VMM_USER))
                        continue;

                    uint64_t va = ((uint64_t)i4 << 39) | ((uint64_t)i3 << 30) |
                                  ((uint64_t)i2 << 21) | ((uint64_t)i1 << 12);
                    uint64_t frame = e1 & PG_ADDR;

                    if (e1 & PTE_SW_SHARED) {
                        /* vDSO etc.: share verbatim, no refcount, no COW. */
                        if (vmm_map_in(child, va, frame,
                                       (e1 & 0xFFFull) | (e1 & VMM_NX)) != 0) {
                            vmm_destroy_address_space(child);
                            return 0;
                        }
                        continue;
                    }

                    uint64_t childflags;
                    if (e1 & PTE_SW_SHMEM) {
                        /* DDR-1178: MAP_SHARED anon. Same frame, same
                         * permissions in both, no COW; one more reference. */
                        childflags = (e1 & 0xFFFull) | PTE_SW_SHMEM | (e1 & VMM_NX);
                    } else if (e1 & VMM_RW) {
                        /* Writable -> read-only + COW in both parent and child. */
                        PTE_PUT(&pt[i1], (e1 & ~VMM_RW) | PTE_SW_COW);   /* rewrite parent PTE */
                        invlpg(va);                              /* parent AS is active */
                        childflags = (e1 & 0xFFFull & ~VMM_RW) | PTE_SW_COW | (e1 & (VMM_NX | PTE_SW_EVERW));
                    } else {
                        /* Read-only (e.g. text): share as-is, no COW needed.
                         * DDR-1189 A4: a page written and then made read-only
                         * keeps its write history in the child. DDR-1228 D2:
                         * and a write that mprotect took away stays away. */
                        childflags = (e1 & 0xFFFull) |
                                     (e1 & (VMM_NX | PTE_SW_EVERW | PTE_SW_NOWRITE));
                    }

                    if (vmm_map_in(child, va, frame, childflags) != 0) {
                        vmm_destroy_address_space(child);
                        return 0;
                    }
                    pmm_incref(frame);            /* parent + child now share it */
                }
            }
        }
    }
    /* DDR-1177 §3.8: the RO downgrades above flushed only this CPU. Without
     * CLONE_VM no other CPU runs the parent AS, so the target set is empty
     * today; once C1.4 lands a sibling could keep writing a now-shared frame
     * through a cached RW entry. One full flush per fork, after the walk. */
    tlb_shoot(parent_cr3, 0, TLB_FULL);
    return child;
}

int vmm_cow_fault(uint64_t cr3, uint64_t fault_va) {
    uint64_t va = fault_va & ~0xFFFull;
    uint64_t *pte = leaf_pte(cr3, va);
    if (!pte)
        return -1;
    uint64_t e = PTE_GET(pte);
    const uint64_t rw = VMM_PRESENT | VMM_USER | VMM_RW;
    if ((e & rw) == rw) {
        invlpg(va);
        return 0;                                /* DDR-1228 D4: another thread was first */
    }
    if (!(e & VMM_PRESENT) || !(e & PTE_SW_COW) || (e & PTE_SW_NOWRITE))
        return -1;                               /* not COW (e.g. real W^X fault) */

    uint64_t frame = e & PG_ADDR;
    uint64_t newflags = VMM_PRESENT | VMM_RW | PTE_SW_EVERW   /* DDR-1189 A4: write granted */
                      | (e & (VMM_USER | VMM_NX))
                      | (e & PTE_SW_LOCKED);   /* DDR-1190 A5.2: the lock stays (M8d) */

    if (pmm_refcount_get(frame) > 1) {
        /* A2.2/A2.16: the faulting thread's mm, or NULL before the scheduler
         * runs (cow_selftest): reclaim then try-locks every mm instead. */
        struct tcb *ct = current_thread;
        void *copy = swap_frame_alloc(ct ? ct->mm : 0); /* zeroed; overwritten below */
        if (!copy)
            return -1;                           /* OOM -> treat as real fault (kill) */
        memcpy(copy, (const void *)(uintptr_t)frame, (size_t)PAGE_SIZE);
        /* DDR-1228 D3: the new frame goes in read-only. Every CPU running this
         * address space must have left the old frame before any thread writes
         * the new one, and before our reference to the old one is given up. */
        PTE_PUT(pte, ((uint64_t)(uintptr_t)copy & PG_ADDR) | (e & ~PG_ADDR));
        invlpg(va);
        tlb_shoot(cr3, va, 1);
        pmm_free_page(frame);                     /* drop this AS's reference */
        frame = (uint64_t)(uintptr_t)copy & PG_ADDR;
    }
    PTE_PUT(pte, frame | newflags);                      /* sole owner now: grant write */
    invlpg(va);
    return 0;
}

void vmm_cow_break_range(uint64_t cr3, uint64_t va, uint64_t len) {
    uint64_t end = va + len;
    if (len == 0 || end < va || va < VMM_USER_MIN || end > VMM_USER_MAX)
        return;
    for (va &= ~0xFFFull; va < end; ) {
        uint64_t span;                            /* 4 KiB, or 2 MiB (never COW) */
        uint64_t e = vmm_resolve_leaf(cr3, va, &span);
        if (!(e & VMM_PRESENT) || !(e & VMM_USER))
            return;
        if (!(e & VMM_RW) && (!(e & PTE_SW_COW) || vmm_cow_fault(cr3, va) != 0))
            return;
        va = (va & ~(span - 1)) + span;
    }
}

/* ADR-038 — demand-paged user stack.
 *
 * Called from the ring-3 #PF path for a NOT-PRESENT fault. Maps one zeroed page
 * if the address is inside [USER_STACK_BOT, USER_STACK_TOP); returns -1 for
 * anything else so the caller's existing kill path handles it unchanged.
 *
 * Replaces the eager 2048-frame-per-process loop the ELF loader used to run
 * (DDR-943: measured pmmfree=2096 of 28630 — one stack's headroom left).
 */
int vmm_stack_fault(uint64_t cr3, uint64_t fault_va, uint64_t stack_top) {
    uint64_t va = fault_va & ~0xFFFull;

    /* Range test FIRST, on this address space's stack (DDR-1189 A1 P1-3). The
     * guard page is the one just below stack_top - USER_STACK_SIZE, strictly
     * BELOW this range, so a guard touch can never be satisfied here and
     * always falls through to the kill path. A top outside the range the
     * layout draw can produce is refused outright. */
    if (stack_top > USER_STACK_TOP ||
        stack_top < USER_STACK_TOP - (USER_STACK_ASLR_PAGES - 1) * PAGE_SIZE)
        return -1;
    if (va < stack_top - USER_STACK_SIZE || va >= stack_top)
        return -1;

    uint64_t *pte = leaf_pte(cr3, va);
    if (pte && (PTE_GET(pte) & VMM_PRESENT))
        return 0;                    /* SMP: another thread won the race — resume */

    /* ptnode_alloc returns a ZEROED page. Zeroing is mandatory, not incidental:
     * an unzeroed growth page would leak a prior process's memory into a fresh
     * stack. */
    struct tcb *ct = current_thread;             /* A2.16: NULL-safe */
    struct mm *mm = ct ? ct->mm : 0;             /* its lock is held */
    if (mm_charge(mm, 1) < 0)                    /* DDR-1225 §13.4: as OOM; B19 */
        return -1;
    void *frame = swap_frame_alloc(mm);          /* A2.2 */
    if (!frame) {
        mm_uncharge(mm, 1);
        return -1;                   /* OOM -> real fault -> thread is killed, no panic (S2) */
    }

    if (vmm_map_in(cr3, va, (uint64_t)(uintptr_t)frame,
                   VMM_USER | VMM_RW | VMM_NX) != 0) {
        /* Lost the race after allocating, or the mapping genuinely failed. If
         * the page is present now, someone else mapped it — free our spare and
         * resume rather than double-mapping. */
        ptnode_free(frame);
        mm_uncharge(mm, 1);
        pte = leaf_pte(cr3, va);
        return (pte && (PTE_GET(pte) & VMM_PRESENT)) ? 0 : -1;
    }
    invlpg(va);
    return 0;
}
