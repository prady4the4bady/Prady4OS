/* kernel/fs/vfs/vfs.c — VFS dispatch + mount table + capability gating. */
#include "vfs.h"
#include "../../aether/tune.h"
#include "blk.h"
#include "sched.h"      /* current_thread for the capability check + write budget */
#include "irq.h"        /* ADR-032: g_ticks for the token-bucket refill */
#include "errno.h"      /* DDR-888: distinct precondition codes from vfs_create */
#include "../../lock_stat.h"   /* DDR-1060: mnt_lock visibility on [apfreeze] */
#include "pmm.h"        /* DDR-1190 A3: page-cache frames */
#include "string.h"
#include "kheap.h"      /* DDR-1213 P1: kmalloc/kfree of struct vfs_ofd */
#include "spinlock.h"
#include "textcache.h"  /* DDR-1189 A6: shared text */
#include "signal.h"     /* DDR-1216 P1: a lock wait ends on a signal */
#include "console.h"    /* DDR-1216 P1.1: [vfs] locks left on free */
#include "ext4.h"       /* DDR-1218 §3: VFS_PC_E4CRASH */
#include "fwcfg.h"      /* DDR-1218 §3: probe_enabled */
#include "cred.h"       /* DDR-1222 P1b: discretionary checks */
#include "mac.h"        /* DDR-1225 P6a: access profiles */
#include "rgroup.h"     /* DDR-1225 P5a: who wrote this */
#include "usb_vol.h"    /* DDR-1235 P6: the volume on a stick */
#include "../../aether/aether.h"       /* DDR-1258 P2: a refusal is recorded */
#include "../../syscall/syscall.h"     /* its call number */

static const struct vfs_fs_ops *g_fs[VFS_MAX_FS];
static unsigned                 g_nfs;

struct vfs_mount {
    const struct vfs_fs_ops *fs;
    struct blk_device       *bd;
    void                    *ctx;      /* FS-private per-mount context */
    int                      used;
    int                      busy;     /* DDR-SMP-3c-locks-3: per-mount sleep-mutex */
    int                      txn;      /* DDR-1190 A3: a transaction is open; no caching */
    /* DDR-1213 P2b: the mount's inodes (under g_ino_lk), the next private key
     * an orphan takes, and a generation that changes at every mount, so a
     * late last close never releases into a different volume. */
    struct vfs_inode        *inodes;
    uint64_t                 okey;
    uint32_t                 gen;
};
static struct vfs_mount g_mounts[VFS_MAX_MOUNTS];

/* DDR-1213 P4.1: the unrouted entry points; the exported ones route first. */
static int open_r(cap_t cap, int mnt, const char *path, struct vfs_file *out);
static int create_r(cap_t cap, int mnt, const char *path, struct vfs_file *out);
static int open_desc_r(cap_t cap, int mnt, const char *path, int create,
                       int want, uint32_t mode, struct vfs_ofd **out);
static int unlink_r(cap_t cap, int mnt, const char *path);
static int rename_r(cap_t cap, int mnt, const char *old_path, const char *new_path);
static int readdir_r(cap_t cap, int mnt, const char *path, int index, char *name, uint32_t *size);
static int link_r(cap_t cap, int mnt, const char *old_path, const char *new_path);
static int mkdir_r(cap_t cap, int mnt, const char *path, uint32_t mode);

/* DDR-1213 P3.1: the name cache's table and counters (its code is below,
 * before vfs_open). */
#define NC_SLOTS 32
#define NC_NAME  40

struct nc_ent {
    uint64_t dir;
    uint64_t child;
    uint8_t  used;
    uint8_t  neg;
    uint8_t  is_dir;
    uint8_t  len;
    char     name[NC_NAME];
};
static struct nc_ent g_nc[VFS_MAX_MOUNTS][NC_SLOTS];
/* The gate's counters (VFS_PC_NCWATCH): the watched ident (0: none), the
 * lookups that answered it, and the hits that answered it as a final
 * component. Changed under the mount lock; the probe reads them unlocked. */
static uint64_t g_nc_watch[VFS_MAX_MOUNTS];
static long     g_nc_looks[VFS_MAX_MOUNTS];
static long     g_nc_hits[VFS_MAX_MOUNTS];

static int nc_on(const struct vfs_mount *m) {
    return m->fs->lookup && m->fs->open_ident;
}

static void nc_clear(int mi) {
    memset(g_nc[mi], 0, sizeof g_nc[mi]);
}


/* DDR-SMP-3c-locks-3: serialize the FS driver's in-memory metadata (SFS
 * journal/B-tree, FAT cursor) across CPUs. A sleep-mutex, NOT a spinlock — the
 * FS op it guards descends into blk submit() which sched_block()s, and a
 * spinlock held across a block deadlocks spinners. Lock order is always
 * mount -> blk, never reversed. No IRQ touches `busy`, so no cli/sti. */
/* DDR-994: instrumented, NOT bounded. The spin is unchanged — if the holder
 * never releases, this still waits forever, exactly as before. What changed is
 * that it now says so once, instead of hanging in silence. This site is the
 * reason DDR-994 exists: it sits directly on the vfs_read path where OPEN-1's
 * CI captures hang, and a mount mutex is held by another THREAD, so if that
 * thread is stuck nobody will ever release it. */
/* DDR-1060 §5: also accounted in the lock_stat side table, so that on an
 * [apfreeze] this lock is VISIBLE -- PRE_LAUNCH_CHECKLIST §4.11 records that it
 * was not, and it is the prime suspect on OPEN-1 route 1's path. Only the live
 * waiter count and a completed-wait count; no cycles, because a yield wait is
 * wall time and a spin wait is burned cycles, and DDR-1047 was right that the
 * two must not share a column. begin() is called only once we know we are
 * actually going to wait, so an uncontended mnt_lock costs nothing. */
static void mnt_lock(struct vfs_mount *m) {
    uint32_t n = 0;
    uint64_t t0 = g_ticks;
    int noted = 0;
    int waiting = 0;
    while (__atomic_exchange_n(&m->busy, 1, __ATOMIC_ACQUIRE)) {
        if (!waiting) { waiting = 1; lock_wait_begin(&m->busy); }
        yield();
        if (++n >= YIELD_STALL_SPINS && (g_ticks - t0) >= YIELD_STALL_TICKS)
            yield_stall_note("mnt_lock", n, g_ticks - t0, &noted);
    }
    /* DDR-994 §8: we got in. If we had reported a stall, say it ENDED — a slow
     * wait and a stuck one are indistinguishable from the opening line alone. */
    if (waiting) lock_wait_end(&m->busy);
    yield_stall_done("mnt_lock", n, g_ticks - t0, &noted);
}
static void mnt_unlock(struct vfs_mount *m) {
    __atomic_store_n(&m->busy, 0, __ATOMIC_RELEASE);
}

/* DDR-954: take the mount lock and prove the mount is STILL LIVE.
 *
 * Acquiring the lock is necessary but NOT sufficient. mnt_get() runs before the
 * lock, so a thread can resolve a live mount, block on `busy` behind an
 * in-flight op, and be handed the lock only after vfs_unmount has freed the
 * context underneath it. It would then operate on freed memory with the lock
 * correctly held. Re-checking used/ctx AFTER acquisition closes that window:
 * vfs_unmount clears both while holding the same lock, so any waiter that wakes
 * afterwards observes the cleared state and bails with -EIO instead of running
 * on a dead context.
 *
 * Returns 1 with the lock HELD, or 0 with the lock RELEASED. */
static const struct vfs_fs_ops *mnt_fs(const struct vfs_mount *m);
static struct vfs_mount *mnt_get(int id);   /* DDR-1222 P1b: vfs_open_desc */
static int mnt_ro(int id);                  /* DDR-1235 U4 */
static int mnt_lock_live(struct vfs_mount *m) {
    mnt_lock(m);
    if (!m->used || !m->ctx || !mnt_fs(m)) {   /* DDR-1220 A2: fs is published last */
        mnt_unlock(m);
        return 0;
    }
    return 1;
}

/* DDR-1220: a mount's driver table, loaded once. 0 when the mount is gone
 * (vfs_unmount stores 0 under the lock); otherwise an entry of g_fs[], which
 * is never freed, so it is safe to read without the lock. */
static const struct vfs_fs_ops *mnt_fs(const struct vfs_mount *m) {
    return m ? __atomic_load_n(&m->fs, __ATOMIC_ACQUIRE) : 0;
}

/* DDR-1220: mnt_lock_live, and the table is still the one the caller
 * checked before the lock. Returns 1 with the lock HELD, or 0 with the lock
 * RELEASED. */
static int mnt_lock_same(struct vfs_mount *m, const struct vfs_fs_ops *fs) {
    if (!mnt_lock_live(m))
        return 0;
    if (m->fs != fs) {
        mnt_unlock(m);
        return 0;
    }
    return 1;
}


/* ---- DDR-1190 Amendment 3 (C2.1 P2): the page cache ----------------------
 *
 * Above the filesystems, keyed (mount, ident, page). A3.2: a hit calls no
 * filesystem op. A3.3/A3.11: only an overwrite inside the file's size on an
 * in-place filesystem (shared_write) is deferred; every other write goes
 * through and then updates the cached page. Every cache operation runs with
 * the owning mount's lock held; g_pc_lk guards the tables, and every copy to
 * or from a cached frame happens under it, so evicting a clean page of
 * another mount can never free a frame someone is copying. A frame is filled
 * (fs->read, which blocks) while its entry is not yet `valid`, so eviction
 * skips it. Frames are freed after g_pc_lk is dropped. */

#define PC_PG        4096u
#define PC_FH        64u                  /* files with deferred writes      */
#define PC_AGE_TICKS tune(TUNE_WRITEBACK)  /* V6: write back after 5 s; TU4: 500u */
#define PC_RUN_TICKS 100u                 /* the thread wakes every 1 s      */

struct pc_ent {
    uint64_t frame;                       /* 0: free slot                    */
    uint64_t ident;
    uint64_t dirty_t;                     /* g_ticks when first dirtied      */
    uint64_t use_t;                       /* g_ticks of the last access      */
    uint32_t pg;
    int16_t  mnt;
    uint8_t  valid;                       /* 0 while being filled            */
    uint8_t  dirty;
    uint16_t wgen;                        /* bumped by every deferred write  */
};
struct pc_fh {                            /* the write-back handle (A3.11)   */
    struct vfs_file vf;
    uint64_t ident;
    int16_t  mnt;
    uint8_t  used;
};

static spinlock_t     g_pc_lk = SPINLOCK_INIT;
static struct pc_ent *g_pc;
static uint32_t       g_pc_cap;
static uint8_t        g_pc_init;          /* 1 ok, 2 allocation failed       */
static struct pc_fh   g_pc_fh[PC_FH];
static uint64_t       g_pc_reads[VFS_MAX_MOUNTS];   /* fs->read calls (arm E) */
static int            g_pc_thread;

/* DDR-1190 A3.17: the append buffer. One per file with deferred appends: the
 * bytes [base, base + len) wait in whole frames until write-back. [base,
 * base + sent) already reached the device (a write-back that failed part way,
 * SFS only). SFS keeps each write as its own segment, one extent each. The
 * buffer belongs to its mount: it is changed only under that mount's lock;
 * g_pc_lk guards the table. */
#define PC_AB      16u                    /* files with an append buffer     */
#define PC_AB_FR   16u                    /* frames per buffer (64 KiB)      */
#define PC_AB_SEG  4u                     /* SFS: at most 4 extents          */
#define PC_AB_MAX  (PC_AB_FR * PC_PG)
struct pc_ab {
    struct vfs_file vf;                   /* the writer's handle, for write-back */
    uint64_t ident;
    uint64_t base;                        /* first byte the buffer holds     */
    uint64_t dend;                        /* A3.19: device's end at open     */
    uint64_t resv;                        /* A3.19: units it holds reserved  */
    uint64_t dirty_t;
    uint64_t frame[PC_AB_FR];
    uint32_t len;
    uint32_t sent;
    uint32_t seg[PC_AB_SEG];              /* SFS: relative end of each write */
    uint8_t  nseg;
    uint8_t  sseg;                        /* SFS: segments already written   */
    int16_t  mnt;
    uint8_t  used;
};
static struct pc_ab   g_pc_ab[PC_AB];

static int pc_ready(void) {
    if (__atomic_load_n(&g_pc_init, __ATOMIC_ACQUIRE))
        return g_pc_init == 1;
    uint64_t want = pmm_total_page_count() / 16u;      /* A3.6: the cap      */
    if (want < 64u) want = 64u;
    uint64_t bytes = want * sizeof(struct pc_ent);
    unsigned order = 0;
    while ((PC_PG << order) < bytes) order++;
    uint64_t pa = pmm_alloc_pages(order);
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    if (!g_pc_init) {
        if (pa) {
            memset((void *)(uintptr_t)pa, 0, (size_t)PC_PG << order);
            g_pc = (struct pc_ent *)(uintptr_t)pa;
            g_pc_cap = (uint32_t)want;
            pa = 0;
        }
        __atomic_store_n(&g_pc_init, g_pc ? 1 : 2, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_pc_lk, fl);
    if (pa) pmm_free_pages(pa, order);                 /* lost the race      */
    return g_pc_init == 1;
}

/* A mount is cached when its filesystem names files and no transaction is open. */
/* DDR-1213 P2b: the page-cache key of a handle. An inode's handle carries
 * its key (it moves on orphaning and on a FAT32 rename); a private handle's
 * key is its ident, as before. Every cache call takes the key from here. */
static uint64_t fkey(const struct vfs_mount *m, const struct vfs_file *f) {
    return f->keyed ? f->key : m->fs->ident(m->ctx, f);
}

static int pc_on(const struct vfs_mount *m) {
    return m->fs->ident && !m->txn && pc_ready();
}

static int pc_find(int mi, uint64_t ident, uint32_t pg) {   /* under g_pc_lk */
    for (uint32_t i = 0; i < g_pc_cap; i++) {
        const struct pc_ent *e = &g_pc[i];
        if (e->frame && e->mnt == mi && e->ident == ident && e->pg == pg)
            return (int)i;
    }
    return -1;
}

/* A free slot, or the least recently used clean valid page of any mount;
 * -1 if every page is dirty or being filled. *old gets a frame to free. */
static int pc_slot(uint64_t *old) {                          /* under g_pc_lk */
    int lru = -1;
    for (uint32_t i = 0; i < g_pc_cap; i++) {
        const struct pc_ent *e = &g_pc[i];
        if (!e->frame)
            return (int)i;
        if (e->valid && !e->dirty && (lru < 0 || e->use_t < g_pc[lru].use_t))
            lru = (int)i;
    }
    if (lru >= 0) {
        *old = g_pc[lru].frame;
        g_pc[lru].frame = 0;
    }
    return lru;
}

/* The cached page (mi, ident, pg) of file f, filled from the filesystem on a
 * miss. Mount lock held. Returns the slot, or -1 (no frame, no slot, or a
 * read error) and the caller falls back to the filesystem. */
static int pc_get(struct vfs_mount *m, int mi, const struct vfs_file *f,
                  uint64_t ident, uint32_t pg, int *fresh) {
    *fresh = 0;
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    int i = pc_find(mi, ident, pg);
    if (i >= 0) {
        g_pc[i].use_t = g_ticks;
        spin_unlock_irqrestore(&g_pc_lk, fl);
        return i;
    }
    spin_unlock_irqrestore(&g_pc_lk, fl);

    uint64_t frame = pmm_alloc_page();
    if (!frame)
        return -1;
    /* A3.14: only a whole page is kept. A short fill (the file's last page,
     * an ext4 hole, a short FAT32 chain) is not cached; the caller reads it
     * from the filesystem, which then decides what the bytes are. */
    uint64_t off = (uint64_t)pg * PC_PG;
    g_pc_reads[mi]++;                                        /* arm E        */
    int r = m->fs->read(m->ctx, f, off, (void *)(uintptr_t)frame, PC_PG);
    if (r != (int)PC_PG) {
        pmm_free_page(frame);
        return -1;
    }
    uint64_t old = 0;
    fl = spin_lock_irqsave(&g_pc_lk);
    i = pc_slot(&old);
    if (i >= 0) {
        struct pc_ent *e = &g_pc[i];
        e->frame = frame; e->ident = ident; e->pg = pg; e->mnt = (int16_t)mi;
        e->dirty = 0; e->dirty_t = 0; e->use_t = g_ticks; e->valid = 1;
        frame = 0;
        *fresh = 1;
    }
    spin_unlock_irqrestore(&g_pc_lk, fl);
    if (old) pmm_free_page(old);
    if (frame) pmm_free_page(frame);                         /* no slot      */
    return i;
}

/* Copy the cached page (mi, ident, pg) into `buf` (A3.15: reads only; a
 * deferred write uses pc_defer). The slot is re-checked under g_pc_lk, because another CPU
 * may have evicted a clean page since pc_get returned it: on a mismatch the
 * page is fetched again. Returns n, or -1 if the page could not be held (not
 * a whole page, no frame, no slot); the caller then uses the filesystem.
 * Mount lock held. */
static int pc_rw(struct vfs_mount *m, int mi, const struct vfs_file *f, uint64_t ident,
                 uint32_t pg, uint32_t at, void *buf, uint32_t n) {
    for (int tries = 0; tries < 3; tries++) {
        int fresh = 0;
        int i = pc_get(m, mi, f, ident, pg, &fresh);
        if (i < 0)
            return -1;
        uint64_t fl = spin_lock_irqsave(&g_pc_lk);
        struct pc_ent *e = &g_pc[i];
        if (e->frame && e->valid && e->mnt == mi && e->ident == ident && e->pg == pg) {
            memcpy(buf, (uint8_t *)(uintptr_t)e->frame + at, n);
            e->use_t = g_ticks;
            spin_unlock_irqrestore(&g_pc_lk, fl);
            return (int)n;
        }
        spin_unlock_irqrestore(&g_pc_lk, fl);
    }
    return -1;
}

/* A3.15: a deferred write is at most PC_DEFER_PAGES pages long, because
 * pc_defer copies it with interrupts off. */
#define PC_DEFER_PAGES 16u

/* A3.15: copy a deferred overwrite into its cached pages, all or none, under
 * one hold of g_pc_lk, and mark them dirty. Returns 0, or -1 if a page is no
 * longer cached; then no cached byte has changed and the caller writes
 * through. len >= 1 and at most PC_DEFER_PAGES * PC_PG. */
static int pc_defer(int mi, uint64_t ident, uint64_t off, const void *buf, uint32_t len) {
    uint32_t p0 = (uint32_t)(off / PC_PG), p1 = (uint32_t)((off + len - 1) / PC_PG);
    int slot[PC_DEFER_PAGES + 1];
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    for (uint32_t pg = p0; pg <= p1; pg++) {
        int i = pc_find(mi, ident, pg);
        if (i < 0 || !g_pc[i].valid) {
            spin_unlock_irqrestore(&g_pc_lk, fl);
            return -1;
        }
        slot[pg - p0] = i;
    }
    const uint8_t *b = (const uint8_t *)buf;
    uint64_t pos = off, end = off + len;
    for (uint32_t k = 0; k <= p1 - p0; k++) {
        struct pc_ent *e = &g_pc[slot[k]];
        uint32_t at = (uint32_t)(pos % PC_PG);
        uint32_t n = PC_PG - at < end - pos ? PC_PG - at : (uint32_t)(end - pos);
        memcpy((uint8_t *)(uintptr_t)e->frame + at, b, n);
        if (!e->dirty) { e->dirty = 1; e->dirty_t = g_ticks; }
        e->wgen++;
        e->use_t = g_ticks;
        pos += n; b += n;
    }
    spin_unlock_irqrestore(&g_pc_lk, fl);
    return 0;
}

/* After a write that went through: bring the cached pages it covers up to
 * date. A page not cached stays uncached. */
static void pc_update(int mi, uint64_t ident, uint64_t off, const void *buf, uint32_t len) {
    const uint8_t *b = (const uint8_t *)buf;
    while (len) {
        uint32_t pg = (uint32_t)(off / PC_PG), at = (uint32_t)(off % PC_PG);
        uint32_t n = PC_PG - at < len ? PC_PG - at : len;
        uint64_t fl = spin_lock_irqsave(&g_pc_lk);
        int i = pc_find(mi, ident, pg);
        if (i >= 0 && g_pc[i].valid)
            memcpy((uint8_t *)(uintptr_t)g_pc[i].frame + at, b, n);
        spin_unlock_irqrestore(&g_pc_lk, fl);
        off += n; b += n; len -= n;
    }
}

static struct pc_fh *pc_fh_find(int mi, uint64_t ident) {   /* under g_pc_lk */
    for (unsigned k = 0; k < PC_FH; k++)
        if (g_pc_fh[k].used && g_pc_fh[k].mnt == mi && g_pc_fh[k].ident == ident)
            return &g_pc_fh[k];
    return 0;
}

/* A3.16: after a write that went through, raise the file's write-back handle
 * to the writer's size, so a later write-back does not write a smaller size
 * back (FAT32 writes max(end, f->size) into the directory entry). */
static void pc_fh_grow(int mi, uint64_t ident, uint64_t size) {
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    struct pc_fh *h = pc_fh_find(mi, ident);
    if (h && h->vf.size < size)
        h->vf.size = size;
    spin_unlock_irqrestore(&g_pc_lk, fl);
}

/* A3.16: whether the file has a dirty cached page in [from, to). */
static int pc_dirty_in(int mi, uint64_t ident, uint64_t from, uint64_t to) {
    if (to <= from)
        return 0;
    uint32_t p0 = (uint32_t)(from / PC_PG), p1 = (uint32_t)((to - 1) / PC_PG);
    int any = 0;
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    for (uint32_t i = 0; i < g_pc_cap && !any; i++) {
        const struct pc_ent *e = &g_pc[i];
        any = e->frame && e->valid && e->dirty && e->mnt == mi && e->ident == ident &&
              e->pg >= p0 && e->pg <= p1;
    }
    spin_unlock_irqrestore(&g_pc_lk, fl);
    return any;
}

/* ---- DDR-1190 A3.17: the append buffer ----------------------------------- */

static void pc_thread_start(void);
static int  pc_writeback(struct vfs_mount *m, int mi, uint64_t ident, int all);

static int pc_ab_on(struct vfs_mount *m) {
    return m->fs->ident && m->fs->defer_reserve && pc_ready();
}

static struct pc_ab *pc_ab_find(int mi, uint64_t ident) {   /* under g_pc_lk */
    for (unsigned k = 0; k < PC_AB; k++)
        if (g_pc_ab[k].used && g_pc_ab[k].mnt == mi && g_pc_ab[k].ident == ident)
            return &g_pc_ab[k];
    return 0;
}

static struct pc_ab *pc_ab_get(int mi, uint64_t ident) {
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    struct pc_ab *ab = pc_ab_find(mi, ident);
    spin_unlock_irqrestore(&g_pc_lk, fl);
    return ab;
}

/* Copy n bytes between buf and the buffer at relative offset `at`. Into the
 * buffer, every missing frame is allocated first, so a failure changes no
 * byte. Mount lock held. 0, or -1 if a frame could not be had. */
static int pc_ab_copy(struct pc_ab *ab, uint32_t at, void *buf, uint32_t n, int to_ab) {
    if (!n)
        return 0;
    if (at + n > PC_AB_MAX)
        return -1;
    for (uint32_t fi = at / PC_PG; fi <= (at + n - 1) / PC_PG; fi++) {
        if (ab->frame[fi])
            continue;
        if (!to_ab)
            return -1;
        uint64_t fr = pmm_alloc_page();
        if (!fr)
            return -1;
        ab->frame[fi] = fr;
    }
    uint8_t *b = (uint8_t *)buf;
    while (n) {
        uint32_t fo = at % PC_PG;
        uint32_t k = PC_PG - fo < n ? PC_PG - fo : n;
        uint8_t *p = (uint8_t *)(uintptr_t)ab->frame[at / PC_PG] + fo;
        if (to_ab) memcpy(p, b, k); else memcpy(b, p, k);
        at += k; b += k; n -= k;
    }
    return 0;
}

/* Release a buffer and its frames. Mount lock held. */
static void pc_ab_free(struct pc_ab *ab) {
    uint64_t fr[PC_AB_FR];
    for (unsigned i = 0; i < PC_AB_FR; i++) {
        fr[i] = ab->frame[i];
        ab->frame[i] = 0;
    }
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    ab->used = 0;
    spin_unlock_irqrestore(&g_pc_lk, fl);
    for (unsigned i = 0; i < PC_AB_FR; i++)
        if (fr[i]) pmm_free_page(fr[i]);
}

/* Drop a buffer unwritten (unlink, DISCARD, transaction abort): its
 * reservation is given back. Mount lock held. */
static void pc_ab_drop(struct vfs_mount *m, struct pc_ab *ab) {
    if (m->fs && m->fs->defer_unreserve && ab->resv)
        m->fs->defer_unreserve(m->ctx, ab->resv);       /* A3.19: exactly */
    ab->resv = 0;
    pc_ab_free(ab);
}

/* A3.17: write the buffer back. FAT32 and pdrive: one write of the rest;
 * SFS: one write per segment, in order, each one extent, so sfs_write keeps
 * its own order (data, inode, B+tree, then the superblock after a barrier).
 * The reservation is released just before the writes and taken again for
 * whatever is left if one fails. Mount lock held. 0, or the first error. */
static int pc_ab_flush(struct vfs_mount *m, int mi, struct pc_ab *ab) {
    int shared = m->fs->shared_write;
    int rc = 0;
    if (m->fs->defer_unreserve && ab->resv)
        m->fs->defer_unreserve(m->ctx, ab->resv);
    ab->resv = 0;
    while (ab->sent < ab->len) {
        uint32_t upto = shared ? ab->len : ab->seg[ab->sseg];
        uint32_t n = upto - ab->sent;
        unsigned order = 0;
        while ((PC_PG << order) < n) order++;
        uint64_t tmp = pmm_alloc_pages(order);
        if (!tmp) { rc = -ENOMEM; break; }
        (void)pc_ab_copy(ab, ab->sent, (void *)(uintptr_t)tmp, n, 0);
        struct vfs_file vf = ab->vf;
        vf.size = ab->base + ab->sent;          /* the device size now     */
        int r = m->fs->write(m->ctx, &vf, ab->base + ab->sent,
                             (const void *)(uintptr_t)tmp, n);
        if (r >= 0 && (uint32_t)r == n)      /* A3.19: cached pages follow */
            pc_update(mi, ab->ident, ab->base + ab->sent,
                      (const void *)(uintptr_t)tmp, n);
        pmm_free_pages(tmp, order);
        if (r < 0 || (uint32_t)r != n) { rc = r < 0 ? r : -EIO; break; }
        ab->sent = upto;
        if (!shared) ab->sseg++;
    }
    if (ab->sent == ab->len) {
        pc_fh_grow(mi, ab->ident, ab->base + ab->len);       /* A3.17, M7 */
        pc_ab_free(ab);
        return 0;
    }
    if (m->fs->defer_reserve) {             /* keep the rest reserved     */
        uint64_t dev = ab->base + ab->sent;
        long u = m->fs->defer_reserve(m->ctx, &ab->vf, dev,
                                      dev > ab->dend ? dev : ab->dend,
                                      ab->base + ab->len,
                                      (uint32_t)(ab->nseg - ab->sseg));
        ab->resv = u > 0 ? (uint64_t)u : 0;
    }
    return rc;
}

static const uint8_t g_pc_zero[256];            /* A3.22: a hole's source */

/* A3.17: take a write into the file's append buffer. 1 if taken or refused
 * here (*out is the result), 0 if the write goes the usual way. Mount lock
 * held. */
static int pc_ab_write(struct vfs_mount *m, int mi, struct vfs_file *f, uint64_t ident,
                       uint64_t off, const void *buf, uint32_t len, int *out) {
    int shared = m->fs->shared_write;
    uint64_t end = off + len;
    struct pc_ab *ab = pc_ab_get(mi, ident);
    if (ab) {
        uint64_t dev = ab->base + ab->sent, bend = ab->base + ab->len;
        /* A write below the buffer is not taken either: the buffer lands
         * first, so the filesystem never records a size naming bytes it
         * does not hold yet (FAT32 writes max(end, f->size)). */
        int take = shared
            ? (off >= dev && off <= bend && end <= ab->base + PC_AB_MAX)
            : (off == bend && ab->nseg < PC_AB_SEG && end <= ab->base + PC_AB_MAX);
        if (take) {
            uint64_t ne = end > bend ? end : bend;
            long u = m->fs->defer_reserve(m->ctx, f, dev, bend, ne,
                                          (uint32_t)(ab->nseg - ab->sseg));
            if (u >= 0) {
                if (pc_ab_copy(ab, (uint32_t)(off - ab->base), (void *)buf, len, 1) == 0) {
                    ab->resv += (uint64_t)u;
                    ab->len = (uint32_t)(ne - ab->base);
                    if (!shared) ab->seg[ab->nseg++] = ab->len;
                    if (end > f->size) f->size = end;
                    *out = (int)len;
                    return 1;
                }
                if (m->fs->defer_unreserve && u > 0)
                    m->fs->defer_unreserve(m->ctx, (uint64_t)u);
            }
        }
        /* The buffer cannot take it: write the buffer back first. */
        int w = pc_ab_flush(m, mi, ab);
        if (w) { *out = w; return 1; }
    }
    /* Open a buffer: an append at the file's end, or, on an in-place
     * filesystem, a write that starts inside a partial last page (A3.18):
     * the buffer then starts at that page and holds the device's tail. A
     * write past the end there (A3.22) starts the buffer at the end, with
     * zeros up to the write. */
    uint64_t base = off;
    int tail = 0;
    if (shared && off > f->size) {
        /* A3.23: another handle may have grown the file; the hole starts
         * at the file's current end, or there is no hole buffer. */
        uint64_t cs;
        if (!m->fs->cur_size || m->fs->cur_size(m->ctx, f, &cs) != 0)
            return 0;
        if (cs > f->size) f->size = cs;                      /* M22 */
    }
    if (off != f->size) {
        uint64_t pstart = f->size & ~(uint64_t)(PC_PG - 1);
        if (shared && off > f->size) {
            base = f->size;                                  /* A3.22, M21b */
        } else {
            if (!shared || (f->size % PC_PG) == 0 || off < pstart || off > f->size)
                return 0;
            base = pstart; tail = 1;                         /* A3.18, M10 */
        }
    }
    uint64_t be = end > f->size ? end : f->size;            /* buffer's end */
    if (be - base > PC_AB_MAX)
        return 0;
    /* A3.19: the tail fill reads the device; a dirty cached page over it is
     * written back first. If that fails, no buffer: the write goes through,
     * which updates cached pages itself. */
    if (tail && pc_dirty_in(mi, ident, base, be) && pc_writeback(m, mi, ident, 1) != 0)
        return 0;
    /* A3.19: reserve only the growth past the device's end. */
    long u = m->fs->defer_reserve(m->ctx, f, f->size, f->size, be, 0);   /* M11 */
    if (u < 0)
        return 0;
    ab = 0;
    for (int tries = 0; tries < 2 && !ab; tries++) {
        struct pc_ab *old = 0;
        uint64_t fl = spin_lock_irqsave(&g_pc_lk);
        for (unsigned k = 0; k < PC_AB && !ab; k++) {
            if (!g_pc_ab[k].used) {
                ab = &g_pc_ab[k];
                memset(ab, 0, sizeof *ab);
                ab->used = 1; ab->mnt = (int16_t)mi; ab->ident = ident;
            } else if (g_pc_ab[k].mnt == mi &&
                       (!old || g_pc_ab[k].dirty_t < old->dirty_t)) {
                old = &g_pc_ab[k];
            }
        }
        spin_unlock_irqrestore(&g_pc_lk, fl);
        /* A3.17: a full table makes room by writing back this mount's oldest
         * buffer (the only mount whose lock is held); never by refusing. */
        if (!ab && (!old || pc_ab_flush(m, mi, old) != 0))
            break;
    }
    if (ab) {
        ab->vf = *f; ab->base = base; ab->dirty_t = g_ticks;
        ab->dend = f->size; ab->resv = (uint64_t)u;
        int ok = 1;
        if (tail) {                         /* the device's [base, size)   */
            uint32_t tn = (uint32_t)(f->size - base);
            uint64_t fr = pmm_alloc_page();
            if (!fr) ok = 0;
            else {
                ab->frame[0] = fr;
                g_pc_reads[mi]++;
                ok = m->fs->read(m->ctx, f, base, (void *)(uintptr_t)fr, tn) == (int)tn;
            }
        }
        /* A3.22: the hole [size, off) holds zeros; the flush writes them. */
        for (uint64_t z = f->size; ok && z < off; ) {
            uint32_t k = off - z < sizeof g_pc_zero ? (uint32_t)(off - z)
                                                    : (uint32_t)sizeof g_pc_zero;
            ok = pc_ab_copy(ab, (uint32_t)(z - base), (void *)g_pc_zero, k, 1) == 0;
            z += k;
        }
        if (ok && pc_ab_copy(ab, (uint32_t)(off - base), (void *)buf, len, 1) == 0) {
            ab->len = (uint32_t)(be - base);
            if (!shared) { ab->seg[0] = len; ab->nseg = 1; }
            if (end > f->size) f->size = end;
            *out = (int)len;
            pc_thread_start();
            return 1;
        }
        pc_ab_free(ab);
    }
    if (m->fs->defer_unreserve && u > 0)
        m->fs->defer_unreserve(m->ctx, (uint64_t)u);
    return 0;
}

/* A3.11: keep the latest handle of a file with deferred writes. 0, or -1 if
 * the handle table is full (the caller then writes through). */
static int pc_fh_note(int mi, uint64_t ident, const struct vfs_file *f) {
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    struct pc_fh *h = pc_fh_find(mi, ident);
    for (unsigned k = 0; !h && k < PC_FH; k++)
        if (!g_pc_fh[k].used) h = &g_pc_fh[k];
    if (h) {
        /* A3.14: keep the largest size seen. Every deferred write was inside
         * its own writer's size, so the largest covers them all. */
        uint64_t keep = h->used && h->vf.size > f->size ? h->vf.size : f->size;
        h->vf = *f; h->vf.size = keep;
        h->ident = ident; h->mnt = (int16_t)mi; h->used = 1;
    }
    spin_unlock_irqrestore(&g_pc_lk, fl);
    return h ? 0 : -1;
}

/* Write back the dirty pages of one file (all = 1: every dirty page; else
 * only pages dirty for at least PC_AGE_TICKS). Mount lock held. Returns 0 or
 * the first write error; a page whose write failed stays dirty. A page is
 * copied out under g_pc_lk into a bounce frame, so the filesystem never reads
 * a frame eviction could free. */
static int pc_writeback(struct vfs_mount *m, int mi, uint64_t ident, int all) {
    /* A3.17: the append buffer first, so the pages' write-back below sees
     * the grown size. A buffer that is not written stays the device's end. */
    struct pc_ab *ab = pc_ab_get(mi, ident);
    if (ab && (all || g_ticks - ab->dirty_t >= PC_AGE_TICKS)) {
        int w = pc_ab_flush(m, mi, ab);                          /* M9b */
        if (w)
            return w;
        ab = pc_ab_get(mi, ident);
    }
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    struct pc_fh *h = pc_fh_find(mi, ident);
    struct vfs_file vf;
    int have = h != 0;
    if (have) vf = h->vf;
    spin_unlock_irqrestore(&g_pc_lk, fl);
    if (!have)
        return 0;
    if (ab && vf.size > ab->base + ab->sent)
        vf.size = ab->base + ab->sent;        /* never name unwritten bytes */
    uint64_t bounce = pmm_alloc_page();
    if (!bounce)
        return -ENOMEM;
    int rc = 0;
    for (uint32_t i = 0; i < g_pc_cap; i++) {
        fl = spin_lock_irqsave(&g_pc_lk);
        struct pc_ent *e = &g_pc[i];
        int go = e->frame && e->valid && e->dirty && e->mnt == mi && e->ident == ident &&
                 (all || g_ticks - e->dirty_t >= PC_AGE_TICKS);
        uint32_t pg = e->pg;
        uint16_t gen = e->wgen;
        if (go)              /* the page stays dirty, so it is not evictable */
            memcpy((void *)(uintptr_t)bounce, (void *)(uintptr_t)e->frame, PC_PG);
        spin_unlock_irqrestore(&g_pc_lk, fl);
        if (!go)
            continue;
        uint64_t off = (uint64_t)pg * PC_PG;
        uint32_t n = vf.size > off ? (uint32_t)(vf.size - off < PC_PG ? vf.size - off : PC_PG) : 0;
        int r = n ? m->fs->write(m->ctx, &vf, off, (const void *)(uintptr_t)bounce, n) : 0;
        if (r < 0 || (uint32_t)r != n) {
            if (!rc) rc = r < 0 ? r : -EIO;
            continue;                         /* stays dirty (A3.4)          */
        }
        fl = spin_lock_irqsave(&g_pc_lk);
        if (e->frame && e->mnt == mi && e->ident == ident && e->pg == pg && e->wgen == gen)
            e->dirty = 0;                     /* not written again meanwhile */
        spin_unlock_irqrestore(&g_pc_lk, fl);
    }
    pmm_free_page(bounce);
    fl = spin_lock_irqsave(&g_pc_lk);
    int left = 0;
    for (uint32_t i = 0; i < g_pc_cap && !left; i++)
        left = g_pc[i].frame && g_pc[i].dirty && g_pc[i].mnt == mi && g_pc[i].ident == ident;
    if (!left && (h = pc_fh_find(mi, ident)) != 0)
        h->used = 0;
    spin_unlock_irqrestore(&g_pc_lk, fl);
    return rc;
}

/* Write back every file of a mount that has deferred writes, but not the one named by `but` (0: all of them).
 * Mount lock held. */
static int pc_writeback_but(struct vfs_mount *m, int mi, int all, const uint64_t *but) {
    int rc = 0;
    for (unsigned k = 0; k < PC_FH; k++) {
        uint64_t fl = spin_lock_irqsave(&g_pc_lk);
        int go = g_pc_fh[k].used && g_pc_fh[k].mnt == mi;
        uint64_t ident = g_pc_fh[k].ident;
        spin_unlock_irqrestore(&g_pc_lk, fl);
        if (go && !(but && ident == *but)) {
            int r = pc_writeback(m, mi, ident, all);
            if (r && !rc) rc = r;
        }
    }
    for (unsigned k = 0; k < PC_AB; k++) {   /* A3.17: files with only a buffer */
        uint64_t fl = spin_lock_irqsave(&g_pc_lk);
        int go = g_pc_ab[k].used && g_pc_ab[k].mnt == mi;
        uint64_t ident = g_pc_ab[k].ident;
        spin_unlock_irqrestore(&g_pc_lk, fl);
        if (go && !(but && ident == *but)) {
            int r = pc_writeback(m, mi, ident, all);
            if (r && !rc) rc = r;
        }
    }
    return rc;
}

static int pc_writeback_mount(struct vfs_mount *m, int mi, int all) {
    return pc_writeback_but(m, mi, all, 0);
}

/* Drop pages: one file (file = 1) or the whole mount, dirty pages included,
 * and their write-back handles. The caller writes back first where A3.11 says
 * so. Mount lock held. */
static void ino_shrink(struct vfs_mount *m, uint64_t key, uint64_t size);

static void pc_drop(int mi, int file, uint64_t ident) {
    for (uint32_t i = 0; g_pc && i < g_pc_cap; i++) {
        uint64_t frame = 0;
        uint64_t fl = spin_lock_irqsave(&g_pc_lk);
        struct pc_ent *e = &g_pc[i];
        if (e->frame && e->valid && e->mnt == mi && (!file || e->ident == ident)) {
            frame = e->frame;
            e->frame = 0;
        }
        spin_unlock_irqrestore(&g_pc_lk, fl);
        if (frame) pmm_free_page(frame);
    }
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    for (unsigned k = 0; k < PC_FH; k++)
        if (g_pc_fh[k].used && g_pc_fh[k].mnt == mi && (!file || g_pc_fh[k].ident == ident))
            g_pc_fh[k].used = 0;
    spin_unlock_irqrestore(&g_pc_lk, fl);
    for (unsigned k = 0; k < PC_AB; k++) {   /* A3.17: and append buffers */
        struct pc_ab *ab = &g_pc_ab[k];
        /* A3.19: decided under g_pc_lk, where other mounts claim slots. A
         * match is this mount's, whose lock is held, so it stays. */
        fl = spin_lock_irqsave(&g_pc_lk);
        int go = ab->used && ab->mnt == mi && (!file || ab->ident == ident);
        uint64_t key = ab->ident, dev = ab->base + ab->sent;
        if (dev < ab->dend)                 /* A3.18 tail: the device's end */
            dev = ab->dend;
        spin_unlock_irqrestore(&g_pc_lk, fl);
        if (go) {
            pc_ab_drop(&g_mounts[mi], ab);
            /* DDR-1213 P2b.2: bytes never sent are gone; the shared size
             * falls back to the device's, max(dend, base + sent). */
            ino_shrink(&g_mounts[mi], key, dev);
        }
    }
}

/* DDR-1213 P2b: move a file's cached pages, write-back handle and append
 * buffer from key `from` to key `to`, and give the two handle copies the
 * file's new key, `gone` flag and directory place (an orphan's is gone, so
 * fat32_write never writes back to its old entry). Mount lock held. */
static void pc_rekey(int mi, uint64_t from, uint64_t to, uint8_t gone,
                     uint32_t dclus, uint16_t doff) {
    uint64_t fl = spin_lock_irqsave(&g_pc_lk);
    for (uint32_t i = 0; g_pc && i < g_pc_cap; i++)
        if (g_pc[i].frame && g_pc[i].mnt == mi && g_pc[i].ident == from)
            g_pc[i].ident = to;
    for (unsigned k = 0; k < PC_FH; k++) {
        struct pc_fh *h = &g_pc_fh[k];
        if (h->used && h->mnt == mi && h->ident == from) {
            h->ident = to;
            h->vf.key = to; h->vf.keyed = 1; h->vf.gone = gone;
            h->vf.dirent_clus = dclus; h->vf.dirent_off = doff;
        }
    }
    for (unsigned k = 0; k < PC_AB; k++) {
        struct pc_ab *ab = &g_pc_ab[k];
        if (ab->used && ab->mnt == mi && ab->ident == from) {
            ab->ident = to;
            ab->vf.key = to; ab->vf.keyed = 1; ab->vf.gone = gone;
            ab->vf.dirent_clus = dclus; ab->vf.dirent_off = doff;
        }
    }
    spin_unlock_irqrestore(&g_pc_lk, fl);
}

/* A3.6: drop clean pages, least recently used first, until `want` frames are
 * freed. No lock but g_pc_lk; safe from any context that may take it. */
uint64_t vfs_pcache_shrink(uint64_t want) {
    uint64_t got = 0;
    while (g_pc && got < want) {
        uint64_t old = 0;
        uint64_t fl = spin_lock_irqsave(&g_pc_lk);
        int lru = -1;
        for (uint32_t i = 0; i < g_pc_cap; i++) {
            const struct pc_ent *e = &g_pc[i];
            if (e->frame && e->valid && !e->dirty && (lru < 0 || e->use_t < g_pc[lru].use_t))
                lru = (int)i;
        }
        if (lru >= 0) { old = g_pc[lru].frame; g_pc[lru].frame = 0; }
        spin_unlock_irqrestore(&g_pc_lk, fl);
        if (!old)
            break;
        pmm_free_page(old);
        got++;
    }
    return got;
}

/* V6: the write-back thread. Every second it writes back each page dirty for
 * at least 5 s, one mount at a time under that mount's lock. */
static spinlock_t g_pc_sleep_lk = SPINLOCK_INIT;

static void pc_thread(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t fl = spin_lock_irqsave(&g_pc_sleep_lk);
        volatile int done = 0;
        sched_block_timeout(&g_pc_sleep_lk, &done, PC_RUN_TICKS);
        spin_unlock_irqrestore(&g_pc_sleep_lk, fl);
        for (int mi = 0; mi < VFS_MAX_MOUNTS; mi++) {
            struct vfs_mount *m = &g_mounts[mi];
            if (!m->used || mnt_ro(mi) || !mnt_lock_live(m))   /* DDR-1235 U7 */
                continue;
            if (m->fs && m->fs->write && !m->txn) /* A3.14: under the lock */
                (void)pc_writeback_mount(m, mi, 0);
            mnt_unlock(m);
        }
    }
}

static void pc_thread_start(void) {
    if (__atomic_exchange_n(&g_pc_thread, 1, __ATOMIC_ACQ_REL))
        return;
    if (!sched_create(pc_thread, 0, "pcwb"))
        __atomic_store_n(&g_pc_thread, 0, __ATOMIC_RELEASE);
}

/* ---- DDR-994 sec.6 arm B: prove the detector is WIRED, not merely callable ---
 * Arm A drives yield_stall_note() directly, and would pass even if no real call
 * site ever invoked it — DDR-988 sec.9's vacuous gate, and DDR-993 sec.5 is the
 * freshest reminder that a check only tests what it can express. So this arm
 * goes through the REAL mnt_lock.
 *
 * The scratch mount is deliberately NOT one of g_mounts: mnt_lock touches only
 * `busy`, so a private struct exercises the identical code path while being
 * incapable of stalling a live filesystem. The waiter spins exactly as a real
 * caller would, reports once at the threshold, and is released by the arming
 * thread afterwards — a hang that ENDS, so the gate cannot wedge the boot.
 *
 * Opt-in via probe_enabled() (DDR-804): this arm burns a cpu for ~7 s by
 * design, which the other 152 gates must not pay for. */
static struct vfs_mount g_yieldstall_scratch;

void vfs_yieldstall_arm(int hold) {
    __atomic_store_n(&g_yieldstall_scratch.busy, hold ? 1 : 0, __ATOMIC_RELEASE);
}

void vfs_yieldstall_wait(void) {
    mnt_lock(&g_yieldstall_scratch);      /* the real thing, not a copy of it */
    mnt_unlock(&g_yieldstall_scratch);
}

static int g_default_mnt = -1;          /* process root mount (5b, ADR-022) */
void vfs_set_default_mnt(int mnt) { g_default_mnt = mnt; }
int  vfs_default_mnt(void)        { return g_default_mnt; }

/* ---- DDR-1213 P4.1: mount points -----------------------------------------
 *
 * Four fixed names (operator, #45 7600369636 Q2). Each is bound by blk index;
 * vfs_mount binds it to the newest mount of that device and vfs_unmount
 * unbinds it. Ids are read and written atomically; a stale id fails the
 * mount-lock liveness check (DDR-954) and an unbound one gives -ENOENT. */
struct vfs_mp { const char *name; const char *fs; int blk; int mnt; };
#define MP_STICK 4                        /* DDR-1235 U1: from here on, the USB sticks */
#define MP_N     (MP_STICK + (int)BLK_REMOVABLE_MAX)
static struct vfs_mp g_mp[MP_N] = {       /* P4.5: fs is the only driver bound */
    { "fat", "fat32", -1, -1 }, { "sfs", "sfs", -1, -1 },
    { "ext4", "ext4", -1, -1 }, { "persist", "sfs", -1, -1 },
    { "usb0", "fat32", -1, -1 }, { "usb1", "fat32", -1, -1 },
    { "usb2", "fat32", -1, -1 }, { "usb3", "fat32", -1, -1 },
};
_Static_assert(VFS_STICK_MNT + BLK_REMOVABLE_MAX == VFS_MAX_MOUNTS, "a place for each stick");
static int mp_mnt(int e);

static int name_eq(const char *a, const char *b);

void vfs_mount_point(const char *name, unsigned blk) {
    struct blk_device *bd = blk_get(blk);
    for (int e = 0; e < MP_STICK; e++) {
        const char *a = g_mp[e].name, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a || *b)
            continue;
        int id = -1;
        for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
            const struct vfs_fs_ops *fs = mnt_fs(&g_mounts[i]);   /* DDR-1220 */
            if (bd && fs && g_mounts[i].used && g_mounts[i].bd == bd &&
                name_eq(fs->name, g_mp[e].fs))
                id = i;
        }
        __atomic_store_n(&g_mp[e].blk, (int)blk, __ATOMIC_RELEASE);
        __atomic_store_n(&g_mp[e].mnt, id, __ATOMIC_RELEASE);
    }
}

static void mp_bind(unsigned blk, int id) {
    for (int e = 0; e < MP_STICK; e++)
        if (__atomic_load_n(&g_mp[e].blk, __ATOMIC_ACQUIRE) == (int)blk &&
            name_eq(g_mounts[id].fs->name, g_mp[e].fs))
            __atomic_store_n(&g_mp[e].mnt, id, __ATOMIC_RELEASE);
}

static void mp_unbind(int id) {
    for (int e = 0; e < MP_N; e++) {
        int want = id;                    /* the CAS rewrites it on failure */
        (void)__atomic_compare_exchange_n(&g_mp[e].mnt, &want, -1, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
}

/* The entry whose name is the n bytes at c, or -1. Case-sensitive. */
static int mp_find(const char *c, int n) {
    for (int e = 0; e < MP_N; e++) {
        const char *a = g_mp[e].name;
        int k = 0;
        while (k < n && a[k] && a[k] == c[k]) k++;
        if (k == n && !a[k])
            return e;                     /* V9: return -1 here */
    }
    return -1;
}

/* A "." or ".." component anywhere in p. */
static int has_dot(const char *p) {
    while (*p) {
        while (*p == '/') p++;
        int k = 0;
        while (p[k] && p[k] != '/') k++;
        if ((k == 1 && p[0] == '.') || (k == 2 && p[0] == '.' && p[1] == '.'))
            return 1;
        p += k;
    }
    return 0;
}

/* DDR-1225 P3 §9.3: path p in view v (0: none, from root mount rm), normalised
 * into b (VFS_PATH_MAX bytes). *ent is the mount point it is on, or -1, and
 * *mnt the mount. No filesystem here has symbolic links, so the text is exact. */
static int view_walk(const struct mntns *v, int rm, const char *p, char *b,
                     int *ent, int *mnt) {
    size_t base = 0;
    int e = -1;
    if (v) {
        base = v->len;
        memcpy(b, v->root, base);
        e = v->mp;
        rm = v->mnt;
    }
    size_t n = base;
    for (;;) {
        while (*p == '/') p++;
        size_t k = 0;
        while (p[k] && p[k] != '/') k++;
        if (!k)
            break;
        if (k == 2 && p[0] == '.' && p[1] == '.') {
            while (n > base && b[--n] != '/') { }          /* Z3: n > 0 */
        } else if (k != 1 || p[0] != '.') {
            if (n + k + 2 > VFS_PATH_MAX)
                return -ENAMETOOLONG;
            b[n++] = '/';
            memcpy(b + n, p, k);
            n += k;
        }
        p += k;
    }
    if (n && !(v && v->moved) && rm == g_default_mnt &&    /* Z5: drop moved */
        current_thread->is_sovereign) {                    /* as DDR-1213 P4.5 */
        size_t c = 1;
        while (c < n && b[c] != '/') c++;
        e = mp_find(b + 1, (int)c - 1);
        if (e >= 0) {
            if (v && (e >= MP_STICK || (v->hide >> e & 1)))  /* Z1: 0 &&; UF9: hide only */
                return -ENOENT;
            n -= c;
            memmove(b, b + c, n);
        }
    }
    *ent = e;
    *mnt = e < 0 ? rm : mp_mnt(e);
    if (*mnt < 0)
        return -ENOENT;
    if (!n)
        b[n++] = '/';
    b[n] = 0;
    return 0;
}

/* 0 when p, a normalised path on mount mnt, names a directory. */
static int dir_at(int mnt, const char *p) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs)
        return -ENOENT;
    if (!*++p)
        return 0;                         /* the mount's root */
    if (!fs->lookup)
        return -ENOSYS;                   /* ext4 */
    if (!mnt_lock_same(m, fs))
        return -EIO;
    uint64_t dir = 0;
    int r = 0;
    while (*p && r == 0) {
        int k = 0, isd = 0;
        while (p[k] && p[k] != '/') k++;
        r = fs->lookup(m->ctx, dir, p, k, &dir, &isd);
        if (r == 0 && !isd)
            r = -ENOTDIR;
        p += k;
        if (*p) p++;
    }
    mnt_unlock(m);
    return r;
}

static void nc_drop(struct vfs_mount *m, int mi, const char *path);

/* The directory p, made for uid if it is missing. The kernel's own doing: no
 * right of the caller is asked for. */
static int own_dir(int mnt, const char *p, uint32_t mode, uint32_t uid) {
    struct vfs_mount *m = mnt_get(mnt);
    int r = dir_at(mnt, p);
    if (r != -ENOENT || !m)
        return r;
    if (!mnt_lock_live(m))
        return -EIO;
    r = -ENOSYS;
    if (m->fs->mkdir) {
        nc_drop(m, mnt, p);
        r = m->fs->mkdir(m->ctx, p, mode, uid, uid);
        tc_drop_mount(mnt);
    }
    mnt_unlock(m);
    return r;
}

int vfs_box_view(int mnt, const char *name, uint32_t uid, struct mntns **out) {
    static const char base[] = "/sandbox";
    size_t b = sizeof base - 1, n = strlen(name);
    struct mntns *v = (struct mntns *)kmalloc(sizeof *v);
    if (!v)
        return -ENOMEM;
    memcpy(v->root, base, b + 1);
    int r = own_dir(mnt, v->root, 0711, 0);
    if (r == 0) {
        v->root[b] = '/';
        memcpy(v->root + b + 1, name, n + 1);
        r = own_dir(mnt, v->root, 0700, uid);
    }
    if (r != 0) {
        kfree(v);
        return r;
    }
    v->refs = 1;
    v->mnt = mnt;
    v->mp = -1;
    v->hide = 0xff;
    v->moved = 1;
    v->len = (uint16_t)(b + 1 + n);
    *out = v;
    return 0;
}

/* DDR-1225 §14.4: the profile that judges a name the caller gives on mount mnt.
 * Kernel code that names another mount (the installer) is not judged. */
static unsigned path_prof(int mnt) {
    struct tcb *t = current_thread;
    return t && t->cred && mnt == t->root_mnt ? mac_prof(t->cred) : 0;
}

/* p is normalised, on mount mnt. 0 or -EACCES. */
static int mac_name(unsigned prof, int mnt, const char *p, int want) {
    if (!prof || mac_path_ok(prof, mnt, g_mounts[mnt].gen, p, want))
        return 0;
    mac_denied(prof, want & DAC_X ? MAC_RUN : MAC_FILE);
    return -EACCES;
}

/* DDR-1225 §15.2: path, as the caller names it, normalised into b. */
static int own_name(const char *path, char *b, int *mnt) {
    struct mntns *v = cred_mnt_get(current_thread->cred);
    int e, r = view_walk(v, current_thread->root_mnt, path, b, &e, mnt);
    mntns_put(v);
    return r;
}

int vfs_start_prof(const char *path) {
    char b[VFS_PATH_MAX];
    int m;
    if (!mac_loaded() || mac_prof(current_thread->cred))        /* K38: not the second */
        return 0;
    int r = own_name(path, b, &m);
    return r ? r : (int)mac_start(m, g_mounts[m].gen, b);
}

int vfs_run_ok(unsigned prof, const char *path) {
    char b[VFS_PATH_MAX];
    int m, r = own_name(path, b, &m);
    return r ? r : mac_name(prof, m, b, DAC_X);
}

int vfs_rule_path(const char *path, char *b, int *mnt, uint32_t *gen) {
    int e, r = view_walk(0, current_thread->root_mnt, path, b, &e, mnt);
    if (r == 0)
        *gen = g_mounts[*mnt].gen;
    return r;
}

/* DDR-1225 P3 §9.2: the caller's root becomes `path`, and the mount points in
 * `hide` go. Both are resolved in the view it has, so this only narrows. */
int vfs_set_view(const char *path, uint32_t hide) {
    struct tcb *t = current_thread;
    struct mntns *nv = (struct mntns *)kmalloc(sizeof *nv);
    if (!nv)
        return -ENOMEM;
    struct mntns *ov = cred_mnt_get(t->cred);
    int e, m, r = view_walk(ov, t->root_mnt, path, nv->root, &e, &m);
    if (r == 0)
        r = mac_name(path_prof(t->root_mnt), m, nv->root, DAC_R);           /* K31: drop */
    if (r == 0)
        r = dir_at(m, nv->root);                           /* Z7: 0 */
    if (r == 0) {
        size_t n = strlen(nv->root);
        if (n == 1)
            n = 0;                                         /* "/" */
        nv->refs = 1;
        nv->mnt = ov ? ov->mnt : t->root_mnt;
        nv->mp = (int8_t)e;                                /* Z11: -1 */
        nv->len = (uint16_t)n;
        nv->moved = (uint8_t)((ov && ov->moved) || e >= 0 || n > 0);
        nv->hide = (uint8_t)(hide | (ov ? ov->hide : 0));  /* Z2: hide */
        if (!cred_mnt_set(t->cred, ov, nv))
            r = -EAGAIN;                  /* another thread changed it first */
    }
    if (r != 0)
        kfree(nv);
    mntns_put(ov);
    return r;
}

/* DDR-1225 P3 §9.3: 1 when p names the caller's own "/" in a view. That is an
 * entry of a directory outside the view, so its name may not be changed. */
static int is_view_root(const char *p) {
    if (!current_thread || !current_thread->cred ||
        !__atomic_load_n(&current_thread->cred->mnt, __ATOMIC_RELAXED))
        return 0;
    int depth = 0;
    for (;;) {
        while (*p == '/') p++;
        int k = 0;
        while (p[k] && p[k] != '/') k++;
        if (!k)
            return depth == 0;
        if (k == 2 && p[0] == '.' && p[1] == '.')
            depth -= depth > 0;
        else if (k != 1 || p[0] != '.')
            depth++;
        p += k;
    }
}

/* Route a path resolved against the system root (DDR-1213 P4.1). On return
 * *mnt and *path name the mount and the path on it. *buf is a kmalloc'd copy
 * when the path had a dot component (the caller frees it), else 0. A path on
 * another root, or with no prefix, is passed through unchanged. `want` is the
 * right (DAC_*) a caller's access profile must give on the name. */
static int route_find(int *mnt, const char **path, char **buf, int want) {
    *buf = 0;
    /* DDR-1225 P3, P6a: a process with a view or in a profile. Kernel code that
     * names another mount (the installer) is not translated. */
    struct mntns *v = current_thread && current_thread->cred &&
                      *mnt == current_thread->root_mnt ? cred_mnt_get(current_thread->cred) : 0;
    unsigned prof = path_prof(*mnt);
    if (v || prof) {
        int e, vr = -ENOMEM;
        *buf = kmalloc(VFS_PATH_MAX);
        if (*buf)
            vr = view_walk(v, *mnt, *path, *buf, &e, mnt);
        *path = *buf;                     /* K3: judge what it was */
        mntns_put(v);
        return vr ? vr : mac_name(prof, *mnt, *path, want);
    }
    int root = g_default_mnt;
    if (root < 0 || *mnt != root)         /* V9c: drop the second test */
        return 0;
    if (!current_thread || !current_thread->is_sovereign)
        return 0;                         /* P4.5 until C3.1; V9g: delete */
    const char *w = *path;
    for (;;) {                            /* P4.5; V9e: for (int hop = 0; hop < 4; hop++) */
        if (!w || w[0] != '/')
            break;
        const char *c = w + 1;
        while (*c == '/') c++;            /* P4.5; V9f: delete */
        int n = 0;
        while (c[n] && c[n] != '/') n++;
        int e = mp_find(c, n);
        if (e < 0)
            break;
        int child = mp_mnt(e);
        if (child < 0)
            return -ENOENT;
        const char *rest = c + n;
        if (!has_dot(rest)) {
            *mnt = child;
            *path = rest[0] ? rest : "/";
            return 0;
        }
        if (!*buf) {
            size_t L = strlen(w);
            if (L >= VFS_PATH_MAX)
                return -ENAMETOOLONG;
            *buf = kmalloc(VFS_PATH_MAX);
            if (!*buf)
                return -ENOMEM;
            memcpy(*buf, w, L + 1);
            rest = *buf + (rest - w);
            w = *buf;
        }
        /* Normalise in place: every byte written was read first, and the
         * prefix ("/" plus at least three bytes) is ahead of the output. */
        char *b = *buf;
        const char *sp = rest;
        int len = 0, up = 0;
        while (*sp) {
            while (*sp == '/') sp++;
            if (!*sp)
                break;
            int k = 0;
            while (sp[k] && sp[k] != '/') k++;
            if (k == 1 && sp[0] == '.') { sp += k; continue; }
            if (k == 2 && sp[0] == '.' && sp[1] == '.') {
                if (len > 0) {
                    int i = len - 1;
                    while (i > 0 && b[i] != '/') i--;
                    len = i;
                    sp += k;
                    continue;
                }
                sp += k;                  /* V9b: continue here */
                up = 1;
                break;
            }
            b[len++] = '/';
            for (int i = 0; i < k; i++) b[len++] = sp[i];
            sp += k;
        }
        if (up) {                         /* leave the child: on the root */
            for (;;) {                    /* P4.4: / is its own parent */
                while (*sp == '/') sp++;
                if (sp[0] == '.' && (!sp[1] || sp[1] == '/')) { sp += 1; continue; }
                if (sp[0] == '.' && sp[1] == '.' && (!sp[2] || sp[2] == '/')) { sp += 2; continue; }  /* V9d: delete */
                break;
            }
            size_t r = strlen(sp);        /* sp is past the prefix: b+1 <= sp */
            memmove(b + 1, sp, r + 1);
            b[0] = '/';
            w = b;
            *mnt = root;
            continue;                     /* the rest may name a prefix */
        }
        if (!len) b[len++] = '/';
        b[len] = 0;
        *mnt = child;
        *path = b;
        return 0;
    }
    *path = w;
    return 0;
}

/* DDR-1235 U4, U5: and nothing on a USB stick is changed or started. */
static int vfs_route(int *mnt, const char **path, char **buf, int want) {
    int r = route_find(mnt, path, buf, want);
    if (r == 0 && (want & (DAC_W | DAC_X)) && mnt_ro(*mnt))
        r = want & DAC_W ? -EROFS : -EACCES;               /* UF4: 0; UF5: 0 */
    return r;
}

static void route_free(char *b) { if (b) kfree(b); }

int vfs_open_want(cap_t cap, int mnt, const char *path, int want, struct vfs_file *out) {
    char *b;
    int r = vfs_route(&mnt, &path, &b, want);
    if (r == 0) r = open_r(cap, mnt, path, out);
    route_free(b);
    return r;
}

int vfs_open(cap_t cap, int mnt, const char *path, struct vfs_file *out) {
    return vfs_open_want(cap, mnt, path, DAC_R, out);
}

int vfs_create(cap_t cap, int mnt, const char *path, struct vfs_file *out) {
    char *b;
    int r = vfs_route(&mnt, &path, &b, DAC_W);
    if (r == 0) r = create_r(cap, mnt, path, out);
    route_free(b);
    return r;
}

int vfs_open_desc(cap_t cap, int mnt, const char *path, int create,
                  int want, uint32_t mode, struct vfs_ofd **out) {
    char *b;
    unsigned prof = path_prof(mnt);
    int r = vfs_route(&mnt, &path, &b, create ? want | DAC_W : want);
    if (r == 0) r = open_desc_r(cap, mnt, path, create, want, mode, out);
    if (r == 0 && prof && mac_path_ok(prof, mnt, g_mounts[mnt].gen, path, DAC_X))
        (*out)->xprof = (uint8_t)prof;    /* DDR-1225 §14.5 */
    route_free(b);
    /* DDR-1222 A1 item 10: no pathattr, so the opened file's own attributes. */
    if (r == 0 && !create && want) {
        struct vfs_mount *m = mnt_get(mnt);
        const struct vfs_fs_ops *fs = mnt_fs(m);
        struct cred cs;
        cred_snap(current_thread->cred, &cs);
        if (cs.euid != 0 && fs && !fs->pathattr) {
            uint32_t md, u, g;
            r = vfs_getattr((*out)->file, &md, &u, &g);     /* A5: -EIO refuses */
            if (r == 0 && !cred_dac_ok(&cs, md, u, g, want))
                r = -EACCES;
            if (r != 0) {
                vfs_ofd_put(*out);
                *out = 0;
            }
        }
    }
    return r;
}

/* DDR-1218 A10: routed as vfs_unlink. */
int vfs_mkdir(cap_t cap, int mnt, const char *path, uint32_t mode) {
    char *b;
    int r = vfs_route(&mnt, &path, &b, DAC_W);
    if (r == 0) r = mkdir_r(cap, mnt, path, mode);
    route_free(b);
    return r;
}

/* DDR-1218 §17.9 item 1: the last component of the caller's path, read
 * before vfs_route normalises "." and ".." away. Trailing '/' is skipped.
 * Returns -EINVAL for ".", -ENOTEMPTY for "..", 0 otherwise. */
static int unlink_last_dot(const char *path) {
    if (!path)
        return 0;
    size_t e = 0;
    while (path[e])
        e++;
    while (e > 0 && path[e - 1] == '/')
        e--;
    size_t s = e;
    while (s > 0 && path[s - 1] != '/')
        s--;
    if (e - s == 1 && path[s] == '.')
        return -EINVAL;
    if (e - s == 2 && path[s] == '.' && path[s + 1] == '.')
        return -ENOTEMPTY;
    return 0;
}

int vfs_unlink(cap_t cap, int mnt, const char *path) {
    char *b;
    int r = unlink_last_dot(path);                 /* W44b: drop this check */
    if (r != 0)
        return r;
    if (is_view_root(path))                        /* DDR-1225 P3; Z8: 0 && */
        return -EBUSY;
    r = vfs_route(&mnt, &path, &b, DAC_W);
    if (r == 0) r = unlink_r(cap, mnt, path);
    route_free(b);
    return r;
}

/* DDR-1213 P5.1: a second name (link), or another one: both on one mount, or
 * -EXDEV. DDR-1225 §14.4: and in a profile the new one gives no new right. */
static int two_names(cap_t cap, int mnt, const char *old_path, const char *new_path,
                     int (*op)(cap_t, int, const char *, const char *)) {
    char *b1, *b2 = 0;
    int m1 = mnt, m2 = mnt;
    unsigned prof = path_prof(mnt);
    int r = vfs_route(&m1, &old_path, &b1, DAC_W);
    if (r == 0) r = vfs_route(&m2, &new_path, &b2, DAC_W);
    if (r == 0 && m1 != m2)
        r = -EXDEV;                       /* V10: not this check */
    if (r == 0 && prof && !mac_move_ok(prof, m1, g_mounts[m1].gen, old_path, new_path)) {
        mac_denied(prof, MAC_FILE);
        r = -EACCES;
    }
    if (r == 0) r = op(cap, m1, old_path, new_path);
    route_free(b1);
    route_free(b2);
    return r;
}

int vfs_rename(cap_t cap, int mnt, const char *old_path, const char *new_path) {
    if (is_view_root(old_path) || is_view_root(new_path))  /* DDR-1225 P3; Z9: 0 && */
        return -EBUSY;
    return two_names(cap, mnt, old_path, new_path, rename_r);
}

int vfs_link(cap_t cap, int mnt, const char *old_path, const char *new_path) {
    return two_names(cap, mnt, old_path, new_path, link_r);
}

int vfs_readdir(cap_t cap, int mnt, const char *path, int index,
                char name[static VFS_NAME_MAX + 1], uint32_t *size) {
    char *b;
    int r = vfs_route(&mnt, &path, &b, DAC_R);
    if (r == 0) r = readdir_r(cap, mnt, path, index, name, size);
    route_free(b);
    return r;
}

void vfs_register(const struct vfs_fs_ops *ops) {
    if (g_nfs < VFS_MAX_FS)
        g_fs[g_nfs++] = ops;
}

/* DDR-1223: two contexts on one disk each keep their own tree root and free
 * list, so one can overwrite the other's data. vfs_mount does not look for an
 * existing mount itself: install.c and the partition self-test unmount what
 * they mounted, and must never be handed the running root. */
static int mounts_on(const struct blk_device *bd, int *first) {
    int n = 0;
    for (int i = 0; bd && i < VFS_MAX_MOUNTS; i++)
        if (mnt_fs(&g_mounts[i]) && g_mounts[i].used && g_mounts[i].bd == bd && n++ == 0)
            *first = i;
    return n;
}

int vfs_mounts_on(unsigned blk_index) {
    int first;
    return mounts_on(blk_get(blk_index), &first);
}

int vfs_mount_shared(unsigned blk_index) {
    int id;
    return mounts_on(blk_get(blk_index), &id) ? id : vfs_mount(blk_index);
}

/* A free place for a mount that is not a stick's (DDR-1235 U6), or -1. */
static int mnt_place(void) {
    for (int i = 0; i < VFS_STICK_MNT; i++)
        if (!g_mounts[i].used)
            return i;
    return -1;                          /* mount table full */
}

/* Fill a free place and let the others see it. */
static void mnt_publish(int id, struct blk_device *bd, void *ctx, const struct vfs_fs_ops *fs) {
    mnt_lock(&g_mounts[id]);            /* DDR-1220 A3: unmount sees all or none */
    g_mounts[id].bd   = bd;
    g_mounts[id].ctx  = ctx;
    g_mounts[id].inodes = 0;            /* DDR-1213 P2b */
    g_mounts[id].okey = 0;
    nc_clear(id);                       /* DDR-1213 P3.1 */
    g_nc_watch[id] = 0;
    g_mounts[id].gen++;
    tc_drop_mount(id);                  /* DDR-1189 A6.3: a reused slot */
    g_mounts[id].used = 1;
    /* DDR-1220 A2 item 1: the table last, so a reader that acquires it sees
     * ctx; before mp_bind, which reads it. */
    __atomic_store_n(&g_mounts[id].fs, fs, __ATOMIC_RELEASE);
    mnt_unlock(&g_mounts[id]);
}

int vfs_mount(unsigned blk_index) {
    struct blk_device *bd = blk_get(blk_index);
    int id = mnt_place();
    if (!bd || id < 0)
        return -1;
    for (unsigned i = 0; i < g_nfs; i++) {
        void *ctx = 0;
        if (g_fs[i]->mount(bd, &ctx) == 0) {
            mnt_publish(id, bd, ctx, g_fs[i]);
            mp_bind(blk_index, id);     /* DDR-1213 P4.1 */
            return id;
        }
    }
    return -1;                          /* no driver claimed the disk */
}

/* The kernel's string.h has no strcmp — comparing two NUL-terminated names is
 * the only string operation these paths need, so it is local rather than an
 * addition to a shared header for one caller. */
static int name_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static const struct vfs_fs_ops *fs_named(const char *name) {
    for (unsigned i = 0; i < g_nfs; i++)
        if (g_fs[i]->name && name_eq(g_fs[i]->name, name))
            return g_fs[i];
    return 0;
}

/* DDR-890 (item 40): mount a filesystem that has NO block device.
 *
 * vfs_mount() probes drivers against a disk; a virtual filesystem has nothing to
 * probe, so it is named explicitly. Selecting BY NAME rather than "the driver
 * that accepts NULL" matters: two virtual filesystems would both accept NULL and
 * the caller would silently get whichever registered first.
 */
int vfs_mount_virtual(const char *fsname) {
    int id = mnt_place();
    const struct vfs_fs_ops *fs = fs_named(fsname);
    void *ctx = 0;
    if (id < 0 || !fs || fs->mount(0, &ctx) != 0)
        return -1;                      /* a driver that refuses: do NOT fall back */
    mnt_publish(id, 0, ctx, fs);
    return id;
}

/* ---- DDR-1235 P6: the volumes on USB sticks ------------------------------- */

/* U3: find the volume of stick k and mount it in its place. The mount, or -1. The
 * caller has checked that there is a stick, and nobody else does the same. */
static int stick_find(unsigned k) {
    static uint8_t said[BLK_REMOVABLE_MAX];
    _Static_assert(USB_VOLS * sizeof(struct usb_vol) <= PAGE_SIZE, "one page for the list");
    const struct vfs_fs_ops *fs = fs_named("fat32");
    uint64_t two = pmm_alloc_pages(1);
    if (!two || !fs) {
        if (two) pmm_free_pages(two, 1);
        return -1;
    }
    uint8_t *buf = (uint8_t *)(uintptr_t)two;
    struct usb_vol *v = (struct usb_vol *)(uintptr_t)(two + PAGE_SIZE);
    uint32_t i = 0, n = usb_vols(blk_get(BLK_REMOVABLE + k), buf, v);
    struct blk_device *bd = 0;
    void *ctx = 0;
    while (i < n && (!(bd = blk_part_ro(k, v[i].lba, v[i].sectors)) || fs->mount(bd, &ctx) != 0))
        i++;
    int id = i < n ? VFS_STICK_MNT + (int)k : -1;
    if (id >= 0)
        mnt_publish(id, bd, ctx, fs);
    if (id >= 0 || !said[k]) {                     /* U10 */
        kline l; kline_init(&l);
        kline_s(&l, "[usb] /usb"); kline_d(&l, k);
        if (id >= 0) {
            kline_s(&l, ": FAT32 start="); kline_d(&l, v[i].lba);
            kline_s(&l, " sectors="); kline_d(&l, v[i].sectors);
            kline_s(&l, " from="); kline_s(&l, v[i].from);
        } else {
            kline_s(&l, ": no FAT32 volume");
        }
        kline_s(&l, "\r\n"); kline_emit(&l);
        said[k] = 1;
    }
    pmm_free_pages(two, 1);
    return id;
}

/* The mount that entry e leads to, or -1. U2: a stick is looked at when a path first
 * leads to it, by one thread. */
static int mp_mnt(int e) {
    static struct kmutex one[BLK_REMOVABLE_MAX];
    int id = __atomic_load_n(&g_mp[e].mnt, __ATOMIC_ACQUIRE);
    if (id >= 0 || e < MP_STICK || !blk_get(BLK_REMOVABLE + (unsigned)(e - MP_STICK)))
        return id;
    kmutex_lock(&one[e - MP_STICK]);                       /* UF8: drop */
    id = __atomic_load_n(&g_mp[e].mnt, __ATOMIC_ACQUIRE);
    if (id < 0) {
        id = stick_find((unsigned)(e - MP_STICK));
        __atomic_store_n(&g_mp[e].mnt, id, __ATOMIC_RELEASE);
    }
    kmutex_unlock(&one[e - MP_STICK]);                     /* UF8: drop */
    return id;
}

static struct vfs_mount *mnt_get(int id) {
    if (id < 0 || id >= VFS_MAX_MOUNTS || !g_mounts[id].used)
        return 0;
    return &g_mounts[id];
}

/* A device is never freed, so its flag may be read without the lock. */
static int mnt_ro(int id) {
    const struct vfs_mount *m = mnt_get(id);
    const struct blk_device *bd = m ? __atomic_load_n(&m->bd, __ATOMIC_ACQUIRE) : 0;
    return bd && bd->ro;
}

int vfs_on_stick(const struct vfs_file *f) { return mnt_ro(f->mnt); }

const char *vfs_fs_name(int mnt) {
    const struct vfs_fs_ops *fs = mnt_fs(mnt_get(mnt));   /* DDR-1220 */
    return fs ? fs->name : 0;
}

static int cap_ok(cap_t cap, uint32_t right) {
    return cap_authorize(current_thread->caps, cap, RES_FILE, FS_RES_ID, right);
}

/* ---- DDR-1213 P3.1: the name cache ---------------------------------------
 *
 * Per mount, NC_SLOTS direct-mapped entries of (parent ident, name) to (child
 * ident, is-directory), or a negative entry for a name that does not exist.
 * The root directory is parent 0. Read and written only with the mount lock
 * held. A mount is cached only when its driver has lookup and open_ident. */
static struct nc_ent *nc_slot(int mi, uint64_t dir, const char *name, int len) {
    uint32_t h = (uint32_t)dir * 2654435761u ^ (uint32_t)(dir >> 32);
    for (int i = 0; i < len; i++)
        h = (h ^ (uint8_t)name[i]) * 16777619u;
    return &g_nc[mi][h % NC_SLOTS];
}

static int nc_match(const struct nc_ent *e, uint64_t dir, const char *name, int len) {
    if (!e->used || e->dir != dir || e->len != len)
        return 0;
    for (int i = 0; i < len; i++)
        if (e->name[i] != name[i])
            return 0;
    return 1;
}

/* A component the cache takes: not empty, not "." or "..", at most NC_NAME. */
static int nc_comp_ok(const char *p, int len) {
    if (len <= 0 || len > NC_NAME)
        return 0;
    return !(p[0] == '.' && (len == 1 || (len == 2 && p[1] == '.')));
}

/* One component through the table. 0 with *child and *is_dir; -ENOENT for a
 * name that does not exist (cached); 1 for a lookup that failed otherwise
 * (not cached). */
static int nc_step(struct vfs_mount *m, int mi, uint64_t dir, const char *name,
                   int len, int final, uint64_t *child, int *is_dir) {
    struct nc_ent *e = nc_slot(mi, dir, name, len);
    if (nc_match(e, dir, name, len)) {
        if (e->neg)
            return -ENOENT;
        *child = e->child;
        *is_dir = e->is_dir;
        if (final && g_nc_watch[mi] && e->child == g_nc_watch[mi])
            g_nc_hits[mi]++;
        return 0;
    }
    *child = 0;
    *is_dir = 0;
    int r = m->fs->lookup(m->ctx, dir, name, len, child, is_dir);
    if (r == 0 && g_nc_watch[mi] && *child == g_nc_watch[mi])
        g_nc_looks[mi]++;
    if (r != 0 && r != -ENOENT)
        return 1;
    e->used = 1;                          /* V8 fills nothing */
    e->neg = r != 0;
    e->dir = dir;
    e->child = r ? 0 : *child;
    e->is_dir = (uint8_t)(r ? 0 : *is_dir != 0);
    e->len = (uint8_t)len;
    memcpy(e->name, name, (size_t)len);
    return r;
}

/* Walk `path` through the table. parent_only: stop before the final
 * component, giving its directory (*out) and the component (*last, *last_len).
 * Otherwise the final component must be a file: 0 with its ident in *out.
 * 1: the path is not cacheable or a lookup failed (use the driver's walk);
 * any other value: the path names no file. */
static int nc_walk(struct vfs_mount *m, int mi, const char *path, int parent_only,
                   uint64_t *out, const char **last, int *last_len) {
    uint64_t cur = 0;
    const char *p = path;
    while (*p == '/')
        p++;
    if (!*p)
        return 1;
    for (;;) {
        int len = 0;
        while (p[len] && p[len] != '/')
            len++;
        if (!nc_comp_ok(p, len))
            return 1;
        const char *next = p + len;
        while (*next == '/')
            next++;
        int final = *next == 0;
        if (final && parent_only) {
            *out = cur;
            *last = p;
            *last_len = len;
            return 0;
        }
        uint64_t child;
        int is_dir;
        int r = nc_step(m, mi, cur, p, len, final, &child, &is_dir);
        if (r)
            return r;
        if (final) {
            if (is_dir)
                return -EISDIR;
            *out = child;
            return 0;
        }
        if (!is_dir)
            return -ENOTDIR;
        cur = child;
        p = next;
    }
}

/* Before a driver op that adds, removes or replaces the name `path`, mount
 * lock held: drop its entry (nc_exact), or the mount's whole table. */
static void nc_drop(struct vfs_mount *m, int mi, const char *path) {
    if (!nc_on(m))
        return;
    uint64_t dir;
    const char *last;
    int len;
    if (!m->fs->nc_exact || nc_walk(m, mi, path, 1, &dir, &last, &len) != 0) {
        nc_clear(mi);
        return;
    }
    struct nc_ent *e = nc_slot(mi, dir, last, len);
    if (nc_match(e, dir, last, len))
        e->used = 0;
}

/* fs->open through the table, mount lock held. A stale entry (open_ident
 * answers -ENOENT) clears the table and falls back to the driver's walk. */
static int nc_open(struct vfs_mount *m, int mi, const char *path, struct vfs_file *out) {
    if (nc_on(m)) {
        uint64_t id;
        int r = nc_walk(m, mi, path, 0, &id, 0, 0);
        if (r == 0) {
            r = m->fs->open_ident(m->ctx, id, out);
            if (r == 0)
                return 0;
            if (r != -ENOENT)
                return -1;
            nc_clear(mi);
            memset(out, 0, sizeof *out);
        } else if (r != 1) {
            return -1;
        }
    }
    return m->fs->open(m->ctx, path, out);
}

/* DDR-1222 P1b: discretionary checks, after the capability check, under
 * the mount lock, with the attributes the filesystem's pathattr reports. */
struct dac_w {
    const struct cred *c;
    int dirwant, filewant;
    uint32_t pmode, puid, fuid;
    int fseen;
};

static int dac_cb(void *arg, uint32_t mode, uint32_t uid, uint32_t gid, int last) {
    struct dac_w *w = (struct dac_w *)arg;
    if (last == 2) {
        w->fseen = 1;
        w->fuid = uid;
        if (w->filewant && !cred_dac_ok(w->c, mode, uid, gid, w->filewant))
            return -EACCES;
        return 0;
    }
    if (last == 1) {
        w->pmode = mode;
        w->puid = uid;
    }
    /* A7: if (last == 0) return 0; */
    if (!cred_dac_ok(w->c, mode, uid, gid, DAC_X | (last == 1 ? w->dirwant : 0)))
        return -EACCES;
    return 0;
}

/* 0 allowed (always for euid 0); -EACCES, -ENOENT, -ENOTDIR or -EIO from the
 * walk; 1 when the filesystem has no pathattr (A1 items 10, 14). */
static int dac_walk(struct vfs_mount *m, const struct cred *c, const char *path,
                    int dirwant, int filewant, struct dac_w *w) {
    memset(w, 0, sizeof *w);
    w->c = c;
    w->dirwant = dirwant;
    w->filewant = filewant;
    if (c->euid == 0)
        return 0;
    if (!m->fs->pathattr)
        return 1;
    return m->fs->pathattr(m->ctx, path, dac_cb, w);
}

/* §3.2: in a sticky directory only the file's or the directory's owner may
 * remove or replace a name (A1 item 6: -EPERM). */
static int dac_sticky(const struct dac_w *w) {
    if (w->c->euid == 0 || !w->fseen)
        return 0;
    if ((w->pmode & 01000) && w->c->euid != w->puid && w->c->euid != w->fuid)  /* A5 */
        return -EPERM;
    return 0;
}

/* A walk for a name change: 1 (no pathattr) refuses a non-root caller. */
static int dac_change(struct vfs_mount *m, const struct cred *c, const char *path,
                      int sticky) {
    struct dac_w w;
    int r = dac_walk(m, c, path, DAC_W, 0, &w);
    if (r == 1)
        return -EACCES;
    if (r == 0 && sticky)
        r = dac_sticky(&w);
    return r;
}

/* DDR-1258 §3.2: an agent and its family change only files that agents made.
 * The mount lock is held. 0, or -EACCES and a record with the call. A name that
 * is not there is free. */
static int agent_file(struct vfs_mount *m, const struct vfs_file *f, long call) {
    if (!sched_agent_limits(current_thread) ||                    /* GF5: is_agent */
        (m->fs->agent_made && m->fs->agent_made(m->ctx, f, 0) == 1))
        return 0;
    aether_audit(current_thread->pid, 0, (uint64_t)call, AR_CAP_DENIED);
    return -EACCES;
}

static int agent_name(struct vfs_mount *m, const char *path, long call) {
    if (!sched_agent_limits(current_thread) || !m->fs->open)
        return 0;
    struct vfs_file f;
    memset(&f, 0, sizeof f);
    int r = m->fs->open(m->ctx, path, &f);
    if (r == 0)
        return agent_file(m, &f, call);
    return r == -EISDIR || r == -EIO || r == -ENOMEM ? -EACCES : 0;
}

/* The mark for a file an agent has just made or renamed. If it cannot be
 * written, the file is not the agents': the safe side. */
static void agent_mark(struct vfs_mount *m, const struct vfs_file *f) {
    if (sched_agent_limits(current_thread) && m->fs->agent_made)  /* GF6: 0 && */
        (void)m->fs->agent_made(m->ctx, f, 1);
}

/* DDR-1222 A6: listing a directory needs read on it and search above it. The
 * walk of "<dir>/." reports the directory as the last one, the root too. No
 * pathattr: not checked (A1 item 10). */
static int dac_list_cb(void *arg, uint32_t mode, uint32_t uid, uint32_t gid, int last) {
    int want = last ? DAC_R : DAC_X;               /* A18: DAC_X */
    return cred_dac_ok((const struct cred *)arg, mode, uid, gid, want) ? 0 : -EACCES;
}

static int dac_list(struct vfs_mount *m, const char *path) {
    struct cred cs;
    cred_snap(current_thread->cred, &cs);
    if (cs.euid == 0 || !m->fs->pathattr)          /* A17: 1 || */
        return 0;
    size_t n = strlen(path);
    char p[VFS_PATH_MAX + 2];
    if (n >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    memcpy(p, path, n);
    memcpy(p + n, "/.", 3);
    return m->fs->pathattr(m->ctx, p, dac_list_cb, &cs);
}

/* DDR-1221 §2.6: tbl is the cap table the cap is checked in. */
static int open_rt(struct cap_table *tbl, cap_t cap, int mnt, const char *path,
                   struct vfs_file *out) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->open || !tbl ||
        !cap_authorize(tbl, cap, RES_FILE, FS_RES_ID, CAP_FS_READ))
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    memset(out, 0, sizeof *out);          /* DDR-1213 P2b: keyed 0 */
    int r = nc_open(m, (int)(m - g_mounts), path, out);   /* DDR-1213 P3.1 */
    if (r == 0 && pc_ab_on(m)) {          /* DDR-1190 A3.17: the logical size */
        struct pc_ab *ab = pc_ab_get((int)(m - g_mounts), fkey(m, out));
        if (ab && ab->base + ab->len > out->size)
            out->size = ab->base + ab->len;
    }
    mnt_unlock(m);
    if (r == 0) out->mnt = mnt;
    return r;
}

static int open_r(cap_t cap, int mnt, const char *path, struct vfs_file *out) {
    return open_rt(current_thread->caps, cap, mnt, path, out);
}

int vfs_open_as(struct cap_table *tbl, cap_t cap, int mnt, const char *path,
                struct vfs_file *out) {
    return open_rt(tbl, cap, mnt, path, out);    /* no vfs_route: it reads the caller */
}

static int create_r(cap_t cap, int mnt, const char *path, struct vfs_file *out) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    /* DDR-888: split the precondition failure from the driver's own return.
     * Both used to be a bare -1, so `[sfs] churn FAIL op=create iter=0 rc=-1`
     * could not distinguish "this mount/capability was never usable" from "the
     * filesystem refused the create" — two unrelated defects. -1 also matches
     * none of DDR-884's candidates (-EEXIST=-17, -ENOSPC=-28, ADR-032 budget),
     * which is itself evidence that this is the precondition branch.
     * All 20 in-tree callers test ==0/!=0; none compares against -1. */
    if (!cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;                 /* capability problem */
    if (!m || !fs || !fs->create)
        return -EINVAL;                /* mount problem: bad id, or no create op */
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    memset(out, 0, sizeof *out);          /* DDR-1213 P2b: keyed 0 */
    nc_drop(m, (int)(m - g_mounts), path);   /* DDR-1213 P3.1 (V6: not here) */
    int r = m->fs->create(m->ctx, path, out);
    mnt_unlock(m);
    if (r == 0) out->mnt = mnt;
    return r;
}

/* The device and the page cache, without the append buffer. Mount lock held. */
static int vfs_read_dev(struct vfs_mount *m, const struct vfs_file *f, uint64_t off,
                        void *buf, uint32_t len) {
    int r;
    if (pc_on(m)) {
        /* DDR-1190 A3.2: whole pages from the cache; a hit calls no fs op. */
        int mi = (int)(m - g_mounts);
        uint64_t ident = fkey(m, f);
        /* A3.14: the cache serves only whole cached pages and only bytes
         * inside the reader's f->size; anything else goes to the filesystem,
         * whose own size rule then applies, as before the cache. */
        uint64_t end = off + len;
        uint64_t cend = off >= f->size ? off : (end < f->size ? end : f->size);
        uint64_t pos = off;
        uint8_t *b = (uint8_t *)buf;
        while (pos < cend) {
            uint32_t at = (uint32_t)(pos % PC_PG);
            uint32_t n = PC_PG - at < cend - pos ? PC_PG - at : (uint32_t)(cend - pos);
            if (pc_rw(m, mi, f, ident, (uint32_t)(pos / PC_PG), at, b, n) < 0)
                break;
            pos += n; b += n;
        }
        if (pos < end) {
            /* A3.16: a filesystem that reads to its current size (pdrive, SFS)
             * must not return the device's bytes over a dirty page: a reader
             * with a stale, smaller size gets here for such a page. Write the
             * file back first; an error is returned, not stale bytes. */
            if (pc_dirty_in(mi, ident, pos, end)) {
                int w = pc_writeback(m, mi, ident, 1);
                if (w < 0)
                    return pos == off ? w : (int)(pos - off);
            }
            g_pc_reads[mi]++;
            int k = m->fs->read(m->ctx, f, pos, b, (uint32_t)(end - pos));
            if (k < 0 && pos == off) return k;
            pos += k > 0 ? (uint64_t)k : 0;
        }
        r = (int)(pos - off);
    } else {
        r = m->fs->read(m->ctx, f, off, buf, len);
    }
    return r;
}

int vfs_read(cap_t cap, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len) {
    struct vfs_mount *m = mnt_get(f->mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->read || !cap_ok(cap, CAP_FS_READ))
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    /* DDR-1190 A3.17: bytes in the append buffer come from it. FAT32 clamps
     * to the reader's size, as its own read does; SFS and pdrive read to the
     * current size, which the buffer extends. */
    struct pc_ab *ab = 0;
    uint64_t b0 = 0, b1 = 0, end = off + len, ident = 0;
    if (len && pc_ab_on(m)) {
        ident = fkey(m, f);
        ab = pc_ab_get((int)(m - g_mounts), ident);
        if (ab) {
            b0 = ab->base;
            b1 = ab->base + ab->len;
            if (m->fs->size_by_handle && b1 > f->size)
                b1 = f->size;
        }
    }
    int r;
    /* A3.20: off < b1 too, or a read past the buffer counts e0 - off < 0. */
    if (ab && end > b0 && off < b1 && b1 > b0) {   /* M20 */
        r = 0;
        if (off < b0) {
            r = vfs_read_dev(m, f, off, buf, (uint32_t)(b0 - off));
            if (r < 0 || (uint64_t)r < b0 - off)
                goto out;                     /* short below the buffer     */
            /* A3.19: that read may have written the file back (A3.16),
             * which empties the buffer: the rest then comes from the device. */
            ab = pc_ab_get((int)(m - g_mounts), ident);
            if (!ab || ab->base != b0) {
                int k = vfs_read_dev(m, f, b0, (uint8_t *)buf + (b0 - off),
                                     (uint32_t)(end - b0));
                if (k > 0) r += k;
                goto out;
            }
        }
        uint64_t s0 = off > b0 ? off : b0;
        uint64_t e0 = end < b1 ? end : b1;
        if (s0 < e0 && pc_ab_copy(ab, (uint32_t)(s0 - ab->base),
                                  (uint8_t *)buf + (s0 - off), (uint32_t)(e0 - s0), 0) != 0)
            goto out;
        r = (int)(e0 - off);
        if (end > e0) {                       /* A3.19: past the buffer     */
            int k = vfs_read_dev(m, f, e0, (uint8_t *)buf + (e0 - off),
                                 (uint32_t)(end - e0));
            if (k > 0) r += k;
        }
    } else {
        r = vfs_read_dev(m, f, off, buf, len);
    }
out:
    mnt_unlock(m);
    return r;
}

/* DDR-866 (item 20): set a file's length.
 *
 * Gated on CAP_FS_WRITE, not a metadata capability: truncate destroys file
 * content exactly as a write does, and a caller able to shrink a file to
 * zero without CAP_FS_WRITE would hold a delete primitive that bypasses the
 * write gate entirely.
 *
 * Deliberately NOT charged to the ADR-032 token bucket that vfs_write uses.
 * That bucket bounds write THROUGHPUT — caller bytes pushed through the FS —
 * and a truncate moves none. Charging it would let one length change exhaust
 * a process's budget, and leaving it uncharged is safe because truncate
 * cannot write attacker-chosen data. */
int vfs_truncate(cap_t cap, struct vfs_file *f, uint64_t len) {
    struct vfs_mount *m = mnt_get(f->mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->truncate || !cap_ok(cap, CAP_FS_WRITE))
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    if (m->fs->ident && g_pc) {           /* DDR-1190 A3.11: write back, then drop */
        int mi = (int)(m - g_mounts);
        uint64_t ident = fkey(m, f);
        int w = pc_writeback(m, mi, ident, 1);
        if (w) { mnt_unlock(m); return w; }
        pc_drop(mi, 1, ident);
    }
    int r = rg_disk_take(len);             /* DDR-1254 5.4: it writes all of it */
    if (r == 0) {
        r = m->fs->truncate(m->ctx, f, len);
        if (r != 0)
            rg_disk_back(len);
    }
    if (m->fs->ident)                      /* DDR-1189 A6.3: after the change */
        tc_drop_file((int)(m - g_mounts), fkey(m, f));
    mnt_unlock(m);
    return r;
}

/* ADR-032: lazily refill the calling thread's write bucket from elapsed ticks,
 * capped at the burst max. Refill only tops up a below-cap balance and never
 * reduces a higher one, so a kernel self-test's `fs_write_budget = ~0ull`
 * bypass is preserved. Shared by vfs_write and vfs_write_prepay (DDR-1178 A4). */
static void budget_refill(void) {
    uint64_t now = g_ticks;
    if (current_thread->fs_write_budget < FS_WRITE_BURST_MAX &&
        now > current_thread->fs_budget_tick) {
        uint64_t add = (now - current_thread->fs_budget_tick) * FS_WRITE_REFILL_PER_TICK;
        uint64_t bal = current_thread->fs_write_budget + add;
        current_thread->fs_write_budget =
            (bal > FS_WRITE_BURST_MAX) ? FS_WRITE_BURST_MAX : bal;
    }
    current_thread->fs_budget_tick = now;
}

static int vfs_write_part(struct vfs_mount *m, int mi, struct vfs_file *f,
                          uint64_t off, const void *buf, uint32_t len);

int vfs_write(cap_t cap, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len) {
    struct vfs_mount *m = mnt_get(f->mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->write || !cap_ok(cap, CAP_FS_WRITE))
        return -1;
    /* ADR-032: token-bucket write rate limit. Lazily refill the thread's bucket
     * from elapsed ticks (capped at the burst max), then require enough tokens.
     * Refill only tops up a below-cap balance and never reduces a higher one, so
     * a kernel self-test's `fs_write_budget = ~0ull` bypass is preserved. This
     * bounds the write RATE (anti-flood) without a lifetime cap. */
    budget_refill();
    if (current_thread->fs_write_budget < len)
        /* DDR-1089: -EAGAIN, not a bare -1. This is a token-bucket RATE LIMIT
         * (ADR-032 / sec.INV.19) that refills from elapsed ticks, so "try again"
         * is what it means -- and it is precisely the condition
         * PRE_LAUNCH_CHECKLIST sec.4.9 had to EXCLUDE BY ARGUMENT ("the budget is
         * excluded, because the unlink+create succeeded at the same point")
         * because the number could not say. A caller can now read it. */
        return -EAGAIN;
    int r = len ? rg_disk_take(len) : 0;      /* DDR-1254 5.4 */
    if (r != 0)
        return r;
    if (!mnt_lock_same(m, fs)) {              /* DDR-954, DDR-1220 */
        if (len) rg_disk_back(len);
        return -EIO;
    }
    int mi = (int)(m - g_mounts);
    /* DDR-1190 A3.22: a write from below the last page's start P into
     * that page (inside the size or past it) is done as [off, P), which the
     * page cache defers, then [P, end), which the append buffer takes. */
    uint64_t ps = f->size & ~(uint64_t)(PC_PG - 1);
    if (len && m->fs->shared_write && pc_ab_on(m) && pc_on(m) &&
        off < ps && off + len > ps) {                        /* M21 */
        uint32_t hl = (uint32_t)(ps - off);
        r = vfs_write_part(m, mi, f, off, buf, hl);
        if (r == (int)hl) {
            int t = vfs_write_part(m, mi, f, ps, (const uint8_t *)buf + hl, len - hl);
            if (t > 0) r += t;
        }
    } else {
        r = vfs_write_part(m, mi, f, off, buf, len);
    }
    if (len && m->fs->ident)               /* DDR-1189 A6.3 (D9d) */
        tc_drop_file(mi, fkey(m, f));
    mnt_unlock(m);
    if (len && r <= 0)
        rg_disk_back(len);
    if (r > 0) {
        current_thread->fs_write_budget -= (uint64_t)r;
        rg_io_charge((uint64_t)r);         /* DDR-1225 §12.3; J9: at the disk */
    }
    return r;
}

/* One write, deferred where a path takes it, else through. Mount lock held. */
static int vfs_write_part(struct vfs_mount *m, int mi, struct vfs_file *f,
                          uint64_t off, const void *buf, uint32_t len) {
    int r = -1;
    int done = 0;
    uint64_t ident = 0;
    int cached = 0;
    /* DDR-1190 A3.17: an append waits in the file's append buffer. */
    if (len && pc_ab_on(m)) {
        ident = fkey(m, f);
        done = pc_ab_write(m, mi, f, ident, off, buf, len, &r);
    }
    if (!done && pc_on(m)) {
        ident = fkey(m, f);
        cached = 1;
        /* DDR-1190 A3.3, A3.11: an overwrite inside the size, on an in-place
         * filesystem, is deferred; it changes neither the size nor the chain. */
        if (m->fs->shared_write && len && off + len <= f->size &&
            len <= PC_DEFER_PAGES * PC_PG && pc_fh_note(mi, ident, f) == 0) {
            /* A3.15: hold every page first; change no cached byte unless all
             * are held, so a write that then goes through and fails leaves
             * the cache as it was. */
            int held = 1;
            for (uint32_t pg = (uint32_t)(off / PC_PG);
                 held && pg <= (uint32_t)((off + len - 1) / PC_PG); pg++) {
                int fresh = 0;
                held = pc_get(m, mi, f, ident, pg, &fresh) >= 0;
            }
            if (held && pc_defer(mi, ident, off, buf, len) == 0) {
                r = (int)len;
                done = 1;
                pc_thread_start();
            }
        }
    }
    if (!done) {
        r = m->fs->write(m->ctx, f, off, buf, len);
        if (r > 0 && cached) {                /* A3.14: ident 0 is a file too */
            pc_update(mi, ident, off, buf, (uint32_t)r);  /* A3.5 */
            pc_fh_grow(mi, ident, f->size);               /* A3.16 */
        }
    }
    return r;
}

/* DDR-1178 A4.2: see vfs.h. ident is a pure function of the open-file
 * fields, so it needs no mount lock. */
int vfs_ident(const struct vfs_file *f, uint64_t *out) {
    struct vfs_mount *m = mnt_get(f->mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);   /* DDR-1220: one load */
    if (!m || !fs || !fs->ident)
        return -ENODEV;
    *out = f->keyed ? f->key : fs->ident(m->ctx, f);   /* fkey, same table */
    return 0;
}

int vfs_shared_write(int mnt) {
    const struct vfs_fs_ops *fs = mnt_fs(mnt_get(mnt));   /* DDR-1220 */
    return fs && fs->shared_write && fs->write;
}

int vfs_write_prepay(uint64_t len) {
    budget_refill();
    if (current_thread->fs_write_budget < len)
        return -EAGAIN;              /* DDR-1089: the bucket's own answer */
    if (rg_disk_take(len) < 0)
        return -ENOSPC;              /* DDR-1254 5.4 */
    current_thread->fs_write_budget -= len;
    rg_io_charge(len);           /* DDR-1225 §12.3; J12: not here */
    return 0;
}

int vfs_write_authorized(cap_t cap) {
    return cap_ok(cap, CAP_FS_WRITE) ? 1 : 0;
}

/* The same write as vfs_write, minus the bucket and minus the capability
 * check. The bytes were prepaid (DDR-1178 A4.2), and the write authority was
 * checked once at mmap in the mapper's context (D4, A4.8). This may run as
 * wait4's caller or the reaper: resolving the mapper's handle in THEIR table
 * would authorise against the wrong process (the reaper's is empty), so it
 * resolves nothing. */
int vfs_write_prepaid(struct vfs_file *f, uint64_t off, const void *buf, uint32_t len) {
    struct vfs_mount *m = mnt_get(f->mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->write)
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    if (pc_ab_on(m)) {                     /* A3.17: the buffer lands first */
        struct pc_ab *ab = pc_ab_get((int)(m - g_mounts), fkey(m, f));
        int w = ab ? pc_ab_flush(m, (int)(m - g_mounts), ab) : 0;
        if (w) { mnt_unlock(m); return w; }
    }
    int r = m->fs->write(m->ctx, f, off, buf, len);
    if (r > 0 && m->fs->ident && g_pc) {   /* DDR-1190 A3.5: msync write-back */
        int mi = (int)(m - g_mounts);
        uint64_t ident = fkey(m, f);
        pc_update(mi, ident, off, buf, (uint32_t)r);
        pc_fh_grow(mi, ident, f->size);       /* A3.16 */
    }
    if (len && m->fs->ident)               /* DDR-1189 A6.3 */
        tc_drop_file((int)(m - g_mounts), fkey(m, f));
    mnt_unlock(m);
    return r;
}

/* ---- DDR-1213 P2b: the inode table ---------------------------------------
 *
 * One inode per file open through a description. A mount's inodes are on its
 * list; the list, each inode's refs, orphan flag and key are changed under
 * g_ino_lk. An orphan stays on the list (so unmount can detach it) but no
 * lookup finds it. Lock order: mount lock, then g_ino_lk, then g_pc_lk. */
static spinlock_t g_ino_lk = SPINLOCK_INIT;

/* The live inode with this key. g_ino_lk held. */
static struct vfs_inode *ino_find(struct vfs_mount *m, uint64_t key) {
    for (struct vfs_inode *i = m->inodes; i; i = i->next)
        if (!i->orphan && i->f.key == key)
            return i;
    return 0;
}

/* DDR-1213 P2b.2: lower the open inode with this key to `size`, never
 * raise it. Mount lock held; takes g_ino_lk. */
static void ino_shrink(struct vfs_mount *m, uint64_t key, uint64_t size) {
    uint64_t fl = spin_lock_irqsave(&g_ino_lk);
    /* P2b.4: an exact match, orphans included; an orphan's buffer carries
     * its private key, which ino_find never matches. Keys are unique. */
    for (struct vfs_inode *ino = m->inodes; ino; ino = ino->next)
        if (ino->f.key == key && ino->f.size > size)
            ino->f.size = size;
    spin_unlock_irqrestore(&g_ino_lk, fl);
}

static void ino_unlist(struct vfs_mount *m, struct vfs_inode *ino) {
    for (struct vfs_inode **pp = &m->inodes; *pp; pp = &(*pp)->next)
        if (*pp == ino) {
            *pp = ino->next;
            return;
        }
}

/* Take a referenced inode off its key: a private key (bit 63 set, which no
 * driver's ident sets), `gone` set (its directory place is no longer its
 * own), and its cache entries moved with it. Mount lock and g_ino_lk held. */
static void ino_orphan(struct vfs_mount *m, struct vfs_inode *ino) {
    uint64_t from = ino->f.key;
    uint64_t to = (1ull << 63) | ++m->okey;
    ino->orphan = 1;
    ino->f.key = to;
    ino->f.gone = 1;
    pc_rekey((int)(m - g_mounts), from, to, 1, ino->f.dirent_clus, ino->f.dirent_off);
}

/* Drop one reference. The last drop takes the inode off its mount's list;
 * an orphan's also drops its cached pages (its storage is about to go) and
 * calls the driver's release, under the mount lock, only if the mount is
 * still the one the inode was made on. */
static void lk_inode_gone(struct vfs_inode *ino);   /* DDR-1216 P1.1 */

static void vfs_inode_put(struct vfs_inode *ino) {
    uint64_t fl = spin_lock_irqsave(&g_ino_lk);
    int last = --ino->refs == 0;
    int mnt = ino->f.mnt;
    struct vfs_mount *m = mnt >= 0 && mnt < VFS_MAX_MOUNTS ? &g_mounts[mnt] : 0;
    if (last && m)
        ino_unlist(m, ino);
    int orphan = ino->orphan;
    spin_unlock_irqrestore(&g_ino_lk, fl);
    if (!last)
        return;
    lk_inode_gone(ino);                   /* DDR-1216 P1.1 item 4: a net */
    if (orphan && m && mnt_lock_live(m)) {
        if (m->gen == ino->mgen) {
            if (g_pc)
                pc_drop(mnt, 1, ino->f.key);
            if (m->fs->release)
                m->fs->release(m->ctx, &ino->f);
        }
        mnt_unlock(m);
    }
    kfree(ino);
}

/* DDR-1213 P2b: bind a handle to the mount's inode table under `key`.
 * Called under the mount lock. An inode already holding the key gains a
 * reference and `fresh` is freed; otherwise `fresh` becomes the inode. */
static struct vfs_inode *ino_bind(struct vfs_mount *m, const struct vfs_file *vf,
                                  uint64_t key, int keyed, struct vfs_inode *fresh) {
    uint64_t fl = spin_lock_irqsave(&g_ino_lk);
    struct vfs_inode *ino = keyed ? ino_find(m, key) : 0;
    if (ino) {
        ino->refs++;
    } else {
        ino = fresh;
        fresh = 0;
        ino->f = *vf;
        ino->f.key = key;
        ino->f.keyed = (uint8_t)keyed;
        ino->refs = 1;
        ino->mgen = m->gen;
        if (keyed) {                      /* no ident: never shared, no orphan */
            ino->next = m->inodes;
            m->inodes = ino;
        }
    }
    spin_unlock_irqrestore(&g_ino_lk, fl);
    if (fresh)
        kfree(fresh);
    return ino;
}

/* DDR-1254 5.4: a changed name or mode writes blocks of the disk too. */
static int name_pay(void) { return rg_disk_take(RG_NAME_BYTES); }
static int name_paid(int r) {
    if (r < 0)
        rg_disk_back(RG_NAME_BYTES);
    return r;
}

static int open_desc_r(cap_t cap, int mnt, const char *path, int create,
                       int want, uint32_t mode, struct vfs_ofd **out) {
    struct cred cs;
    cred_snap(current_thread->cred, &cs);         /* DDR-1222 P1b */
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);       /* DDR-1220 A1 item 1 */
    if (create) {
        if (!cap_ok(cap, CAP_FS_WRITE))
            return -EPERM;
        if (!m || !fs || !fs->create)
            return -EINVAL;
    } else if (!m || !fs || !fs->open || !cap_ok(cap, CAP_FS_READ)) {
        return -1;
    }
    /* kmalloc does not zero: both are cleared before use. */
    struct vfs_ofd *o = (struct vfs_ofd *)kmalloc(sizeof *o);
    struct vfs_inode *fresh = (struct vfs_inode *)kmalloc(sizeof *fresh);
    if (!o || !fresh) {
        if (o) kfree(o);
        if (fresh) kfree(fresh);
        return -ENOMEM;
    }
    memset(o, 0, sizeof *o);
    memset(fresh, 0, sizeof *fresh);
    if (!mnt_lock_same(m, fs)) {                  /* DDR-954, DDR-1220 */
        kfree(o);
        kfree(fresh);
        return -EIO;
    }
    /* DDR-1222 P1b: search on every directory; write on the parent for a
     * create; the wanted access on an existing file. No pathattr: a create
     * is refused, an open is checked by vfs_open_desc after it. */
    struct dac_w dw;
    int dk = dac_walk(m, &cs, path, create ? DAC_W : 0, create ? 0 : want, &dw);
    if (dk == 1)
        dk = create ? -EACCES : 0;
    if (dk == -ENOENT && !create)
        dk = 0;                           /* the open itself says so */
    if (dk == 0 && !create && (want & DAC_W))
        dk = agent_name(m, path, SYS_OPEN);                  /* GF1: delete */
    if (dk) {
        mnt_unlock(m);
        kfree(o);
        kfree(fresh);
        return dk;
    }
    struct vfs_file vf;
    memset(&vf, 0, sizeof vf);
    int mi = (int)(m - g_mounts);
    int r;
    if (create) {
        nc_drop(m, mi, path);             /* DDR-1213 P3.1 (V6: not here) */
        uint32_t md = mode & ~cs.umask & 07777;          /* A10: mode & 07777 */
        r = name_pay();
        if (r == 0)
            r = name_paid(m->fs->create_as
                ? m->fs->create_as(m->ctx, path, md, cs.euid, cs.egid, &vf)   /* A4: 0 */
                : m->fs->create(m->ctx, path, &vf));
        if (r == 0)
            agent_mark(m, &vf);
    } else if (!nc_on(m)) {
        r = m->fs->open(m->ctx, path, &vf);
    } else {
        /* DDR-1213 P3.1: a hit on a file whose inode is open takes that
         * inode and calls no driver op; otherwise open_ident builds the
         * handle (nc_open's fallback included). */
        uint64_t id;
        int w = nc_walk(m, mi, path, 0, &id, 0, 0);
        struct vfs_inode *held = 0;
        if (w == 0 && m->fs->ident) {
            uint64_t fl = spin_lock_irqsave(&g_ino_lk);
            held = ino_find(m, id);
            if (held)
                held->refs++;
            spin_unlock_irqrestore(&g_ino_lk, fl);
        }
        if (held) {
            mnt_unlock(m);
            kfree(fresh);
            o->file = &held->f;
            o->ino  = held;
            o->off  = 0;
            o->refs = 1;
            *out = o;
            return 0;
        }
        if (w == 0) {
            r = m->fs->open_ident(m->ctx, id, &vf);
            if (r == -ENOENT) {
                nc_clear(mi);
                memset(&vf, 0, sizeof vf);
                r = m->fs->open(m->ctx, path, &vf);
            } else if (r != 0) {
                r = -1;
            }
        } else {
            r = w == 1 ? m->fs->open(m->ctx, path, &vf) : -1;
        }
    }
    if (r != 0) {
        mnt_unlock(m);
        kfree(o);
        kfree(fresh);
        return r;
    }
    vf.mnt = mnt;
    int keyed = m->fs->ident != 0;
    uint64_t key = keyed ? m->fs->ident(m->ctx, &vf) : 0;
    if (keyed && pc_ab_on(m)) {           /* DDR-1190 A3.17: the logical size */
        struct pc_ab *ab = pc_ab_get((int)(m - g_mounts), key);
        if (ab && ab->base + ab->len > vf.size)
            vf.size = ab->base + ab->len;
    }
    struct vfs_inode *ino = ino_bind(m, &vf, key, keyed, fresh);
    mnt_unlock(m);
    o->file = &ino->f;
    o->ino  = ino;
    o->off  = 0;
    o->refs = 1;
    *out = o;
    return 0;
}

static int unlink_r(cap_t cap, int mnt, const char *path) {
    /* DDR-1080: THREE conditions used to collapse into one bare `-1`, and CI
     * 34053412311 shard 4 is what showed that costs a diagnosis. The DDR-984
     * instrument printed `[sfs] unlink/rmdir detail step=9 rc=-1` -- step 9 is
     * `vfs_unlink("/D/E")` -- and `-1` could equally mean the mount was gone,
     * the fs had no unlink op, or the capability was refused. Three unrelated
     * defect families behind one number, in the field whose whole purpose
     * (DDR-984) is to say WHAT the failing step returned.
     *
     * Note -EPERM IS -1 (errno.h:9), so the capability case keeps its value and
     * the OTHER TWO move away from it; that is what makes -1 discriminating
     * from here on rather than ambiguous.
     *
     * -ENODEV and -EIO are deliberately different: -ENODEV means the mount was
     * already gone when we looked, -EIO (mnt_lock_live, DDR-954) means it died
     * while we waited. Same condition, two instants, and which one it is
     * matters to a umount-under-a-live-caller race (the DDR-967/FSRM family).
     *
     * Safe: every caller in the tree tests == 0 or != 0 and not one compares
     * against the literal -1 (measured, not assumed); no gate asserts a
     * specific errno out of SYS_UNLINK. vfs_rename below already split -ENOSYS
     * out this way (DDR-956), so this follows the file's own direction. */
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs)
        return -ENODEV;                 /* mount gone before we looked */
    if (!fs->unlink)
        return -ENOSYS;                 /* fs has no unlink op */
    if (!cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;                  /* == -1, unchanged */
    struct cred cs;
    cred_snap(current_thread->cred, &cs);   /* DDR-1222 P1b */
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    int dk = dac_change(m, &cs, path, 1);
    if (dk == 0)
        dk = agent_name(m, path, SYS_UNLINK);                /* GF2: delete */
    if (dk) {
        mnt_unlock(m);
        return dk;
    }
    uint64_t uid = 0;
    int ucached = 0;
    struct vfs_file vf;
    memset(&vf, 0, sizeof vf);
    if (m->fs->ident && m->fs->open) {    /* DDR-1190 A3.11, DDR-1213 P2b */
        int orc = m->fs->open(m->ctx, path, &vf);
        if (orc == 0) {
            vf.mnt = mnt;
            uid = fkey(m, &vf);
            ucached = 1;
        } else if (orc == -EIO || orc == -ENOMEM) {   /* DDR-1218 §15.9 item 2: */
            mnt_unlock(m);                /* a failure is not "no such file" */
            return orc;
        }
    }
    /* DDR-1213 P2b: a file open through a description loses only its name
     * now (name_only), on a driver that can free it at the last close. */
    int held = 0;
    if (ucached) {
        uint64_t fl = spin_lock_irqsave(&g_ino_lk);
        held = ino_find(m, uid) != 0;
        spin_unlock_irqrestore(&g_ino_lk, fl);
    }
    if (held && m->txn) {                 /* DDR-1213 P2b.4: an abort would */
        mnt_unlock(m);                    /* rename it, still an orphan      */
        return -EBUSY;
    }
    int keep = held && m->fs->release;
    nc_drop(m, (int)(m - g_mounts), path);   /* DDR-1213 P3.1 */
    int r = m->fs->unlink(m->ctx, path, keep);
    if (r == 1) {                         /* DDR-1213 P5.1: a name remains, */
        mnt_unlock(m);                    /* so the inode stays as it is    */
        return 0;                         /* V15: fall through as for 0     */
    }
    if (r == 0 && ucached) {
        int orphaned = 0;
        uint64_t fl = spin_lock_irqsave(&g_ino_lk);
        struct vfs_inode *ino = ino_find(m, uid);
        if (ino) {
            ino_orphan(m, ino);
            orphaned = 1;
        }
        spin_unlock_irqrestore(&g_ino_lk, fl);
        if (!orphaned && keep)            /* its last close raced the unlink */
            m->fs->release(m->ctx, &vf);
        if (!orphaned && g_pc)            /* A3.14: only once it is gone */
            pc_drop((int)(m - g_mounts), 1, uid);
    }
    tc_drop_mount((int)(m - g_mounts));   /* DDR-1189 A6.3, A6.8 item 4 */
    mnt_unlock(m);
    return r;
}

/* DDR-956: rename, modelled exactly on vfs_unlink above -- same capability
 * gate, same mnt_lock_live() revalidation (DDR-954), unlock on every path.
 *
 * DDR-1213 P4.1: both paths are on one mount here. vfs_rename routes each
 * path (/fat, /sfs, ...) first and returns -EXDEV when they differ. */
static int rename_r(cap_t cap, int mnt, const char *old_path, const char *new_path) {
    /* DDR-1080: same split as vfs_unlink above. -ENOSYS was already separate
     * (DDR-956); the mount-gone and capability cases were not. */
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs)
        return -ENODEV;                 /* mount gone before we looked */
    if (!cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;                  /* == -1, unchanged */
    if (!fs->rename)
        return -ENOSYS;
    struct cred cs;
    cred_snap(current_thread->cred, &cs);   /* DDR-1222 P1b */
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    int dk = dac_change(m, &cs, old_path, 1);
    if (dk == 0)
        dk = dac_change(m, &cs, new_path, 1);
    if (dk == 0)
        dk = agent_name(m, old_path, SYS_RENAME);            /* GF3: delete */
    if (dk == 0)
        dk = agent_name(m, new_path, SYS_RENAME);            /* GF4: delete */
    if (dk) {
        mnt_unlock(m);
        return dk;
    }
    int mi = (int)(m - g_mounts);
    /* DDR-1190 A3.11: write back, then drop. DDR-1213 P2b.4: before a held
     * destination is touched, so a failed write-back changes no name. */
    if (g_pc) {
        int w = pc_writeback_mount(m, mi, 1);
        if (w) { mnt_unlock(m); return w; }
        pc_drop(mi, 0, 0);
    }
    /* DDR-1213 P3.1: both names' entries, before any name changes. */
    nc_drop(m, mi, old_path);
    nc_drop(m, mi, new_path);             /* V7: not this one */
    /* DDR-1213 P2b: the source's key, and a referenced destination orphaned
     * first, exactly as an unlink of it would (name only), so the rename
     * replaces nothing an open fd still reads. */
    uint64_t skey = 0, dlate = 0;
    int shave = 0, dorph = 0;
    struct vfs_file dv;                   /* DDR-1218 §16.7 item 2: used below */
    memset(&dv, 0, sizeof dv);
    if (m->fs->ident && m->fs->open) {
        struct vfs_file sv;
        memset(&sv, 0, sizeof sv);
        int src = m->fs->open(m->ctx, old_path, &sv);
        if (src == 0) {
            sv.mnt = mnt;
            skey = fkey(m, &sv);
            shave = 1;
        } else if (src == -EIO || src == -ENOMEM) {   /* DDR-1218 §16.6 item 2 */
            mnt_unlock(m);
            return src;
        }
        int drc = -1;
        if (shave && m->fs->release && m->fs->unlink) {
            drc = m->fs->open(m->ctx, new_path, &dv);
            if (drc == -EIO || drc == -ENOMEM) {   /* DDR-1218 §16.6 item 2 */
                mnt_unlock(m);
                return drc;
            }
        }
        if (drc == 0) {
            dv.mnt = mnt;
            uint64_t dkey = fkey(m, &dv);
            uint64_t fl = spin_lock_irqsave(&g_ino_lk);
            int dheld = dkey != skey && ino_find(m, dkey) != 0;
            spin_unlock_irqrestore(&g_ino_lk, fl);
            if (dheld && m->txn) {        /* DDR-1213 P2b.4, as vfs_unlink */
                mnt_unlock(m);
                return -EBUSY;
            }
            if (dheld && m->fs->rename_keeps_dst) {
                dorph = 1;                /* DDR-1213 P2b.3: after the rename */
                dlate = dkey;
            } else if (dheld) {
                int u = m->fs->unlink(m->ctx, new_path, 1);
                if (u != 0) {             /* DDR-1189 A6.8 item 4 */
                    tc_drop_mount(mi);
                    mnt_unlock(m);
                    return u;
                }
                int orphaned = 0;
                fl = spin_lock_irqsave(&g_ino_lk);
                struct vfs_inode *d = ino_find(m, dkey);
                if (d) {
                    ino_orphan(m, d);
                    orphaned = 1;
                }
                spin_unlock_irqrestore(&g_ino_lk, fl);
                if (!orphaned)
                    m->fs->release(m->ctx, &dv);
            }
        }
    }
    int r = name_pay();
    if (r == 0)
        r = name_paid(m->fs->rename(m->ctx, old_path, new_path, dorph));
    /* DDR-1213 P5.1: 1 is success with the replaced inode still named
     * elsewhere: it is not orphaned. */
    if (r == 1) {
        r = 0;
        dorph = 0;
    }
    if (r == 0) {                         /* DDR-1213 P3.3: the pre-rename */
        nc_drop(m, mi, old_path);         /* walk of new_path may have     */
        nc_drop(m, mi, new_path);         /* cached old_path's parts again */
    }
    /* DDR-1213 P2b.3: the rename replaced the held destination's name in one
     * commit; its inode becomes an orphan now. A failed rename changed
     * nothing. DDR-1218 §16.7 item 2: a destination closed meanwhile had its
     * last close before it was an orphan, so nothing released it; release it
     * here, as the unlink path above does (mount lock still held). */
    if (r == 0 && dorph) {
        int orphaned = 0;
        uint64_t fl = spin_lock_irqsave(&g_ino_lk);
        struct vfs_inode *d = ino_find(m, dlate);
        if (d) {
            ino_orphan(m, d);
            orphaned = 1;
        }
        spin_unlock_irqrestore(&g_ino_lk, fl);
        if (!orphaned)
            m->fs->release(m->ctx, &dv);
    }
    if (r == 0 && sched_agent_limits(current_thread) && m->fs->open) {
        struct vfs_file av;               /* DDR-1258 §3.3; GF8: 0 && */
        memset(&av, 0, sizeof av);
        if (m->fs->open(m->ctx, new_path, &av) == 0)
            agent_mark(m, &av);
    }
    /* DDR-1213 P2b: a FAT32 rename moves the entry, so the file's ident
     * changes; a referenced inode follows it to the new key and entry. */
    if (r == 0 && shave) {
        struct vfs_file nv;
        memset(&nv, 0, sizeof nv);
        if (m->fs->open(m->ctx, new_path, &nv) == 0) {
            nv.mnt = mnt;
            uint64_t nkey = m->fs->ident(m->ctx, &nv);
            uint64_t fl = spin_lock_irqsave(&g_ino_lk);
            struct vfs_inode *s = nkey != skey ? ino_find(m, skey) : 0;
            if (s) {
                s->f.key = nkey;
                s->f.dirent_clus = nv.dirent_clus;
                s->f.dirent_off = nv.dirent_off;
                pc_rekey(mi, skey, nkey, 0, nv.dirent_clus, nv.dirent_off);
            }
            spin_unlock_irqrestore(&g_ino_lk, fl);
        }
    }
    tc_drop_mount(mi);                    /* DDR-1189 A6.3 (D9e), A6.8 item 4 */
    mnt_unlock(m);
    return r;
}

/* DDR-1213 P5.1: a second name for a file. Without a link op: -EPERM on a
 * filesystem that can create files (FAT32, pdrive; operator Q3), -EROFS on
 * one that cannot (ext4). The new name's cache entry is dropped first, so a
 * cached miss cannot hide the new name (L5). */
static int link_r(cap_t cap, int mnt, const char *old_path, const char *new_path) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs)
        return -ENODEV;
    if (!cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;
    if (!fs->link)
        return fs->create ? -EPERM : -EROFS;
    struct cred cs;
    cred_snap(current_thread->cred, &cs);   /* DDR-1222 P1b */
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    struct dac_w lw;
    int dk = dac_change(m, &cs, new_path, 0);
    if (dk == 0) {
        dk = dac_walk(m, &cs, old_path, 0, 0, &lw);
        if (dk == 1)
            dk = -EACCES;
    }
    if (dk == 0)
        dk = agent_name(m, old_path, SYS_LINK);
    if (dk) {
        mnt_unlock(m);
        return dk;
    }
    nc_drop(m, (int)(m - g_mounts), new_path);   /* V14: not here */
    int r = name_pay();
    if (r == 0)
        r = name_paid(m->fs->link(m->ctx, old_path, new_path));
    tc_drop_mount((int)(m - g_mounts));   /* DDR-1189 A6.3, A6.8 item 4 */
    mnt_unlock(m);
    return r;
}

/* DDR-1218 A10 (§17.1): a directory. The new name's cache entry is dropped
 * first, so a cached miss cannot hide it. */
static int mkdir_r(cap_t cap, int mnt, const char *path, uint32_t mode) {
    struct vfs_mount *m = mnt_get(mnt);
    if (!m)
        return -ENODEV;
    if (!cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;
    struct cred cs;
    cred_snap(current_thread->cred, &cs);   /* DDR-1222 P1b */
    if (!mnt_lock_live(m)) return -EIO;   /* DDR-954 */
    if (!m->fs->mkdir) {                  /* DDR-1218 §17.7 item 2: under the lock */
        mnt_unlock(m);
        return -ENOSYS;
    }
    int dk = dac_change(m, &cs, path, 0);
    if (dk) {
        mnt_unlock(m);
        return dk;
    }
    nc_drop(m, (int)(m - g_mounts), path);
    int r = name_pay();
    if (r == 0)
        r = name_paid(m->fs->mkdir(m->ctx, path, mode & ~cs.umask & 07777, cs.euid, cs.egid));
    tc_drop_mount((int)(m - g_mounts));
    mnt_unlock(m);
    return r;
}

int vfs_links(const struct vfs_file *f) {
    struct vfs_mount *m = mnt_get(f->mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->links)
        return 1;
    if (!mnt_lock_same(m, fs)) return 1;
    int n = m->fs->links(m->ctx, f);
    mnt_unlock(m);
    return n >= 0 ? n : 1;                /* DDR-1218 §15.9 item 7: 0 stays 0 */
}

/* DDR-1222 A5: f's attributes, for a caller that holds the mount lock. The
 * defaults stand for a driver with no getattr op; -EIO: it could not say. */
static int attr_locked(struct vfs_mount *m, const struct vfs_file *f,
                       uint32_t *mode, uint32_t *uid, uint32_t *gid) {
    uint32_t md = 0, u = 0, g = 0;
    *mode = 0644;
    *uid = 0;
    *gid = 0;
    if (!m->fs->getattr)                 /* P2.4: m->fs read under the lock */
        return 0;
    if (m->fs->getattr(m->ctx, f, &md, &u, &g) != 0)
        return -EIO;
    *mode = md & 07777;
    *uid = u;
    *gid = g;
    return 0;
}

int vfs_getattr(const struct vfs_file *f, uint32_t *mode, uint32_t *uid, uint32_t *gid) {
    *mode = 0644;
    *uid = 0;
    *gid = 0;
    struct vfs_mount *m = mnt_get(f->mnt);
    if (!m || !mnt_lock_live(m))
        return -EIO;
    int r = attr_locked(m, f, mode, uid, gid);
    mnt_unlock(m);
    return r;
}

int vfs_setmode(cap_t cap, const struct vfs_file *f, uint32_t mode) {
    struct vfs_mount *m = mnt_get(f->mnt);
    if (!m || !cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;
    if (mnt_ro(f->mnt))
        return -EROFS;                      /* DDR-1235 U4 */
    struct cred cs;
    cred_snap(current_thread->cred, &cs);   /* DDR-1222 §3.2: the owner or root */
    if (!mnt_lock_live(m)) return -EIO;
    int r = agent_file(m, f, SYS_FCHMOD);
    if (r == 0 && !m->fs->setmode)          /* P2.4: m->fs read under the lock */
        r = -EPERM;
    if (r == 0 && cs.euid != 0) {           /* A6: skip this check */
        uint32_t md, u, g;                  /* DDR-1222 A5: same hold of the lock */
        r = attr_locked(m, f, &md, &u, &g);
        if (r == 0 && u != cs.euid && !cred_root_over(&cs, u, g))     /* DDR-1225 P4b */
            r = -EPERM;
    }
    if (r == 0)
        r = name_pay();
    if (r == 0)
        r = name_paid(m->fs->setmode(m->ctx, f, mode & 07777));
    mnt_unlock(m);
    return r;
}

/* DDR-1222 §2.2: SYS_FCHOWN; no setown op is -EPERM. CRED_KEEP keeps an id:
 * resolved here, under the lock (A5). For uid 0, and for uid 0 of a range that
 * holds both the old owner and the new one (DDR-1225 P4b). */
int vfs_setown(cap_t cap, const struct vfs_file *f, uint32_t uid, uint32_t gid) {
    struct vfs_mount *m = mnt_get(f->mnt);
    if (!m || !cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;
    if (mnt_ro(f->mnt))
        return -EROFS;                      /* DDR-1235 U4 */
    struct cred cs;
    cred_snap(current_thread->cred, &cs);
    if (!mnt_lock_live(m)) return -EIO;
    uint32_t md, u = 0, g = 0;
    int r = m->fs->setown ? attr_locked(m, f, &md, &u, &g) : -EPERM;
    if (uid == CRED_KEEP)
        uid = u;
    if (gid == CRED_KEEP)
        gid = g;
    if (r == 0 && !(cred_root_over(&cs, u, g) && cred_root_over(&cs, uid, gid)))
        r = -EPERM;
    if (r == 0)
        r = m->fs->setown(m->ctx, f, uid, gid);
    mnt_unlock(m);
    return r;
}

static int readdir_r(cap_t cap, int mnt, const char *path, int index, char *name, uint32_t *size) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->readdir || !cap_ok(cap, CAP_FS_READ))
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    int r = dac_list(m, path);                /* DDR-1222 A6 */
    if (r == 0)
        r = m->fs->readdir(m->ctx, path, index, name, size);
    mnt_unlock(m);
    return r;
}

int vfs_unmount(int mnt) {
    struct vfs_mount *m = mnt_get(mnt);
    if (!m)
        return -1;
    /* DDR-954 root-fix. Every other entry point serialises on this lock before
     * touching m->ctx; unmount did not, so it could kfree the context while a
     * ring-3 thread was executing inside sys_unlink with that same pointer
     * already loaded. Captured as: umount ctx=0x07C3C000 immediately followed
     * by a #PF at alloc_run with RDI=RSI=0x07C3C000 and RDX holding the
     * KHEAP_DEBUG free poison.
     *
     * Taking the lock here makes the free wait for the in-flight op to finish.
     * Clearing used/ctx BEFORE the release makes every thread queued behind us
     * fail its mnt_lock_live() re-check rather than run on freed memory. */
    mnt_lock(m);
    if (g_pc && m->used && m->ctx) {      /* DDR-1190 A3.4: write back first */
        int w = pc_writeback_mount(m, (int)(m - g_mounts), 1);
        if (w) {                          /* A3.13: keep the mount and its pages */
            mnt_unlock(m);
            return w;
        }
        pc_drop((int)(m - g_mounts), 0, 0);
    }
    m->txn = 0;
    tc_drop_mount((int)(m - g_mounts));   /* DDR-1189 A6.3 */
    /* DDR-1213 P2b: open files lose their mount (every op on them then fails
     * as for any unmounted file). An orphan still open is not released: its
     * storage leaks on the volume, never reused (recorded). */
    {
        uint64_t fl = spin_lock_irqsave(&g_ino_lk);
        for (struct vfs_inode *i = m->inodes; i; i = i->next)
            i->f.mnt = -1;
        m->inodes = 0;
        spin_unlock_irqrestore(&g_ino_lk, fl);
    }
    if (m->fs && m->fs->umount)
        m->fs->umount(m->ctx);
    nc_clear((int)(m - g_mounts));        /* DDR-1213 P3.1 */
    g_nc_watch[m - g_mounts] = 0;
    m->ctx  = 0;
    m->used = 0;
    mp_unbind(mnt);                       /* DDR-1213 P4.1 */
    __atomic_store_n(&m->fs, 0, __ATOMIC_RELEASE);   /* DDR-1220 */
    m->bd   = 0;
    mnt_unlock(m);
    return 0;
}

int vfs_txn_begin(cap_t cap, int mnt) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->txn_begin || !cap_ok(cap, CAP_FS_WRITE))
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    if (g_pc) {
        /* DDR-1190 A3.17: write the mount's deferred writes back first, so
         * none of them is pulled into the transaction; on an error no
         * transaction starts. Then drop the (clean) pages (A3.2). */
        int w = pc_writeback_mount(m, (int)(m - g_mounts), 1);
        if (w) { mnt_unlock(m); return w; }
        pc_drop((int)(m - g_mounts), 0, 0);
    }
    int r = m->fs->txn_begin(m->ctx);
    m->txn = 1;
    tc_drop_mount((int)(m - g_mounts));   /* DDR-1189 A6.3 */
    mnt_unlock(m);
    return r;
}

int vfs_txn_commit(cap_t cap, int mnt) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->txn_commit || !cap_ok(cap, CAP_FS_WRITE))
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    if (g_pc) {
        /* A3.17: the transaction's buffered appends are written inside it
         * (SFS holds the superblock to the commit); on an error the
         * transaction stays open, for the caller to abort. */
        int w = pc_writeback_mount(m, (int)(m - g_mounts), 1);
        if (w) { mnt_unlock(m); return w; }
        pc_drop((int)(m - g_mounts), 0, 0);
    }
    int r = m->fs->txn_commit(m->ctx);
    m->txn = 0;
    tc_drop_mount((int)(m - g_mounts));   /* DDR-1189 A6.3 */
    mnt_unlock(m);
    return r;
}

int vfs_txn_abort(cap_t cap, int mnt) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs || !fs->txn_abort || !cap_ok(cap, CAP_FS_WRITE))
        return -1;
    if (!mnt_lock_same(m, fs)) return -EIO;   /* DDR-954, DDR-1220 */
    if (g_pc) pc_drop((int)(m - g_mounts), 0, 0);   /* A3.2; A3.17: buffers too */
    int r = m->fs->txn_abort(m->ctx);
    nc_clear((int)(m - g_mounts));        /* DDR-1213 P3.1: may undo a create */
    m->txn = 0;
    tc_drop_mount((int)(m - g_mounts));   /* DDR-1189 A6.3 */
    mnt_unlock(m);
    return r;
}

/* ---- DDR-1190 A3.4, A3.7: fsync, sync and the probe ---------------------- */

static int pc_flush_dev(struct vfs_mount *m) {
    if (!m->bd || !m->bd->flush)
        return 0;                         /* nothing below to flush         */
    return m->bd->flush(m->bd) == 0 ? 0 : -EIO;
}

int vfs_fsync(const struct vfs_file *f) {
    struct vfs_mount *m = mnt_get(f->mnt);
    if (!m)
        return -EBADF;
    if (!mnt_lock_live(m)) return -EIO;
    int r = 0;
    if (m->fs->ident && g_pc)
        r = pc_writeback(m, f->mnt, fkey(m, f), 1);
    int fr = pc_flush_dev(m);
    mnt_unlock(m);
    return r ? r : fr;
}

int vfs_sync_all(void) {
    int rc = 0;
    for (int mi = 0; mi < VFS_MAX_MOUNTS; mi++) {
        struct vfs_mount *m = &g_mounts[mi];
        if (!m->used || mnt_ro(mi) || !mnt_lock_live(m))       /* DDR-1235 U7 */
            continue;
        int r = g_pc ? pc_writeback_mount(m, mi, 1) : 0;
        int fr = pc_flush_dev(m);
        mnt_unlock(m);
        if (!rc) rc = r ? r : fr;
    }
    return rc;
}

/* DDR-1219 §3.2: the cached pages go to the filesystem first, then the
 * filesystem commits, flushes and discards its free runs, all under the
 * mount lock, so no allocation can reuse a run while it is discarded. */
long vfs_trim(cap_t cap, int mnt, const char *path) {
    char *b;
    int r = vfs_route(&mnt, &path, &b, DAC_W);     /* K30: 0 */
    route_free(b);
    if (r)
        return r;
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);   /* DDR-1219 §3.2, DDR-1220 */
    if (!m || !fs)
        return -ENODEV;
    if (!fs->trim)
        return -ENOSYS;
    if (!cap_ok(cap, CAP_FS_WRITE))
        return -EPERM;
    if (!cred_is_root())                   /* DDR-1222 A2; A13: delete */
        return -EPERM;
    if (!mnt_lock_same(m, fs))
        return -EIO;
    int wr = g_pc ? pc_writeback_mount(m, mnt, 1) : 0;
    long n = wr ? (long)wr : fs->trim(m->ctx);
    mnt_unlock(m);
    return n;
}

/* DDR-1219 §8.2: 1 when `path` (already routed) names the mount root. */
static int is_mount_root(const char *path) {
    while (*path == '/')
        path++;
    return *path == 0;
}

/* DDR-1219 §8.2 item 3: create writes the mount's cached pages back first,
 * under the mount lock, so the snapshot holds every write made before the
 * call (an SFS append waits in the append buffer, DDR-1190 A3.17). */
long vfs_snapshot(cap_t cap, int mnt, const char *path, int op, uint64_t *ids) {
    if (op != VFS_SNAP_CREATE && op != VFS_SNAP_LIST)
        return -EINVAL;
    char *b;
    int r = vfs_route(&mnt, &path, &b, op == VFS_SNAP_CREATE ? DAC_W : DAC_R);     /* K30: 0 */
    int root = r == 0 && is_mount_root(path);
    route_free(b);
    if (r)
        return r;
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);   /* DDR-1220 */
    if (!m || !fs)
        return -ENODEV;
    if (!fs->snap)
        return -ENOSYS;
    if (!cap_ok(cap, op == VFS_SNAP_CREATE ? CAP_FS_WRITE : CAP_FS_READ))
        return -EPERM;
    if (op == VFS_SNAP_CREATE && !cred_is_root())  /* A11: delete */
        return -EPERM;
    if (!root)
        return -EINVAL;
    if (!mnt_lock_same(m, fs))
        return -EIO;
    int wr = op == VFS_SNAP_CREATE && g_pc ? pc_writeback_mount(m, mnt, 1) : 0;   /* SN1: 0 */
    long n = wr ? (long)wr : fs->snap(m->ctx, op, ids);
    mnt_unlock(m);
    return n;
}

/* DDR-1219 §8.2 item 4: as open_desc_r, but the driver's open_version
 * builds the handle. Its key is the driver's ident of the version, which
 * differs from the live file's, so the description never joins a live
 * file's inode or reads its cached pages. */
static int open_snap_r(cap_t cap, int mnt, const char *path, uint64_t id,
                       struct vfs_ofd **out) {
    struct vfs_mount *m = mnt_get(mnt);
    const struct vfs_fs_ops *fs = mnt_fs(m);
    if (!m || !fs)
        return -ENODEV;
    if (!fs->open_version)
        return -ENOSYS;
    if (!cap_ok(cap, CAP_FS_READ))
        return -EPERM;
    if (!cred_is_root())                   /* A12: delete */
        return -EPERM;
    /* kmalloc does not zero: both are cleared before use. */
    struct vfs_ofd *o = (struct vfs_ofd *)kmalloc(sizeof *o);
    struct vfs_inode *fresh = (struct vfs_inode *)kmalloc(sizeof *fresh);
    if (!o || !fresh) {
        if (o) kfree(o);
        if (fresh) kfree(fresh);
        return -ENOMEM;
    }
    memset(o, 0, sizeof *o);
    memset(fresh, 0, sizeof *fresh);
    if (!mnt_lock_same(m, fs)) {
        kfree(o);
        kfree(fresh);
        return -EIO;
    }
    struct vfs_file vf;
    memset(&vf, 0, sizeof vf);
    int r = fs->open_version(m->ctx, path, id, &vf);
    if (r != 0) {
        mnt_unlock(m);
        kfree(o);
        kfree(fresh);
        return r;
    }
    vf.mnt = mnt;
    int keyed = fs->ident != 0;
    uint64_t key = keyed ? fs->ident(m->ctx, &vf) : 0;   /* SN4: vf.cookie */
    struct vfs_inode *ino = ino_bind(m, &vf, key, keyed, fresh);
    mnt_unlock(m);
    o->file = &ino->f;
    o->ino  = ino;
    o->off  = 0;
    o->refs = 1;
    *out = o;
    return 0;
}

int vfs_open_snap(cap_t cap, int mnt, const char *path, uint64_t id,
                  struct vfs_ofd **out) {
    char *b;
    int r = vfs_route(&mnt, &path, &b, DAC_R);
    if (r == 0) r = open_snap_r(cap, mnt, path, id, out);
    route_free(b);
    return r;
}

/* A3.7: COUNT, the filesystem reads the VFS made on f's mount; DISCARD, drop
 * every cached page of f's mount: f's unwritten data is lost, other files are written back first. */
long vfs_pcache_probe(int op, const struct vfs_file *f) {
    struct vfs_mount *m = mnt_get(f->mnt);
    if (!m)
        return -EBADF;
    if (op == VFS_PC_COUNT)
        return (long)__atomic_load_n(&g_pc_reads[f->mnt], __ATOMIC_RELAXED);
    if (op == VFS_PC_DIRTY) {                                /* A3.15        */
        if (!mnt_lock_live(m)) return -EIO;
        long n = 0;
        if (g_pc && m->fs->ident) {
            uint64_t ident = fkey(m, f);
            uint64_t fl = spin_lock_irqsave(&g_pc_lk);
            for (uint32_t i = 0; i < g_pc_cap; i++)
                if (g_pc[i].frame && g_pc[i].valid && g_pc[i].dirty &&
                    g_pc[i].mnt == f->mnt && g_pc[i].ident == ident)
                    n++;
            struct pc_ab *ab = pc_ab_find(f->mnt, ident);   /* A3.17 */
            if (ab && ab->len > ab->sent)     /* A3.19: [sent, len) only */
                n += (long)((ab->len + PC_PG - 1) / PC_PG - ab->sent / PC_PG);
            spin_unlock_irqrestore(&g_pc_lk, fl);
        }
        mnt_unlock(m);
        return n;
    }
    if (op == VFS_PC_RESV) {                                 /* A3.19        */
        if (!mnt_lock_live(m)) return -EIO;
        long n = -ENOENT;
        if (g_pc && m->fs->ident) {
            uint64_t ident = fkey(m, f);
            uint64_t fl = spin_lock_irqsave(&g_pc_lk);
            struct pc_ab *ab = pc_ab_find(f->mnt, ident);
            if (ab)
                n = (long)ab->resv;
            spin_unlock_irqrestore(&g_pc_lk, fl);
        }
        mnt_unlock(m);
        return n;
    }
    if (op == VFS_PC_FSKIND) {                               /* DDR-1213 P2b */
        const struct vfs_fs_ops *fs = mnt_fs(m);   /* DDR-1220 A1 item 2 */
        const char *n = fs ? fs->name : 0;
        return n && name_eq(n, "fat32") ? 1 : n && name_eq(n, "sfs") ? 2 : 0;
    }
    if (op == VFS_PC_NCWATCH) {                              /* P3.1 */
        if (!mnt_lock_live(m)) return -EIO;        /* DDR-1220 A1 item 3 */
        if (!nc_on(m) || !m->fs->ident) {
            mnt_unlock(m);
            return -ENOSYS;
        }
        g_nc_watch[f->mnt] = fkey(m, f);
        g_nc_looks[f->mnt] = 0;
        g_nc_hits[f->mnt] = 0;
        mnt_unlock(m);
        return 0;
    }
    if (op == VFS_PC_NCLOOK)
        return __atomic_load_n(&g_nc_looks[f->mnt], __ATOMIC_RELAXED);
    if (op == VFS_PC_NCHIT)
        return __atomic_load_n(&g_nc_hits[f->mnt], __ATOMIC_RELAXED);
    if (op == VFS_PC_E4CRASH) {                              /* DDR-1218 §3 */
        if (!probe_enabled("ext4w") && !probe_enabled("ext4w3") &&   /* A7 */
            !probe_enabled("ext4w4"))                                /* A8 */
            return -EPERM;
        ext4_arm_crash();
        return 0;
    }
    if (op == VFS_PC_E4EXT) {                                /* DDR-1218 A7 */
        if (!probe_enabled("ext4w") && !probe_enabled("ext4w3"))
            return -EPERM;
        if (!mnt_lock_live(m)) return -EIO;        /* DDR-1220 A2 item 2 */
        if (!m->fs->name || !name_eq(m->fs->name, "ext4")) {
            mnt_unlock(m);
            return -ENOSYS;
        }
        long n = ext4_probe_extents(m->ctx, f);
        mnt_unlock(m);
        return n;
    }
    if (op == VFS_PC_FREE) {
        if (!mnt_lock_live(m)) return -EIO;        /* DDR-1220 A2 item 2 */
        if (!m->fs->free_units) {
            mnt_unlock(m);
            return -ENOSYS;
        }
        long n = m->fs->free_units(m->ctx);
        mnt_unlock(m);
        return n;
    }
    if (op != VFS_PC_DISCARD)
        return -EINVAL;
    if (!mnt_lock_live(m)) return -EIO;
    if (g_pc && m->fs->ident) {
        /* DDR-1262 3.8: only f loses what it has not written. Other programs' files on this mount are written
         * back first; they did not ask for this. */
        uint64_t key = fkey(m, f);
        int r = pc_writeback_but(m, f->mnt, 1, &key);
        if (r) {
            mnt_unlock(m);
            return r;
        }
        pc_drop(f->mnt, 0, 0);
    }
    tc_drop_mount(f->mnt);                /* DDR-1189 A6.3 */
    mnt_unlock(m);
    return 0;
}

/* DDR-1213 P1: open file descriptions; P2b: vfs_open_desc makes them, bound
 * to their inode. A zeroed struct kmutex is an unlocked one. */

/* ---- DDR-1216 P1 (P1.1, P1.3, P1.5): advisory file locks ----------------
 *
 * flock (owner: the description) and POSIX record locks (owner: the process,
 * its tgid) on the P2b inode, kept apart: the two kinds never conflict. One
 * static pool of VFS_LK_MAX records and one of VFS_LK_WAITERS waiters, under
 * g_lk_lk, a leaf lock (nothing is taken under it; no inode reference is
 * taken or put under it, P1.5). Ranges are [start, end), end UINT64_MAX for
 * "to end of file". Advisory: read and write do not look at them. */
#define VFS_LK_MAX      256
#define VFS_LK_PER_PROC 32
#define VFS_LK_WAITERS  64

struct vfs_lock {
    struct vfs_inode *ino;               /* 0: free slot                   */
    uint64_t start, end;
    uint8_t  type;                       /* VFS_LK_SH / VFS_LK_EX          */
    uint8_t  kind;                       /* VFS_LK_FLOCK / VFS_LK_POSIX    */
    int      pid;                        /* POSIX owner (tgid)             */
    struct vfs_ofd *ofd;                 /* flock owner                    */
};
struct vfs_lkw {                         /* one sleeper and what it wants  */
    struct tcb *t;                       /* 0: free slot                   */
    volatile int done;
    struct vfs_inode *ino;
    uint64_t start, end;
    uint8_t  type, kind;
    int      pid;
    struct vfs_ofd *ofd;
};
static struct vfs_lock g_lk[VFS_LK_MAX];
static struct vfs_lkw  g_lkw[VFS_LK_WAITERS];
static spinlock_t g_lk_lk = SPINLOCK_INIT;

/* g_lk_lk held. Does record l block (kind, owner, [s, e), type) on ino? */
static int lk_conflicts(const struct vfs_lock *l, struct vfs_inode *ino,
                        uint8_t kind, int pid, const struct vfs_ofd *ofd,
                        uint64_t s, uint64_t e, uint8_t type) {
    if (l->ino != ino || l->kind != kind)
        return 0;
    if (kind == VFS_LK_POSIX ? l->pid == pid : l->ofd == ofd)
        return 0;                        /* one owner never blocks itself  */
    if (l->end <= s || e <= l->start)
        return 0;
    return l->type == VFS_LK_EX || type == VFS_LK_EX;   /* V18: return 1  */
}

static struct vfs_lock *lk_find_conflict(struct vfs_inode *ino, uint8_t kind,
                                         int pid, const struct vfs_ofd *ofd,
                                         uint64_t s, uint64_t e, uint8_t type) {
    for (int i = 0; i < VFS_LK_MAX; i++)
        if (lk_conflicts(&g_lk[i], ino, kind, pid, ofd, s, e, type))
            return &g_lk[i];
    return 0;
}

/* g_lk_lk held. Every sleeper rechecks (§2.4: every removal wakes all). */
static void lk_wake_all(void) {
    for (int i = 0; i < VFS_LK_WAITERS; i++)
        if (g_lkw[i].t && !g_lkw[i].done) {
            g_lkw[i].done = 1;
            sched_unblock(g_lkw[i].t);
        }
}

/* g_lk_lk held. Would `pid`, asking for (ino, [s, e), type), close a wait
 * cycle back to itself? P1.9.2: a breadth-first visit of "owner -> each of
 * its POSIX waiters -> the owner of every record blocking that waiter". The
 * queue starts with the owner of every record blocking the request. Each
 * owner is queued once and each waiter visited once, so the walk is bounded
 * without a step limit; every edge is live, so a cycle found is real. */
static int g_lk_dlq[VFS_LK_MAX];
static uint8_t g_lk_dlv[VFS_LK_WAITERS];

/* At most one owner per record, so the queue cannot overflow. */
static void lk_dl_push(int *n, int owner) {
    for (int i = 0; i < *n; i++)
        if (g_lk_dlq[i] == owner)
            return;
    if (*n < VFS_LK_MAX)
        g_lk_dlq[(*n)++] = owner;
}

/* Queue the owner of every POSIX record blocking (ino, pid, [s, e), type). */
static void lk_dl_blockers(int *n, struct vfs_inode *ino, int pid,
                           uint64_t s, uint64_t e, uint8_t type) {
    for (int i = 0; i < VFS_LK_MAX; i++)
        if (lk_conflicts(&g_lk[i], ino, VFS_LK_POSIX, pid, 0, s, e, type)) {
            lk_dl_push(n, g_lk[i].pid);
            /* V24e: break (only the first blocking record, the old walk) */
        }
}

static int lk_deadlock(int pid, struct vfs_inode *ino, uint64_t s, uint64_t e,
                       uint8_t type) {
    int n = 0;
    for (int i = 0; i < VFS_LK_WAITERS; i++)
        g_lk_dlv[i] = 0;
    lk_dl_blockers(&n, ino, pid, s, e, type);
    for (int h = 0; h < n; h++) {
        int owner = g_lk_dlq[h];
        if (owner == pid)
            return 1;
        for (int i = 0; i < VFS_LK_WAITERS; i++) {
            const struct vfs_lkw *w = &g_lkw[i];
            if (!w->t || g_lk_dlv[i] || w->kind != VFS_LK_POSIX || w->pid != owner)
                continue;
            g_lk_dlv[i] = 1;
            lk_dl_blockers(&n, w->ino, w->pid, w->start, w->end, w->type);
        }
    }
    return 0;
}

static int lk_count(int pid, struct vfs_inode *ino) {   /* POSIX, g_lk_lk held */
    int n = 0;
    for (int i = 0; i < VFS_LK_MAX; i++)
        if (g_lk[i].ino && g_lk[i].kind == VFS_LK_POSIX && g_lk[i].pid == pid &&
            (!ino || g_lk[i].ino == ino))
            n++;
    return n;
}

/* g_lk_lk held, no conflict. Apply a POSIX set or unlock (type 0) of
 * [s, e) for `pid` on `ino`: what the range overlaps is replaced, pieces
 * outside it stay, same-type neighbours merge. Built in a local list and
 * committed only when it fits (-ENOLCK otherwise, nothing changed). */
struct lk_piece { uint64_t start, end; uint8_t type; };
static int lk_posix_apply(int pid, struct vfs_inode *ino, uint64_t s, uint64_t e,
                          uint8_t type) {
    struct lk_piece p[VFS_LK_PER_PROC + 3];
    int np = 0, old = 0;
    for (int i = 0; i < VFS_LK_MAX; i++) {
        struct vfs_lock *l = &g_lk[i];
        if (!l->ino || l->ino != ino || l->kind != VFS_LK_POSIX || l->pid != pid)
            continue;
        old++;
        if (l->end <= s || e <= l->start) {               /* untouched      */
            p[np++] = (struct lk_piece){ l->start, l->end, l->type };
            continue;
        }
        /* V21: an unlock keeps no pieces (continue here when type == 0). */
        if (l->start < s)                                 /* left piece     */
            p[np++] = (struct lk_piece){ l->start, s, l->type };
        if (l->end > e)                                   /* right piece    */
            p[np++] = (struct lk_piece){ e, l->end, l->type };
    }
    if (type)
        p[np++] = (struct lk_piece){ s, e, type };
    /* Merge same-type pieces that touch or overlap. */
    for (int changed = 1; changed; ) {
        changed = 0;
        for (int a = 0; a < np && !changed; a++)
            for (int b = 0; b < np; b++) {
                if (a == b || p[a].type != p[b].type)
                    continue;
                if (p[a].end < p[b].start || p[b].end < p[a].start)
                    continue;
                if (p[b].start < p[a].start) p[a].start = p[b].start;
                if (p[b].end > p[a].end)     p[a].end = p[b].end;
                p[b] = p[--np];
                changed = 1;
                break;
            }
    }
    int others = lk_count(pid, 0) - old;
    if (others + np > VFS_LK_PER_PROC)
        return -ENOLCK;
    int freeslots = 0;
    for (int i = 0; i < VFS_LK_MAX; i++)
        if (!g_lk[i].ino)
            freeslots++;
    if (np > freeslots + old)
        return -ENOLCK;
    for (int i = 0; i < VFS_LK_MAX; i++) {
        struct vfs_lock *l = &g_lk[i];
        if (l->ino == ino && l->kind == VFS_LK_POSIX && l->pid == pid)
            l->ino = 0;
    }
    for (int i = 0, k = 0; k < np && i < VFS_LK_MAX; i++) {
        if (g_lk[i].ino)
            continue;
        g_lk[i] = (struct vfs_lock){ ino, p[k].start, p[k].end, p[k].type,
                                     VFS_LK_POSIX, pid, 0 };
        k++;
    }
    lk_wake_all();                       /* a shrink or unlock may unblock */
    return 0;
}

/* Set a lock, or (POSIX type 0 / flock unlock) remove one. `block`: sleep on
 * conflict (flock without LOCK_NB, F_SETLKW). For POSIX, *d is the change in
 * this process's records on ino (P1.5). */
static long lk_set(uint8_t kind, struct vfs_inode *ino, struct vfs_ofd *ofd, int pid,
                   uint64_t s, uint64_t e, uint8_t type, int block, int *d) {
    struct tcb *t = current_thread;
    struct vfs_lkw *w = 0;
    long r;
    int dd = 0;                          /* P1.10.1: this call's own records */
    uint64_t fl = spin_lock_irqsave(&g_lk_lk);
    if (kind == VFS_LK_FLOCK) {
        /* A conversion removes the old lock first, as Linux does. */
        for (int i = 0; i < VFS_LK_MAX; i++)
            if (g_lk[i].ino == ino && g_lk[i].kind == VFS_LK_FLOCK && g_lk[i].ofd == ofd) {
                g_lk[i].ino = 0;
                lk_wake_all();
            }
    }
    __atomic_store_n(&t->fx_lock, &g_lk_lk, __ATOMIC_SEQ_CST);
    for (;;) {
        struct vfs_lock *c = type ? lk_find_conflict(ino, kind, pid, ofd, s, e, type) : 0;
        if (!c) {
            if (kind == VFS_LK_POSIX) {
                /* P1.10.1: count around the apply, in this hold of g_lk_lk;
                 * a close by another thread while this call slept is its own. */
                int before = lk_count(pid, ino);
                r = lk_posix_apply(pid, ino, s, e, type);
                dd = lk_count(pid, ino) - before;
            } else if (!type) {
                r = 0;                   /* LOCK_UN: removed above         */
            } else {
                /* P1.10.2: a sharer of this description may have set a lock
                 * while this call slept; a grant leaves exactly one. */
                for (int i = 0; i < VFS_LK_MAX; i++)
                    if (g_lk[i].ino == ino && g_lk[i].kind == VFS_LK_FLOCK &&
                        g_lk[i].ofd == ofd) {
                        g_lk[i].ino = 0;
                        lk_wake_all();
                    }
                r = -ENOLCK;
                for (int i = 0; i < VFS_LK_MAX; i++)
                    if (!g_lk[i].ino) {
                        g_lk[i] = (struct vfs_lock){ ino, 0, UINT64_MAX, type,
                                                     VFS_LK_FLOCK, 0, ofd };
                        r = 0;
                        break;
                    }
            }
            break;
        }
        if (!block) { r = -EAGAIN; break; }
        if (kind == VFS_LK_POSIX && lk_deadlock(pid, ino, s, e, type)) { r = -EDEADLK; break; }   /* V22: 0 */
        if (signal_interruptible(t) || signal_kill_pending(t) ||
            signal_fatal_pending(t)) { r = -EINTR; break; }      /* V24: skip */
        if (!w) {
            for (int i = 0; i < VFS_LK_WAITERS; i++)
                if (!g_lkw[i].t) { w = &g_lkw[i]; break; }
            if (!w) { r = -ENOLCK; break; }
            *w = (struct vfs_lkw){ t, 0, ino, s, e, type, kind, pid, ofd };
        }
        w->done = 0;
        /* P1.1 item 2: 10 ticks is a backstop; a removal or a signal
         * (futex_kick through fx_lock) ends the sleep sooner. */
        sched_block_timeout(&g_lk_lk, &w->done, 10);
    }
    if (w)
        w->t = 0;
    __atomic_store_n(&t->fx_lock, (spinlock_t *)0, __ATOMIC_SEQ_CST);
    if (d)
        *d = dd;
    spin_unlock_irqrestore(&g_lk_lk, fl);
    return r;
}

static void ino_get_n(struct vfs_inode *ino, int n) {
    uint64_t fl = spin_lock_irqsave(&g_ino_lk);
    ino->refs += n;
    spin_unlock_irqrestore(&g_ino_lk, fl);
}

static struct vfs_inode *lk_ino(struct vfs_ofd *o) {
    return o && o->ino && o->ino->f.keyed ? o->ino : 0;
}

long vfs_flock(struct vfs_ofd *o, int op) {
    struct vfs_inode *ino = lk_ino(o);
    if (!ino)
        return -EINVAL;
    int nb = (op & VFS_LOCK_NB) != 0;
    op &= ~VFS_LOCK_NB;
    uint8_t type = op == VFS_LOCK_SH ? VFS_LK_SH : op == VFS_LOCK_EX ? VFS_LK_EX
                 : op == VFS_LOCK_UN ? 0 : 0xff;
    if (type == 0xff)
        return -EINVAL;
    return lk_set(VFS_LK_FLOCK, ino, o, 0, 0, UINT64_MAX, type, !nb, 0);
}

long vfs_posix_lock(struct vfs_ofd *o, int pid, uint64_t s, uint64_t e,
                    uint8_t type, int block) {
    struct vfs_inode *ino = lk_ino(o);
    if (!ino)
        return -EINVAL;
    /* P1.5: take 2 references before the lock (the most one call can add),
     * give back 2 - d after it. The caller holds the description, so it
     * holds the inode. V24d: no references at all. */
    ino_get_n(ino, 2);
    int d = 0;
    long r = lk_set(VFS_LK_POSIX, ino, 0, pid, s, e, type, block, &d);
    for (int i = 0; i < 2 - d; i++)
        vfs_inode_put(ino);
    return r;
}

long vfs_posix_getlk(struct vfs_ofd *o, int pid, uint64_t s, uint64_t e,
                     uint8_t type, struct vfs_lock_info *out) {
    struct vfs_inode *ino = lk_ino(o);
    if (!ino)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_lk_lk);
    struct vfs_lock *c = lk_find_conflict(ino, VFS_LK_POSIX, pid, 0, s, e, type);
    out->found = c != 0;
    if (c) {
        out->start = c->start;
        out->end = c->end;
        out->type = c->type;
        out->pid = c->pid;
    }
    spin_unlock_irqrestore(&g_lk_lk, fl);
    return 0;
}

/* Remove what matches; return how many POSIX records went, filling inos[]
 * (up to max) with their inodes. g_lk_lk taken here. */
static int lk_remove(int kind, int pid, struct vfs_inode *ino,
                     const struct vfs_ofd *ofd, struct vfs_inode **inos, int max) {
    int n = 0;
    uint64_t fl = spin_lock_irqsave(&g_lk_lk);
    for (int i = 0; i < VFS_LK_MAX; i++) {
        struct vfs_lock *l = &g_lk[i];
        if (!l->ino || l->kind != kind)
            continue;
        if (ino && l->ino != ino)
            continue;
        if (kind == VFS_LK_POSIX ? l->pid != pid : l->ofd != ofd)
            continue;
        if (kind == VFS_LK_POSIX) {
            if (n >= max)
                continue;                /* the caller loops for the rest */
            if (inos)
                inos[n] = l->ino;
            n++;
        }
        l->ino = 0;
    }
    lk_wake_all();
    spin_unlock_irqrestore(&g_lk_lk, fl);
    return n;
}

/* The POSIX close rule: any close by `pid` of an fd on ino ends all its
 * record locks there. Called before the description's own put. */
void vfs_lock_close(int pid, struct vfs_ofd *o) {
    struct vfs_inode *ino = lk_ino(o);
    if (!ino || !pid)
        return;
    int n = lk_remove(VFS_LK_POSIX, pid, ino, 0, 0, VFS_LK_MAX);
    for (int i = 0; i < n; i++)
        vfs_inode_put(ino);
}

/* P1.3: the process `pid` has ended; its records go, then their inodes'
 * references (a put may be an orphan's last). */
void vfs_lock_exit(int pid) {
    struct vfs_inode *inos[VFS_LK_PER_PROC];
    int n;
    do {
        n = lk_remove(VFS_LK_POSIX, pid, 0, 0, inos, VFS_LK_PER_PROC);
        for (int i = 0; i < n; i++)
            vfs_inode_put(inos[i]);
    } while (n == VFS_LK_PER_PROC);
}

/* P1.1 item 4: the inode's last put. Nothing should remain (P1.3); a record
 * that does would name freed memory, so it goes, loudly. */
static void lk_inode_gone(struct vfs_inode *ino) {
    int left = 0;
    uint64_t fl = spin_lock_irqsave(&g_lk_lk);
    for (int i = 0; i < VFS_LK_MAX; i++)
        if (g_lk[i].ino == ino) {
            g_lk[i].ino = 0;
            left++;
        }
    if (left)
        lk_wake_all();
    spin_unlock_irqrestore(&g_lk_lk, fl);
    if (left)
        kputs("[vfs] locks left on free\r\n");
}

void vfs_ofd_get(struct vfs_ofd *o) {
    __atomic_add_fetch(&o->refs, 1, __ATOMIC_RELAXED);
}

void vfs_ofd_put(struct vfs_ofd *o) {
    if (__atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        struct vfs_inode *ino = o->ino;
        lk_remove(VFS_LK_FLOCK, 0, ino, o, 0, 0);   /* DDR-1216: V19 skip */
        kfree(o);
        if (ino)
            vfs_inode_put(ino);           /* DDR-1213 P2b */
    }
}

void vfs_ofd_lock(struct vfs_ofd *o) {
    kmutex_lock(&o->lock);
    current_thread->ofd_held = o;
}

void vfs_ofd_unlock(struct vfs_ofd *o) {
    current_thread->ofd_held = 0;
    kmutex_unlock(&o->lock);
}

void vfs_ofd_exit_release(struct tcb *t) {
    struct vfs_ofd *o = (struct vfs_ofd *)t->ofd_held;
    t->ofd_held = 0;
    /* Only this thread can be the owner it compares against, so the unlocked
     * read is stable for that test (the same reasoning as the mm lock). */
    if (o && __atomic_load_n(&o->lock.owner, __ATOMIC_ACQUIRE) == t)
        kmutex_unlock(&o->lock);
}
