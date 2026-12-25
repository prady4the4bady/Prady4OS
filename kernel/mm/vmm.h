/* kernel/vmm.h — NEXUS virtual memory manager (4-level paging), Phase 2b.
 *
 * The kernel owns its page tables: vmm_map/vmm_unmap walk the active 4-level
 * tables (rooted at CR3), allocating intermediate tables from the PMM as needed
 * and reclaiming emptied tables on unmap. Page-table frames are reached through
 * the low identity map (kept by the bootloader), so no physmap is needed yet.
 */
#pragma once
#include <stdint.h>

#define VMM_PRESENT 0x1ull
#define VMM_RW      0x2ull
#define VMM_USER    0x4ull
#define VMM_PWT     0x8ull                    /* page write-through            */
#define VMM_PCD     0x10ull                   /* page cache disable (for MMIO) */
#define VMM_NX      0x8000000000000000ull     /* no-execute; honored once EFER.NXE is on */

/* Software-available PTE bits (x86-64 bits 9-11, ignored by the MMU). Bit 10
 * marks a leaf whose physical frame is SHARED across address spaces (e.g. the
 * vDSO page): vmm_destroy_address_space must NOT free that frame, and fork must
 * share rather than copy it. (Bit 9 is reserved for the COW pass, IMP-D.) */
#define PTE_SW_COW    0x200ull                 /* bit 9: copy-on-write (IMP-D)   */
#define PTE_SW_SHARED 0x400ull                 /* bit 10 */
/* DDR-1177: bit 11 marks a NON-present leaf whose frame is awaiting a TLB
 * shootdown ack before it is freed (vmm_unmap_range_flush, transient). */
#define PTE_SW_DYING  0x800ull                 /* bit 11 */
/* DDR-1178: bit 52 (ignored without PKE) marks a REFCOUNTED shared leaf: an
 * anonymous MAP_SHARED frame. fork maps it into the child with the same
 * permissions and pmm_incref, never COW. Distinct from PTE_SW_SHARED, whose
 * frames are not refcounted and are never freed. Every PTE rebuild that masks
 * flags with 0xFFF must carry it (map_core, vmm_protect_range, the fork walk). */
#define PTE_SW_SHMEM  (1ull << 52)
/* DDR-1189 A4: bit 53 marks a user leaf that has been granted write since its
 * bytes were last read from a file (L1, W^X across time, per page). Set by
 * vmm_protect_range and vmm_cow_fault, which grant write; carried by every other
 * rebuild of a user leaf (map_core, vmm_protect_range, the fork walk). mprotect never
 * adds X to a page that carries it. */
#define PTE_SW_EVERW  (1ull << 53)
/* DDR-1190 A1.5, A1.10 point 1: bit 54 marks a NOT-present user leaf that is
 * a swap entry: the page's flag bits are kept, and the address field holds a
 * swap slot index, not a frame. Bits 58:52 are ignored by the MMU (Intel SDM
 * Vol. 3A ch. 4, 4-KByte PTE format; AMD APM Vol. 2 sec. 5.4). Distinct from
 * PTE_SW_DYING (bit 11). A not-present leaf without it is "never mapped". */
#define PTE_SW_SWAP   (1ull << 54)
/* DDR-1190 A5.2: bit 55 marks a present user leaf in the mmap arena that
 * mlock locked. evict_one refuses it (-EBUSY). Every rebuild of a user leaf
 * carries it (vmm_cow_fault, vmm_protect_range, map_core); the fork walk
 * does not copy it to the child (POSIX: locks are not inherited). */
#define PTE_SW_LOCKED (1ull << 55)
/* DDR-1228 D2: bit 56, only together with PTE_SW_COW: mprotect took write away
 * from a page still shared after fork, so vmm_cow_fault must not give it back.
 * Set by vmm_protect_range; carried by map_core and the fork walk. */
#define PTE_SW_NOWRITE (1ull << 56)

/* User virtual range = PML4 slot 1 = [512 GiB, 1 TiB) (ADR-021). The ELF loader
 * mirrors these as its own USER_MIN/USER_MAX; any user pointer the kernel copies
 * to/from must fall inside this range (see vmm_user_range_ok). */
#define VMM_USER_MIN  0x8000000000ull
#define VMM_USER_MAX  0x10000000000ull

/* Anonymous mmap arena: [544 GiB, 572 GiB), inside the user range and below the
 * 8 MiB user stack at 576 GiB (ADR-021). sys_mmap hands out RW+NX pages here. */
#define VMM_MMAP_BASE 0x8800000000ull
#define VMM_MMAP_TOP  0x8F00000000ull

/* Record the kernel master CR3 and enable EFER.NXE (so VMM_NX is honored).
 * Call once early in kmain, before any per-process address space is created. */
void vmm_init(void);

/* The kernel master page-table root (CR3 value for kernel-only threads). */
uint64_t vmm_kernel_cr3(void);

/* 1 if the CPU supports NX and EFER.NXE was enabled (so VMM_NX / W^X is live). */
int vmm_nx_enabled(void);

/* cap-4: EFER is per-CPU — arm NXE on the calling AP (reuses the BSP's probe). */
void vmm_enable_nxe_ap(void);

/* DDR-757: kernel-self W^X — re-stamp the kernel image mapping (text RX,
 * rodata R+NX, data/BSS RW+NX) + NX the identity alias. Call once after
 * vmm_init, before any user process. Prints the audit sentinel. */
void vmm_protect_kernel(void);
#if PTSPAN_PROBE
void vmm_ptspan_probe(void);   /* DDR-1183 A2, smoke-ptspan only */
#endif

/* Map/unmap a single 4 KiB page in the ACTIVE address space. Returns 0 on
 * success, -1 on failure (huge page in the way, or out of frames). */
int vmm_map(uint64_t virt, uint64_t phys, uint64_t flags);
int vmm_unmap(uint64_t virt);

/* Create a new per-process address space: a fresh PML4 sharing the kernel's
 * top-level entries (low identity + higher-half) but with a private user range.
 * Returns the PML4 physical address (a valid CR3), or 0 on failure. */
uint64_t vmm_new_address_space(void);

/* Map a page into a SPECIFIC address space `pml4_phys` (need not be active). */
int vmm_map_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);
/* DDR-1190 A6 (P4b): 2 MiB user leaves for MAP_HUGETLB areas. */
#define VMM_HUGE_SIZE 0x200000ull
#define VMM_HUGE_MASK (VMM_HUGE_SIZE - 1)
int  vmm_map_huge_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);
void vmm_unmap_huge(uint64_t pml4_phys, uint64_t virt);
int  vmm_huge_state(uint64_t pml4_phys, uint64_t virt);
/* DDR-1203 §4: the smoke-mapguard self-test (QEMU_PROBES=mapguard). */
void vmm_mapguard_probe(void);

/* ADR-038: user stack layout. Single definition — the ELF loader maps the top
 * page against these and the #PF growth path range-tests against them; two
 * copies would drift and silently disarm the guard page (DDR-822/825 class). */
#define USER_STACK_TOP   0x9000000000ull            /* 576 GiB                  */
#define USER_STACK_SIZE  (8ull * 1024 * 1024)       /* 8 MiB (ADR-021)          */
#define USER_STACK_BOT   (USER_STACK_TOP - USER_STACK_SIZE)
/* DDR-1189 A1 P1-2: the stack top is drawn down from USER_STACK_TOP by up to
 * USER_STACK_ASLR_PAGES - 1 pages, so no PT_LOAD may reach the lowest stack
 * bottom any draw can give, nor its guard page (Codex on #154). */
#define USER_STACK_ASLR_PAGES 0x10000ull
#define USER_STACK_LOWEST_BOT (USER_STACK_BOT - (USER_STACK_ASLR_PAGES - 1) * PAGE_SIZE)
/* DDR-1189 A2 P2-1: every PT_LOAD, ET_EXEC or ET_DYN after its bias, lies in
 * [USER_MIN, USER_IMAGE_TOP): below the surface window (SURFACE_VA_BASE), the
 * framebuffer window and the mmap arena, and so below every stack window too
 * (CodeRabbit on #154). An ET_DYN base is USER_PIE_BASE plus up to
 * USER_PIE_ASLR_PAGES - 1 pages (18 bits, L3), and the whole image ends at or
 * below USER_PIE_TOP. [USER_PIE_TOP, USER_IMAGE_TOP) is left for P3's
 * interpreter. */
#define USER_IMAGE_TOP      0x8600000000ull
#define USER_PIE_BASE       0x8100000000ull
#define USER_PIE_TOP        0x8400000000ull
#define USER_PIE_ASLR_PAGES 0x40000ull
/* The bounds' relations are static assertions in kernel/exec/elf.c. */

/* ADR-038 Option 3: pages eagerly mapped at the TOP of the stack; everything
 * below is demand-paged. This window exists because vmm_user_range_ok (ADR-022)
 * validates syscall pointers WITHOUT faulting, so a syscall buffer on an
 * untouched stack page would be rejected with -EFAULT.
 *
 * MEASURED, not guessed (ADR-038 Step 1-A, N=10 per gate per arm):
 *   Arm A (eager):     30/30 pass.  Arm B (map 1 page only): 0/30 pass.
 *   [stkdepth] fired on all 30 Arm-B runs: deepest not-present off=16384 = 4 pages.
 * W = 8 = the measured 4 pages doubled, as margin for syscall paths the three
 * co-gates do not exercise. Cost is 8 frames per process against the 2048 the
 * eager map used — the recovered-frame win is essentially unchanged. */
#define USER_STACK_EAGER_PAGES 8ull

/* ADR-038: resolve a not-present ring-3 fault inside the stack range by mapping
 * a zeroed page. Returns 0 if handled, -1 if the caller must treat it as a real
 * fault (out of range, or OOM). The guard page at [BOT-PAGE, BOT) is BELOW
 * USER_STACK_BOT and therefore never satisfied here — that is what keeps it a
 * guard rather than decoration. */
/* DDR-1189 A1 P1-3: the stack is [stack_top - USER_STACK_SIZE, stack_top). */
/* The current thread's stack top (mm.c); USER_STACK_TOP when it has no mm. */
uint64_t mm_cur_stack_top(void);
int vmm_stack_fault(uint64_t cr3, uint64_t fault_va, uint64_t stack_top);

/* Free a per-process address space: its private user page tables and the PML4.
 * The shared kernel entries are left intact. */
void vmm_destroy_address_space(uint64_t pml4_phys);

/* Validate a user range against the page tables rooted at `cr3` WITHOUT touching
 * the user memory: returns 1 iff every page spanned by [vaddr, vaddr+len) is
 * present, user-accessible, inside the user range, and (when `writable`) RW;
 * else 0. Never allocates and never faults — the foundation of copyin/copyout
 * (ADR-022). User mappings are 4 KiB; a huge-page (PS) entry on the path is
 * treated as not-walkable (fail-closed). */
int vmm_user_range_ok(uint64_t cr3, uint64_t vaddr, uint64_t len, int writable);

/* DDR-1031: change the permissions of an already-mapped USER range, keeping each
 * page's frame. Two-pass: the whole range is validated before anything is
 * mutated, so a partly-unmapped range changes nothing.
 *
 * `flags` carries VMM_RW and VMM_NX only; VMM_USER and PTE_PRESENT are implied.
 * PTE_SW_COW, PTE_SW_SHARED and the cache attributes are PRESERVED -- rebuilding
 * a PTE as `frame | flags` would clear them, which breaks DDR-1003's shared-frame
 * invariant and makes vmm_cow_fault return early so the page is never copied.
 *
 * Returns 0, -1 if any page in the range is absent or not user-accessible, or
 * -2 if VMM_RW was asked for on a PTE_SW_COW page (see DDR-1031 §3b: the
 * hardware RO bit IS the copy trigger, so granting write there would let one
 * process write a frame another still shares, with no copy and no fault).
 *
 * DDR-1202 (#112): -2 also when VMM_RW is asked for on a read-only
 * PTE_SW_SHARED view (the vDSO page and the like). A read-only PRIVATE page
 * whose frame someone else still holds (shared as-is by fork) is given its own
 * copy before write is added; -3 if that copy cannot be allocated, with no
 * permission changed. PTE_SW_SHMEM pages are never copied. */
int vmm_protect_range(uint64_t pml4_phys, uint64_t va, uint64_t len, uint64_t flags);

/* DDR-1177: unmap npages at va in the ACTIVE AS `pml4_phys`, shoot down every
 * other CPU running it, and only then free page-table nodes and pass each leaf
 * frame to free_fn (may be NULL when the caller frees the frames itself). */
void vmm_unmap_range_flush(uint64_t pml4_phys, uint64_t va, uint64_t npages,
                           void (*free_fn)(uint64_t phys));

/* Resolve a virtual address to its mapped physical page base in the tables rooted
 * at `cr3` (4 KiB leaf), or 0 if not present. Used by sys_munmap to find the
 * frame to free after clearing the PTE. */
uint64_t vmm_resolve(uint64_t cr3, uint64_t virt);
/* DDR-1178 A4.4: the hardware dirty bit (bit 6) of a user leaf PTE. See
 * vmm.c. Returns 1 dirty, 0 clean, -1 when no user page is mapped there. */
#define VMM_DIRTY        0x40ull
#define VMM_DIRTY_TEST   0
#define VMM_DIRTY_CLEAR  1
#define VMM_DIRTY_SET    2
int vmm_dirty_op(uint64_t cr3, uint64_t virt, int op);
/* DDR-1181 A1.2: the whole leaf PTE (flags included) for `virt`, or 0. */
uint64_t vmm_resolve_pte(uint64_t cr3, uint64_t virt);
/* DDR-1190 A6.8: as vmm_resolve_pte, but a 2 MiB PS leaf too; *span = its size. */
uint64_t vmm_resolve_leaf(uint64_t cr3, uint64_t virt, uint64_t *span);
