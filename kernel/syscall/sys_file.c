/* kernel/syscall/sys_file.c — sys_open / sys_close / sys_fstat (Phase 5b slice 4).
 *
 * Bridges the POSIX fd API to the capability-gated VFS. The process is granted
 * an FS capability + a root mount at load time (elf_load); open resolves the
 * (copyin'd) path against that mount, allocates an fd, and records the open file
 * + the authorizing capability in the fd entry. read/lseek/fstat then operate on
 * the fd, so NCS enforcement survives under the POSIX surface (ADR-022).
 *
 * Path resolution is single-root for 5b (the process root mount); a full
 * mount-point namespace is deferred (docs/build_status.md DEFERRED).
 */
#include "sys_file.h"
#include "syscall.h"
#include "sched.h"
#include "fd.h"
#include "vfs.h"
#include "stat.h"
#include "uaccess.h"
#include "errno.h"
#include "kheap.h"
#include "string.h"
#include "aether.h"     /* DDR-1171: rollback-task refusals + create log */
#include "shm.h"        /* DDR-1178 A3: ftruncate/fstat of an FD_SHM */
#include "cred.h"       /* DDR-1222 P1b */
#include "mac.h"        /* DDR-1225 P6a */

#define PATH_MAX 256

/* DDR-1178 A4.2: a file with a live shared mapping (a FILE object) is busy.
 * Shrinking, removing or renaming it would leave its write-back aimed at freed
 * clusters or a freed directory entry (fat32_write rewrites the entry, A4.1).
 * Not atomic against an mmap racing this check; a single CPU cannot reach that
 * window from one thread (recorded in A4.6). */
static int file_busy(const struct vfs_file *f) {
    uint64_t id;
    if (!shm_file_any(f->mnt) || vfs_ident(f, &id) != 0)
        return 0;
    return shm_file_busy(f->mnt, id);
}

/* DDR-1258 4.3: the volume a call works on. The names of the mount points are not
 * followed for a process on another root (DDR-1213 P4.1), so the daemon, whose root is
 * the volume of its policy, has to say it. LI12: 0 && */
static int vol_of(const struct tcb *t, int agents) {
    if (agents && !t->is_sovereign)
        return -EPERM;
    int m = agents ? vfs_default_mnt() : t->root_mnt;
    return m < 0 ? -ENOENT : m;
}

static int path_busy(struct tcb *t, int mnt, const char *path) {
    /* DDR-1213 P4.1: a path may resolve on another mount (/sfs/...), so the
     * test is file_busy's, on the opened file's own mount, not the root's. */
    struct vfs_file tmp;
    if (vfs_open_want(t->fs_cap, mnt, path, DAC_W, &tmp) != 0)
        return 0;                              /* absent: nothing maps it; or its
                                                * profile refuses, as the call will */
    return file_busy(&tmp);
}

static long sys_open(long upath, long flags, long mode, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    struct tcb *t = current_thread;
    int mnt = vol_of(t, (flags & O_AGENTVOL) != 0);
    if (mnt < 0)
        return mnt;                           /* no filesystem available, or not allowed */
    /* DDR-1182: the access mode is enforced. Mode 3 has no meaning; and a
     * read-only open never modifies the file, so O_TRUNC with it is refused
     * before anything is looked up (POSIX leaves this case unspecified). */
    if ((flags & FD_ACC_MASK) == FD_ACC_MASK)
        return -EINVAL;
    if ((flags & FD_ACC_MASK) == O_RDONLY && (flags & O_TRUNC))
        return -EACCES;

    char path[PATH_MAX];
    if (copyinstr(path, (const void __user *)(uintptr_t)upath, sizeof path, 0) < 0)
        return -EFAULT;

    int fd = fd_alloc(t);
    if (fd < 0)
        return -EMFILE;

    /* DDR-1213 P1: the open file description is made by the lookup itself;
     * P2b binds it to the file's inode in the same mount-lock hold. Every
     * failure below drops it (vfs_ofd_put frees it). */
    struct vfs_ofd *o = 0;
    /* DDR-1222 P1b: the access the discretionary check asks for. */
    int acc = (int)(flags & FD_ACC_MASK);
    int want = (acc == O_RDONLY ? DAC_R : acc == O_WRONLY ? DAC_W : DAC_R | DAC_W) |
               ((flags & O_TRUNC) ? DAC_W : 0);

    /* DDR-744: create-if-absent. Try the plain open first; only on failure with
     * O_CREAT set do we create (needs CAP_FS_WRITE, which vfs_create enforces). */
    int r0 = vfs_open_desc(t->fs_cap, mnt, path, 0, want, 0, &o);
    if (r0 == -EACCES || r0 == -ENOTDIR || r0 == -EROFS)
        return r0;                            /* DDR-1222 P1b: not "absent" */
    int existed = (r0 == 0);
    if (existed && (flags & O_CREAT) && (flags & O_EXCL)) {      /* DDR-1258; LI10: 0 && */
        vfs_ofd_put(o);
        return -EEXIST;
    }
    /* DDR-1171: a rollback task may only do what can be undone. O_TRUNC on an
     * existing file destroys data, and a create needs a log slot BEFORE it
     * happens -- an untracked create is worse than a refused one. */
    if (t->rb_log) {
        if (existed && (flags & O_TRUNC)) {
            vfs_ofd_put(o);
            return -EPERM;
        }
        if (!existed && (flags & O_CREAT)) {
            int rr = aether_rb_room(t, path);
            if (rr)
                return rr;
        }
    }
    if (!existed) {
        if (!(flags & O_CREAT))
            return -ENOENT;
        int r1 = vfs_open_desc(t->fs_cap, mnt, path, 1, want, (uint32_t)mode, &o);
        if (r1 != 0)                          /* DDR-1222 P1b: -EACCES stays */
            return r1 == -EACCES || r1 == -EROFS || (r1 == -EEXIST && (flags & O_EXCL)) ? r1 : -ENOENT;
    }                       /* fd_alloc doesn't claim the slot
                                               * until e->kind is set below */

    /* DDR-1213 P2b: O_TRUNC truncates the file every description of it
     * shares, not the name (POSIX). CAP_FS_WRITE is enforced by vfs_truncate,
     * so a read-only opener cannot truncate; a driver without truncate
     * (ext4) refuses. */
    if (existed && (flags & O_TRUNC)) {
        if (file_busy(o->file)) {              /* DDR-1178 A4.2 */
            vfs_ofd_put(o);
            return -EBUSY;
        }
        if (vfs_truncate(t->fs_cap, o->file, 0) != 0) {
            vfs_ofd_put(o);
            return -EIO;
        }
    }

    /* DDR-1171: log the create now that it happened. An EXISTING file the task
     * did not create is opened read-only in effect: this kernel does not enforce
     * the open access mode (every FD_VFS fd is writable), so the refusal has to
     * ride on the fd and be checked at the write paths. */
    int rb_ro = 0;
    if (t->rb_log) {
        if (!existed)
            aether_rb_created(t, path);
        else if (!aether_rb_is_created(t, path))
            rb_ro = FD_RB_RO;
    }

    struct fd_entry *e = &t->fdt.e[fd];
    e->kind  = FD_VFS;
    e->ofd   = o;
    e->off   = 0;                             /* unused for FD_VFS (o->off) */
    e->mnt   = mnt;
    e->cap   = t->fs_cap;
    e->flags = (int)flags | rb_ro;
    return fd;
}

static long sys_close(long fd, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    if (!fd_get(current_thread, (int)fd))
        return -EBADF;
    fd_free(current_thread, (int)fd);         /* drops the fd's description */
    return 0;
}

static long sys_fstat(long fd, long ustat, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    struct fd_entry *e = fd_get(current_thread, (int)fd);
    if (!e)
        return -EBADF;

    struct stat st;
    memset(&st, 0, sizeof st);
    if (e->kind == FD_VFS && e->ofd) {
        st.st_size    = (int64_t)e->ofd->file->size;
        /* DDR-1189 A5 P3b-3: a file identity, because musl's ld.so takes a
         * library whose st_dev/st_ino match a loaded one as already loaded.
         * Both 0 (as before) made every library match ld.so's own entry. Never
         * 0 here; a mount with no ident op keeps 0/0 (none exists today). */
        uint64_t id;
        if (vfs_ident(e->ofd->file, &id) == 0) {
            st.st_dev = (uint64_t)e->ofd->file->mnt + 1;
            st.st_ino = id + 1;
        }
        uint32_t md, uid, gid;                 /* DDR-1216 P2 */
        vfs_getattr(e->ofd->file, &md, &uid, &gid);
        st.st_mode    = S_IFREG | md;
        st.st_uid     = uid;
        st.st_gid     = gid;
        st.st_nlink   = (uint64_t)vfs_links(e->ofd->file);   /* DDR-1213 P5.1 */
        st.st_blksize = 4096;
        st.st_blocks  = (int64_t)((e->ofd->file->size + 511) / 512);
    } else if (e->kind == FD_SHM) {
        st.st_size = (int64_t)shm_obj_npages(e->mnt) * 4096;   /* DDR-1178 A3.2 */
        st.st_mode = S_IFREG | 0600;
    } else {
        st.st_mode = S_IFREG | 0644;          /* console / other: size 0 */
    }
    struct cred cs;                            /* DDR-1225 P4b: every kind */
    cred_snap(current_thread->cred, &cs);
    st.st_uid = cred_id_out(&cs, st.st_uid);
    st.st_gid = cred_id_out(&cs, st.st_gid);

    if (copyout((void __user *)(uintptr_t)ustat, &st, sizeof st) < 0)
        return -EFAULT;
    return 0;
}

/* DDR-1225 §14.4: a descriptor for reading shows only that the profile gives R. */
static int prof_no_write(const struct fd_entry *e) {
    unsigned p = mac_prof(current_thread->cred);
    if (!p || fd_can_write(e))
        return 0;
    mac_denied(p, MAC_FILE);
    return 1;
}

/* DDR-1216 P2.1 item 6: fchmod(fd, mode), permission bits only. No owner
 * check (no accounts before C3.1); the fd's capability must allow writing.
 * Refused under a rollback log (DDR-1171), which does not record a mode. */
static long sys_fchmod(long fd, long mode, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct fd_entry *e = fd_get(current_thread, (int)fd);
    if (!e || e->kind != FD_VFS || !e->ofd)
        return -EBADF;
    if (current_thread->rb_log)
        return -EPERM;
    if (prof_no_write(e))                      /* K12: 0 && */
        return -EACCES;
    struct vfs_ofd *o = e->ofd;
    vfs_ofd_lock(o);
    int r = vfs_setmode(e->cap, o->file, (uint32_t)mode & 07777);
    vfs_ofd_unlock(o);
    return r;
}

/* DDR-866 (item 20): ftruncate(fd, len).
 *
 * A NEGATIVE length is -EINVAL, checked as a SIGNED value BEFORE the cast to
 * uint64_t. Casting first turns -1 into 0xFFFF...F, which reaches the FS as a
 * request to grow to 16 exabytes. */
static long sys_ftruncate(long fd, long len, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    if (len < 0)
        return -EINVAL;
    if (current_thread->rb_log)
        return -EPERM;             /* DDR-1171: a shortened file cannot be undone */

    struct fd_entry *e = fd_get(current_thread, (int)fd);
    if (!e)
        return -EBADF;
    if (e->kind == FD_SHM) {
        /* DDR-1178 A3.2: sizes a shm_open object exactly once. Frames an
         * agent's memory cap does not see, so an agent may not (A2.2). */
        if (sched_agent_limits(current_thread))
            return -EPERM;
        if (len == 0 || (uint64_t)len > (uint64_t)SHM_MAX_PAGES * 4096)
            return -EINVAL;
        return shm_obj_size(e->mnt, (uint32_t)(((uint64_t)len + 4095) / 4096));
    }
    if (e->kind != FD_VFS || !e->ofd)
        return -EINVAL;            /* console/pipe: no length to set */
    if (!fd_can_write(e))
        return -EINVAL;            /* DDR-1182: opened O_RDONLY (Linux's errno) */
    if (file_busy(e->ofd->file))
        return -EBUSY;             /* DDR-1178 A4.2: a mapped file keeps its size */
    struct vfs_ofd *o = e->ofd;    /* DDR-1213 P1: sharers' I/O waits for this */

    /* e->cap, not the thread's caps: the capability is the one captured when
     * this fd was OPENED, so a descriptor opened read-only cannot be
     * truncated later merely because the thread holds CAP_FS_WRITE for
     * something else. Same convention as vfs_write in sys_io.c. */
    vfs_ofd_lock(o);
    int r = vfs_truncate(e->cap, o->file, (uint64_t)len);
    vfs_ofd_unlock(o);
    return r != 0 ? -EIO : 0;
}

/* DDR-742: enumerate a directory one entry at a time. Resolves `path` against
 * the caller's root mount + fs cap (honoring per-process roots, DDR-739), reads
 * the index-th name via vfs_readdir, and copies it out NUL-terminated. Returns
 * the name length (>0), 0 when index is past the last entry (end), or -errno.
 * DDR-1236 R7, DDR-1222 A6: a directory that cannot be read (-EIO) or that the
 * caller may not read (-EACCES) is not its end. Any other error still is, because
 * the filesystems name the end differently. */
static long sys_getdents(long upath, long index, long ubuf, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    struct tcb *t = current_thread;
    if (t->root_mnt < 0)
        return -ENOENT;
    if (index < 0)
        return -EINVAL;
    char path[PATH_MAX];
    if (copyinstr(path, (const void __user *)(uintptr_t)upath, sizeof path, 0) < 0)
        return -EFAULT;
    char name[VFS_NAME_MAX + 1];
    uint32_t sz = 0;
    int r = vfs_readdir(t->fs_cap, t->root_mnt, path, (int)index, name, &sz);
    if (r != 0)                                /* no entry at this index = end of dir */
        return r == -EIO || r == -EACCES ? r : 0;
    int len = 0;
    while (len < VFS_NAME_MAX && name[len]) len++;
    if (copyout((void __user *)(uintptr_t)ubuf, name, (size_t)len + 1) < 0)
        return -EFAULT;
    return len;
}

/* DDR-744: remove a file or empty directory. Resolves `path` against the
 * caller's root mount + fs cap (per-process roots, DDR-739); vfs_unlink enforces
 * CAP_FS_WRITE and the backend's semantics (SFS tombstones, -ENOTEMPTY for a
 * non-empty dir, -ENOENT for an absent name — surfaced verbatim). */
static long sys_unlink(long upath, long flags, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    struct tcb *t = current_thread;
    if (t->rb_log)
        return -EPERM;             /* DDR-1171: a removed file cannot be undone */
    int mnt = vol_of(t, flags == O_AGENTVOL);      /* older callers pass no second argument */
    if (mnt < 0)
        return mnt;
    char path[PATH_MAX];
    if (copyinstr(path, (const void __user *)(uintptr_t)upath, sizeof path, 0) < 0)
        return -EFAULT;
    if (path_busy(t, mnt, path))
        return -EBUSY;                        /* DDR-1178 A4.2 */
    int r = vfs_unlink(t->fs_cap, mnt, path);
    if (r == -EACCES || r == -EPERM || r == -EROFS)
        return r;                             /* DDR-1222 A1 item 16: a refusal */
    return (r == 0) ? 0 : -ENOENT;            /* backend rc collapses to -ENOENT */
}

/* DDR-956: rename(old, new) within the caller's root mount.
 *
 * Modelled on sys_unlink directly above: same t->root_mnt (DDR-1213 P4.1:
 * the VFS routes /fat, /sfs, /ext4 and /persist on the system root, and a
 * rename across two mounts is -EXDEV), same copyinstr of every user pointer,
 * same capability handed to the VFS. Two PATH_MAX buffers is 512 bytes of
 * syscall stack, matching what sys_exec already spends.
 *
 * The backend's generic -1 collapses to -ENOENT exactly as sys_unlink does, but
 * a distinct negative errno from the VFS (-ENOSYS when a filesystem has no
 * rename op, -EIO from the DDR-954 mount revalidation) is passed through rather
 * than flattened -- those say something different from "no such file". */
static long sys_rename(long uold, long unew, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (t->rb_log)
        return -EPERM;             /* DDR-1171: a rename can overwrite its target */
    if (t->root_mnt < 0)
        return -ENOENT;
    char oldp[PATH_MAX], newp[PATH_MAX];
    if (copyinstr(oldp, (const void __user *)(uintptr_t)uold, sizeof oldp, 0) < 0)
        return -EFAULT;
    if (copyinstr(newp, (const void __user *)(uintptr_t)unew, sizeof newp, 0) < 0)
        return -EFAULT;
    if (path_busy(t, t->root_mnt, oldp) || path_busy(t, t->root_mnt, newp))
        return -EBUSY;             /* DDR-1178 A4.2: either end may be mapped */
    int r = vfs_rename(t->fs_cap, t->root_mnt, oldp, newp);
    if (r == 0)
        return 0;
    return (r < -1 || r == -EPERM) ? r : -ENOENT;   /* DDR-1222 A1 item 16 */
}

/* DDR-1213 P5.1: link(old, new) within the caller's root (the VFS routes
 * mount prefixes and refuses a cross-mount link with -EXDEV). A rollback task
 * may not add a name it cannot undo, as for rename. Every result passes
 * through: -EPERM is -1 here, and sfs_link returns -ENOENT itself. */
static long sys_link(long uold, long unew, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (t->rb_log)
        return -EPERM;
    if (t->root_mnt < 0)
        return -ENOENT;
    char oldp[PATH_MAX], newp[PATH_MAX];
    if (copyinstr(oldp, (const void __user *)(uintptr_t)uold, sizeof oldp, 0) < 0)
        return -EFAULT;
    if (copyinstr(newp, (const void __user *)(uintptr_t)unew, sizeof newp, 0) < 0)
        return -EFAULT;
    return vfs_link(t->fs_cap, t->root_mnt, oldp, newp);
}

/* DDR-1218 A10 (§17.1): mkdir(path, mode) within the caller's root. Every
 * result passes through, as for link; a rollback task may not add a name
 * it cannot undo. -ENOSYS on a filesystem without a mkdir op. */
static long sys_mkdir(long upath, long mode, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (t->rb_log)
        return -EPERM;
    if (t->root_mnt < 0)
        return -ENOENT;
    char path[PATH_MAX];
    if (copyinstr(path, (const void __user *)(uintptr_t)upath, sizeof path, 0) < 0)
        return -EFAULT;
    return vfs_mkdir(t->fs_cap, t->root_mnt, path, (uint32_t)mode & 07777u);
}

/* DDR-1219 §3.2: discard a mount's free space. A rollback task may not. */
static long sys_fstrim(long upath, long a2, long a3, long a4, long a5, long a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (t->rb_log)
        return -EPERM;
    if (t->root_mnt < 0)
        return -ENOENT;
    char p[PATH_MAX];
    if (copyinstr(p, (const void __user *)(uintptr_t)upath, sizeof p, 0) < 0)
        return -EFAULT;
    return vfs_trim(t->fs_cap, t->root_mnt, p);
}

/* DDR-1219 §8.2: (path, op, arg). create is refused to an agent and to a
 * rollback task (a snapshot stops space reuse until P4, and nothing in V1
 * undoes it); open installs a read-only fd, so every write path refuses it
 * (fd_can_write, DDR-1182) before the driver's own -EPERM. */
static long sys_snapshot(long upath, long op, long arg, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (op != VFS_SNAP_CREATE && op != VFS_SNAP_LIST && op != VFS_SNAP_OPEN)
        return -EINVAL;
    if (op == VFS_SNAP_CREATE && (sched_agent_limits(t) || t->rb_log))
        return -EPERM;
    if (t->root_mnt < 0)
        return -ENOENT;
    char p[PATH_MAX];
    if (copyinstr(p, (const void __user *)(uintptr_t)upath, sizeof p, 0) < 0)
        return -EFAULT;
    if (op == VFS_SNAP_OPEN) {
        int fd = fd_alloc(t);
        if (fd < 0)
            return -EMFILE;
        struct vfs_ofd *o = 0;
        int r = vfs_open_snap(t->fs_cap, t->root_mnt, p, (uint64_t)arg, &o);
        if (r)
            return r;                          /* fd_alloc claims nothing until kind is set */
        struct fd_entry *e = &t->fdt.e[fd];
        e->kind  = FD_VFS;
        e->ofd   = o;
        e->off   = 0;
        e->mnt   = t->root_mnt;
        e->cap   = t->fs_cap;
        e->flags = O_RDONLY;                   /* SN2: O_RDWR */
        return fd;
    }
    uint64_t ids[VFS_SNAP_MAX];
    long n = vfs_snapshot(t->fs_cap, t->root_mnt, p, (int)op, ids);
    if (op == VFS_SNAP_LIST && n > 0 &&
        copyout((void __user *)(uintptr_t)arg, ids, (size_t)n * sizeof ids[0]) < 0)
        return -EFAULT;
    return n;
}

/* ---- DDR-1216 P1: flock and fcntl record locks ---------------------- */
struct k_flock {                       /* x86_64 Linux layout (musl's)     */
    int16_t l_type, l_whence;
    int64_t l_start, l_len;
    int32_t l_pid;
};
#define K_F_GETLK  5
#define K_F_SETLK  6
#define K_F_SETLKW 7
#define K_F_RDLCK  0
#define K_F_WRLCK  1
#define K_F_UNLCK  2

static struct fd_entry *lk_fd(long fd) {
    struct fd_entry *e = fd_get(current_thread, (int)fd);
    return e && e->kind == FD_VFS && e->ofd ? e : 0;
}

static long sys_flock(long fd, long op, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct fd_entry *any = fd_get(current_thread, (int)fd);
    if (!any)
        return -EBADF;
    struct fd_entry *e = lk_fd(fd);
    if (!e)
        return -EINVAL;                /* §2.2: only FD_VFS fds lock       */
    return vfs_flock(e->ofd, (int)op);
}

static long sys_fcntl(long fd, long cmd, long arg, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct fd_entry *any = fd_get(current_thread, (int)fd);
    if (!any)
        return -EBADF;
    if (cmd != K_F_GETLK && cmd != K_F_SETLK && cmd != K_F_SETLKW)
        return -EINVAL;
    struct fd_entry *e = lk_fd(fd);
    if (!e)
        return -EINVAL;
    struct k_flock f;
    if (copyin(&f, (const void __user *)(uintptr_t)arg, sizeof f) < 0)
        return -EFAULT;
    uint8_t type = f.l_type == K_F_RDLCK ? VFS_LK_SH : f.l_type == K_F_WRLCK ? VFS_LK_EX
                 : f.l_type == K_F_UNLCK ? 0 : 0xff;
    if (type == 0xff)
        return -EINVAL;
    if (cmd != K_F_GETLK) {            /* §2.3: the fd's access mode       */
        if (type == VFS_LK_SH && !fd_can_read(e))  return -EBADF;
        if (type == VFS_LK_EX && !fd_can_write(e)) return -EBADF;
    }
    if (f.l_whence != 0 && f.l_whence != 1 && f.l_whence != 2)
        return -EINVAL;
    /* P1.9.1: the shared offset and the size are read under the description
     * lock, as sys_lseek does; it is dropped before any lock wait. */
    struct vfs_ofd *o = e->ofd;
    vfs_ofd_lock(o);
    int64_t base = f.l_whence == 0 ? 0
                 : f.l_whence == 1 ? (int64_t)o->off
                 :                   (int64_t)o->file->size;
    vfs_ofd_unlock(o);
    int64_t s = base + f.l_start;
    if ((f.l_start > 0 && s < base) || (f.l_start < 0 && s > base) || s < 0)
        return -EINVAL;
    uint64_t start, end;
    if (f.l_len > 0) {
        int64_t en = s + f.l_len;
        if (en < s)
            return -EINVAL;            /* overflow */
        start = (uint64_t)s;
        end = (uint64_t)en;
    } else if (f.l_len == 0) {
        start = (uint64_t)s;
        end = UINT64_MAX;              /* to end of file */
    } else {
        int64_t st = s + f.l_len;      /* POSIX: backwards */
        if (st < 0)
            return -EINVAL;
        start = (uint64_t)st;
        end = (uint64_t)s;
    }
    int pid = (int)current_thread->tgid;
    if (cmd == K_F_GETLK) {
        if (!type)
            return -EINVAL;
        struct vfs_lock_info li;
        long r = vfs_posix_getlk(e->ofd, pid, start, end, type, &li);
        if (r)
            return r;
        if (li.found) {
            f.l_type = li.type == VFS_LK_EX ? K_F_WRLCK : K_F_RDLCK;
            f.l_whence = 0;
            f.l_start = (int64_t)li.start;
            f.l_len = li.end == UINT64_MAX ? 0 : (int64_t)(li.end - li.start);
            f.l_pid = li.pid > 0 ? (int32_t)sched_ns_out((uint32_t)li.pid) : li.pid;   /* DDR-1225; X4 */
        } else {
            f.l_type = K_F_UNLCK;
        }
        if (copyout((void __user *)(uintptr_t)arg, &f, sizeof f) < 0)
            return -EFAULT;
        return 0;
    }
    return vfs_posix_lock(e->ofd, pid, start, end, type, cmd == K_F_SETLKW);
}

/* DDR-1222 §2.2: (fd, uid, gid), -1 keeps a value. For uid 0, and for uid 0 of
 * a range over its own files (DDR-1225 P4b). */
static long sys_fchown(long fd, long uid, long gid, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct fd_entry *e = fd_get(current_thread, (int)fd);
    if (!e || e->kind != FD_VFS || !e->ofd)
        return -EBADF;
    if (current_thread->rb_log)
        return -EPERM;
    if (prof_no_write(e))                      /* K13: 0 && */
        return -EACCES;
    struct cred cs;
    cred_snap(current_thread->cred, &cs);
    uint32_t u = (uint32_t)uid, g = (uint32_t)gid;
    if ((u != CRED_KEEP && cred_id_in(&cs, &u)) || (g != CRED_KEEP && cred_id_in(&cs, &g)))
        return -EINVAL;
    struct vfs_ofd *o = e->ofd;
    vfs_ofd_lock(o);
    int r = vfs_setown(e->cap, o->file, u, g);
    vfs_ofd_unlock(o);
    return r;
}

void sys_file_register(void) {
    syscall_register(SYS_FCHOWN, sys_fchown);       /* DDR-1222 P1b */
    syscall_register(SYS_FLOCK, sys_flock);         /* DDR-1216 P1 */
    syscall_register(SYS_FCNTL, sys_fcntl);
    syscall_register(SYS_FCHMOD, sys_fchmod);       /* DDR-1216 P2 */
    syscall_register(SYS_LINK, sys_link);           /* DDR-1213 P5.1 */
    syscall_register(SYS_MKDIR, sys_mkdir);         /* DDR-1218 A10 */
    syscall_register(SYS_FSTRIM, sys_fstrim);       /* DDR-1219 §3.2 */
    syscall_register(SYS_SNAPSHOT, sys_snapshot);   /* DDR-1219 §8.2 */
    syscall_register(SYS_OPEN,  sys_open);
    syscall_register(SYS_CLOSE, sys_close);
    syscall_register(SYS_FSTAT, sys_fstat);
    syscall_register(SYS_GETDENTS, sys_getdents);   /* DDR-742 */
    syscall_register(SYS_UNLINK,   sys_unlink);     /* DDR-744 */
    syscall_register(SYS_FTRUNCATE, sys_ftruncate); /* DDR-866 */
    syscall_register(SYS_RENAME,   sys_rename);     /* DDR-956 */
}
