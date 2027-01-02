/* kernel/sched.h — NEXUS round-robin scheduler + thread control block (2c).
 *
 * Minimal preemptive multitasking: a circular ready ring of kernel threads,
 * each with its own stack, switched by the PIT tick when its quantum expires.
 * The 3-lane adaptive scheduler (NAS) from the Layer-2 board layers on later.
 */
#pragma once
#include "arch_ops.h"
#include <stdint.h>
#include "cap.h"
#include "fd.h"
#include "regs.h"
#include "spinlock.h"
#include "lockdep.h"   /* DDR-1209: struct ld_held (LOCKDEP=1 only) */
#include "signal.h"   /* DDR-1174: struct sig_rec */

typedef void (*thread_fn)(void *);

/* Default per-thread filesystem write budget (bytes). Caps how much a single
 * thread can write through the VFS so a buggy/hostile consumer cannot exhaust
 * the block device. Generous for tools, far below any real disk. */
/* ADR-032: token-bucket rate limit (replaced ADR-015's lifetime cap). The bucket
 * caps a burst / idle accumulation; it refills per timer tick, so a thread's
 * LIFETIME writes are unbounded but its RATE is capped (anti-flood). */
#define FS_WRITE_BURST_MAX       (1u << 20)  /* 1 MiB bucket cap */
#define FS_WRITE_REFILL_PER_TICK (256u << 10) /* 256 KiB/tick @100Hz = 25 MiB/s   */
#define FS_WRITE_BUDGET_DEFAULT  FS_WRITE_BURST_MAX  /* initial full bucket */
#define SPAWN_DEPTH_MAX          3u  /* DDR-838: deepest agent-lineage generation */

enum thread_state {
    THREAD_READY = 0,
    THREAD_RUNNING = 1,
    THREAD_DONE = 2,           /* finished kernel thread (no AS to reclaim)     */
    THREAD_BLOCKED = 3,
    THREAD_ZOMBIE = 4          /* exited user proc awaiting wait4/reaper (5b-9) */
};

/* Anonymous mmap region tracking (5b, ADR-022). A fixed table per process;
 * npages == 0 marks a free slot. Lets sys_munmap find + free a region and
 * (later) a reaper reclaim everything an exited process mapped. */
#define VM_AREA_MAX 64
struct vm_area {
    uint64_t base;     /* page-aligned start in the user mmap arena */
    uint64_t npages;   /* length in pages; 0 = free slot            */
    int32_t  shm;      /* DDR-1178 A2.2: attached segment object + 1; 0 = none */
    int32_t  shm_ro;   /* 1 if attached SHM_RDONLY (mprotect may not add write) */
    uint32_t pgoff;    /* DDR-1178 A4.3: first object page this area maps    */
    uint16_t x_ok;     /* DDR-1189 A3 P3a-1 (L1): mapped from a read-only fd,
                        * MAP_PRIVATE, so it may be executable. The write
                        * history is per page, PTE_SW_EVERW (A4).            */
    uint16_t huge;     /* DDR-1190 A6.2: MAP_HUGETLB, 2 MiB PS leaves; cleared by
                        * vma_free_slot on every reuse                       */
    uint64_t wcap;    /* DDR-1178 A4.3 (D4): the fd's cap_t, captured at mmap,
                        * for write-back of a FILE object; 0 = read-only area */
};

/* DDR-872: 4096 covers x87+SSE (512), AVX (576), and the full AVX-512
 * component set (~2688) with margin. Asserted against CPUID.0xD at boot. */
#define FPU_STATE_MAX 4096u

struct mm;                     /* DDR-1181: kernel/mm/mm.h */

/* DDR-1212: the user registers fork's child resumes with, as syscall_entry.asm
 * saved them. */
/* struct usnap is in arch_regs.h (DDR-1260 P4). */

/* DDR-1170, DDR-1258: what an agent has used of its limits. The budget is set by
 * SYS_SPAWN_TASK before the first run; 0 = no limit on that axis. */
struct agent_acct {
    uint64_t win_start;         /* g_ticks when the rate window opened             */
    uint32_t win_n;             /* system calls in it                              */
    uint32_t tripped;           /* 1 once a limit has run out                      */
    uint64_t max_ticks;         /* wall ticks the task may run for                 */
    uint64_t max_bytes;         /* bytes it may write (fds + proxy sockets)        */
    uint64_t start;             /* g_ticks when the budget was armed               */
    uint64_t bytes;
    uint32_t max_actions, actions;
};

struct tcb {
    uint64_t   rsp;            /* saved stack pointer (offset 0; asm relies on it) */
    uint64_t   kstack_base;    /* base of the thread's kernel stack               */
    uint32_t   tid;
    uint32_t   state;
    uint32_t   quantum;        /* ticks left in the current slice                 */
    struct tcb *next;          /* circular ready ring                             */
    thread_fn  entry;
    void      *arg;
    const char *name;
    char       name_buf[16];   /* DDR-756: SYS_SETNAME target; name points here after rename */
    struct cap_table *caps;    /* per-thread (process) capability table */
    uint64_t   fs_write_budget; /* ADR-032: token-bucket balance (bytes)   */
    uint64_t   fs_budget_tick;  /* ADR-032: g_ticks at last budget refill  */

    /* Ring-3 (user) thread metadata — zero/unused for pure kernel threads. */
    uint32_t   is_user;
    uint32_t   pid;
    uint64_t   user_rip;       /* user-mode entry virtual address */
    uint64_t   user_stack;     /* user-mode stack top (virtual)   */
    uint64_t   user_arg;       /* value delivered to the user in RDI */
    uint64_t   cr3;            /* process page-table root; 0 == kernel master AS */

    struct fd_table fdt;       /* per-process file descriptors (5b, ADR-022) */
    int        root_mnt;       /* mount paths resolve against (-1 = none)    */
    cap_t      fs_cap;         /* FS capability granted at load (5b)         */

    struct mm *mm;             /* DDR-1181: address space (cr3 owner, mmap regions,
                                * memory charge); NULL for kernel threads (mm.h) */

    /* Process model (5b slice 8+). Appended at struct end so the ~30 includers
     * of sched.h keep their field offsets. */
    uint32_t   parent_pid;     /* creating process pid; 0 for kernel threads  */
    int64_t    fork_retval;    /* child's fork() return (0); -1 when unset     */
    int        exit_status;    /* set by sched_exit; collected by wait4 (5b-9) */
    uint8_t    reap_claimed;   /* DDR-1181 §4.6: a wait4 is reaping this zombie */
    uint8_t    in_wait4;       /* DDR-1181 §4.6: this thread sleeps in wait4    */
    uint8_t    in_frozen;      /* DDR-1269: this thread sleeps because it is frozen */
    uint8_t    wait_pad[5];    /* the old 8-byte `waiter` slot: keeps sig_pending
                                * and sig_mask where syscall_entry.asm reads them */

    /* POSIX signals (PROC-C). */
    uint64_t   sig_pending;      /* bitmap of pending signal numbers          */
    uint64_t   sig_handlers[32]; /* ring-3 handler VA per signal (NSIG=32)    */
    struct regs sig_saved;       /* register snapshot restored by sigreturn   */
    int        sig_active;       /* 1 while a signal handler is running        */
    /* DDR-1174. sig_pending and sig_mask are read by syscall_entry.asm; their
     * offsets are pinned by _Static_assert in signal.c (TCB_SIG_* there). */
    uint64_t   sig_mask;          /* blocked set; SIGKILL never set            */
    uint64_t   sig_saved_mask;    /* mask restored by sigreturn                */
    uint32_t   sig_flags[32];     /* SA_* per signal                           */
    uint64_t   sig_amask[32];     /* sa_mask per signal                        */
    struct sig_rec sig_info[32];  /* kernel-recorded sender (signal.h)       */

    /* Thread pointer (PROC-D, ADR-023). FS-base MSR value for this thread; set by
     * SYS_SET_TLS, restored into IA32_FS_BASE on every switch to this user thread.
     * 0 for a fresh thread / pure kernel threads. */
    uint64_t   fs_base;

    /* Eager per-thread x87+SSE state (5d, ADR-023 §D8). FXSAVE area, 16-aligned
     * (FXSAVE/FXRSTOR #GP otherwise; the TCB is kmalloc'd ->>=16-aligned, and the
     * attribute keeps the field on a 16-byte boundary). Saved on switch-out,
     * restored on switch-in, so concurrent FPU users never clobber each other. */
    /* DDR-872 (item 18): sized and aligned for XSAVE, not just FXSAVE.
     * XSAVE needs 64-byte alignment (FXSAVE only 16), and the AVX-512
     * state components push the area well past 512 bytes — ~2688 on a
     * Skylake-X class CPU. FPU_STATE_MAX is a compile-time ceiling that
     * boot ASSERTS against the CPU's reported size and panics if it does
     * not fit, rather than truncating: a short XSAVE area is not a
     * smaller save, it is memory corruption past the end of the tcb. */
    uint8_t    fpu_state[FPU_STATE_MAX] __attribute__((aligned(64)));

    /* Full-register fork (5e). A forked child resumes via signal_sigreturn with
     * the parent's complete register frame (RAX=0) instead of enter_user_mode
     * (which zeroes the GP regs) — so non-inlined code in the child keeps a valid
     * RBP/RBX/R12-R15. `forked` selects the launch path in user_launch. */
    int        forked;
    struct regs fork_regs;

    /* AETHER agent governance (Layer 6, ADR-026). Appended at struct end so the
     * ~30 includers of sched.h keep their field offsets. Zero for non-agents
     * (kmalloc'd TCB is zeroed), so a 0 mem_limit lazily means 128 MiB. */
    uint32_t   is_agent;        /* 1 = CAP_AGENT process: rate-limited + mem-capped */
    uint32_t   agent_caps;      /* DDR-982: per-agent action authority — a mask of
                                 * CAP_OCR/CAP_EXEC/CAP_SCENE/CAP_NET_BROWSE.
                                 * Follows the is_agent/is_net pattern (authority
                                 * held BY the process) rather than the NCS handle
                                 * pattern, because the ring-3 submit ABI is
                                 * (type,payload,len) and carries no handle to
                                 * check. Minted before the agent's first run.
                                 * NON-NEGOTIABLE 10: kmalloc does not zero, so
                                 * sched_create initialises this explicitly. */
    uint32_t   is_sovereign;    /* 1 = CAP_SOVEREIGN (operator/daemon): mode+approve */
    /* DDR-1258: an agent that never forked is charged here. From its first fork
     * on, it and all its descendants are charged in `fam`. */
    struct agent_acct acct;
    struct agent_family *fam;   /* 0 = none; only this thread follows it           */
    uint32_t   fam_id;          /* the agent's number, for walks over the ring     */
#if SAN_FUZZ
    uint32_t   cov, cov_prev, cov_irq;  /* DDR-1264: measured for slot cov - 1; the last block; in an interrupt */
#endif
    void      *rb_log;          /* DDR-1171: rollback log page, NULL = not a rollback task */
    uint32_t   rb_n;            /* DDR-1171: entries used in rb_log                */
    uint32_t   rb_pending;      /* DDR-1171: rejected; replay in sched_exit        */

    /* SMP scheduling (ADR-031 / DDR-SMP-3c-cap-2a). Which CPU is running this
     * thread (-1 = none): schedule() picks only READY threads with on_cpu<0, so
     * two CPUs can never run one thread. Appended at struct end (offset stability). */
    int        on_cpu;
    uint32_t   is_idle;         /* cap-2b: per-CPU idle thread; never cross-CPU picked */
    struct tcb *rq_next;        /* rq-1: intrusive per-CPU ready-FIFO link (NULL = tail
                                 * or not enqueued; rq membership tracked by rq_on) */
    int        rq_on;           /* rq-1: 1 while linked into some CPU's ready queue */
    /* ---- DDR-895 (item 16 DIAGNOSTIC): observation only ------------------
     * These fields are WRITTEN but never read by any scheduling decision. The
     * pick stays FIFO. That is deliberate: measuring a candidate algorithm by
     * running it changes the timing you are trying to measure, and DDR-894's
     * revert exists because a scheduler change altered boot-phase progress in
     * ways its own gate could not see. */
    uint64_t   dbg_vruntime;    /* what vruntime WOULD be, if it were used     */
    uint64_t   dbg_v_at_create; /* floor at creation — H2's signature          */
    uint64_t   dbg_v_at_wake;   /* floor at last unblock — H2's signature      */
    /* DDR-1064. What sched_unblock's OWN kick loop saw, AT THE INSTANT IT RAN.
     * The rq-3 proof previously re-derived this from outside the call, which is
     * racy in BOTH directions: a CPU can leave idle before the call (DDR-1004's
     * race) or enter idle after it returns (DDR-1030's own, unnamed until now),
     * so neither `idle=` nor `idle2=` can establish that a kick was owed.
     * Recorded per-THREAD and not in a global, because sched_unblock runs from
     * MSI-X interrupt context on the virtio-blk completion path (DDR-1014), so
     * another CPU's unblock would clobber a global between the proof's call and
     * its read. §NON-NEGOTIABLE 10: both are initialised in sched_create. */
    uint8_t    dbg_ub_saw_idle; /* an idle non-self CPU was visible to the loop */
    uint8_t    dbg_ub_kicked;   /* smp_resched_one actually DELIVERED a kick    */
    uint32_t   dbg_picks;       /* times chosen by the real (FIFO) picker      */
    uint32_t   dbg_ticks;       /* ticks charged while running                 */
    uint32_t   weight;
    uint64_t   vt_in;
    uint32_t   vt_cpu;         /* DDR-989 §8.4: cpu that STAMPED vt_in. Tests the
                                * cross-CPU-TSC hypothesis; init in sched_create
                                * (§NON-NEGOTIABLE 10 — kmalloc does not zero).  */
    uint32_t   dbg_yields;
    uint32_t   sched_woke;
    uint32_t   dbg_ebadf_seen;  /* DDR-946: first -EBADF write already reported */
    uint32_t   dbg_writes;      /* DDR-948: sys_write+sys_writev ATTEMPTS by this thread */
    struct tcb *blk_wait_next;  /* DDR-878: intrusive FIFO link for virtio-blk's
                                 * slot wait list. Separate from rq_next because a
                                 * thread waiting for a request slot is BLOCKED and
                                 * simultaneously NOT on any ready queue — reusing
                                 * rq_next would splice the two lists together. */
    uint32_t   is_net;          /* DDR-731: CAP_NET — may open proxy sockets (SYS_SOCK_*).
                                 * Granted at agent spawn; NOT inherited across fork. */
    uint32_t   is_memory;       /* DDR-836: CAP_MEMORY — agent memory store (NSI 82/83).
                                 * Granted at spawn; NOT inherited across fork. */
    uint32_t   role_slot;       /* DDR-1258: a domain agent's slot + 1, or 0; not inherited */
    uint32_t   agent_depth;     /* DDR-838: generations below the founding agent. 0 fo
                                 * processes outside any agent lineage. Keyed on
                                 * LINEAGE, not on is_agent — fork does not inherit
                                 * authority flags, so a cap on is_agent would be
                                 * escaped by one fork. */
    uint32_t   is_ipc;          /* DDR-1033: may use the ring-3 IPC door (NSI 98/99).
                                 * Kernel-set at spawn, never mintable by the
                                 * process. Zeroed in sched_create: kmalloc does
                                 * not zero (§NON-NEGOTIABLE 10). */
    cap_t      ipc_cap;         /* DDR-1033: the RES_IPC handle minted beside it */
    uint32_t   is_exec;         /* DDR-1034: may use the bounded experiment
                                 * executor (NSI 100/101). Kernel-set at spawn,
                                 * never mintable by the process -- the same
                                 * shape as is_ipc. Zeroed in sched_create:
                                 * kmalloc does not zero (NON-NEGOTIABLE 10). */
    cap_t      exec_cap;        /* DDR-1034: the RES_EXEC handle minted beside it */
    uint32_t   is_ocr;          /* DDR-1149: may PROPOSE ACTION_PARSE_DOCUMENT.  */
    cap_t      ocr_cap;         /*   Kernel-set at spawn (ocr_grant), never       */
    uint32_t   is_scene;        /*   mintable from ring 3, zeroed in              */
    cap_t      scene_cap;       /*   sched_create_state (NON-NEGOTIABLE 10).      */
    uint32_t   is_browse;       /*   Same shape for QUERY_SCENE / BROWSE_WEB.     */
    cap_t      browse_cap;
    uint32_t   is_rewrite;      /* DDR-842: CAP_REWRITE — code-rewrite approval.
                                 * Meaningless without is_sovereign; the syscall
                                 * requires BOTH. Granted at spawn only. */
    uint32_t   checkpointed;    /* DDR-837: operator froze this agent. The thread
                                 * blocks ITSELF on seeing this at its next syscall
                                 * boundary — never set THREAD_BLOCKED from anothe
                                 * CPU, which races the scheduler. */
    /* DDR-735: CPU accounting, written ONLY by the owning CPU (sched_tick on the
     * running CPU; schedule() under the on_cpu claim) — lock-free by exclusion. */
    uint64_t   run_ticks;       /* 100 Hz ticks observed while current (sampled CPU time) */
    uint64_t   dispatches;      /* times the scheduler switched this thread in           */
    /* DDR-1118: times the scheduler switched this thread AWAY -- the partner of
     * `dispatches`, and together they are an ARITHMETIC IDENTITY rather than a
     * heuristic (the shape DDR-1063 found actually works). A thread is switched
     * in, then away, then in: so at the moment schedule_locked has claimed it
     * and is about to resume it, `dispatches` (incremented under the claim at
     * :1565) must be exactly `switches_away + 1`. `disp - saves == 2` says the
     * thread was switched IN twice with no intervening save -- i.e. resumed a
     * second time from a ->rsp that had already been consumed, which is the
     * reading DDR-1118 derived from the second [schedcheck] artefact.
     * PRINTED, NOT JUDGED: the increments are plain (non-atomic) and sched_exit
     * leaves by a path that does not pass the save site, so the identity holds
     * by the code's habits and NOT by construction -- exactly the test DDR-1116
     * refused to promote into a clause on the hottest path in the kernel. */
    uint64_t   switches_away;
    /* DDR-955: bounded-wait fields */
    uint64_t   block_deadline;   /* g_ticks + timeout; 0 = no deadline */
    int        wake_timed_out;   /* 1 if timer expired before wakeup   */
    struct tcb *kmx_next;        /* DDR-1181: kmutex FIFO wait link (kmutex.c) */
    uint32_t    uaccess_pins;    /* DDR-1190 A1.10: uaccess_pin()s this thread holds */
    uint8_t     exiting;         /* DDR-1216 P1.5: in sched_exit_common */
    void       *ofd_held;        /* DDR-1213 P1.3: struct vfs_ofd whose lock it holds */
    /* DDR-1181 P1c: thread groups. tgid is the process id every thread of one
     * address space reports (getpid); pid stays unique per tcb and is the tid.
     * is_thread marks a tcb made by SYS_THREAD_CREATE (auto-reaped, never a
     * wait4 child). clear_tid is the user VA of a u32 the kernel zeroes when
     * the thread exits (0 = none). */
    uint32_t   tgid;
    uint32_t   is_thread;
    uint64_t   clear_tid;
    /* DDR-1181 A1.3: the bucket lock while this thread sleeps in FUTEX_WAIT
     * (0 otherwise), so sig_raise can wake it. Appended last: the pinned
     * signal offsets above do not move. */
    spinlock_t *fx_lock;
    /* DDR-1188 Amendment 3 (C1.5 P2): the one-shot timer budget (T4) and the
     * CPU whose table holds this thread's pending one-shot (index + 1, 0 =
     * none). Appended after fx_lock: no pinned offset moves. */
    uint64_t   hr_win;
    uint32_t   hr_n;
    uint32_t   hr_cpu;
    /* DDR-1186 (C1.4 P1d): the one CPU this thread may run on, -1 = any.
     * Set only by the thread itself (SYS_SCHED_CPU); never inherited. */
    int32_t    pin_cpu;
    /* DDR-1200 §5.2 (C1.4 P5b): the wait lock of this thread's current timed
     * wait (sched_block_timeout), 0 otherwise. The tick sweep acts on a timed
     * wait only under this lock. Static storage only (Amendment 2 point 4). */
    spinlock_t *block_lk;
    /* DDR-1200 D5: link on the list of tcbs waiting for a grace period before
     * their memory is freed. Not the ring link: a sweep may still follow ->next. */
    struct tcb *rcu_next;
    /* DDR-1188 Amendment 4 (C1.5 P3): scheduling class. Appended last: no
     * pinned offset moves. Every field has an initialiser in
     * sched_create_state (kmalloc does not zero). */
    uint32_t   sched_policy;   /* SCHED_OTHER / SCHED_FIFO / SCHED_RR (S3)       */
    uint32_t   rt_prio;        /* 1-99 for FIFO and RR, 0 for OTHER              */
    uint32_t   pi_prio;        /* S6: kmutex inheritance, 0 = not boosted        */
    uint32_t   rr_left;        /* S5: RR ticks left in the slice                 */
    uint32_t   rt_head;        /* S2: the next rq_push puts this thread first    */
    uint32_t   kmx_held;       /* S6: kmutexes this thread holds                 */
    cap_t      sched_cap;      /* S3: the RES_SCHED handle, CAP_NULL = none      */
    /* DDR-1188 Amendment 5 (C1.5 P4): SCHED_DEADLINE. Appended last; each has
     * an initialiser in sched_create_state. Ticks are the pinned CPU's own. */
    uint32_t   dl_runtime;     /* D2: budget per period, ticks                   */
    uint32_t   dl_period;      /* D2: period = relative deadline, ticks          */
    uint64_t   dl_deadline;    /* D3: absolute deadline, ticks of pin_cpu        */
    uint32_t   dl_left;        /* D3: budget left in this period, ticks          */
    uint32_t   dl_thr;         /* D3: budget spent; eligible again at deadline   */
    uint64_t   dl_bw;          /* D4: runtime/period, DL_BW_SHIFT fixed point    */
    int32_t    dl_cpu;         /* D2: whose ticks dl_deadline counts, -1 = none  */
    /* DDR-1188 A6 P1: set while this thread is queued by its own yield();
     * psi_tick does not count it as stalled. Initialised in sched_create_state. */
    uint32_t   psi_yld;
    /* DDR-1188 A8 M6.2: this thread's share of g_psi_mem_wait (a depth: the
     * sites nest). Released by sched_exit_common if it never left. Initialised
     * in sched_create_state. */
    uint32_t   psi_mem;
    /* DDR-1212: fork's copy of this thread's syscall-entry registers, taken
     * by syscall_dispatch before anything can wait. The per-CPU slots it is
     * copied from belong to whichever thread entered a syscall on that CPU
     * last. Initialised in sched_create_state. */
    struct usnap fork_snap;
    /* DDR-1219 A1 §7.2: virtio-blk slot wait list ticket, and the unit's grant
     * count when this thread first joined it. Initialised in sched_create_state. */
    uint32_t   blk_wait_tkt;
    uint32_t   blk_wait_g0;
    /* DDR-1238: counted in g_ended_n. Initialised in sched_create_state. */
    uint32_t   ended;
#if LOCKDEP
    /* DDR-1209 D3: the spinlocks this thread holds, checking build only. Last,
     * so no offset above it moves; initialised in sched_create_state. */
    struct ld_held ld;
#endif
    /* DDR-1222 P1a: ids; shared by threads, copied by fork. Last, so no
     * offset syscall_entry.asm or signal.c asserts moves. */
    struct cred *cred;
    struct rgroup *mem_grp;    /* DDR-1225 §13.1: charged for this thread's memory,
                                * with a reference; NULL = nobody. Given back when
                                * the memory is freed */
    /* DDR-1225 P2a: this thread's and its process's number in cred->ns; 0 in
     * the root namespace and until ns_join. ns_child: the last process this
     * thread created, as this thread numbers it. */
    uint32_t nsnum, nstgid, ns_child;
    void      *sig_fpu;          /* DDR-1250 A1: a page for the registers a handler interrupts */
    uint32_t   is_uiread;        /* DDR-1254: may list the windows. Set by the    */
    cap_t      uiread_cap;       /*   kernel at spawn; fork hands on neither.     */
    uint32_t   is_uiinput;       /* DDR-1254 P3: may propose ACTION_UI_INPUT      */
    cap_t      uiinput_cap;
    uint32_t   is_shell;         /* DDR-1254 P4: may propose ACTION_SHELL         */
    cap_t      shell_cap;
    uint32_t   is_tune;          /* DDR-1254 P5: may propose ACTION_TUNE          */
    cap_t      tune_cap;
};

/* A thread's state. It changes with atomics, mostly under the scheduler lock but not always,
 * so every read is one too (DDR-1262 part 3). */
static inline uint32_t th_state(const struct tcb *t) {
    return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
}

/* DDR-1188 Amendment 4 (C1.5 P3). */
#define SCHED_OTHER   0u
#define SCHED_FIFO    1u
#define SCHED_RR      2u
#define SCHED_RT_MAX  99u
#define SCHED_DEADLINE 3u      /* DDR-1188 A5 */
#define SCHED_DL_PRIO 100u     /* A5 D1: a deadline thread outranks FIFO/RR 1-99 */
#define DL_TICK_NS    10000000ull               /* A5 D2: one tick at 100 Hz */
#define DL_BW_SHIFT   20
#define DL_BW_MAX     ((90ull << DL_BW_SHIFT) / 100)   /* K4: 0.90 per CPU */
#define RR_SLICE      10u      /* K3: 100 ms at the 100 Hz tick (S5)         */
#define RT_WIN_TICKS  20u      /* S4: RT runs at most RT_WIN_TICKS - 1 of every RT_WIN_TICKS */
#define SCHED_RES_ID  0x52545343ull   /* "RTSC": one res_id, like RES_EXEC */

/* The effective priority: the higher of the thread's own RT priority and the
 * one it inherited through a kmutex (S6). Above 0 means "RT" for the picker. */
static inline uint32_t sched_eff_prio(const struct tcb *t) {
    uint32_t a = __atomic_load_n(&t->rt_prio, __ATOMIC_RELAXED);
    uint32_t b = __atomic_load_n(&t->pi_prio, __ATOMIC_RELAXED);
    return a > b ? a : b;
}
/* Threads whose effective priority is above 0, system-wide (S1). 0 = the
 * pick and the tick take today's path. */
extern volatile uint32_t g_rt_threads;
/* S3: the calling thread's own policy. 0, -EINVAL or -EPERM. */
/* DDR-1188 A6 (C1.5 P5): pressure stall information. Threads waiting for a
 * virtio-blk read; stalled ticks of the last 100 (res 0 CPU, 1 I/O). */
extern volatile uint32_t g_psi_io_wait;
extern volatile uint32_t g_psi_mem_wait;   /* DDR-1188 A8 M1 */
void psi_mem_enter(void);                  /* DDR-1188 A8 M6.2 */
void psi_mem_leave(void);
int  psi_read(long res, long cpu);

/* DDR-1188 Amendment 7 (C1.5 P6): tickless idle on the APs. g_nohz is set
 * after the boot self-checks; sched_iso_set is the probe-only isolate op
 * (SYS_SCHED_CPU op 6), -1 for the BSP or an absent CPU. */
extern volatile uint32_t g_nohz;
int  sched_iso_set(int cpu, int on);
uint64_t sched_nohz_stat(int cpu, int which);   /* 1 stops, 2 refused, 3 found work */
uint64_t sched_charged(int cpu);                /* A11 I24: cycles charged to its pinned threads */
int  sched_lost(void);                          /* A12 I35: SYS_SCHED_CPU op 10 */
long sched_cur_test(void);                      /* A13 I43: SYS_SCHED_CPU op 14 */
int  sched_setsched_self(uint32_t policy, uint32_t prio, uint64_t runtime_ns,
                         uint64_t period_ns);   /* A5 D5: -EBUSY on admission */
/* S3: kernel-only grant of RES_SCHED with `rights`. -EPERM for an agent. */
int  sched_grant(struct tcb *t, uint32_t rights);
/* DDR-1254 P1: an agent, or a process that an agent started. AR2: is_agent only. */
static inline int sched_of_agent(const struct tcb *t) { return t->is_agent || t->agent_depth; }
/* DDR-1258: do an agent's limits hold for t? The agent and what it forked; not its
 * sandbox (DDR-1254 P4), which has a resource group. Rights ask for is_agent. */
static inline int sched_agent_limits(const struct tcb *t) { return t->is_agent || t->fam; }  /* FM8 */
void        sched_family_join(struct tcb *t);            /* t has not run yet       */
void        sched_kill_family(uint32_t id);              /* all of it but the caller */
int         sched_kill_agent(uint32_t pid);              /* SYS_KILL_AGENT          */
/* S3: sched_grant on the live process `pid`, found and granted under
 * g_sched_lock (the DDR-1157 pattern). 0, -EPERM, -ESRCH or -EINVAL. */
int  sched_grant_pid(uint32_t pid, uint32_t rights);
/* Arm P: the schedclass probe is on (sys_thread.c; set by main.c). */
extern volatile uint32_t g_sched_probe;
/* S6: raise t's inherited priority to at least p / drop it to 0. */
void sched_pi_raise(struct tcb *t, uint32_t p);
void sched_pi_clear(struct tcb *t);

/* DDR-743: read-only process snapshot for SYS_GETPROCS (ring-3 `ps`). Pure
 * value copy (no pointers), so a caller can copyout it directly. */
struct procinfo {
    uint32_t pid;
    uint32_t ppid;
    uint32_t state;             /* raw THREAD_* enum */
    uint32_t flags;             /* bit 0 = is_user */
    char     name[16];
    uint64_t run_ticks;         /* DDR-754: 100 Hz ticks observed while current */
    uint64_t dispatches;        /* DDR-754: scheduler switch-in count           */
};
/* Fill *out with the index-th thread in the scheduler ring (walked under
 * g_sched_lock). Returns 1 if filled, 0 if index is past the last thread. */
int         sched_snapshot(int index, struct procinfo *out);
int         sched_box_live(uint32_t owner);   /* DDR-1254 P4: does a process of this agent's sandbox run? */
/* DDR-1001 / DDR-1181 §4.6: wait4's search, claim and sleep, all under
 * g_sched_lock (file-local to sched.c, so the loop lives here). Returns a zombie
 * child CLAIMED for the caller, or NULL with *err = -ECHILD, or -EAGAIN when
 * `nohang`. */
struct tcb *sched_wait_child(struct tcb *self, int pid, int nohang, int *err);
void        sched_signal_wake(struct tcb *t);   /* DDR-1269: for sig_raise */
void        sched_frozen_wait(void);            /* DDR-1269: DDR-837's freeze */
/* Gives back a claim (wait4's status copyout failed) and wakes the process's
 * other waiters, which skipped the claimed zombie. */
void        sched_unclaim_child(struct tcb *child);

void        sched_init(void);                                   /* boot ctx -> idle thread */
void        sched_fpu_reset(void);   /* execve, a signal handler: the start state, now */
void        sched_fpu_store(void *page);        /* the caller's registers, and back */
void        sched_fpu_load(const void *page);
struct tcb *sched_create(thread_fn entry, void *arg, const char *name);
/* DDR-964: create a kernel thread BLOCKED, so the caller can finish setting
 * fields the entry point reads (notably ->arg) before any CPU can run it.
 * sched_create() is already runnable on return and races rq_steal. The caller
 * MUST sched_unblock() the returned thread. */
struct tcb *sched_create_blocked(thread_fn entry, void *arg, const char *name);
struct tcb *sched_create_user(const char *name, uint64_t user_rip, uint64_t user_stack);
/* DDR-1222 A4: replace a new process's credential; takes over the reference. */
void        sched_swap_cred(struct tcb *t, struct cred *nc);
/* DDR-1225 P2a. join: a new, still BLOCKED process takes its number (-1: its
 * namespace has ended); sets the caller's ns_child. unjoin: it will never run.
 * out: the number the caller knows global number `pid` by, 0 = not visible. */
int         sched_ns_join(struct tcb *t);
void        sched_ns_unjoin(struct tcb *t);
uint32_t    sched_ns_out(uint32_t pid);
/* fork (5b slice 8): clone `parent` into a ready ring-3 child whose AS is
 * `child_cr3`, resuming at `entry`/`user_rsp` (RAX=0 via enter_user_mode). Copies
 * the cap table (cap_fork) and fd table (fd_clone). Returns the child, or 0 on
 * OOM (any partial child is destroyed). */
struct tcb *sched_create_user_clone(struct tcb *parent, uint64_t child_cr3,
                                    const struct usnap *snap);
/* DDR-1212: copy this CPU's syscall-entry snapshot into t->fork_snap. Called
 * by syscall_dispatch for SYS_FORK while IF is still clear and before any
 * wait, so the slots are still this thread's. */
void        sched_fork_snap_take(struct tcb *t);
/* Unlink a never-run / reaped thread from the ready ring and free its kstack,
 * cap table, open files, and TCB. Not for the currently running thread. */
void        sched_destroy(struct tcb *t);
/* DDR-1238: sleep while too many ended threads wait to be freed. For a system call
 * that starts a thread or a process, before it takes a lock or memory. */
void        sched_start_wait(void);
long        sched_ended_op(int op, long v);  /* SYS_SCHED_CPU operations 11 to 13 */
int         sched_rq_walk_ok(void);   /* DDR-996 §5 arm B: runqueue links sane? */
/* DDR-989 §4: vruntime + pick-count for the running thread and the queue head. */
void        sched_vr_sample(uint32_t *cur_pid, uint64_t *cur_vr, uint32_t *cur_pk,
                            uint32_t *head_pid, uint64_t *head_vr, uint32_t *head_pk);
int         sched_rqfree_probe(int n); /* DDR-996 §5 arm A: force the window   */
#if ZANCHOR_TEST
/* DDR-1201 §5 (#115): ticks forced onto an on-CPU zombie that a collector has
 * already unlinked. Test builds only. */
struct za_result {
    uint32_t rounds;                     /* victims per unlink path             */
    uint32_t reap_held, reap_hit;        /* reaper path: held / took ZA_NEED hits */
    uint32_t destroy_held, destroy_hit;  /* sched_destroy (wait4) path          */
    uint32_t hits;                       /* all ticks on an unlinked zombie     */
    uint32_t escaped;                    /* sweeps that never met their start   */
    uint32_t aborted;                    /* a round timed out; the rest were not run */
};
void        sched_zanchor_probe(uint32_t rounds, struct za_result *out);
#endif
void        sched_tick(void);                                   /* from the timer IRQ      */
void        yield(void);                                        /* cooperative switch      */
/* DDR-1267: for a long loop in a system call. Gives up the processor when a
 * user thread has worked for 10 ms since *since (a ktime_mono_ns() value), and
 * starts a new turn. 1 when the thread has been killed: the caller should stop.
 * May be called with a sleeping lock held, never with a spinlock. */
int         sched_breathe(uint64_t *since);
void        sched_ap_enter(void);                               /* cap-2b: AP joins the scheduler (never returns) */
__attribute__((noreturn)) void sched_idle_first(void);          /* DDR-1260 P5, DDR-1261: the first CPU */
extern volatile int g_user_on_ap;                               /* cap-4: an AP ran a ring-3 thread (proof flag) */
void        sched_block(void);                                  /* block current; switch away */
/* DDR-SMP-3c-locks-4: sleep on a condition verified under `lk`. Sets the caller
 * BLOCKED *while `lk` is held*, releases `lk`, switches away, and re-takes `lk`
 * on return — so a waker serialized after the release always sees BLOCKED and
 * its sched_unblock CAS cannot be lost. IRQs stay as the caller left them. */
/* DDR-994: report a wait that has gone on too long. Fires ONCE per wait (the
 * `noted` flag), then the caller keeps spinning — this REPORTS, it does not
 * repair. Thresholds below; both must be crossed. */
#define YIELD_STALL_SPINS 20000u  /* enough spins to mean "not just contended" */
#define YIELD_STALL_TICKS 500u    /* ...AND 5 s at 100 Hz. Neither alone suffices. */    /* ...AND 5 s at 100 Hz. Neither alone suffices. */
void        yield_stall_note(const char *site, uint32_t spins, uint64_t ticks, int *noted);
void        yield_stall_done(const char *site, uint32_t spins, uint64_t ticks, int *noted);

void        sched_block_on(spinlock_t *lk);
int         sched_block_timeout(spinlock_t *lk, volatile int *done,
                                uint64_t timeout_ticks);
/* DDR-885 (item 37): how many steals stayed on-node vs crossed. Diagnostic —
 * the gate reads these to show the two-pass order is actually exercised. */
void        sched_steal_counts(uint64_t *local, uint64_t *remote);

/* DDR-895 (item 16 diagnostic). Dump the selection trace and per-thread
 * accounting. Probe-gated; never called on a default boot. */
void        sched_trace_dump(void);

/* DDR-1243, for kernel/power/power.c. sched_hold(1), on the boot CPU: from now on
 * the caller is the only thread that runs. sched_held: the other CPUs are idle. */
int         sched_to_boot_cpu(int32_t *was);
void        sched_unpin_to(int32_t was);
void        sched_hold(int on);
int         sched_held(void);
void        sched_fpu_over_suspend(int back);   /* the caller's, saved and restored */
void        sched_slice_restart(void);          /* each CPU, after the TSC jumped */

int         sched_unblock(struct tcb *t);   /* mark a blocked thread ready; 1 = it waits for this CPU (A11) */
__attribute__((noreturn)) void sched_idle_first(void);   /* DDR-1261: the first processor */
void        sched_oneshot_preempt(void);    /* DDR-1188 A11: from the timer vector */
/* DDR-1254 P3: may the caller type into a window of this process? */
int sched_may_steer(uint32_t tgid);
struct tcb *sched_find_pid(uint32_t pid);                       /* DDR-837: live thread by pid, or NULL */

/* DDR-1159 (Fix 3): find a live USER thread by pid and act on it ENTIRELY under
 * g_sched_lock, so the TCB cannot be unlinked+freed between the ring walk and
 * the dereference (the AETHER tcb_by_pid UAF; same lifetime fix as DDR-1157).
 * alive -> 0/1; snap -> 0 and fills *out, else -ESRCH; signal -> 0 else -ESRCH. */
struct sched_user_snap { uint64_t run_ticks, dispatches, mem_used; uint32_t state; };
int sched_user_pid_alive (uint32_t pid);
int sched_user_pid_snap  (uint32_t pid, struct sched_user_snap *out);
int sched_signal_user_pid(uint32_t pid, int sig);
int sched_rollback_pid(uint32_t pid);   /* DDR-1171: mark + SIGKILL a live rollback task */
/* DDR-1225: `num` is as the caller numbers it; *gpid is the global number. */
int         sched_checkpoint_pid(uint32_t num, uint32_t *gpid); /* DDR-1157: set checkpointed=1 under g_sched_lock; 0 or -ESRCH */
int         sched_resume_pid(uint32_t num, uint32_t *gpid);     /* DDR-1157: clear + conditional unblock under g_sched_lock; 0 or -ESRCH */
void        sched_exit(int status);                             /* zombie + status; wakes waiter */
/* DDR-1181 P1c: end the calling thread only (SYS_THREAD_EXIT). sched_exit ends
 * the whole thread group: every other live thread of the same mm is sent
 * SIGKILL first. For a single-threaded process the two are identical. */
void        sched_exit_thread(int status);
/* DDR-1181 P1c: a new thread in `parent`'s address space (SYS_THREAD_CREATE).
 * Returns its id (read before it is made runnable), or 0 on failure. The tcb
 * is not returned: once runnable it may exit and be freed at any time. */
uint32_t    sched_create_user_thread(struct tcb *parent, uint64_t entry, uint64_t stack,
                                     uint64_t arg, uint64_t tls, uint64_t clear_tid);
void        sched_start_reaper(void);                           /* spawn the orphan-zombie reaper */
void        sched_set_init_pid(uint32_t pid);                   /* 5d: designate PID 1 (init) */

/* DDR-SMP-3b: the running thread is per-CPU state, read through %gs (valid
 * from kmain top via percpu_init_early). Every existing site — reads and the
 * scheduler's writes — resolves per-CPU unchanged. */
#include "percpu.h"
/* DDR-1188 A13: in one instruction. With the address of the record first and the thread
 * second, a kernel thread that is moved to another CPU in between reads the thread of the
 * CPU it left. percpu.c asserts the 8. */
#define current_thread ARCH_CURRENT(struct tcb)
