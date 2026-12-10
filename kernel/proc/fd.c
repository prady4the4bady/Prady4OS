/* kernel/proc/fd.c — per-process file-descriptor table (Phase 5b, ADR-022). */
#include "fd.h"
#include "sched.h"
#include "kheap.h"
#include "vfs.h"       /* struct vfs_ofd (DDR-1213 P1) */
#include "pipe.h"      /* pipe_close / pipe_incref (FD_PIPE) */
#include "shm.h"       /* shm_hold / shm_unhold (FD_SHM, DDR-1178 A3) */

void fd_table_init(struct fd_table *t) {
    for (int i = 0; i < FD_MAX; i++) {
        t->e[i].kind  = FD_NONE;
        t->e[i].off   = 0;
        t->e[i].mnt   = -1;
        t->e[i].ofd   = 0;
        t->e[i].pipe  = 0;
        t->e[i].epoll = 0;
        t->e[i].cap   = 0;
        t->e[i].flags = 0;
    }
}

void fd_init_std(struct fd_table *t) {
    /* stdin/stdout/stderr -> console. Console writes go straight to the kernel
     * console (the process's stdout), so no capability handle is needed here. */
    for (int i = 0; i < 3; i++) {
        t->e[i].kind = FD_CONSOLE;
        t->e[i].cap  = 0;
    }
}

int fd_alloc(struct tcb *t) {
    if (!t)
        return -1;
    for (int i = 0; i < FD_MAX; i++)
        if (t->fdt.e[i].kind == FD_NONE)
            return i;
    return -1;
}

struct fd_entry *fd_get(struct tcb *t, int fd) {
    if (!t || fd < 0 || fd >= FD_MAX)
        return 0;
    if (t->fdt.e[fd].kind == FD_NONE)
        return 0;
    return &t->fdt.e[fd];
}

void fd_free(struct tcb *t, int fd) {
    if (!t || fd < 0 || fd >= FD_MAX)
        return;
    struct fd_entry *e = &t->fdt.e[fd];
    if (e->kind == FD_PIPE && e->pipe) {
        /* DDR-787: drop the reference on THIS fd's end; frees once both are 0.
         * Dropping the last writer is what lets a blocked reader see EOF. */
        pipe_close(e->pipe, e->flags == PIPE_WRITE_END);
    } else if (e->kind == FD_EPOLL && e->epoll) {
        kfree(e->epoll);              /* sole owner (not inherited/dup'd) */
    } else if (e->kind == FD_SHM) {
        shm_unhold(e->mnt);           /* DDR-1178 A3.2: this entry's hold */
    } else if (e->kind == FD_VFS && e->ofd) {
        vfs_ofd_put(e->ofd);          /* DDR-1213 P1: the last drop frees it */
    }
    e->ofd   = 0;
    e->pipe  = 0;
    e->epoll = 0;
    e->kind  = FD_NONE;
    e->off   = 0;
    e->mnt   = -1;
    e->cap   = 0;
    e->flags = 0;
}

int fd_clone(struct tcb *src, struct tcb *dst) {
    if (!src || !dst)
        return -1;
    for (int i = 0; i < FD_MAX; i++) {
        struct fd_entry *se = &src->fdt.e[i];
        struct fd_entry *de = &dst->fdt.e[i];
        *de = *se;                                   /* scalar fields + (maybe) ptr */
        if (se->kind == FD_EPOLL) {
            de->kind = FD_NONE;                      /* epoll fds are not inherited */
            de->epoll = 0;
        } else if (se->kind == FD_PIPE && se->pipe) {
            /* DDR-787: the child's copy holds the same END as the parent's fd. */
            pipe_incref(se->pipe, se->flags == PIPE_WRITE_END);
        } else if (se->kind == FD_SHM) {
            shm_hold(se->mnt);                       /* DDR-1178 A3.2: one per entry */
        } else if (se->kind == FD_VFS && se->ofd) {
            /* MUTANT V1 (DDR-1213 P1): fork copies the description again. */
            struct vfs_ofd *n = vfs_ofd_new(&se->ofd->file);
            if (!n)
                return -1;
            n->off = se->ofd->off;
            de->ofd = n;
        }
    }
    return 0;
}
