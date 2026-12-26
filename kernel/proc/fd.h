/* kernel/proc/fd.h — per-process file-descriptor table (Phase 5b, ADR-022).
 * ===========================================================================
 * Each process (TCB) carries a fixed FD_MAX-entry table. fds 0/1/2 are pre-wired
 * to the kernel console (stdin/stdout/stderr); higher fds are bound to VFS files
 * by sys_open (slice 4). The capability that authorized an fd is stored in the
 * entry, so NCS enforcement survives under the POSIX fd API: open checks the
 * process FS capability, and read/write/lseek/fstat use the stored handle.
 *
 * An FD_VFS entry holds a *pointer* to a shared, reference-counted open file
 * description (struct vfs_ofd, DDR-1213 P1), so this header — pulled into the
 * widely-included sched.h — stays light and does not drag vfs.h across the
 * tree. The description holds the open file and the offset.
 * ===========================================================================
 */
#pragma once
#include <stdint.h>
#include "cap.h"

struct vfs_ofd;        /* forward decl: FD_VFS entries share one (P1)    */
struct tcb;            /* forward decl: fd ops take the owning thread     */
struct pipe;           /* forward decl: FD_PIPE entries reference a pipe  */
struct epoll;          /* forward decl: FD_EPOLL entries reference one    */

#define FD_MAX 64

enum fd_kind {
    FD_NONE = 0,       /* free slot                                       */
    FD_CONSOLE,        /* stdin/stdout/stderr -> kernel console           */
    FD_VFS,            /* regular file backed by the VFS (slice 4)        */
    FD_PIPE,           /* anonymous pipe end (PROC-A)                     */
    FD_EPOLL,          /* epoll instance (PROC-B)                         */
    FD_SHM,            /* shm_open(SHM_ANON) object (DDR-1178 A3); the
                        * object index is kept in `mnt`, so the entry and
                        * struct tcb keep their size                     */
};

struct fd_entry {
    int              kind;     /* enum fd_kind                            */
    uint64_t         off;      /* byte offset (not FD_VFS: its offset is
                                * ofd->off, shared by every sharer)       */
    int              mnt;      /* owning mount id (FD_VFS) / object (FD_SHM) */
    struct vfs_ofd  *ofd;      /* open file description (FD_VFS)          */
    struct pipe     *pipe;     /* shared pipe object (FD_PIPE)            */
    struct epoll    *epoll;    /* epoll instance (FD_EPOLL)               */
    cap_t            cap;      /* capability authorizing this fd          */
    int              flags;    /* open flags (FD_VFS) / PIPE_WRITE_END    */
};

/* DDR-1182: the open access mode lives in the low two bits of an FD_VFS
 * entry's flags (Linux values: O_RDONLY 0, O_WRONLY 1, O_RDWR 2; 3 is refused
 * by sys_open). Every FD_VFS read and write path asks these two helpers, so no
 * path carries its own copy of the comparison. */
#define FD_ACC_MASK 3
static inline int fd_can_read(const struct fd_entry *e)  { return (e->flags & FD_ACC_MASK) != 1; }
static inline int fd_can_write(const struct fd_entry *e) { return (e->flags & FD_ACC_MASK) != 0; }

struct fd_table {
    struct fd_entry e[FD_MAX];
};

/* Initialize a table to all-free (called for every thread). */
void fd_table_init(struct fd_table *t);

/* Pre-wire fds 0/1/2 to the console (called for user threads). */
void fd_init_std(struct fd_table *t);

/* Lowest free fd index, or -1 if the table is full. */
int  fd_alloc(struct tcb *t);

/* Entry for `fd` if it is in range and in use, else NULL. */
struct fd_entry *fd_get(struct tcb *t, int fd);

/* Release an fd, dropping its reference on an FD_VFS description. */
void fd_free(struct tcb *t, int fd);
void fd_free_ex(struct tcb *t, int fd, int posix);   /* DDR-1216 P1.3 */

/* fork: copy every fd entry from `src` to `dst`. An FD_VFS entry takes a
 * reference on the same open file description (DDR-1213 P1), so parent and
 * child share one offset, as POSIX requires; each closes independently.
 * Returns 0; it allocates nothing, so it cannot fail once both are valid. */
int fd_clone(struct tcb *src, struct tcb *dst);
