/* kernel/syscall/sys_checkpoint.c — agent checkpoint/resume (DDR-837, NSI 84/85).
 *
 * Both CAP_SOVEREIGN. Freezing an agent is a denial of service against it, and
 * resuming one undoes a freeze the operator may have applied deliberately —
 * neither belongs to CAP_AGENT. An agent able to resume itself makes the freeze
 * advisory; one able to freeze its peers can silence the agents that would
 * report on it.
 *
 * The target blocks ITSELF at its next syscall boundary (see syscall_dispatch).
 * Setting THREAD_BLOCKED from this CPU would race the scheduler for a thread
 * that may be RUNNING on another CPU mid-kernel-work. See DDR-837.
 */
#include "syscall.h"
#include "sched.h"
#include "errno.h"
#include "cap.h"
#include "aether.h"

/* ring-3 ABI: (pid) */
static long sys_checkpoint_agent(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    if (!current_thread->is_sovereign) {
        aether_audit(current_thread->pid, 0, 0, AR_CAP_DENIED);
        return -EPERM;
    }
    uint32_t pid = (uint32_t)a1;
    if (pid == 0 || pid == 1)
        return -EINVAL;                  /* freezing init wedges the machine */
    if (pid == sched_ns_out(current_thread->pid))
        return -EINVAL;                  /* would block inside this very call */

    /* DDR-1157: find + set the flag inside one g_sched_lock critical section.
     * sched_find_pid returns a raw pointer the reaper can free before we touch
     * it (a UAF on SMP); sched_checkpoint_pid holds the lock across both. */
    uint32_t gpid = 0;                   /* DDR-1225: the log keeps global numbers */
    int rc = sched_checkpoint_pid(pid, &gpid);
    if (rc != 0)
        return rc;                       /* -ESRCH, distinct from -EPERM */

    aether_audit(current_thread->pid, gpid, 0, AR_AGENT_CHECKPOINT);
    return 0;
}

/* ring-3 ABI: (pid) */
static long sys_resume_agent(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    if (!current_thread->is_sovereign) {
        aether_audit(current_thread->pid, 0, 0, AR_CAP_DENIED);
        return -EPERM;
    }
    uint32_t pid = (uint32_t)a1;
    if (pid == 0)
        return -EINVAL;

    /* DDR-1157: find + clear + conditional unblock inside one g_sched_lock
     * critical section (sched_resume_pid). The flag is cleared BEFORE the
     * unblock (else the target wakes, reaches its next syscall, still sees
     * checkpointed=1 and blocks again — a resume that silently does nothing),
     * and the whole thing is under the lock so the reaper cannot free the
     * target between the lookup and the unblock. */
    uint32_t gpid = 0;
    int rc = sched_resume_pid(pid, &gpid);
    if (rc != 0)
        return rc;

    aether_audit(current_thread->pid, gpid, 0, AR_AGENT_RESUME);
    return 0;
}

void sys_checkpoint_register(void) {
    syscall_register(SYS_CHECKPOINT_AGENT, sys_checkpoint_agent);  /* NSI 84 */
    syscall_register(SYS_RESUME_AGENT,     sys_resume_agent);      /* NSI 85 */
}
