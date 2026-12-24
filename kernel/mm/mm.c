/* kernel/mm/mm.c — refcounted user address space (DDR-1181 §3.1). */
#include "mm.h"
#include "vmm.h"
#include "kheap.h"
#include "string.h"
#include "shm.h"
#include "spinlock.h"
#include "rgroup.h"
#include "errno.h"

/* DDR-1190 A2.3: every mm from mm_create to its destroying mm_put. The lock
 * covers the links, the hand and the count; it is never held across a sleep. */
static spinlock_t  g_mm_ring_lock;
static struct mm  *g_mm_ring;            /* any member; NULL = empty */
static struct mm  *g_mm_hand;            /* the clock hand; NULL = start at g_mm_ring */
static unsigned    g_mm_ring_n;

static void ring_link(struct mm *mm) {
    uint64_t fl = spin_lock_irqsave(&g_mm_ring_lock);
    if (!g_mm_ring) {
        mm->rc_next = mm->rc_prev = mm;
        g_mm_ring = mm;
    } else {
        mm->rc_next = g_mm_ring;
        mm->rc_prev = g_mm_ring->rc_prev;
        g_mm_ring->rc_prev->rc_next = mm;
        g_mm_ring->rc_prev = mm;
    }
    g_mm_ring_n++;
    spin_unlock_irqrestore(&g_mm_ring_lock, fl);
}

static void ring_unlink(struct mm *mm) {
    uint64_t fl = spin_lock_irqsave(&g_mm_ring_lock);
    struct mm *nx = (mm->rc_next == mm) ? 0 : mm->rc_next;
    mm->rc_prev->rc_next = mm->rc_next;
    mm->rc_next->rc_prev = mm->rc_prev;
    if (g_mm_ring == mm) g_mm_ring = nx;
    if (g_mm_hand == mm) g_mm_hand = nx;  /* never left pointing at freed memory */
    mm->rc_next = mm->rc_prev = 0;
    g_mm_ring_n--;
    spin_unlock_irqrestore(&g_mm_ring_lock, fl);
}

/* A reference only while the count is still above 0 (get-unless-zero). */
static int get_live(struct mm *mm) {
    uint32_t r = __atomic_load_n(&mm->refs, __ATOMIC_ACQUIRE);
    while (r) {
        if (__atomic_compare_exchange_n(&mm->refs, &r, r + 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    }
    return 0;
}

struct mm *mm_ring_next(void) {
    struct mm *got = 0;
    uint64_t fl = spin_lock_irqsave(&g_mm_ring_lock);
    struct mm *p = g_mm_hand ? g_mm_hand->rc_next : g_mm_ring;
    for (unsigned i = 0; p && i < g_mm_ring_n; i++, p = p->rc_next) {
        if (get_live(p)) {
            got = p;
            g_mm_hand = p;
            break;
        }
    }
    spin_unlock_irqrestore(&g_mm_ring_lock, fl);
    return got;
}

unsigned mm_ring_count(void) {
    return __atomic_load_n(&g_mm_ring_n, __ATOMIC_RELAXED);
}

/* DDR-1190 A4.3/A4.4: the mms with a soft limit. */
static uint32_t g_wset_n;

struct mm *mm_ring_next_limited(struct mm *prev) {
    struct mm *got = 0;
    uint64_t fl = spin_lock_irqsave(&g_mm_ring_lock);
    /* `prev` holds a reference, so it is still on the ring. */
    struct mm *p = prev ? prev->rc_next : g_mm_ring;
    for (unsigned i = 0; p && i < g_mm_ring_n; i++, p = p->rc_next) {
        if (prev && p == g_mm_ring)
            break;                          /* one turn from the ring's head */
        if (__atomic_load_n(&p->wset_high, __ATOMIC_RELAXED) && get_live(p)) {
            got = p;
            break;
        }
    }
    spin_unlock_irqrestore(&g_mm_ring_lock, fl);
    return got;
}

void mm_wset_set(struct mm *mm, uint64_t pages) {
    uint64_t old = __atomic_exchange_n(&mm->wset_high, pages, __ATOMIC_RELEASE);
    if (!old && pages)
        __atomic_add_fetch(&g_wset_n, 1, __ATOMIC_ACQ_REL);
    else if (old && !pages)
        __atomic_sub_fetch(&g_wset_n, 1, __ATOMIC_ACQ_REL);
}

unsigned mm_wset_count(void) {
    return __atomic_load_n(&g_wset_n, __ATOMIC_ACQUIRE);
}

struct mm *mm_create(uint64_t cr3) {
    struct mm *mm = (struct mm *)kmalloc(sizeof *mm);
    if (!mm)
        return 0;
    memset(mm, 0, sizeof *mm);      /* kmalloc does not zero (CLAUDE.md rule 11) */
    mm->cr3       = cr3;
    mm->mmap_next = VMM_MMAP_BASE;
    mm->mmap_base = VMM_MMAP_BASE;  /* DDR-1189 A1 P1-1: the fixed layout until */
    mm->stack_top = USER_STACK_TOP; /* elf_build_image's draw is stored here    */
    mm->refs      = 1;
    mm->tcbs      = 1;
    mm->live      = 1;
    mm->grp       = rg_inherit();   /* DDR-1225 P5a: the creator's */
    ring_link(mm);                  /* DDR-1190 A2.3 */
    return mm;
}

void mm_get(struct mm *mm) {
    __atomic_add_fetch(&mm->refs, 1, __ATOMIC_ACQ_REL);
}

void mm_put(struct mm *mm) {
    if (!mm)
        return;
    if (__atomic_sub_fetch(&mm->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    /* DDR-1190 A2.3: off the ring first. From here on reclaim cannot take a
     * reference (the count is 0), and after this it cannot find the mm. */
    ring_unlink(mm);
    if (mm->wset_high)
        __atomic_sub_fetch(&g_wset_n, 1, __ATOMIC_ACQ_REL);   /* A4.4 */
    shm_writeback_vmas(mm);            /* DDR-1178 A4.4: dirty file pages first */
    shm_release_vmas(mm);              /* DDR-1178 A2.2: exit is a detach */
    if (mm->cr3)
        vmm_destroy_address_space(mm->cr3);
    struct rgroup *g = mm->grp;
    uint64_t pages = mm->pages;
    kfree(mm);
    rg_mem_uncharge(g, pages);         /* DDR-1225 P5b; B14 */
    rg_put(g);                         /* DDR-1225 P5a */
}

void mm_attach(struct mm *mm) {
    __atomic_add_fetch(&mm->tcbs, 1, __ATOMIC_ACQ_REL);
    mm_get(mm);
}

void mm_detach(struct mm *mm) {
    if (!mm)
        return;
    __atomic_sub_fetch(&mm->tcbs, 1, __ATOMIC_ACQ_REL);
    mm_put(mm);
}

int mm_charge(struct mm *mm, uint64_t pages) {
    if (!mm)
        return 0;
    if (rg_mem_charge(mm->grp, pages) < 0)
        return -ENOMEM;
    mm->pages += pages;
    return 0;
}

void mm_uncharge(struct mm *mm, uint64_t pages) {
    if (!mm)
        return;
    mm->pages -= pages;
    rg_mem_uncharge(mm->grp, pages);
}

/* DDR-1189 A1 P1-3: for readers below the scheduler (vmm.c's [stkdepth]
 * diagnostic). A kernel thread, or a CPU before the scheduler runs, has no mm:
 * the fixed top then, which no user stack address can be confused with. */
uint64_t mm_cur_stack_top(void) {
    struct tcb *t = current_thread;
    return (t && t->mm) ? t->mm->stack_top : USER_STACK_TOP;
}
