/* kernel/syscall/sys_mmap.c — anonymous mmap baseline (Phase 5b slice 6, ADR-022).
 *
 * Scope: MAP_PRIVATE only, RW+NX pages in the user mmap arena, either
 * MAP_ANONYMOUS or file-backed. PROT_EXEC is rejected (W^X — executable code
 * arrives via the ELF loader, not mmap). MAP_SHARED, MAP_FIXED replace
 * semantics, partial munmap, demand paging, msync and mremap are deferred
 * (see ADR-022 / docs/build_status.md).
 * DDR-1189 A3: PROT_EXEC from a read-only file (P3a-1, L1) and MAP_FIXED over
 * the caller's own private mappings (P3a-2, mmap_fixed_range) are now accepted.
 *
 * DDR-1112: file-backed MAP_PRIVATE is implemented and is EAGER — the frame is
 * filled from the file BEFORE it is mapped, so no page-fault path is involved.
 * Four facts make that small, each measured rather than assumed:
 *   (a) vfs_read is already pread-style (vfs.h: explicit `off`, and struct
 *       vfs_file carries NO cursor — the seek position is fd_entry.off, one
 *       layer up), so filling a page DOES NOT MOVE THE CALLER'S FILE POSITION,
 *       which is a side effect POSIX mmap must not have. Do not "simplify" the
 *       read below to use e->off; smoke-sysmmap's cursor arm exists to catch it.
 *   (b) ptnode_alloc returns a kernel-usable pointer into the identity-mapped
 *       low 1 GiB, so the kernel writes the frame directly — copyout,
 *       vmm_user_range_ok and SMAP are not on this path at all.
 *   (c) the capability comes from the fd (e->cap), so a mapping inherits
 *       exactly the read right the open established; nothing is minted here.
 *   (d) NO struct vm_area change is needed: MAP_PRIVATE has no write-back, so
 *       the pages are ptnode_alloc'd and freed identically to anonymous ones
 *       and munmap need not know where the bytes came from. Dirty tracking and
 *       msync are MAP_SHARED's problem, and msync has no subject under PRIVATE.
 * DDR-1178 A4 (P4): file-backed MAP_SHARED is now accepted (file_shared_map,
 * below); the P1 note that follows is history.
 * DDR-1178 P1: MAP_SHARED|MAP_ANONYMOUS is accepted (shared across fork via
 * PTE_SW_SHMEM). File-backed MAP_SHARED stays refused: it needs write-back and
 * a shared page cache (DDR-1178 P4, owner decisions D4/D5).
 *
 * DDR-877 (item 19): this is now the real POSIX six-argument mmap. The 4-arg
 * form was worse than incomplete — a caller passing fd and offset had them
 * silently discarded and got anonymous zero pages back, i.e. "map this file"
 * succeeded and returned something else entirely. THAT IS ALSO WHY THE GATE
 * ASSERTS THE FILE'S OWN BYTES rather than merely that the call succeeded: a
 * build that accepted the fd and handed back zero pages would pass the weaker
 * arm and reintroduce exactly this defect.
 *
 * DDR-877 (item 19): this is now the real POSIX six-argument mmap. The 4-arg
 * form was worse than incomplete — a caller passing fd and offset had them
 * silently discarded and got anonymous zero pages back, i.e. "map this file"
 * succeeded and returned something else entirely. fd and offset are now read
 * and REJECTED when they ask for something this implementation does not do.
 *
 * Pages are ptnode_alloc'd (like the ELF loader) so vmm_destroy_address_space
 * reclaims any still-mapped region when the process is reaped.
 */
#include "sys_mmap.h"
#include "syscall.h"
#include "sched.h"
#include "mm.h"           /* DDR-1181 */
#include "vmm.h"
#include "kheap.h"     /* ptnode_alloc / ptnode_free */
#include "pmm.h"       /* PAGE_SIZE */
#include "errno.h"
#include "aether.h"    /* per-agent memory cap (Layer 6, ADR-026) */
#include "fd.h"        /* DDR-1112: fd_get / struct fd_entry (file-backed) */
#include "vfs.h"       /* DDR-1112: vfs_read — pread-style, takes an offset */
#include "shm.h"       /* DDR-1178 A2: SysV segment objects */
#include "cap.h"
#include "swap.h"     /* DDR-1190 A2.2: swap_frame_alloc */
#include "string.h"   /* DDR-1190 A6.2: memset of a huge block */
#include "textcache.h" /* DDR-1189 A6.2: shared text frames */
#include "rgroup.h"    /* DDR-1225 §13: the caller's group pays for memory */
#include "mac.h"       /* DDR-1225 P6a: access profiles */
#include "vdso_page.h"   /* DDR-1267: ktime_mono_ns */

#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_EXEC   0x4

#define MAP_SHARED     0x01
#define MAP_PRIVATE    0x02
#define MAP_FIXED      0x10
#define MAP_ANONYMOUS  0x20
#define MAP_HUGETLB    0x40000                   /* DDR-1190 A6.2 (Linux value) */

static struct vm_area *vma_find(struct tcb *t, uint64_t base) {
    for (int i = 0; i < VM_AREA_MAX; i++)
        if (t->mm->vma[i].npages && t->mm->vma[i].base == base)
            return &t->mm->vma[i];
    return 0;
}

static struct vm_area *vma_free_slot(struct tcb *t) {
    for (int i = 0; i < VM_AREA_MAX; i++)
        if (t->mm->vma[i].npages == 0) {
            t->mm->vma[i].huge = 0;              /* DDR-1190 A6.2 point 7 */
            return &t->mm->vma[i];
        }
    return 0;
}

/* DDR-1190 A6.3: 1 when [addr, end) touches a MAP_HUGETLB area. */
static int vma_huge_overlaps(struct tcb *t, uint64_t addr, uint64_t end) {
    for (int i = 0; i < VM_AREA_MAX; i++) {
        struct vm_area *v = &t->mm->vma[i];
        if (v->npages && v->huge && addr < v->base + v->npages * PAGE_SIZE && v->base < end)
            return 1;
    }
    return 0;
}

static int vma_overlaps(struct tcb *t, uint64_t base, uint64_t npages) {
    uint64_t end = base + npages * PAGE_SIZE;
    for (int i = 0; i < VM_AREA_MAX; i++) {
        if (!t->mm->vma[i].npages)
            continue;
        uint64_t b = t->mm->vma[i].base;
        uint64_t e = b + t->mm->vma[i].npages * PAGE_SIZE;
        if (base < e && b < end)
            return 1;
    }
    return 0;
}

/* DDR-1267: every page is filled at once, so this many can never be had. */
static int mmap_never_fits(uint64_t npages) {
    return npages > pmm_total_page_count() + swap_disk_pages();
}

static void unmap_free_frame(uint64_t ph) {
    ptnode_free((void *)(uintptr_t)ph);
}

/* Unmap + free `npages` starting at `base` in `cr3`'s address space (active AS
 * == cr3 during a syscall). DDR-1177 §3.4: the frames are freed only AFTER the
 * cross-CPU shootdown has been acked -- freeing first was the use-after-free
 * of DDR-1177 §1 once two CPUs can run one AS. */
static void unmap_range(uint64_t cr3, uint64_t base, uint64_t npages) {
    vmm_unmap_range_flush(cr3, base, npages, unmap_free_frame);
}

/* The mapping's base: the arena bump pointer for addr 0, else the page-aligned
 * hint; inside the arena and overlapping no region (no silent replace). */
static int mmap_pick_base(struct tcb *t, uint64_t addr, uint64_t npages, uint64_t *out) {
    uint64_t base;
    if (addr == 0) {
        base = t->mm->mmap_next;                     /* kernel-chosen (bump) */
    } else {
        if (addr & (PAGE_SIZE - 1))
            return -EINVAL;                      /* hint must be page-aligned */
        base = addr;
    }
    /* DDR-1196: bound base first, then the pages against the room left, so
     * no sum can wrap. `base + npages * PAGE_SIZE` wrapped for a hint near
     * 2^64 and passed, mapping a user page in the shared kernel half. */
    if (base < VMM_MMAP_BASE || base > VMM_MMAP_TOP ||
        npages > (VMM_MMAP_TOP - base) / PAGE_SIZE)
        return -EINVAL;                          /* outside the mmap arena */
    if (vma_overlaps(t, base, npages))
        return -EINVAL;                          /* no silent replace (baseline) */
    *out = base;
    return 0;
}

/* DDR-1189 A3 P3a-2: classify a MAP_FIXED range [addr, addr + npages pages).
 * 0: wholly unmapped arena space (the hint path maps it, as before P3a-2);
 * 1: wholly inside the caller's own PRIVATE areas, so its pages are replaced;
 * -EINVAL: anything else -- partly unmapped, a shm or file-shared area, an
 * anonymous MAP_SHARED page, or outside the arena (an image PT_LOAD, the stack,
 * the interpreter), so MAP_FIXED never replaces what this mmap did not map. */
static int mmap_fixed_range(struct tcb *t, uint64_t addr, uint64_t npages) {
    if (addr == 0 || (addr & (PAGE_SIZE - 1)))
        return -EINVAL;
    if (addr < VMM_MMAP_BASE || addr > VMM_MMAP_TOP ||
        npages > (VMM_MMAP_TOP - addr) / PAGE_SIZE)
        return -EINVAL;                          /* DDR-1196 order: no wrap */
    if (!vma_overlaps(t, addr, npages))
        return 0;
    uint64_t end = addr + npages * PAGE_SIZE;
    if (vma_huge_overlaps(t, addr, end))
        return -EINVAL;                          /* DDR-1190 A6.3 (M24g) */
    uint64_t cur = addr;
    while (cur < end) {                          /* each step passes one area */
        struct vm_area *v = 0;
        for (int i = 0; i < VM_AREA_MAX; i++) {
            struct vm_area *w = &t->mm->vma[i];
            if (w->npages && cur >= w->base && cur - w->base < w->npages * PAGE_SIZE) {
                v = w;
                break;
            }
        }
        if (!v)
            return -EINVAL;                      /* a gap */
        cur = v->base + v->npages * PAGE_SIZE;
    }
    /* Every shared page -- anonymous MAP_SHARED, SysV, shm_open and file
     * MAP_SHARED alike -- is mapped PTE_SW_SHMEM, so one per-page test refuses
     * them all (a shared area is never left with an absent page). */
    for (uint64_t va = addr; va < end; va += PAGE_SIZE)
        if (vmm_resolve_pte(t->cr3, va) & PTE_SW_SHMEM)
            return -EINVAL;
    return 1;
}

/* Map pages [first, first + npages) of shm object `obj` at `base`, one
 * pmm_incref per frame (this mapping's reference). 0, or -ENOMEM with the
 * partial range unmapped; the caller owns the attach either way. */
static int map_obj_pages(struct tcb *t, int obj, uint32_t first, uint32_t npages,
                         uint64_t base, uint64_t pflags) {
    for (uint32_t i = 0; i < npages; i++) {
        uint64_t f = shm_obj_frame(obj, first + i);
        pmm_incref(f);
        if (vmm_map_in(t->cr3, base + (uint64_t)i * PAGE_SIZE, f, pflags) != 0) {
            ptnode_free((void *)(uintptr_t)f);
            unmap_range(t->cr3, base, i);
            return -ENOMEM;
        }
    }
    return 0;
}

/* DDR-1225 §14.3 class 5: 1 when the caller's profile refuses this object. */
static int shm_foreign(int obj) {
    unsigned p = mac_prof(current_thread->cred);
    if (!p || shm_obj_prof(obj) == p)
        return 0;
    mac_denied(p, MAC_SHM);
    return 1;
}

/* DDR-1178 A3.2: mmap(MAP_SHARED) of an FD_SHM fd is an attach of pages
 * off/4096 .. of the object, with the mmap address rules. */
static long shm_fd_map(struct tcb *t, int obj, uint64_t addr, uint64_t len, int prot,
                       long a_off) {
    if (shm_foreign(obj))                        /* K19: 0 && */
        return -EACCES;
    if (a_off < 0 || ((uint64_t)a_off & (PAGE_SIZE - 1)))
        return -EINVAL;
    uint64_t npages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t first = (uint64_t)a_off / PAGE_SIZE;
    uint64_t base;
    int rc = mmap_pick_base(t, addr, npages, &base);
    if (rc < 0)
        return rc;
    if (shm_attach_begin(obj) < 0)
        return -EINVAL;                          /* not sized yet */
    if (first + npages > shm_obj_npages(obj)) {
        shm_detach(obj);
        return -EINVAL;                          /* past the object's size */
    }
    struct vm_area *v = vma_free_slot(t);
    if (!v) {
        shm_detach(obj);
        return -ENOMEM;
    }
    uint64_t pflags = VMM_USER | VMM_NX | PTE_SW_SHMEM | ((prot & PROT_WRITE) ? VMM_RW : 0);
    if (map_obj_pages(t, obj, (uint32_t)first, (uint32_t)npages, base, pflags) != 0) {
        shm_detach(obj);
        return -ENOMEM;
    }
    v->base = base;
    v->npages = npages;
    v->shm = obj + 1;
    v->shm_ro = 0;                               /* the fd is O_RDWR (A3.1) */
    v->x_ok = 0;                                 /* DDR-1189 A3: never executable */
    v->pgoff = (uint32_t)first;
    v->wcap = 0;                                 /* nothing to write back */
    if (addr == 0)
        t->mm->mmap_next = base + npages * PAGE_SIZE;
    return (long)base;
}

/* DDR-1178 Amendment 4 (P4): mmap(MAP_SHARED) of an FD_VFS fd attaches the
 * file's FILE object, so every shared mapping of the file shares its frames.
 * The area records the fd's capability (D4) for write-back. */
#define OF_ACCMODE  3
#define OF_WRONLY   1
#define OF_RDWR     2

/* May pages of this file become executable? Only from a descriptor for reading
 * only (DDR-1189 L1), and in a profile only when the file was opened in it with
 * the right to run it (DDR-1225 §14.5). Never from a USB stick (DDR-1235 U5). */
static int fd_xok(const struct fd_entry *fe) {
    unsigned p = mac_prof(current_thread->cred);
    return (fe->flags & OF_ACCMODE) == 0 && (!p || fe->ofd->xprof == p) &&
           !vfs_on_stick(fe->ofd->file);                                    /* UF12 */
}
static long file_shared_map(struct tcb *t, struct fd_entry *fe, uint64_t addr,
                            uint64_t len, int prot, long a_off) {
    if (!fe->ofd)
        return -ENODEV;
    int acc = fe->flags & OF_ACCMODE;
    if (acc == OF_WRONLY)
        return -EACCES;                          /* a mapping reads the file */
    uint64_t ident;
    if (vfs_ident(fe->ofd->file, &ident) != 0)
        return -ENODEV;                          /* the fs cannot name the file */
    /* Write-capable: an O_RDWR fd on a filesystem that overwrites in place
     * (D5). The check reads the stored open mode; DDR-1182 enforces it for
     * write(2) as well. */
    int wok = acc == OF_RDWR && vfs_shared_write(fe->ofd->file->mnt) &&
              vfs_write_authorized(fe->cap);   /* A4.8: once, as the mapper */
    if ((prot & PROT_WRITE) && !wok)
        return -EACCES;
    if (a_off < 0 || ((uint64_t)a_off & (PAGE_SIZE - 1)))
        return -EINVAL;
    uint64_t size = fe->ofd->file->size;
    if (size == 0)
        return -EINVAL;
    uint64_t fpages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (fpages > SHM_MAX_PAGES)
        return -EFBIG;
    uint64_t npages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t first = (uint64_t)a_off / PAGE_SIZE;
    if (first + npages > fpages)
        return -EINVAL;                          /* past the end of the file */
    uint64_t base;
    int rc = mmap_pick_base(t, addr, npages, &base);
    if (rc < 0)
        return rc;
    struct vm_area *v = vma_free_slot(t);
    if (!v)
        return -ENOMEM;
    /* ADR-032: a writable area prepays the write-back of all its pages, so
     * write-back at munmap, exec and release (which may run in another
     * thread) is never charged again (A4.2). */
    int pre = wok ? vfs_write_prepay(npages * PAGE_SIZE) : 0;
    if (pre < 0)
        return pre;
    int obj = shm_file_attach(fe->ofd->file, ident, fe->cap);
    if (obj < 0)
        return obj;
    if (first + npages > shm_obj_npages(obj)) {
        shm_detach(obj);                         /* the live object is shorter */
        return -EINVAL;
    }
    uint64_t pflags = VMM_USER | VMM_NX | PTE_SW_SHMEM | ((prot & PROT_WRITE) ? VMM_RW : 0);
    if (map_obj_pages(t, obj, (uint32_t)first, (uint32_t)npages, base, pflags) != 0) {
        shm_detach(obj);
        return -ENOMEM;
    }
    v->base = base;
    v->npages = npages;
    v->shm = obj + 1;
    v->shm_ro = !wok;                            /* mprotect may not add write */
    v->x_ok = 0;                                 /* DDR-1189 A3: never executable */
    v->pgoff = (uint32_t)first;
    v->wcap = wok ? (uint64_t)fe->cap : 0;
    if (addr == 0)
        t->mm->mmap_next = base + npages * PAGE_SIZE;
    return (long)base;
}

/* DDR-1189 A3 P3a-2: replace the pages of [addr, addr + npages pages), which
 * mmap_fixed_range proved lie in the caller's private areas. L1 first: every
 * area the range touches loses x_ok unless this mapping could have set it, so
 * a page written through a replacement can never be made executable (arm M4).
 * Then one unmap of the
 * whole range (one shootdown, frames freed after the ack, DDR-1177), then each
 * page is filled and mapped as in the plain path. On -ENOMEM or -EIO the pages
 * not yet mapped stay absent inside their area: the range's contents are then
 * unspecified, as POSIX allows for a failed MAP_FIXED; munmap still frees it.
 * (A writable mapping is never xok, so clearing x_ok covers "written through a
 * replacement" too.) DDR-1189 A4: when xok, each area the range covers whole
 * gets x_ok, once every page is refilled: all its pages are then fresh from a
 * read-only file and were never writable (arm M8). */
static long fixed_replace(struct tcb *t, struct fd_entry *fe, uint64_t addr,
                          uint64_t npages, int prot, long a_off, int priv) {
    uint64_t end = addr + npages * PAGE_SIZE;
    int xok = priv && fe && fd_xok(fe) && !(prot & PROT_WRITE);
    for (int i = 0; i < VM_AREA_MAX; i++) {
        struct vm_area *v = &t->mm->vma[i];
        if (!v->npages || addr >= v->base + v->npages * PAGE_SIZE || v->base >= end)
            continue;
        if (!xok)
            v->x_ok = 0;
    }
    uint64_t pflags = VMM_USER;
    if (!(prot & PROT_EXEC))
        pflags |= VMM_NX;
    if (prot & PROT_WRITE)
        pflags |= VMM_RW;
    /* DDR-1189 A6.2 (call site 3): an x_ok replacement maps the text cache's
     * frames; a refused read right fails before anything is unmapped. */
    struct tc_ref tr;
    int use_tc = 0;
    if (xok) {
        int trc = tc_open(fe->cap, fe->ofd->file, t->mm, &tr);
        if (trc == -EIO)
            return -EIO;
        use_tc = trc == 0;
    }
    unmap_range(t->cr3, addr, npages);
    uint64_t since = ktime_mono_ns();
    for (uint64_t i = 0; i < npages; i++) {
        if (sched_breathe(&since))               /* DDR-1267 */
            return -EINTR;
        uint64_t pgi = ((uint64_t)a_off / PAGE_SIZE) + i;
        void *frame = (use_tc && pgi < tr.npages)
                      ? (void *)(uintptr_t)tc_page(&tr, (uint32_t)pgi) : 0;
        if (!frame) {
            frame = swap_frame_alloc(t->mm);     /* zeroed: the EOF tail is POSIX; A2.2 */
            if (!frame)
                return -ENOMEM;
            if (fe) {
                int n = vfs_read(fe->cap, fe->ofd->file, (uint64_t)a_off + i * PAGE_SIZE,
                                 frame, (uint32_t)PAGE_SIZE);
                if (n < 0) {
                    ptnode_free(frame);
                    return -EIO;
                }
            }
        }
        if (vmm_map_in(t->cr3, addr + i * PAGE_SIZE, (uint64_t)(uintptr_t)frame, pflags) != 0) {
            ptnode_free(frame);
            return -ENOMEM;
        }
    }
    if (xok)
        for (int i = 0; i < VM_AREA_MAX; i++) {
            struct vm_area *v = &t->mm->vma[i];
            if (v->npages && v->base >= addr && v->base + v->npages * PAGE_SIZE <= end)
                v->x_ok = 1;
        }
    return (long)addr;
}

/* DDR-1190 A6.2: MAP_HUGETLB. Private anonymous only, never executable, no
 * MAP_FIXED; a hint is ignored. Backed now by order-9 blocks, one PS leaf per
 * 2 MiB; any failure unmaps what was mapped and is -ENOMEM (no 4 KiB fallback). */
static long mmap_huge(struct tcb *t, uint64_t len, int prot, int flags, long a_fd, long a_off) {
    if (!(flags & MAP_PRIVATE) || !(flags & MAP_ANONYMOUS) || (flags & MAP_FIXED) ||
        a_fd != -1 || a_off != 0 || (prot & PROT_EXEC))
        return -EINVAL;
    uint64_t nh = (len + VMM_HUGE_MASK) / VMM_HUGE_SIZE;
    if (mmap_never_fits(nh * (VMM_HUGE_SIZE / PAGE_SIZE)))
        return -ENOMEM;
    uint64_t hint = (t->mm->mmap_next + VMM_HUGE_MASK) & ~VMM_HUGE_MASK;
    uint64_t base;
    if (mmap_pick_base(t, hint, nh * (VMM_HUGE_SIZE / PAGE_SIZE), &base) < 0)
        return -ENOMEM;
    struct vm_area *v = vma_free_slot(t);
    if (!v)
        return -ENOMEM;
    uint64_t cost = rg_area_pages(nh * (VMM_HUGE_SIZE / PAGE_SIZE));   /* B4 */
    if (mm_charge(t->mm, cost) < 0)
        return -ENOMEM;
    if (aether_mem_charge(t, nh * VMM_HUGE_SIZE) < 0) {
        mm_unlock(t);                            /* DDR-1181: never exit holding it */
        sched_exit(137);                         /* AGENT_OOM_KILLED; never returns */
    }
    uint64_t hf = VMM_USER | VMM_NX | ((prot & PROT_WRITE) ? VMM_RW : 0);
    uint64_t since = ktime_mono_ns();
    for (uint64_t i = 0; i < nh; i++) {
        int killed = sched_breathe(&since);      /* DDR-1267 */
        uint64_t blk = killed ? 0 : pmm_alloc_pages(9);
        if (blk && !(blk & VMM_HUGE_MASK))
            memset((void *)(uintptr_t)blk, 0, (size_t)VMM_HUGE_SIZE);
        if (!blk || (blk & VMM_HUGE_MASK) ||
            vmm_map_huge_in(t->cr3, base + i * VMM_HUGE_SIZE, blk, hf) != 0) {
            if (blk)
                pmm_free_pages(blk, 9);
            while (i--)
                vmm_unmap_huge(t->cr3, base + i * VMM_HUGE_SIZE);
            aether_mem_uncharge(t, nh * VMM_HUGE_SIZE);
            mm_uncharge(t->mm, cost);
            return -ENOMEM;
        }
    }
    v->base   = base;
    v->npages = nh * (VMM_HUGE_SIZE / PAGE_SIZE);
    v->x_ok   = 0;
    v->huge   = 1;
    t->mm->mmap_next = base + nh * VMM_HUGE_SIZE;
    return (long)base;
}

static long sys_mmap_locked(long a_addr, long a_len, long a_prot, long a_flags,
                     long a_fd, long a_off) {
    struct tcb *t = current_thread;
    uint64_t addr = (uint64_t)a_addr;
    uint64_t len  = (uint64_t)a_len;
    int prot  = (int)a_prot;
    int flags = (int)a_flags;

    /* CodeRabbit 4443548860: bound len BEFORE any path rounds it to pages. A
     * len within a page of 2^64 wraps (len + PAGE_SIZE - 1) / PAGE_SIZE to 0,
     * and a 0-page area holding a shm attach is a free slot to every VMA walker,
     * so the attach is never detached and the segment slot leaks. No mapping
     * can exceed the arena anyway; mmap_pick_base answers -EINVAL for that. */
    if (len == 0 || len > VMM_MMAP_TOP - VMM_MMAP_BASE)
        return -EINVAL;
    /* DDR-1178: MAP_SHARED is anonymous (P1), a shm_open object (P3) or a
     * file (P4, below). */
    int shared = (flags & MAP_SHARED) != 0;
    if (shared && (flags & MAP_PRIVATE))
        return -EINVAL;                         /* POSIX: exactly one of the two */
    /* DDR-1189 A3 P3a-2 (CodeRabbit on #158): MAP_FIXED takes the address
     * literally, so it is checked before any path that reads it as a hint;
     * the shared-fd dispatch below would otherwise place addr 0 anywhere. */
    if ((flags & MAP_FIXED) && (addr == 0 || (addr & (PAGE_SIZE - 1))))
        return -EINVAL;
    /* DDR-1189 A3 P3a-1 (L1): an executable mapping comes only from a file
     * opened read-only, MAP_PRIVATE, and never writable. An anonymous or
     * MAP_SHARED request keeps -EINVAL, as before (shmtest D and systest pin
     * it); a file-backed private request that L1 refuses is -EACCES. */
    if (prot & PROT_EXEC) {
        /* MAP_SHARED|MAP_PRIVATE was refused above, so "not MAP_PRIVATE"
         * covers MAP_SHARED and neither flag alike (F2, F6). */
        if (!(flags & MAP_PRIVATE) || a_fd == -1 || (flags & MAP_ANONYMOUS))
            return -EINVAL;
        if (prot & PROT_WRITE)
            return -EACCES;                     /* W^X */
    }
    if (flags & MAP_HUGETLB)                    /* DDR-1190 A6.2 (M24) */
        return mmap_huge(t, len, prot, flags, a_fd, a_off);
    if (shared && a_fd != -1) {
        /* DDR-1178 A3: a shm_open object; A4: a file. */
        struct fd_entry *se = fd_get(t, (int)a_fd);
        if (!se || (se->kind != FD_SHM && se->kind != FD_VFS) || (flags & MAP_ANONYMOUS))
            return -EINVAL;
        if (sched_agent_limits(t))
            return -EPERM;                      /* A2.2, as shmat */
        /* DDR-1225 §13.3: the page tables only. The object's pages are paid
         * for once, by whoever made it. */
        uint64_t tables = rg_table_pages((len + PAGE_SIZE - 1) / PAGE_SIZE);
        if (mm_charge(t->mm, tables) < 0)
            return -ENOMEM;
        long r = se->kind == FD_VFS ? file_shared_map(t, se, addr, len, prot, a_off)
                                    : shm_fd_map(t, se->mnt, addr, len, prot, a_off);
        if (r < 0)
            mm_uncharge(t->mm, tables);
        return r;
    }

    /* fd == -1 is POSIX's anonymous form and takes the original path VERBATIM,
     * so every existing caller and every green smoke-sysmmap arm is untouched
     * by construction (the DDR-1032 shape). Note that some libcs pass fd == 0
     * for an anonymous map, which is a real open descriptor (stdin); that is
     * NOT absorbed — it is now a genuine request to map stdin and is answered
     * on its merits below, which for a console fd is -ENODEV. */
    struct fd_entry *fe = 0;
    if (a_fd == -1) {
        if (!(flags & MAP_ANONYMOUS))
            return -EINVAL;                     /* no fd and not anonymous */
        if (a_off != 0)
            return -EINVAL;                     /* offset meaningless for anon */
    } else {
        /* DDR-1112: file-backed MAP_PRIVATE. */
        if (flags & MAP_ANONYMOUS)
            return -EINVAL;                     /* an fd AND "anonymous" is a
                                                 * contradiction; absorbing it
                                                 * silently is DDR-877's defect */
        fe = fd_get(t, (int)a_fd);
        if (!fe || fe->kind == FD_NONE)
            return -EBADF;
        if (fe->kind == FD_SHM)
            return -EINVAL;                     /* DDR-1178 A3.2: no private copy */
        if (fe->kind != FD_VFS || !fe->ofd)
            return -ENODEV;                     /* a pipe or the console has no
                                                 * byte at an offset. Distinct
                                                 * from -EBADF on purpose, per
                                                 * DDR-1080: the return value
                                                 * should name its own family */
        if (!fd_can_read(fe))
            return -EACCES;                     /* DDR-1182: the fill reads the
                                                 * file, so an O_WRONLY fd may
                                                 * not be mapped (POSIX) */
        if ((prot & PROT_EXEC) && !fd_xok(fe)) {        /* K9: L1's half only */
            if ((fe->flags & OF_ACCMODE) == 0 && !vfs_on_stick(fe->ofd->file))
                mac_denied(mac_prof(t->cred), MAC_RUN);
            return -EACCES;                     /* L1: only a read-only fd */
        }
        if (a_off < 0 || ((uint64_t)a_off & (PAGE_SIZE - 1)))
            return -EINVAL;                     /* POSIX requires a page-aligned
                                                 * offset — and after this the
                                                 * arithmetic below is PROVABLY
                                                 * aligned, so the invariant is
                                                 * visible in the code rather
                                                 * than argued in a comment */
    }

    uint64_t npages = (len + PAGE_SIZE - 1) / PAGE_SIZE;

    /* DDR-1189 A3 P3a-2: MAP_FIXED over the caller's own private areas
     * replaces their pages in place; the areas keep their extent, so munmap
     * still takes each whole. Wholly unmapped space falls through to the hint
     * path below. */
    if (flags & MAP_FIXED) {
        int fr = mmap_fixed_range(t, addr, npages);
        if (fr < 0)
            return fr;
        if (fr == 1) {
            if (shared)
                return -EINVAL;                  /* never a shared replacement */
            return fixed_replace(t, fe, addr, npages, prot, a_off,
                                 (flags & MAP_PRIVATE) != 0);
        }
    }

    /* DDR-1189 A6.2 (call site 2): a mapping that may become executable maps
     * the text cache's frames for the file's pages; a refused read right is
     * -EIO, as the copy's first read would be. Any other miss copies. */
    struct tc_ref tr;
    int use_tc = 0;
    if ((flags & MAP_PRIVATE) && fe && fd_xok(fe) && !(prot & PROT_WRITE)) {
        int trc = tc_open(fe->cap, fe->ofd->file, t->mm, &tr);
        if (trc == -EIO)
            return -EIO;
        use_tc = trc == 0;                       /* D9: never */
    }

    uint64_t base;
    int brc = mmap_pick_base(t, addr, npages, &base);
    if (brc < 0)
        return brc;

    struct vm_area *v = vma_free_slot(t);
    if (!v)
        return -ENOMEM;                          /* too many regions */

    uint64_t cost = rg_area_pages(npages);       /* DDR-1225 §13.3 */
    if (mm_charge(t->mm, cost) < 0)              /* B1: 0 && */
        return -ENOMEM;

    /* AETHER memory cap (ADR-026 D5): charge this growth against the agent's
     * 128 MiB hard cap; an over-cap agent is cleanly killed, never a panic. */
    if (aether_mem_charge(t, npages * PAGE_SIZE) < 0) {
        mm_unlock(t);                            /* DDR-1181: never exit holding it */
        sched_exit(137);                         /* AGENT_OOM_KILLED; never returns */
    }

    if (mmap_never_fits(npages)) {
        aether_mem_uncharge(t, npages * PAGE_SIZE);
        mm_uncharge(t->mm, cost);
        return -ENOMEM;
    }

    uint64_t pflags = VMM_USER;
    if (!(prot & PROT_EXEC))
        pflags |= VMM_NX;                        /* L1: only a read-only file maps X */
    if (prot & PROT_WRITE)
        pflags |= VMM_RW;
    if (shared)
        pflags |= PTE_SW_SHMEM;                  /* DDR-1178: fork shares, not COWs */

    long rc = -ENOMEM;
    uint64_t i, since = ktime_mono_ns();
    for (i = 0; i < npages; i++) {
        if (sched_breathe(&since)) {             /* DDR-1267: killed */
            rc = -EINTR;
            goto undo;
        }
        uint64_t pgi = ((uint64_t)a_off / PAGE_SIZE) + i;
        void *frame = (use_tc && pgi < tr.npages)
                      ? (void *)(uintptr_t)tc_page(&tr, (uint32_t)pgi) : 0;
        int from_tc = frame != 0;                /* A6.2: never written, never RW */
        if (!from_tc)
            frame = swap_frame_alloc(t->mm);     /* zeroed; A2.2: reclaims on failure */
        if (!frame)
            goto undo;
        /* DDR-1112: fill the frame from the file BEFORE mapping it. The frame is
         * kernel-writable here (header (b)), so this is a plain kernel memcpy
         * target and no user-pointer machinery is involved.
         *
         * THE EOF TAIL IS FREE AND IS EXACTLY POSIX: ptnode_alloc zeroed the
         * page, and a short read at or past end-of-file simply leaves the
         * remainder zero — which is what POSIX says the bytes beyond the file's
         * end must read as. So the correct behaviour falls out of doing nothing,
         * and only a NEGATIVE return needs a branch. */
        if (fe && !from_tc) {
            int n = vfs_read(fe->cap, fe->ofd->file,
                             (uint64_t)a_off + i * PAGE_SIZE,
                             frame, (uint32_t)PAGE_SIZE);
            if (n < 0) {
                ptnode_free(frame);
                rc = -EIO;
                goto undo;
            }
        }
        if (vmm_map_in(t->cr3, base + i * PAGE_SIZE, (uint64_t)(uintptr_t)frame, pflags) != 0) {
            ptnode_free(frame);
            goto undo;
        }
    }

    v->base   = base;
    v->npages = npages;
    /* DDR-1189 A3 P3a-1: a private mapping of a read-only fd, not writable,
     * may be executable now or later; anything writable never can be. */
    v->x_ok   = ((flags & MAP_PRIVATE) && fe && fd_xok(fe) &&       /* K10: as K9 */
                 !(prot & PROT_WRITE)) ? 1 : 0;      /* L1: MAP_PRIVATE (F6) */
    if (addr == 0)
        t->mm->mmap_next = base + npages * PAGE_SIZE;
    return (long)base;

undo:
    unmap_range(t->cr3, base, i);
    aether_mem_uncharge(t, npages * PAGE_SIZE);  /* DDR-1225 §13.5: it never was */
    mm_uncharge(t->mm, cost);
    return rc;
}

static long sys_munmap_locked(long a_addr, long a_len, long a3, long a4, long a5, long a6) {
    (void)a_len; (void)a3; (void)a4; (void)a5; (void)a6;  /* whole-region unmap */
    struct tcb *t = current_thread;
    struct vm_area *v = vma_find(t, (uint64_t)a_addr);
    if (!v)
        return -EINVAL;
    /* DDR-1178 A4.4: a writable FILE area writes its dirty pages back first,
     * while they are still mapped. */
    if (v->shm && v->wcap)
        shm_vma_writeback(t->cr3, v, v->base, v->base + v->npages * PAGE_SIZE,
                          SHM_WB_RELEASE);
    if (v->huge) {                   /* DDR-1190 A6.3: unmap_range skips PS (M24d) */
        for (uint64_t o = 0; o < v->npages * PAGE_SIZE; o += VMM_HUGE_SIZE)
            vmm_unmap_huge(t->cr3, v->base + o);
        v->huge = 0;
    } else {
        unmap_range(t->cr3, v->base, v->npages);
    }
    if (v->shm) {
        shm_detach(v->shm - 1);      /* DDR-1178 A2.2: munmap is a detach */
        v->shm = 0;
        v->shm_ro = 0;
        v->pgoff = 0;
        v->wcap = 0;
        mm_uncharge(t->mm, rg_table_pages(v->npages));
    } else {
        aether_mem_uncharge(t, v->npages * PAGE_SIZE);
        mm_uncharge(t->mm, rg_area_pages(v->npages));            /* B3 */
    }
    v->base = 0;
    v->npages = 0;
    v->x_ok = 0;
    return 0;
}

/* DDR-1031: SYS_MPROTECT (NSI 97) -- change an existing user mapping's
 * permissions, keeping its frames. The range walk lives in vmm_protect_range;
 * the policy lives here.
 *
 * Three refusals, each with a reason (DDR-1031 §3):
 *   PROT_WRITE|PROT_EXEC  -- W^X is this kernel's posture (DDR-757); a syscall
 *                            that handed ring 3 a W+X page would be a hole
 *                            straight through it.
 *   PROT_WRITE on a COW page -- the hardware RO bit IS the copy trigger, so
 *                            granting write would let this process write a frame
 *                            another still shares, with no copy and no fault.
 *                            Detected in vmm_protect_range, reported as -EACCES.
 *   PROT_WRITE on a read-only kernel view (PTE_SW_SHARED: the vDSO page, the
 *                            metric page) -- the frame is mapped in every
 *                            process. Also -EACCES (DDR-1202).
 *   PROT_NONE             -- making a user page absent collides with the
 *                            demand-paged stack (ADR-038), which faults absent
 *                            user pages IN rather than reporting them. Telling
 *                            the two apart needs a state that does not exist.
 */
/* DDR-1189 A3 P3a-1 (L1): 1 when PROT_EXEC may be set on the page at `va`:
 * it is already executable, or it lies in a vm_area that came from a
 * read-only file and the page was never writable since (PTE_SW_EVERW, per
 * page, DDR-1189 A4). mprotect walks page tables, so image
 * pages, the stack and the heap reach this too; none of those may become
 * executable after being writable. */
static int mprot_exec_ok(struct tcb *t, uint64_t va) {
    uint64_t pte = vmm_resolve_pte(t->cr3, va);
    if ((pte & 1ull) && !(pte & VMM_NX))
        return 1;
    for (int i = 0; i < VM_AREA_MAX; i++) {
        struct vm_area *v = &t->mm->vma[i];
        if (v->npages && va >= v->base && va - v->base < v->npages * PAGE_SIZE)
            return v->x_ok && !(pte & PTE_SW_EVERW);
    }
    return 0;
}

static long sys_mprotect_locked(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    uint64_t addr = (uint64_t)a1;
    uint64_t len  = (uint64_t)a2;
    int prot      = (int)a3;

    if (addr & 0xFFFull)                       /* POSIX: addr must be page-aligned */
        return -EINVAL;
    if (len == 0)
        return 0;
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))
        return -EINVAL;
    if (prot == 0)                             /* PROT_NONE -- see the note above */
        return -EINVAL;
    if ((prot & PROT_WRITE) && (prot & PROT_EXEC))
        return -EACCES;                        /* W^X */

    /* Overflow-safe bound, then the same user-VA window mmap uses. */
    if (addr < VMM_USER_MIN || len > (VMM_USER_MAX - addr))
        return -EINVAL;

    struct tcb *t = current_thread;
    if (!t)
        return -ESRCH;

    /* DDR-1190 A6.3: vmm_protect_range walks 4 KiB leaves only (M24f). */
    if (vma_huge_overlaps(t, addr, addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1))))
        return -EINVAL;

    /* DDR-1178 A2.2: write cannot be added back to a SHM_RDONLY attachment. */
    if (prot & PROT_WRITE) {
        uint64_t end = addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
        for (int i = 0; i < VM_AREA_MAX; i++) {
            struct vm_area *v = &t->mm->vma[i];
            if (v->npages && v->shm_ro &&
                addr < v->base + v->npages * PAGE_SIZE && v->base < end)
                return -EACCES;
        }
    }

    if (prot & PROT_EXEC) {                    /* DDR-1189 A3 P3a-1 (L1) */
        uint64_t end = addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
        for (uint64_t va = addr; va < end; va += PAGE_SIZE)
            if (!mprot_exec_ok(t, va))
                return -EACCES;
    }
    uint64_t flags = 0;
    if (prot & PROT_WRITE) flags |= VMM_RW;
    if (!(prot & PROT_EXEC)) flags |= VMM_NX;   /* readable+non-exec is the default */

    /* DDR-1202 (#112): adding write to a read-only private page that fork
     * shared as-is copies the page first (in vmm_protect_range), so the write
     * cannot reach the other process. */
    int rc = vmm_protect_range(t->cr3, addr, len, flags);
    if (rc == -2)
        return -EACCES;                        /* write asked on a COW page or a kernel view */
    if (rc != 0)
        return -ENOMEM;                        /* a page is absent, or no frame for a copy */
    return 0;                                  /* L1: the write grant set PTE_SW_EVERW */
}

/* ---- DDR-1178 Amendment 2: SysV shared memory (IPC_PRIVATE only) ----------
 * A shmid is a RES_SHM capability in the caller's own table, encoded as
 * (generation << 6) | slot (A2.1): it reaches the segment only from a table
 * that holds it -- the creator's, its threads', and fork children's. */
#define IPC_PRIVATE 0
#define IPC_RMID    0
#define SHM_RDONLY  010000            /* Linux value */
#define SHMID_GEN_MAX (1u << 24)

static cap_t shmid_handle(long id) {
    return ((cap_t)((uint64_t)id >> 6) << 32) | (cap_t)(id & 63);
}

/* The segment object a shmid names in `t`'s table, or -EINVAL. */
static int shmid_obj(struct tcb *t, long id) {
    if (id < 0 || id > 0x7FFFFFFFL)
        return -EINVAL;
    uint64_t res = 0;
    uint32_t rights = 0;
    if (!cap_lookup(t->caps, shmid_handle(id), RES_SHM, &res, &rights))
        return -EINVAL;
    return (int)res;
}

static long sys_shmget_impl(long a_key, long a_size, long a_flags, long a4, long a5, long a6) {
    (void)a_flags; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (sched_agent_limits(t))
        return -EPERM;               /* A2.2: a segment is memory the agent cap does not see */
    if (a_key != IPC_PRIVATE)
        return -EACCES;              /* D1(c): no global namespace */
    if (a_size <= 0 || (uint64_t)a_size > (uint64_t)SHM_MAX_PAGES * PAGE_SIZE)
        return -EINVAL;
    int obj = shm_obj_create((uint32_t)(((uint64_t)a_size + PAGE_SIZE - 1) / PAGE_SIZE));
    if (obj < 0)
        return obj;
    cap_t h = cap_create(t->caps, RES_SHM, (uint64_t)obj, CAP_SHM_R | CAP_SHM_W);
    /* The fresh object has holders == 0 until this capability holds it; if no
     * capability could be minted, one hold/unhold pair reclaims it. */
    if (h == CAP_NULL) {
        shm_hold(obj);
        shm_unhold(obj);
        return -ENOSPC;
    }
    uint64_t gen = (uint64_t)h >> 32;
    if (gen >= SHMID_GEN_MAX) {
        cap_revoke(t->caps, h);      /* unholds: the object is reclaimed */
        return -ENOSPC;
    }
    return (long)((gen << 6) | ((uint64_t)h & 63));
}

static long sys_shmat_locked(long a_id, long a_addr, long a_flags, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (sched_agent_limits(t))
        return -EPERM;
    if (a_addr != 0)
        return -EINVAL;              /* P2: kernel-chosen address only */
    int obj = shmid_obj(t, a_id);
    if (obj < 0)
        return obj;
    if (shm_foreign(obj))            /* K18: 0 && */
        return -EACCES;
    int rc = shm_attach_begin(obj);
    if (rc < 0)
        return rc;                   /* -EIDRM when marked (D2) */
    uint32_t npages = shm_obj_npages(obj);
    uint64_t base = t->mm->mmap_next;
    struct vm_area *v = vma_free_slot(t);
    if (!v || base + (uint64_t)npages * PAGE_SIZE > VMM_MMAP_TOP ||
        vma_overlaps(t, base, npages)) {
        shm_detach(obj);
        return -ENOMEM;
    }
    uint64_t tables = rg_table_pages(npages);    /* DDR-1225 §13.3, as shm_open's */
    if (mm_charge(t->mm, tables) < 0) {
        shm_detach(obj);
        return -ENOMEM;
    }
    int ro = (a_flags & SHM_RDONLY) != 0;
    uint64_t pflags = VMM_USER | VMM_NX | PTE_SW_SHMEM | (ro ? 0 : VMM_RW);
    if (map_obj_pages(t, obj, 0, npages, base, pflags) != 0) {
        shm_detach(obj);
        mm_uncharge(t->mm, tables);
        return -ENOMEM;
    }
    v->base = base;
    v->npages = npages;
    v->shm = obj + 1;
    v->shm_ro = ro;
    v->x_ok = 0;                                 /* DDR-1189 A3: never executable */
    v->pgoff = 0;
    v->wcap = 0;
    t->mm->mmap_next = base + (uint64_t)npages * PAGE_SIZE;
    return (long)base;
}

static long sys_shmdt_locked(long a_addr, long a2, long a3, long a4, long a5, long a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    struct vm_area *v = vma_find(current_thread, (uint64_t)a_addr);
    if (!v || !v->shm)
        return -EINVAL;
    return sys_munmap_locked(a_addr, 0, 0, 0, 0, 0);
}

static long sys_shmctl_impl(long a_id, long a_cmd, long a_buf, long a4, long a5, long a6) {
    (void)a_buf; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (sched_agent_limits(t))
        return -EPERM;
    if (a_cmd != IPC_RMID)
        return -EINVAL;              /* IPC_STAT / IPC_SET: not in P2 */
    int obj = shmid_obj(t, a_id);
    if (obj < 0)
        return obj;
    return shm_mark(obj);
}

/* ---- DDR-1178 Amendment 3: POSIX shm_open(SHM_ANON) ----------------------
 * D1(c): no names. The fd is the only way to reach the object, and it reaches
 * other processes only through fork (fd_clone takes a hold). */
#define SHM_ANON      1L             /* FreeBSD's (const char *)1 */
#define SHMO_ACCMODE  3
#define SHMO_RDWR     2
#define SHMO_CREAT    0x40
#define SHMO_EXCL     0x80

static long sys_shm_open_impl(long a_name, long a_oflag, long a_mode, long a4, long a5, long a6) {
    (void)a_mode; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (sched_agent_limits(t))
        return -EPERM;               /* A2.2: memory the agent cap does not see */
    if (a_name != SHM_ANON)
        return -EACCES;              /* D1(c); the pointer is never read */
    if ((a_oflag & SHMO_ACCMODE) != SHMO_RDWR ||
        (a_oflag & ~(long)(SHMO_ACCMODE | SHMO_CREAT | SHMO_EXCL)))
        return -EINVAL;
    int fd = fd_alloc(t);
    if (fd < 0)
        return -EMFILE;
    int obj = shm_obj_reserve();     /* held once: by this entry */
    if (obj < 0)
        return obj;
    struct fd_entry *e = &t->fdt.e[fd];
    e->kind  = FD_SHM;
    e->mnt   = obj;
    e->off   = 0;
    e->ofd   = 0;
    e->pipe  = 0;
    e->epoll = 0;
    e->cap   = 0;
    e->flags = SHMO_RDWR;
    return fd;
}

/* ---- DDR-1178 Amendment 4: SYS_MSYNC -------------------------------------
 * Writes back the dirty pages of [addr, addr+len) of one mapping. MS_ASYNC and
 * MS_SYNC both write before returning; MS_INVALIDATE is not supported (A4.6:
 * no page cache to re-read from). Nothing to write is success. */
#define MS_ASYNC       1
#define MS_INVALIDATE  2
#define MS_SYNC        4

static long sys_msync_locked(long a_addr, long a_len, long a_flags, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    uint64_t addr = (uint64_t)a_addr;
    if (a_flags & ~(long)(MS_ASYNC | MS_INVALIDATE | MS_SYNC))
        return -EINVAL;
    if (a_flags & MS_INVALIDATE)
        return -EINVAL;
    if (!(a_flags & MS_ASYNC) == !(a_flags & MS_SYNC))
        return -EINVAL;                          /* POSIX: exactly one */
    if (addr & (PAGE_SIZE - 1) || a_len < 0)
        return -EINVAL;
    uint64_t len = ((uint64_t)a_len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (len == 0)
        len = PAGE_SIZE;                         /* the page at addr must be mapped */
    if (addr > VMM_MMAP_TOP || len > VMM_MMAP_TOP - addr)
        return -ENOMEM;
    struct tcb *t = current_thread;
    for (int i = 0; i < VM_AREA_MAX; i++) {
        struct vm_area *v = &t->mm->vma[i];
        if (!v->npages)
            continue;
        uint64_t end = v->base + v->npages * PAGE_SIZE;
        if (addr >= v->base && addr + len <= end)
            return shm_vma_writeback(t->cr3, v, addr, addr + len, SHM_WB_MSYNC);
    }
    return -ENOMEM;                              /* POSIX: not one mapping */
}

/* ---- DDR-1190 Amendment 5 (P4a): mlock / munlock --------------------------
 * A lock is PTE_SW_LOCKED on each leaf (A5.2); evict_one refuses it. The
 * locked count is a walk, run here only. No mlockall, MCL_FUTURE or mlock2. */
#define MLOCK_MAX_PAGES 16u                      /* 64 KiB, no override (A5.3 point 4) */

/* A5.3 points 1-2: [addr, addr + len rounded up) inside one private area.
 * DDR-1190 A6.7: *huge is set when that area is a MAP_HUGETLB one. */
static long mlock_range(struct tcb *t, long a_addr, long a_len, uint64_t *lo, uint64_t *hi,
                        int *huge) {
    *huge = 0;
    uint64_t addr = (uint64_t)a_addr, len = (uint64_t)a_len;
    if ((addr & 0xFFFull) || len == 0 || len > VMM_MMAP_TOP)
        return -EINVAL;
    uint64_t end = addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
    if (end < addr || addr < VMM_MMAP_BASE || end > VMM_MMAP_TOP)
        return -ENOMEM;
    for (int i = 0; i < VM_AREA_MAX; i++) {
        struct vm_area *v = &t->mm->vma[i];
        if (v->npages && addr >= v->base && end <= v->base + v->npages * PAGE_SIZE) {
            /* A5.3 point 2: anonymous MAP_SHARED leaves shm at 0 and marks
             * its leaves instead; shared pages are never swapped, so every
             * one is a present leaf the walk counts. */
            if (v->shm || swap_leaf_count_locked(t->mm, addr, end, PTE_SW_SHMEM))
                return -ENOMEM;                  /* M8f; shared: never evicted (V2) */
            *lo = addr;
            *hi = end;
            *huge = v->huge != 0;
            return 0;
        }
    }
    return -ENOMEM;                              /* not one mapping */
}

static long sys_mlock_locked(struct tcb *t, long a_addr, long a_len) {
    uint64_t lo, hi;
    int huge;
    long r = mlock_range(t, a_addr, a_len, &lo, &hi, &huge);
    if (r)
        return r;
    if (sched_agent_limits(t))
        return -EPERM;                           /* V5 */
    if (huge)
        return 0;                                /* A6.7: never reclaimed, not counted (M24i) */
    uint64_t pages = (hi - lo) / PAGE_SIZE;
    uint64_t have = swap_leaf_count_locked(t->mm, VMM_MMAP_BASE, VMM_MMAP_TOP, PTE_SW_LOCKED);
    uint64_t here = swap_leaf_count_locked(t->mm, lo, hi, PTE_SW_LOCKED);
    if (have + pages - here > MLOCK_MAX_PAGES)
        return -ENOMEM;                          /* M8b */
    r = swap_fault_in_locked(t->mm, lo, hi);     /* A5.3 point 5: no SIGKILL */
    if (r < 0)
        return r;
    return swap_leaf_mark_locked(t->mm, lo, hi, PTE_SW_LOCKED, 1);
}

static long sys_munlock_locked(struct tcb *t, long a_addr, long a_len) {
    uint64_t lo, hi;
    int huge;
    long r = mlock_range(t, a_addr, a_len, &lo, &hi, &huge);
    if (r)
        return r;
    if (huge)
        return 0;                                /* A6.7: nothing was marked */
    return swap_leaf_mark_locked(t->mm, lo, hi, PTE_SW_LOCKED, 0);   /* M8c */
}

/* DDR-1181 §3.3: every change to the address space holds the mm lock. The
 * bodies above are unchanged; they run with it held. */
static long sys_mmap(long a1, long a2, long a3, long a4, long a5, long a6) {
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_mmap_locked(a1, a2, a3, a4, a5, a6);
    mm_unlock(t);
    return rc;
}

static long sys_munmap(long a1, long a2, long a3, long a4, long a5, long a6) {
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_munmap_locked(a1, a2, a3, a4, a5, a6);
    mm_unlock(t);
    return rc;
}

static long sys_mprotect(long a1, long a2, long a3, long a4, long a5, long a6) {
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_mprotect_locked(a1, a2, a3, a4, a5, a6);
    mm_unlock(t);
    return rc;
}

static long sys_msync(long a1, long a2, long a3, long a4, long a5, long a6) {
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_msync_locked(a1, a2, a3, a4, a5, a6);
    mm_unlock(t);
    return rc;
}

static long sys_shmat(long a1, long a2, long a3, long a4, long a5, long a6) {
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_shmat_locked(a1, a2, a3, a4, a5, a6);
    mm_unlock(t);
    return rc;
}

static long sys_shmdt(long a1, long a2, long a3, long a4, long a5, long a6) {
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_shmdt_locked(a1, a2, a3, a4, a5, a6);
    mm_unlock(t);
    return rc;
}

static long sys_mlock(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_mlock_locked(t, a1, a2);
    mm_unlock(t);
    return rc;
}

static long sys_munlock(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_munlock_locked(t, a1, a2);
    mm_unlock(t);
    return rc;
}

void sys_mmap_register(void) {
    syscall_register(SYS_MMAP,     sys_mmap);
    syscall_register(SYS_MUNMAP,   sys_munmap);
    syscall_register(SYS_MPROTECT, sys_mprotect);   /* DDR-1031 */
    syscall_register(SYS_SHMGET,   sys_shmget_impl);    /* DDR-1178 A2 */
    syscall_register(SYS_SHMAT,    sys_shmat);
    syscall_register(SYS_SHMDT,    sys_shmdt);
    syscall_register(SYS_SHMCTL,   sys_shmctl_impl);
    syscall_register(SYS_SHM_OPEN, sys_shm_open_impl);  /* DDR-1178 A3 */
    syscall_register(SYS_MSYNC,    sys_msync);          /* DDR-1178 A4 */
    syscall_register(SYS_MLOCK,    sys_mlock);          /* DDR-1190 A5 */
    syscall_register(SYS_MUNLOCK,  sys_munlock);
}
