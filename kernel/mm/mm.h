/* kernel/mm/mm.h — a user address space as a refcounted object (DDR-1181 §3.1).
 * ===========================================================================
 * Before DDR-1181 the address-space state (page-table root, the anonymous-mmap
 * region table, the mmap bump pointer and the AETHER memory charge) lived in
 * struct tcb, and the page tables were destroyed when that one tcb was reaped.
 * Threads that share an address space (C1.4 P1c) need that state in ONE place
 * with a lifetime of its own, so it moves here.
 *
 * Every user tcb holds exactly one reference in t->mm; kernel threads hold
 * none (t->mm == NULL). tcb->cr3 stays as a cached copy of mm->cr3 -- the
 * context switch, tlb_shoot and the uaccess paths read it -- and the two are
 * written together (sys_exec, elf_load, the fork clone).
 *
 * The reference is dropped where the page tables used to be destroyed: the
 * wait4 reap and the orphan reaper. mm_put destroys the page tables and frees
 * the object when the last reference goes.
 * ===========================================================================
 */
#pragma once
#include <stdint.h>
#include "sched.h"          /* struct vm_area, VM_AREA_MAX */
#include "kmutex.h"         /* DDR-1181 §3.3: the mm lock */

struct rgroup;

struct mm {
    uint64_t       cr3;                 /* page-table root; 0 = none           */
    struct vm_area vma[VM_AREA_MAX];    /* anonymous mmap regions (5b)         */
    uint64_t       mmap_next;           /* bump pointer for addr==NULL mmaps   */
    uint64_t       mmap_base;           /* DDR-1189 A1 P1-1: where mmap_next starts */
    uint64_t       stack_top;           /* DDR-1189 A1 P1-1: the stack is
                                         * [stack_top - USER_STACK_SIZE, stack_top) */
    uint64_t       mem_limit;           /* L6: 0 -> AETHER_MEM_DEFAULT          */
    uint64_t       mem_used;            /* charged by mmap growth (agents)     */
    uint32_t       refs;                /* threads attached, and reclaim while it
                                         * works on this mm (atomic)           */
    uint32_t       tcbs;                /* DDR-1230: threads attached, exited ones
                                         * until their reap; not reclaim (atomic) */
    uint32_t       live;                /* DDR-1181 P1c: threads not yet exited */
    uint32_t       group_set;           /* 1 once the process exit status is fixed */
    int            group_status;        /* what wait4 reports for the process  */
    uint32_t       exited;              /* DDR-1181 §4.7: exit complete, reapable */
    uint32_t       uaccess_active;      /* DDR-1190 A1.10: user-copy pins held on
                                         * this address space; reclaim skips it
                                         * while nonzero (atomic) */
    struct kmutex  lock;                /* DDR-1181 §3.3: held by every mutation
                                         * of this address space (zeroed = free) */
    struct mm     *rc_next, *rc_prev;   /* DDR-1190 A2.3: the reclaim ring
                                         * (g_mm_ring_lock); linked by mm_create,
                                         * unlinked by the destroying mm_put */
    uint64_t       rc_cursor;           /* A2.3: the clock's VA in this mm;
                                         * read and written under `lock` */
    uint32_t       rc_hold;             /* A2.2: >0 while a multi-page swap-in
                                         * walk runs; reclaim skips the mm (atomic) */
    uint64_t       wset_high;           /* DDR-1190 A4.4: soft limit, pages; 0 =
                                         * none. Set by mm_wset_set (atomic) */
    uint32_t       wset_owed;           /* DDR-1190 A4.10: 1 when reclaim's first
                                         * phase could not lock this over-limit
                                         * mm; its own thread repays (atomic) */
    struct rgroup *grp;                 /* DDR-1225 P5a: NULL = in no group. Set
                                         * by mm_create or once by SYS_RGROUP; it
                                         * holds a reference (atomic) */
    uint64_t       pages;               /* DDR-1225 §13.1: what this address space
                                         * is charged for, in a group or not.
                                         * Changed under `lock` */
};

/* Take/release the current thread's mm lock. A kernel thread has no mm and
 * nothing to lock, so both are no-ops for it. */
static inline void mm_lock(struct tcb *t)   { if (t->mm) kmutex_lock(&t->mm->lock); }
static inline void mm_unlock(struct tcb *t) { if (t->mm) kmutex_unlock(&t->mm->lock); }

/* A new mm owning `cr3` (may be 0), one reference, empty region table and the
 * mmap arena at VMM_MMAP_BASE. NULL on allocation failure; the caller still
 * owns cr3 in that case. */
struct mm *mm_create(uint64_t cr3);

/* Take / drop a reference. The last mm_put destroys mm->cr3 (if any) and
 * frees the object. mm_put(NULL) is a no-op (kernel threads). */
void mm_get(struct mm *mm);
void mm_put(struct mm *mm);

/* DDR-1230: a thread joins / is reaped. The reference, counted as a thread as
 * well: execve refuses while a second one is attached. mm_create's reference is
 * the first thread's. mm_detach(NULL) is a no-op. */
void mm_attach(struct mm *mm);
void mm_detach(struct mm *mm);

/* DDR-1225 §13.1: this address space takes more pages, and its group pays. 0,
 * or -ENOMEM and nothing changed. Charge first, then allocate; free first, then
 * give back. The caller holds mm->lock. NULL (a kernel thread) is a no-op. */
int  mm_charge(struct mm *mm, uint64_t pages);
void mm_uncharge(struct mm *mm, uint64_t pages);
/* DDR-1230 §3.1: (met << 32) | waited, since boot (kernel/syscall/sys_exec.c). */
uint64_t exec_overlaps(void);

/* DDR-1190 A2.3: the clock hand over every live address space. Returns the
 * mm after the hand with a reference taken (drop it with mm_put), and moves
 * the hand to it. A mm whose count has reached 0 is being destroyed and is
 * never returned. NULL when the ring holds no such mm. */
struct mm *mm_ring_next(void);
unsigned   mm_ring_count(void);           /* mms on the ring, for one full turn */

/* DDR-1190 A4.3: the next mm after `prev` (NULL: the first) that has a soft
 * limit, with a reference taken. The clock hand does not move. The caller
 * still holds its reference on `prev`. NULL after one turn of the ring. */
struct mm *mm_ring_next_limited(struct mm *prev);

/* DDR-1190 A4.4: set the soft limit (pages, 0 = none). The caller holds
 * mm->lock, or the mm is not shared yet (fork). mm_wset_count() is the
 * number of mms with a limit; reclaim skips its first phase when it is 0. */
void       mm_wset_set(struct mm *mm, uint64_t pages);
unsigned   mm_wset_count(void);
