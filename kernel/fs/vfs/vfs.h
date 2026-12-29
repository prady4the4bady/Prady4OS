/* kernel/fs/vfs/vfs.h — Virtual Filesystem Switch (Phase 4).
 *
 * Filesystem drivers register a vfs_fs_ops. vfs_mount probes the registered
 * drivers against a block device and, on a match, records a mount in a small
 * mount table — each mount carries its own per-FS context (so FAT32/SFS/ext4
 * volumes can be mounted side-by-side). All access is capability-gated via the
 * NCS: the caller passes a capability bound to the FS resource carrying the
 * needed right (CAP_FS_READ / CAP_FS_WRITE).
 */
#pragma once
#include <stdint.h>
#include "cap.h"
#include "kmutex.h"      /* DDR-1213 P1: struct vfs_ofd's offset lock */

struct blk_device;                     /* defined in kernel/drivers/blk/blk.h */

#define FS_RES_ID      0x5346ull       /* 'FS' — resource id for FS capabilities */
#define VFS_MAX_FS     4               /* registered filesystem drivers          */
#define VFS_MAX_MOUNTS 10              /* concurrently mounted volumes (DDR-768:
                                        * 4->6 for the mkfs persist disk alongside
                                        * fat/sfs/ext4/root)                      */
#define VFS_STICK_MNT  6               /* from here on: a place for each USB stick
                                        * (DDR-1235 U6)                           */

struct vfs_file {
    uint64_t size;
    uint32_t cookie;                   /* FS-private (FAT32: first cluster, 0 = empty) */
    uint32_t dirent_clus;              /* FS-private (FAT32: cluster holding the dir entry) */
    uint16_t dirent_off;               /* FS-private (FAT32: byte offset of entry in cluster) */
    int      mnt;                      /* owning mount id (set by open/create)   */
    /* DDR-1213 P2b: the page-cache key. A description's inode sets it (keyed
     * 1); every cache call then uses it, so an orphan or a renamed file keeps
     * its pages under the key it moved to. A private handle (keyed 0) uses
     * fs->ident, as before. vfs_open and vfs_create zero the handle first. */
    uint64_t key;
    uint8_t  keyed;
    /* DDR-1213 P2b: 1 for an orphan, whose directory place (dirent_clus,
     * dirent_off) is no longer its own: that slot may hold another file now.
     * FAT32 then writes no directory entry for it. */
    uint8_t  gone;
};

/* DDR-1213 P2b: one per file open through a description (user fds). Holds the
 * one shared handle every description of the file reads, writes and truncates
 * through. refs counts descriptions; the list and refs are changed under
 * g_ino_lk (vfs.c). An orphan was unlinked while referenced: it is off its
 * (mount, ident) key, and the last drop calls the driver's release. */
struct vfs_inode {
    struct vfs_file   f;
    int               refs;
    uint8_t           orphan;
    uint32_t          mgen;            /* the mount's generation at insert       */
    struct vfs_inode *next;
};

/* DDR-1213 P1: an open file description. One per open(); fork and dup2 take a
 * reference instead of copying, so every fd that names it shares one offset
 * and one struct vfs_file (POSIX). `lock` serialises the offset: read, write,
 * lseek, ftruncate and fsync hold it, so two sharers reading at once get
 * disjoint ranges. It is a sleeping mutex because the holder does block I/O
 * and copies to user memory. Paths that read at an explicit offset (mmap's
 * fill, MAP_SHARED attach, fstat) do not take it. The access mode and the
 * capability stay in each fd entry: both are fixed at open and copied
 * unchanged by fork and dup2, so every sharer holds the same values. */
struct vfs_ofd {
    struct vfs_file *file;             /* DDR-1213 P2b: the inode's handle      */
    struct vfs_inode *ino;
    uint64_t        off;               /* the shared offset (under lock)        */
    int             refs;              /* fds naming it (atomic)                */
    uint8_t         xprof;             /* DDR-1225 §14.5: the profile it was opened
                                        * in with the right to run it, else 0   */
    struct kmutex   lock;
};

/* DDR-1213 P2b: open (create = 0) or create (create = 1) `path` on `mnt` and
 * return a new description, with one reference and offset 0, bound to the
 * file's inode (found or inserted under the mount lock, in the same hold as
 * the lookup). 0 and *out on success; otherwise what vfs_open or vfs_create
 * returns, or -ENOMEM. */
/* DDR-1222 P1b: want is DAC_R|DAC_W for an open; mode the new file's bits
 * before the umask for a create. */
int vfs_open_desc(cap_t cap, int mnt, const char *path, int create, int want, uint32_t mode,
                  struct vfs_ofd **out);
/* Take one more reference (fork, dup2). */
void vfs_ofd_get(struct vfs_ofd *o);
/* Drop one reference; the last one frees the description and drops its
 * inode, whose last drop takes the mount lock (an orphan's release does block
 * I/O). Every caller runs in thread context that may sleep (DDR-1213 P2b.1). */
void vfs_ofd_put(struct vfs_ofd *o);
/* DDR-1213 P1.3: take/release the description's lock, recording it in the
 * current thread's `ofd_held`, so sched_exit can release a lock a killed
 * thread still holds (yield() ends a SIGKILLed thread mid-syscall). */
/* DDR-1216 P1: advisory locks. flock is owned by the description, POSIX
 * record locks by the process (tgid). Ranges are [start, end), end
 * UINT64_MAX to end of file; types VFS_LK_SH / VFS_LK_EX, 0 to unlock. */
#define VFS_LK_SH    1
#define VFS_LK_EX    2
#define VFS_LK_FLOCK 1
#define VFS_LK_POSIX 2
#define VFS_LOCK_SH  1
#define VFS_LOCK_EX  2
#define VFS_LOCK_NB  4
#define VFS_LOCK_UN  8
struct vfs_lock_info { int found; uint64_t start, end; uint8_t type; int pid; };
long vfs_flock(struct vfs_ofd *o, int op);
long vfs_posix_lock(struct vfs_ofd *o, int pid, uint64_t start, uint64_t end,
                    uint8_t type, int block);
long vfs_posix_getlk(struct vfs_ofd *o, int pid, uint64_t start, uint64_t end,
                     uint8_t type, struct vfs_lock_info *out);
/* The POSIX close rule (close, dup2, exec): pid's records on o's inode go. */
void vfs_lock_close(int pid, struct vfs_ofd *o);
/* P1.3: the last thread of process pid has exited. */
void vfs_lock_exit(int pid);
void vfs_ofd_lock(struct vfs_ofd *o);
void vfs_ofd_unlock(struct vfs_ofd *o);
/* Called by sched_exit for the exiting thread: release a held description
 * lock it still owns. */
void vfs_ofd_exit_release(struct tcb *t);

/* A driver allocates a per-mount context in mount() and receives it back in
 * every other op. ctx-based ops keep all volume state out of file-scope globals
 * so multiple volumes (and multiple filesystems) can be mounted at once.
 * read returns bytes transferred (or -1); write returns bytes written (or -1);
 * the rest return 0 on success, -1 on failure. Unimplemented ops may be NULL. */
struct vfs_fs_ops {
    const char *name;
    int (*mount)  (struct blk_device *bd, void **ctx);                              /* 0 if recognized; *ctx = per-mount state */
    int (*open)   (void *ctx, const char *path, struct vfs_file *out);
    int (*create) (void *ctx, const char *path, struct vfs_file *out);             /* create empty regular file */
    int (*read)   (void *ctx, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len);
    int (*write)  (void *ctx, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len);
    /* DDR-1213 P2b: name_only 1 removes the name and frees nothing; the VFS
     * passes it only to a driver with `release`, which frees at the last
     * close. */
    int (*unlink) (void *ctx, const char *path, int name_only);
    /* DDR-956: optional; NULL-safe -- vfs_rename returns -ENOSYS.
     * DDR-1213 P2c.3 (P5.1's argument, brought forward): dst_held is 1 when
     * an open description holds the destination. */
    int (*rename) (void *ctx, const char *old_path, const char *new_path,
                   int dst_held);
    /* name has room for VFS_NAME_MAX + 1 bytes (DDR-1237) */
    int (*readdir)(void *ctx, const char *path, int index, char *name, uint32_t *size);
    /* Optional (NULL = unsupported): atomic transactions + resource teardown. */
    int (*txn_begin) (void *ctx);
    int (*txn_commit)(void *ctx);
    int (*txn_abort) (void *ctx);
    void (*umount)   (void *ctx);
    /* DDR-866 (item 20): set a file's length, growing with zeros or
     * shrinking. Appended rather than inserted. All three drivers use
     * DESIGNATED initialisers, so position does not matter to them; what
     * matters is that fat32 and ext4 simply do not set this, leaving it
     * NULL, and vfs_truncate refuses on NULL rather than calling through
     * a garbage pointer. Unimplemented stays unimplemented. */
    int (*truncate)  (void *ctx, struct vfs_file *f, uint64_t len);
    /* DDR-1178 A4.2 (P4): optional. A number naming the FILE (not this open)
     * within its mount, stable across opens, for MAP_SHARED's frame table.
     * NULL: a shared file mapping is -ENODEV. */
    uint64_t (*ident)(void *ctx, const struct vfs_file *f);
    /* DDR-1178 A4.2 / D5: 1 when `write` overwrites in place, so a writable
     * shared mapping can be written back. SFS (append-only) and ext4 (no
     * write) leave it 0: their shared mappings are read-only. */
    int shared_write;
    /* DDR-1190 A3.17, A3.19: optional. defer_reserve: would the filesystem
     * accept the buffered writes growing the file from old_end to new_end
     * now? dev_end is the device's current end (old_end >= dev_end); nwrites
     * is how many buffered writes are still unwritten. Returns the units it
     * reserved (0 or more), or a negative value to refuse (the write then
     * goes to `write`, which returns its own answer). defer_unreserve gives
     * back exactly `units`. NULL defer_reserve: writes are not deferred. */
    long (*defer_reserve)(void *ctx, const struct vfs_file *f, uint64_t dev_end,
                          uint64_t old_end, uint64_t new_end, uint32_t nwrites);
    void (*defer_unreserve)(void *ctx, uint64_t units);
    /* A3.17: 1 when `read` clamps to the handle's size (FAT32), not the
     * file's current size (SFS, pdrive). */
    int size_by_handle;
    /* A3.23: optional. 0 and the file's current size in *size, or -1 when
     * the filesystem cannot vouch for it (the handle no longer names the
     * file). NULL: a write past a handle's size is not deferred. */
    int (*cur_size)(void *ctx, const struct vfs_file *f, uint64_t *size);
    /* DDR-1213 P2b: optional. Free an orphan's storage (the last close of a
     * file unlinked while open). NULL: the driver frees at unlink. */
    void (*release)(void *ctx, struct vfs_file *f);
    /* DDR-1213 P2b: optional, for the gate. The mount's free allocation
     * units (FAT32: clusters). NULL: -ENOSYS. */
    long (*free_units)(void *ctx);
    /* DDR-1213 P2b.3: 1 if rename replaces the destination's name in one
     * commit and never frees what it named (SFS); vfs_rename then orphans a
     * held destination after the rename instead of unlinking it first. */
    int rename_keeps_dst;
    /* DDR-1213 P3.1: optional, for the name cache. lookup: one component
     * `name` (len bytes) in directory `dir` (0 = the root): 0 with *child
     * (the ident fs->ident gives the opened file) and *is_dir, -ENOENT when
     * the name does not exist, any other negative value on a failure. NULL:
     * the mount is not cached. open_ident: the handle of the file `ident`
     * names; -ENOENT if it is gone, -EISDIR for a directory. */
    int (*lookup)(void *ctx, uint64_t dir, const char *name, int len,
                  uint64_t *child, int *is_dir);
    int (*open_ident)(void *ctx, uint64_t ident, struct vfs_file *out);
    /* P3.1: 1 if a file has exactly one spelling and an ident is never
     * reused (SFS): a name change drops only its own entry. 0 (FAT32): a
     * name change clears the mount's whole table. */
    int nc_exact;
    /* DDR-1213 P5.1: hard links. link adds a name for old_path's file; links
     * is its link count. unlink and rename may return 1: done, and the inode
     * they took a name from still has another one. */
    int (*link)(void *ctx, const char *old_path, const char *new_path);
    int (*links)(void *ctx, const struct vfs_file *f);
    /* DDR-1216 P2: owner and mode. getattr: 0 and the permission bits
     * (& 07777), uid and gid; -1 lets the VFS report the defaults. setmode:
     * 0 or a negative errno. NULL: the defaults, and setmode is -EPERM. */
    int (*getattr)(void *ctx, const struct vfs_file *f, uint32_t *mode,
                   uint32_t *uid, uint32_t *gid);
    int (*setmode)(void *ctx, const struct vfs_file *f, uint32_t mode);
    /* DDR-1218 A10: optional. A directory with permission bits mode.
     * NULL: -ENOSYS. */
    int (*mkdir)(void *ctx, const char *path, uint32_t mode, uint32_t uid, uint32_t gid);
    /* DDR-1222 P1b (A1 items 1, 2, 4, 10): optional. pathattr walks path
     * without creating anything and calls cb for every existing directory
     * from the root (last 0), the directory holding the final component
     * (last 1), and the final component itself when it exists (last 2).
     * -ENOENT at the first missing directory, else 0 or cb's first non-zero
     * value. create_as is create with the new file's mode and owner in the
     * same commit. setown writes uid and gid. */
    int (*pathattr)(void *ctx, const char *path,
                    int (*cb)(void *arg, uint32_t mode, uint32_t uid, uint32_t gid, int last),
                    void *arg);
    int (*create_as)(void *ctx, const char *path, uint32_t mode, uint32_t uid,
                     uint32_t gid, struct vfs_file *out);
    int (*setown)(void *ctx, const struct vfs_file *f, uint32_t uid, uint32_t gid);
    /* DDR-1258 §3.3: optional. Was the file made by an agent: 1, or 0 or a
     * negative errno. set: from now on, yes (0 or a negative errno). */
    int (*agent_made)(void *ctx, const struct vfs_file *f, int set);
    /* DDR-1219 §3.2: optional. Discard every free run of the volume after
     * making its free list durable; the sectors discarded, or a negative
     * errno. Called under the mount lock. NULL: vfs_trim is -ENOSYS. */
    long (*trim)(void *ctx);
    /* DDR-1219 §8.2: optional snapshots. snap: VFS_SNAP_CREATE returns the
     * new id (> 0); VFS_SNAP_LIST copies the ids, oldest first, into ids
     * (VFS_SNAP_MAX entries) and returns the count; a negative errno
     * otherwise. open_version: the read-only handle of `path` as snapshot
     * `id` holds it; its ident never equals the live file's. Both are
     * called under the mount lock. NULL: -ENOSYS. */
    long (*snap)(void *ctx, int op, uint64_t *ids);
    int  (*open_version)(void *ctx, const char *path, uint64_t id,
                         struct vfs_file *out);
};

void vfs_register(const struct vfs_fs_ops *ops);
int  vfs_mount(unsigned blk_index);    /* probe drivers on a disk -> mount id >= 0, or -1 */
/* DDR-1223: the disk's live mount if it has one, else vfs_mount. The caller does
 * not own a shared mount and must not unmount it. vfs_mounts_on: live mounts. */
int  vfs_mount_shared(unsigned blk_index);
int  vfs_mounts_on(unsigned blk_index);

/* DDR-890 (item 40): mount a block-device-less filesystem BY NAME. Named rather
 * than probed, because every virtual filesystem would accept a NULL device and
 * the caller would silently get whichever registered first. */
int  vfs_mount_virtual(const char *fsname);

/* Process default ("root") mount: until a full mount-point namespace exists,
 * syscall-layer paths (sys_open, ...) resolve against this mount (5b, ADR-022). */
void vfs_set_default_mnt(int mnt);
int  vfs_default_mnt(void);
/* DDR-1225 P3: narrow the caller's view of the file tree. hide: bit e removes
 * mount point e (fat, sfs, ext4, persist). 0 or a negative errno. */
int  vfs_set_view(const char *path, uint32_t hide);
/* DDR-1254 P4: the view on /sandbox/<name> of mount mnt, which is made for uid if
 * it is missing. 0 and a reference in *out, or an error. */
struct mntns;
int  vfs_box_view(int mnt, const char *name, uint32_t uid, struct mntns **out);
/* DDR-1225 §15.2, for execve. vfs_start_prof: the profile that a program runs in
 * which the caller starts from path; 0 for none, or because the caller is in one;
 * or an error. vfs_run_ok: may a program in `prof` run path? 0 or an error. */
int vfs_start_prof(const char *path);
int vfs_run_ok(unsigned prof, const char *path);

/* DDR-1225 §14.2: path, as the caller names it, normalised into b (VFS_PATH_MAX
 * bytes), and the mount it is on. The caller has no view. 0 or an error. */
int  vfs_rule_path(const char *path, char *b, int *mnt, uint32_t *gen);
/* DDR-1213 P4.1: bind a fixed prefix ("fat", "sfs", "ext4", "persist") to a
 * device; paths on the system root under /<name> resolve on its newest mount. */
#define VFS_PATH_MAX 256
void vfs_mount_point(const char *name, unsigned blk);
/* DDR-1213 P5.1: SYS_LINK, and fstat's st_nlink (1 without a links op). */
int  vfs_link(cap_t cap, int mnt, const char *old_path, const char *new_path);
int  vfs_mkdir(cap_t cap, int mnt, const char *path, uint32_t mode);   /* DDR-1218 A10 */
int  vfs_links(const struct vfs_file *f);
/* DDR-1216 P2: fstat's mode, uid and gid (defaults 0644, 0, 0), and
 * SYS_FCHMOD (CAP_FS_WRITE in the fd's capability). */
int  vfs_getattr(const struct vfs_file *f, uint32_t *mode, uint32_t *uid, uint32_t *gid);  /* 0 | -EIO, with the defaults */
int  vfs_setmode(cap_t cap, const struct vfs_file *f, uint32_t mode);
int  vfs_setown(cap_t cap, const struct vfs_file *f, uint32_t uid, uint32_t gid);  /* DDR-1222 P1b; CRED_KEEP keeps one */
int  vfs_unmount(int mnt);             /* release a mount (frees FS resources)   */
/* DDR-866: set a file's length. Requires CAP_FS_WRITE — truncate destroys
 * data exactly as a write does, so it is gated as a write, not as metadata. */
int  vfs_truncate(cap_t cap, struct vfs_file *f, uint64_t len);
/* DDR-1178 A4: shared file mappings. vfs_ident: 0 and *out = the file's
 * ident, or -ENODEV. vfs_shared_write: 1 if the mount overwrites in place.
 * vfs_write_prepay: take `len` bytes from the caller's ADR-032 write bucket
 * up front (-EAGAIN when short). vfs_write_prepaid: vfs_write without the
 * bucket, for write-back whose bytes were prepaid at mmap or msync; it may run
 * in a thread other than the mapper's (wait4, the reaper). */
int  vfs_ident(const struct vfs_file *f, uint64_t *out);
/* DDR-1235 U4, U5: 1 if f is on a volume that nothing may change and from which no
 * program may run. */
int  vfs_on_stick(const struct vfs_file *f);
int  vfs_shared_write(int mnt);
int  vfs_write_prepay(uint64_t len);
int  vfs_write_prepaid(struct vfs_file *f, uint64_t off, const void *buf, uint32_t len);
/* DDR-1178 A4.8: CAP_FS_WRITE on `cap` in the CALLER's table. Called at mmap,
 * in the mapper's own context; write-back never re-resolves the handle. */
int  vfs_write_authorized(cap_t cap);
const char *vfs_fs_name(int mnt);      /* mounted FS name for a mount id, or NULL */

/* Atomic transactions (capability-gated, CAP_FS_WRITE). FS drivers that do not
 * support them return -1. Operations between begin and commit are published
 * together; abort discards them. */
int  vfs_txn_begin (cap_t cap, int mnt);
int  vfs_txn_commit(cap_t cap, int mnt);
int  vfs_txn_abort (cap_t cap, int mnt);

/* Capability-gated operations. open/create/unlink/readdir take a mount id;
 * read/write take a vfs_file (which remembers its owning mount). */
int  vfs_open   (cap_t cap, int mnt, const char *path, struct vfs_file *out);
/* DDR-1225 §14.4: vfs_open that asks a caller's access profile for `want`
 * (DAC_R|DAC_W|DAC_X); vfs_open asks for DAC_R. */
int  vfs_open_want(cap_t cap, int mnt, const char *path, int want, struct vfs_file *out);
/* DDR-1221 §2.6: vfs_open with the cap checked in `tbl`, not the caller's
 * table, on mount `mnt` exactly (no routing). For a kernel service that runs
 * in other threads' contexts with a cap it was given at boot. */
struct cap_table;
int  vfs_open_as(struct cap_table *tbl, cap_t cap, int mnt, const char *path,
                 struct vfs_file *out);
int  vfs_create (cap_t cap, int mnt, const char *path, struct vfs_file *out);
int  vfs_read   (cap_t cap, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len);
int  vfs_write  (cap_t cap, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len);
int  vfs_unlink (cap_t cap, int mnt, const char *path);
/* DDR-956: rename within ONE mount. Every caller passes t->root_mnt and no
 * path->mount resolution exists, so -EXDEV is unreachable and absent. */
int  vfs_rename (cap_t cap, int mnt, const char *old_path, const char *new_path);
/* DDR-1237: the longest name a listing returns, without its closing zero byte.
 * `static` makes the compiler refuse a smaller array. */
#define VFS_NAME_MAX 255
int  vfs_readdir(cap_t cap, int mnt, const char *path, int index,
                 char name[static VFS_NAME_MAX + 1], uint32_t *size);

/* DDR-994 sec.6 arm B — probe-gated; see vfs.c for why the scratch mount is
 * private rather than one of g_mounts. */
void vfs_yieldstall_arm(int hold);
void vfs_yieldstall_wait(void);

/* DDR-1190 Amendment 3 (C2.1 P2): the page cache. vfs_fsync writes back the
 * file's deferred pages and flushes its device; vfs_sync_all does it for every
 * mount. Both return 0 or the first error. vfs_pcache_shrink drops up to
 * `want` clean pages and returns how many it freed (A3.6). vfs_pcache_probe:
 * VFS_PC_COUNT returns how many reads the page cache issued on f's mount:
 * cache fills and fallback reads on a cached mount only (a mount without the
 * cache counts none, nor do a filesystem's own internal reads), VFS_PC_DISCARD
 * drops every cached page of that mount (A3.7, a gate tool; f's own unwritten
 * data is lost, other files are written back first, DDR-1262 3.8), and
 * VFS_PC_DIRTY returns how many cached pages of f's file are dirty (A3.15),
 * VFS_PC_RESV the units f's append buffer holds reserved, or -ENOENT if f has
 * no buffer (A3.19). */
#define VFS_PC_COUNT   0
#define VFS_PC_DISCARD 1
#define VFS_PC_DIRTY   2
#define VFS_PC_RESV    3
/* DDR-1213 P2b: read-only. FSKIND: 1 FAT32, 2 SFS, 0 other. FREE: the mount's
 * free units (fs->free_units), or -ENOSYS. */
#define VFS_PC_FSKIND  4
#define VFS_PC_FREE    5
/* DDR-1213 P3.1: the name cache's gate counters. NCWATCH makes f's file the
 * mount's watched ident and zeroes both counters; NCLOOK counts fs->lookup
 * calls that answered it, NCHIT cache hits that answered it as a path's
 * final component. */
#define VFS_PC_NCWATCH 6
#define VFS_PC_NCLOOK  7
#define VFS_PC_NCHIT   8
/* DDR-1218 §3: test-only. Arm ext4's crash-after-commit hook (the next ext4
 * transaction stops after its commit block); -EPERM unless the boot selected
 * the ext4w probe. f is any open file (the probe's fd). */
#define VFS_PC_E4CRASH 9
/* DDR-1218 A7 §14.3: test-only. The in-line extent count of f's ext4 inode;
 * -EPERM unless the boot selected ext4w or ext4w3, -ENOSYS off ext4. */
#define VFS_PC_E4EXT   10
int      vfs_fsync(const struct vfs_file *f);
int      vfs_sync_all(void);
/* DDR-1219 §3.2: trim the mount `path` resolves to (CAP_FS_WRITE). */
long     vfs_trim(cap_t cap, int mnt, const char *path);
/* DDR-1219 §8.2: snapshots of the mount `path` resolves to. create needs
 * CAP_FS_WRITE, list CAP_FS_READ; `path` must be the mount root. */
#define VFS_SNAP_CREATE 0
#define VFS_SNAP_LIST   1
#define VFS_SNAP_OPEN   2
#define VFS_SNAP_MAX    16
long     vfs_snapshot(cap_t cap, int mnt, const char *path, int op, uint64_t *ids);
/* DDR-1219 §8.2: a description of `path` as snapshot `id` holds it
 * (CAP_FS_READ); the caller installs it O_RDONLY. */
struct vfs_ofd;
int      vfs_open_snap(cap_t cap, int mnt, const char *path, uint64_t id,
                       struct vfs_ofd **out);
uint64_t vfs_pcache_shrink(uint64_t want);
long     vfs_pcache_probe(int op, const struct vfs_file *f);
