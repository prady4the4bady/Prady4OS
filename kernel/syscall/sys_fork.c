/* kernel/syscall/sys_fork.c — sys_fork: duplicate the calling process (5b slice 8).
 *
 * Copy-on-write fork (IMP-D; supersedes the copy-all-pages baseline). The child
 * shares the parent's user pages copy-on-write plus copies of the capability
 * table and fd table; it resumes at the
 * instruction after the fork SYSCALL with RAX == 0 (delivered by the child's
 * enter_user_mode launch — see §1 CONFIRMED ARCHITECTURAL FACT / sched.c), while
 * the parent returns the child's pid through the normal SYSRET path.
 *
 * The child's resume point is the caller's user RIP/RSP captured at SYSCALL entry
 * (syscall_user_rip / syscall_user_rsp). Since 5e the child resumes with the
 * parent's FULL register set — the callee-saved snapshot (RBX/RBP/R12-R15 +
 * RFLAGS, also captured at syscall entry) plus RAX=0 — via signal_sigreturn, so
 * non-inlined code in the child keeps a valid RBP/RBX/R12-R15 (sched.c builds the
 * frame in sched_create_user_clone). Caller-saved regs are 0: the syscall ABI
 * lets the parent's post-`syscall` code not depend on them.
 */
#include "sys_fork.h"
#include "sched.h"
#include "mm.h"           /* DDR-1181 */
#include "rgroup.h"       /* DDR-1225 §13.3 */
#include "vmm_cow.h"
#include "vmm.h"
#include "swap.h"         /* DDR-1190 A1.6 */
#include "syscall.h"      /* syscall_register, syscall_user_rip/rsp */
#include "errno.h"
#include "../aether/aether.h"  /* DDR-1258 */

static long sys_fork(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a1; (void)a2; (void)a3; (void)a4;        /* fork takes no user args */
    struct tcb *parent = current_thread;

    /* DDR-838: bound agent self-replication. -EAGAIN, not -EPERM: the caller is
     * permitted to fork and has hit a resource ceiling, and -EPERM would send an
     * agent author hunting for a capability grant that does not exist. */
    if (parent->agent_depth >= SPAWN_DEPTH_MAX)
        return -EAGAIN;
    /* DDR-1171: a child would share the root mount without the log, so a fork
     * would be an escape from rollback. Refused, not tracked. */
    if (parent->rb_log)
        return -EPERM;
    sched_start_wait();              /* DDR-1238 */

    /* DDR-1181 §3.3: the copy walks and re-protects the parent's page tables,
     * which a sibling thread could be changing; it holds the mm lock. The
     * clone copies the parent's mapping table (vma[], mmap_next), which is the
     * other half of the same state, so the lock is held across it too: a
     * sibling's mmap/munmap between the two would leave the child's page
     * tables and mapping table disagreeing (DDR-1181 §4.4 R1). */
    mm_lock(parent);
    /* DDR-1225 §13.3: the child is charged for everything its parent has, now;
     * nobody can know which of the shared pages will be written. */
    struct rgroup *g = rg_of(parent);
    uint64_t pages = parent->mm->pages;
    if (rg_mem_charge(g, pages) < 0) {           /* B13 */
        mm_unlock(parent);
        return -ENOMEM;
    }
    int fam = aether_family_add(parent, parent->mm->mem_used);         /* DDR-1258 */
    if (fam < 0) {
        mm_unlock(parent);
        rg_mem_uncharge(g, pages);
        return fam;
    }
    /* DDR-1190 A1.6: the walk below skips not-present leaves, so every
     * swapped-out page comes back in first, under the same hold. */
    int sw = swap_in_all_locked(parent->mm);
    uint64_t child_cr3 = sw < 0 ? 0 : vmm_fork_address_space_cow(parent->cr3);
    if (!child_cr3) {
        aether_family_undo(parent, parent->mm->mem_used);
        mm_unlock(parent);
        rg_mem_uncharge(g, pages);
        return sw < 0 && sw != -ENOMEM ? -EFAULT : -ENOMEM;
    }

    /* DDR-1212: the parent's own copy of its entry registers, taken before
     * the waits above; the per-CPU slots may belong to another thread now. */
    struct tcb *child = sched_create_user_clone(parent, child_cr3, &parent->fork_snap);
    if (!child)
        aether_family_undo(parent, parent->mm->mem_used);
    mm_unlock(parent);
    if (!child) {
        vmm_destroy_address_space(child_cr3);
        rg_mem_uncharge(g, pages);
        return -ENOMEM;                            /* clone/cap/fd dup failed */
    }
    /* The child may have run and been reaped by now: its number was stored
     * here before it could start (DDR-1225 §7.2). */
    return (long)parent->ns_child;                 /* parent: child pid; child: 0 via launch */
}

void sys_fork_register(void) {
    syscall_register(SYS_FORK, sys_fork);
}
