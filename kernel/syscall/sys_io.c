/* kernel/syscall/sys_io.c — sys_read / sys_write (Phase 5b slice 3, ADR-022).
 *
 * fd-based I/O over the per-process fd table. stdout/stderr (FD_CONSOLE) write
 * through the kernel console via the validated copyin path; a bad fd is -EBADF
 * and a bad user buffer is -EFAULT (the kernel never faults on the user buffer).
 * sys_read is a stub until the VFS read path lands in slice 4.
 */
#include "cred.h"
#include "sys_io.h"
#include "sys_file.h"            /* DDR-782: O_APPEND (open flags, shared) */
#include "syscall.h"
#include "sched.h"
#include "fd.h"
#include "vfs.h"
#include "pipe.h"
#include "vdso_page.h"           /* ktime_mono_ns */
#include "irq.h"                /* DDR-994: g_ticks for the yield-stall window */
#include "signal.h"              /* DDR-805: SIGPIPE on a readerless pipe write */
#include "console.h"
#include "uaccess.h"
#include "errno.h"
#include "aether.h"               /* DDR-1221: auditlog_flush */
#include "pmm.h"                 /* DDR-764: 4 KiB bounce page for FD_VFS writes */
#include "aether.h"              /* DDR-1170: per-task byte budget */
#include "shm.h"                 /* DDR-1178 A4.8: no growth of a mapped file */

/* DDR-1213 P1: the FD_VFS write, with the description's offset lock held
 * (the caller takes it), so sharers' writes do not interleave or overlap. */
static long vfs_fd_write_locked(struct fd_entry *e, uint64_t uptr, long count) {
    struct vfs_ofd *o = e->ofd;
    if (e->flags & FD_RB_RO)
        return -EPERM;           /* DDR-1171: rollback task, existing file */
    /* DDR-782: O_APPEND. Re-position at end-of-file once per write() call,
     * before the chunk loop — that is the POSIX atomicity property (the whole
     * call lands at the end as one act), and it is what an lseek-at-open
     * append cannot give when writers share a file. */
    if (e->flags & O_APPEND)
        o->off = o->file->size;
    /* DDR-1178 A4.8: a mapped file may not grow; write-back would cut it
     * back to the size it had when mapped. In-place writes stay allowed. */
    if (shm_vfs_grow_refused(o->file, o->off, (uint64_t)count))
        return -EBUSY;
    uint64_t kp = pmm_alloc_page();
    if (!kp)
        return -ENOMEM;
    char *kbuf = (char *)(uintptr_t)kp;
    const uint32_t CHUNK = 4096;
    long total = 0, remaining = count;
    while (remaining > 0) {
        uint32_t chunk = (remaining > (long)CHUNK) ? CHUNK : (uint32_t)remaining;
        if (copyin(kbuf, (const void __user *)(uintptr_t)uptr, chunk) < 0) {
            pmm_free_page(kp);
            return total > 0 ? total : -EFAULT;
        }
        int w = vfs_write(e->cap, o->file, o->off, kbuf, chunk);
        if (w < 0) {
            pmm_free_page(kp);
            /* DDR-1089: PROPAGATE, do not flatten. This used to return -EIO
             * for every negative, which ERASED the distinction one layer
             * below -- so DDR-1089's split of sfs_write's seven conditions
             * would have been invisible to every ring-3 caller, and a gate
             * arm written against it would have been vacuous. Worse, -EIO
             * actively misleads: "mid-file overwrite is not implemented"
             * reported as an I/O error sends a reader to the block layer.
             *
             * The PARTIAL path is deliberately unchanged -- a write that
             * made progress still returns its short count, which is the
             * POSIX contract and what every existing caller reads. */
            return total > 0 ? total : w;
        }
        if (w == 0)
            break;                                  /* budget/space exhausted */
        o->off    += (uint64_t)w;
        total     += w;
        uptr      += (uint64_t)w;
        remaining -= w;
        if (w < (int)chunk)
            break;                                  /* short write */
    }
    pmm_free_page(kp);
    return total;
}

/* DDR-1265: so long may a write to the console go on before others get their turn. */
#define CON_TURN_NS 10000000ull

/* Write `count` (> 0) bytes from the user buffer at `uptr` to fd `e`, via the
 * validated copyin path (never a raw user dereference). Returns bytes written
 * (possibly short for a full pipe), or a negative errno when nothing was written.
 * Shared by sys_write and sys_writev (PROC-D). */
static long fd_write_user(struct fd_entry *e, uint64_t uptr, long count) {
    /* DDR-1182: an O_RDONLY file is refused before the DDR-1170 charge below,
     * so a refused write costs no budget and cannot end a budgeted task. */
    if (e->kind == FD_VFS && e->ofd && !fd_can_write(e))
        return -EBADF;
    /* DDR-1170: charged BEFORE any byte moves, on every fd kind, so a budgeted
     * task cannot emit past its limit by choosing a different descriptor. */
    if (count > 0 && aether_budget_charge(current_thread, TASK_BUDGET_BYTES,
                                          (uint64_t)count) < 0)
        sched_exit(137);                         /* never returns */
    if (e->kind == FD_CONSOLE) {
        char kbuf[256];
        long total = 0, remaining = count;
        uint64_t since = ktime_mono_ns();
        while (remaining > 0) {
            /* DDR-1265: a system call runs with interrupts off, so without this one
             * write stops the processor for as long as the port needs. yield() opens
             * them, and ends a killed process. */
            if (ktime_mono_ns() - since >= CON_TURN_NS) {
                yield();
                if (total > 0 && (signal_interruptible(current_thread) ||
                                  signal_fatal_pending(current_thread)))   /* A1.1 */
                    return total;
                since = ktime_mono_ns();
            }
            size_t chunk = (remaining > (long)sizeof kbuf) ? sizeof kbuf : (size_t)remaining;
            if (copyin(kbuf, (const void __user *)(uintptr_t)uptr, chunk) < 0)
                return total > 0 ? total : -EFAULT;   /* partial write or EFAULT */
            con_clean(kbuf, chunk);        /* HM10: delete */
            kwrite(kbuf, chunk);   /* whole chunk atomic vs. other CPUs' output */
            total     += (long)chunk;
            remaining -= (long)chunk;
            uptr      += chunk;
        }
        return total;
    }

    if (e->kind == FD_PIPE) {
        if (e->flags != PIPE_WRITE_END)
            return -EBADF;                        /* can't write the read end */
        char kbuf[256];
        long total = 0, remaining = count;
        while (remaining > 0) {
            size_t chunk = (remaining > (long)sizeof kbuf) ? sizeof kbuf : (size_t)remaining;
            if (copyin(kbuf, (const void __user *)(uintptr_t)uptr, chunk) < 0)
                return total > 0 ? total : -EFAULT;
            /* DDR-787: block while the ring is full, instead of silently
             * truncating at PIPE_SIZE. Bounded (S2) by the reader count, never by
             * a timeout: the moment the last reader closes there is nobody to
             * drain the ring, so waiting could never succeed and we fail with
             * -EPIPE. yield() matches the FD_CONSOLE blocking read already in
             * this file. */
            /* DDR-994: instrumented, not bounded. A reader that exists but
             * never reads leaves this spinning forever. */
            {   uint32_t n = 0; uint64_t t0 = g_ticks; int noted = 0;
                while (pipe_full(e->pipe) && pipe_readers(e->pipe) > 0) {
                    if (signal_interruptible(current_thread)) {   /* DDR-1174 */
                        yield_stall_done("pipe_write", n, g_ticks - t0, &noted);
                        return total > 0 ? total : -EINTR;
                    }
                    yield();
                    if (++n >= YIELD_STALL_SPINS && (g_ticks - t0) >= YIELD_STALL_TICKS)
                        yield_stall_note("pipe_write", n, g_ticks - t0, &noted);
                }
                yield_stall_done("pipe_write", n, g_ticks - t0, &noted);
            }
            if (pipe_readers(e->pipe) <= 0) {
                /* DDR-805: no readers left, so this write can never complete.
                 * Raise SIGPIPE on ourselves — syscall context, own TCB, so no
                 * lock is taken and S6 does not apply. Delivery happens on the
                 * next IRQ return to ring 3, which is deliberate: a thread that
                 * installed a handler must still observe -EPIPE from this call,
                 * and terminating inside the syscall would make that case
                 * unrepresentable.
                 *
                 * ONLY on the nothing-written branch. A partial write SUCCEEDED
                 * in part; killing the writer would discard output it
                 * legitimately produced, and the short count already tells the
                 * caller the pipe is closing. */
                if (total > 0)
                    return total;
                sig_raise(current_thread, SIGPIPE, 0, SI_KERNEL, 0);  /* DDR-1174 */
                return -EPIPE;
            }
            long w = pipe_write(e->pipe, kbuf, chunk);
            if (w < 0)
                break;
            if (w == 0)
                continue;                         /* DDR-1255: another writer was faster; PL4: break */
            total += w; uptr += (uint64_t)w; remaining -= w;
            if (w < (long)chunk) {
                /* Partial: the ring filled mid-chunk. Re-copy the remainder on
                 * the next iteration rather than dropping it (the old bug). */
                continue;
            }
        }
        return total;
    }

    /* DDR-744/764: FD_VFS write — persist to the backing file through the
     * cap-gated VFS. Chunked copyin, advancing the fd offset by the bytes actually
     * written. vfs_write enforces CAP_FS_WRITE + the per-process write budget; a
     * backend short-write ends the loop (returns the partial). DDR-764: the chunk
     * is one 4 KiB block (from a PMM page, not the 16 KiB kernel stack) — 16x
     * fewer vfs_write iterations, and each SFS extent now holds a full block so a
     * ring-3 SFS file reaches 4 extents * 4 KiB = 16 KiB instead of ~1 KiB. */
    if (e->kind == FD_VFS && e->ofd) {
        vfs_ofd_lock(e->ofd);
        long r = vfs_fd_write_locked(e, uptr, count);
        vfs_ofd_unlock(e->ofd);
        return r;
    }

    return -EBADF;
}

void con_clean(char *b, uint64_t n) {
    if (!sched_of_agent(current_thread))
        return;
    for (uint64_t i = 0; i < n; i++)
        if ((b[i] < 0x20 || b[i] > 0x7e) && b[i] != '\n' && b[i] != '\t')
            b[i] = '?';
}

static long sys_write(long fd, long ubuf, long count, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    if (count < 0)
        return -EINVAL;
    if (count == 0)
        return 0;

    /* DDR-948: count the ATTEMPT, before any fd validation, so sys_exit can
     * separate "the agent never tried to write" (main not entered) from
     * "it tried and the output vanished". */
    current_thread->dbg_writes++;

    struct fd_entry *e = fd_get(current_thread, (int)fd);
    if (!e) {
        /* DDR-946: name the FIRST rejected write per thread. A ring-3 printf
         * whose fd is unwired returns -EBADF, musl discards it, and the process
         * runs to a normal exit(0) with NO output — indistinguishable in the
         * serial log from "main was never entered". This line is emitted from
         * the kernel so it cannot be swallowed by the very path under suspicion.
         * First occurrence only: a process looping on a bad fd must not flood
         * the log (same volume discipline as DDR-941's on-change BTN_STATE). */
        if (!current_thread->dbg_ebadf_seen) {
            current_thread->dbg_ebadf_seen = 1;
            kputs("[fd] write EBADF pid=");
            kputdec((uint64_t)current_thread->pid);
            kputs(" fd=");
            kputdec((uint64_t)(uint32_t)fd);
            kputs("\r\n");
        }
        return -EBADF;
    }
    return fd_write_user(e, (uint64_t)ubuf, count);
}

/* sys_writev (PROC-D, ADR-023) — gather write over an iovec array. Each iovec's
 * base/len is validated by the fd_write_user copyin path; the array itself is
 * copied in (never raw-dereferenced). musl stdio issues this with 2 iovecs. */
#define SYS_IOV_MAX 16
struct user_iovec { uint64_t base; uint64_t len; };

static long sys_writev(long fd, long uiov, long iovcnt, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    /* DDR-948: musl stdio issues writev, not write (see the comment above), so
     * a counter that only covered sys_write would read 0 on every run and prove
     * nothing. Count the attempt here too, before validation. */
    current_thread->dbg_writes++;
    if (iovcnt < 0 || iovcnt > SYS_IOV_MAX)
        return -EINVAL;
    if (iovcnt == 0)
        return 0;

    struct fd_entry *e = fd_get(current_thread, (int)fd);
    if (!e)
        return -EBADF;

    struct user_iovec iov[SYS_IOV_MAX];
    if (copyin(iov, (const void __user *)(uintptr_t)uiov,
               (size_t)iovcnt * sizeof iov[0]) < 0)
        return -EFAULT;

    /* DDR-1056: the console gets ONE kwrite for the whole gather.
     *
     * musl NEVER issues a one-iovec writev: __stdio_write always passes two --
     * the bytes already in the stdio buffer, and the new bytes -- so a printf
     * flushed through the per-iovec loop below reached the console as TWO
     * separate g_console_lock acquisitions, with a gap in the middle that any
     * other CPU's printer could occupy. That is DDR-1055's defect reached
     * through a different door, and it applies to every musl-linked program
     * here: the compositor, PRISM, term, cmusl, agent_base, init.
     *
     * (stdout is FULLY buffered in this system, not line-buffered: musl's
     * __stdout_write falls back to lbf = -1 when ioctl(TIOCGWINSZ) fails, and
     * this kernel registers no SYS_IOCTL at all -- so bytes do accumulate
     * between flushes and the two-iovec case is the normal one.)
     *
     * GATHER_MAX is 256 -- deliberately fd_write_user's OWN chunk size, not
     * musl's 1024-byte BUFSIZ. Gathering into a larger buffer would hold
     * g_console_lock, and therefore interrupts, across up to 1024 UART
     * busy-waits instead of today's 256: a four-fold increase in the masked
     * window on the hottest output path in the system, which is exactly the
     * cost DDR-1047 refused to pay near a timing-sensitive AP freeze. At 256
     * the masked window is UNCHANGED from today's maximum and every measured
     * line still fits in one write (the longest is about 90 bytes). A larger
     * write falls through to the per-iovec loop -- it is already split by that
     * same 256-byte chunking, so gathering it would buy nothing. Recorded as a
     * residual, not hidden: a console line longer than 256 bytes is still
     * several acquisitions and no gate asserts one. */
    if (e->kind == FD_CONSOLE) {
        enum { GATHER_MAX = 256 };
        uint64_t need = 0;
        for (long i = 0; i < iovcnt; i++)
            need += iov[i].len;
        /* THE BOUND ON `at` IS ENFORCED BY copyin, NOT BY THIS TEST --
         * DDR-1109 sec.2.4(a). `need` is a sum of up to SYS_IOV_MAX uint64
         * lengths, so a WRAPPED sum can land in (0, GATHER_MAX] while a term is
         * enormous, and then `at + len <= need` does not hold.
         *
         * It is safe today, and the margin is MEASURED rather than asserted:
         * SYS_IOV_MAX is 16, so an overflowing term is at least 2^64/16 = 2^60,
         * against VMM_USER_MAX = 0x10000000000 = 2^40 (vmm.h:29) -- a factor of
         * 2^20 -- and vmm_user_range_ok rejects such a length before copyin
         * writes a byte.
         *
         * SO DO NOT REPLACE THE copyin BELOW WITH A memcpy, however thoroughly
         * the source has already been validated: the overflow protection would
         * go with it, SILENTLY, and `at` would run past gather[GATHER_MAX] on
         * the kernel stack.
         *
         * A per-term `len > GATHER_MAX` guard would make this self-sufficient
         * and is deliberately NOT added: it changes nothing for any input that
         * reaches here (a single len above 256 already disqualifies the gather
         * whenever the sum does not wrap), and NO GATE COULD TELL THE TWO
         * VERSIONS APART because copyin refuses either way -- an unfalsifiable
         * change to the hottest output path in the system, which is the shape
         * DDR-1082 costed and refused. The dependency is recorded here instead,
         * where the edit that would break it happens. */
        if (need > 0 && need <= (uint64_t)GATHER_MAX) {
            /* DDR-1170: this path emits WITHOUT going through fd_write_user, so
             * it charges the byte budget itself. Measured: before this line a
             * budgeted task's musl fflush (always a two-iovec writev) wrote to
             * the console uncharged -- smoke-taskbudget's B arm read 5120, i.e.
             * five 1 KiB pipe writes and NOT the agent's start line. */
            if (aether_budget_charge(current_thread, TASK_BUDGET_BYTES, need) < 0)
                sched_exit(137);                 /* never returns */
            char gather[GATHER_MAX];
            uint64_t at = 0;
            for (long i = 0; i < iovcnt; i++) {
                if (iov[i].len == 0)
                    continue;
                if (copyin(gather + at, (const void __user *)(uintptr_t)iov[i].base,
                           (size_t)iov[i].len) < 0)
                    return -EFAULT;      /* nothing emitted yet, so this is clean */
                at += iov[i].len;
            }
            con_clean(gather, at);         /* HM11: delete */
            kwrite(gather, at);
            return (long)at;
        }
    }

    /* DDR-1213 P1 (Codex on #191): an FD_VFS writev holds the description's
     * lock across ALL its vectors. Taking it per vector (through
     * fd_write_user) let another sharer advance the shared offset between
     * two vectors, so one writev's buffers could end up interleaved. */
    if (e->kind == FD_VFS && e->ofd) {
        long vt = 0;
        vfs_ofd_lock(e->ofd);
        for (long i = 0; i < iovcnt; i++) {
            if (iov[i].len == 0)
                continue;
            if (iov[i].len > (uint64_t)__INT32_MAX__) {
                if (vt == 0) vt = -EINVAL;
                break;
            }
            /* DDR-1213 P1.3: what fd_write_user does per call, in its order:
             * the access mode first (a refused write costs no budget), then
             * the DDR-1170 charge before any byte moves. */
            if (!fd_can_write(e)) {
                if (vt == 0) vt = -EBADF;
                break;
            }
            if (aether_budget_charge(current_thread, TASK_BUDGET_BYTES,
                                     (uint64_t)iov[i].len) < 0) {
                vfs_ofd_unlock(e->ofd);
                sched_exit(137);                      /* never returns */
            }
            long w = vfs_fd_write_locked(e, iov[i].base, (long)iov[i].len);
            if (w < 0) {
                if (vt == 0) vt = w;
                break;
            }
            vt += w;
            if (w < (long)iov[i].len)
                break;                                /* short write */
        }
        vfs_ofd_unlock(e->ofd);
        return vt;
    }

    long total = 0;
    for (long i = 0; i < iovcnt; i++) {
        if (iov[i].len == 0)
            continue;
        if (iov[i].len > (uint64_t)__INT32_MAX__)     /* sane per-iovec bound */
            return total > 0 ? total : -EINVAL;
        long w = fd_write_user(e, iov[i].base, (long)iov[i].len);
        if (w < 0)
            return total > 0 ? total : w;             /* EFAULT/EBADF */
        total += w;
        if (w < (long)iov[i].len)
            break;                                    /* short write (pipe full) */
    }
    return total;
}

/* DDR-1213 P1: the FD_VFS read, with the description's offset lock held, so
 * two sharers reading at once get disjoint ranges. */
static long vfs_fd_read_locked(struct fd_entry *e, uint64_t ubuf, long count) {
    struct vfs_ofd *o = e->ofd;
    if (!fd_can_read(e))
        return -EBADF;                              /* DDR-1182: O_WRONLY */
    if (count == 0)
        return 0;
    char kbuf[256];
    long total = 0, remaining = count;
    uint64_t uptr = (uint64_t)ubuf;
    while (remaining > 0) {
        uint32_t chunk = (remaining > (long)sizeof kbuf) ? (uint32_t)sizeof kbuf
                                                         : (uint32_t)remaining;
        int n = vfs_read(e->cap, o->file, o->off, kbuf, chunk);
        if (n < 0)
            return total > 0 ? total : -EIO;
        if (n == 0)
            break;                                  /* EOF */
        if (copyout((void __user *)(uintptr_t)uptr, kbuf, (size_t)n) < 0)
            return total > 0 ? total : -EFAULT;
        o->off    += (uint64_t)n;
        total     += n;
        uptr      += (uint64_t)n;
        remaining -= n;
        if (n < (int)chunk)
            break;                                  /* short read = EOF */
    }
    return total;
}

static long sys_read(long fd, long ubuf, long count, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    if (count < 0)
        return -EINVAL;
    struct fd_entry *e = fd_get(current_thread, (int)fd);
    if (!e)
        return -EBADF;

    if (e->kind == FD_VFS && e->ofd) {
        vfs_ofd_lock(e->ofd);
        long r = vfs_fd_read_locked(e, (uint64_t)ubuf, count);
        vfs_ofd_unlock(e->ofd);
        return r;
    }

    if (e->kind == FD_PIPE) {
        if (e->flags == PIPE_WRITE_END)
            return -EBADF;                        /* can't read the write end */
        if (count == 0)
            return 0;
        char kbuf[256];
        long total = 0, remaining = count;
        uint64_t uptr = (uint64_t)ubuf;
        while (remaining > 0) {
            uint64_t chunk = (remaining > (long)sizeof kbuf) ? sizeof kbuf : (uint64_t)remaining;
            /* DDR-787: block while the ring is empty and a writer still exists,
             * instead of reporting EOF the instant it happens to be empty — that
             * made `a | b` timing-dependent, so b could print nothing if it was
             * scheduled first. Bounded (S2) by the writer count: once the last
             * writer closes, nothing can ever arrive, and an empty ring is a
             * genuine EOF. Only wait when we have delivered nothing yet, so a
             * partially-satisfied read returns promptly. */
            if (total == 0)
                /* DDR-994: instrumented, not bounded. A writer that exists
                 * but never writes leaves this spinning forever. */
                {   uint32_t n = 0; uint64_t t0 = g_ticks; int noted = 0;
                    while (!pipe_has_data(e->pipe) && pipe_writers(e->pipe) > 0) {
                        if (signal_interruptible(current_thread)) {   /* DDR-1174 */
                            yield_stall_done("pipe_read", n, g_ticks - t0, &noted);
                            return -EINTR;   /* total == 0 on this path */
                        }
                        yield();
                        if (++n >= YIELD_STALL_SPINS && (g_ticks - t0) >= YIELD_STALL_TICKS)
                            yield_stall_note("pipe_read", n, g_ticks - t0, &noted);
                    }
                    yield_stall_done("pipe_read", n, g_ticks - t0, &noted);
                }
            long r = pipe_read(e->pipe, kbuf, chunk);
            /* DDR-1255: another reader was faster. The writers first: once there
             * is none, nothing can arrive any more. PL5: 0 && */
            if (r == 0 && total == 0 && (pipe_writers(e->pipe) > 0 || pipe_has_data(e->pipe)))
                continue;
            if (r <= 0)
                break;                            /* empty + no writers = EOF */
            if (copyout((void __user *)(uintptr_t)uptr, kbuf, (size_t)r) < 0)
                return total > 0 ? total : -EFAULT;
            total += r; uptr += (uint64_t)r; remaining -= r;
            if (r < (long)chunk)
                break;
        }
        return total;
    }

    if (e->kind == FD_CONSOLE) {
        /* 5e (ADR-024 §D1): blocking console read. Poll COM1 RX, yielding while
         * empty so other threads run; return once >=1 byte arrives, draining any
         * already-buffered bytes up to `count`. No echo / line discipline here —
         * the shell owns the line. */
        if (count == 0)
            return 0;
        char kbuf[256];
        long n = 0;
        for (;;) {
            /* DDR-1174: nothing read yet. Asked before the console, so that a
             * thread whose process is ending takes no byte along (DDR-1249 8.1). */
            if (signal_interruptible(current_thread) || signal_kill_pending(current_thread))
                return -EINTR;
            int c = kgetc_nb();
            if (c >= 0) { kbuf[n++] = (char)c; break; }
            yield();
        }
        while (n < count && n < (long)sizeof kbuf) {
            int c = kgetc_nb();
            if (c < 0)
                break;
            kbuf[n++] = (char)c;
        }
        if (copyout((void __user *)(uintptr_t)ubuf, kbuf, (size_t)n) < 0)
            return -EFAULT;
        return n;
    }

    return -EBADF;
}

/* SYS_DMESG (DDR-750): copy the recent kernel log to a user buffer. No cap,
 * but euid 0 only (DDR-1222 A4). Capped at 4 KiB per call;
 * staged into a kernel buffer under klog's lock, then copyout (never a user
 * fault under the log lock). */
static long sys_dmesg(long ubuf, long max, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    if (!cred_logs_ok())
        return -EPERM;                       /* DDR-1222 A4 */
    if (max <= 0)
        return 0;
    char kbuf[4096];
    uint32_t want = (max > (long)sizeof kbuf) ? (uint32_t)sizeof kbuf : (uint32_t)max;
    uint32_t n = klog_read(kbuf, want);
    if (n && copyout((void __user *)(uintptr_t)ubuf, kbuf, n) < 0)
        return -EFAULT;
    return (long)n;
}

/* ---- DDR-1190 A3.4, A3.7: fsync, sync, and the page-cache probe ---------- */

static long sys_fsync(long a_fd, long a2, long a3, long a4, long a5, long a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    struct fd_entry *e = fd_get(current_thread, (int)a_fd);
    if (!e || e->kind != FD_VFS || !e->ofd)
        return -EBADF;
    struct vfs_ofd *o = e->ofd;   /* DDR-1213 P1: a sharer's write is not torn */
    vfs_ofd_lock(o);
    int r = vfs_fsync(o->file);
    vfs_ofd_unlock(o);
    return r;
}

/* DDR-1221 §2.3: sync includes the durable audit log, flushed first. */
static long sys_sync(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    int a = auditlog_flush();                      /* L1: 0 */
    int r = vfs_sync_all();
    return a ? a : r;
}

/* Sovereign only: DISCARD drops dirty pages unwritten, a test tool (A3.7). */
static long sys_pcache_probe(long a_op, long a_fd, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (!t || !t->is_sovereign)
        return -EPERM;
    struct fd_entry *e = fd_get(t, (int)a_fd);
    if (!e || e->kind != FD_VFS || !e->ofd)
        return -EBADF;
    return vfs_pcache_probe((int)a_op, e->ofd->file);
}

void sys_io_register(void) {
    syscall_register(SYS_FSYNC, sys_fsync);            /* DDR-1190 A3.4 */
    syscall_register(SYS_SYNC, sys_sync);
    syscall_register(SYS_PCACHE_PROBE, sys_pcache_probe);   /* A3.7 */
    syscall_register(SYS_READ, sys_read);
    syscall_register(SYS_WRITE, sys_write);
    syscall_register(SYS_WRITEV, sys_writev);
    syscall_register(SYS_DMESG, sys_dmesg);      /* DDR-750 */
}
