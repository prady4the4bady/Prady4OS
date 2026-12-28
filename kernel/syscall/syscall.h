/* kernel/syscall/syscall.h — NEXUS syscall interface (NSI), Phase 2e.
 *
 * 64-bit SYSCALL/SYSRET. User mode puts the syscall number in RAX and args in
 * RDI, RSI, RDX, R10 (SysV syscall ABI); the return value comes back in RAX.
 * Mutating syscalls are capability-aware (they validate a capability handle the
 * caller passes).
 */
#pragma once
#include <stdint.h>

/* Syscall numbers (NSI-v2, ADR-022: own dense number space, append-only). 1..4
 * are the Phase 2e bootstrap calls and never move. */
#define SYS_PUTC   1   /* (cap, char)  -> write one char to the console     */
#define SYS_GETPID 2   /* ()           -> current pid                       */
#define SYS_YIELD  3   /* ()           -> yield the CPU                      */
#define SYS_EXIT   4   /* (code)       -> terminate the calling thread      */
#define SYS_READ   5   /* (fd, buf, n)        -> bytes read   (5b slice 3/4) */
#define SYS_WRITE  6   /* (fd, buf, n)        -> bytes written (5b slice 3)  */
#define SYS_OPEN   7   /* (path, flags, mode) -> fd          (5b slice 4)    */
#define SYS_CLOSE  8   /* (fd)                -> 0           (5b slice 4)    */
#define SYS_FSTAT  9   /* (fd, struct stat *) -> 0           (5b slice 4)    */
#define SYS_LSEEK  10  /* (fd, off, whence)   -> new offset  (5b slice 5)    */
#define SYS_GETCWD 11  /* (buf, size)         -> len incl NUL (5b slice 5)   */
#define SYS_MMAP   12  /* (addr,len,prot,flags,fd,off)->addr (DDR-877 6-arg) */
#define SYS_MUNMAP 13  /* (addr, len)         -> 0           (5b slice 6)    */
#define SYS_EXECVE 14  /* (path, argv, envp)  -> no return on success (5b sl 7) */
#define SYS_FORK   15  /* ()  -> child pid in parent, 0 in child  (5b slice 8) */
#define SYS_WAIT4  16  /* (pid, *status, options) -> reaped pid     (5b slice 9) */
#define SYS_PIPE   17  /* (int fds[2])        -> 0; read+write fds  (PROC-A)     */
#define SYS_DUP2   18  /* (oldfd, newfd)      -> newfd              (PROC-A)     */
#define SYS_EPOLL_CREATE 19 /* (size)        -> epoll fd            (PROC-B)     */
#define SYS_EPOLL_CTL    20 /* (epfd, op, fd, *ev) -> 0            (PROC-B)     */
#define SYS_EPOLL_WAIT   21 /* (epfd, *evs, max, timeout) -> nready (PROC-B)    */
#define SYS_SIGACTION    22 /* (signum, handler_va) -> 0            (PROC-C)     */
#define SYS_KILL         23 /* (pid, signum)        -> 0            (PROC-C)     */
#define SYS_SIGRETURN    24 /* () -> no return (restores frame)    (PROC-C)     */
#define SYS_IO_URING_SETUP 25 /* (entries)        -> ring user VA   (PROC-E)     */
#define SYS_IO_URING_ENTER 26 /* (ring_va, to_submit) -> n done    (PROC-E)     */
#define SYS_SET_TLS  27  /* (fs_base) -> 0; set the thread pointer  (PROC-D, ADR-023) */
#define SYS_WRITEV   28  /* (fd, iov, iovcnt) -> bytes written     (PROC-D, ADR-023) */
/* AETHER agent layer (Layer 6, ADR-026 §D6 / DDR §1). Append-only after 28. */
#define SYS_GET_MODE       29  /* () -> mode (0|1)                                  */
#define SYS_SET_MODE       30  /* (mode) -> 0 | -EPERM       (needs CAP_SOVEREIGN)  */
#define SYS_SUBMIT_ACTION  31  /* (type, payload*, len) -> action_id | -EAGAIN      */
#define SYS_POLL_RESULT    32  /* (action_id) -> status | -ESRCH                    */
#define SYS_APPROVE_ACTION 33  /* (action_id) -> 0 | -EPERM  (CAP_SOVEREIGN)        */
#define SYS_REJECT_ACTION  34  /* (action_id) -> 0 | -EPERM  (CAP_SOVEREIGN)        */
#define SYS_SPAWN_AGENT    35  /* (path*, task*) -> pid | -EPERM   (CAP_AGENT)      */
#define SYS_KILL_AGENT     36  /* (pid) -> 0 | -EPERM|-ESRCH       (CAP_AGENT)      */
#define SYS_READ_AUDIT     37  /* (buf*, max, cursor*|0) -> n copied (DDR-1098)     */
#define SYS_SET_MEM_LIMIT  38  /* (pid, bytes) -> 0 | -EPERM (lower-only)           */
/* Ring-3 proxy sockets (ADR-027). Append-only after 38. */
#define SYS_SOCK_CONNECT   39  /* (host_be, port) -> fd(0..7) | -errno              */
#define SYS_SOCK_WRITE     40  /* (fd, buf, len) -> bytes written | -errno          */
#define SYS_SOCK_READ      41  /* (fd, buf, len, timeout_ms) -> bytes | 0(EOF) | -errno */
#define SYS_SOCK_CLOSE     42  /* (fd) -> 0 | -errno                                */
/* Ring-3 framebuffer surface (Layer 7, DDR-702). Append-only after 42. */
#define SYS_FB_INFO        43  /* (struct fb_info*) -> 0 | -ENODEV                  */
#define SYS_FB_MAP         44  /* () -> user VA | -ENODEV                           */
#define SYS_FB_FLUSH       45  /* (rects, n) -> 0 | -errno; n = 0: everything       */
#define SYS_INPUT_POLL     46  /* (buf, max) -> count of keyboard bytes (DDR-703)   */
#define SYS_MOUSE_POLL     47  /* (struct mouse_state*) -> 0 | -ENODEV (DDR-705)    */
/* Per-client surfaces (Layer 7, DDR-706). Append-only after 47. */
#define SYS_SURFACE_CREATE 48  /* (w, h) -> surface_id | -errno                     */
#define SYS_SURFACE_MAP    49  /* (id) -> user VA | -errno   (owner draws)          */
#define SYS_SURFACE_COMMIT 50  /* (id, x, y) -> 0 | -errno   (mark visible)         */
#define SYS_SURFACE_POLL   51  /* (struct surface_info*, max) -> count (compositor) */
#define SYS_SURFACE_CMAP   52  /* (id) -> user VA  (compositor read-maps a surface) */
/* Named-agent roster (Layer 7, DDR-707). */
#define SYS_AGENT_ROSTER   53  /* (u8 buf*, max) -> count of roster active-bytes     */
/* Surface z-order / focus / input routing (Layer 7, DDR-708). */
#define SYS_SURFACE_RAISE  54  /* (id) -> 0   raise to top + focus                   */
#define SYS_SURFACE_SENDKEY 55 /* (id, ch) -> 0   compositor forwards a key          */
#define SYS_SURFACE_GETKEY 56  /* (id) -> ch | -1   owner drains its key ring        */
/* Wall-clock for time-of-day ambiance (Layer 7, DDR-709). */
#define SYS_CLOCK          57  /* () -> seconds since midnight (RTC)                 */
/* Window move (Layer 7, DDR-710). */
#define SYS_SURFACE_MOVE   58  /* (id, x, y) -> 0  (owner or compositor)             */
/* Window close + resize (Layer 7, DDR-711). */
#define SYS_SURFACE_CLOSE  59  /* (id) -> 0  free the surface (owner or compositor)  */
#define SYS_SURFACE_RESIZE 60  /* (id, w, h) -> 0  new buffer, same pos (owner only) */
/* Window title strings (Layer 7, DDR-715). */
#define SYS_SURFACE_SET_TITLE 61 /* (id, str) -> 0  <=15 chars + NUL (owner only)    */
/* Surface event channel (Layer 7, DDR-718). */
#define SYS_SURFACE_SENDEV 62  /* (id, type, (w<<16)|h) -> 0  compositor/owner push  */
#define SYS_SURFACE_GETEV  63  /* (id, struct surf_event*) -> 0 | -EAGAIN (owner)    */
/* Per-agent live metrics (Layer 7, DDR-730). Append-only after 63. */
#define SYS_AGENT_METRICS  64  /* (struct agent_metric*, max) -> count (observability)*/
/* CAP_NET egress allowlist (DDR-734). */
#define SYS_NET_ALLOW      65  /* (host_be, port) -> 0 | -EPERM | -ENOSPC (sovereign; in a network namespace euid 0, on its own list, DDR-1225 P4a) */
/* Ring-3 directory listing (DDR-742). */
#define SYS_GETDENTS       66  /* (path, index, name_buf) -> namelen | 0(end) | -errno */
/* Ring-3 process listing (DDR-743). */
#define SYS_GETPROCS       67  /* (index, struct procinfo*) -> 1(filled) | 0(end) | -errno */
/* Ring-3 file removal (DDR-744; O_CREAT-on-open handled in sys_open flags). */
#define SYS_UNLINK         68  /* (path) -> 0 | -errno  (file or empty dir)             */
/* ACPI S5 poweroff (DDR-746; CAP_SOVEREIGN). No return on success. */
#define SYS_POWEROFF       69  /* () -> -EPERM (non-sovereign) | -ENODEV (no S5)        */
/* ACPI/PC reboot (DDR-747; CAP_SOVEREIGN). No return on success. */
#define SYS_REBOOT         70  /* () -> -EPERM (non-sovereign)                          */
/* System/CPU introspection (DDR-748; no cap — read-only). */
#define SYS_SYSINFO        71  /* (struct sysinfo*) -> 0 | -EFAULT                      */
/* Wall-clock date/time (DDR-749; no cap — read-only RTC). */
#define SYS_TIME           72  /* (struct rtc_time*) -> 0 | -EFAULT                     */
/* Kernel log read-back (DDR-750; no cap — diagnostic). */
#define SYS_DMESG          73  /* (buf, max) -> bytes copied | -EFAULT                  */
/* Physical memory accounting (DDR-752; no cap — read-only). */
#define SYS_MEMINFO        74  /* (struct meminfo*) -> 0 | -EFAULT                      */
/* Self-rename (DDR-756; no cap — a thread may only rename itself). */
#define SYS_SETNAME        75  /* (const char *name) -> 0 | -EFAULT                     */
/* DDR-812: read the metric lockbox. CAP_SOVEREIGN only; verifies the record's
 * SHA-256 before returning anything, so a tampered record yields NO bytes. */
#define SYS_METRIC_READ    76  /* (metric_lockbox_t*) -> 0 | -EPERM|-ENOENT|-ETAMPER */

/* DDR-813 ACC. 77 seals (CAP_AGENT: any agent may report to the owner, and a
 * sealed envelope leaks nothing to the sealer). 78 opens (CAP_SOVEREIGN:
 * opening reveals a peer agent's plaintext, so it is owner-only). The asymmetry
 * is deliberate — see kernel/syscall/sys_acc.c. */
#define SYS_ACC_SEAL       77  /* (env_out, pt, ptlen, args) -> 0 | -EPERM|-EINVAL|-EFAULT|-EIO */
#define SYS_ACC_OPEN       78  /* (pt_out, env, priv, ptlen_out) -> 0 | -EPERM|-EACCES|-EAGAIN */

/* DDR-814 AGS. The capability split is the INVERSE of ACC's above, for the same
 * reason: the privileged direction is whichever one an attacker would want.
 * Signing AUTHORISES a goal, so 79 is CAP_SOVEREIGN; verification reads only
 * public data, so 80 is open to CAP_AGENT — an agent should be able to check
 * the goals handed to it. */
#define SYS_GOAL_SIGN      79  /* (sig_out, goal, goallen, owner_seed) -> 0 | -EPERM|-EINVAL|-EFAULT */
#define SYS_GOAL_VERIFY    80  /* (sig, goal, goallen, owner_pub)     -> 0 | -EPERM|-EACCES|-EINVAL */

/* DDR-815: rotate an ACC channel — bumps its epoch and clears its replay floor.
 * CAP_SOVEREIGN because rotation RESETS anti-replay state: an agent able to
 * rotate its own channel could replay envelopes the owner already consumed. */
#define SYS_ACC_ROTATE     81  /* (agent_pub32) -> 0 | -EPERM|-EINVAL|-ENOENT|-EFAULT */

/* DDR-834 credential vault. Both CAP_SOVEREIGN: a CAP_AGENT get would let one
 * compromised agent drain the vault. The numbers are NOT adjacent because 82-86
 * are reserved for Section E and 88-90 for the prad package manager; taking
 * adjacent slots now would collide with scheduled work, and renumbering a
 * syscall after it ships is a wire-format break. */
/* DDR-836 Section E: agent memory, CAP_MEMORY. */
#define SYS_MEMORY_WRITE   82  /* (key, val, vallen)      -> 0 | -EPERM|-EINVAL|-ENOSPC */
#define SYS_MEMORY_READ    83  /* (key, out, outlen_ptr)  -> 0 | -EPERM|-ENOENT|-EFAULT */

/* DDR-837: operator freeze/thaw of an agent. Both CAP_SOVEREIGN — an agent able
 * to resume itself makes the freeze advisory. The target blocks ITSELF at its
 * next syscall boundary, so a checkpoint is not instantaneous. */
#define SYS_CHECKPOINT_AGENT 84  /* (pid) -> 0 | -EPERM|-EINVAL|-ESRCH */
#define SYS_RESUME_AGENT     85  /* (pid) -> 0 | -EPERM|-EINVAL|-ESRCH */

/* DDR-839: submit an action that DEPENDS on another. Separate from NSI 31
 * because 31's fourth argument register is undefined in every existing caller. */
/* DDR-842: code-rewrite approval. Requires CAP_REWRITE **and** CAP_SOVEREIGN —
 * neither alone. Refuses any action that is not ACTION_REWRITE_AGENT_CODE, so it
 * cannot become a general-purpose approval bypass. */
#define SYS_APPROVE_CODE_REWRITE 86  /* (action_id) -> 0 | -EPERM|-EINVAL|-ESRCH */

#define SYS_SUBMIT_CHILD_ACTION 92  /* (type, payload, len, parent_id) -> id | -ESRCH */

#define SYS_VAULT_PUT      87  /* (name, secret, secretlen) -> 0 | -EPERM|-EINVAL|-ENOSPC|-EIO */
#define SYS_VAULT_GET      91  /* (name, out, outlen_ptr) -> 0 | -EPERM|-ENOENT|-EACCES|-EIO */

/* DDR-842: VERIFY the audit hash chain. Deliberately separate from the shipped
 * SYS_READ_AUDIT (37), whose record layout three ring-3 probes already parse —
 * widening that struct would overflow their buffers. This call returns a verdict,
 * never records. NSI 93, not 87: 87 is SYS_VAULT_PUT, shipped (DDR-840). */
/* DDR-866 (item 20): set an open file's length. Grows with zeros, shrinks by
 * discarding the tail. Appended at 94 — the next free NSI, per DDR-832. */
#define SYS_KEY_POLL       96  /* (buf, max) -> count of struct key_ev (DDR-991)   */
#define SYS_MPROTECT       97  /* (addr, len, prot) -> 0 | -EINVAL|-EACCES|-ENOMEM (DDR-1031) */
#define SYS_IPC_SEND       98  /* (slot, const uint64_t msg[4]) -> 0 | -EPERM|-EINVAL|-EFAULT (DDR-1033) */
#define SYS_IPC_RECV       99  /* (slot, uint64_t out[4], timeout_ticks) -> 0 | -EPERM|-EINVAL|-EFAULT|-ETIMEDOUT */
/* DDR-1034: the bounded experiment executor. 100 runs a program in a stack
 * machine with no memory opcodes and a hard step cap (is_exec + CAP_EXEC); 101
 * reads the kernel-written results store, whose only writer is the executor
 * (is_exec or CAP_SOVEREIGN -- write integrity, not read privacy). */
#define SYS_RUN_EXPERIMENT 100 /* (code, len, int64_t *out) -> 0 | -EPERM|-EINVAL|-EFAULT|-ELOOP|-EOVERFLOW */
#define SYS_EXP_RESULT     101 /* (idx, exp_result_t *out)  -> 0 | -EPERM|-EINVAL|-ENOENT|-EFAULT */
/* DDR-1037: POSIX poll(). NOT to be confused with SYS_POLL_RESULT (32), which is
 * the AETHER action poll -- the names are close enough to mislead a reader, so
 * the distinction is recorded here rather than left to be rediscovered. */
#define SYS_POLL           102 /* (struct pollfd *, nfds, timeout_ms) -> nready | -EINVAL|-EFAULT */
/* DDR-1141: resolve a name to IPv4 (first octet MSB). resolver 0 = the DHCP one.
 * Privacy mode, CAP_NET and the allowlist on (resolver,53) gate it, and every
 * decision is audited as ACTION_NET_DNS BEFORE any query leaves. */
/* DDR-1143 sec.10.6: enumerate block devices (read-only, any process). */
#define SYS_DISK_LIST      104 /* (struct disk_info *out, n) -> total count | -EFAULT */
#define SYS_INSTALL        105 /* (disk_idx, confirm, u64 *nonce_out) -> 0 | -errno; console shell only (DDR-1143) */
#define SYS_SPAWN_TASK     107 /* DDR-1170: (task, slot, const struct task_budget *) -> pid | -EPERM|-EFAULT|-ENOSYS; sovereign only */
#define SYS_SIGPROCMASK    108 /* DDR-1174: (how, const u64 *set, u64 *old) -> 0 | -EINVAL|-EFAULT */
#define SYS_SIGACTION2     109 /* DDR-1174: (sig, const k_sigaction *act, k_sigaction *old) -> 0 | -EINVAL|-EFAULT */
#define SYS_THREAD_CREATE  110 /* DDR-1181: (entry, stack_top, arg, tls, clear_tid) -> tid | -EPERM|-EINVAL|-EAGAIN|-ENOMEM */
#define SYS_THREAD_EXIT    111 /* DDR-1181: (status) -> never returns; ends the calling thread only */
#define SYS_SHMGET         112 /* DDR-1178 A2: (key, size, flags) -> shmid | -EACCES|-EINVAL|-ENOSPC|-ENOMEM|-EPERM */
#define SYS_SHMAT          113 /* DDR-1178 A2: (shmid, addr, flags) -> va | -EINVAL|-EIDRM|-ENOMEM|-EPERM */
#define SYS_SHMDT          114 /* DDR-1178 A2: (addr) -> 0 | -EINVAL */
#define SYS_SHMCTL         115 /* DDR-1178 A2: (shmid, cmd, buf) -> 0 | -EINVAL|-EPERM; IPC_RMID only */
#define SYS_SHM_OPEN       116 /* DDR-1178 A3: (SHM_ANON, O_RDWR, mode) -> fd | -EACCES|-EINVAL|-EMFILE|-ENOSPC|-EPERM */
#define SYS_FUTEX          117 /* DDR-1181 A1: (uaddr, op, val, timespec*, -, -) -> 0|n | -EAGAIN|-ETIMEDOUT|-EINTR|-EINVAL|-EFAULT|-ENOSYS */
#define SYS_SCHED_CPU      118 /* DDR-1186: (op, cpu) op 0 GET -> cpu index; 1 PIN -> 0|-EINVAL; 2 UNPIN -> 0 */
#define SYS_MSYNC          119 /* DDR-1178 A4: (addr, len, flags) -> 0 | -EINVAL|-ENOMEM|-EAGAIN|-EIO */
#define SYS_CLOCK_GETTIME  120 /* DDR-1188 A1-4: (clockid, struct timespec *) -> 0 | -EINVAL|-EFAULT; 0 REALTIME, 1 MONOTONIC */
#define SYS_NANOSLEEP      121 /* DDR-1188 A1-4: (const struct timespec *, struct timespec *rem) -> 0 | -EINVAL|-EFAULT|-EINTR */
#define SYS_SCHED_SETSCHED 122 /* DDR-1188 A4 S3: (tid=0, policy, prio) -> 0 | -EINVAL|-EPERM; 0 OTHER, 1 FIFO, 2 RR */
#define SYS_SCHED_GRANT    123 /* DDR-1188 A4 S3: (pid, CAP_SCHED_RT) -> 0 | -EPERM|-ESRCH|-EINVAL */
#define SYS_SWAP_PROBE     125 /* DDR-1190 A1.12: (op, va, len) -> P1a swap probe ops */
#define SYS_FSYNC          126 /* DDR-1190 A3.4: (fd) -> 0 | -EBADF|-EIO|-ENOMEM */
#define SYS_SYNC           127 /* DDR-1190 A3.4: () -> 0 | first error */
#define SYS_PCACHE_PROBE   128 /* DDR-1190 A3.7: (op, fd) -> count | 0 | -errno; sovereign */
#define SYS_PSI            124 /* DDR-1188 A6 P3, A8: (res 0 cpu | 1 io | 2 mem, cpu) -> 0..100 | -EINVAL */
#define SYS_MEM_SOFTLIMIT  129 /* DDR-1190 A4.4: (pid=0, bytes) -> 0 | -EPERM|-EINVAL; 0 bytes removes */
#define SYS_MLOCK          130 /* DDR-1190 A5.3: (addr, len) -> 0 | -EINVAL|-ENOMEM|-EPERM|-EIO */
#define SYS_MUNLOCK        131 /* DDR-1190 A5.3: (addr, len) -> 0 | -EINVAL|-ENOMEM */
#define SYS_FLOCK          133 /* DDR-1216 P1: (fd, op) -> 0 | -EAGAIN|-EINTR|-EINVAL|-EBADF|-ENOLCK */
#define SYS_FCNTL          134 /* DDR-1216 P1: (fd, cmd, arg); F_GETLK/F_SETLK/F_SETLKW only */
#define SYS_FCHMOD         135 /* DDR-1216 P2: (fd, mode) -> 0 | -EBADF|-EPERM|-EROFS|-EIO */
#define SYS_MKDIR          136 /* DDR-1218 A10: (path, mode) -> 0 | -ENOENT|-EEXIST|-EPERM|-ENOSYS|-EROFS|-ENOSPC|-EIO */
#define SYS_FSTRIM         137 /* DDR-1219 §3.2: (mount_path) -> sectors | -ENOSYS|-EPERM|-EIO */
#define SYS_SNAPSHOT       138 /* DDR-1219 §8.2: (path, op, arg); 0 create, 1 list, 2 open (read-only fd) */
#define SYS_GETRESID       139 /* DDR-1222 P1a: (uint32_t out[6]) -> 0 | -EFAULT; ruid euid suid rgid egid sgid */
#define SYS_SETRESUID      140 /* DDR-1222 P1a: (r, e, s), -1 keeps -> 0 | -EPERM */
#define SYS_SETRESGID      141 /* DDR-1222 P1a: (r, e, s), -1 keeps -> 0 | -EPERM */
#define SYS_GETGROUPS      142 /* DDR-1222 P1a: (n, out) -> count | -EINVAL|-EFAULT */
#define SYS_SETGROUPS      143 /* DDR-1222 P1a: (n, in) euid 0 only -> 0 | -EPERM|-EINVAL|-EFAULT */
#define SYS_FCHOWN         144 /* DDR-1222 P1b: (fd, uid, gid), -1 keeps -> 0 | -EBADF|-EPERM|-EROFS|-EIO */
#define SYS_UMASK          145 /* DDR-1222 P1a: (mask) -> the old mask */
#define SYS_SCFILTER       146 /* DDR-1225 P1: (const uint64_t allow[3], flags 0) -> 0 | -EINVAL|-EFAULT; only ever narrows */
#define SYS_UNSHARE        147 /* DDR-1225 P2, P4a: (NS_PID|NS_HOST|NS_NET) -> 0 | -EINVAL|-EPERM|-ENOMEM; NS_PID: the next children get a new process namespace; NS_HOST: an own hostname; NS_NET: an own, empty list of destinations */
#define SYS_HOSTNAME       148 /* DDR-1225 P2b: (buf, len, set); 0: read -> its length | -EINVAL|-EFAULT; 1: set -> 0 | -EINVAL|-EFAULT|-EPERM */
#define SYS_MOUNTNS        149 /* DDR-1225 P3: (path, hide, flags 0) -> 0 | -EINVAL|-EFAULT|-EPERM|-ENOENT|-ENOTDIR|-ENOSYS|-ENAMETOOLONG|-EAGAIN|-ENOMEM; path becomes the caller's /, only ever narrows */
#define SYS_USERMAP        150 /* DDR-1225 P4b: (base, count) -> 0 | -EINVAL|-EPERM; ids 0..count-1 inside are base.. outside, and all six ids become 0 inside; once, for good */
#define SYS_RGROUP         151 /* DDR-1225 P5a: (cpu, mem 0, io) -> 0 | -EINVAL|-EPERM|-EBUSY|-ENOMEM; the caller and all it starts share these rates: thousandths of a CPU, disk bytes a second; once, for good */
#define SYS_MAC            152 /* DDR-1225 P6a: (0, policy, len) load -> 0 | -EINVAL|-EFAULT|-EPERM|-EBUSY|-ENOENT|-ENOMEM; (1, profile, 0) enter, for good -> 0 | -ENOENT|-EINVAL|-EPERM|-EBUSY */
#define SYS_SOCK_CONNECT6  153 /* DDR-1239 P3: (const uint8_t addr[16], port) -> as SYS_SOCK_CONNECT | -EFAULT | -EINVAL */
#define SYS_NET_ALLOW6     154 /* (const uint8_t addr[16], port) -> as SYS_NET_ALLOW | -EFAULT | -EINVAL */
#define SYS_DNS_RESOLVE6   155 /* (name, uint8_t out[16], resolver) -> as SYS_DNS_RESOLVE, the IPv6 address */
#define SYS_FIREWALL       156 /* DDR-1240: (op, ptr, n) 1: n struct fw_rule replace the list -> 0; 2: copy at most n out -> how many there are; 3: uint64_t[2] packets dropped in, out -> 0 | -EPERM|-EINVAL|-EFAULT|-ENOMEM */
#define SYS_AUDIO          157 /* DDR-1241: (op, a, b, c), struct and ops below -> op's result | -ENODEV without a card */
#define SYS_INPUT_HELP     160 /* DDR-1245: (op, ptr or key, size or down), ops in keyhelp.h -> 0 | -errno */
#define SYS_UI             162 /* DDR-1254: (op, ptr or id, len) 1: list the windows, at most len bytes of struct ui_window -> how many there are; needs CAP_UI_READ. 2: type the text of the caller's approved action -> characters | -EAGAIN not decided | -EACCES|-ESRCH|-ENOENT|-EBUSY|-ENOSPC. 3: the first action from a number on (struct ui_action), sovereign -> 0 | -ESRCH. All: -EPERM|-EINVAL|-EFAULT */
#define SYS_SHELL          163 /* DDR-1254: (action, in, out) starts the shell in the sandbox that the caller's approved ACTION_SHELL names, with its own two pipe ends -> process number | -EAGAIN not decided | -EACCES|-ESRCH|-EINVAL|-EBADF|-EBUSY|-ENODEV|-ENOMEM|-EPERM */
#define SYS_TUNE           164 /* DDR-1254 P5: (0 get, knob) -> its value | (1 apply, action) by the agent whose approved ACTION_TUNE it is -> 0 | -EAGAIN|-EACCES|-ESRCH | (2 reset) sovereign -> 0; -EINVAL|-EPERM */
#define SYS_VM             161 /* DDR-1249: (op, handle, ptr, len), ops in virt/vm.h -> op's result | -ENODEV without AMD-V | -EPERM */
#define SYS_POWER          159 /* DDR-1243: (op, ptr or seconds, len), ops in powerctl.h -> 0 | -errno */
#define SYS_DISPLAY        158 /* DDR-1242: (op, ptr, len), ops in dispctl.h -> 0 | -errno */
#define SYS_LINK           132 /* DDR-1213 P5.1: (old, new) -> 0 | -ENOENT|-EEXIST|-EPERM|-EXDEV|-EROFS|-EMLINK|-EIO */
#define SYS_LEDGER         106 /* DDR-1150: (op, buf, len) sovereign-only; audit-head signing */
#define SYS_DNS_RESOLVE    103 /* (name, uint32_t *out, resolver) -> 0 | -EPERM|-EFAULT|-EINVAL|-ENAMETOOLONG|-ENODEV|-ENOENT|-ETIMEDOUT|-EAGAIN */
#define SYS_RENAME         95  /* (oldpath, newpath) -> 0 | -ENOENT|-EPERM|-EIO */
#define SYS_FTRUNCATE      94  /* (fd, len) -> 0 | -EBADF|-EINVAL|-EPERM|-EIO  */
#define SYS_VERIFY_AUDIT   93  /* (bad_idx_ptr) -> 0 intact | -EACCES broken | -EPERM */

#define CONSOLE_RES_ID 1ull   /* capability resource id for the console */

/* DDR-877 (item 19): six arguments, matching the SysV syscall register set
 * RDI/RSI/RDX/R10/R8/R9. Every handler takes all six even when it uses four —
 * a per-arity table would mean the dispatcher had to know each handler's
 * arity, and a wrong entry there reads a register the caller never set. */
typedef long (*syscall_fn)(long a1, long a2, long a3, long a4, long a5, long a6);

void syscall_init(void);                       /* program MSRs + register table */
void syscall_init_ap(void);                    /* cap-4: arm THIS CPU's SYSCALL MSRs */
void syscall_register(unsigned num, syscall_fn fn);
long syscall_dispatch(long num, long a1, long a2, long a3, long a4,
                      long a5, long a6);                              /* from asm */

/* The kernel stack top for SYSCALL entry lives in the percpu area at [gs:16]
 * (DDR-SMP-3b). The in-flight syscall's user-register snapshot (RSP/RIP,
 * callee-saved regs, RFLAGS — fork's child resume state) is per-CPU too:
 * `this_cpu()->u_*` (percpu.h), written by syscall_entry.asm (ADR-031 cap-4).
 * Valid only inside a syscall, on the syscall's own CPU. */
