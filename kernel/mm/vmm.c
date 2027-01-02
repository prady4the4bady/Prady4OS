/* kernel/vmm.c — kernel-owned 4-level paging (Phase 2b).
 *
 * Tables are reached via the low identity map (physical addr == virtual addr for
 * the low 1 GiB), so a table's physical address doubles as a usable pointer.
 * Intermediate tables are allocated as zeroed pages via ptnode_alloc and freed
 * via ptnode_free, keeping the heap's leak accounting consistent.
 */
#include "san.h"
#include "arch_pte.h"
#include "arch_ops.h"
#include "vmm.h"
#include "pmm.h"
#include "kheap.h"
#include "console.h"           /* kputs for the DDR-757 W^X audit sentinel */
#include "tlb.h"               /* DDR-1177: cross-CPU shootdown */
#include "string.h"            /* DDR-1202: memcpy for the copy before write is added */
#include "kreloc.h"            /* DDR-1179 A2: kaslr_slide for the W^X walk */
#include "swap.h"              /* DDR-1190 A1.6: swap entries in the walkers */
#include "vdso_page.h"   /* DDR-1267: ktime_mono_ns */
#include "sched.h"       /* DDR-1267: sched_breathe */

#define PTE_PRESENT  0x1ull
#define PTE_PS       0x80ull
#define PTE_ADDR     0x000FFFFFFFFFF000ull
#define MSR_EFER     0xC0000080u

static uint64_t g_kernel_pml4;          /* master kernel page-table root */
static int      g_nx_ok;                /* CPU supports NX (CPUID 8000_0001h:EDX[20]) */

static inline uint64_t read_cr3(void) {
    uint64_t v;
    arch_space_get(v);
    return v;
}

static inline void invlpg(uint64_t v) {
    arch_tlb_page(v);
}

#ifdef __x86_64__
void vmm_init(void) {
    g_kernel_pml4 = read_cr3() & PTE_ADDR;

    /* W^X relies on the NX bit, which is only architectural when CPUID advertises
     * it (AMD64 CPUID 8000_0001h, EDX[20]). Enabling EFER.NXE on a CPU without NX
     * would #GP, and setting PTE bit 63 while NXE is clear faults with a
     * reserved-bit error — so gate both on this probe. The long-mode entry
     * guarantees leaf 8000_0001h exists; QEMU's default qemu64 advertises NX. */
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(0x80000001u));
    (void)eax; (void)ebx; (void)ecx;           /* cpuid writes all four; only EDX read */
    g_nx_ok = (int)((edx >> 20) & 1u);

    if (g_nx_ok) {
        uint32_t lo, hi;
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_EFER));
        uint64_t efer = ((uint64_t)hi << 32) | lo;
        efer |= (1ull << 11);                  /* EFER.NXE */
        __asm__ volatile("wrmsr" : : "c"(MSR_EFER),
                         "a"((uint32_t)efer), "d"((uint32_t)(efer >> 32)));
    }
}
#else
void vmm_init(void) {             /* the start-up code has set the tables and W^X up */
    g_kernel_pml4 = read_cr3() & PTE_ADDR;
    g_nx_ok = 1;
}
#endif

int vmm_nx_enabled(void) { return g_nx_ok; }

/* ADR-031 cap-4: EFER is PER-CPU — an AP without NXE treats PTE bit 63 as
 * reserved and every W^X-marked (NX) user page faults with a RSVD-bit #PF.
 * Reuses the BSP's CPUID probe (g_nx_ok; identical cores). Call on each AP. */
#ifdef __x86_64__
void vmm_enable_nxe_ap(void) {
    if (!g_nx_ok)
        return;
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_EFER));
    uint64_t efer = ((uint64_t)hi << 32) | lo;
    efer |= (1ull << 11);                  /* EFER.NXE */
    __asm__ volatile("wrmsr" : : "c"(MSR_EFER),
                     "a"((uint32_t)efer), "d"((uint32_t)(efer >> 32)));
}
#endif

uint64_t vmm_kernel_cr3(void) {
    return g_kernel_pml4 ? g_kernel_pml4 : (read_cr3() & PTE_ADDR);
}

#ifdef __x86_64__
/* ---- DDR-757: kernel-self W^X ---------------------------------------------
 * Stage2 maps the kernel image (KERNEL_VBASE -> 0x400000, 4 KiB PT_HI pages,
 * 4 MiB span in two PTs since DDR-1183 A2) present+RW with no NX. Re-stamp each PTE by section: text RX,
 * rodata R+NX, data/BSS/spare RW+NX; and NX the 2 MiB identity-map alias PDE at
 * 0x400000 (execute-via-alias). Per-process ASes share the kernel top-level
 * entries, so this single pass hardens every AS. NX bits gate on g_nx_ok
 * (identical to user W^X); text RW-clearing is unconditional. */
extern char __text_end[], __rodata_end[];      /* page-aligned (kernel.ld) */
extern char __kimg_lo[];                       /* DDR-1179 A2: running base */
static uint64_t *table_at(uint64_t phys);      /* defined below */

void vmm_protect_kernel(void) {
    /* Master walk: PML4[511] -> PDPT[510] -> PD[slot] and PD[slot+1] -> the
     * two PT pages of the 4 MiB kernel window (DDR-1183 A2). DDR-1179 A2/A4.2:
     * the slot is the slide in 2 MiB steps (0 until step 4). */
    unsigned slot = (unsigned)(kaslr_slide >> 21);
    uint64_t kbase = (uint64_t)(uintptr_t)__kimg_lo;
    uint64_t *pml4 = table_at(g_kernel_pml4);
    uint64_t pdpt = PTE_GET(&pml4[511]) & PTE_ADDR;
    if (!pdpt) { kputs("[wx] kernel W^X FAIL: no PML4[511]\r\n"); return; }
    uint64_t pd = PTE_GET(&table_at(pdpt)[510]) & PTE_ADDR;
    if (!pd)   { kputs("[wx] kernel W^X FAIL: no PDPT[510]\r\n"); return; }
    uint64_t pt = PTE_GET(&table_at(pd)[slot]) & PTE_ADDR;
    if (!pt)   { kputs("[wx] kernel W^X FAIL: no PD[slot]\r\n"); return; }
    uint64_t pt2 = PTE_GET(&table_at(pd)[slot + 1]) & PTE_ADDR;
    if (!pt2)  { kputs("[wx] kernel W^X FAIL: no PD[slot+1]\r\n"); return; }

    uint64_t alias_pte  = 0;   /* DDR-1046: the identity-alias PD entry, read back */
    uint64_t *ptp[2]    = { table_at(pt), table_at(pt2) };
    uint64_t text_end   = (uint64_t)(uintptr_t)__text_end;
    uint64_t rodata_end = (uint64_t)(uintptr_t)__rodata_end;
    for (unsigned i = 0; i < 1024; i++) {
        uint64_t *ptes = ptp[i >> 9];
        uint64_t e = PTE_GET(&ptes[i & 511]);
        if (!(e & PTE_PRESENT))
            continue;
        uint64_t va = kbase + (uint64_t)i * 4096ull;
        if (va < text_end) {
            e &= ~VMM_RW;                       /* text: RX */
        } else if (va < rodata_end) {
            e &= ~VMM_RW;                       /* rodata: R, no-exec */
            if (g_nx_ok) e |= VMM_NX;
        } else {
            if (g_nx_ok) e |= VMM_NX;           /* data/BSS/spare: RW, no-exec */
        }
        PTE_PUT(&ptes[i & 511], e);
    }

    /* DDR-1046 — THE IDENTITY ALIAS, and the residue DDR-757 documented.
     *
     * The kernel image is mapped TWICE: in the higher half (protected above,
     * text RX / rodata R+NX / data RW+NX) and identity-mapped at 0x400000 by a
     * single 2 MiB PD entry that stage2.asm builds as 0x83 = PRESENT|RW|PS.
     * DDR-757 set NX here, killing execute-via-alias, and left RW — its own
     * comment said so: "RW kept (documented residue)".
     *
     * SO KERNEL TEXT WAS WRITABLE THROUGH THE ALIAS. W^X was half-enforced: a
     * stray write through a physical address could patch kernel code, and the
     * audit below could not see it, because it only walks the higher-half PTEs.
     *
     * MEASURED BEFORE CHANGING IT, not assumed safe: with RW cleared the boot
     * is line-for-line normal (423 lines, steady state at t=14500, no fault),
     * so nothing writes the kernel image through a physical address. Two facts
     * make that unsurprising and both were checked rather than reasoned:
     * PMM_MIN_PHYS is 16 MiB so no allocated frame lives in this 2 MiB page,
     * and the page tables sit at 0x300000 — PD entry 1, a different page — so
     * table_at()'s identity access is untouched.
     *
     * The readback is not decoration. "I cleared the bit" and "the bit is
     * clear" are different claims, and a measurement showing only that nothing
     * crashed cannot tell them apart. */
    {
        /* DDR-1183 A2: the window is 4 MiB, so the alias is two 2 MiB PD
         * entries, PD[2] (0x400000) and PD[3] (0x600000). The verdict folds
         * them: present only if both are, RW if either is, NX only if both. */
        uint64_t lo_pdpt = PTE_GET(&pml4[0]) & PTE_ADDR;
        if (lo_pdpt) {
            uint64_t lo_pd = PTE_GET(&table_at(lo_pdpt)[0]) & PTE_ADDR;
            if (lo_pd && (PTE_GET(&table_at(lo_pd)[2]) & PTE_PRESENT) && (PTE_GET(&table_at(lo_pd)[3]) & PTE_PRESENT)) {
                for (unsigned k = 2; k <= 3; k++) {
                    if (g_nx_ok)
                        PTE_OR(&table_at(lo_pd)[k], VMM_NX);  /* no execute-via-alias */
                    PTE_AND(&table_at(lo_pd)[k], ~VMM_RW);     /* no write-via-alias   */
                }
                uint64_t a2 = PTE_GET(&table_at(lo_pd)[2]), a3 = PTE_GET(&table_at(lo_pd)[3]);   /* read BACK */
                alias_pte = (a2 & a3 & (PTE_PRESENT | VMM_NX)) | ((a2 | a3) & VMM_RW);
            }
        }
    }

    /* Full TLB flush (non-global entries), then audit what is actually live. */
    __asm__ volatile("mov %0, %%cr3" : : "r"(g_kernel_pml4) : "memory");

    { kline k; kline_init(&k);                       /* DDR-1055 */
      kline_s(&k, "PRADYOS_WX_ALIAS present=");
      kline_d(&k, (alias_pte & PTE_PRESENT) ? 1u : 0u);
      kline_s(&k, " rw=");
      kline_d(&k, (alias_pte & VMM_RW) ? 1u : 0u);
      kline_s(&k, " nx=");
      kline_d(&k, (alias_pte & VMM_NX) ? 1u : 0u);
      kline_s(&k, "\r\n"); kline_emit(&k); }

    int ok = 1;
    /* DDR-1046: the alias is part of W^X and is audited with everything else.
     * Without this the verdict said OK on a kernel whose text was writable
     * through the alias — which is exactly how the residue survived. */
    if (!(alias_pte & PTE_PRESENT))      ok = 0;   /* the alias must still exist */
    if (alias_pte & VMM_RW)              ok = 0;   /* writable kernel image      */
    if (g_nx_ok && !(alias_pte & VMM_NX)) ok = 0;  /* executable kernel image    */
    for (unsigned i = 0; i < 1024; i++) {
        uint64_t e = ptp[i >> 9][i & 511];
        if (!(e & PTE_PRESENT))
            continue;
        uint64_t va = kbase + (uint64_t)i * 4096ull;
        if (va < text_end) {
            if (e & VMM_RW) ok = 0;             /* writable text = FAIL */
        } else {
            if (g_nx_ok && !(e & VMM_NX)) ok = 0;  /* executable non-text = FAIL */
            if (va < rodata_end && (e & VMM_RW)) ok = 0;   /* writable rodata */
        }
    }
    kputs(ok ? "[wx] kernel W^X OK\r\n" : "[wx] kernel W^X FAIL\r\n");
}
#endif

#if PTSPAN_PROBE
/* DDR-1183 A2, gate smoke-ptspan: a 1 MiB BSS pad that puts __bss_end past
 * 0x600000, so the kernel window's second PT page is in use. Written and read
 * back at both ends after vmm_protect_kernel; the last page's PTE must be
 * present, RW and NX. Never built into a shipped kernel. */
extern char __bss_end[];
static uint8_t g_ptspan_pad[1u << 20];       /* no page alignment: kernel.ld places .bss unaligned */

void vmm_ptspan_probe(void) {
    volatile uint8_t *p = g_ptspan_pad;
    uint32_t n = (uint32_t)sizeof g_ptspan_pad;
    p[0] = 0xA5;
    p[n - 1] = 0x5A;
    int rw_ok = p[0] == 0xA5 && p[n - 1] == 0x5A;
    uint64_t last = (uint64_t)(uintptr_t)&g_ptspan_pad[n - 1];
    uint64_t pte = vmm_resolve_pte(g_kernel_pml4, last);
    /* DDR-1179 A4.3: physical = VA - the RUNNING base + 0x400000. The link
     * constant would add the slide, and hi= would then hold for any image. */
    uint64_t kbase = (uint64_t)(uintptr_t)__kimg_lo;
    uint64_t end = (uint64_t)(uintptr_t)__bss_end - kbase + 0x400000ull;
    int hi = end > 0x600000ull && last - kbase + 0x400000ull >= 0x600000ull;
    int rw = (pte & VMM_RW) ? 1 : 0;
    int nx = (!g_nx_ok || (pte & VMM_NX)) ? 1 : 0;
    kline k; kline_init(&k);
    kline_s(&k, "PRADYOS_PTSPAN end=");
    kline_x(&k, end);
    kline_s(&k, " hi=");
    kline_d(&k, (unsigned)hi);
    kline_s(&k, " rw=");
    kline_d(&k, (unsigned)rw);
    kline_s(&k, " nx=");
    kline_d(&k, (unsigned)nx);
    kline_s(&k, " ok=");
    kline_d(&k, (unsigned)(rw_ok && hi && rw && nx && (pte & PTE_PRESENT)));
    kline_s(&k, "\r\n");
    kline_emit(&k);
}
#endif

/* A table's physical address is directly usable through the identity map. */
static uint64_t *table_at(uint64_t phys) {
    return (uint64_t *)(uintptr_t)phys;
}

static unsigned idx(uint64_t virt, unsigned level) {  /* level: 4=PML4 .. 1=PT */
    return (unsigned)((virt >> (12 + 9 * (level - 1))) & 0x1FF);
}

/* Return the next-level table's physical address, creating it if `create`.
 * When `user`, ensure this intermediate entry (existing OR new) is user-walkable:
 * the CPU ANDs the user bit down the whole walk, so even a bootloader-made
 * top-level entry must carry it. Actual access is still gated by the leaf's
 * user bit, so a kernel-only leaf under a user-walkable path stays kernel-only. */
static uint64_t descend(uint64_t *table, unsigned i, int create, int user) {
    uint64_t e = PTE_GET(&table[i]);
    if (e & PTE_PRESENT) {
        if (e & PTE_PS)
            return 0;                 /* huge page here; cannot descend */
        if (user && !(e & VMM_USER))
            PTE_PUT(&table[i], e | VMM_USER);  /* promote existing entry to user-walkable */
        return e & PTE_ADDR;
    }
    if (!create)
        return 0;
    void *frame = arch_table_alloc(); /* zeroed page from the PMM */
    if (!frame)
        return 0;
    uint64_t fphys = (uint64_t)(uintptr_t)frame;
    PTE_PUT(&table[i], fphys | PTE_PRESENT | VMM_RW | (user ? VMM_USER : 0));
    return fphys;
}

static int table_empty(const uint64_t *t) {
    for (unsigned i = 0; i < 512; i++) {
        if (PTE_GET(&t[i]) != 0)
            return 0;
    }
    return 1;
}

/* Core mapper: install a leaf PTE into the tables rooted at `pml4_phys`.
 * Low 12 flag bits (RW/USER/PWT/PCD/...) and the NX bit (63) are both honored;
 * everything else is derived. Intermediate tables never carry NX, so an X leaf
 * under a user-walkable path can still execute. */
/* DDR-1203: a user leaf may not go under a top-level entry the kernel master
 * populates (those subtrees are shared by every address space), nor into the
 * master itself (a new subtree there would be shared by every later process).
 * Refused before any descend, so nothing is promoted or allocated. */
static uint32_t g_vmm_user_guard_hits;      /* refusals, expected or not   */
static int      g_vmm_user_guard_reported;  /* once-flag: unexpected only   */
static int      g_vmm_user_guard_expect;    /* probe-only latch (§4)        */

static int user_guard_refuses(uint64_t pml4_phys, uint64_t virt) {
    if (!g_kernel_pml4)
        return 0;                                    /* D3: no master yet */
    unsigned slot = idx(virt, 4);
    if (pml4_phys != g_kernel_pml4 &&
        !(PTE_GET(&table_at(g_kernel_pml4)[slot]) & PTE_PRESENT))
        return 0;
    __atomic_add_fetch(&g_vmm_user_guard_hits, 1, __ATOMIC_RELAXED);
    kline k; kline_init(&k);
    if (__atomic_load_n(&g_vmm_user_guard_expect, __ATOMIC_ACQUIRE)) {
        kline_s(&k, "[vmm] guard refused (expected) va=");
    } else {
        if (__atomic_exchange_n(&g_vmm_user_guard_reported, 1, __ATOMIC_ACQ_REL))
            return 1;                                /* D2: report once */
        kline_s(&k, "[vmm] FAIL: user leaf under a kernel-shared top-level entry va=");
    }
    kline_x(&k, virt);
    kline_s(&k, " slot=");
    kline_d(&k, slot);
    kline_s(&k, "\r\n");
    kline_emit(&k);
    return 1;
}

static int map_core(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *pml4 = table_at(pml4_phys);
    int user = (flags & VMM_USER) ? 1 : 0;

    if (user && user_guard_refuses(pml4_phys, virt))
        return -1;                                   /* DDR-1203 D1 */
    uint64_t pdpt = descend(pml4, idx(virt, 4), 1, user);
    if (!pdpt) return -1;
    uint64_t pd = descend(table_at(pdpt), idx(virt, 3), 1, user);
    if (!pd) return -1;
    uint64_t pt = descend(table_at(pd), idx(virt, 2), 1, user);
    if (!pt) return -1;

    uint64_t nx = g_nx_ok ? (flags & VMM_NX) : 0;   /* drop NX if unsupported */
#if SAN_ADDR
    if (user) {
        san_read_out((void *)(uintptr_t)(phys & PTE_ADDR), PAGE_SIZE);
        san_written((void *)(uintptr_t)(phys & PTE_ADDR), PAGE_SIZE);   /* the program writes there unseen */
    }
#endif
    PTE_PUT(&table_at(pt)[idx(virt, 1)], (phys & PTE_ADDR) | (flags & (0xFFF | PTE_SW_SHMEM | PTE_SW_EVERW | PTE_SW_LOCKED |
                                   PTE_SW_NOWRITE)) | nx | PTE_PRESENT);
    invlpg(virt);
    return 0;
}

int vmm_map(uint64_t virt, uint64_t phys, uint64_t flags) {
    return map_core(read_cr3() & PTE_ADDR, virt, phys, flags);
}

int vmm_map_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    return map_core(pml4_phys & PTE_ADDR, virt, phys, flags);
}

/* DDR-1190 A6.2: one 2 MiB user leaf (PS) at the PD level. `virt` and `phys`
 * are 2 MiB aligned. An empty page table left in the slot is freed after a
 * shootdown (point 8); a non-empty one, or a present leaf, refuses. */
int vmm_map_huge_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    pml4_phys &= PTE_ADDR;
    if (((virt | phys) & VMM_HUGE_MASK) || user_guard_refuses(pml4_phys, virt))
        return -1;
    uint64_t pdpt = descend(table_at(pml4_phys), idx(virt, 4), 1, 1);
    if (!pdpt) return -1;
    uint64_t pd = descend(table_at(pdpt), idx(virt, 3), 1, 1);
    if (!pd) return -1;
    uint64_t *e = &table_at(pd)[idx(virt, 2)];
    if (PTE_GET(e) & PTE_PRESENT) {
        if ((PTE_GET(e) & PTE_PS) || !table_empty(table_at(PTE_GET(e) & PTE_ADDR)))
            return -1;
        uint64_t pt = PTE_GET(e) & PTE_ADDR;
        PTE_PUT(e, 0);
        tlb_shoot(pml4_phys, virt, VMM_HUGE_SIZE >> 12);
        arch_table_free((void *)(uintptr_t)pt);
    } else if (PTE_GET(e)) {
        return -1;                                   /* a non-present entry in use */
    }
    uint64_t nx = g_nx_ok ? (flags & VMM_NX) : 0;
    PTE_PUT(e, phys | (flags & 0xFFFull & ~PTE_PS) | nx | PTE_PS | PTE_PRESENT);
    return 0;
}

/* DDR-1190 A6.3: drop the 2 MiB leaf at `virt`, shoot down, then free the
 * order-9 block (after the ack, DDR-1177) and any table that empties. */
void vmm_unmap_huge(uint64_t pml4_phys, uint64_t virt) {
    pml4_phys &= PTE_ADDR;
    uint64_t *pml4 = table_at(pml4_phys);
    uint64_t pdpt_p = descend(pml4, idx(virt, 4), 0, 0);
    if (!pdpt_p) return;
    uint64_t *pdpt = table_at(pdpt_p);
    uint64_t pd_p = descend(pdpt, idx(virt, 3), 0, 0);
    if (!pd_p) return;
    uint64_t *pd = table_at(pd_p);
    uint64_t e = PTE_GET(&pd[idx(virt, 2)]);
    if (!(e & PTE_PRESENT) || !(e & PTE_PS)) return;
    PTE_PUT(&pd[idx(virt, 2)], 0);
    invlpg(virt);
    tlb_shoot(pml4_phys, virt, VMM_HUGE_SIZE >> 12);
    pmm_free_pages(e & PTE_ADDR & ~VMM_HUGE_MASK, 9);
    if (table_empty(pd)) {
        arch_table_free(pd);
        PTE_PUT(&pdpt[idx(virt, 3)], 0);
        if (table_empty(pdpt)) {
            arch_table_free(pdpt);
            PTE_PUT(&pml4[idx(virt, 4)], 0);
        }
    }
}

/* DDR-1190 A6.3 (SWAP_PROBE_HUGE): 2 a PS leaf on an aligned block, 3 a
 * misaligned one, 1 a page-table pointer, 0 absent. Caller holds the mm lock. */
int vmm_huge_state(uint64_t pml4_phys, uint64_t virt) {
    uint64_t *pml4 = table_at(pml4_phys & PTE_ADDR);
    uint64_t pdpt = descend(pml4, idx(virt, 4), 0, 0);
    if (!pdpt) return 0;
    uint64_t pd = descend(table_at(pdpt), idx(virt, 3), 0, 0);
    if (!pd) return 0;
    uint64_t e = PTE_GET(&table_at(pd)[idx(virt, 2)]);
    if (!(e & PTE_PRESENT)) return 0;
    if (!(e & PTE_PS)) return 1;
    return (e & PTE_ADDR & VMM_HUGE_MASK) ? 3 : 2;
}

/* DDR-1031: locate the leaf PTE for `virt` without creating anything. Returns a
 * pointer into the page table, or 0 if any level is absent or is a large page. */
static uint64_t *leaf_pte(uint64_t pml4_phys, uint64_t virt) {
    uint64_t *pml4 = table_at(pml4_phys);
    uint64_t pdpt_p = descend(pml4, idx(virt, 4), 0, 0);
    if (!pdpt_p) return 0;
    uint64_t pd_p = descend(table_at(pdpt_p), idx(virt, 3), 0, 0);
    if (!pd_p) return 0;
    uint64_t pt_p = descend(table_at(pd_p), idx(virt, 2), 0, 0);
    if (!pt_p) return 0;
    return &table_at(pt_p)[idx(virt, 1)];
}

int vmm_protect_range(uint64_t pml4_phys, uint64_t va, uint64_t len, uint64_t flags) {
    pml4_phys &= PTE_ADDR;
    uint64_t start = va & ~0xFFFull;
    uint64_t end   = (va + len + 0xFFFull) & ~0xFFFull;
    uint64_t since = ktime_mono_ns();

    /* PASS 1 -- validate the WHOLE range before touching anything. A half-applied
     * protection change is worse than a rejected one: the caller has no way to
     * discover where it stopped, and POSIX callers do not expect to unwind it. */
    for (uint64_t p = start; p < end; p += 0x1000ull) {
        (void)sched_breathe(&since);      /* DDR-1267 */
        uint64_t *pte = leaf_pte(pml4_phys, p);
        if (!pte) return -1;
        uint64_t e = PTE_GET(pte);
        /* DDR-1190 A1.6, A1.12 point 4: a swap entry is a user page too; its
         * kept flags are rewritten below and it stays swapped out. */
        int swapped = !(e & PTE_PRESENT) && (e & PTE_SW_SWAP);
        if ((!(e & PTE_PRESENT) && !swapped) || !(e & VMM_USER))
            return -1;
        /* DDR-1031 §3b: the hardware RO bit IS copy-on-write's trigger. Granting
         * write on a COW page would not make it writable -- it would let this
         * process write a frame another still shares, with no copy and no fault.
         * Removing write from a COW page is allowed; PASS 2 marks the page, so
         * that the next store does not get it back (DDR-1228 D2). */
        if ((flags & VMM_RW) && (e & PTE_SW_COW))
            return -2;
        /* DDR-1202: a PTE_SW_SHARED page is a VIEW of a frame this address
         * space does not own (the vDSO page, the metric page, a surface, the
         * framebuffer). If the kernel mapped it read-only, write is not this
         * process's to add: the same frame is mapped in every other process. */
        if ((flags & VMM_RW) && !(e & VMM_RW) && (e & PTE_SW_SHARED))
            return -2;
    }

    /* PASS 1b -- DDR-1202 (#112): COPY BEFORE ADDING WRITE.
     *
     * fork shares a read-only private page as it is: same frame, no PTE_SW_COW,
     * one more reference (vmm_cow.c, "share as-is"). Read-only was the only
     * thing keeping the two processes apart, so granting write on that PTE
     * would let this process write a frame the other still maps.
     *
     * So a private page that gains write gets its own frame first, whenever
     * anyone else still holds the old one. Not a PTE_SW_SHMEM page: there the
     * sharing is the point (MAP_SHARED, SysV shm), and it must survive.
     *
     * Only the frame changes here; the permissions do not. If an allocation
     * fails part-way, the pages already done hold the same bytes with the same
     * permissions as before, so nothing the caller can see is half-applied. */
    if (flags & VMM_RW) {
        for (uint64_t p = start; p < end; p += 0x1000ull) {
            (void)sched_breathe(&since);
            uint64_t *pte = leaf_pte(pml4_phys, p);
            uint64_t e = PTE_GET(pte);
            if (!(e & PTE_PRESENT))
                continue;                   /* DDR-1190: a swap entry has no frame to share */
            if (e & (VMM_RW | PTE_SW_SHMEM | PTE_SW_SHARED))
                continue;                   /* no write is added, or a shared mapping */
            uint64_t frame = e & PTE_ADDR;
            if (pmm_refcount_get(frame) <= 1)
                continue;                   /* sole owner: write is safe to grant */
            void *copy = ptnode_alloc();
            if (!copy)
                return -3;
            memcpy(copy, (const void *)(uintptr_t)frame, 0x1000);
            PTE_PUT(pte, (e & ~PTE_ADDR) | ((uint64_t)(uintptr_t)copy & PTE_ADDR));
            invlpg(p);
            /* Every CPU running this address space must stop using the old
             * frame BEFORE our reference to it is dropped: after that the last
             * other holder may free it and it may be handed out again. */
            tlb_shoot(pml4_phys, p, 1);
            pmm_free_page(frame);
        }
    }

    /* PASS 2 -- apply. The frame, both SOFTWARE bits and the cache attributes are
     * carried over verbatim; only the permission bits are replaced. Rebuilding
     * the PTE as `frame | flags` would clear PTE_SW_SHARED (breaking DDR-1003's
     * invariant) and PTE_SW_COW (making vmm_cow_fault return early at
     * vmm_cow.c:115, so the page is never copied). DDR-1189 A4: PTE_SW_EVERW is
     * carried too, and set on every page this call makes writable. */
    uint64_t nx = g_nx_ok ? (flags & VMM_NX) : 0;
    uint64_t everw = (flags & VMM_RW) ? PTE_SW_EVERW : 0;
    for (uint64_t p = start; p < end; p += 0x1000ull) {
        (void)sched_breathe(&since);      /* DDR-1267 */
        uint64_t *pte = leaf_pte(pml4_phys, p);
        uint64_t e = PTE_GET(pte);
        /* DDR-1190 A1.12 point 4: a swap entry keeps its slot and its marker
         * and stays not present; only its kept permission bits change. */
        uint64_t live = (e & PTE_PRESENT) ? PTE_PRESENT : (e & PTE_SW_SWAP);
        PTE_PUT(pte, (e & PTE_ADDR)
             | (e & (PTE_SW_COW | PTE_SW_SHARED | PTE_SW_SHMEM | PTE_SW_EVERW | VMM_PWT | VMM_PCD))
             | (e & PTE_SW_LOCKED)            /* DDR-1190 A5.2 (M8e) */
             | ((e & PTE_SW_COW) ? PTE_SW_NOWRITE : 0)  /* DDR-1228 D2: PASS 1 let no RW through */
             | everw
             | live | VMM_USER
             | (flags & VMM_RW)
             | nx);
        invlpg(p);
    }
    /* DDR-1177 §3.5: one shootdown per call, after the loop. */
    tlb_shoot(pml4_phys, start, (end - start) >> 12);
    return 0;
}

/* DDR-1177 §3.4/§3.5: unmap [va, va+npages) in `pml4_phys` (the ACTIVE AS --
 * vmm_unmap walks CR3) and free each frame only AFTER every other CPU running
 * this AS has acked the shootdown. Pass 1 clears PRESENT but keeps the frame
 * address, tagged PTE_SW_DYING (a non-present PTE's other bits are ignored by
 * the MMU); then one shootdown; pass 2 drops the PTE (and any page-table node
 * that empties) and hands the frame to free_fn. Page-table nodes are thus also
 * freed after the ack, not just leaf frames. */
void vmm_unmap_range_flush(uint64_t pml4_phys, uint64_t va, uint64_t npages,
                           void (*free_fn)(uint64_t phys)) {
    pml4_phys &= PTE_ADDR;
    va &= ~0xFFFull;
    uint64_t since = ktime_mono_ns();
    for (uint64_t i = 0; i < npages; i++) {
        (void)sched_breathe(&since);      /* DDR-1267 */
        uint64_t p = va + i * 0x1000ull;
        uint64_t *pte = leaf_pte(pml4_phys, p);
        if (pte && !(PTE_GET(pte) & PTE_PRESENT) && (PTE_GET(pte) & PTE_SW_SWAP)) {
            /* DDR-1190 A1.12 point 3: free the slot now; pass 2 clears the
             * leaf after the ack. Address 0: nothing for free_fn. */
            swap_entry_release(PTE_GET(pte));
            PTE_PUT(pte, PTE_SW_DYING);
            continue;
        }
        if (!pte || !(PTE_GET(pte) & PTE_PRESENT))
            continue;
        PTE_PUT(pte, (PTE_GET(pte) & ~PTE_PRESENT) | PTE_SW_DYING);
        invlpg(p);
    }
    tlb_shoot(pml4_phys, va, npages);
    for (uint64_t i = 0; i < npages; i++) {
        (void)sched_breathe(&since);      /* DDR-1267 */
        uint64_t p = va + i * 0x1000ull;
        uint64_t *pte = leaf_pte(pml4_phys, p);
        if (!pte || !(PTE_GET(pte) & PTE_SW_DYING))
            continue;
        uint64_t ph = PTE_GET(pte) & PTE_ADDR;
        vmm_unmap(p);                     /* clears the PTE, reclaims empty tables */
        if (ph && free_fn)
            free_fn(ph);
    }
}

int vmm_unmap(uint64_t virt) {
    uint64_t *pml4 = table_at(read_cr3() & PTE_ADDR);

    uint64_t pdpt_p = descend(pml4, idx(virt, 4), 0, 0);
    if (!pdpt_p) return -1;
    uint64_t *pdpt = table_at(pdpt_p);
    uint64_t pd_p = descend(pdpt, idx(virt, 3), 0, 0);
    if (!pd_p) return -1;
    uint64_t *pd = table_at(pd_p);
    uint64_t pt_p = descend(pd, idx(virt, 2), 0, 0);
    if (!pt_p) return -1;
    uint64_t *pt = table_at(pt_p);

    PTE_PUT(&pt[idx(virt, 1)], 0);
    invlpg(virt);

    /* Reclaim now-empty tables bottom-up: each parent's entry is at the index
     * for the child's level (PD entry -> level 2, PDPT entry -> 3, PML4 -> 4). */
    if (table_empty(pt)) {
        arch_table_free(pt);
        PTE_PUT(&pd[idx(virt, 2)], 0);
        if (table_empty(pd)) {
            arch_table_free(pd);
            PTE_PUT(&pdpt[idx(virt, 3)], 0);
            if (table_empty(pdpt)) {
                arch_table_free(pdpt);
                PTE_PUT(&pml4[idx(virt, 4)], 0);
            }
        }
    }
    return 0;
}

uint64_t vmm_new_address_space(void) {
    void *frame = arch_table_alloc();     /* zeroed PML4 */
    if (!frame)
        return 0;
    uint64_t pml4 = (uint64_t)(uintptr_t)frame;
    uint64_t *np = table_at(pml4);
    uint64_t *kp = table_at(vmm_kernel_cr3());
    /* Share every existing kernel top-level entry (low identity, MMIO, higher
     * half). They point at the kernel's own PDPTs, so later kernel mappings stay
     * coherent. The user range (PML4 slot 1) is empty in the kernel master, so
     * each process gets a private subtree there. */
    for (unsigned i = 0; i < 512; i++)
        PTE_PUT(&np[i], PTE_GET(&kp[i]));
    return pml4;
}

/* Recursively free a private page-table subtree. level: 3=PDPT,2=PD,1=PT.
 * Leaf (PT) entries point at user data pages (also ptnode-allocated). */
static void free_subtree(uint64_t table_phys, int level, uint64_t *since) {
    (void)sched_breathe(since);             /* DDR-1267 */
    uint64_t *t = table_at(table_phys);
    for (unsigned i = 0; i < 512; i++) {
        uint64_t e = PTE_GET(&t[i]);
        if (level == 1 && !(e & PTE_PRESENT) && (e & PTE_SW_SWAP)) {
            swap_entry_release(e);          /* DDR-1190 A1.6: teardown frees the slot */
            continue;
        }
        if (level == 2 && (e & PTE_PRESENT) && (e & PTE_PS)) {
            pmm_free_pages(e & PTE_ADDR & ~VMM_HUGE_MASK, 9);   /* A6.3: 2 MiB leaf (M24e) */
            continue;
        }
        if (!(e & PTE_PRESENT) || (e & PTE_PS))
            continue;
        if (level > 1)
            free_subtree(e & PTE_ADDR, level - 1, since);
        else if (!(e & PTE_SW_SHARED))
            ptnode_free((void *)(uintptr_t)(e & PTE_ADDR));   /* user data page (skip shared, e.g. vDSO) */
    }
    arch_table_free((void *)(uintptr_t)table_phys);
}

void vmm_destroy_address_space(uint64_t pml4_phys) {
    pml4_phys &= PTE_ADDR;
    uint64_t kcr3 = vmm_kernel_cr3();
    if (!pml4_phys || pml4_phys == kcr3)
        return;
    uint64_t *np = table_at(pml4_phys);
    uint64_t *kp = table_at(kcr3);
    uint64_t since = ktime_mono_ns();
    /* Free only the slots that differ from the kernel master — the private user
     * range. Shared kernel entries (np[i] == kp[i]) are left intact. */
    for (unsigned i = 0; i < 512; i++) {
        uint64_t e = PTE_GET(&np[i]);
        if ((e & PTE_PRESENT) && e != PTE_GET(&kp[i]))
            free_subtree(e & PTE_ADDR, 3, &since);
    }
    swap_as_gone(pml4_phys);                /* DDR-1190 A1.12 point 9 */
    arch_table_free((void *)(uintptr_t)pml4_phys);
}

/* Walk the tables rooted at `cr3` and confirm every page spanned by
 * [vaddr, vaddr+len) is mapped USER (and RW when `writable`), inside the user
 * range. Reads PTEs through the identity map; never dereferences the user
 * address, so a bad pointer yields 0 instead of a #PF (ADR-022). USER is checked
 * at every level (the user subtree lives entirely in PML4 slot 1, where the
 * kernel master has nothing, so all intermediates are user-promoted) — defense
 * in depth against a kernel-only page reachable under a user-walkable path. */
/* ADR-038 Step 1-A: how deep into the user stack do syscall buffers actually
 * reach? vmm_user_range_ok's contract is "never allocates and never faults"
 * (ADR-022), so a demand-paged stack makes it reject pointers into untouched
 * stack pages — that is the regression ADR-038's Option 1 caused. This records
 * the DEEPEST offset below USER_STACK_TOP at which a not-present page was seen,
 * which sizes the eagerly-mapped window W for Option 3.
 *
 * Prints only when a NEW maximum is seen — a handful of lines per boot. Volume
 * discipline is deliberate: an earlier instrument (cur= in the timer ISR) was
 * heavy enough to move the failure rate it was measuring. */
static volatile uint64_t g_stk_np_deepest;   /* bytes below the stack top */

static void stk_note_not_present(uint64_t va) {
    uint64_t top = mm_cur_stack_top();       /* DDR-1189 A1 P1-3: this process's */
    if (va < top - USER_STACK_SIZE || va >= top)
        return;                              /* not a stack address */
    uint64_t off = top - va;
    if (off <= __atomic_load_n(&g_stk_np_deepest, __ATOMIC_RELAXED))
        return;                              /* not a new maximum */
    __atomic_store_n(&g_stk_np_deepest, off, __ATOMIC_RELAXED);
    kputs("[stkdepth] not-present at off=");
    kputdec(off);
    kputs(" pages=");
    kputdec((off + PAGE_SIZE - 1) / PAGE_SIZE);
    kputs("\r\n");
}

uint64_t vmm_stack_np_deepest(void) {
    return __atomic_load_n(&g_stk_np_deepest, __ATOMIC_RELAXED);
}

int vmm_user_range_ok(uint64_t cr3, uint64_t vaddr, uint64_t len, int writable) {
    if (len == 0)
        return 1;
    uint64_t end = vaddr + len;
    if (end < vaddr)                                  /* address wrap */
        return 0;
    if (vaddr < VMM_USER_MIN || end > VMM_USER_MAX)
        return 0;

    uint64_t *pml4 = table_at(cr3 & PTE_ADDR);
    for (uint64_t va = vaddr & ~((uint64_t)PAGE_SIZE - 1); va < end; va += PAGE_SIZE) {
        uint64_t e = PTE_GET(&pml4[idx(va, 4)]);
        if (!(e & PTE_PRESENT) || (e & PTE_PS) || !(e & VMM_USER)) return 0;
        e = PTE_GET(&table_at(e & PTE_ADDR)[idx(va, 3)]);
        if (!(e & PTE_PRESENT) || (e & PTE_PS) || !(e & VMM_USER)) return 0;
        e = PTE_GET(&table_at(e & PTE_ADDR)[idx(va, 2)]);
        if (!(e & PTE_PRESENT) || !(e & VMM_USER)) return 0;
        if (!(e & PTE_PS))                            /* DDR-1190 A6.3: else a 2 MiB leaf (M24b) */
            e = PTE_GET(&table_at(e & PTE_ADDR)[idx(va, 1)]);   /* leaf PTE (4 KiB) */
        if (!(e & PTE_PRESENT) || !(e & VMM_USER)) {
            if (!(e & PTE_PRESENT))
                stk_note_not_present(va);             /* ADR-038 Step 1-A */
            return 0;
        }
        if (writable && !(e & VMM_RW)) return 0;
    }
    return 1;
}

/* DDR-1178 A4.4: the hardware dirty bit of the user leaf PTE for `virt`.
 * VMM_DIRTY_TEST reads it, VMM_DIRTY_CLEAR clears it and returns what it was,
 * VMM_DIRTY_SET sets it again (a failed write-back keeps the page dirty).
 * Atomic, because the MMU sets D with a locked update on another CPU. A clear
 * in the ACTIVE address space also drops this CPU's TLB entry: a cached
 * writable entry would let a later store skip setting D. The caller shoots
 * down the other CPUs (tlb_shoot). Returns 1 dirty, 0 clean, -1 no user page. */
int vmm_dirty_op(uint64_t cr3, uint64_t virt, int op) {
    uint64_t *pte = leaf_pte(cr3 & PTE_ADDR, virt);
    if (!pte || !(PTE_GET(pte) & PTE_PRESENT) || !(PTE_GET(pte) & VMM_USER))
        return -1;
    uint64_t old;
    if (op == VMM_DIRTY_CLEAR) {
        old = PTE_FETCH_AND(pte, ~VMM_DIRTY, __ATOMIC_SEQ_CST);
        if ((old & VMM_DIRTY) && (read_cr3() & PTE_ADDR) == (cr3 & PTE_ADDR))
            invlpg(virt);
    } else if (op == VMM_DIRTY_SET) {
        old = PTE_FETCH_OR(pte, VMM_DIRTY, __ATOMIC_SEQ_CST);
    } else {
        old = PTE_LOAD(pte, __ATOMIC_SEQ_CST);
    }
    return (old & VMM_DIRTY) ? 1 : 0;
}

uint64_t vmm_resolve_pte(uint64_t cr3, uint64_t virt) {
    uint64_t *pte = leaf_pte(cr3 & PTE_ADDR, virt);
    return pte ? PTE_GET(pte) : 0;
}

/* DDR-1190 A6.8: the leaf entry for `virt` and the span it maps: a 4 KiB PTE,
 * or a PS entry at the PD level (2 MiB). 0 if neither is there. */
uint64_t vmm_resolve_leaf(uint64_t cr3, uint64_t virt, uint64_t *span) {
    *span = PAGE_SIZE;
    uint64_t *pte = leaf_pte(cr3 & PTE_ADDR, virt);
    if (pte)
        return PTE_GET(pte);
    uint64_t pdpt = descend(table_at(cr3 & PTE_ADDR), idx(virt, 4), 0, 0);
    uint64_t pd = pdpt ? descend(table_at(pdpt), idx(virt, 3), 0, 0) : 0;
    uint64_t e = pd ? PTE_GET(&table_at(pd)[idx(virt, 2)]) : 0;
    if (!(e & PTE_PRESENT) || !(e & PTE_PS))
        return 0;                                /* M24k: return 0 here always */
    *span = 1ull << 21;
    return e;
}

uint64_t vmm_resolve(uint64_t cr3, uint64_t virt) {
    uint64_t *pml4 = table_at(cr3 & PTE_ADDR);
    uint64_t e = PTE_GET(&pml4[idx(virt, 4)]);
    if (!(e & PTE_PRESENT) || (e & PTE_PS)) return 0;
    e = PTE_GET(&table_at(e & PTE_ADDR)[idx(virt, 3)]);
    if (!(e & PTE_PRESENT) || (e & PTE_PS)) return 0;
    e = PTE_GET(&table_at(e & PTE_ADDR)[idx(virt, 2)]);
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_PS)                                   /* DDR-1190 A6.3: 2 MiB leaf */
        return (e & PTE_ADDR & ~VMM_HUGE_MASK) + (virt & VMM_HUGE_MASK & ~0xFFFull);
    e = PTE_GET(&table_at(e & PTE_ADDR)[idx(virt, 1)]);
    if (!(e & PTE_PRESENT)) return 0;
    return e & PTE_ADDR;
}

/* ---- DDR-1203 §4: probe `mapguard` (smoke-mapguard) ------------------------
 * Every arm works on a fresh address space or snapshots and restores what it
 * could change, so an unguarded tree (a mutant) is red without breaking the
 * rest of the boot more than it must. Three refusals are tripped on purpose,
 * under the expect latch, so they print the expected line, not the forbidden
 * one, and leave the once-flag clear. */
#define MG_VA_SLOT511 0xFFFFFF8000000000ull   /* start of the kernel's slot 511 */
/* Slot 0 (the low identity map) is always present in the master. 0x7F00000000
 * is PDPT index 508, far above the identity-mapped range, so an unguarded map
 * there would really succeed. Slot 256 (DDR-1203 §4) is not used: vmm_unmap
 * frees emptied tables up to the top level, so vmm_test leaves it empty. */
#define MG_VA_SLOT0   0x0000007F00000000ull
#define MG_VA_SLOT1   0x0000008000200000ull   /* the user range                 */

/* Map a user leaf at a kernel-shared slot of a fresh address space; 1 when
 * refused with the master's top-level entry and the entry below it unchanged,
 * and the address space's own top-level entry still equal to the master's. */
static int mg_shared_slot(uint64_t as, uint64_t va) {
    unsigned s4 = idx(va, 4), s3 = idx(va, 3);
    uint64_t *kp = table_at(g_kernel_pml4);
    uint64_t top = PTE_GET(&kp[s4]);
    if (!(top & PTE_PRESENT) || (top & PTE_PS))
        return 0;                                    /* precondition: shared slot */
    uint64_t *pdpt = table_at(top & PTE_ADDR);
    uint64_t below = PTE_GET(&pdpt[s3]);
    void *f = ptnode_alloc();
    if (!f)
        return 0;
    int rc = vmm_map_in(as, va, (uint64_t)(uintptr_t)f, VMM_USER | VMM_RW);
    int clean = PTE_GET(&kp[s4]) == top && PTE_GET(&pdpt[s3]) == below && PTE_GET(&table_at(as)[s4]) == top;
    int ok = rc == -1 && clean && !(PTE_GET(&kp[s4]) & VMM_USER);
    if (clean && rc == -1) {
        ptnode_free(f);                              /* nothing points at it */
    } else {                                         /* undo; the frame leaks */
        PTE_PUT(&kp[s4], top);
        PTE_PUT(&pdpt[s3], below);
        PTE_PUT(&table_at(as)[s4], top);
        invlpg(va);
    }
    return ok;
}

void vmm_mapguard_probe(void) {
    if (!g_kernel_pml4) {
        kputs("PRADYOS_MAPGUARD FAIL: no master root\r\n");
        return;
    }
    uint32_t h0 = __atomic_load_n(&g_vmm_user_guard_hits, __ATOMIC_RELAXED);
    uint64_t as = vmm_new_address_space();
    if (!as) {
        kputs("PRADYOS_MAPGUARD FAIL: no address space\r\n");
        return;
    }
    __atomic_store_n(&g_vmm_user_guard_expect, 1, __ATOMIC_RELEASE);
    int a = mg_shared_slot(as, MG_VA_SLOT511);       /* G-A */
    int b = mg_shared_slot(as, MG_VA_SLOT0);         /* G-B */
    /* G-C: a user leaf into the master itself, in its empty user slot. */
    uint64_t *kp = table_at(g_kernel_pml4);
    unsigned s1 = idx(MG_VA_SLOT1, 4);
    int c = 0;
    if (!(PTE_GET(&kp[s1]) & PTE_PRESENT)) {
        void *f = ptnode_alloc();
        if (f) {
            int rc = vmm_map_in(g_kernel_pml4, MG_VA_SLOT1, (uint64_t)(uintptr_t)f,
                                VMM_USER | VMM_RW);
            int clean = !(PTE_GET(&kp[s1]) & PTE_PRESENT);
            c = rc == -1 && clean;
            if (clean && rc == -1) {
                ptnode_free(f);
            } else {
                PTE_PUT(&kp[s1], 0);                          /* undo: leaks the tables */
                invlpg(MG_VA_SLOT1);
            }
        }
    }
    __atomic_store_n(&g_vmm_user_guard_expect, 0, __ATOMIC_RELEASE);
    uint32_t hits = __atomic_load_n(&g_vmm_user_guard_hits, __ATOMIC_RELAXED) - h0;
    /* G-D (control): a legal user map in the private slot still works. */
    int d = 0;
    void *fd = ptnode_alloc();
    if (fd) {
        int rc = vmm_map_in(as, MG_VA_SLOT1, (uint64_t)(uintptr_t)fd, VMM_USER | VMM_RW);
        uint64_t *pte = rc == 0 ? leaf_pte(as, MG_VA_SLOT1) : 0;
        d = pte && (PTE_GET(pte) & PTE_PRESENT) && (PTE_GET(pte) & PTE_ADDR) == (uint64_t)(uintptr_t)fd;
        if (rc != 0)
            ptnode_free(fd);                         /* else destroy frees it */
    }
    vmm_destroy_address_space(as);
    kline k; kline_init(&k);
    kline_s(&k, "PRADYOS_MAPGUARD a="); kline_d(&k, (uint64_t)a);
    kline_s(&k, " b=");    kline_d(&k, (uint64_t)b);
    kline_s(&k, " c=");    kline_d(&k, (uint64_t)c);
    kline_s(&k, " d=");    kline_d(&k, (uint64_t)d);
    kline_s(&k, " hits="); kline_d(&k, hits);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}
