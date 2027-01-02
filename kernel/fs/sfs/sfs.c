/* kernel/fs/sfs/sfs.c — SOVEREIGN Filesystem (SFS).
 *
 * Slice 4d: format / mount / empty root.
 * Slice 4e: inode-based copy-on-write B+ tree — create, lookup, open, readdir.
 *   Inserts never mutate a live node: the path from the affected leaf to the
 *   root is rebuilt into freshly allocated blocks (split on overflow) and the
 *   new root is published by writing the superblock (single-block commit). On a
 *   crash before that write, the old superblock still names the old root, so the
 *   uncommitted blocks are simply forgotten (journal hardening lands in 4g).
 * File data extents (read/write) are slice 4f — they remain stubs here.
 */
#include "sfs.h"
#include "kreloc.h"            /* DDR-1179 A4.4: kaslr_unslide for printed code addresses */
#include "errno.h"      /* DDR-891: distinct create failure codes, not bare -1 */
#include "lz4.h"
#include "vfs.h"
#include "blk.h"
#include "pmm.h"
#include "kheap.h"
#include "console.h"
#include "string.h"

_Static_assert(sizeof(struct sfs_superblock) == SFS_BLOCK_SIZE, "sfs superblock != 4096");
_Static_assert(sizeof(struct sfs_node)       == SFS_BLOCK_SIZE, "sfs node != 4096");
_Static_assert(sizeof(struct sfs_inode)      == SFS_BLOCK_SIZE, "sfs inode != 4096");
_Static_assert(sizeof(struct sfs_leaf_slot)  == 272,            "sfs leaf slot != 272");

/* Logical commit-record journal (ADR-018 slice 4g). SFS is copy-on-write, so a
 * transaction's new blocks are already written out of place; the journal only
 * needs to make the *root swap* crash-atomic. txn_commit writes this record
 * (CRC-protected) before the superblock; if the superblock write does not land,
 * mount sees journal.txn_id > superblock.generation and replays it. */
#define SFS_JOURNAL_MAGIC 0x534a4e31u   /* "SJN1" */
struct sfs_journal_rec {
    uint32_t magic;
    uint32_t crc32;                     /* CRC32 over the 40 bytes that follow  */
    uint64_t txn_id;                    /* generation this commit publishes     */
    uint64_t root_btree;
    uint64_t next_free;
    uint64_t next_inode;
    uint64_t free_block_count;
    /* DDR-1213 P2 amendments A and B: a second area with its own magic and
     * CRC. The first CRC's 40-byte span is unchanged, so a kernel from before
     * P2 still replays this record's root, and this kernel replays a record
     * from before P2 (zeros here: no second area) as before. */
    uint32_t ext_magic;
    uint32_t ext_crc32;                 /* CRC32 over the SFS_JOURNAL_EXT_LEN bytes that follow */
    uint64_t free_list_blk;             /* the free-list block this commit publishes */
    uint32_t orphan_count;              /* P2c fills it; P2a always writes 0     */
    uint32_t ext_pad;
    uint64_t orphans[SFS_MAX_ORPHANS];
    uint8_t  reserved[SFS_BLOCK_SIZE - 48 - 8 - 272];
};
#define SFS_JOURNAL_EXT_MAGIC 0x31584a53u   /* "SJX1" */
#define SFS_JOURNAL_EXT_LEN   272u
_Static_assert(__builtin_offsetof(struct sfs_journal_rec, reserved) ==
               48 + 8 + SFS_JOURNAL_EXT_LEN, "sfs journal second area");
_Static_assert(sizeof(struct sfs_journal_rec) == SFS_BLOCK_SIZE, "sfs journal != 4096");

static uint32_t sfs_crc32(const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
    return ~crc;
}

struct sfs_ctx {
    struct blk_device *bd;
    uint64_t total_blocks;
    uint64_t root_btree;
    uint64_t next_free;
    uint64_t next_inode;
    uint64_t generation;
    uint64_t txn_log_start;            /* journal block                         */
    uint32_t features;                 /* SFS_FEAT_* (DDR-1217 P1: XEXT)        */
    uint64_t runs_queued;              /* DDR-1217 P1: free_run calls that queued */
    int      in_txn;                   /* transaction open: defer superblock     */
    uint64_t saved_root;               /* rollback point for txn_abort           */
    uint64_t saved_next_free;
    uint64_t saved_next_inode;
    uint32_t snapshot_count;
    struct sfs_snap snapshots[SFS_MAX_SNAPSHOTS];
    /* DDR-762-v2: in-memory free-EXTENT-RUN list (within-a-boot reclamation). SFS
     * extents need CONTIGUOUS blocks, so reclamation tracks free RUNS
     * ([start,count]), not individual blocks. A run enters only when
     * snapshot_count==0 (no snapshot can reference it), so reused blocks are never
     * snapshot-referenced. Overflow leaks (bounded). First-fit + split; exact-size
     * reuse is fragmentation-free for uniform files. */
    struct { uint64_t start; uint32_t count; } free_runs[256];
    uint32_t free_run_count;
    uint64_t free_list_blk;            /* DDR-889: on-disk free list block */
    /* DDR-1213 P2a: the other free-list block. The next save writes it, so
     * the block the published superblock names is never overwritten. */
    uint64_t free_list_alt;
    /* DDR-1213 P2a: runs freed since the last published commit. They join
     * free_runs only once a superblock naming a root without them is on
     * disk; until then the published root may still use them. */
    struct { uint64_t start; uint32_t count; } pending_runs[256];
    uint32_t pending_run_count;
    /* DDR-1213 P2a: a publication step failed. Set once, cleared only by a
     * new mount: every later change on this mount returns -EIO. */
    int      failed;
    /* DDR-1263: the first error since the last commit or undo: -ENOSPC, a block behind the end was
     * asked for, or -EIO, a write failed. While it is set nothing is written and nothing committed. */
    int      err;
    /* DDR-1213 P2a.2: the root and counters a superblock (or a replayed
     * journal record) on disk names. A failed publication restores them, so
     * a failed mount serves only state that is on disk. */
    uint64_t pub_root;
    uint64_t pub_next_free;
    uint64_t pub_next_inode;
    /* DDR-1213 P2c.1: the orphan list (inodes unlinked while open). The
     * current list; the one the disk names (restored with the root when a
     * publication fails); the one at txn_begin (restored by an abort). */
    uint32_t orphan_count;
    uint64_t orphans[SFS_MAX_ORPHANS];
    uint32_t pub_orphan_count;
    uint64_t pub_orphans[SFS_MAX_ORPHANS];
    uint32_t saved_orphan_count;
    uint64_t saved_orphans[SFS_MAX_ORPHANS];
    int      orphan_full_said;
    uint8_t  bad_why;                  /* DDR-1246: the last node refused, 0 none */
    uint8_t  bad_said;
};

/* DDR-1213 P2c.1: copy an orphan list. */
static void orphans_copy(uint64_t *dst, uint32_t *dn, const uint64_t *src, uint32_t sn) {
    if (sn > SFS_MAX_ORPHANS)
        sn = 0;                                 /* not a list this code wrote */
    for (uint32_t i = 0; i < sn; i++)
        dst[i] = src[i];
    *dn = sn;
}

/* ---- block I/O (one 4 KiB block = 8 sectors; buffers are PMM pages) ------- */
/* Bare device I/O, usable before a ctx exists (mount/format). */
/* DDR-953 instrument — name the caller that reached a freed sfs_ctx.
 *
 * The captured panic (CI 32086772141) was a #PF in rd_block_bd with
 * bd == SFS_MAGIC (0x53465331) and CR2 == bd + 0x10, the bd->read slot.
 * struct sfs_ctx begins with `bd` at offset 0, so c->bd is *(uint64_t*)c:
 * a stale sfs_ctx* was aliasing a buffer that held a superblock.
 *
 * WHY NOT POISON-ON-FREE. The obvious instrument is to poison the ctx in
 * sfs_umount before kfree. It would NOT have caught this crash: bd held
 * SFS_MAGIC, which means the chunk had already been REALLOCATED and
 * overwritten with superblock bytes, so any poison written at free time was
 * overwritten too. Poison only catches a dereference that happens BEFORE
 * reuse — a strict subset, and not the case on record. (KHEAP_DEBUG already
 * provides free-poisoning for that subset.)
 *
 * What the capture is missing is not WHAT was corrupt — that is settled — but
 * WHICH caller held the dead pointer. So the check goes at the dereference and
 * reports its return address; sym_at.py turns that into a function name.
 *
 * The validity test is EXACT, not a heuristic: a live bd is by construction one
 * of the registered block devices, so it is compared against that list rather
 * than against an address range. blk_count() is bounded by VBLK_MAX (4).
 *
 * On detection this prints and RETURNS, letting the natural fault proceed, so
 * the existing register dump is preserved intact and behaviour on a valid
 * pointer is bit-identical. It reports; it does not recover. */
static int sfs_bd_is_registered(const struct blk_device *bd) {
    if ((uint64_t)(uintptr_t)bd < 0x1000ull)
        return 0;
    for (unsigned i = 0; i < blk_count(); i++)
        if ((const struct blk_device *)blk_get(i) == bd)
            return 1;
    return 0;
}

static void sfs_bd_guard(const struct blk_device *bd, uint64_t blk,
                         const char *op, void *ret) {
    if (sfs_bd_is_registered(bd))
        return;
    kputs("[sfs-uaf] STALE CTX op="); kputs(op);
    kputs(" bd=");     kputhex((uint64_t)(uintptr_t)bd);
    kputs(" blk=");    kputdec(blk);
    kputs(" caller="); kputhex(kaslr_unslide((uint64_t)(uintptr_t)ret));
    if ((uint64_t)(uintptr_t)bd == SFS_MAGIC)
        kputs(" note=bd-holds-SFS_MAGIC-ctx-aliases-a-superblock");
    kputs("\r\n");
}

static void rd_block_bd(struct blk_device *bd, uint64_t blk, void *buf) {
    sfs_bd_guard(bd, blk, "read", __builtin_return_address(0));
    bd->read(bd, blk * SFS_SECTORS_PER_BLOCK, buf, SFS_SECTORS_PER_BLOCK);
}
static int wr_block_bd(struct blk_device *bd, uint64_t blk, const void *buf) {
    sfs_bd_guard(bd, blk, "write", __builtin_return_address(0));
    return bd->write(bd, blk * SFS_SECTORS_PER_BLOCK, buf, SFS_SECTORS_PER_BLOCK);
}
static void rd_block(struct sfs_ctx *c, uint64_t blk, void *buf) {
    sfs_bd_guard(c->bd, blk, "read-ctx", __builtin_return_address(0));
    rd_block_bd(c->bd, blk, buf);
}
/* DDR-1213 P3.5: the lookup chain's read, with the device's result (0 on
 * success). A failed read leaves buf as it was. */
static int rd_block_chk(struct sfs_ctx *c, uint64_t blk, void *buf) {
    sfs_bd_guard(c->bd, blk, "read-ctx", __builtin_return_address(0));
    return c->bd->read(c->bd, blk * SFS_SECTORS_PER_BLOCK, buf, SFS_SECTORS_PER_BLOCK);
}
/* DDR-1263: 0, or the operation's error, which the first failed write sets. The callers that write
 * data and tree nodes need not look: bt_insert and sfs_commit do. */
static int wr_block(struct sfs_ctx *c, uint64_t blk, const void *buf) {
    sfs_bd_guard(c->bd, blk, "write-ctx", __builtin_return_address(0));
    if (!c->err && (blk >= c->total_blocks || wr_block_bd(c->bd, blk, buf) != 0))
        c->err = -EIO;                          /* DDR-1263; EF2: not kept */
    return c->err;
}

/* DDR-1270: a run that may be reused lies behind the superblock and before next_free, and does not
 * contain the journal. The numbers come from the disk. Blocks 1 and 2, the first root and its
 * inode, move like any other. */
#define SFS_LOG_BLOCK 3u                /* every volume ever made has it there */
static int sfs_run_ok(const struct sfs_ctx *c, uint64_t start, uint32_t count) {
    return start != 0 && count != 0 && start < c->next_free && count <= c->next_free - start &&
           (start > SFS_LOG_BLOCK || start + count <= SFS_LOG_BLOCK);
}

/* DDR-762-v2: reclaim a CONTIGUOUS run [start,count) for reuse — ONLY when no
 * snapshot exists (a snapshot could reference it) and the list has room; else it
 * leaks (bounded) rather than risk a snapshot referencing reused blocks. No
 * coalescing (correctness doesn't need it; exact-size reuse is fragmentation-free). */
/* DDR-1213 P2a: the run goes to pending_runs, never straight to free_runs.
 * Until a superblock naming a root without it is on disk, the published root
 * (or, in a transaction, the root an abort restores) may still use it, so
 * handing it to alloc_run now would let a later write overwrite live data. */
static void free_run(struct sfs_ctx *c, uint64_t start, uint32_t count) {
    if (!sfs_run_ok(c, start, count) || c->snapshot_count != 0)   /* VC6 */
        return;
    if (c->pending_run_count < (uint32_t)(sizeof c->pending_runs / sizeof c->pending_runs[0])) {
        c->pending_runs[c->pending_run_count].start = start;
        c->pending_runs[c->pending_run_count].count = count;
        c->pending_run_count++;
        c->runs_queued++;                      /* DDR-1217 P1: the self-test's count */
    }
}

/* DDR-1213 P2a: called only after the superblock write succeeded. A full
 * free_runs leaks the rest (bounded), the policy free_run always had. */
static void sfs_pending_publish(struct sfs_ctx *c) {
    for (uint32_t i = 0; i < c->pending_run_count; i++) {
        if (c->free_run_count >= (uint32_t)(sizeof c->free_runs / sizeof c->free_runs[0]))
            break;
        c->free_runs[c->free_run_count].start = c->pending_runs[i].start;
        c->free_runs[c->free_run_count].count = c->pending_runs[i].count;
        c->free_run_count++;
    }
    c->pending_run_count = 0;
}

/* Allocate `n` CONTIGUOUS blocks: first-fit a reclaimed run (splitting it), else
 * bump the high water. The returned start begins a run of exactly `n` blocks. */
static uint64_t alloc_run(struct sfs_ctx *c, uint32_t n) {
    /* EXACT-fit, never split. Splitting a larger run for a smaller request lets
     * single-block (inode/B+tree) allocations nibble a freed extent run before
     * the next extent write can reuse it whole — reuse then fails and next_free
     * bumps anyway. Exact-fit keeps a freed 16-block extent run intact for the
     * next 16-block write (uniform files reuse perfectly); a non-matching size
     * simply bumps (bounded leak) rather than fragment. */
    for (uint32_t i = 0; i < c->free_run_count; i++) {
        if (c->free_runs[i].count == n) {
            uint64_t start = c->free_runs[i].start;
            c->free_runs[i] = c->free_runs[--c->free_run_count];   /* swap-remove */
            return start;
        }
    }
    if (c->next_free > c->total_blocks || n > c->total_blocks - c->next_free) {   /* DDR-1263; EF1 */
        if (!c->err)
            c->err = -ENOSPC;
        return c->total_blocks;                 /* a block that wr_block refuses */
    }
    uint64_t start = c->next_free;
    c->next_free += n;
    return start;
}

/* Single-block allocator (inode blocks, B+tree nodes) — a run of 1. */
static uint64_t alloc_block(struct sfs_ctx *c) {
    return alloc_run(c, 1);
}

/* Smallest buddy order whose allocation holds `bytes`. */
/* DDR-1217 §2.10 E: 64-bit, so a length near 4 GiB cannot wrap to order 0. An
 * order above PMM_MAX_ORDER makes pmm_alloc_pages fail, never a small buffer. */
static unsigned order_for(uint64_t bytes) {
    uint64_t pages = (bytes + SFS_BLOCK_SIZE - 1) / SFS_BLOCK_SIZE;
    unsigned order = 0;
    while (order < 63 && (1ull << order) < pages) order++;
    return order;
}

/* DDR-1143 §10.2: a write barrier. Everything acknowledged before it is durable
 * before anything issued after it. DDR-1213 P2a: it returns the device's
 * result, and the publication path stops on a failure. Counted so a gate and
 * the cost measurement have a denominator (NON-NEGOTIABLE 17). */
static volatile uint64_t g_sfs_barriers;
uint64_t sfs_barrier_count(void) {
    return __atomic_load_n(&g_sfs_barriers, __ATOMIC_RELAXED);
}
static int sfs_barrier_bd(struct blk_device *bd) {
    __atomic_add_fetch(&g_sfs_barriers, 1, __ATOMIC_RELAXED);
    if (bd->flush)
        return bd->flush(bd);
    return 0;
}
static int sfs_barrier(struct sfs_ctx *c) {
    return sfs_barrier_bd(c->bd);
}

/* Write the superblock from the current in-memory state (the commit point),
 * bumping the generation. DDR-1213 P2a: it no longer saves the free list. It
 * publishes the names the one save of this commit left in c->free_list_blk
 * and c->free_list_alt; a second save here would write the other block and
 * swap the names back, so the superblock would name the old list while the
 * journal names the new one. Returns 0, or -EIO with c->failed set. */
static int sfs_write_super(struct sfs_ctx *c) {
    uint64_t page = pmm_alloc_page();
    if (!page) {
        c->failed = 1;
        return -EIO;
    }
    struct sfs_superblock *sb = (struct sfs_superblock *)(uintptr_t)page;
    memset(sb, 0, SFS_BLOCK_SIZE);
    sb->magic            = SFS_MAGIC;
    sb->version          = SFS_VERSION;
    sb->block_size       = SFS_BLOCK_SIZE;
    sb->total_blocks     = c->total_blocks;
    sb->root_btree       = c->root_btree;
    sb->generation       = ++c->generation;
    sb->next_free_block  = c->next_free;
    sb->next_inode       = c->next_inode;
    sb->txn_log_start    = c->txn_log_start;
    sb->txn_log_blocks   = 1;
    sb->features         = c->features;     /* DDR-1217 P1 */
    sb->free_block_count = (c->total_blocks > c->next_free)
                         ? (c->total_blocks - c->next_free) : 0;
    /* DDR-889: the list was saved BEFORE this write (sfs_publish); the
     * superblock is the commit point, so it records where the list went. */
    sb->free_extent_tree = c->free_list_blk;
    sb->free_list_alt    = c->free_list_alt;     /* DDR-1213 P2a */
    orphans_copy(sb->orphans, &sb->orphan_count,  /* DDR-1213 P2c.1 */
                 c->orphans, c->orphan_count);
    sb->snapshot_count   = c->snapshot_count;
    for (uint32_t i = 0; i < SFS_MAX_SNAPSHOTS; i++)
        sb->snapshots[i] = c->snapshots[i];
    /* DDR-1143 §10.2: every block the superblock is about to name -- data,
     * B+tree, the free list -- must be durable BEFORE the commit point, or a
     * power cut can leave a superblock pointing at blocks the disk never got. */
    int rc = sfs_barrier(c);
    if (rc == 0)
        rc = wr_block(c, 0, sb);
    /* ...and the commit point itself durable before the caller proceeds. */
    if (rc == 0)
        rc = sfs_barrier(c);
    pmm_free_page(page);
    if (rc != 0) {
        c->failed = 1;
        return -EIO;
    }
    return 0;
}

/* ---- DDR-889 (item 31): the free list ON DISK -----------------------------
 *
 * c->free_runs[] was in-memory only, so every reclaimed run was lost at unmount
 * and the volume leaked blocks across a remount — next_free bumped forever even
 * on a filesystem that was mostly free space. The superblock already reserved
 * `free_extent_tree` as a root pointer for exactly this.
 *
 * ON-DISK SHAPE: one block holding {count, runs[]}. Not a B+tree despite the
 * field name. The in-memory model is a bounded 256-entry array with exact-fit
 * and no coalescing (DDR-762-v2), and a tree would be a second structure with
 * different semantics to keep in step with it. 256 runs x 16 bytes = 4 KiB, so
 * the whole list fits one block by construction — the same bound, persisted.
 *
 * The block is allocated ONCE and reused in place. Allocating a fresh one each
 * sync would consume a block per commit, which is a leak dressed up as an
 * allocation.
 *
 * DDR-1213 P2a: TWO blocks, used in turn, like the root. Writing the one block
 * in place paired a crash between the list write and the superblock write
 * with the wrong list: the old root with the new list (which holds runs the
 * old root still uses), or a replayed root with the old list (which holds runs
 * the transaction allocated). Now the save writes the block the published
 * superblock does NOT name, and the superblock (or the journal record) that
 * names it is written after. Both blocks are allocated once, so a save still
 * consumes no block.
 */

struct sfs_freelist_disk {
    uint32_t magic;
    uint32_t count;
    uint64_t reserved;
    struct { uint64_t start; uint32_t count; uint32_t pad; } runs[254];
};
_Static_assert(sizeof(struct sfs_freelist_disk) <= SFS_BLOCK_SIZE,
               "the free list must fit one block");

/* Returns 0, or -EIO with c->failed set; on failure nothing is renamed, so
 * the in-memory names still match the published superblock. */
static int sfs_freelist_save(struct sfs_ctx *c) {
    /* A snapshot may reference any block, so free_run() already refuses to
     * reclaim while one exists. Persisting an empty list in that state is
     * correct and keeps the on-disk root valid.
     *
     * Both blocks are allocated here, once, and BEFORE the list is built:
     * alloc_block takes only from free_runs, never from pending_runs, so it
     * cannot take a block the published root still uses. */
    uint64_t was = c->free_list_blk, was_alt = c->free_list_alt;
    if (!c->free_list_blk)
        c->free_list_blk = alloc_block(c);
    if (!c->free_list_alt)
        c->free_list_alt = alloc_block(c);
    if (c->err) {                               /* DDR-1263: full, and nothing is written yet */
        c->free_list_blk = was;
        c->free_list_alt = was_alt;
        return c->err;
    }
    if (!c->free_list_blk || !c->free_list_alt) {
        c->failed = 1;
        return -EIO;
    }
    uint64_t page = pmm_alloc_page();
    if (!page) {
        c->failed = 1;
        return -EIO;
    }
    struct sfs_freelist_disk *fl = (struct sfs_freelist_disk *)(uintptr_t)page;
    memset(fl, 0, SFS_BLOCK_SIZE);
    fl->magic = SFS_FREELIST_MAGIC;
    /* The list this commit publishes: what is free now, plus the runs freed
     * since the last commit (the new root no longer uses them). The in-memory
     * lists are left as they are; the pending runs join free_runs only after
     * the superblock write succeeds (sfs_pending_publish). */
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->free_run_count && n < 254; i++, n++) {
        fl->runs[n].start = c->free_runs[i].start;
        fl->runs[n].count = c->free_runs[i].count;
    }
    for (uint32_t i = 0; i < c->pending_run_count && n < 254; i++, n++) {
        fl->runs[n].start = c->pending_runs[i].start;
        fl->runs[n].count = c->pending_runs[i].count;
    }
    fl->count = n;                              /* the block's own bound: 254 */
    int rc = wr_block(c, c->free_list_alt, fl); /* never the published block */
    pmm_free_page(page);
    if (rc != 0) {
        c->failed = 1;
        return -EIO;
    }
    uint64_t t = c->free_list_blk;              /* publish-to-be: swap names */
    c->free_list_blk = c->free_list_alt;
    c->free_list_alt = t;
    return 0;
}

static void sfs_freelist_load(struct sfs_ctx *c, uint64_t blk) {
    c->free_list_blk  = sfs_run_ok(c, blk, 1) ? blk : 0;    /* DDR-1270: it is written later */
    c->free_run_count = 0;
    if (!c->free_list_blk)
        return;
    uint64_t page = pmm_alloc_page();
    if (!page)
        return;
    struct sfs_freelist_disk *fl = (struct sfs_freelist_disk *)(uintptr_t)page;
    rd_block(c, blk, fl);
    /* REJECT a list that does not identify itself. Loading whatever bytes are
     * at that block would hand the allocator arbitrary "free" runs and then
     * write real data over live blocks — silent cross-file corruption. An
     * unrecognised list is dropped: blocks leak, which is bounded and safe. */
    if (fl->magic == SFS_FREELIST_MAGIC && fl->count <= 254) {
        for (uint32_t i = 0; i < fl->count; i++) {
            /* Each run must lie inside the volume and below the high water, or
             * it is not a block this filesystem ever allocated. */
            if (!sfs_run_ok(c, fl->runs[i].start, fl->runs[i].count))   /* DDR-1270; VC5 */
                continue;
            c->free_runs[c->free_run_count].start = fl->runs[i].start;
            c->free_runs[c->free_run_count].count = fl->runs[i].count;
            c->free_run_count++;
        }
    }
    pmm_free_page(page);
}

static int sfs_journal_write(struct sfs_ctx *c);

/* DDR-1213 P2a: crash points for the self-test only (sfs_selftest_journal).
 * Every real caller passes SFS_CRASH_NONE. */
#define SFS_CRASH_NONE          0
#define SFS_CRASH_AFTER_SAVE    1   /* the list saved, no superblock */
#define SFS_CRASH_AFTER_JOURNAL 2   /* the list and journal written, no superblock */

/* DDR-1213 P2a: the one publication path. The list is saved exactly once per
 * commit; the journal (a transaction commit) follows it; the superblock comes
 * last. Any failed step returns -EIO with c->failed set, and nothing after it
 * runs. The pending runs become reusable only after the superblock write. */
/* DDR-1213 P2a.2: a failed publication puts the mount back on the last
 * published root and counters. The B-tree is copy-on-write, so this is the
 * restore sfs_txn_abort makes. The pending runs are dropped (a leak, never a
 * reuse): the restored root may use them. */
static int sfs_publish_failed(struct sfs_ctx *c) {
    c->root_btree = c->pub_root;
    c->next_free  = c->pub_next_free;
    c->next_inode = c->pub_next_inode;
    c->pending_run_count = 0;
    orphans_copy(c->orphans, &c->orphan_count,    /* DDR-1213 P2c.1 */
                 c->pub_orphans, c->pub_orphan_count);
    int e = c->err ? c->err : -EIO;               /* DDR-1263 */
    c->err = 0;
    return e;
}

static int sfs_publish(struct sfs_ctx *c, int journal, int crash) {
    if (c->failed || c->err)
        return sfs_publish_failed(c);
    if (sfs_freelist_save(c) != 0)
        return sfs_publish_failed(c);
    if (crash == SFS_CRASH_AFTER_SAVE)
        return 0;
    if (journal) {
        if (sfs_journal_write(c) != 0)
            return sfs_publish_failed(c);
        if (crash == SFS_CRASH_AFTER_JOURNAL)
            return 0;
    }
    if (sfs_write_super(c) != 0)
        return sfs_publish_failed(c);
    c->pub_root       = c->root_btree;
    c->pub_next_free  = c->next_free;
    c->pub_next_inode = c->next_inode;
    orphans_copy(c->pub_orphans, &c->pub_orphan_count,   /* DDR-1213 P2c.1 */
                 c->orphans, c->orphan_count);
    sfs_pending_publish(c);
    return 0;
}

/* Per-operation commit. Inside a transaction the superblock write is deferred to
 * txn_commit, so a sequence of operations publishes atomically. */
static int sfs_commit(struct sfs_ctx *c) {
    if (c->failed)
        return -EIO;
    if (c->err)                                  /* DDR-1263: inside a transaction too */
        return c->err;
    if (c->in_txn)
        return 0;
    return sfs_publish(c, 0, SFS_CRASH_NONE);
}

/* DDR-1263: what an operation changes in memory before its commit. The tree is copy-on-write, so
 * putting these back undoes the operation, in a transaction as well as alone. */
struct sfs_op {
    uint64_t root, next_free, next_inode;
    uint32_t features, pending, orphan_count;
    uint64_t orphans[SFS_MAX_ORPHANS];
};

static void sfs_op_begin(const struct sfs_ctx *c, struct sfs_op *o) {
    o->root       = c->root_btree;
    o->next_free  = c->next_free;
    o->next_inode = c->next_inode;
    o->features   = c->features;
    o->pending    = c->pending_run_count;
    orphans_copy(o->orphans, &o->orphan_count, c->orphans, c->orphan_count);
}

/* Undo. Returns the operation's own error, or `r` if it has none. */
static int sfs_op_fail(struct sfs_ctx *c, const struct sfs_op *o, int r) {
    c->root_btree = o->root;                    /* EF4 */
    c->next_free  = o->next_free;
    c->next_inode = o->next_inode;
    c->features   = o->features;
    if (c->pending_run_count > o->pending)      /* a failed publication has dropped them */
        c->pending_run_count = o->pending;
    orphans_copy(c->orphans, &c->orphan_count, o->orphans, o->orphan_count);
    if (c->err)
        r = c->err;
    c->err = 0;                                 /* EF5 */
    return r;
}

/* The end of every operation: r < 0 undoes it, anything else commits it and is returned. */
static int sfs_op_end(struct sfs_ctx *c, const struct sfs_op *o, int r) {
    int e = r < 0 ? r : sfs_commit(c);
    return e == 0 ? r : sfs_op_fail(c, o, e);
}

/* Write the journal commit record (the intended new root + counters) ahead of
 * the superblock. Returns 0, or -EIO with c->failed set. */
static int sfs_journal_write(struct sfs_ctx *c) {
    uint64_t page = pmm_alloc_page();
    if (!page) {
        c->failed = 1;
        return -EIO;
    }
    struct sfs_journal_rec *j = (struct sfs_journal_rec *)(uintptr_t)page;
    memset(j, 0, SFS_BLOCK_SIZE);
    j->magic            = SFS_JOURNAL_MAGIC;
    j->txn_id           = c->generation + 1;     /* generation this commit gets */
    j->root_btree       = c->root_btree;
    j->next_free        = c->next_free;
    j->next_inode       = c->next_inode;
    j->free_block_count = (c->total_blocks > c->next_free)
                        ? (c->total_blocks - c->next_free) : 0;
    j->crc32            = sfs_crc32((const uint8_t *)j + 8, 40);
    /* DDR-1213 P2a: the second area names the list this commit saved. */
    j->ext_magic        = SFS_JOURNAL_EXT_MAGIC;
    j->free_list_blk    = c->free_list_blk;
    orphans_copy(j->orphans, &j->orphan_count,   /* DDR-1213 P2c.1 */
                 c->orphans, c->orphan_count);
    j->ext_crc32        = sfs_crc32((const uint8_t *)j + 56, SFS_JOURNAL_EXT_LEN);
    /* DDR-1143 §10.2: the transaction's CoW blocks must be durable before the
     * record that names them, or replay can install a root over missing blocks.
     * The barrier also makes the list block durable before the record names it. */
    int rc = sfs_barrier(c);
    if (rc == 0)
        rc = wr_block(c, c->txn_log_start, j);
    pmm_free_page(page);
    if (rc != 0) {
        c->failed = 1;
        return -EIO;
    }
    return 0;
}

static int sfs_txn_begin(void *ctx) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    if (c->in_txn)
        return -1;
    c->saved_root       = c->root_btree;
    c->saved_next_free  = c->next_free;
    c->saved_next_inode = c->next_inode;
    orphans_copy(c->saved_orphans, &c->saved_orphan_count,   /* DDR-1213 P2c.1 */
                 c->orphans, c->orphan_count);
    c->in_txn = 1;
    return 0;
}

static int sfs_txn_commit(void *ctx) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (!c->in_txn)
        return -1;
    c->in_txn = 0;
    /* save the list, write-ahead the journal, then publish (the checkpoint) */
    return sfs_publish(c, 1, SFS_CRASH_NONE);
}

static int sfs_txn_abort(void *ctx) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (!c->in_txn)
        return -1;
    c->root_btree = c->saved_root; /* discard uncommitted CoW blocks (forgotten) */
    c->next_free  = c->saved_next_free;
    c->next_inode = c->saved_next_inode;
    c->pending_run_count = 0;       /* DDR-1213 P2a: the restored root uses them */
    orphans_copy(c->orphans, &c->orphan_count,   /* DDR-1213 P2c.1 */
                 c->saved_orphans, c->saved_orphan_count);
    c->in_txn = 0;
    return 0;                       /* superblock untouched: nothing persisted   */
}

/* Live SFS contexts (mounted, not yet umounted). Diagnostic only — see the
 * `live=` comment at the mount site. */
static int g_sfs_live;

static void sfs_umount(void *ctx) {
    /* DDR-953 STEP 1-A: record every ctx death so the stale pointer seen by
     * sfs_bd_guard can be matched against the ctx that was freed, and by whom.
     * Paired with the [sfs] mount line below. Diagnostic only. */
    kputs("[sfs] umount ctx="); kputhex((uint64_t)(uintptr_t)ctx);
    kputs(" caller="); kputhex(kaslr_unslide((uint64_t)(uintptr_t)__builtin_return_address(0)));
    kputs(" live="); kputdec((uint64_t)__atomic_sub_fetch(&g_sfs_live, 1, __ATOMIC_SEQ_CST));
    kputs("\r\n");
    kfree(ctx);
}

/* ---- copy-on-write B+ tree ----------------------------------------------- */

struct ins_res {
    int      split;        /* 0: single new block in `left`; 1: split        */
    uint64_t left;         /* new (left) block                               */
    uint64_t sep;          /* split: separator key promoted to parent        */
    uint64_t right;        /* split: new right block                         */
};

/* DDR-1246: every node is read here. `lo` and `last` are the first and the last
 * key the node above gives this one: with the strict order it means that no
 * block can be reached twice, so every walk ends. 0, or -EIO. */
#define SFS_MAX_DEPTH 8u
enum { BAD_DEPTH = 1, BAD_BLOCK, BAD_READ, BAD_FLAGS, BAD_COUNT, BAD_ORDER, BAD_RANGE };

static int rd_node(struct sfs_ctx *c, uint64_t blk, struct sfs_node *n,
                   uint64_t lo, uint64_t last, unsigned depth) {
    int why = 0;
    if (depth >= SFS_MAX_DEPTH)
        why = BAD_DEPTH;
    else if (blk == 0 || blk >= c->total_blocks)
        why = BAD_BLOCK;
    else if (rd_block_chk(c, blk, n) != 0)
        why = BAD_READ;
    else if (n->flags != SFS_NODE_LEAF && n->flags != SFS_NODE_INTERNAL)
        why = BAD_FLAGS;
    else if (n->flags == SFS_NODE_LEAF) {
        if (n->nkeys > SFS_LEAF_MAX)
            why = BAD_COUNT;
        for (int i = 0; !why && i < n->nkeys; i++) {
            if (i && n->u.leaf[i].key <= n->u.leaf[i - 1].key)
                why = BAD_ORDER;
            else if (n->u.leaf[i].key < lo || n->u.leaf[i].key > last)
                why = BAD_RANGE;
        }
    } else {
        if (n->nkeys == 0 || n->nkeys > SFS_INT_MAX)
            why = BAD_COUNT;
        for (int i = 0; !why && i < n->nkeys; i++) {
            if (i && n->u.intern[i].sep <= n->u.intern[i - 1].sep)
                why = BAD_ORDER;
            else if (n->u.intern[i].sep <= lo || n->u.intern[i].sep > last)
                why = BAD_RANGE;            /* sep == lo: the first child is empty */
        }
    }
    if (!why)
        return 0;
    c->bad_why = (uint8_t)why;
    if (!c->bad_said) {
        c->bad_said = 1;
        kline k; kline_init(&k);
        kline_s(&k, "[sfs] bad node blk="); kline_d(&k, blk);
        kline_s(&k, " why=");               kline_d(&k, (uint64_t)why);
        kline_s(&k, " .\r\n");
        kline_emit(&k);
    }
    return -EIO;
}

/* The child of inner node n that `i` keys lie before, and its key range. */
static uint64_t child_of(const struct sfs_node *n, int i, uint64_t *lo, uint64_t *last) {
    if (i < n->nkeys)
        *last = n->u.intern[i].sep - 1;
    if (i == 0)
        return n->child0;
    *lo = n->u.intern[i - 1].sep;
    return n->u.intern[i - 1].child;
}

static int bt_insert_rec(struct sfs_ctx *c, uint64_t blk,
                         const struct sfs_leaf_slot *item, struct ins_res *res,
                         uint64_t lo, uint64_t last, unsigned depth) {
    uint64_t np = pmm_alloc_page();
    if (!np)
        return -1;
    struct sfs_node *n = (struct sfs_node *)(uintptr_t)np;
    int bad = rd_node(c, blk, n, lo, last, depth);
    if (bad) { pmm_free_page(np); return bad; }

    if (n->flags & SFS_NODE_LEAF) {
        /* Build the sorted entry list with `item` inserted (replace on equal). */
        uint64_t wp = pmm_alloc_page();
        if (!wp) { pmm_free_page(np); return -1; }
        struct sfs_leaf_slot *w = (struct sfs_leaf_slot *)(uintptr_t)wp;
        int cnt = 0, placed = 0;
        for (int i = 0; i < n->nkeys; i++) {
            if (!placed && item->key <= n->u.leaf[i].key) {
                int eq = (item->key == n->u.leaf[i].key);
                w[cnt++] = *item;
                placed = 1;
                if (eq) continue;          /* replace existing key */
            }
            w[cnt++] = n->u.leaf[i];
        }
        if (!placed)
            w[cnt++] = *item;

        uint64_t ob = pmm_alloc_page();
        if (!ob) { pmm_free_page(wp); pmm_free_page(np); return -1; }
        struct sfs_node *o = (struct sfs_node *)(uintptr_t)ob;

        if (cnt <= (int)SFS_LEAF_MAX) {
            uint64_t nb = alloc_block(c);
            memset(o, 0, SFS_BLOCK_SIZE);
            o->flags = SFS_NODE_LEAF;
            o->nkeys = (uint16_t)cnt;
            o->next_leaf = n->next_leaf;
            o->generation = c->generation + 1;
            for (int i = 0; i < cnt; i++) o->u.leaf[i] = w[i];
            wr_block(c, nb, o);
            res->split = 0; res->left = nb;
        } else {
            int half = cnt / 2;            /* left [0,half), right [half,cnt) */
            uint64_t lb = alloc_block(c), rb = alloc_block(c);
            memset(o, 0, SFS_BLOCK_SIZE);
            o->flags = SFS_NODE_LEAF;
            o->nkeys = (uint16_t)(cnt - half);
            o->next_leaf = n->next_leaf;
            o->generation = c->generation + 1;
            for (int i = half; i < cnt; i++) o->u.leaf[i - half] = w[i];
            wr_block(c, rb, o);
            memset(o, 0, SFS_BLOCK_SIZE);
            o->flags = SFS_NODE_LEAF;
            o->nkeys = (uint16_t)half;
            o->next_leaf = rb;
            o->generation = c->generation + 1;
            for (int i = 0; i < half; i++) o->u.leaf[i] = w[i];
            wr_block(c, lb, o);
            res->split = 1; res->left = lb; res->sep = w[half].key; res->right = rb;
        }
        pmm_free_page(ob); pmm_free_page(wp); pmm_free_page(np);
        return 0;
    }

    /* Internal node: descend to the right child, then rebuild this node CoW. */
    int ci = 0;
    while (ci < n->nkeys && item->key >= n->u.intern[ci].sep) ci++;
    uint64_t child = child_of(n, ci, &lo, &last);

    struct ins_res cr;
    bad = bt_insert_rec(c, child, item, &cr, lo, last, depth + 1);
    if (bad) { pmm_free_page(np); return bad; }

    /* Expand into a working child/separator list, apply the child's result. */
    uint64_t wp = pmm_alloc_page();
    if (!wp) { pmm_free_page(np); return -1; }
    uint64_t *children = (uint64_t *)(uintptr_t)wp;   /* [0..255]  */
    uint64_t *seps     = children + 256;              /* [0..253]  */
    int nch = 0, nsep = 0;
    children[nch++] = n->child0;
    for (int k = 0; k < n->nkeys; k++) {
        seps[nsep++] = n->u.intern[k].sep;
        children[nch++] = n->u.intern[k].child;
    }
    if (!cr.split) {
        children[ci] = cr.left;
    } else {
        children[ci] = cr.left;
        for (int k = nsep; k > ci; k--) seps[k] = seps[k - 1];
        seps[ci] = cr.sep; nsep++;
        for (int k = nch; k > ci + 1; k--) children[k] = children[k - 1];
        children[ci + 1] = cr.right; nch++;
    }

    uint64_t ob = pmm_alloc_page();
    if (!ob) { pmm_free_page(wp); pmm_free_page(np); return -1; }
    struct sfs_node *o = (struct sfs_node *)(uintptr_t)ob;

    if (nsep <= (int)SFS_INT_MAX) {
        uint64_t nb = alloc_block(c);
        memset(o, 0, SFS_BLOCK_SIZE);
        o->flags = SFS_NODE_INTERNAL;
        o->nkeys = (uint16_t)nsep;
        o->generation = c->generation + 1;
        o->child0 = children[0];
        for (int k = 0; k < nsep; k++) {
            o->u.intern[k].sep = seps[k];
            o->u.intern[k].child = children[k + 1];
        }
        wr_block(c, nb, o);
        res->split = 0; res->left = nb;
    } else {
        int mid = nsep / 2;
        uint64_t promo = seps[mid];
        uint64_t lb = alloc_block(c), rb = alloc_block(c);
        memset(o, 0, SFS_BLOCK_SIZE);
        o->flags = SFS_NODE_INTERNAL;
        o->nkeys = (uint16_t)mid;
        o->generation = c->generation + 1;
        o->child0 = children[0];
        for (int k = 0; k < mid; k++) {
            o->u.intern[k].sep = seps[k];
            o->u.intern[k].child = children[k + 1];
        }
        wr_block(c, lb, o);
        int rsep = nsep - mid - 1;
        memset(o, 0, SFS_BLOCK_SIZE);
        o->flags = SFS_NODE_INTERNAL;
        o->nkeys = (uint16_t)rsep;
        o->generation = c->generation + 1;
        o->child0 = children[mid + 1];
        for (int k = 0; k < rsep; k++) {
            o->u.intern[k].sep = seps[mid + 1 + k];
            o->u.intern[k].child = children[mid + 2 + k];
        }
        wr_block(c, rb, o);
        res->split = 1; res->left = lb; res->sep = promo; res->right = rb;
    }
    pmm_free_page(ob); pmm_free_page(wp); pmm_free_page(np);
    return 0;
}

/* Insert one slot, updating the in-memory root (caller commits). */
static int bt_insert(struct sfs_ctx *c, const struct sfs_leaf_slot *item) {
    struct ins_res r;
    int bad = bt_insert_rec(c, c->root_btree, item, &r, 0, ~0ull, 0);
    if (bad || c->err)                          /* DDR-1263 */
        return bad ? bad : c->err;
    if (!r.split) {
        c->root_btree = r.left;
        return 0;
    }
    uint64_t nr = alloc_block(c);
    uint64_t ob = pmm_alloc_page();
    if (!ob) return -1;
    struct sfs_node *o = (struct sfs_node *)(uintptr_t)ob;
    memset(o, 0, SFS_BLOCK_SIZE);
    o->flags = SFS_NODE_INTERNAL;
    o->nkeys = 1;
    o->generation = c->generation + 1;
    o->child0 = r.left;
    o->u.intern[0].sep = r.sep;
    o->u.intern[0].child = r.right;
    wr_block(c, nr, o);
    pmm_free_page(ob);
    if (c->err)
        return c->err;
    c->root_btree = nr;
    return 0;
}

/* Exact-key lookup from an explicit B+ tree root (used for versioned reads). */
/* 0 found, -1 absent, -ENOMEM without a page (DDR-1213 P2c.4: an orphan's
 * reclaim must tell the two apart; every other caller tests != 0). */
static int bt_search_root(struct sfs_ctx *c, uint64_t root, uint64_t key,
                          struct sfs_leaf_slot *out) {
    uint64_t np = pmm_alloc_page();
    if (!np)
        return -ENOMEM;
    struct sfs_node *n = (struct sfs_node *)(uintptr_t)np;
    uint64_t blk = root, lo = 0, last = ~0ull;
    for (unsigned d = 0; ; d++) {
        if (rd_node(c, blk, n, lo, last, d) != 0) {
            pmm_free_page(np);
            return -EIO;                        /* DDR-1213 P3.5, DDR-1246 */
        }
        if (n->flags & SFS_NODE_LEAF) {
            for (int i = 0; i < n->nkeys; i++) {
                if (n->u.leaf[i].key == key) {
                    *out = n->u.leaf[i];
                    pmm_free_page(np);
                    return 0;
                }
            }
            pmm_free_page(np);
            return -1;
        }
        int i = 0;
        while (i < n->nkeys && key >= n->u.intern[i].sep) i++;
        blk = child_of(n, i, &lo, &last);
    }
}

/* Exact-key lookup in the current tree. */
static int bt_search(struct sfs_ctx *c, uint64_t key, struct sfs_leaf_slot *out) {
    return bt_search_root(c, c->root_btree, key, out);
}

/* ---- directory / inode helpers ------------------------------------------- */

static int name_len_of(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static int sfs_do_lookup(struct sfs_ctx *c, uint64_t parent,
                         const char *name, int len, uint64_t *out_inode) {
    if (len <= 0 || len > 255)
        return -1;
    uint64_t key = (parent << 32) | (uint64_t)sfs_name_hash32(name, len);
    struct sfs_leaf_slot s;
    int b = bt_search(c, key, &s);
    if (b != 0)                                /* DDR-1213 P3.3, P3.5 */
        return (b == -ENOMEM || b == -EIO) ? b : -1;
    if (s.v.dir.inode_num == 0)                /* DDR-741: tombstone = not found */
        return -1;
    if (s.v.dir.name_len != len)               /* hash-collision guard */
        return -1;
    for (int i = 0; i < len; i++)
        if (s.v.dir.name[i] != name[i])
            return -1;
    *out_inode = s.v.dir.inode_num;
    return 0;
}

/* DDR-1222 P1b: with the new inode's mode and owner, written before the one
 * commit, so no file is visible with other bits than asked. */
static int sfs_do_create_a(struct sfs_ctx *c, uint64_t parent, const char *name,
                           int len, int is_dir, uint32_t mode, uint32_t uid,
                           uint32_t gid, uint64_t *out_inode) {
    if (c->failed)
        return -EIO;                            /* DDR-1213 P2a */
    if (len <= 0 || len > 255)
        return -1;
    uint64_t dir_key = (parent << 32) | (uint64_t)sfs_name_hash32(name, len);
    struct sfs_leaf_slot probe;
    int pb = bt_search(c, dir_key, &probe);
    if (pb == -EIO || pb == -ENOMEM)
        return pb;                              /* P3.5: not "absent" */
    if (pb == 0 && probe.v.dir.inode_num != 0)
        return -1;                              /* a LIVE entry exists (DDR-741:
                                                 * a tombstone slot is reusable) */

    struct sfs_op o;
    sfs_op_begin(c, &o);                        /* DDR-1263 */
    uint64_t ino  = c->next_inode++;
    uint64_t iblk = alloc_block(c);

    uint64_t ip = pmm_alloc_page();
    if (!ip) return sfs_op_fail(c, &o, -1);
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    memset(in, 0, SFS_BLOCK_SIZE);
    if (is_dir) in->flags = SFS_INO_DIR;        /* DDR-738: directory inode */
    in->mode = (uint16_t)(SFS_MODE_SET | (mode & 07777));   /* DDR-1216 P2, 1222 */
    in->uid = uid;
    in->gid = gid;
    wr_block(c, iblk, in);
    pmm_free_page(ip);

    struct sfs_leaf_slot s;
    memset(&s, 0, sizeof s);
    s.key = SFS_KEY_INODE | ino;
    s.v.ino.inode_block = iblk;
    int r = bt_insert(c, &s);
    if (r) return sfs_op_fail(c, &o, r);

    memset(&s, 0, sizeof s);
    s.key = dir_key;
    s.v.dir.inode_num = ino;
    s.v.dir.name_len = (uint8_t)len;
    for (int i = 0; i < len; i++) s.v.dir.name[i] = name[i];
    r = sfs_op_end(c, &o, bt_insert(c, &s));                  /* EF3: as before */
    if (r == 0 && out_inode) *out_inode = ino;
    return r;
}

static int sfs_do_create(struct sfs_ctx *c, uint64_t parent,
                         const char *name, int len, int is_dir, uint64_t *out_inode) {
    return sfs_do_create_a(c, parent, name, len, is_dir, is_dir ? 0755 : 0644, 0, 0,
                           out_inode);
}

/* ---- VFS operations ------------------------------------------------------ */

static const char *skip_slashes(const char *p) {
    while (*p == '/') p++;
    return p;
}

/* Length of the first path component at `p` (up to the next '/' or NUL). */
static int comp_len(const char *p) {
    int n = 0;
    while (p[n] && p[n] != '/') n++;
    return n;
}

static uint64_t inode_block_of(struct sfs_ctx *c, uint64_t ino, struct sfs_inode *in);
static int sfs_kind(struct sfs_ctx *c, uint64_t ino);       /* DDR-1213 P3.3 */

/* DDR-738: is `ino` a directory? The root inode is a directory by definition
 * (it predates any inode block on legacy volumes), so it never reads a block. */
static int sfs_is_dir(struct sfs_ctx *c, uint64_t ino) {
    if (ino == SFS_ROOT_INODE)
        return 1;
    uint64_t ip = pmm_alloc_page();
    if (!ip) return 0;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    int isdir = inode_block_of(c, ino, in) ? (int)(in->flags & SFS_INO_DIR) : 0;
    pmm_free_page(ip);
    return isdir;
}

/* DDR-738: walk `path` to the directory that should CONTAIN its final component,
 * resolving intermediates. `*final`/`*final_len` name the last component (a file
 * for open/create). With make_dirs, a missing intermediate is created as a
 * directory inode (mkdir -p); without it, every intermediate must already exist
 * and be a directory. Returns 0 with *parent set, or -1 (missing / not-a-dir /
 * empty final). */
static int sfs_walk(struct sfs_ctx *c, const char *path, int make_dirs,
                    uint64_t *parent, const char **final, int *final_len) {
    uint64_t cur = SFS_ROOT_INODE;
    const char *p = skip_slashes(path);
    for (;;) {
        int len = comp_len(p);
        if (len == 0)
            return -1;                          /* trailing slash / empty name */
        const char *next = skip_slashes(p + len);
        if (*next == 0) {                       /* p is the final component */
            *parent = cur; *final = p; *final_len = len;
            return 0;
        }
        /* intermediate component: must resolve to a directory */
        uint64_t child;
        int r = sfs_do_lookup(c, cur, p, len, &child);
        if (r == -EIO || r == -ENOMEM)
            return r;                           /* DDR-1263: not "missing"; EF6 */
        if (r == 0) {
            if (!sfs_is_dir(c, child))
                return -1;                      /* a file in the middle of a path */
        } else if (make_dirs) {
            if ((r = sfs_do_create(c, cur, p, len, 1 /* dir */, &child)) != 0)
                return r;
        } else {
            return -1;                          /* missing intermediate */
        }
        cur = child;
        p = next;
    }
}

static int sfs_open(void *ctx, const char *path, struct vfs_file *out) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t parent; const char *name; int len;
    if (sfs_walk(c, path, 0 /* no mkdir */, &parent, &name, &len) != 0)
        return -1;
    uint64_t ino;
    if (sfs_do_lookup(c, parent, name, len, &ino) != 0)
        return -1;
    if (sfs_is_dir(c, ino))
        return -1;                              /* open() targets files, not dirs */
    struct sfs_leaf_slot s;
    if (bt_search(c, SFS_KEY_INODE | ino, &s) != 0)
        return -1;
    uint64_t ip = pmm_alloc_page();
    if (!ip) return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (rd_block_chk(c, s.v.ino.inode_block, in) != 0) {   /* DDR-1246 */
        pmm_free_page(ip);
        return -EIO;
    }
    out->size = in->size;
    out->cookie = (uint32_t)ino;
    out->dirent_clus = 0;
    out->dirent_off = 0;
    pmm_free_page(ip);
    return 0;
}

/* DDR-1222 P1b: create with the caller's mode and owner. Only euid 0 reaches
 * this with a missing intermediate (A1 item 9: the VFS refuses non-root). */
static int sfs_create_as(void *ctx, const char *path, uint32_t mode, uint32_t uid,
                         uint32_t gid, struct vfs_file *out) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t parent; const char *name; int len;
    /* DDR-891: these two used to be the SAME bare -1, which is what has made
     * `[sfs] churn FAIL op=create iter=0 rc=-1` unactionable for three sessions.
     * The rc travels out through vfs_create's driver passthrough untouched, so
     * DDR-888's -EPERM/-EINVAL split at the VFS layer can never name it — the
     * value is SFS's. Distinguish them here instead. */
    if (c->failed)
        return -EIO;                   /* DDR-1213 P2a.1: a failed mount says so */
    int w = sfs_walk(c, path, 1 /* mkdir -p intermediates */, &parent, &name, &len);
    if (w != 0)                        /* -1: parent path unresolvable */
        return w == -1 ? -ENOENT : w;  /* DDR-1263: else why */
    uint64_t ino;
    int r = sfs_do_create_a(c, parent, name, len, 0 /* file */, mode, uid, gid, &ino);
    if (r != 0)                        /* -1: a name clash, or no page for a node */
        return r == -1 ? -ENOSPC : r;  /* DDR-1263: else why */
    out->size = 0;
    out->cookie = (uint32_t)ino;
    out->dirent_clus = 0;
    out->dirent_off = 0;
    return 0;
}

static int sfs_create(void *ctx, const char *path, struct vfs_file *out) {
    return sfs_create_as(ctx, path, 0644, 0, 0, out);
}

/* In-order tree walk collecting DIR entries for `parent`. Returns 1 when the
 * `index`-th entry is found (fills name), 0 if not in this subtree, negative
 * when it could not look everywhere (no page, a bad node).
 * Uses the live tree structure (not next_leaf chaining, which CoW leaves stale). */
static int sfs_dir_walk_in(struct sfs_ctx *c, uint64_t blk, uint64_t parent,
                           int index, int *count, char *name,
                           uint64_t lo, uint64_t last, unsigned depth) {
    uint64_t np = pmm_alloc_page();
    if (!np)
        return -ENOMEM;
    struct sfs_node *n = (struct sfs_node *)(uintptr_t)np;
    int r = rd_node(c, blk, n, lo, last, depth);
    if (r) { pmm_free_page(np); return r; }

    if (n->flags & SFS_NODE_LEAF) {
        for (int i = 0; i < n->nkeys; i++) {
            uint64_t k = n->u.leaf[i].key;
            if ((k & SFS_KEY_TYPE_MASK) == SFS_KEY_DIR && (k >> 32) == parent &&
                n->u.leaf[i].v.dir.inode_num != 0) {   /* DDR-741: skip tombstones */
                if (*count == index) {
                    int l = n->u.leaf[i].v.dir.name_len;
                    for (int j = 0; j < l; j++) name[j] = n->u.leaf[i].v.dir.name[j];
                    name[l] = 0;
                    pmm_free_page(np);
                    return 1;
                }
                (*count)++;
            }
        }
        pmm_free_page(np);
        return 0;
    }

    /* DDR-1246: the node keeps its page while the walk is below it. A copy of
     * the child numbers took 2 KiB of the 16 KiB stack per level. */
    for (int i = 0; r == 0 && i <= n->nkeys; i++) {
        uint64_t l = lo, h = last;
        uint64_t kid = child_of(n, i, &l, &h);
        r = sfs_dir_walk_in(c, kid, parent, index, count, name, l, h, depth + 1);
    }
    pmm_free_page(np);
    return r;                                   /* found (1), 0, or an error */
}
static int sfs_dir_walk(struct sfs_ctx *c, uint64_t parent, int index, int *count,
                        char *name) {
    return sfs_dir_walk_in(c, c->root_btree, parent, index, count, name, 0, ~0ull, 0);
}

/* DDR-738: resolve `path` to the directory inode it names (root when empty). */
static int sfs_resolve_dir(struct sfs_ctx *c, const char *path, uint64_t *dir) {
    const char *p = skip_slashes(path);
    if (*p == 0) { *dir = SFS_ROOT_INODE; return 0; }   /* "" or "/" -> root */
    uint64_t parent; const char *name; int len;
    if (sfs_walk(c, path, 0, &parent, &name, &len) != 0)
        return -1;
    uint64_t ino;
    if (sfs_do_lookup(c, parent, name, len, &ino) != 0)
        return -1;
    if (!sfs_is_dir(c, ino))
        return -1;                              /* readdir targets directories */
    *dir = ino;
    return 0;
}

static int sfs_readdir(void *ctx, const char *path, int index, char *name, uint32_t *size) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t dir;
    if (sfs_resolve_dir(c, path, &dir) != 0)
        return -1;
    int count = 0;
    int r = sfs_dir_walk(c, dir, index, &count, name);
    if (r != 1)
        return r < 0 ? r : -1;
    if (size) *size = 0;
    return 0;
}

/* Read the inode block for inode `ino` from B+ tree `root`; 0 on miss, and
 * when the disk could not read it (DDR-1246). */
static uint64_t inode_block_of_root(struct sfs_ctx *c, uint64_t root, uint64_t ino,
                                    struct sfs_inode *in) {
    struct sfs_leaf_slot s;
    if (bt_search_root(c, root, SFS_KEY_INODE | ino, &s) != 0)
        return 0;
    if (rd_block_chk(c, s.v.ino.inode_block, in) != 0)
        return 0;
    return s.v.ino.inode_block;
}
static uint64_t inode_block_of(struct sfs_ctx *c, uint64_t ino, struct sfs_inode *in) {
    return inode_block_of_root(c, c->root_btree, ino, in);
}

/* Read file bytes by walking the inode's inline extents in order (slice 4f).
 * A versioned handle (vfs_file.dirent_clus != 0) reads from that snapshot root. */
/* Materialise one extent at file offset `fpos` (decompress if needed) and
 * copy its overlap with [off, off+len) to out[*copied...]. 0, or -1 when a
 * page could not be had or the extent does not decompress. */
static int ext_copy(struct sfs_ctx *c, const struct sfs_extent_ref *exr, uint64_t fpos,
                    uint64_t off, uint32_t len, uint64_t fsize, uint8_t *out,
                    uint32_t *copied) {
    struct sfs_extent_ref ex = *exr;
    uint32_t llen = ex.logical_len;
    if (llen == 0)                                   /* §2.10 H: refused, not skipped */
        return -1;
    if (!(fpos + llen > off && fpos < off + len))
        return 0;                                    /* no overlap */
    /* DDR-1217 §2.10 A: only the shapes write_extent makes. The buffer is
     * sized from logical_len and filled from block_count, so the two must
     * agree, and the run must lie inside the volume. */
    uint64_t want_blocks = (ex.flags & SFS_EXT_LZ4)
        ? ((uint64_t)ex.comp_len + SFS_BLOCK_SIZE - 1) / SFS_BLOCK_SIZE
        : ((uint64_t)llen + SFS_BLOCK_SIZE - 1) / SFS_BLOCK_SIZE;
    if (((ex.flags & SFS_EXT_LZ4) && ex.comp_len == 0) ||
        ex.block_count != want_blocks || ex.block_start == 0 ||
        ex.block_start > c->total_blocks ||
        ex.block_count > c->total_blocks - ex.block_start)
        return -1;
    unsigned ord = order_for(llen);
    uint64_t buf_p = pmm_alloc_pages(ord);           /* materialised extent  */
    if (!buf_p) return -1;
    uint8_t *eb = (uint8_t *)(uintptr_t)buf_p;
    if (ex.flags & SFS_EXT_LZ4) {
        unsigned cord = order_for((uint64_t)ex.block_count * SFS_BLOCK_SIZE);
        uint64_t cbp = pmm_alloc_pages(cord);
        if (!cbp) { pmm_free_pages(buf_p, ord); return -1; }
        uint8_t *cb = (uint8_t *)(uintptr_t)cbp;
        /* DDR-1217 §2.10 F: a failed read would leave stale memory in cb. */
        for (uint32_t i = 0; i < ex.block_count; i++)
            if (rd_block_chk(c, ex.block_start + i, cb + (uint64_t)i * SFS_BLOCK_SIZE) != 0) {
                pmm_free_pages(cbp, cord);
                pmm_free_pages(buf_p, ord);
                return -1;
            }
        uint32_t dlen = lz4_decompress(cb, ex.comp_len, eb, llen);
        pmm_free_pages(cbp, cord);
        if (dlen != llen) { pmm_free_pages(buf_p, ord); return -1; }
    } else {
        /* DDR-1217 §2.10 F: likewise, never copy out an unread block. */
        for (uint32_t i = 0; i < ex.block_count; i++)
            if (rd_block_chk(c, ex.block_start + i, eb + (uint64_t)i * SFS_BLOCK_SIZE) != 0) {
                pmm_free_pages(buf_p, ord);
                return -1;
            }
    }
    for (uint32_t i = 0; i < llen && *copied < len; i++) {
        uint64_t fo = fpos + i;
        if (fo >= off && fo < off + len && fo < fsize)
            out[(*copied)++] = eb[i];
    }
    pmm_free_pages(buf_p, ord);
    return 0;
}

/* DDR-1217 P1: overflow record idx (>= 4) of ino under `root`. 0, -ENOMEM,
 * or -EIO when it is missing, a tombstone or unreadable: inside
 * [4, 4 + xext_count) that is corruption, never a short read. */
static int xext_get(struct sfs_ctx *c, uint64_t root, uint64_t ino, uint32_t idx,
                    struct sfs_xext *out) {
    struct sfs_leaf_slot s;
    int r = bt_search_root(c, root, sfs_xkey(ino, idx), &s);
    if (r == -ENOMEM)
        return -ENOMEM;
    if (r != 0 || s.v.xext.ref.block_count == 0)
        return -EIO;
    *out = s.v.xext;
    return 0;
}

static uint32_t sfs_xext_free(struct sfs_ctx *c, uint64_t ino, uint32_t nx);

static int sfs_read(void *ctx, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t root = f->dirent_clus ? f->dirent_clus : c->root_btree;
    uint64_t ip = pmm_alloc_page();
    if (!ip) return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (!inode_block_of_root(c, root, f->cookie, in)) { pmm_free_page(ip); return -EIO; }
    uint64_t fsize = in->size;
    int ecount = in->extent_count > 4 ? 4 : in->extent_count;

    /* Walk the inline extents by logical offset; materialise each that
     * overlaps [off, off+len) and copy the overlap. */
    uint8_t *out = (uint8_t *)buf;
    uint32_t copied = 0;
    uint64_t fpos = 0;
    int rc;
    for (int e = 0; e < ecount && copied < len && fpos < fsize; e++) {
        if (ext_copy(c, &in->inline_extents[e], fpos, off, len, fsize, out, &copied) != 0) {
            rc = -1;
            goto done;
        }
        fpos += in->inline_extents[e].logical_len;
    }

    /* DDR-1217 P1: the overflow extents. A binary search on fpos finds the
     * last one starting at or before the next byte wanted; the read then
     * takes them in order. */
    if (copied < len && fpos < fsize && in->xext_count != 0) {   /* V31: && 0 */
        uint64_t want = off + copied;            /* V32: + 20 (lands one extent late) */
        uint32_t lo = 0, hi = in->xext_count - 1;
        struct sfs_xext x;
        /* DDR-1217 §2.10 D: the records belong to these inline extents only if
         * the first starts where they end (an older kernel's truncate breaks it). */
        int r0 = xext_get(c, root, f->cookie, 4, &x);
        if (r0 != 0 || x.fpos != fpos) { rc = r0 == -ENOMEM ? -1 : -EIO; goto done; }
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo + 1) / 2;
            int r = xext_get(c, root, f->cookie, 4 + mid, &x);
            if (r != 0) { rc = r == -ENOMEM ? -1 : -EIO; goto done; }
            if (x.fpos <= want)
                lo = mid;
            else
                hi = mid - 1;
        }
        for (uint32_t i = lo; i < in->xext_count && copied < len; i++) {
            int r = xext_get(c, root, f->cookie, 4 + i, &x);
            if (r != 0) { rc = r == -ENOMEM ? -1 : -EIO; goto done; }
            if (x.fpos >= fsize)
                break;
            if (ext_copy(c, &x.ref, x.fpos, off, len, fsize, out, &copied) != 0) {
                rc = -1;
                goto done;
            }
        }
    }
    rc = (int)copied;
done:
    pmm_free_page(ip);
    return rc;
}

/* Write data blocks for one extent: store the buffer LZ4-compressed if it saves
 * >25%, else raw. Fills `*ext` and returns 0, or -1 on error. Allocates from the
 * high-water allocator (blocks are contiguous). */
static int write_extent(struct sfs_ctx *c, const uint8_t *data, uint32_t len,
                        struct sfs_extent_ref *ext) {
    const uint8_t *store = data;       /* bytes to actually write to disk */
    uint32_t store_len = len;
    uint32_t comp_len = 0;
    uint32_t flags = 0;
    uint64_t cbp = 0;
    unsigned cord = 0;

    if (len >= 64) {                   /* worth trying to compress */
        cord = order_for((uint64_t)len + len / 16 + SFS_BLOCK_SIZE);
        uint64_t htp = pmm_alloc_page();
        cbp = pmm_alloc_pages(cord);
        if (htp && cbp) {
            memset((void *)(uintptr_t)htp, 0, SFS_BLOCK_SIZE);
            uint32_t cap = (1u << cord) * SFS_BLOCK_SIZE;
            uint32_t clen = lz4_compress(data, len, (uint8_t *)(uintptr_t)cbp, cap,
                                         (uint32_t *)(uintptr_t)htp);
            if (clen != 0 && clen < (len / 4) * 3) {
                store = (const uint8_t *)(uintptr_t)cbp;
                store_len = clen;
                comp_len = clen;
                flags = SFS_EXT_LZ4;
            } else {
                pmm_free_pages(cbp, cord);
                cbp = 0;
            }
        } else {
            if (cbp) { pmm_free_pages(cbp, cord); cbp = 0; }
        }
        if (htp) pmm_free_page(htp);
    }

    uint32_t nblocks = (store_len + SFS_BLOCK_SIZE - 1) / SFS_BLOCK_SIZE;
    uint64_t start = alloc_run(c, nblocks);    /* DDR-762-v2: one CONTIGUOUS run */
    uint64_t db = pmm_alloc_page();
    if (!db) { if (cbp) pmm_free_pages(cbp, cord); return -1; }
    uint8_t *dbuf = (uint8_t *)(uintptr_t)db;
    uint32_t done = 0;
    for (uint32_t i = 0; i < nblocks; i++) {
        uint32_t chunk = (store_len - done < SFS_BLOCK_SIZE) ? (store_len - done) : SFS_BLOCK_SIZE;
        memset(dbuf, 0, SFS_BLOCK_SIZE);
        memcpy(dbuf, store + done, chunk);
        wr_block(c, start + i, dbuf);          /* contiguous: [start, start+nblocks) */
        done += chunk;
    }
    pmm_free_page(db);
    if (cbp) pmm_free_pages(cbp, cord);

    ext->block_start = start;
    ext->block_count = nblocks;
    ext->logical_len = len;
    ext->comp_len = comp_len;
    ext->flags = flags;
    return 0;
}

/* Append/grow write: each call adds one extent (independently compressed), so a
 * compressed file can still be appended. `off` must equal the current file size
 * (mid-file overwrite is a later slice). Up to 4 inline extents, then
 * DDR-1217 P1's overflow records (SFS_MAX_XEXT more). */
/* DDR-1217 §2.10 B, I: do `data` blocks plus `writes` writes' worst-case
 * metadata fit below total_blocks? A write makes two B+ tree inserts; each copies at most
 * two nodes per level of the current depth d and may add a root (2d + 1);
 * then the inode block and one level of growth. Free-list runs are not
 * counted, so the answer is conservative. 1 yes, 0 no, or why the tree could
 * not be walked (DDR-1246: a damaged tree is not a full disk). */
static int sfs_space_ok(struct sfs_ctx *c, uint64_t data, uint64_t writes) {
    uint64_t np = pmm_alloc_page();
    if (!np)
        return -ENOMEM;
    struct sfs_node *n = (struct sfs_node *)(uintptr_t)np;
    uint64_t blk = c->root_btree, d = 1, lo = 0, last = ~0ull;
    int bad;
    while ((bad = rd_node(c, blk, n, lo, last, (unsigned)d - 1)) == 0 &&
           n->flags == SFS_NODE_INTERNAL) {
        blk = child_of(n, 0, &lo, &last);
        d++;
    }
    pmm_free_page(np);
    if (bad)
        return bad;
    uint64_t need = data + writes * (2 * (2 * d + 1) + 1 + 2);
    return c->total_blocks > c->next_free && c->total_blocks - c->next_free >= need;
}

static int sfs_write(void *ctx, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;                            /* DDR-1213 P2a */
    if (len == 0)
        return 0;
    /* DDR-1089: SEVEN unrelated conditions used to collapse into one bare `-1`,
     * and PRE_LAUNCH_CHECKLIST sec.4.9 stood "Unexplained, unfixed" for ~68 DDRs
     * because of it. DDR-1020's M4 saw a rewrite of an existing file refused and
     * could not say why; the source says plainly why -- `off != in->size`, this
     * function's own documented append-only scope -- but the RETURN VALUE could
     * equally have meant a versioned handle, an inode read failure, a full file,
     * no space, or a B+tree insert failure.
     *
     * -EPERM IS -1 (errno.h:9), so the permission-shaped case KEEPS its value and
     * the other six MOVE AWAY from it. That is what makes -1 discriminating from
     * here on rather than ambiguous -- DDR-1080's move, one layer down.
     *
     * -ENOSYS for the append-only scope follows DDR-956's precedent in
     * vfs_rename: the operation is genuinely not implemented, not invalid. */
    if (f->dirent_clus != 0)
        return -EPERM;                           /* versioned handle is read-only */
    uint64_t ip = pmm_alloc_page();
    if (!ip) return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (!inode_block_of(c, f->cookie, in)) { pmm_free_page(ip); return -EIO; }

    if (off != in->size) {
        pmm_free_page(ip);        /* mid-file overwrite: a later slice, see above */
        return -ENOSYS;
    }
    int over = in->extent_count >= 4;            /* DDR-1217 P1: an overflow record */
    if (over && in->xext_count >= SFS_MAX_XEXT) {  /* the key holds 20 bits of index */
        pmm_free_page(ip);        /* file full                                     */
        return -EFBIG;
    }

    /* DDR-1217 §2.10 D, G: append only to a chain whose first record starts
     * where the inline extents end and whose last ends at size, the same two
     * ends the read checks; stale records (an older kernel's truncate) fail. */
    if (over && in->xext_count != 0) {
        uint64_t iend = 0;
        for (int e = 0; e < 4; e++)
            iend += in->inline_extents[e].logical_len;
        struct sfs_xext first, last;
        int rf = xext_get(c, c->root_btree, f->cookie, 4, &first);
        int rl = rf ? rf : xext_get(c, c->root_btree, f->cookie, 4 + in->xext_count - 1, &last);
        if (rl != 0 || first.fpos != iend || last.fpos + last.ref.logical_len != in->size) {
            pmm_free_page(ip);
            return rl == -ENOMEM ? -ENOMEM : -EIO;
        }
    }
    /* DDR-1217 §2.10 B: nothing is allocated unless the data's raw blocks and
     * the worst case of this write's metadata fit below total_blocks. */
    int room = sfs_space_ok(c, ((uint64_t)len + SFS_BLOCK_SIZE - 1) / SFS_BLOCK_SIZE, 1);
    if (room <= 0) {
        pmm_free_page(ip);
        return room ? room : -ENOSPC;
    }

    struct sfs_op o;
    sfs_op_begin(c, &o);                         /* DDR-1263 */
    struct sfs_extent_ref ext;
    if (write_extent(c, (const uint8_t *)buf, len, &ext) != 0) {
        pmm_free_page(ip);
        return sfs_op_fail(c, &o, -ENOSPC);
    }
    if (!over) {
        in->inline_extents[in->extent_count++] = ext;
    } else {
        struct sfs_leaf_slot xs;
        memset(&xs, 0, sizeof xs);
        xs.key = sfs_xkey(f->cookie, 4 + in->xext_count);
        xs.v.xext.ref = ext;
        xs.v.xext.fpos = off;
        if (bt_insert(c, &xs)) {                 /* V30: skip this insert */
            pmm_free_page(ip);
            return sfs_op_fail(c, &o, -EIO);
        }
        in->xext_count++;                        /* the inode CoW carries it; V34: drop */
        c->features |= SFS_FEAT_XEXT;
    }
    in->size = off + len;
    if (ext.flags & SFS_EXT_LZ4)
        in->flags |= SFS_I_LZ4;

    uint64_t niblk = alloc_block(c);             /* CoW the inode */
    wr_block(c, niblk, in);
    pmm_free_page(ip);

    struct sfs_leaf_slot s;
    memset(&s, 0, sizeof s);
    s.key = SFS_KEY_INODE | f->cookie;
    s.v.ino.inode_block = niblk;
    int r = sfs_op_end(c, &o, bt_insert(c, &s) ? -EIO : 0);   /* replaces the INODE entry */
    if (r != 0)
        return r;
    f->size = off + len;
    return (int)len;
}

/* DDR-1190 A3.17: may the VFS buffer an append of this file? The same three
 * refusals sfs_write makes, decided now: a versioned handle is read-only,
 * only the file's end takes a write, and the file holds at most 4 extents,
 * counting the `nwrites` buffered writes not yet written (each will be one
 * extent). SFS keeps no space account (alloc_run bumps next_free without a
 * bound), so there is nothing to reserve; DDR-1217 §2.10 I: the pending set
 * (the unsent writes and this one) must still pass sfs_write's space rule. */
static long sfs_defer_reserve(void *ctx, const struct vfs_file *f, uint64_t base,
                              uint64_t old_end, uint64_t new_end, uint32_t nwrites) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    (void)old_end;
    if (c->failed)
        return -EIO;                            /* DDR-1213 P2a.5 */
    if (f->dirent_clus != 0)
        return -EPERM;
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    int rc = 0;
    if (!inode_block_of(c, f->cookie, in))
        rc = -EIO;
    else if (base != in->size)
        rc = -ENOSYS;
    else if ((uint64_t)in->extent_count + in->xext_count + nwrites >= 4u + SFS_MAX_XEXT)
        rc = -EFBIG;                            /* DDR-1217 P1 */
    else {
        uint64_t w = (uint64_t)nwrites + 1;      /* §2.10 I: each segment rounds up */
        uint64_t bytes = new_end > base ? new_end - base : 0;
        int room = sfs_space_ok(c, (bytes + SFS_BLOCK_SIZE - 1) / SFS_BLOCK_SIZE + w, w);
        if (room <= 0)
            rc = room ? room : -ENOSPC;
    }
    pmm_free_page(ip);
    return rc;
}

/* DDR-866 (item 20) — non-zero ftruncate.
 *
 * SFS stores content as up to 4 append-only extents, so a length change is a
 * READ-THEN-REWRITE rather than an in-place extent edit: an extent may be
 * LZ4-compressed, so its byte range cannot be trimmed without decompressing it
 * anyway.
 *
 * The size bound is ENFORCED, not assumed: past SFS_TRUNC_MAX the request is
 * REFUSED rather than silently satisfied at a different length. A "successful"
 * truncate that produced a length nobody asked for is the worst outcome here,
 * because the caller's next write lands at an offset it did not choose.
 *
 * Growing zero-fills, matching POSIX. The zeros are real bytes: SFS has no
 * sparse representation, and inventing one silently would make st_blocks lie.
 */
#define SFS_TRUNC_MAX (64u * 1024u)          /* 16 pages; refuse beyond */

static int sfs_truncate(void *ctx, struct vfs_file *f, uint64_t len) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;                            /* DDR-1213 P2a */
    if (f->dirent_clus != 0)
        return -1;                            /* versioned handle is read-only */
    if (len > SFS_TRUNC_MAX)
        return -1;                            /* refused, never partly applied */

    uint64_t ip = pmm_alloc_page();
    if (!ip) return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    uint64_t oiblk = inode_block_of(c, f->cookie, in);
    if (!oiblk) { pmm_free_page(ip); return -EIO; }

    uint64_t oldsz = in->size;
    if (len == oldsz) { pmm_free_page(ip); return 0; }   /* exact no-op */

    /* DDR-1213 P2c.1: the runs the old inode holds (its extents, then its
     * block). Queued only once the new inode's key is in the tree. */
    uint64_t ors[5]; uint32_t orc[5];
    unsigned onr = 0;
    {
        unsigned ne = in->extent_count > 4 ? 4 : in->extent_count;
        for (unsigned e = 0; e < ne; e++) {
            ors[onr] = in->inline_extents[e].block_start;
            orc[onr] = in->inline_extents[e].block_count;
            onr++;
        }
        ors[onr] = oiblk; orc[onr] = 1; onr++;
    }
    uint32_t onx = in->xext_count;               /* DDR-1217 P1: freed below too */

    /* Materialise the surviving prefix BEFORE touching the inode, so a failure
     * here leaves the file exactly as it was. */
    uint8_t *buf = 0;
    uint64_t keep = (len < oldsz) ? len : oldsz;
    unsigned bord = order_for(SFS_TRUNC_MAX);
    if (len > 0) {
        uint64_t bp = pmm_alloc_pages(bord);
        if (!bp) { pmm_free_page(ip); return -1; }
        buf = (uint8_t *)(uintptr_t)bp;
        memset(buf, 0, SFS_TRUNC_MAX);                    /* the zero-fill tail */
        if (keep > 0) {
            int got = sfs_read(ctx, f, 0, buf, (uint32_t)keep);
            if (got < (int)keep) {
                pmm_free_pages(bp, bord);
                pmm_free_page(ip);
                return -1;
            }
        }
#ifdef FTRUNC_DEBUG
        kputs("[ftrunc] keep="); kputhex(keep);
        kputs(" b0="); kputhex(buf[0]);
        kputs(" b1="); kputhex(buf[1]);
        kputs(" b15="); kputhex(buf[15]);
        kputs("\r\n");
#endif
    }

    struct sfs_op o;
    sfs_op_begin(c, &o);                      /* DDR-1263 */
    in->extent_count = 0;                     /* drop the old extents ... */
    in->xext_count = 0;                       /* DDR-1217 P1: overflow ones too */
    in->size = 0;
    in->flags &= ~(uint32_t)SFS_I_LZ4;
    if (len > 0) {                            /* ... and re-write the content */
        struct sfs_extent_ref ext;
        if (write_extent(c, buf, (uint32_t)len, &ext) != 0) {
            pmm_free_pages((uint64_t)(uintptr_t)buf, bord);
            pmm_free_page(ip);
            return sfs_op_fail(c, &o, -1);
        }
        in->inline_extents[in->extent_count++] = ext;
        in->size = len;
        if (ext.flags & SFS_EXT_LZ4)
            in->flags |= SFS_I_LZ4;
    }
    if (buf)
        pmm_free_pages((uint64_t)(uintptr_t)buf, bord);

    uint64_t niblk = alloc_block(c);          /* CoW the inode, as sfs_write does */
    wr_block(c, niblk, in);
    pmm_free_page(ip);

    struct sfs_leaf_slot s;
    memset(&s, 0, sizeof s);
    s.key = SFS_KEY_INODE | f->cookie;
    s.v.ino.inode_block = niblk;
    if (bt_insert(c, &s))
        return sfs_op_fail(c, &o, -1);
    for (unsigned i = 0; i < onr; i++)            /* DDR-1213 P2c.1: pending */
        free_run(c, ors[i], orc[i]);              /* until the commit        */
    (void)sfs_xext_free(c, f->cookie, onx);       /* DDR-1217 P1; V35: skip */
    int r = sfs_op_end(c, &o, 0);
    if (r != 0)
        return r;
    f->size = len;
    return 0;
}

/* DDR-741: remove a file or an EMPTY directory by tombstoning its DIR entry
 * (inode_num = 0). No B+tree delete and no block reclamation (bounded leak until
 * reformat). Handles both files and dirs through the single vfs_unlink op. */
/* DDR-762-v2: the runs an inode holds (its data extents, then its inode
 * block), read for reclaim. A read failure gives none (a leak, never a
 * corruption). Returns the count, at most 5. DDR-1213 P2c.3: -1 when no
 * page could be had to read it, so an orphan's caller keeps its entry;
 * P2c.4: also when the inode lookup could not get its page; P3.6: and when
 * the lookup or the inode read fails. */
static int sfs_inode_runs(struct sfs_ctx *c, uint64_t ino, uint64_t *rs, uint32_t *rc_,
                          uint32_t *nx) {
    int nr = 0;
    *nx = 0;                                    /* DDR-1217 P1: overflow count */
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    struct sfs_leaf_slot s;
    int lr = bt_search_root(c, c->root_btree, SFS_KEY_INODE | ino, &s);
    if (lr == -ENOMEM || lr == -EIO) {         /* DDR-1213 P3.6: keep orphans */
        pmm_free_page(ip);
        return -1;
    }
    uint64_t iblk = 0;
    if (lr == 0) {
        if (rd_block_chk(c, s.v.ino.inode_block, in) != 0) {
            pmm_free_page(ip);
            return -1;                          /* P3.6: no stale extents */
        }
        iblk = s.v.ino.inode_block;
    }
    if (iblk) {
        unsigned ne = in->extent_count;
        if (ne > 4) ne = 4;                     /* only 4 inline extents exist */
        for (unsigned e = 0; e < ne; e++) {
            rs[nr]  = in->inline_extents[e].block_start;   /* the whole run */
            rc_[nr] = in->inline_extents[e].block_count;
            nr++;
        }
        rs[nr] = iblk; rc_[nr] = 1; nr++;      /* the inode block */
        *nx = in->xext_count;
    }
    pmm_free_page(ip);
    return nr;
}

/* DDR-1217 P1: tombstone ino's overflow records [4, 4 + nx) and queue their
 * runs. Called where the caller queues the inline runs: after the key that
 * stops naming them is in the tree, before the commit. A run is queued only
 * once its record's tombstone is in, so a failed insert leaks the run and
 * never frees blocks a live record names. Returns the tombstones written. */
static uint32_t sfs_xext_free(struct sfs_ctx *c, uint64_t ino, uint32_t nx) {
    uint32_t n = 0;
    if (nx > SFS_MAX_XEXT)                      /* DDR-1246: a count from the disk */
        nx = SFS_MAX_XEXT;
    for (uint32_t i = 0; i < nx; i++) {
        struct sfs_xext x;
        if (xext_get(c, c->root_btree, ino, 4 + i, &x) != 0)
            break;                              /* DDR-1270: no more behind it, whatever nx says; VC7 */
        struct sfs_leaf_slot s;
        memset(&s, 0, sizeof s);
        s.key = sfs_xkey(ino, 4 + i);           /* block_count 0: a tombstone */
        if (bt_insert(c, &s))
            break;                              /* the operation fails as a whole (DDR-1263) */
        free_run(c, x.ref.block_start, x.ref.block_count);
        n++;
    }
    return n;
}

/* DDR-1213 P5.4: read ino's inode block with the device's result. Returns
 * the block, 0 for no record, or -ENOMEM / -EIO (a failed read is neither). */
static long sfs_inode_chk(struct sfs_ctx *c, uint64_t ino, struct sfs_inode *in) {
    struct sfs_leaf_slot s;
    int b = bt_search(c, SFS_KEY_INODE | ino, &s);
    if (b == -ENOMEM || b == -EIO)
        return b;
    if (b != 0)
        return 0;
    if (rd_block_chk(c, s.v.ino.inode_block, in) != 0)
        return -EIO;
    return (long)s.v.ino.inode_block;
}

/* DDR-1213 P5.1: a file's extra names (links - 1) live in the inode's
 * reserved0, 0 on every inode written before P5. P5.4: 0 when the inode has
 * no record, -ENOMEM / -EIO when the count cannot be read. */
static long sfs_extra(struct sfs_ctx *c, uint64_t ino) {
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    long b = sfs_inode_chk(c, ino, in);
    long x = b > 0 ? (long)in->reserved0 : b;
    pmm_free_page(ip);
    return x;
}

/* Move ino's extra-name count by d, copy-on-write, and queue the old inode
 * block. Called last among a transaction's tree changes, so a failure here
 * has queued nothing. No commit. */
static int sfs_set_extra(struct sfs_ctx *c, uint64_t ino, int d) {
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    long b = sfs_inode_chk(c, ino, in);          /* P5.4: checked read */
    uint64_t oiblk = b > 0 ? (uint64_t)b : 0;
    long x = oiblk ? (long)in->reserved0 + d : -1;
    if (x < 0 || x > 65535) {
        pmm_free_page(ip);
        return x > 65535 ? -EMLINK : -EIO;
    }
    in->reserved0 = (uint32_t)x;
    uint64_t niblk = alloc_block(c);
    wr_block(c, niblk, in);
    pmm_free_page(ip);
    struct sfs_leaf_slot s;
    memset(&s, 0, sizeof s);
    s.key = SFS_KEY_INODE | ino;
    s.v.ino.inode_block = niblk;
    if (bt_insert(c, &s))
        return -EIO;
    free_run(c, oiblk, 1);                      /* pending until the commit */
    return 0;
}

/* DDR-1213 P2c.1: a held file goes on the orphan list, published by the
 * commit that removes its last name. A full list keeps it in memory only
 * (freed at its last close; a crash leaks it). */
static void sfs_orphan_add(struct sfs_ctx *c, uint64_t ino) {
    if (c->orphan_count < SFS_MAX_ORPHANS)
        c->orphans[c->orphan_count++] = ino;
    else if (!c->orphan_full_said) {
        c->orphan_full_said = 1;
        kputs("[sfs] orphan list full\r\n");
    }
}

/* DDR-1213 P2b: name_only removes the name (the tombstone) and queues no
 * free: the file is still open, and sfs_release frees it at the last close.
 * Its inode key stays in the tree, so reads through the open fd go on. */
static int sfs_unlink(void *ctx, const char *path, int name_only) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;                            /* DDR-1213 P2a */
    uint64_t parent; const char *name; int len;
    if (sfs_walk(c, path, 0, &parent, &name, &len) != 0)
        return -1;
    uint64_t ino;
    if (sfs_do_lookup(c, parent, name, len, &ino) != 0)
        return -1;                              /* absent or already a tombstone */

    /* A directory may only be removed when empty (no LIVE child of `ino`).
     * DDR-1213 P3.7: a failed type check is returned, not read as "a file". */
    int kind = sfs_kind(c, ino);
    if (kind < 0)
        return kind;
    if (kind) {
        char probe[256]; int cnt = 0;
        int w = sfs_dir_walk(c, ino, 0, &cnt, probe);
        if (w != 0)                             /* DDR-1246: a failed walk is not "empty" */
            return w < 0 ? w : -1;              /* not empty (ENOTEMPTY) */
    }

    /* DDR-762-v2: reclaim the removed inode's blocks (data extents + inode block)
     * as CONTIGUOUS runs. free_run is snapshot-guarded (no-op when a snapshot may
     * reference them). Read the inode before tombstoning; a read failure just
     * skips reclaim (leak, not corruption).
     *
     * DDR-1213 P2a: the runs are READ here but queued only after the tombstone
     * insert below succeeds. Queuing first left a failed insert with the file
     * still named and its blocks on the free list. */
    /* DDR-1213 P5.1: a file with another name loses this one only: the
     * tombstone, then the count lowered, in one commit; nothing is freed or
     * orphaned, and 1 tells the VFS so. V11: skip this block. */
    long extra = kind ? 0 : sfs_extra(c, ino);   /* P5.3: kind from P3.7 */
    if (extra < 0)
        return (int)extra;                       /* P5.4: not "no other name" */
    struct sfs_op o;
    sfs_op_begin(c, &o);                         /* DDR-1263 */
    if (extra > 0) {
        uint64_t dkey = (parent << 32) | (uint64_t)sfs_name_hash32(name, len);
        struct sfs_leaf_slot t;
        memset(&t, 0, sizeof t);
        t.key = dkey;                            /* tombstone */
        return sfs_op_end(c, &o, bt_insert(c, &t) || sfs_set_extra(c, ino, -1) ? -1 : 1);
    }

    uint64_t rs[5]; uint32_t rc_[5]; uint32_t nx = 0;
    int nr = name_only ? 0 : sfs_inode_runs(c, ino, rs, rc_, &nx);   /* -1: none */

    /* Overwrite the name->inode entry with a tombstone (bt_insert replaces). */
    uint64_t dir_key = (parent << 32) | (uint64_t)sfs_name_hash32(name, len);
    struct sfs_leaf_slot s;
    memset(&s, 0, sizeof s);
    s.key = dir_key;
    s.v.dir.inode_num = 0;                       /* tombstone */
    s.v.dir.name_len = 0;
    if (bt_insert(c, &s))
        return sfs_op_fail(c, &o, -1);
    for (int i = 0; i < nr; i++)                 /* DDR-1213 P2a: pending until */
        free_run(c, rs[i], rc_[i]);              /* the commit publishes        */
    if (nr > 0)
        (void)sfs_xext_free(c, ino, nx);         /* DDR-1217 P1; V33: skip */
    /* DDR-1213 P2c.1: a held file goes on the orphan list, published by the
     * same commit as the root without its name. */
    if (name_only)
        sfs_orphan_add(c, ino);
    return sfs_op_end(c, &o, 0);
}

/* DDR-1213 P2b: the last close of a file unlinked while open. Queue its runs
 * and commit, as sfs_unlink does for a file nothing held. A failed mount
 * writes nothing (the runs leak). DDR-1213 P2c.1: the inode is on the
 * orphan list until this commit, so a crash before it leaves the list on disk
 * and the next mount's orphan pass frees the runs. */
static void sfs_release(void *ctx, struct vfs_file *f) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return;
    uint64_t rs[5]; uint32_t rc_[5]; uint32_t nx = 0;
    int nr = sfs_inode_runs(c, f->cookie, rs, rc_, &nx);
    if (nr < 0)
        return;          /* DDR-1213 P2c.3: stays listed; the next mount frees it */
    struct sfs_op o;
    sfs_op_begin(c, &o);     /* DDR-1263: undone, it stays listed as well */
    for (int i = 0; i < nr; i++)
        free_run(c, rs[i], rc_[i]);
    (void)sfs_xext_free(c, f->cookie, nx);       /* DDR-1217 P1 */
    /* DDR-1213 P2c.1: off the list in the same commit that frees its runs. */
    for (uint32_t i = 0; i < c->orphan_count; i++)
        if (c->orphans[i] == f->cookie) {
            c->orphans[i] = c->orphans[--c->orphan_count];
            break;
        }
    (void)sfs_op_end(c, &o, 0);
}

/* DDR-1226: 1 when `path` goes through directory `dir`. SFS gives a directory
 * one name, spelled exactly, and has no "..", so comparing components decides. */
static int sfs_inside(const char *path, const char *dir) {
    for (;;) {
        path = skip_slashes(path);
        dir = skip_slashes(dir);
        int pl = comp_len(path), dl = comp_len(dir);
        if (dl == 0)
            return pl > 0;               /* R3: && *skip_slashes(path + pl) == 0 */
        if (pl != dl || memcmp(path, dir, (size_t)dl) != 0)     /* R2: pl < dl */
            return 0;
        path += dl;
        dir += dl;
    }
}

/* DDR-956: atomic rename. Same contract as sfs_unlink -- the VFS layer already
 * holds the per-mount sleep-mutex, so this function must NOT take it (mnt_lock
 * is not recursive; re-acquiring on this thread would spin against itself).
 *
 * Atomicity: BOTH key changes go into ONE journal transaction. bt_insert stages
 * the new name->inode entry and the old name's tombstone, and a single
 * sfs_commit flushes them together, so a crash replays both or neither. The
 * inode number is REUSED, never copied -- a copy-then-unlink shape would leave
 * the file duplicated in the window between the halves, and a crash there
 * leaves stale data behind. */
static int sfs_rename(void *ctx, const char *old_path, const char *new_path,
                      int dst_held) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;                            /* DDR-1213 P2a */
    uint64_t oparent, nparent;
    const char *oname, *nname;
    int olen, nlen;

    if (sfs_walk(c, old_path, 0, &oparent, &oname, &olen) != 0)
        return -1;                       /* missing source or missing parent */
    if (sfs_walk(c, new_path, 0, &nparent, &nname, &nlen) != 0)
        return -1;                       /* destination parent must exist */
    /* DDR-1226: a directory's name is its only link to the root. Moved into its
     * own tree, it and everything in it would be unreachable. */
    if (sfs_inside(new_path, old_path))  /* R1: 0 && */
        return -EINVAL;

    uint64_t ino;
    if (sfs_do_lookup(c, oparent, oname, olen, &ino) != 0)
        return -1;                       /* absent or already a tombstone */

    uint64_t okey = (oparent << 32) | (uint64_t)sfs_name_hash32(oname, olen);
    uint64_t nkey = (nparent << 32) | (uint64_t)sfs_name_hash32(nname, nlen);
    /* DDR-1213 P3.3 item 5: a live record at the destination's key with a
     * different spelling is another file's only name; replacing it would
     * orphan that file. Refuse, as sfs_do_create does. */
    {
        struct sfs_leaf_slot k;
        int b = bt_search(c, nkey, &k);
        if (b == -ENOMEM || b == -EIO)
            return b;                                       /* P3.5 */
        if (b == 0 && k.v.dir.inode_num != 0) {            /* V7c: skip this */
            int same = k.v.dir.name_len == nlen;
            for (int i = 0; same && i < nlen; i++)
                same = k.v.dir.name[i] == nname[i];
            if (!same)
                return -EEXIST;
        }
    }
    if (okey == nkey)
        return 0;                        /* same entry: POSIX no-op */

    /* A directory source may only move onto an absent or empty destination,
     * mirroring the emptiness rule sfs_unlink applies before removing one. */
    uint64_t dst_ino;
    int dst_file = 0;                    /* DDR-1213 P2c.3: a file is replaced */
    long dextra = 0;                     /* DDR-1213 P5.1: its other names */
    int dl = sfs_do_lookup(c, nparent, nname, nlen, &dst_ino);
    if (dl == -EIO || dl == -ENOMEM)
        return dl;                       /* P3.5: not "absent" */
    if (dl == 0) {
        if (dst_ino == ino)
            return 0;                    /* P5.1: one file, two names: POSIX
                                          * no-op (V17: not this test) */
        int dk = sfs_kind(c, dst_ino);   /* DDR-1213 P3.7 */
        if (dk < 0)
            return dk;
        if (dk) {
            char probe[256]; int cnt = 0;
            int w = sfs_dir_walk(c, dst_ino, 0, &cnt, probe);
            if (w != 0)                  /* DDR-1246: a failed walk is not "empty" */
                return w < 0 ? w : -1;   /* destination directory not empty */
        } else {
            dst_file = 1;
            dextra = sfs_extra(c, dst_ino);
            if (dextra < 0)
                return (int)dextra;      /* P5.4: before any change */
        }
    }

    struct sfs_leaf_slot s;
    /* DDR-1213 P2b.5, DDR-1263: a half-done rename is undone. */
    struct sfs_op o;
    sfs_op_begin(c, &o);

    /* 1: new name -> the SAME inode (bt_insert replaces any existing entry, so
     *    an occupied destination is overwritten inside this transaction). */
    memset(&s, 0, sizeof s);
    s.key = nkey;
    s.v.dir.inode_num = ino;
    s.v.dir.name_len = (uint8_t)nlen;
    for (int i = 0; i < nlen; i++) s.v.dir.name[i] = nname[i];
    if (bt_insert(c, &s))
        return sfs_op_fail(c, &o, -1);

    /* 2: old name -> tombstone, exactly as sfs_unlink writes it. */
    memset(&s, 0, sizeof s);
    s.key = okey;
    s.v.dir.inode_num = 0;
    s.v.dir.name_len = 0;
    if (bt_insert(c, &s))
        return sfs_op_fail(c, &o, -1);   /* the new name goes too */

    /* DDR-1213 P5.1: a replaced file with another name loses this one only
     * (V16: skip). One with no other name: held, it is an orphan from this
     * commit on (P2c.3); not held, its runs are freed by this commit. */
    int kept = 0;
    if (dst_file && dextra > 0) {
        if (sfs_set_extra(c, dst_ino, -1))
            return sfs_op_fail(c, &o, -1);
        kept = 1;
    } else if (dst_file && dst_held) {
        sfs_orphan_add(c, dst_ino);
    } else if (dst_file) {
        uint64_t rs[5]; uint32_t rc_[5]; uint32_t nx = 0;
        int nr = sfs_inode_runs(c, dst_ino, rs, rc_, &nx);
        for (int i = 0; i < nr; i++)
            free_run(c, rs[i], rc_[i]);
        (void)sfs_xext_free(c, dst_ino, nx);     /* DDR-1217 P1 */
    }

    return sfs_op_end(c, &o, kept);      /* ONE commit covers both changes */
}

/* DDR-1213 P5.1: a second name for a file. The new name is inserted, then
 * the count raised (which queues the old inode block last), in one commit; a
 * failure restores the tree as sfs_rename does (P2b.5). */
static int sfs_link(void *ctx, const char *old_path, const char *new_path) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    uint64_t oparent, nparent, ino;
    const char *oname, *nname;
    int olen, nlen;
    if (sfs_walk(c, old_path, 0, &oparent, &oname, &olen) != 0 ||
        sfs_do_lookup(c, oparent, oname, olen, &ino) != 0)
        return -ENOENT;
    int k = sfs_kind(c, ino);                    /* DDR-1213 P5.3 */
    if (k < 0)
        return k;
    if (k)
        return -EPERM;
    if (sfs_walk(c, new_path, 0, &nparent, &nname, &nlen) != 0)
        return -ENOENT;
    if (nlen <= 0 || nlen > 255)
        return -ENAMETOOLONG;
    uint64_t nkey = (nparent << 32) | (uint64_t)sfs_name_hash32(nname, nlen);
    struct sfs_leaf_slot s;
    int pb = bt_search(c, nkey, &s);
    if (pb == -EIO || pb == -ENOMEM)
        return pb;                       /* DDR-1213 P3.5: not "absent" */
    if (pb == 0 && s.v.dir.inode_num != 0)
        return -EEXIST;                  /* a live entry (or hash twin) */
    struct sfs_op o;
    sfs_op_begin(c, &o);                 /* DDR-1263 */
    memset(&s, 0, sizeof s);
    s.key = nkey;
    s.v.dir.inode_num = ino;
    s.v.dir.name_len = (uint8_t)nlen;
    for (int i = 0; i < nlen; i++) s.v.dir.name[i] = nname[i];
    int r = bt_insert(c, &s) ? -EIO : sfs_set_extra(c, ino, 1);   /* V12: 0 */
    return sfs_op_end(c, &o, r);
}

static int sfs_links(void *ctx, const struct vfs_file *f) {
    long x = sfs_extra((struct sfs_ctx *)ctx, f->cookie);
    return x >= 0 ? (int)x + 1 : 1;
}

/* DDR-1216 P2.1 item 4: the stored permission bits, or the default (0644,
 * 0755 for a directory) for an inode written before SFS_MODE_SET existed.
 * A snapshot handle reports the defaults. 0, or -1 if the inode is gone. */
static int sfs_attr(struct sfs_ctx *c, uint64_t ino, uint32_t *mode,
                    uint32_t *uid, uint32_t *gid) {
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    long b = sfs_inode_chk(c, ino, in);
    int r = b < 0 ? (int)b : -ENOENT;           /* DDR-1222 A8: no record, or why */
    if (b > 0) {
        if (in->mode & SFS_MODE_SET)                     /* V26: in->mode always */
            *mode = in->mode & 07777;
        else
            *mode = (in->flags & SFS_INO_DIR) ? 0755 : 0644;
        *uid = in->uid;
        *gid = in->gid;
        r = 0;
    }
    pmm_free_page(ip);
    return r;
}

static int sfs_getattr(void *ctx, const struct vfs_file *f, uint32_t *mode,
                       uint32_t *uid, uint32_t *gid) {
    if (f->dirent_clus != 0)
        return -1;                       /* a snapshot: the caller's defaults */
    return sfs_attr((struct sfs_ctx *)ctx, f->cookie, mode, uid, gid);
}

/* Rewrite ino's inode block copy-on-write with `mode` as stored (own 0) or
 * with uid and gid (own 1, DDR-1222 P1b), and queue the old block once the
 * new one is in the tree. No commit. */
static int sfs_put_attr(struct sfs_ctx *c, uint64_t ino, int own, uint16_t mode,
                        uint32_t uid, uint32_t gid) {
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    long b = sfs_inode_chk(c, ino, in);         /* P2.3: checked read */
    if (b <= 0) {
        pmm_free_page(ip);
        return b == -ENOMEM ? -ENOMEM : -EIO;
    }
    uint64_t oiblk = (uint64_t)b;
    if (own) {
        in->uid = uid;
        in->gid = gid;
    } else {
        in->mode = mode;
    }
    uint64_t niblk = alloc_block(c);
    int w = wr_block(c, niblk, in);
    pmm_free_page(ip);
    if (w != 0)
        return -EIO;                            /* P2.3: before bt_insert */
    struct sfs_leaf_slot s;
    memset(&s, 0, sizeof s);
    s.key = SFS_KEY_INODE | ino;
    s.v.ino.inode_block = niblk;
    if (bt_insert(c, &s))
        return -EIO;
    free_run(c, oiblk, 1);                      /* pending until the commit */
    return 0;
}

static int sfs_setmode(void *ctx, const struct vfs_file *f, uint32_t mode) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    if (f->dirent_clus != 0)
        return -EROFS;                           /* a snapshot */
    struct sfs_op o;
    sfs_op_begin(c, &o);                         /* DDR-1263 */
    return sfs_op_end(c, &o, sfs_put_attr(c, f->cookie, 0,
           (uint16_t)(SFS_MODE_SET | (mode & 07777)), 0, 0));   /* V25: 0 */
}

/* DDR-1222 P1b: SYS_FCHOWN. The same copy-on-write rewrite and commit as
 * sfs_setmode. */
static int sfs_setown(void *ctx, const struct vfs_file *f, uint32_t uid, uint32_t gid) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    if (f->dirent_clus != 0)
        return -EROFS;                           /* a snapshot */
    struct sfs_op o;
    sfs_op_begin(c, &o);                         /* DDR-1263 */
    return sfs_op_end(c, &o, sfs_put_attr(c, f->cookie, 1, 0, uid, gid));
}

/* DDR-1222 A1 item 3: a directory with the caller's mode and owner. Its
 * parent must exist (no mkdir -p). */
static int sfs_mkdir(void *ctx, const char *path, uint32_t mode, uint32_t uid, uint32_t gid) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    uint64_t parent, ino; const char *name; int len;
    if (sfs_walk(c, path, 0, &parent, &name, &len) != 0)
        return -ENOENT;
    if (sfs_do_lookup(c, parent, name, len, &ino) == 0)
        return -EEXIST;
    int r = sfs_do_create_a(c, parent, name, len, 1 /* dir */, mode, uid, gid, 0);
    return r == -1 ? -ENOSPC : r;                /* DDR-1263: else why */
}

/* DDR-1222 A1 items 1, 10: the attributes along path, read only. The root
 * of a volume older than inode blocks for it reads as 0755 0:0. A8: a step
 * that could not read is an error, never "allowed" or "absent". */
static int sfs_pathattr(void *ctx, const char *path,
                        int (*cb)(void *arg, uint32_t mode, uint32_t uid, uint32_t gid, int last),
                        void *arg) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    uint64_t cur = SFS_ROOT_INODE;
    const char *p = skip_slashes(path);
    for (;;) {
        int len = comp_len(p);
        if (len == 0)
            return -ENOENT;
        const char *next = skip_slashes(p + len);
        int fin = (*next == 0);
        uint32_t m, u, g;
        int a = sfs_attr(c, cur, &m, &u, &g);
        if (a == -ENOENT && cur == SFS_ROOT_INODE) {
            m = 0755; u = 0; g = 0;
        } else if (a != 0) {                     /* A8: could not read; A20 */
            return -EIO;
        }
        int r = cb(arg, m, u, g, fin);
        if (r)
            return r;
        uint64_t child;
        int l = sfs_do_lookup(c, cur, p, len, &child);
        if (l == -EIO || l == -ENOMEM)
            return l;                            /* A8: not "absent"; A21, A22 */
        if (l != 0)
            return fin ? 0 : -ENOENT;
        if (fin) {
            if (sfs_attr(c, child, &m, &u, &g) != 0)
                return -EIO;
            return cb(arg, m, u, g, 2);
        }
        if (!sfs_is_dir(c, child))
            return -ENOTDIR;
        cur = child;
        p = next;
    }
}

/* ---- mount / format / register ------------------------------------------- */

/* DDR-1270: may a volume with these numbers be written? New blocks come from `next` on, so it lies
 * behind the four fixed blocks and behind the root. */
static int sfs_counts_ok(const struct sfs_ctx *c, uint64_t root, uint64_t next) {
    return next >= 4 &&                         /* VC1 */
           next > root &&                       /* VC2 */
           c->txn_log_start == SFS_LOG_BLOCK;   /* VC3 */
}

static int sfs_mount(struct blk_device *bd, void **ctx) {
    if (!bd)
        return -1;
    uint64_t page = pmm_alloc_page();
    if (!page)
        return -1;
    rd_block_bd(bd, 0, (void *)(uintptr_t)page);
    struct sfs_superblock *sb = (struct sfs_superblock *)(uintptr_t)page;
    if (sb->magic != SFS_MAGIC || sb->block_size != SFS_BLOCK_SIZE) {
        pmm_free_page(page);
        return -1;
    }
    struct sfs_ctx *c = (struct sfs_ctx *)kmalloc(sizeof(struct sfs_ctx));
    if (!c) { pmm_free_page(page); return -1; }
    c->bd          = bd;
    c->total_blocks = sb->total_blocks;
    c->root_btree  = sb->root_btree;
    c->next_free   = sb->next_free_block;
    c->next_inode  = sb->next_inode;
    c->generation  = sb->generation;
    c->txn_log_start = sb->txn_log_start;
    c->features    = sb->features;          /* DDR-1217 P1: kmalloc doesn't zero */
    c->runs_queued = 0;
    c->in_txn      = 0;
    c->saved_root = c->saved_next_free = c->saved_next_inode = 0;
    c->free_run_count = 0;              /* DDR-762-v2: kmalloc doesn't zero */
    c->free_list_blk  = 0;
    c->pending_run_count = 0;           /* DDR-1213 P2a */
    c->failed = 0;
    c->err = 0;                                  /* DDR-1263 */
    c->orphan_full_said = 0;            /* DDR-1213 P2c.1 */
    c->bad_why = c->bad_said = 0;       /* DDR-1246 */
    c->saved_orphan_count = 0;
    orphans_copy(c->orphans, &c->orphan_count, sb->orphans, sb->orphan_count);
    /* An image from before P2 reads 0 here; the first save allocates it. A
     * value outside the allocated range is not a block this filesystem gave
     * out, so it is dropped (the next save allocates a fresh one). */
    c->free_list_alt = sb->free_list_alt;
    if (!sfs_run_ok(c, c->free_list_alt, 1) || c->free_list_alt == sb->free_extent_tree)
        c->free_list_alt = 0;
    sfs_freelist_load(c, sb->free_extent_tree);   /* DDR-889 (item 31) */
    c->snapshot_count = sb->snapshot_count;
    if (c->snapshot_count > SFS_MAX_SNAPSHOTS)
        c->snapshot_count = SFS_MAX_SNAPSHOTS;
    for (uint32_t i = 0; i < SFS_MAX_SNAPSHOTS; i++)
        c->snapshots[i] = sb->snapshots[i];
    pmm_free_page(page);

    /* Crash recovery: if the journal holds a CRC-valid commit record newer than
     * the superblock (the commit's superblock write was lost), replay it. */
    if (c->txn_log_start) {
        uint64_t jp = pmm_alloc_page();
        if (jp) {
            struct sfs_journal_rec *j = (struct sfs_journal_rec *)(uintptr_t)jp;
            rd_block(c, c->txn_log_start, j);
            /* DDR-1213 P2a: the list that matches the replayed root is the
             * one the record names. The superblock's own list was saved for
             * the old root and can hold runs the transaction allocated.
             * DDR-1213 P2a.3: ext_magic lies outside both CRCs, so a record
             * without a valid second area (magic absent or damaged, area CRC
             * bad, list block invalid) may be a damaged P2 record as well as
             * a pre-P2 one. Either way it replays root and counters with NO
             * free list: every free run leaks (bounded), none is reused. */
            int ext_ok = j->ext_magic == SFS_JOURNAL_EXT_MAGIC &&
                j->ext_crc32 == sfs_crc32((const uint8_t *)j + 56, SFS_JOURNAL_EXT_LEN) &&
                j->free_list_blk != 0 && j->free_list_blk < j->next_free;
            if (j->magic == SFS_JOURNAL_MAGIC &&
                j->crc32 == sfs_crc32((const uint8_t *)j + 8, 40) &&
                j->txn_id > c->generation &&
                sfs_counts_ok(c, j->root_btree, j->next_free)) {   /* DDR-1270; VC4 */
                c->root_btree = j->root_btree;
                c->next_free  = j->next_free;
                c->next_inode = j->next_inode;
                c->generation = j->txn_id - 1;
                if (ext_ok) {
                    uint64_t old_cur = c->free_list_blk, old_alt = c->free_list_alt;
                    sfs_freelist_load(c, j->free_list_blk);
                    c->free_list_alt = (j->free_list_blk == old_cur) ? old_alt : old_cur;
                    /* DDR-1213 P2c.1: the orphans the replayed root leaves. */
                    orphans_copy(c->orphans, &c->orphan_count, j->orphans, j->orphan_count);
                } else {
                    c->free_run_count = 0;     /* the checkpoint names no list */
                    c->free_list_blk  = 0;
                    c->orphan_count   = 0;     /* DDR-1213 P2c.1: they leak */
                    kputs("[sfs] journal record has no valid free-list area: replayed with no free list\r\n");
                }
                /* Checkpoint the recovered state. A failure sets c->failed;
                 * the mount stays readable (the journal holds this state)
                 * and every write returns -EIO (DDR-1213 P2a.2). */
                if (sfs_write_super(c) != 0)
                    kputs("[sfs] replay checkpoint failed: writes return -EIO until remount\r\n");
            }
            pmm_free_page(jp);
        }
    }
    /* DDR-1270: its files can still be read and saved. */
    if (!sfs_counts_ok(c, c->root_btree, c->next_free)) {
        c->failed = 1;
        kputs("[sfs] damaged superblock: writes return -EIO\r\n");
    }
    /* DDR-1213 P2a.2: what this mount knows is on disk (the superblock, or
     * the journal record just replayed). */
    c->pub_root       = c->root_btree;
    c->pub_next_free  = c->next_free;
    c->pub_next_inode = c->next_inode;
    /* DDR-1213 P2c.1: an inode number of 0 is not one this code listed. */
    for (uint32_t i = 0; i < c->orphan_count; )
        if (c->orphans[i] == 0)
            c->orphans[i] = c->orphans[--c->orphan_count];
        else
            i++;
    orphans_copy(c->pub_orphans, &c->pub_orphan_count, c->orphans, c->orphan_count);

    /* DDR-1213 P2c.1: the orphan pass. Each listed inode's runs are queued,
     * the list is emptied, and one commit publishes both. A pass cut short
     * runs again from the same published state. */
    if (c->orphan_count && !c->failed) {
        uint32_t n = c->orphan_count, kept = 0;
        struct sfs_op o;
        sfs_op_begin(c, &o);                     /* DDR-1263 */
        for (uint32_t i = 0; i < n; i++) {
            uint64_t rs[5]; uint32_t rc_[5]; uint32_t nx = 0;
            int nr = sfs_inode_runs(c, c->orphans[i], rs, rc_, &nx);
            if (nr < 0) {                        /* DDR-1213 P2c.3: retried at */
                c->orphans[kept++] = c->orphans[i];   /* the next mount        */
                continue;
            }
            for (int k = 0; k < nr; k++)
                free_run(c, rs[k], rc_[k]);
            (void)sfs_xext_free(c, c->orphans[i], nx);   /* DDR-1217 P1 */
        }
        c->orphan_count = kept;
        int prc = sfs_op_end(c, &o, 0);
        kline k; kline_init(&k);                   /* DDR-1055 A1 */
        kline_s(&k, "[sfs] orphan pass n="); kline_d(&k, n);
        kline_s(&k, prc == 0 ? "\r\n" : " commit failed\r\n");
        kline_emit(&k);
    }

    /* DDR-953 STEP 1-A: record every ctx birth (pointer + its bd). */
    kputs("[sfs] mount ctx="); kputhex((uint64_t)(uintptr_t)c);
    kputs(" bd=");             kputhex((uint64_t)(uintptr_t)c->bd);
    kputs(" caller=");         kputhex(kaslr_unslide((uint64_t)(uintptr_t)__builtin_return_address(0)));
    /* `live` is the count of SFS contexts mounted and not yet umounted. It is
     * the discriminator for the FSRM family (`FSRM FAIL: created file did not
     * persist`, build_status "A FOURTH intermittent family"): the ring-3 FSRM
     * probe holds the root mount while the sfs.c self-tests mount their OWN
     * context on the SAME block device and write to it. Two contexts carry two
     * independent superblock / free-tree / allocator states, so concurrent
     * writes clobber each other's metadata and an already-created file becomes
     * unfindable on reopen — which is what that probe reports.
     *
     * live >= 2 at the failure means the contexts genuinely coexisted;
     * live == 1 throughout refutes the shared-device reading and points at a
     * ctx-lifetime bug instead (DDR-953). Atomic because mounts happen on
     * several CPUs and a torn count would be worse than no count. */
    kputs(" live=");           kputdec((uint64_t)__atomic_add_fetch(&g_sfs_live, 1, __ATOMIC_SEQ_CST));
    kputs("\r\n");
    *ctx = c;
    return 0;
}

/* DDR-762-v2: read the committed high-water block off the device (see sfs.h). */
/* DDR-889 (item 31): read the PERSISTED free list straight off the device and
 * report how many runs it holds, or -1 if the superblock names no list / the
 * block does not identify itself.
 *
 * This exists because the obvious test — unmount, remount, watch reuse — does
 * not discriminate: vfs_mount() returns the cached mount, so the in-memory
 * runs survive and the measurement is the same either way (grew=9 vs grew=10,
 * measured). Reading the device is a smaller claim, but it is a TRUE one.
 */
long sfs_read_freelist_count(struct blk_device *bd) {
    uint64_t page = pmm_alloc_page();
    if (!page)
        return -1;
    struct sfs_superblock *sb = (struct sfs_superblock *)(uintptr_t)page;
    rd_block_bd(bd, 0, sb);
    if (sb->magic != SFS_MAGIC || sb->free_extent_tree == 0) {
        pmm_free_page(page);
        return -1;
    }
    uint64_t root = sb->free_extent_tree;
    struct sfs_freelist_disk *fl = (struct sfs_freelist_disk *)(uintptr_t)page;
    rd_block_bd(bd, root, fl);
    long n = (fl->magic == SFS_FREELIST_MAGIC && fl->count <= 254)
           ? (long)fl->count : -1;
    pmm_free_page(page);
    return n;
}

uint64_t sfs_read_next_free(struct blk_device *bd) {
    if (!bd)
        return 0;
    uint64_t page = pmm_alloc_page();
    if (!page)
        return 0;
    rd_block_bd(bd, 0, (void *)(uintptr_t)page);
    struct sfs_superblock *sb = (struct sfs_superblock *)(uintptr_t)page;
    uint64_t nf = (sb->magic == SFS_MAGIC) ? sb->next_free_block : 0;
    pmm_free_page(page);
    return nf;
}

int sfs_format(struct blk_device *bd) {
    if (!bd || bd->capacity_sectors < SFS_SECTORS_PER_BLOCK * 3)
        return -1;
    uint64_t total = bd->capacity_sectors / SFS_SECTORS_PER_BLOCK;
    uint64_t page = pmm_alloc_page();
    if (!page)
        return -1;
    uint8_t *b = (uint8_t *)(uintptr_t)page;

    /* Layout: 0 superblock, 1 root B+tree leaf, 2 root inode, 3 journal;
     * data/metadata allocate from block 4 upward. */
    memset(b, 0, SFS_BLOCK_SIZE);
    struct sfs_superblock *sb = (struct sfs_superblock *)b;
    sb->magic            = SFS_MAGIC;
    sb->version          = SFS_VERSION;
    sb->block_size       = SFS_BLOCK_SIZE;
    sb->total_blocks     = total;
    sb->root_btree       = 1;
    sb->generation       = 1;
    sb->next_free_block  = 4;
    sb->next_inode       = SFS_ROOT_INODE + 1;
    sb->txn_log_start    = 3;
    sb->txn_log_blocks   = 1;
    sb->free_block_count = total > 4 ? total - 4 : 0;
    wr_block_bd(bd, 0, b);

    /* block 1: root B+tree leaf holding the root directory's inode entry */
    memset(b, 0, SFS_BLOCK_SIZE);
    struct sfs_node *root = (struct sfs_node *)b;
    root->flags = SFS_NODE_LEAF;
    root->nkeys = 1;
    root->generation = 1;
    root->u.leaf[0].key = SFS_KEY_INODE | SFS_ROOT_INODE;
    root->u.leaf[0].v.ino.inode_block = 2;
    wr_block_bd(bd, 1, b);

    /* block 2: root directory inode */
    memset(b, 0, SFS_BLOCK_SIZE);
    struct sfs_inode *rin = (struct sfs_inode *)b;
    rin->flags = SFS_I_DIR;
    rin->mode = (uint16_t)(SFS_MODE_SET | 0755);   /* DDR-1216 P2 */
    wr_block_bd(bd, 2, b);

    /* block 3: journal — zeroed (no pending transaction) */
    memset(b, 0, SFS_BLOCK_SIZE);
    wr_block_bd(bd, 3, b);

    pmm_free_page(page);
    /* DDR-1143 §10.2: a freshly formatted volume is durable before first use
     * (the installer formats and then relies on it across a reboot). */
    sfs_barrier_bd(bd);
    return 0;
}

/* ---- snapshots (slice 4h) ------------------------------------------------ */

/* Capture the current tree as an immutable snapshot; returns its id (0 on full).
 * CoW + the non-reclaiming high-water allocator guarantee the captured root and
 * everything reachable from it stay valid (snapshot GC awaits the free-space
 * tree). */
static uint64_t sfs_snapshot(struct sfs_ctx *c) {
    if (c->snapshot_count >= SFS_MAX_SNAPSHOTS)
        return 0;
    uint64_t id = c->generation;
    c->snapshots[c->snapshot_count].id   = id;
    c->snapshots[c->snapshot_count].root = c->root_btree;
    c->snapshot_count++;
    if (sfs_publish(c, 0, SFS_CRASH_NONE) != 0) {   /* DDR-1213 P2a */
        c->snapshot_count--;        /* P2a.2: an unpublished snapshot is not kept */
        return 0;
    }
    return id;
}

/* Open a file as it existed in snapshot `snap_id` (read-only). */
static int sfs_open_version(struct sfs_ctx *c, const char *path, uint64_t snap_id,
                           struct vfs_file *out) {
    uint64_t sroot = 0;
    for (uint32_t i = 0; i < c->snapshot_count; i++)
        if (c->snapshots[i].id == snap_id) { sroot = c->snapshots[i].root; break; }
    if (!sroot)
        return -1;
    const char *name = skip_slashes(path);
    int len = name_len_of(name);
    if (len <= 0 || len > 255)
        return -1;
    uint64_t dir_key = (SFS_ROOT_INODE << 32) | (uint64_t)sfs_name_hash32(name, len);
    struct sfs_leaf_slot s;
    if (bt_search_root(c, sroot, dir_key, &s) != 0)
        return -1;
    if (s.v.dir.name_len != len)
        return -1;
    for (int i = 0; i < len; i++)
        if (s.v.dir.name[i] != name[i])
            return -1;
    uint64_t ino = s.v.dir.inode_num;
    uint64_t ip = pmm_alloc_page();
    if (!ip) return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (!inode_block_of_root(c, sroot, ino, in)) { pmm_free_page(ip); return -1; }
    out->size = in->size;
    out->cookie = (uint32_t)ino;
    out->dirent_clus = sroot;          /* read this version through the snapshot root */
    out->dirent_off = 0;
    pmm_free_page(ip);
    return 0;
}

/* Snapshot self-test (slice 4h, destructive). Returns bit0 snapshot-intact,
 * bit1 current-reflects-v2; 3 = passed. */
int sfs_selftest_snapshot(struct blk_device *bd) {
    void *ctx;
    struct sfs_ctx *c;
    int result = 0;

    if (sfs_format(bd) != 0) return -1;
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;

    uint64_t a = pmm_alloc_page(), b = pmm_alloc_page();
    if (!a || !b) { sfs_umount(c); return -1; }
    uint8_t *pa = (uint8_t *)(uintptr_t)a, *pb = (uint8_t *)(uintptr_t)b;
    for (int i = 0; i < 4096; i++) pa[i] = (uint8_t)(i * 13 + 1);   /* v1 pattern */

    /* v1: create VER and write 4 KiB of pattern A. */
    struct vfs_file f;
    if (sfs_create(c, "VER", &f) != 0) { sfs_umount(c); return -1; }
    if (sfs_write(c, &f, 0, pa, 4096) != 4096) { sfs_umount(c); return -1; }

    /* snapshot, then grow to v2 by appending a different 4 KiB. */
    uint64_t snap = sfs_snapshot(c);
    struct vfs_file cur;
    if (sfs_open(c, "VER", &cur) != 0) { sfs_umount(c); return -1; }
    for (int i = 0; i < 4096; i++) pb[i] = (uint8_t)(i * 7 + 99);   /* v2 tail */
    sfs_write(c, &cur, 4096, pb, 4096);

    /* read v1 back through the snapshot: must be 4 KiB of pattern A, unchanged. */
    struct vfs_file v1;
    if (sfs_open_version(c, "VER", snap, &v1) == 0 && v1.size == 4096) {
        uint64_t r = pmm_alloc_page();
        if (r) {
            uint8_t *pr = (uint8_t *)(uintptr_t)r;
            int n = sfs_read(c, &v1, 0, pr, 4096);
            if (n == 4096 && memcmp(pr, pa, 4096) == 0)
                result |= 1;                       /* snapshot intact */
            pmm_free_page(r);
        }
    }
    /* current must reflect v2 (size 8192). */
    struct vfs_file v2;
    if (sfs_open(c, "VER", &v2) == 0 && v2.size == 8192)
        result |= 2;

    pmm_free_page(a);
    pmm_free_page(b);
    sfs_umount(c);
    return result;
}

/* ---- metadata tags (slice 4i) -------------------------------------------- */
/* Each inode carries a ~4 KiB tag region (agent provenance, confidence, version
 * vectors — populated by Layer 6). Conceptually CAP_FS_SFS_ADMIN for writes. */
static int sfs_set_tag(struct sfs_ctx *c, uint64_t ino, const void *data, uint32_t len) {
    if (c->failed)
        return -EIO;                            /* DDR-1213 P2a */
    struct sfs_inode probe;
    if (len > sizeof probe.tag)
        return -1;
    uint64_t ip = pmm_alloc_page();
    if (!ip) return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (!inode_block_of(c, ino, in)) { pmm_free_page(ip); return -1; }
    memset(in->tag, 0, sizeof in->tag);
    memcpy(in->tag, data, len);
    struct sfs_op o;
    sfs_op_begin(c, &o);                          /* DDR-1263 */
    uint64_t niblk = alloc_block(c);
    wr_block(c, niblk, in);
    pmm_free_page(ip);
    struct sfs_leaf_slot s;
    memset(&s, 0, sizeof s);
    s.key = SFS_KEY_INODE | ino;
    s.v.ino.inode_block = niblk;
    return sfs_op_end(c, &o, bt_insert(c, &s) ? -1 : 0);
}
static int sfs_get_tag(struct sfs_ctx *c, uint64_t ino, void *out, uint32_t len) {
    struct sfs_inode probe;
    if (len > sizeof probe.tag)
        return -1;
    uint64_t ip = pmm_alloc_page();
    if (!ip) return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (!inode_block_of(c, ino, in)) { pmm_free_page(ip); return -1; }
    memcpy(out, in->tag, len);
    pmm_free_page(ip);
    return 0;
}

/* LZ4 + tag self-test (slice 4i, destructive). 7 = all passed. */
/* DDR-1217 P1 self-test (destructive): files of 12 appends of 3000 B, so 4
 * inline and 8 overflow extents. Prints the X4, X6, X5, X3 lines; returns a
 * bitmask (1 X4, 2 X5, 4 X3, 8 X6), 15 when all hold. */
#define XST_PART 3000u
#define XST_N    12u
static void xst_fill(uint8_t *w) {
    uint32_t x = 0x9E3779B9u;                  /* not compressible: raw extents */
    for (uint32_t i = 0; i < XST_PART * XST_N; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        w[i] = (uint8_t)x;
    }
}

static int xst_write12(struct sfs_ctx *c, const char *name, const uint8_t *w,
                       struct vfs_file *f) {
    if (sfs_create(c, name, f) != 0)
        return -1;
    for (uint32_t e = 0; e < XST_N; e++)
        if (sfs_write(c, f, (uint64_t)e * XST_PART, w + e * XST_PART, XST_PART) !=
            (int)XST_PART)
            return -1;
    return 0;
}

static void xst_line(const char *arm, const char *a, uint64_t va, const char *b,
                     uint64_t vb, const char *d, uint64_t vd) {
    kline k; kline_init(&k);
    kline_s(&k, "[sfs] xext "); kline_s(&k, arm);
    kline_s(&k, a); kline_d(&k, va);
    kline_s(&k, b); kline_d(&k, vb);
    kline_s(&k, d); kline_d(&k, vd);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

int sfs_selftest_xext(struct blk_device *bd) {
    void *ctx;
    int result = 0;
    if (sfs_format(bd) != 0 || sfs_mount(bd, &ctx) != 0)
        return -1;
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t wp = pmm_alloc_pages(4), rp = pmm_alloc_pages(4), ip = pmm_alloc_page();
    if (!wp || !rp || !ip) {
        if (wp) pmm_free_pages(wp, 4);
        if (rp) pmm_free_pages(rp, 4);
        if (ip) pmm_free_page(ip);
        sfs_umount(c);
        return -1;
    }
    uint8_t *w = (uint8_t *)(uintptr_t)wp, *r = (uint8_t *)(uintptr_t)rp;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    const uint32_t total = XST_PART * XST_N;
    xst_fill(w);

    /* X4: write, unmount, mount, read back; the count and the bit survive. */
    struct vfs_file f;
    uint64_t rd = 0, cnt = 0, feat = 0;
    if (xst_write12(c, "XA", w, &f) == 0) {
        sfs_umount(c);
        if (sfs_mount(bd, &ctx) != 0) {
            pmm_free_pages(wp, 4); pmm_free_pages(rp, 4); pmm_free_page(ip);
            return -1;
        }
        c = (struct sfs_ctx *)ctx;
        if (sfs_open(c, "XA", &f) == 0) {
            memset(r, 0, total);
            rd = sfs_read(c, &f, 0, r, total) == (int)total && memcmp(r, w, total) == 0;
            if (inode_block_of(c, f.cookie, in))
                cnt = in->xext_count;
            feat = (c->features & SFS_FEAT_XEXT) != 0;
        }
    }
    xst_line("X4", " rd=", rd, " cnt=", cnt, " feat=", feat);
    if (rd && cnt == 8 && feat)
        result |= 1;

    /* X6 (DDR-1217 §2.9): 20 B read straight from sfs_read (no page cache),
     * starting 10 B before overflow extents 5, 7 and 11, so the search must
     * find the extent before the boundary. */
    uint64_t x6 = 0;
    if (rd) {
        static const uint32_t at[3] = { 5, 7, 11 };
        for (int k = 0; k < 3; k++) {
            uint64_t o = (uint64_t)at[k] * XST_PART - 10;
            memset(r, 0, 20);
            if (sfs_read(c, &f, o, r, 20) == 20 && memcmp(r, w + o, 20) == 0)
                x6++;
        }
    }
    {
        kline k; kline_init(&k);
        kline_s(&k, "[sfs] xext X6 ok="); kline_d(&k, x6);
        kline_s(&k, " .\r\n");
        kline_emit(&k);
    }
    if (x6 == 3)
        result |= 8;

    /* X5: truncate to 6000 B (inside the inline part): size, content, and
     * all 13 old runs (4 inline, 8 overflow, the inode block) queued. */
    uint64_t size = 0, ok = 0, runs = 0;
    if (rd) {
        uint64_t q0 = c->runs_queued;
        if (sfs_truncate(c, &f, 6000) == 0) {
            runs = c->runs_queued - q0;
            if (inode_block_of(c, f.cookie, in))
                size = in->size;
            memset(r, 0, total);
            ok = sfs_read(c, &f, 0, r, 6000) == 6000 && memcmp(r, w, 6000) == 0;
        }
    }
    xst_line("X5", " size=", size, " ok=", ok, " runs=", runs);
    if (size == 6000 && ok && runs == 13)
        result |= 2;

    /* X3: unlink a 12-extent file; its 8 overflow records are tombstones and
     * its 13 runs are queued. */
    struct vfs_file g;
    uint64_t tomb = 0;
    runs = 0;
    if (xst_write12(c, "XB", w, &g) == 0) {
        uint64_t ino = g.cookie, q0 = c->runs_queued;
        if (sfs_unlink(c, "XB", 0) == 0) {
            runs = c->runs_queued - q0;
            for (uint32_t i = 0; i < XST_N - 4; i++) {
                struct sfs_leaf_slot s;
                if (bt_search_root(c, c->root_btree, sfs_xkey(ino, 4 + i), &s) == 0 &&
                    s.v.xext.ref.block_count == 0)
                    tomb++;
            }
        }
    }
    xst_line("X3", " tomb=", tomb, " runs=", runs, " n=", XST_N);
    if (tomb == 8 && runs == 13)
        result |= 4;

    pmm_free_pages(wp, 4);
    pmm_free_pages(rp, 4);
    pmm_free_page(ip);
    sfs_umount(c);
    return result;
}

int sfs_selftest_lz4(struct blk_device *bd) {
    void *ctx;
    struct sfs_ctx *c;
    int result = 0;
    if (sfs_format(bd) != 0) return -1;
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;

    uint64_t sp = pmm_alloc_pages(5), rp = pmm_alloc_pages(5);   /* 128 KiB each */
    if (!sp || !rp) {
        if (sp) pmm_free_pages(sp, 5);
        if (rp) pmm_free_pages(rp, 5);
        sfs_umount(c);
        return -1;
    }
    uint8_t *s = (uint8_t *)(uintptr_t)sp, *r = (uint8_t *)(uintptr_t)rp;
    static const char pat[7] = { 'P','R','A','D','Y','O','S' };
    for (int i = 0; i < 131072; i++) s[i] = (uint8_t)pat[i % 7];

    struct vfs_file f;
    if (sfs_create(c, "BIGZ", &f) == 0 && sfs_write(c, &f, 0, s, 131072) == 131072) {
        uint64_t ip = pmm_alloc_page();
        if (ip) {
            struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
            if (inode_block_of(c, f.cookie, in) && (in->flags & SFS_I_LZ4) &&
                in->inline_extents[0].block_count < 32)
                result |= 1;                       /* compressed into <32 blocks */
            pmm_free_page(ip);
        }
        struct vfs_file rf;
        if (sfs_open(c, "BIGZ", &rf) == 0 && rf.size == 131072 &&
            sfs_read(c, &rf, 0, r, 131072) == 131072 && memcmp(s, r, 131072) == 0)
            result |= 2;                           /* readback byte-exact */

        const char tag[24] = "agent-provenance-tag-v1";
        if (sfs_set_tag(c, f.cookie, tag, 24) == 0) {
            uint64_t ino = f.cookie;
            sfs_umount(c);
            c = 0;
            if (sfs_mount(bd, &ctx) == 0) {
                c = (struct sfs_ctx *)ctx;
                char tg[24];
                if (sfs_get_tag(c, ino, tg, 24) == 0 && memcmp(tg, tag, 24) == 0)
                    result |= 4;                   /* tag survived remount */
            }
        }
    }
    pmm_free_pages(sp, 5);
    pmm_free_pages(rp, 5);
    if (c) sfs_umount(c);
    return result;
}

/* End-to-end journal verification with real mount/unmount cycles (slice 4g).
 * Destructive: reformats the device. Returns a 3-bit result (7 == all passed). */
/* ---- DDR-1213 P2a: self-test helpers for sfs_selftest_journal ------------ */

/* 64 KiB of xorshift bytes from `seed`: LZ4 cannot shrink them, so the file
 * is one extent of exactly 16 blocks. */
static void st_fill(uint8_t *w, uint32_t seed) {
    uint32_t x = seed * 2654435761u + 1u;
    for (uint32_t i = 0; i < 65536; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        w[i] = (uint8_t)(x >> 8);
    }
}

/* Create `name`, write `len` bytes (at most 64 KiB) from `seed`; report its
 * run and inode block. */
static int st_putn(struct sfs_ctx *c, const char *name, uint32_t seed, uint8_t *w,
                   uint32_t len, uint64_t *run, uint32_t *nblk, uint64_t *iblk) {
    struct vfs_file f;
    st_fill(w, seed);
    if (sfs_create(c, name, &f) != 0 || sfs_write(c, &f, 0, w, len) != (int)len)
        return -1;
    uint64_t ip = pmm_alloc_page();
    if (!ip) return -1;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    int rc = -1;
    uint64_t b = inode_block_of(c, f.cookie, in);
    if (b && in->extent_count == 1) {
        *run  = in->inline_extents[0].block_start;
        *nblk = in->inline_extents[0].block_count;
        *iblk = b;
        rc = 0;
    }
    pmm_free_page(ip);
    return rc;
}

/* Create `name` and write 64 KiB (one 16-block run). */
static int st_put(struct sfs_ctx *c, const char *name, uint32_t seed, uint8_t *w,
                  uint64_t *run, uint32_t *nblk, uint64_t *iblk) {
    return st_putn(c, name, seed, w, 65536, run, nblk, iblk);
}

/* CRC32 of the whole of `name`, read through a fresh open. */
static int st_crc(struct sfs_ctx *c, const char *name, uint8_t *r, uint32_t *crc) {
    struct vfs_file f;
    if (sfs_open(c, name, &f) != 0 || f.size != 65536 ||
        sfs_read(c, &f, 0, r, 65536) != 65536)
        return -1;
    *crc = sfs_crc32(r, 65536);
    return 0;
}

/* Does the in-memory free list (as loaded at mount) hold any of [s, s+n)? */
static int st_listed(struct sfs_ctx *c, uint64_t s0, uint32_t n) {
    for (uint32_t i = 0; i < c->free_run_count; i++) {
        uint64_t a = c->free_runs[i].start, e = a + c->free_runs[i].count;
        if (s0 < e && a < s0 + n)
            return 1;
    }
    return 0;
}

/* DDR-1213 P2a.2: is any of [s, s+n) among the runs freed in memory, pending
 * or free? (Where a freed run waits is the subject of I8, not of I9.) */
static int st_staged(struct sfs_ctx *c, uint64_t s0, uint32_t n) {
    if (st_listed(c, s0, n))
        return 1;
    for (uint32_t i = 0; i < c->pending_run_count; i++) {
        uint64_t a = c->pending_runs[i].start, e = a + c->pending_runs[i].count;
        if (s0 < e && a < s0 + n)
            return 1;
    }
    return 0;
}

/* DDR-1213 P2a.2/P2a.3: the I10, I10b and I10c setup. D (one 8-block run)
 * and C (one 16-block run) are freed in plain commits; a transaction then
 * writes B, which must take C's run. Leaves the transaction open. */
static int st_reuse_setup(struct sfs_ctx *c, uint8_t *w, uint64_t *d0, uint32_t *dn,
                          uint64_t *b0, uint32_t *bn, uint64_t *bi) {
    uint64_t c0 = 0, x = 0; uint32_t cn = 0;
    return st_putn(c, "D", 8, w, 32768, d0, dn, &x) == 0 && *dn == 8 &&
           sfs_unlink(c, "D", 0) == 0 &&
           st_put(c, "C", 4, w, &c0, &cn, &x) == 0 && cn == 16 &&
           sfs_unlink(c, "C", 0) == 0 && sfs_txn_begin(c) == 0 &&
           st_put(c, "B", 5, w, b0, bn, bi) == 0 && *b0 == c0;
}

/* DDR-1213 P2a.3: damage the on-disk journal record's ext_magic only. */
static int st_damage_magic(struct sfs_ctx *c) {
    uint64_t jp = pmm_alloc_page();
    int done = 0;
    if (!jp) return 0;
    struct sfs_journal_rec *j = (struct sfs_journal_rec *)(uintptr_t)jp;
    rd_block(c, c->txn_log_start, j);
    if (j->ext_magic == SFS_JOURNAL_EXT_MAGIC) {
        j->ext_magic ^= 0x01000000u;
        done = wr_block(c, c->txn_log_start, j) == 0;
    }
    pmm_free_page(jp);
    return done;
}

/* The free-list block the ON-DISK superblock names. */
static uint64_t st_sb_list(struct sfs_ctx *c) {
    uint64_t page = pmm_alloc_page(), v = 0;
    if (!page) return 0;
    rd_block(c, 0, (void *)(uintptr_t)page);
    v = ((struct sfs_superblock *)(uintptr_t)page)->free_extent_tree;
    pmm_free_page(page);
    return v;
}

/* The free-list block the ON-DISK journal record names (0: no valid area). */
static uint64_t st_journal_list(struct sfs_ctx *c) {
    uint64_t page = pmm_alloc_page(), v = 0;
    if (!page) return 0;
    struct sfs_journal_rec *j = (struct sfs_journal_rec *)(uintptr_t)page;
    rd_block(c, c->txn_log_start, j);
    if (j->ext_magic == SFS_JOURNAL_EXT_MAGIC &&
        j->ext_crc32 == sfs_crc32((const uint8_t *)j + 56, SFS_JOURNAL_EXT_LEN))
        v = j->free_list_blk;
    pmm_free_page(page);
    return v;
}

/* DDR-1213 P2c.1: the orphan count the ON-DISK superblock (jr=0) or journal
 * record's second area (jr=1) names; -1 when the record has no valid area. */
static long st_disk_orphans(struct sfs_ctx *c, int jr) {
    uint64_t page = pmm_alloc_page();
    long v = -1;
    if (!page) return -1;
    rd_block(c, jr ? c->txn_log_start : 0, (void *)(uintptr_t)page);
    if (!jr) {
        v = ((struct sfs_superblock *)(uintptr_t)page)->orphan_count;
    } else {
        struct sfs_journal_rec *j = (struct sfs_journal_rec *)(uintptr_t)page;
        if (j->ext_magic == SFS_JOURNAL_EXT_MAGIC &&
            j->ext_crc32 == sfs_crc32((const uint8_t *)j + 56, SFS_JOURNAL_EXT_LEN))
            v = j->orphan_count;
    }
    pmm_free_page(page);
    return v;
}

/* DDR-1213 P2a.5: self-test only, compiled for size; LOCKDEP=1 has a few
 * bytes of .text before the next 4 KiB step of the size gate. */
__attribute__((minsize)) int sfs_selftest_journal(struct blk_device *bd) {
    void *ctx;
    struct sfs_ctx *c;
    uint64_t ino;
    int result = 0;

    /* (1) abort discards: create in a txn, abort, remount -> must be absent. */
    if (sfs_format(bd) != 0) return -1;
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;
    sfs_txn_begin(c);
    sfs_do_create(c, SFS_ROOT_INODE, "AAA", 3, 0, &ino);
    sfs_txn_abort(c);
    sfs_umount(c);
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;
    if (sfs_do_lookup(c, SFS_ROOT_INODE, "AAA", 3, &ino) != 0)
        result |= 1;                                  /* absent: abort worked */
    sfs_umount(c);

    /* (2) commit persists: create in a txn, commit, remount -> must be present. */
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;
    sfs_txn_begin(c);
    sfs_do_create(c, SFS_ROOT_INODE, "BBB", 3, 0, &ino);
    sfs_txn_commit(c);
    sfs_umount(c);
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;
    if (sfs_do_lookup(c, SFS_ROOT_INODE, "BBB", 3, &ino) == 0)
        result |= 2;                                  /* present: commit worked */
    sfs_umount(c);

    /* (3) torn-commit replay: write the journal but NOT the superblock (crash
     *     between the two), remount -> recovery must replay the record. */
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;
    sfs_txn_begin(c);
    sfs_do_create(c, SFS_ROOT_INODE, "CCC", 3, 0, &ino);
    c->in_txn = 0;
    sfs_journal_write(c);                              /* journal only ... */
    sfs_umount(c);                                     /* ... superblock lost */
    if (sfs_mount(bd, &ctx) != 0) return -1;
    c = (struct sfs_ctx *)ctx;
    if (sfs_do_lookup(c, SFS_ROOT_INODE, "CCC", 3, &ino) == 0)
        result |= 4;                                  /* present via replay */
    sfs_umount(c);

    /* DDR-1213 P2a: steps (4) to (7), arms I8, I9, I10, I10b. Each prints its
     * own line, so a mutant's red shows on its own arm. Each step formats the
     * device first, so it depends on no earlier step. */
    uint64_t wp = pmm_alloc_pages(4), rp = pmm_alloc_pages(4);   /* 64 KiB each */
    if (!wp || !rp) {
        if (wp) pmm_free_pages(wp, 4);
        if (rp) pmm_free_pages(rp, 4);
        return result;
    }
    uint8_t *w = (uint8_t *)(uintptr_t)wp, *r = (uint8_t *)(uintptr_t)rp;
    int ok;

    /* (4) I8, bit 8: a run freed inside a transaction is not reused before the
     *     commit. A (64 KiB, one 16-block run) is unlinked in a transaction and
     *     B, also 16 blocks, is written; the allocator is exact-fit, so without
     *     the pending list B takes A's run. Abort; A must read back intact. */
    ok = 0;
    if (sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
        c = (struct sfs_ctx *)ctx;
        uint64_t a0 = 0, ai = 0; uint32_t an = 0;
        uint32_t crc_a = 0;
        int set = st_put(c, "A8", 1, w, &a0, &an, &ai) == 0 &&
                  an == 16 && c->snapshot_count == 0 &&
                  st_crc(c, "A8", r, &crc_a) == 0;
        if (!set) {
            kputs("[sfs] txnfree FAIL reason=setup\r\n");
        } else {
            uint64_t b0 = 0, bi = 0; uint32_t bn = 0, crc2 = 0;
            /* DDR-1213 P2a.2: every step must succeed, or the arm says so. */
            int steps = sfs_txn_begin(c) == 0;
            steps = steps && sfs_unlink(c, "A8", 0) == 0;
            steps = steps && st_put(c, "B8", 2, w, &b0, &bn, &bi) == 0 && bn == 16;
            int ab = c->in_txn ? sfs_txn_abort(c) : -1;
            if (!steps || ab != 0) {
                kputs("[sfs] txnfree FAIL reason=steps\r\n");
            } else {
                ok = st_crc(c, "A8", r, &crc2) == 0 && crc2 == crc_a;
                kline k; kline_init(&k);           /* DDR-1055 A1 */
                kline_s(&k, "[sfs] txnfree a_ok="); kline_d(&k, (uint64_t)ok);
                kline_s(&k, "\r\n");
                kline_emit(&k);
            }
        }
        sfs_umount(c);
    }
    if (ok) result |= 8;

    /* (5) I9, bit 16: a plain commit that crashes between the list save and
     *     the superblock write. The unlinked file's runs are in the saved list;
     *     the published superblock must still name a list without them. */
    ok = 0;
    if (sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
        c = (struct sfs_ctx *)ctx;
        uint64_t a0 = 0, ai = 0; uint32_t an = 0, crc_a = 0, crc2 = 0;
        int set = st_put(c, "A9", 3, w, &a0, &an, &ai) == 0 && an == 16 &&
                  st_crc(c, "A9", r, &crc_a) == 0 && st_sb_list(c) != 0;
        if (!set) {
            kputs("[sfs] cowlist crash FAIL reason=setup\r\n");
            sfs_umount(c);
        } else {
            c->in_txn = 1;                     /* unlink without its commit ... */
            int un = sfs_unlink(c, "A9", 0);
            c->in_txn = 0;
            /* DDR-1213 P2a.2: the arm must reach the crash point with A9's run
             * freed in memory, or it says so. */
            if (un != 0 || !st_staged(c, a0, an) ||
                sfs_publish(c, 0, SFS_CRASH_AFTER_SAVE) != 0) {   /* ... list saved, crash */
                kputs("[sfs] cowlist crash FAIL reason=steps\r\n");
                sfs_umount(c);
            } else {
                sfs_umount(c);
                if (sfs_mount(bd, &ctx) == 0) {
                    c = (struct sfs_ctx *)ctx;
                    ok = st_crc(c, "A9", r, &crc2) == 0 && crc2 == crc_a &&
                         !st_listed(c, a0, an) && !st_listed(c, ai, 1);
                    sfs_umount(c);
                }
                kline k; kline_init(&k);           /* DDR-1055 A1 */
                kline_s(&k, "[sfs] cowlist crash ok="); kline_d(&k, (uint64_t)ok);
                kline_s(&k, "\r\n");
                kline_emit(&k);
            }
        }
    }
    if (ok) result |= 16;

    /* (6) I10, bit 32, and (8) I10c, bit 128: a transaction commit that
     *     crashes after the journal write. B reuses C's freed run; the
     *     replayed root uses it, so no list loaded with that root may hold
     *     it. D (one 8-block run) was freed first; nothing asks for 8 blocks
     *     (exact-fit), so D's run stays free.
     *     I10: the list the record names must hold D's run (DDR-1213 P2a.2;
     *          a loader that drops every entry fails here).
     *     I10c (DDR-1213 P2a.3): the record's ext_magic is damaged on disk
     *          first. The record must still replay, with NO list, and the
     *          superblock must name none. Before P2a.3 it took the pre-P2
     *          path and loaded the superblock's list, which holds C's run. */
    for (int dmg = 0; dmg < 2; dmg++) {
        const char *arm = dmg ? "[sfs] cowlist nomagic" : "[sfs] cowlist replay";
        uint64_t b0 = 0, bi = 0, d0 = 0; uint32_t bn = 0, dn = 0, crc_b = 0, crc2 = 0;
        int set = 0;
        ok = 0;
        if (sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            set = st_reuse_setup(c, w, &d0, &dn, &b0, &bn, &bi) &&
                  st_crc(c, "B", r, &crc_b) == 0;
            c->in_txn = 0;
            set = set && sfs_publish(c, 1, SFS_CRASH_AFTER_JOURNAL) == 0 &&
                  (!dmg || st_damage_magic(c));
            sfs_umount(c);
        }
        if (!set) {
            kputs(arm); kputs(" FAIL reason=setup\r\n");
            continue;
        }
        if (sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            ok = st_crc(c, "B", r, &crc2) == 0 && crc2 == crc_b &&
                 !st_listed(c, b0, bn) && !st_listed(c, bi, 1) &&
                 (dmg ? st_sb_list(c) == 0 : st_listed(c, d0, dn));
            sfs_umount(c);
        }
        kputs(arm); kputs(" ok="); kputdec((uint64_t)ok); kputs("\r\n");
        if (ok) result |= dmg ? 128 : 32;
    }

    /* (7) I10b, bit 64: a transaction commit with no crash. The superblock and
     *     the journal must name the same list block, and that list must hold
     *     D's run and not B's blocks. */
    ok = 0;
    if (sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
        c = (struct sfs_ctx *)ctx;
        uint64_t b0 = 0, bi = 0, d0 = 0; uint32_t bn = 0, dn = 0;
        int set = st_reuse_setup(c, w, &d0, &dn, &b0, &bn, &bi) &&
                  sfs_txn_commit(c) == 0;
        sfs_umount(c);
        if (!set) {
            kputs("[sfs] cowlist commit FAIL reason=setup\r\n");
        } else if (sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            uint64_t jl = st_journal_list(c), sl = st_sb_list(c);
            ok = jl != 0 && jl == sl && st_listed(c, d0, dn) &&
                 !st_listed(c, b0, bn) && !st_listed(c, bi, 1);
            sfs_umount(c);
            kline k; kline_init(&k);               /* DDR-1055 A1 */
            kline_s(&k, "[sfs] cowlist commit ok="); kline_d(&k, (uint64_t)ok);
            kline_s(&k, " sb="); kline_d(&k, sl); kline_s(&k, " jr="); kline_d(&k, jl);
            kline_s(&k, "\r\n");
            kline_emit(&k);
        }
    }
    if (ok) result |= 64;

    /* (9) I12, bit 256, and (10) I12b, bit 512 (DDR-1213 P2c.1): A is
     *     unlinked while held (name only), so it is an orphan, and the
     *     crash comes before its last close.
     *     I12: a plain commit publishes the list; crash; the mount's orphan
     *          pass must free A.
     *     I12b: in a transaction, crash after the journal write; replay must
     *          take the record's list, and the pass must free A. */
    for (int jr = 0; jr < 2; jr++) {
        const char *arm = jr ? "[sfs] orphan replay" : "[sfs] orphan pass";
        uint64_t a0 = 0, ai = 0; uint32_t an = 0;
        int set = 0;
        ok = 0;
        if (sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            set = st_put(c, "A12", 9 + (uint32_t)jr, w, &a0, &an, &ai) == 0 && an == 16;
            if (jr) {
                set = set && sfs_txn_begin(c) == 0 && sfs_unlink(c, "A12", 1) == 0;
                c->in_txn = 0;
                set = set && sfs_publish(c, 1, SFS_CRASH_AFTER_JOURNAL) == 0 &&
                      st_disk_orphans(c, 0) == 0 && st_disk_orphans(c, 1) == 1;
            } else {
                set = set && sfs_unlink(c, "A12", 1) == 0 && st_disk_orphans(c, 0) == 1;
            }
            sfs_umount(c);                       /* no last close: the crash */
        }
        if (!set) {
            kputs(arm); kputs(jr ? " FAIL reason=steps\r\n" : " FAIL reason=list\r\n");
            continue;
        }
        if (sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            ok = st_listed(c, a0, an) && st_listed(c, ai, 1) &&
                 st_disk_orphans(c, 0) == 0;
            sfs_umount(c);
        }
        kputs(arm); kputs(" ok="); kputdec((uint64_t)ok); kputs("\r\n");
        if (ok) result |= jr ? 512 : 256;
    }

    /* (11) I12c, bit 1024 (DDR-1213 P2c.3): B12 is renamed over A12 while
     *      A12 is held, so A12's inode is an orphan from the rename's
     *      commit. Crash before its last close; the mount's orphan pass must
     *      free A12's runs and keep B12's (now named A12). */
    {
        uint64_t a0 = 0, ai = 0, b0 = 0, bi = 0; uint32_t an = 0, bn = 0;
        int set = 0;
        ok = 0;
        if (sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            set = st_put(c, "A12", 11, w, &a0, &an, &ai) == 0 && an == 16 &&
                  st_put(c, "B12", 12, w, &b0, &bn, &bi) == 0 && bn == 16 &&
                  sfs_rename(c, "B12", "A12", 1) == 0 &&
                  st_disk_orphans(c, 0) == 1;
            sfs_umount(c);                       /* no last close: the crash */
        }
        if (!set) {
            kputs("[sfs] orphan rename FAIL reason=list\r\n");
        } else if (sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            ok = st_listed(c, a0, an) && st_listed(c, ai, 1) &&
                 !st_listed(c, b0, bn) && !st_listed(c, bi, 1) &&
                 st_disk_orphans(c, 0) == 0;
            sfs_umount(c);
            kline k; kline_init(&k);               /* DDR-1055 A1 */
            kline_s(&k, "[sfs] orphan rename ok="); kline_d(&k, (uint64_t)ok);
            kline_s(&k, "\r\n");
            kline_emit(&k);
        }
        if (ok) result |= 1024;
    }

    /* (12) W3k, bit 2048 (DDR-1216 P2.1 item 1): an inode written before P2
     *      holds mode 0 and uid 0. It must report 0644, uid 0, gid 0; then
     *      setmode(0600) and a remount must report 0600, stored with
     *      SFS_MODE_SET. */
    {
        uint64_t a0 = 0, ai = 0, ino12 = 0; uint32_t an = 0;
        uint32_t m1 = 1, u1 = 1, g1 = 1, m2 = 1, u2 = 1, g2 = 1;
        int set = 0;
        ok = 0;
        if (sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            set = st_put(c, "W3K", 13, w, &a0, &an, &ai) == 0 &&
                  sfs_do_lookup(c, SFS_ROOT_INODE, "W3K", 3, &ino12) == 0 &&
                  sfs_put_attr(c, ino12, 0, 0, 0, 0) == 0 && sfs_commit(c) == 0 &&
                  sfs_attr(c, ino12, &m1, &u1, &g1) == 0;
            struct vfs_file f12;
            memset(&f12, 0, sizeof f12);
            f12.cookie = ino12;
            set = set && sfs_setmode(c, &f12, 0600) == 0;
            sfs_umount(c);
        }
        if (set && sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            uint64_t ip = pmm_alloc_page();
            int stored = 0;
            if (ip) {
                struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
                stored = inode_block_of(c, ino12, in) &&
                         in->mode == (SFS_MODE_SET | 0600);
                pmm_free_page(ip);
            }
            ok = m1 == 0644 && u1 == 0 && g1 == 0 &&
                 sfs_attr(c, ino12, &m2, &u2, &g2) == 0 &&
                 m2 == 0600 && u2 == 0 && g2 == 0 && stored;
            sfs_umount(c);
        }
        kline k; kline_init(&k);                   /* DDR-1055 A1 */
        kline_s(&k, "[sfs] oldmode ok="); kline_d(&k, (uint64_t)ok);
        kline_s(&k, " m1="); kline_d(&k, m1); kline_s(&k, " m2="); kline_d(&k, m2);
        kline_s(&k, "\r\n");
        kline_emit(&k);
        if (ok) result |= 2048;
    }

    pmm_free_pages(wp, 4);
    pmm_free_pages(rp, 4);
    return result;
}

/* DDR-1213 P2c.1: blocks the allocator can hand out: above the high water,
 * plus the published free runs (pending runs join them at the commit). */
static long sfs_free_units(void *ctx) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t n = c->total_blocks > c->next_free ? c->total_blocks - c->next_free : 0;
    for (uint32_t i = 0; i < c->free_run_count; i++)
        n += c->free_runs[i].count;
    return (long)n;
}

/* DDR-1178 A4.2: the inode (cookie) and, for a snapshot version, its root
 * (dirent_clus), so a file and its snapshot are different objects. */
static uint64_t sfs_ident(void *ctx, const struct vfs_file *f) {
    (void)ctx;
    return (uint64_t)f->cookie | ((uint64_t)f->dirent_clus << 32);
}

/* DDR-1213 P3.3: 1 if `ino` is a directory, 0 if not (or no inode), -ENOMEM
 * if a page or the tree search failed; sfs_is_dir answers 0 for all three. */
static int sfs_kind(struct sfs_ctx *c, uint64_t ino) {
    if (ino == SFS_ROOT_INODE)
        return 1;
    struct sfs_leaf_slot s;
    int b = bt_search(c, SFS_KEY_INODE | ino, &s);
    if (b == -ENOMEM || b == -EIO)
        return b;                                   /* P3.5 */
    if (b != 0)
        return 0;
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (rd_block_chk(c, s.v.ino.inode_block, in) != 0) {
        pmm_free_page(ip);
        return -EIO;                                /* P3.5: not a type */
    }
    int d = (in->flags & SFS_INO_DIR) != 0;
    pmm_free_page(ip);
    return d;
}

/* DDR-1213 P3.1: one component in directory `dir` (0: the root). The child's
 * ident is its inode number as sfs_ident gives it (the 32-bit cookie). */
static int sfs_lookup(void *ctx, uint64_t dir, const char *name, int len,
                      uint64_t *child, int *is_dir) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    uint64_t ino;
    int r = sfs_do_lookup(c, dir ? dir : SFS_ROOT_INODE, name, len, &ino);
    if (r != 0)
        return (r == -ENOMEM || r == -EIO) ? r : -ENOENT;   /* P3.3, P3.5 */
    int k = sfs_kind(c, ino);
    if (k < 0)
        return k;
    *child = (uint32_t)ino;
    *is_dir = k;
    return 0;
}

/* DDR-1213 P3.1: the handle from the inode number alone, as sfs_open ends. */
static int sfs_open_ident(void *ctx, uint64_t ident, struct vfs_file *out) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t ino = ident;
    struct sfs_leaf_slot s;
    int b = ino ? bt_search(c, SFS_KEY_INODE | ino, &s) : -1;
    if (b != 0)                                  /* DDR-1263: damage is not "no such file" */
        return b == -EIO || b == -ENOMEM ? b : -ENOENT;
    uint64_t ip = pmm_alloc_page();
    if (!ip)
        return -ENOMEM;
    struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)ip;
    if (rd_block_chk(c, s.v.ino.inode_block, in) != 0) {   /* DDR-1246 */
        pmm_free_page(ip);
        return -EIO;
    }
    int dir = (in->flags & SFS_INO_DIR) != 0;
    out->size = in->size;
    out->cookie = (uint32_t)ino;
    out->dirent_clus = 0;
    out->dirent_off = 0;
    pmm_free_page(ip);
    return dir ? -EISDIR : 0;
}

/* DDR-1219 §3.2: publish (so the runs freed since the last commit join
 * free_runs, §1), flush, then discard every run on free_runs. Called under the
 * mount lock: nothing can allocate a run while it is discarded. Runs that
 * free_run leaked (a full list, or a snapshot present) are not on the list
 * and are not discarded. The sectors discarded, or a negative errno. */
static long sfs_trim(void *ctx) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    if (c->in_txn)
        return -EBUSY;                     /* an open transaction owns the tree */
    if (!c->bd->discard)
        return -ENOSYS;
    if (sfs_publish(c, 0, SFS_CRASH_NONE) != 0)
        return -EIO;
    if (sfs_barrier(c) != 0)
        return -EIO;
    long sectors = 0;
    for (uint32_t i = 0; i < c->free_run_count; i++) {
        uint64_t lba = c->free_runs[i].start * SFS_SECTORS_PER_BLOCK;
        uint32_t n   = c->free_runs[i].count * SFS_SECTORS_PER_BLOCK;
        long r = c->bd->discard(c->bd, lba, n);
        if (r < 0) {
            /* DDR-1219 §3.8: a timed-out discard may still be queued to the
             * device. Leak the run (swap-remove): reused, it could be zeroed.
             * The commit takes it off the list on disk too. */
            c->free_runs[i] = c->free_runs[--c->free_run_count];
            (void)sfs_publish(c, 0, SFS_CRASH_NONE);
            return r;
        }
        sectors += r;                      /* DDR-1219 §3.7: what was sent */
    }
    kline k; kline_init(&k);               /* DDR-1055 A2: a gate requires it */
    kline_s(&k, "[sfs] trim T0 snaps="); kline_d(&k, c->snapshot_count);
    kline_s(&k, " runs=");               kline_d(&k, c->free_run_count);
    kline_s(&k, " sectors=");            kline_d(&k, (uint64_t)sectors);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
    return sectors;
}

/* DDR-1219 §8.2: create captures the root and publishes (sfs_snapshot);
 * list copies the retained ids in creation order. Under the mount lock. */
static long sfs_snap(void *ctx, int op, uint64_t *ids) {
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    if (c->failed)
        return -EIO;
    if (op == VFS_SNAP_LIST) {
        for (uint32_t i = 0; i < c->snapshot_count; i++)
            ids[i] = c->snapshots[i].id;
        return (long)c->snapshot_count;
    }
    if (c->in_txn)
        return -EBUSY;                     /* an open transaction owns the tree */
    if (c->snapshot_count >= SFS_MAX_SNAPSHOTS)   /* SN5: SFS_MAX_SNAPSHOTS - 1 */
        return -ENOSPC;
    uint64_t id = sfs_snapshot(c);
    return id ? (long)id : -EIO;           /* 0: the publish failed, nothing kept */
}

/* DDR-1219 §8.2: a root-directory name only (the §8.1 limit). */
static int sfs_vopen_version(void *ctx, const char *path, uint64_t id,
                             struct vfs_file *out) {
    return sfs_open_version((struct sfs_ctx *)ctx, path, id, out) ? -ENOENT : 0;
}

/* DDR-1219 §3.8 arm T4: a discard op that fails for one run only. */
static uint64_t g_st_bad_lba;
static long st_bad_discard(struct blk_device *bd, uint64_t lba, uint32_t count) {
    (void)bd;
    return lba == g_st_bad_lba ? -EIO : (long)count;
}

/* DDR-1219 §3.8 arm T4 (destructive): a run whose discard fails must leave the
 * free list, in memory and on disk, and only that run. */
__attribute__((minsize)) void sfs_selftest_trimfail(struct blk_device *bd) {
    void *ctx;
    struct sfs_ctx *c;
    uint64_t a0 = 0, ai = 0;
    uint32_t an = 0;
    int set = 0, eio = 0, mem = 0, disk = 0, keep = 0;
    uint64_t wp = pmm_alloc_pages(4);
    if (wp && sfs_format(bd) == 0 && sfs_mount(bd, &ctx) == 0) {
        c = (struct sfs_ctx *)ctx;
        set = st_put(c, "T4", 14, (uint8_t *)(uintptr_t)wp, &a0, &an, &ai) == 0 &&
              an == 16 && sfs_unlink(c, "T4", 0) == 0 &&
              st_listed(c, a0, an) && st_listed(c, ai, 1);
        long (*real)(struct blk_device *, uint64_t, uint32_t) = bd->discard;
        g_st_bad_lba = a0 * SFS_SECTORS_PER_BLOCK;
        bd->discard = st_bad_discard;
        eio = sfs_trim(c) == -EIO;
        bd->discard = real;
        mem = !st_listed(c, a0, an);
        sfs_umount(c);                         /* no commit after the trim */
        if (sfs_mount(bd, &ctx) == 0) {
            c = (struct sfs_ctx *)ctx;
            disk = !st_listed(c, a0, an);
            keep = st_listed(c, ai, 1);
            sfs_umount(c);
        }
    }
    if (wp)
        pmm_free_pages(wp, 4);
    kline k; kline_init(&k);
    kline_s(&k, "[sfs] trimfail set="); kline_d(&k, (uint64_t)set);
    kline_s(&k, " eio=");               kline_d(&k, (uint64_t)eio);
    kline_s(&k, " mem=");               kline_d(&k, (uint64_t)mem);
    kline_s(&k, " disk=");              kline_d(&k, (uint64_t)disk);
    kline_s(&k, " keep=");              kline_d(&k, (uint64_t)keep);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

/* DDR-1246 self-test (destructive). bn_try: every way into the tree must refuse
 * the root `blk`, for the reason `why`. The context is put back afterwards. */
static int (*g_bn_read)(struct blk_device *, uint64_t, void *, uint32_t);
static uint64_t g_bn_lba;
static int bn_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t n) {
    return lba == g_bn_lba ? -EIO : g_bn_read(bd, lba, buf, n);
}

static void bn_line(int arm, int ok, uint64_t got) {
    kline k; kline_init(&k);
    kline_s(&k, "[sfs] badnode N"); kline_d(&k, (uint64_t)arm);
    kline_s(&k, " ok=");            kline_d(&k, (uint64_t)ok);
    if (!ok) { kline_s(&k, " got="); kline_x(&k, got); }
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

static __attribute__((minsize)) void bn_try(struct sfs_ctx *c, int arm, uint64_t blk, int why) {
    uint64_t root = c->root_btree, next = c->next_free, got = 0;
    struct sfs_leaf_slot s;
    char name[256];
    int cnt = 0;
    c->root_btree = blk;
    for (int i = 0; i < 4; i++) {
        int r;
        c->bad_why = 0;
        memset(&s, 0, sizeof s);
        s.key = 5;                              /* below every key of the tree */
        if (i == 0)      r = bt_search(c, 5, &s);
        else if (i == 1) r = bt_insert(c, &s);
        else if (i == 2) r = sfs_dir_walk(c, SFS_ROOT_INODE, 9999, &cnt, name);
        else             r = sfs_space_ok(c, 0, 0);
        c->root_btree = blk;                    /* an insert that went through */
        c->next_free = next;
        got |= (uint64_t)((r == -EIO ? 0x80 : 0) | c->bad_why) << (8 * i);
    }
    c->root_btree = root;
    bn_line(arm, got == 0x01010101u * (0x80u | (unsigned)why), got);
}

static void bn_inner(struct sfs_node *n, uint64_t child0, uint64_t sep, uint64_t child) {
    memset(n, 0, SFS_BLOCK_SIZE);
    n->flags = SFS_NODE_INTERNAL;
    n->nkeys = 1;
    n->child0 = child0;
    n->u.intern[0].sep = sep;
    n->u.intern[0].child = child;
}

__attribute__((minsize)) void sfs_selftest_badnode(struct blk_device *bd) {
    void *ctx;
    uint64_t np = pmm_alloc_page(), ino;
    struct sfs_node *n = (struct sfs_node *)(uintptr_t)np;
    struct sfs_leaf_slot s;
    struct vfs_file f;
    char name[256];
    int cnt = 0;
    if (!np || sfs_format(bd) != 0 || sfs_mount(bd, &ctx) != 0) {
        kputs("[sfs] badnode FAIL setup\r\n");
        if (np) pmm_free_page(np);
        return;
    }
    struct sfs_ctx *c = (struct sfs_ctx *)ctx;
    uint64_t t = c->total_blocks - 1, root = c->root_btree;    /* t: never handed out here */

    /* N1, N3, N6: leaves. Keys 10, 20, ... so that only one thing is wrong. */
    memset(n, 0, SFS_BLOCK_SIZE);
    n->flags = SFS_NODE_LEAF;
    n->nkeys = SFS_LEAF_MAX + 1;
    for (unsigned i = 0; i < SFS_LEAF_MAX; i++)
        n->u.leaf[i].key = 10 * (i + 1);
    wr_block(c, t, n);
    bn_try(c, 1, t, BAD_COUNT);
    n->nkeys = 3;
    n->flags = 3;
    wr_block(c, t, n);
    bn_try(c, 3, t, BAD_FLAGS);
    n->flags = SFS_NODE_LEAF;
    n->u.leaf[1].key = 30;
    n->u.leaf[2].key = 20;
    wr_block(c, t, n);
    bn_try(c, 6, t, BAD_ORDER);

    /* N2, N4, N5, N9: inner nodes over the good root. */
    bn_inner(n, root, ~0ull - 1000, root);
    for (unsigned i = 0; i < SFS_INT_MAX; i++) {
        n->u.intern[i].sep = ~0ull - 1000 + i;
        n->u.intern[i].child = root;
    }
    n->nkeys = SFS_INT_MAX + 1;
    wr_block(c, t, n);
    bn_try(c, 2, t, BAD_COUNT);
    bn_inner(n, t, ~0ull - 1000, root);         /* its own child */
    wr_block(c, t, n);
    bn_try(c, 4, t, BAD_RANGE);
    bn_inner(n, c->total_blocks, ~0ull - 1000, root);
    wr_block(c, t, n);
    bn_try(c, 5, t, BAD_BLOCK);
    for (unsigned i = 0; i < SFS_MAX_DEPTH; i++) {     /* right, but one level too deep */
        bn_inner(n, i ? t - i + 1 : root, ~0ull - 1000 - (SFS_MAX_DEPTH - i) * 2, root);
        wr_block(c, t - i, n);
    }
    bn_try(c, 9, t - (SFS_MAX_DEPTH - 1), BAD_DEPTH);

    /* N7: two directories and 40 files; the first leaf cannot be read. */
    int set = sfs_create(c, "D/X", &f) == 0 && sfs_create(c, "E/Y", &f) == 0;
    for (int i = 0; set && i < 40; i++) {
        char w[4] = { 'F', (char)('A' + i / 8), (char)('A' + i % 8), 0 };
        set = sfs_create(c, w, &f) == 0;
    }
    uint64_t kd = (SFS_ROOT_INODE << 32) | sfs_name_hash32("D", 1);
    uint64_t ke = (SFS_ROOT_INODE << 32) | sfs_name_hash32("E", 1);
    set = set && rd_node(c, c->root_btree, n, 0, ~0ull, 0) == 0 && n->flags == SFS_NODE_INTERNAL;
    if (set) {
        g_bn_lba = n->child0 * SFS_SECTORS_PER_BLOCK;
        g_bn_read = bd->read;
        bd->read = bn_read;
        /* the names themselves can be read: only the walk meets the bad leaf */
        set = bt_search(c, kd, &s) == 0 && bt_search(c, ke, &s) == 0;
        c->bad_why = 0;
        int u = sfs_unlink(c, "D", 0), w = c->bad_why;
        c->bad_why = 0;
        int m = sfs_rename(c, "E", "D", 0), v = c->bad_why;
        bd->read = g_bn_read;
        set = set && u == -EIO && w == BAD_READ && m == -EIO && v == BAD_READ;
        bn_line(7, set && sfs_open(c, "D/X", &f) == 0, (uint64_t)(uint8_t)-u << 8 | (uint8_t)-m);
    } else {
        bn_line(7, 0, 0xFFFF);
    }

    /* N10: the block of D/X's inode cannot be read. */
    set = sfs_open(c, "D/X", &f) == 0 && bt_search(c, SFS_KEY_INODE | f.cookie, &s) == 0;
    if (set) {
        g_bn_lba = s.v.ino.inode_block * SFS_SECTORS_PER_BLOCK;
        g_bn_read = bd->read;
        bd->read = bn_read;
        struct vfs_file g = f;
        int r[4] = { sfs_open(c, "D/X", &g), sfs_open_ident(c, f.cookie, &g),
                     sfs_read(c, &f, 0, n, 1), sfs_truncate(c, &f, 1) };
        bd->read = g_bn_read;
        uint64_t got = 0;
        for (int i = 0; i < 4; i++) {
            set = set && r[i] == -EIO;
            got = got << 8 | (uint8_t)-r[i];
        }
        bn_line(10, set, got);
    } else {
        bn_line(10, 0, 0xFFFF);
    }

    /* N8: the good tree still works, now and after a new mount. */
    c->bad_why = 0;
    set = sfs_do_create(c, SFS_ROOT_INODE, "G", 1, 0, &ino) == 0;
    sfs_umount(c);
    if (set && sfs_mount(bd, &ctx) == 0) {
        c = (struct sfs_ctx *)ctx;
        set = sfs_open(c, "G", &f) == 0 && sfs_open(c, "D/X", &f) == 0 &&
              sfs_dir_walk(c, SFS_ROOT_INODE, 9999, &cnt, name) == 0 && cnt == 43 &&
              c->bad_why == 0;
        sfs_umount(c);
    } else {
        set = 0;
    }
    bn_line(8, set, (uint64_t)cnt);
    pmm_free_page(np);
}

/* DDR-1263 self-test (destructive): a full disk, and a write that fails. fw_write refuses what lies
 * behind g_fw_end, and the g_fw_at-th write since g_fw_n was put to 0. */
static int (*g_fw_real)(struct blk_device *, uint64_t, const void *, uint32_t);
static uint64_t g_fw_end;
static unsigned g_fw_n, g_fw_at, g_fw_hit;
static int fw_write(struct blk_device *bd, uint64_t lba, const void *buf, uint32_t n) {
    if (++g_fw_n == g_fw_at || lba + n > g_fw_end) {
        g_fw_hit++;
        return -EIO;
    }
    return g_fw_real(bd, lba, buf, n);
}

static void fw_line(int arm, int ok, uint64_t a, uint64_t b) {
    kline k; kline_init(&k);
    kline_s(&k, "[sfs] full E"); kline_d(&k, (uint64_t)arm);
    kline_s(&k, " ok=");         kline_d(&k, (uint64_t)ok);
    kline_s(&k, " a=");          kline_d(&k, a);
    kline_s(&k, " b=");          kline_d(&k, b);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

/* One number for everything a program can see of the test's names. */
static __attribute__((minsize)) uint64_t fw_look(struct sfs_ctx *c) {
    static const char *const nm[] = { "A", "B", "D", "D/X", "N", "M" };
    uint64_t h = 1469598103934665603ull;
    char b[256];
    int cnt = 0;
    for (unsigned i = 0; i < sizeof nm / sizeof nm[0]; i++) {
        struct vfs_file f;
        uint32_t mode = 0, uid = 0, gid = 0;
        memset(&f, 0, sizeof f);
        memset(b, 0, sizeof b);
        uint64_t v[4] = { (uint64_t)(sfs_open(c, nm[i], &f) == 0), 0, 0, 0 };
        if (v[0]) {
            (void)sfs_getattr(c, &f, &mode, &uid, &gid);
            v[1] = f.size;
            v[2] = (uint64_t)mode << 32 | (uint32_t)sfs_links(c, &f);
            v[3] = f.size ? (uint64_t)sfs_read(c, &f, f.size > 60 ? f.size - 60 : 0, b, 60) : 0;
        }
        for (unsigned j = 0; j < sizeof v; j++) h = (h ^ ((uint8_t *)v)[j]) * 1099511628211ull;
        for (unsigned j = 0; j < 60; j++)       h = (h ^ (uint8_t)b[j]) * 1099511628211ull;
    }
    int r = sfs_dir_walk(c, SFS_ROOT_INODE, 9999, &cnt, b);
    return h ^ (uint64_t)cnt ^ (r ? 1ull << 40 : 0);
}

static __attribute__((minsize)) int fw_op(struct sfs_ctx *c, int op) {
    struct vfs_file f;
    uint64_t ino;
    static const char tail[] = "sixty bytes that are written behind the end of an older file";
    memset(&f, 0, sizeof f);
    if (op == 0) return sfs_create(c, "N", &f);
    if (op == 1) return sfs_do_create(c, SFS_ROOT_INODE, "M", 1, 1, &ino);
    if (op == 2) return sfs_link(c, "A", "N");
    if (op == 3) return sfs_rename(c, "B", "N", 0);
    if (op == 6) return sfs_unlink(c, "B", 0);
    if (sfs_open(c, "A", &f) != 0) return -ENOENT;
    if (op == 4) return sfs_setmode(c, &f, 0600);
    if (op == 5) return sfs_truncate(c, &f, 10);
    int w = sfs_write(c, &f, f.size, tail, 60);
    return w < 0 ? w : 0;
}

static __attribute__((minsize)) struct sfs_ctx *fw_new(struct blk_device *bd) {
    void *ctx;
    struct vfs_file f;
    memset(&f, 0, sizeof f);
    g_fw_at = 0;
    if (sfs_format(bd) != 0 || sfs_mount(bd, &ctx) != 0)
        return 0;
    if (sfs_create(ctx, "D/X", &f) || sfs_create(ctx, "B", &f) || sfs_create(ctx, "A", &f) ||
        sfs_write(ctx, &f, 0, "the first words of the file named A", 35) != 35) {
        sfs_umount(ctx);
        return 0;
    }
    return ctx;
}

__attribute__((minsize)) void sfs_selftest_full(struct blk_device *bd) {
    void *ctx;
    struct vfs_file f;
    struct sfs_leaf_slot s;
    uint64_t cap = bd->capacity_sectors, ino = 0, ino2 = 0;
    g_fw_real = bd->write;
    g_fw_n = g_fw_at = g_fw_hit = 0;
    bd->write = fw_write;

    /* E1 to E3: disks of 40, 41 and 42 blocks. A create takes three, so the disk ends once at its
     * inode, once at its first new node and once at its second. */
    int r = -1, all = 0, live = 0, disk = 0, full = 0;
    char w[3] = { 'F', 0, 0 };
    for (unsigned size = 40; size < 43; size++) {
        int made = 0;
        bd->capacity_sectors = g_fw_end = size * SFS_SECTORS_PER_BLOCK;
        if (sfs_format(bd) != 0 || sfs_mount(bd, &ctx) != 0)
            continue;
        for (r = 0; made < 26; made++) {
            w[1] = (char)('a' + made);
            if ((r = sfs_create(ctx, w, &f)) != 0)
                break;
        }
        all += made;
        full += r == -ENOSPC && made >= 3;
        for (int m = 0; m < 2; m++) {
            for (int i = 0; i < made; i++) {
                w[1] = (char)('a' + i);
                if (sfs_open(ctx, w, &f) == 0)
                    (*(m ? &disk : &live))++;
            }
            sfs_umount(ctx);
            if (m || sfs_mount(bd, &ctx) != 0)
                break;
        }
    }
    fw_line(1, full == 3, (uint64_t)full, (uint64_t)all);
    fw_line(2, all >= 9 && live == all, (uint64_t)live, (uint64_t)all);
    fw_line(3, all >= 9 && disk == all, (uint64_t)disk, (uint64_t)all);
    bd->capacity_sectors = cap;
    g_fw_end = cap;

    /* E4, E5: each operation with its 1st, 2nd, 3rd ... write refused, until it needs no more. */
    unsigned told = 0, tried = 0, bad4 = 0, bad5 = 0;
    for (int op = 0; op < 8; op++) {
        struct sfs_ctx *c = fw_new(bd);
        if (!c) { bad4 |= 1u << op; continue; }
        uint64_t was = fw_look(c);
        unsigned k = 1;
        for (; k < 40; k++) {
            g_fw_n = g_fw_hit = 0;
            g_fw_at = k;
            r = fw_op(c, op);
            g_fw_at = 0;
            if (!g_fw_hit)
                break;                                  /* went through, or refused without a cause */
            tried++;
            told += r < 0;
            int dead = c->failed;
            if (r >= 0 || (!dead && fw_look(c) != was))
                bad5 |= 1u << op;
            if (sfs_mount(bd, &ctx) != 0) { bad4 |= 1u << op; break; }
            if (r >= 0 || fw_look(ctx) != was)
                bad4 |= 1u << op;
            if (dead) { sfs_umount(c); c = ctx; }       /* DDR-1213 P2a: only a new mount goes on */
            else      sfs_umount(ctx);
            if ((bad4 | bad5) >> op & 1)
                break;
        }
        if (k < 4) bad4 |= 1u << op;                    /* at least a node, the free list, the superblock */
        if (!((bad4 | bad5) >> op & 1) && (r != 0 || fw_look(c) == was))
            bad5 |= 1u << op;
        sfs_umount(c);
    }
    fw_line(4, bad4 == 0 && told == tried && tried >= 24, bad4, tried);
    fw_line(5, bad5 == 0 && tried >= 24, bad5, tried);

    /* E6: in a transaction the third write fails, so the inode is in the tree and its name is not. */
    int ok = 0;
    r = 0;
    struct sfs_ctx *c = fw_new(bd);
    if (c) {
        uint64_t next = c->next_inode;
        ok = sfs_txn_begin(c) == 0;
        g_fw_n = 0;
        g_fw_at = 3;
        r = sfs_do_create(c, SFS_ROOT_INODE, "Q", 1, 0, &ino);
        g_fw_at = 0;
        ok = ok && r < 0 && sfs_do_create(c, SFS_ROOT_INODE, "R", 1, 0, &ino2) == 0 &&
             sfs_txn_commit(c) == 0 && ino2 == next && sfs_open(c, "R", &f) == 0 &&
             sfs_open(c, "Q", &f) != 0 && bt_search(c, SFS_KEY_INODE | (next + 1), &s) == -1;
        sfs_umount(c);
    }
    fw_line(6, ok, (uint64_t)-r, ino2);

    /* E7: a root behind the end is damage: not "no such file", not "disk full". */
    int r2 = 0;
    r = 0;
    if ((c = fw_new(bd)) != 0) {
        uint64_t root = c->root_btree;
        c->root_btree = c->total_blocks;
        r = sfs_create(c, "D/Z", &f);
        r2 = sfs_open_ident(c, SFS_ROOT_INODE + 1, &f);
        c->root_btree = root;
        sfs_umount(c);
    }
    fw_line(7, r == -EIO && r2 == -EIO, (uint64_t)-r, (uint64_t)-r2);
    bd->write = g_fw_real;
}

/* DDR-1270 self-test (destructive): one number on the disk is changed, then the volume is mounted
 * again. */
static uint32_t g_cn_reads;
static int (*g_cn_read)(struct blk_device *, uint64_t, void *, uint32_t);
static int cn_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t n) {
    return ++g_cn_reads > 1000 ? -EIO : g_cn_read(bd, lba, buf, n);
}

static void cn_line(int arm, int ok, uint64_t a, uint64_t b) {
    kline k; kline_init(&k);
    kline_s(&k, "[sfs] counts V"); kline_d(&k, (uint64_t)arm);
    kline_s(&k, " ok=");           kline_d(&k, (uint64_t)ok);
    kline_s(&k, " a=");            kline_d(&k, a);
    kline_s(&k, " b=");            kline_d(&k, b);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

static int cn_old_file(void *ctx) {
    struct vfs_file f;
    char b[36];
    memset(&f, 0, sizeof f);
    return sfs_open(ctx, "A", &f) == 0 && sfs_read(ctx, &f, 0, b, 35) == 35 && b[0] == 't' && b[34] == 'A';
}

__attribute__((minsize)) void sfs_selftest_counts(struct blk_device *bd) {
    void *ctx;
    struct vfs_file f;
    struct sfs_ctx *c;
    uint64_t page = pmm_alloc_page();
    if (!page)
        return;
    memset(&f, 0, sizeof f);

    /* V1 to V3: a number of the superblock. Nothing may be written from then on. */
    for (int arm = 1; arm <= 3; arm++) {
        struct sfs_superblock *sb = (struct sfs_superblock *)(uintptr_t)page;
        int ok = 0, r = 0, old = 0;
        if (arm == 1)
            (void)sfs_format(bd);               /* its root is block 1 */
        else if ((c = fw_new(bd)) != 0)
            sfs_umount(c);
        rd_block_bd(bd, 0, sb);
        if (arm == 1) sb->next_free_block = 2;
        if (arm == 2) sb->next_free_block = sb->root_btree;
        if (arm == 3) sb->txn_log_start = 0;
        wr_block_bd(bd, 0, sb);
        uint32_t was = sfs_crc32(sb, SFS_BLOCK_SIZE);
        if (sfs_mount(bd, &ctx) == 0) {
            old = arm == 1 || cn_old_file(ctx);
            r = sfs_create(ctx, "N", &f);
            old = old && (arm == 1 || cn_old_file(ctx));    /* its root is not written over either */
            sfs_umount(ctx);
            rd_block_bd(bd, 0, sb);
            ok = old && r == -EIO && sfs_crc32(sb, SFS_BLOCK_SIZE) == was;
        }
        cn_line(arm, ok, (uint64_t)old, (uint64_t)-r);
    }

    /* V4: a newer journal record whose checksums are right. */
    int ok = 0, r = -1;
    uint64_t next = 0, now = 0;
    if ((c = fw_new(bd)) != 0) {
        struct sfs_journal_rec *j = (struct sfs_journal_rec *)(uintptr_t)page;
        next = c->next_free;
        memset(j, 0, SFS_BLOCK_SIZE);
        j->magic = SFS_JOURNAL_MAGIC;
        j->txn_id = c->generation + 1;
        j->root_btree = c->root_btree;
        j->next_free = 2;
        j->next_inode = c->next_inode;
        j->crc32 = sfs_crc32((const uint8_t *)j + 8, 40);
        wr_block_bd(bd, 3, j);
        sfs_umount(c);
        if (sfs_mount(bd, &ctx) == 0) {
            now = ((struct sfs_ctx *)ctx)->next_free;
            r = sfs_create(ctx, "N", &f);
            ok = cn_old_file(ctx) && r == 0 && now == next;
            sfs_umount(ctx);
        }
    }
    cn_line(4, ok, next, now);

    /* V5: the list of free runs: one that is right, one over the journal, one that wraps round and
     * one behind the last block ever used. */
    uint64_t n = 0, first = 0;
    if ((c = fw_new(bd)) != 0) {
        struct sfs_freelist_disk *fl = (struct sfs_freelist_disk *)(uintptr_t)page;
        memset(fl, 0, SFS_BLOCK_SIZE);
        fl->magic = SFS_FREELIST_MAGIC;
        fl->count = 4;
        fl->runs[0].start = 2;            fl->runs[0].count = 3;
        fl->runs[1].start = ~0ull;        fl->runs[1].count = 2;
        fl->runs[2].start = c->next_free; fl->runs[2].count = 1;
        fl->runs[3].start = 4;            fl->runs[3].count = 1;
        wr_block_bd(bd, c->free_list_blk, fl);
        sfs_umount(c);
        if (sfs_mount(bd, &ctx) == 0) {
            n = ((struct sfs_ctx *)ctx)->free_run_count;
            first = ((struct sfs_ctx *)ctx)->free_runs[0].start;
            sfs_umount(ctx);
        }
    }
    cn_line(5, n == 1 && first == 4, n, first);

    /* V6, V7: the file's own numbers, then it is deleted. */
    for (int arm = 6; arm <= 7; arm++) {
        struct sfs_inode *in = (struct sfs_inode *)(uintptr_t)page;
        uint64_t over = 0, blk;
        ok = 0;
        r = -1;
        g_cn_reads = 0;
        if ((c = fw_new(bd)) != 0) {
            if (sfs_open(c, "A", &f) == 0 && (blk = inode_block_of(c, f.cookie, in)) != 0) {
                if (arm == 6) { in->inline_extents[0].block_start = 3; in->inline_extents[0].block_count = 1; }
                else          in->xext_count = SFS_MAX_XEXT;
                wr_block_bd(bd, blk, in);
                uint32_t had = c->free_run_count;
                g_cn_read = bd->read;
                bd->read = cn_read;
                r = sfs_unlink(c, "A", 0);
                bd->read = g_cn_read;
                for (uint32_t i = 0; i < c->free_run_count; i++)
                    over += c->free_runs[i].start <= 3 && c->free_runs[i].start + c->free_runs[i].count > 3;
                ok = r == 0 && c->free_run_count > had && over == 0 && g_cn_reads < 1000;
            }
            sfs_umount(c);
        }
        cn_line(arm, ok, over, g_cn_reads);
    }
    pmm_free_page(page);
}

/* DDR-1222 A8 self-test (destructive): the walk behind the access checks, with each of its reads
 * refused once. A walk that could not read must say so: not a mode it did not see, not "allowed",
 * not "no such file". */
struct ac_seen { uint32_t n, root; int last; };
static uint32_t g_ac_n, g_ac_at;
static int ac_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t n) {
    return ++g_ac_n == g_ac_at ? -EIO : g_cn_read(bd, lba, buf, n);
}

static int ac_cb(void *arg, uint32_t mode, uint32_t uid, uint32_t gid, int last) {
    struct ac_seen *w = (struct ac_seen *)arg;
    (void)uid; (void)gid;
    if (!w->n++)
        w->root = mode;
    w->last = last;
    return 0;
}

static void ac_line(int arm, int ok, uint64_t a, uint64_t b) {
    kline k; kline_init(&k);
    kline_s(&k, "[sfs] access A"); kline_d(&k, (uint64_t)arm);
    kline_s(&k, " ok=");           kline_d(&k, (uint64_t)ok);
    kline_s(&k, " a=");            kline_d(&k, a);
    kline_s(&k, " b=");            kline_d(&k, b);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

__attribute__((minsize)) void sfs_selftest_access(struct blk_device *bd) {
    static const char *const nm[] = { "A", "D/X" };
    struct sfs_ctx *c = fw_new(bd);
    unsigned whole = 0, tried = 0, made = 0, let = 0, gone = 0;
    if (c && sfs_put_attr(c, SFS_ROOT_INODE, 0, (uint16_t)(SFS_MODE_SET | 0700), 0, 0) == 0 &&
        sfs_commit(c) == 0) {
        g_cn_read = bd->read;
        bd->read = ac_read;
        for (unsigned i = 0; i < 2; i++) {
            for (g_ac_at = 0; g_ac_at < 40; g_ac_at++) {
                struct ac_seen w = { 0, 0, 0 };
                g_ac_n = 0;
                int r = sfs_pathattr(c, nm[i], ac_cb, &w);
                if (g_ac_at == 0) {
                    whole += r == 0 && w.n == 2 + i && w.root == 0700 && w.last == 2;
                    continue;
                }
                if (g_ac_n < g_ac_at)
                    break;                              /* it needs no more reads */
                tried++;
                made += w.n && w.root != 0700;
                let  += r >= 0 && w.last != 2;
                gone += r == -ENOENT;
            }
        }
        bd->read = g_cn_read;
    }
    if (c)
        sfs_umount(c);
    ac_line(1, whole == 2, whole, tried);
    ac_line(2, made == 0 && tried >= 10, made, tried);
    ac_line(3, let == 0 && tried >= 10, let, tried);
    ac_line(4, gone == 0 && tried >= 10, gone, tried);
}

static const struct vfs_fs_ops sfs_ops = {
    .name       = "sfs",
    .mount      = sfs_mount,
    .open       = sfs_open,
    .create     = sfs_create,
    .read       = sfs_read,
    .write      = sfs_write,
    .unlink     = sfs_unlink,
    .rename     = sfs_rename,        /* DDR-956 */
    .rename_keeps_dst = 1,           /* DDR-1213 P2b.3: one commit */
    .link       = sfs_link,              /* DDR-1213 P5.1 */
    .links      = sfs_links,
    .getattr    = sfs_getattr,           /* DDR-1216 P2 */
    .setmode    = sfs_setmode,
    .setown     = sfs_setown,            /* DDR-1222 P1b */
    .create_as  = sfs_create_as,
    .mkdir      = sfs_mkdir,
    .pathattr   = sfs_pathattr,
    .trim       = sfs_trim,              /* DDR-1219 §3.2 */
    .snap       = sfs_snap,              /* DDR-1219 §8.2 */
    .open_version = sfs_vopen_version,
    .readdir    = sfs_readdir,
    .txn_begin  = sfs_txn_begin,
    .txn_commit = sfs_txn_commit,
    .txn_abort  = sfs_txn_abort,
    .umount     = sfs_umount,
    .truncate   = sfs_truncate,          /* DDR-866 */
    .ident = sfs_ident,     /* DDR-1178 A4.2 */
    .release    = sfs_release,           /* DDR-1213 P2b */
    .free_units = sfs_free_units,        /* DDR-1213 P2c.1 */
    .defer_reserve = sfs_defer_reserve,  /* DDR-1190 A3.17 */
    .lookup     = sfs_lookup,            /* DDR-1213 P3.1 */
    .open_ident = sfs_open_ident,
    .nc_exact   = 1,
};

void sfs_register(void) {
    vfs_register(&sfs_ops);
}
