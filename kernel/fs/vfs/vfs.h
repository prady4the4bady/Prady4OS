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
#define VFS_MAX_MOUNTS 6               /* concurrently mounted volumes (DDR-768:
                                        * 4->6 for the mkfs persist disk alongside
                                        * fat/sfs/ext4/root)                      */

struct vfs_file {
    uint64_t size;
    uint32_t cookie;                   /* FS-private (FAT32: first cluster, 0 = empty) */
    uint32_t dirent_clus;              /* FS-private (FAT32: cluster holding the dir entry) */
    uint16_t dirent_off;               /* FS-private (FAT32: byte offset of entry in cluster) */
    int      mnt;                      /* owning mount id (set by open/create)   */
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
    struct vfs_file file;              /* the shared open file                  */
    uint64_t        off;               /* the shared offset (under lock)        */
    int             refs;              /* fds naming it (atomic)                */
    struct kmutex   lock;
};

/* A new description holding a copy of *f, with one reference and offset 0.
 * NULL when the heap is exhausted. */
struct vfs_ofd *vfs_ofd_new(const struct vfs_file *f);
/* Take one more reference (fork, dup2). */
void vfs_ofd_get(struct vfs_ofd *o);
/* Drop one reference; the last one frees the description. Takes no lock, so
 * thread teardown may call it. */
void vfs_ofd_put(struct vfs_ofd *o);
/* DDR-1213 P1.3: take/release the description's lock, recording it in the
 * current thread's `ofd_held`, so sched_exit can release a lock a killed
 * thread still holds (yield() ends a SIGKILLed thread mid-syscall). */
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
    int (*unlink) (void *ctx, const char *path);
    /* DDR-956: optional; NULL-safe -- vfs_rename returns -ENOSYS. */
    int (*rename) (void *ctx, const char *old_path, const char *new_path);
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
};

void vfs_register(const struct vfs_fs_ops *ops);
int  vfs_mount(unsigned blk_index);    /* probe drivers on a disk -> mount id >= 0, or -1 */

/* DDR-890 (item 40): mount a block-device-less filesystem BY NAME. Named rather
 * than probed, because every virtual filesystem would accept a NULL device and
 * the caller would silently get whichever registered first. */
int  vfs_mount_virtual(const char *fsname);

/* Process default ("root") mount: until a full mount-point namespace exists,
 * syscall-layer paths (sys_open, ...) resolve against this mount (5b, ADR-022). */
void vfs_set_default_mnt(int mnt);
int  vfs_default_mnt(void);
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
int  vfs_create (cap_t cap, int mnt, const char *path, struct vfs_file *out);
int  vfs_read   (cap_t cap, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len);
int  vfs_write  (cap_t cap, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len);
int  vfs_unlink (cap_t cap, int mnt, const char *path);
/* DDR-956: rename within ONE mount. Every caller passes t->root_mnt and no
 * path->mount resolution exists, so -EXDEV is unreachable and absent. */
int  vfs_rename (cap_t cap, int mnt, const char *old_path, const char *new_path);
int  vfs_readdir(cap_t cap, int mnt, const char *path, int index, char *name, uint32_t *size);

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
 * drops every cached page of that mount unwritten (A3.7, a gate tool), and
 * VFS_PC_DIRTY returns how many cached pages of f's file are dirty (A3.15),
 * VFS_PC_RESV the units f's append buffer holds reserved, or -ENOENT if f has
 * no buffer (A3.19). */
#define VFS_PC_COUNT   0
#define VFS_PC_DISCARD 1
#define VFS_PC_DIRTY   2
#define VFS_PC_RESV    3
int      vfs_fsync(const struct vfs_file *f);
int      vfs_sync_all(void);
uint64_t vfs_pcache_shrink(uint64_t want);
long     vfs_pcache_probe(int op, const struct vfs_file *f);
