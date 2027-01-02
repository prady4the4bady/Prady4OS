/* kernel/fs/ext4/ext4.c — ext4 driver (Phase 4j; DDR-1218 P1 writes).
 *
 * Supports: extent-mapped regular files (depth-0 extent tree, i.e. up to 4
 * inline extents), linear directory scan, and nested paths. Block-mapped
 * inodes and multi-level extent index nodes are deferred.
 *
 * DDR-1218 P1: a volume that passes the write-mount policy (§2.1) is
 * writable. Every write is one JBD2 transaction (checksum v3), committed and
 * checkpointed before the operation returns (§2.3); a committed transaction
 * left by a crash is replayed at mount (§2.4). P1 writes: setmode and
 * overwrite in place. P2a (A7, §14): extending writes and truncate, with
 * block allocation. P2b (A8, §15): create, unlink and the orphan list.
 * Anything else stays read-only (-EROFS).
 */
#include "ext4.h"
#include "vfs.h"
#include "blk.h"
#include "pmm.h"
#include "kheap.h"
#include "string.h"
#include "errno.h"     /* DDR-1216 P2: -EROFS */
#include "console.h"   /* DDR-1218: [ext4] replay / crash lines */
#include "rtc.h"       /* DDR-1218: inode timestamps */
#include "sched.h"     /* DDR-1218: yield() in the crash hook; DDR-1277: sched_breathe */
#include "vdso_page.h" /* ktime_mono_ns */
#include "spinlock.h"  /* DDR-1218 A5: the writable-device set */

#define EXT4_MAGIC          0xEF53u
#define EXT4_ROOT_INO       2u
#define EXT4_INCOMPAT_64BIT 0x80u
#define EXT4_EXTENTS_FL     0x80000u
#define EXT4_EXTENT_MAGIC   0xF30Au
#define EXT4_S_IFDIR        0x4000u
#define EXT4_S_IFREG        0x8000u

/* DDR-1218 §2.1: the write-mount policy. */
#define E4_COMPAT_HAS_JOURNAL   0x4u
#define E4_INCOMPAT_RECOVER     0x4u
#define E4_INCOMPAT_OK          0x2C6u   /* filetype extent 64bit flex_bg recover */
#define E4_INCOMPAT_FILETYPE    0x2u     /* §15.9 item 3: required to write */
#define E4_RO_METADATA_CSUM     0x400u
#define E4_RO_BIGALLOC          0x200u   /* §19.13 item 2: never writable */
#define E4_RO_OK                0x46Bu   /* sparse large huge dir_nlink extra_isize csum */
#define JBD2_MAGIC              0xC03B3998u
#define JBD2_DESCRIPTOR         1u
#define JBD2_COMMIT             2u
#define JBD2_SB_V2              4u
#define JBD2_REVOKE             5u
#define JBD2_IN_REVOKE          0x1u
#define JBD2_IN_64BIT           0x2u
#define JBD2_IN_CSUM_V3         0x10u
#define JBD2_TAG_ESCAPE         0x1u
#define JBD2_TAG_SAME_UUID      0x2u
#define JBD2_TAG_LAST           0x8u
#define E4J_MAX                 16       /* blocks per transaction (§2.3) */
#define E4J_REVOKE_MAX          64
#define E4_BG_BLOCK_UNINIT      0x2u     /* DDR-1218 A7 §14.2 */
#define E4_HUGE_FILE_FL         0x40000u /* i_blocks in fs blocks, not sectors */
#define E4_INDEX_FL             0x1000u  /* DDR-1218 A8 §15.1: hashed directory */
#define E4_BG_INODE_UNINIT      0x1u
#define E4_COMPAT_ORPHAN_FILE   0x1000u  /* §15.3: stays read-only */
#define E4_INCOMPAT_CSUM_SEED   0x2000u  /* A12 §19.1: s_checksum_seed */

struct e4j {                   /* DDR-1218: one per writable mount */
    int      on;               /* 1: the mount is writable */
    int      abort;            /* DDR-1218 A3: 1 after a failed commit */
    uint32_t fsseed;           /* crc32c(~0, s_uuid) (§2.2) */
    uint32_t jseed;            /* crc32c(~0, journal s_uuid) (§2.3) */
    uint32_t first, maxlen;    /* journal s_first, s_maxlen */
    uint32_t seq;              /* the next transaction's sequence */
    uint32_t jlen;             /* journal blocks the extents cover */
    uint32_t nx;               /* DDR-1218 A1: in-line extents of inode 8 (1..4) */
    uint32_t xl[4], xn[4];     /* each extent's first logical block and length */
    uint64_t xp[4];            /* and its first physical block */
    uint64_t sbpg;             /* fs block 0 (the superblock at byte 1024) */
    uint64_t jsbpg;            /* journal superblock */
    int      n;                /* blocks in the running transaction */
    int      sbpend;           /* A7 §14.1, A8 §15.1: block 0's copy holds
                                * values that wait for the commit */
    uint64_t home[E4J_MAX];
    uint64_t pg[E4J_MAX];
};

struct ext4_ctx {
    struct blk_device *bd;
    uint32_t block_size;
    uint32_t spb;                  /* sectors per block (block_size/512)         */
    uint32_t inode_size;
    uint32_t inodes_per_group;
    uint32_t desc_size;            /* group descriptor size (32 or 64)           */
    uint32_t gd_block;             /* first block of the group descriptor table  */
    int      is64;
    uint64_t blkbuf;               /* one block scratch (PMM page)               */
    uint64_t inobuf;               /* one block scratch for inode reads          */
    uint64_t leafbuf;              /* A11: one leaf block (PMM page)             */
    uint64_t leafpb;               /* A11: the block leafbuf holds; 0 = none     */
    int      vcs;                  /* A12: metadata_csum, crc32c: verify reads   */
    int      vbad;                 /* A12: a mismatch in the current operation   */
    int      nvino;                /* A12: inodes this transaction has taken     */
    uint32_t vino[16];
    int      lkerr;                /* §15.8: the last lookup failed on a read    */
    struct e4j j;                  /* DDR-1218: journal state                    */
};

static uint16_t rd16(const uint8_t *p, int o) { return p[o] | ((uint16_t)p[o + 1] << 8); }
static uint32_t rd32(const uint8_t *p, int o) {
    return p[o] | ((uint32_t)p[o + 1] << 8) | ((uint32_t)p[o + 2] << 16) | ((uint32_t)p[o + 3] << 24);
}

static void wr16(uint8_t *p, int o, uint16_t v) { p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, int o, uint32_t v) {
    p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8);
    p[o + 2] = (uint8_t)(v >> 16); p[o + 3] = (uint8_t)(v >> 24);
}
static uint32_t be32(const uint8_t *p, int o) {
    return ((uint32_t)p[o] << 24) | ((uint32_t)p[o + 1] << 16) | ((uint32_t)p[o + 2] << 8) | p[o + 3];
}
static void wbe32(uint8_t *p, int o, uint32_t v) {
    p[o] = (uint8_t)(v >> 24); p[o + 1] = (uint8_t)(v >> 16);
    p[o + 2] = (uint8_t)(v >> 8); p[o + 3] = (uint8_t)v;
}

/* DDR-1218 §2.2: crc32c (Castagnoli, reflected 0x82F63B78), the raw running
 * value with no final inversion, as ext4 and JBD2 use it. The table is built
 * at first use, not stored in .rodata. */
static uint32_t g_crc32c_tab[256];
static int g_crc32c_ready;
static uint32_t crc32c(uint32_t crc, const void *buf, uint32_t len) {
    if (!g_crc32c_ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            g_crc32c_tab[i] = c;
        }
        __atomic_store_n(&g_crc32c_ready, 1, __ATOMIC_RELEASE);
    }
    const uint8_t *p = (const uint8_t *)buf;
    while (len--)
        crc = g_crc32c_tab[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return crc;
}

/* Read one ext4 block into `buf` (block_size bytes; buf is a PMM page). */
/* DDR-1216 P2.4: returns the device result (0 on success). */
static int e4_read_block(struct ext4_ctx *c, uint64_t blk, void *buf) {
    return c->bd->read(c->bd, blk * c->spb, buf, c->spb);
}

/* ---- DDR-1218 A12 (P3d): read-side checksum verification, §19 ---------- */

/* §19.1: one mismatch. The line, -EIO, and on a writable mount A3's abort:
 * nothing more is written until remount. */
static int e4_vbad(struct ext4_ctx *c, const char *obj, uint64_t n) {
    c->vbad = 1;
    kline k; kline_init(&k);
    kline_s(&k, "[ext4] checksum mismatch "); kline_s(&k, obj);
    kline_s(&k, " "); kline_d(&k, n); kline_s(&k, "\r\n"); kline_emit(&k);
    if (c->j.on && !c->j.abort) {
        c->j.abort = 1;                           /* W57: drop this */
        kline a; kline_init(&a);
        kline_s(&a, "[ext4] journal aborted: read-only until remount\r\n");
        kline_emit(&a);
    }
    return -EIO;
}

/* The seed of inode ino's checksums: crc32c over its number, then its
 * i_generation, from the volume's seed (§2.2). */
static uint32_t e4_iseed(struct ext4_ctx *c, uint32_t ino, const uint8_t *in) {
    uint8_t le[4];
    wr32(le, 0, ino);
    return crc32c(crc32c(c->j.fsseed, le, 4), in + 0x64, 4);
}

/* §19.1: inode ino's stored checksum against its bytes, with both checksum
 * fields read as zero. 1 when it matches or the volume has no checksums. */
static int e4_inode_ok(struct ext4_ctx *c, uint32_t ino, const uint8_t *in) {
    if (!c->vcs)
        return 1;
    /* §19.8 item 2: the whole on-disk inode, with zeros in place of the two
     * checksum fields, fed in pieces so no copy caps its size. */
    static const uint8_t z2[2] = { 0, 0 };
    uint32_t n = c->inode_size;
    int hi = n > 128 && rd16(in, 0x80) >= 4;     /* i_extra_isize */
    uint32_t want = rd16(in, 0x7C) | (hi ? (uint32_t)rd16(in, 0x82) << 16 : 0);
    uint32_t cs = crc32c(e4_iseed(c, ino, in), in, 0x7C);
    cs = crc32c(cs, z2, 2);
    if (hi) {
        cs = crc32c(cs, in + 0x7E, 0x82 - 0x7E);
        cs = crc32c(cs, z2, 2);
        cs = crc32c(cs, in + 0x84, n - 0x84);
    } else {
        cs = crc32c(cs, in + 0x7E, n - 0x7E);
        cs &= 0xFFFFu;
    }
    return cs == want;                             /* W53: return 1 */
}

/* §19.10 item 3: an htree index node, which carries no dirent tail: the
 * root ("." with rec_len 12, then ".." spanning the rest of the block) or an
 * interior node (one entry with inode 0 spanning the whole block). */
static int e4_dx_node(const uint8_t *b, uint32_t bs) {
    if (rd32(b, 0) == 0 && rd16(b, 4) == bs)
        return 1;
    return rd16(b, 4) == 12 && b[6] == 1 && b[8] == '.' &&
           rd16(b, 16) == bs - 12 && b[18] == 2 && b[20] == '.' && b[21] == '.';
}

/* §19.1: a directory block's tail checksum, seeded with directory dino's
 * seed. Without checksums nothing is checked. A block without a tail is
 * accepted only as an htree index node (§19.8, §19.10). */
static int e4_dblk_ok(struct ext4_ctx *c, uint32_t dino, const uint8_t *din, const uint8_t *b) {
    uint32_t bs = c->block_size;
    if (!c->vcs)
        return 1;
    if (rd32(b, (int)bs - 12) != 0 || rd16(b, (int)bs - 8) != 12 ||
        b[bs - 6] != 0 || b[bs - 5] != 0xDE)
        return (rd32(din, 0x20) & E4_INDEX_FL) && e4_dx_node(b, bs);   /* W63: return 1 */
    return rd32(b, (int)bs - 4) == crc32c(e4_iseed(c, dino, din), b, bs - 12);   /* W54: return 1 */
}

/* §19.1: an extent leaf's tail checksum (after eh_max entries), seeded
 * with file ino's seed. The header is already checked. */
static int e4_leaf_ok(struct ext4_ctx *c, uint32_t ino, const uint8_t *in, const uint8_t *lf) {
    if (!c->vcs)
        return 1;
    uint32_t t = 12 + 12 * (uint32_t)rd16(lf, 4);
    if (t + 4 > c->block_size)
        return 0;
    return rd32(lf, (int)t) == crc32c(e4_iseed(c, ino, in), lf, t);   /* W55: return 1 */
}

/* DDR-1237: 1 if the directory record at off ends inside its block and its
 * name inside the record. */
static int e4_rec_fits(uint32_t off, uint32_t rec, uint32_t nl, uint32_t bs) {
    return rec >= 8 + nl && off + rec <= bs;   /* LN3: return rec >= 8 */
}

/* 1 when the running transaction already holds block home. */
static int e4_in_txn(struct ext4_ctx *c, uint64_t home) {
    for (int i = 0; i < c->j.n; i++)
        if (c->j.home[i] == home)
            return 1;
    return 0;
}

/* DDR-1218: where inode `ino` lives (block and byte offset). 0 on success. */
static int e4_inode_loc(struct ext4_ctx *c, uint32_t ino, uint64_t *blk, uint32_t *off) {
    if (ino == 0)
        return -1;
    uint32_t group = (ino - 1) / c->inodes_per_group;
    uint32_t idx   = (ino - 1) % c->inodes_per_group;

    /* group descriptor -> inode table block */
    uint64_t desc_byte = (uint64_t)c->gd_block * c->block_size + (uint64_t)group * c->desc_size;
    uint64_t desc_blk  = desc_byte / c->block_size;
    uint32_t desc_off  = (uint32_t)(desc_byte % c->block_size);
    uint8_t *bb = (uint8_t *)(uintptr_t)c->blkbuf;
    if (e4_read_block(c, desc_blk, bb) != 0)
        return -1;                       /* P2.4: not another inode's bytes */
    uint64_t itable = rd32(bb, desc_off + 0x08);
    if (c->is64 && c->desc_size >= 64)
        itable |= (uint64_t)rd32(bb, desc_off + 0x28) << 32;

    /* inode within the table */
    uint64_t ino_byte = itable * c->block_size + (uint64_t)idx * c->inode_size;
    *blk = ino_byte / c->block_size;
    *off = (uint32_t)(ino_byte % c->block_size);
    return 0;
}

/* Load inode `ino` into `out` (out has room for inode_size bytes). 0 on success. */
static int e4_read_inode(struct ext4_ctx *c, uint32_t ino, uint8_t *out) {
    uint64_t ino_blk;
    uint32_t ino_off;
    if (e4_inode_loc(c, ino, &ino_blk, &ino_off) != 0)
        return -1;
    uint8_t *ib = (uint8_t *)(uintptr_t)c->inobuf;
    if (e4_read_block(c, ino_blk, ib) != 0)
        return -1;
    /* an inode may straddle two blocks only if inode_size > block_size, which we
     * do not support; inode_size (256) <= block_size always here. */
    for (uint32_t i = 0; i < c->inode_size; i++)
        out[i] = ib[ino_off + i];
    if (!e4_inode_ok(c, ino, out))                /* A12 §19.1 */
        return e4_vbad(c, "inode", ino);
    return 0;
}

static int e4_leaf_hdr(struct ext4_ctx *c, const uint8_t *lf) {
    return rd16(lf, 0) == EXT4_EXTENT_MAGIC && rd16(lf, 6) == 0 &&
           rd16(lf, 4) <= (c->block_size - 12) / 12 && rd16(lf, 2) <= rd16(lf, 4);
}

/* DDR-1218 A11 §18.1: leaf block pb of file ino (inode in), from the
 * running transaction when it holds the block, else read into leafbuf
 * (kept until the next commit or drop) once its checksum matches (A12).
 * 0 when unreadable, not a valid leaf, or (A12) a mismatch. Under the
 * mount lock. */
static const uint8_t *e4_leaf_get(struct ext4_ctx *c, uint32_t ino, const uint8_t *in,
                                  uint64_t pb) {
    if (!pb)
        return 0;                                  /* §18.11 fix 1: 0 is leafpb's "none" */
    const uint8_t *lf = 0;
    for (int i = 0; i < c->j.n; i++)
        if (c->j.home[i] == pb)
            lf = (const uint8_t *)(uintptr_t)c->j.pg[i];
    if (!lf) {
        if (c->leafpb != pb || !c->j.on) {         /* §18.12 fix 2: cache only when writable */
            c->leafpb = 0;
            const uint8_t *b = (const uint8_t *)(uintptr_t)c->leafbuf;
            if (e4_read_block(c, pb, (void *)(uintptr_t)c->leafbuf) != 0) {
                c->lkerr = 1;                      /* §18.13 fix 1: not a hole */
                return 0;
            }
            if (!e4_leaf_hdr(c, b)) {
                c->lkerr = 1;                      /* §19.11 item 1: not a hole */
                return 0;
            }
            if (!e4_leaf_ok(c, ino, in, b)) {      /* A12 §19.1 */
                e4_vbad(c, "leaf", pb);
                return 0;
            }
            c->leafpb = pb;
        }
        lf = (const uint8_t *)(uintptr_t)c->leafbuf;
    }
    if (!e4_leaf_hdr(c, lf)) {
        c->lkerr = 1;                              /* §19.11 item 1 */
        return 0;
    }
    return lf;
}

/* Map a file's logical block to a physical block via its extent tree, of
 * depth 0 or (A11) 1. Returns the physical block, or 0 if unmapped or
 * unsupported. DDR-1218: *uninit (when given) is 1 for a block of an
 * uninitialised extent. */
static uint64_t e4_bmap_x(struct ext4_ctx *c, uint32_t ino, const uint8_t *inode, uint32_t lblk,
                          int *uninit) {
    const uint8_t *eh = inode + 0x28;             /* i_block holds the extent header */
    if (rd16(eh, 0) != EXT4_EXTENT_MAGIC)
        return 0;                                  /* block-mapped: unsupported */
    uint16_t depth = rd16(eh, 6);
    if (depth > 1)
        return 0;                                  /* depth > 1: unsupported */
    if (depth == 1) {                              /* A11: the index entry, then its leaf */
        const uint8_t *ix = 0;
        for (uint16_t i = 0; i < rd16(eh, 2) && i < 4; i++)
            if (rd32(eh, 12 + 12 * i) <= lblk)
                ix = eh + 12 + 12 * (uint32_t)i;
        if (!ix)
            return 0;
        eh = e4_leaf_get(c, ino, inode, rd32(ix, 4) | ((uint64_t)rd16(ix, 8) << 32));   /* W50: drop this */
        if (!eh)
            return 0;
    }
    uint16_t n = rd16(eh, 2), cap = depth ? rd16(eh, 4) : 4;
    for (uint16_t i = 0; i < n && i < cap; i++) {
        const uint8_t *ee = eh + 12 + (uint32_t)i * 12;
        uint32_t ee_block = rd32(ee, 0);
        uint16_t ee_len = rd16(ee, 4);
        int un = 0;
        if (ee_len > 32768) { ee_len -= 32768; un = 1; }   /* uninitialized extent */
        uint64_t start = (uint64_t)rd32(ee, 8) | ((uint64_t)rd16(ee, 6) << 32);
        if (lblk >= ee_block && lblk < ee_block + ee_len) {
            if (uninit) *uninit = un;
            return start + (lblk - ee_block);
        }
    }
    return 0;
}

static uint64_t e4_bmap(struct ext4_ctx *c, uint32_t ino, const uint8_t *inode, uint32_t lblk) {
    return e4_bmap_x(c, ino, inode, lblk, 0);
}

/* DDR-1268: how many blocks a directory claims; -EIO when the disk has fewer.
 * The length is the volume's word, and every loop over a directory ends here. */
static int e4_dir_nblocks(struct ext4_ctx *c, const uint8_t *in, uint64_t *nb) {
    uint64_t size = rd32(in, 4) | ((uint64_t)rd32(in, 108) << 32);
    *nb = size / c->block_size + (size % c->block_size != 0);
    if (*nb <= c->bd->capacity_sectors / c->spb)
        return 0;
    c->lkerr = 1;
    return -EIO;
}

/* Find `name` (len) in directory dino (dir_inode); returns its inode number
 * or 0 (A12: with c->vbad set after a checksum mismatch). */
static uint32_t e4_dir_lookup(struct ext4_ctx *c, uint32_t dino, const uint8_t *dir_inode,
                              const char *name, int len) {
    uint64_t nblocks;
    if (e4_dir_nblocks(c, dir_inode, &nblocks) != 0)
        return 0;
    uint8_t *bb = (uint8_t *)(uintptr_t)c->blkbuf;
    for (uint64_t lb = 0; lb < nblocks; lb++) {
        uint64_t pb = e4_bmap(c, dino, dir_inode, (uint32_t)lb);
        if (!pb) {                                 /* A12; §18.13 fix 1 */
            c->lkerr = 1;                          /* DDR-1268: a hole is damage */
            return 0;
        }
        if (e4_read_block(c, pb, bb) != 0) {   /* §15.8: never scan a stale block */
            c->lkerr = 1;
            return 0;
        }
        if (!e4_dblk_ok(c, dino, dir_inode, bb)) {  /* A12 §19.1 */
            e4_vbad(c, "dir", pb);
            return 0;
        }
        uint32_t off = 0;
        while (off + 8 <= c->block_size) {
            uint32_t ino = rd32(bb, off);
            uint16_t rec = rd16(bb, off + 4);
            uint8_t  nl  = bb[off + 6];
            if (!e4_rec_fits(off, rec, nl, c->block_size)) break;
            if (ino != 0 && nl == len) {
                int match = 1;
                for (int i = 0; i < len; i++)
                    if ((char)bb[off + 8 + i] != name[i]) { match = 0; break; }
                if (match)
                    return ino;
            }
            off += rec;
        }
    }
    return 0;
}

/* Resolve an absolute path to an inode number (0 on failure); fills *is_dir. */
static uint32_t e4_resolve(struct ext4_ctx *c, const char *path, uint8_t *inode_out, int *is_dir) {
    uint32_t ino = EXT4_ROOT_INO;
    c->vbad = 0;                                  /* A12: this walk's result */
    c->lkerr = 0;
    if (e4_read_inode(c, ino, inode_out) != 0) {
        c->lkerr = 1;                          /* §15.9 item 5 */
        return 0;
    }
    while (*path == '/') path++;
    while (*path) {
        int len = 0;
        while (path[len] && path[len] != '/') len++;
        if (len == 0) break;
        if ((rd16(inode_out, 0) & 0xF000) != EXT4_S_IFDIR)
            return 0;
        uint32_t child = e4_dir_lookup(c, ino, inode_out, path, len);
        if (!child)
            return 0;
        if (e4_read_inode(c, child, inode_out) != 0) {
            c->lkerr = 1;                      /* §15.9 item 5 */
            return 0;
        }
        ino = child;
        path += len;
        while (*path == '/') path++;
    }
    if (is_dir)
        *is_dir = (rd16(inode_out, 0) & 0xF000) == EXT4_S_IFDIR;
    return ino;
}

/* ---- DDR-1218: checksums, journal, replay ---------------------------------- */

static int e4_write_block(struct ext4_ctx *c, uint64_t blk, const void *buf) {
    return c->bd->write(c->bd, blk * c->spb, buf, c->spb);
}

static int e4_flush(struct ext4_ctx *c) {
    return c->bd->flush ? c->bd->flush(c->bd) : -EIO;
}

/* §2.2: the superblock lives at byte 1024 of block 0. */
static uint8_t *e4_sb(struct ext4_ctx *c) {
    return (uint8_t *)(uintptr_t)c->j.sbpg + 1024;
}

/* §19.13 item 1: a logged copy of block 0 must carry the geometry mount
 * checked: the 24 bytes at 0x14 (first data block, block and cluster size,
 * blocks, clusters and inodes per group), s_magic and s_inode_size. Until
 * e4j_replay re-reads it, c->j.sbpg holds the copy mount checked. */
static int e4_sb_geom_same(struct ext4_ctx *c, const uint8_t *b0) {
    const uint8_t *a = e4_sb(c), *b = b0 + 1024;
    return memcmp(a + 0x14, b + 0x14, 24) == 0 && rd16(a, 0x38) == rd16(b, 0x38) &&
           rd16(a, 0x58) == rd16(b, 0x58);
}

static void e4_sb_csum_at(uint8_t *sb) {
    wr32(sb, 0x3FC, crc32c(~0u, sb, 0x3FC));
}

static void e4_sb_csum(struct ext4_ctx *c) {
    e4_sb_csum_at(e4_sb(c));
}

/* §2.2: the inode checksum, over the whole inode with both halves zeroed. */
static void e4_inode_csum(struct ext4_ctx *c, uint32_t ino, uint8_t *in) {
    uint8_t le[4];
    wr32(le, 0, ino);
    uint32_t seed = crc32c(c->j.fsseed, le, 4);
    seed = crc32c(seed, in + 0x64, 4);            /* i_generation */
    int hi = c->inode_size > 128 && rd16(in, 0x80) >= 4;  /* i_extra_isize */
    wr16(in, 0x7C, 0);
    if (hi) wr16(in, 0x82, 0);
    uint32_t cs = crc32c(seed, in, c->inode_size);
    wr16(in, 0x7C, (uint16_t)cs);
    if (hi) wr16(in, 0x82, (uint16_t)(cs >> 16));
}

/* Journal logical block -> physical (the journal is one extent, §2.4). */
static uint64_t e4j_phys(struct ext4_ctx *c, uint32_t lblk) {
    for (uint32_t i = 0; i < c->j.nx; i++)       /* DDR-1218 A1 */
        if (lblk - c->j.xl[i] < c->j.xn[i])
            return c->j.xp[i] + (lblk - c->j.xl[i]);
    return 0;
}

static void e4j_sb_csum(struct ext4_ctx *c) {
    uint8_t *jsb = (uint8_t *)(uintptr_t)c->j.jsbpg;
    wbe32(jsb, 0xFC, 0);
    wbe32(jsb, 0xFC, crc32c(~0u, jsb, 1024));
}

/* Write the journal superblock with s_start/s_sequence (direct write). */
static int e4j_sb_write(struct ext4_ctx *c, uint32_t start, uint32_t seq) {
    uint8_t *jsb = (uint8_t *)(uintptr_t)c->j.jsbpg;
    wbe32(jsb, 0x1C, start);
    wbe32(jsb, 0x18, seq);
    e4j_sb_csum(c);
    return e4_write_block(c, e4j_phys(c, 0), jsb);
}

/* Set or clear INCOMPAT_RECOVER in the fs superblock (direct write). */
static int e4_sb_recover(struct ext4_ctx *c, int on) {
    uint8_t *sb = e4_sb(c);
    uint32_t inc = rd32(sb, 0x60);
    wr32(sb, 0x60, on ? (inc | E4_INCOMPAT_RECOVER) : (inc & ~E4_INCOMPAT_RECOVER));
    e4_sb_csum(c);
    return e4_write_block(c, 0, (const void *)(uintptr_t)c->j.sbpg);
}

/* §2.3 step 6, and the end of a replay: the journal is empty again and the
 * volume needs no recovery. */
static int e4j_close(struct ext4_ctx *c) {
    if (e4j_sb_write(c, 0, c->j.seq) != 0 || e4_sb_recover(c, 0) != 0)
        return -EIO;
    return e4_flush(c) == 0 ? 0 : -EIO;
}

static void e4j_drop(struct ext4_ctx *c) {
    for (int i = 0; i < c->j.n; i++)
        pmm_free_page(c->j.pg[i]);
    c->j.n = 0;
    c->nvino = 0;                                 /* A12 */
    c->j.sbpend = 0;                              /* A7 §14.1 */
    c->leafpb = 0;                                /* A11: a leaf may have changed */
}

/* The running transaction's copy of block `home`, read from disk the first
 * time it is asked for. 0 when the transaction is full or out of memory. */
static uint8_t *e4j_get(struct ext4_ctx *c, uint64_t home) {
    for (int i = 0; i < c->j.n; i++)
        if (c->j.home[i] == home)
            return (uint8_t *)(uintptr_t)c->j.pg[i];
    if (c->j.n >= E4J_MAX)
        return 0;
    uint64_t pg = pmm_alloc_page();
    if (!pg)
        return 0;
    if (e4_read_block(c, home, (void *)(uintptr_t)pg) != 0) {
        pmm_free_page(pg);
        return 0;
    }
    c->j.home[c->j.n] = home;
    c->j.pg[c->j.n] = pg;
    c->j.n++;
    return (uint8_t *)(uintptr_t)pg;
}

/* A7: as e4j_get, with the reason for a 0: -EFBIG when the transaction is
 * full (§14.2), -EIO otherwise. */
static uint8_t *e4j_get_r(struct ext4_ctx *c, uint64_t home, int *r) {
    uint8_t *b = e4j_get(c, home);
    if (!b)
        *r = c->j.n >= E4J_MAX ? -EFBIG : -EIO;
    return b;
}

static int g_e4_crash;   /* DDR-1218 §3: the test-only crash hook */

void ext4_arm_crash(void) {
    __atomic_store_n(&g_e4_crash, 1, __ATOMIC_RELEASE);
}

/* §2.3 steps 3 to 6 for the running transaction (step 2, the data, is the
 * caller's, before this). 0 or -EIO; the transaction is dropped either way.
 * A3: any -EIO aborts the journal; nothing more is written until remount,
 * whose replay recovers the transaction if its commit block reached disk. */
static int e4j_commit(struct ext4_ctx *c) {
    int r = -EIO;
    uint32_t T = c->j.seq;
    uint32_t pos = c->j.first;
    uint64_t dpg = pmm_alloc_page();
    if (!dpg) { e4j_drop(c); return -ENOMEM; }
    uint8_t *d = (uint8_t *)(uintptr_t)dpg;
    uint8_t *jsb = (uint8_t *)(uintptr_t)c->j.jsbpg;
    uint8_t le[4];

    /* step 3: the journal points at the transaction; the volume needs recovery */
    if (e4j_sb_write(c, pos, T) != 0 || e4_sb_recover(c, 1) != 0 || e4_flush(c) != 0)
        goto out;
    /* step 4: descriptor, the logged copies, then the commit block */
    memset(d, 0, c->block_size);
    wbe32(d, 0, JBD2_MAGIC); wbe32(d, 4, JBD2_DESCRIPTOR); wbe32(d, 8, T);
    uint32_t t = 12;
    wbe32(le, 0, T);
    for (int i = 0; i < c->j.n; i++) {
        uint8_t *b = (uint8_t *)(uintptr_t)c->j.pg[i];
        uint32_t fl = (i ? JBD2_TAG_SAME_UUID : 0) | (i == c->j.n - 1 ? JBD2_TAG_LAST : 0);
        wbe32(d, (int)t, (uint32_t)c->j.home[i]);
        wbe32(d, (int)t + 8, (uint32_t)(c->j.home[i] >> 32));
        uint32_t m0 = be32(b, 0);
        if (m0 == JBD2_MAGIC) {                   /* escape: the copy starts at 0 */
            fl |= JBD2_TAG_ESCAPE;
            wbe32(b, 0, 0);
        }
        wbe32(d, (int)t + 4, fl);
        wbe32(d, (int)t + 12, crc32c(crc32c(c->j.jseed, le, 4), b, c->block_size));
        if (e4_write_block(c, e4j_phys(c, pos + 1 + (uint32_t)i), b) != 0)
            goto out;
        if (fl & JBD2_TAG_ESCAPE)
            wbe32(b, 0, m0);                      /* the home copy keeps its bytes */
        t += 16;
        if (!i) {                                 /* the first tag carries the UUID */
            memcpy(d + t, jsb + 0x30, 16);
            t += 16;
        }
    }
    wbe32(d, (int)c->block_size - 4, crc32c(c->j.jseed, d, c->block_size));
    if (e4_write_block(c, e4j_phys(c, pos), d) != 0 || e4_flush(c) != 0)
        goto out;
    memset(d, 0, c->block_size);
    wbe32(d, 0, JBD2_MAGIC); wbe32(d, 4, JBD2_COMMIT); wbe32(d, 8, T);
    wbe32(d, 0x10, crc32c(c->j.jseed, d, c->block_size));   /* h_chksum[0] */
    if (e4_write_block(c, e4j_phys(c, pos + 1 + (uint32_t)c->j.n), d) != 0 || e4_flush(c) != 0)
        goto out;
    c->j.seq = T + 1;                             /* durable from here */
    if (c->j.sbpend) {                            /* A7 §14.1, A8 §15.1 */
        static const int pend[4] = { 0x0C, 0x158, 0x10, 0xE8 };
        const uint8_t *t = 0;
        for (int i = 0; i < c->j.n; i++)
            if (c->j.home[i] == 0)
                t = (const uint8_t *)(uintptr_t)c->j.pg[i] + 1024;
        if (t) {
            uint8_t *sb = e4_sb(c);
            for (int k = 0; k < 4; k++)           /* free blocks, free inodes, */
                wr32(sb, pend[k], rd32(t, pend[k]));   /* the orphan head */
            e4_sb_csum(c);
        }
    }
    if (__atomic_exchange_n(&g_e4_crash, 0, __ATOMIC_ACQ_REL)) {
        kline k; kline_init(&k);
        kline_s(&k, "[ext4] crash-after-commit seq="); kline_d(&k, T);
        kline_s(&k, "\r\n"); kline_emit(&k);
        for (;;)
            yield();                              /* the gate kills QEMU here */
    }
    /* step 5: checkpoint */
    for (int i = 0; i < c->j.n; i++)
        if (e4_write_block(c, c->j.home[i], (const void *)(uintptr_t)c->j.pg[i]) != 0)
            goto out;
    if (e4_flush(c) != 0)
        goto out;
    /* step 6 */
    r = e4j_close(c);
out:
    if (r != 0) {                                 /* DDR-1218 A3 */
        c->j.abort = 1;
        kline k; kline_init(&k);
        kline_s(&k, "[ext4] journal aborted: read-only until remount\r\n");
        kline_emit(&k);
    }
    pmm_free_page(dpg);
    e4j_drop(c);
    return r;
}

/* §2.4: replay. The journal's block `pos` (wrapping inside [first, maxlen)). */
static uint32_t e4j_wrap(struct ext4_ctx *c, uint32_t pos) {
    return pos >= c->j.maxlen ? c->j.first + (pos - c->j.maxlen) : pos;
}

struct e4j_rv { uint64_t blk; uint32_t seq; };

/* One pass over the journal from s_start, as Linux's recovery does it:
 * pass 0 counts the complete transactions (every checksum verified), pass 1
 * collects the revokes of those transactions only, pass 2 replays them.
 * 0, or -EIO. */
static int e4j_pass(struct ext4_ctx *c, int pass, uint32_t *ntx, uint32_t *nblk,
                    struct e4j_rv *rv, uint32_t *nrv, uint8_t *jb, uint8_t *db) {
    uint8_t *jsb = (uint8_t *)(uintptr_t)c->j.jsbpg;
    uint32_t inc = be32(jsb, 0x28);
    int v3 = (inc & JBD2_IN_CSUM_V3) != 0, j64 = (inc & JBD2_IN_64BIT) != 0;
    uint32_t tagb = v3 ? 16 : (j64 ? 12 : 8);
    uint32_t pos = be32(jsb, 0x1C), seq = be32(jsb, 0x18);
    uint32_t done = 0, blocks = 0, last = pass ? *ntx : 0xFFFFFFFFu;
    uint32_t steps = 0;
    uint8_t le[4];
    while (done < last && steps++ < c->j.maxlen) {
        if (e4_read_block(c, e4j_phys(c, pos), jb) != 0)
            return -EIO;
        if (be32(jb, 0) != JBD2_MAGIC || be32(jb, 8) != seq)
            break;
        uint32_t type = be32(jb, 4);
        if (type == JBD2_DESCRIPTOR) {
            uint32_t tail = be32(jb, (int)c->block_size - 4);
            if (v3) {
                wbe32(jb, (int)c->block_size - 4, 0);
                int ok = crc32c(c->j.jseed, jb, c->block_size) == tail;
                wbe32(jb, (int)c->block_size - 4, tail);
                if (!ok) break;
            }
            uint32_t t = 12, end = c->block_size - (v3 ? 4u : 0u);
            uint32_t dpos = pos;
            int lastt = 0, bad = 0;
            while (!lastt && t + tagb <= end) {
                uint64_t home = be32(jb, (int)t);
                uint32_t fl = v3 ? be32(jb, (int)t + 4) : (uint32_t)(jb[t + 6] << 8 | jb[t + 7]);
                if (j64) home |= (uint64_t)be32(jb, (int)t + 8) << 32;
                dpos = e4j_wrap(c, dpos + 1);
                if (e4_read_block(c, e4j_phys(c, dpos), db) != 0)
                    return -EIO;
                if (v3) {
                    wbe32(le, 0, seq);
                    if (crc32c(crc32c(c->j.jseed, le, 4), db, c->block_size) != be32(jb, (int)t + 12))
                        bad = 1;
                }
                if (pass == 2 && !bad) {
                    int revoked = 0;
                    for (uint32_t k = 0; k < *nrv; k++)
                        if (rv[k].blk == home && (int32_t)(rv[k].seq - seq) >= 0)
                            revoked = 1;    /* A5: JBD2 tid_geq, wrap-aware */
                    if (!revoked) {
                        if (fl & JBD2_TAG_ESCAPE) wbe32(db, 0, JBD2_MAGIC);
                        if (home == 0 && !e4_sb_geom_same(c, db))
                            return -EIO;    /* §19.13 item 1: replay fails, read-only */
                        if (e4_write_block(c, home, db) != 0)
                            return -EIO;
                        blocks++;
                    }
                }
                lastt = (fl & JBD2_TAG_LAST) != 0;
                t += tagb;
                if (!(fl & JBD2_TAG_SAME_UUID)) t += 16;
            }
            if (bad) break;                       /* a torn transaction ends the log */
            pos = dpos;
        } else if (type == JBD2_REVOKE) {
            uint32_t cnt = be32(jb, 12);
            if (cnt > c->block_size) break;
            if (v3) {
                uint32_t tail = be32(jb, (int)c->block_size - 4);
                wbe32(jb, (int)c->block_size - 4, 0);
                int ok = crc32c(c->j.jseed, jb, c->block_size) == tail;
                if (!ok) break;
            }
            for (uint32_t o = 16; pass == 1 && o + (j64 ? 8u : 4u) <= cnt; o += j64 ? 8u : 4u) {
                uint64_t b = j64 ? ((uint64_t)be32(jb, (int)o) << 32) | be32(jb, (int)o + 4)
                                 : be32(jb, (int)o);
                uint32_t k = 0;
                while (k < *nrv && rv[k].blk != b) k++;
                if (k == *nrv) {
                    if (*nrv >= E4J_REVOKE_MAX) return -EIO;
                    (*nrv)++;
                    rv[k].blk = b;
                }
                rv[k].seq = seq;
            }
        } else if (type == JBD2_COMMIT) {
            if (v3) {
                uint32_t cs = be32(jb, 0x10);
                wbe32(jb, 0x10, 0);
                if (crc32c(c->j.jseed, jb, c->block_size) != cs) break;
            }
            done++;
            seq++;
        } else {
            break;
        }
        pos = e4j_wrap(c, pos + 1);
    }
    if (pass == 0) *ntx = done;
    if (pass == 2) *nblk = blocks;
    c->j.seq = seq;
    return 0;
}

/* Replay every complete transaction, then close the journal (§2.4). A
 * transaction that never committed contributes neither blocks nor revokes. */
static int e4j_replay(struct ext4_ctx *c) {
    uint64_t jbp = pmm_alloc_page(), dbp = pmm_alloc_page();
    struct e4j_rv *rv = (struct e4j_rv *)kmalloc(sizeof(struct e4j_rv) * E4J_REVOKE_MAX);
    int r = -ENOMEM;
    uint32_t ntx = 0, nblk = 0, nrv = 0;
    if (!jbp || !dbp || !rv)
        goto out;
    uint8_t *jb = (uint8_t *)(uintptr_t)jbp, *db = (uint8_t *)(uintptr_t)dbp;
    r = e4j_pass(c, 0, &ntx, &nblk, rv, &nrv, jb, db);
    if (r == 0 && ntx)
        r = e4j_pass(c, 1, &ntx, &nblk, rv, &nrv, jb, db);
    if (r == 0 && ntx)
        r = e4j_pass(c, 2, &ntx, &nblk, rv, &nrv, jb, db);
    if (r == 0 && e4_flush(c) != 0)
        r = -EIO;
    /* DDR-1218 A4: a replayed block 0 must not be overwritten by the copy
     * read at mount, which e4j_close writes back. */
    if (r == 0 && e4_read_block(c, 0, (void *)(uintptr_t)c->j.sbpg) != 0)
        r = -EIO;
    if (r == 0)
        r = e4j_close(c);
    kline k; kline_init(&k);
    kline_s(&k, "[ext4] replay txns="); kline_d(&k, ntx);
    kline_s(&k, " blocks="); kline_d(&k, nblk);
    kline_s(&k, " revoked="); kline_d(&k, nrv);
    kline_s(&k, r == 0 ? " ok\r\n" : " FAILED\r\n"); kline_emit(&k);
out:
    if (jbp) pmm_free_page(jbp);
    if (dbp) pmm_free_page(dbp);
    if (rv) kfree(rv);
    return r;
}

/* Unix seconds from the RTC (inode timestamps; H. Hinnant's days_from_civil). */
static uint32_t e4_now(void) {
    struct rtc_time rt;
    rtc_now(&rt);
    int64_t y = rt.year;
    unsigned m = rt.month, d = rt.day;
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    int64_t days = era * 146097 + (int64_t)doe - 719468;
    return (uint32_t)(days * 86400 + rt.hour * 3600 + rt.minute * 60 + rt.second);
}

/* §2.1 and §2.3: decide whether the volume is writable, replay if needed and
 * switch the journal to checksum v3. Leaves c->j.on 0 (read-only) on any
 * refusal; never fails the mount itself. */
/* DDR-1218 A5 §12.3: a time and, when the inode has room for it, its extra
 * field: the epoch (bits 32-33, as ext4_encode_extra_time gives for an
 * unsigned 32-bit RTC value) with nanoseconds 0. */
static void e4_set_time(uint8_t *in, uint32_t sec_off, uint32_t extra_off, uint32_t now) {
    wr32(in, (int)sec_off, now);
    if (128u + rd16(in, 0x80) >= extra_off + 4u)
        wr32(in, (int)extra_off, now >= 0x80000000u ? 1u : 0u);
}

/* DDR-1218 A5 §12.2: the devices a live context holds writable. A second
 * mount of one of them stays read-only, so a volume has one journal owner. */
#define E4_WR_MAX 4
static spinlock_t g_e4_wrlk = SPINLOCK_INIT;
static struct blk_device *g_e4_wr[E4_WR_MAX];

static const char *e4_wr_claim(struct blk_device *bd) {
    const char *why = 0;
    int free_slot = -1;
    uint64_t fl = spin_lock_irqsave(&g_e4_wrlk);
    for (int i = 0; i < E4_WR_MAX; i++) {
        if (g_e4_wr[i] == bd) why = "already writable";
        else if (!g_e4_wr[i] && free_slot < 0) free_slot = i;
    }
    if (!why && free_slot < 0) why = "too many writable";
    if (!why) g_e4_wr[free_slot] = bd;
    spin_unlock_irqrestore(&g_e4_wrlk, fl);
    return why;
}

static void e4_wr_release(struct blk_device *bd) {
    uint64_t fl = spin_lock_irqsave(&g_e4_wrlk);
    for (int i = 0; i < E4_WR_MAX; i++)
        if (g_e4_wr[i] == bd) g_e4_wr[i] = 0;
    spin_unlock_irqrestore(&g_e4_wrlk, fl);
}

static int e4_orphans(struct ext4_ctx *c);     /* A8 §15.3 */

static void e4j_init(struct ext4_ctx *c, uint8_t *blk0, uint64_t blk0pg) {
    struct e4j *j = &c->j;
    uint8_t *sb = blk0 + 1024;
    uint32_t compat = rd32(sb, 0x5C), inc = rd32(sb, 0x60), ro = rd32(sb, 0x64);
    uint16_t state = rd16(sb, 0x3A);
    const char *why = "geometry";                 /* the one line a refusal prints */
    uint64_t ipg = 0, jpg = 0;
    int claimed = 0;
    if (c->block_size != 4096 || c->inode_size != 256 || !c->bd->write || !c->bd->flush)
        goto no;
    why = "features";
    if ((inc & ~E4_INCOMPAT_OK) || !(inc & E4_INCOMPAT_FILETYPE) ||
        (ro & ~E4_RO_OK) || !(ro & E4_RO_METADATA_CSUM) ||
        (compat & E4_COMPAT_ORPHAN_FILE))         /* A8 §15.3 */
        goto no;
    why = "journal or state";
    if (!(compat & E4_COMPAT_HAS_JOURNAL) || rd32(sb, 0xE4) != 0 || !(state & 1) || (state & 2))
        goto no;
    why = "checksum type";
    if (sb[0x175] != 1)                           /* s_checksum_type: crc32c */
        goto no;
    why = e4_wr_claim(c->bd);                     /* A5: before any replay */
    if (why)
        goto no;
    claimed = 1;
    why = "journal inode";
    ipg = pmm_alloc_page();
    jpg = pmm_alloc_page();
    if (!ipg || !jpg) goto no;
    uint8_t *jin = (uint8_t *)(uintptr_t)ipg;
    if (e4_read_inode(c, rd32(sb, 0xE0), jin) != 0)
        goto no;
    /* DDR-1218 A1: the journal is inode 8's in-line extent list: depth 0, 1-4
     * entries in order from logical 0 with no gap, none uninitialised. */
    const uint8_t *eh = jin + 0x28;
    uint32_t nx = rd16(eh, 2);
    if (rd16(eh, 0) != EXT4_EXTENT_MAGIC || rd16(eh, 6) != 0 || nx < 1 || nx > 4)
        goto no;
    j->jlen = 0;
    for (uint32_t i = 0; i < nx; i++) {
        const uint8_t *x = eh + 12 + 12 * i;
        uint32_t len = rd16(x, 4);
        if (rd32(x, 0) != j->jlen || len == 0 || len > 32768)
            goto no;                              /* gap, or uninitialised */
        j->xl[i] = j->jlen;
        j->xn[i] = len;
        j->xp[i] = (uint64_t)rd32(x, 8) | ((uint64_t)rd16(x, 6) << 32);
        j->jlen += len;
    }
    j->nx = nx;
    why = "journal superblock";
    uint8_t *jsb = (uint8_t *)(uintptr_t)jpg;
    if (e4_read_block(c, j->xp[0], jsb) != 0)
        goto no;
    uint32_t jinc = be32(jsb, 0x28);
    if (be32(jsb, 0) != JBD2_MAGIC || be32(jsb, 4) != JBD2_SB_V2 || be32(jsb, 0xC) != 4096 ||
        be32(jsb, 0x24) != 0 || be32(jsb, 0x2C) != 0 ||
        (jinc & ~(JBD2_IN_REVOKE | JBD2_IN_64BIT | JBD2_IN_CSUM_V3)))
        goto no;
    j->first = be32(jsb, 0x14);
    j->maxlen = be32(jsb, 0x10);
    if (j->maxlen > j->jlen)
        goto no;
    why = "journal geometry";                     /* DDR-1218 A6 */
    if (j->first == 0 || j->first >= j->maxlen || j->maxlen - j->first < E4J_MAX + 2)
        goto no;
    uint32_t jstart = be32(jsb, 0x1C);
    if (jstart != 0 && (jstart < j->first || jstart >= j->maxlen))
        goto no;
    why = "journal superblock";
    j->jseed = crc32c(~0u, jsb + 0x30, 16);       /* fsseed: set at mount (A12) */
    if (jinc & JBD2_IN_CSUM_V3) {
        uint32_t cs = be32(jsb, 0xFC);
        wbe32(jsb, 0xFC, 0);
        if (jsb[0x50] != 4 || crc32c(~0u, jsb, 1024) != cs) {
            why = "journal superblock checksum";
            goto no;
        }
        wbe32(jsb, 0xFC, cs);
    }
    j->sbpg = blk0pg;
    j->jsbpg = jpg;
    j->seq = be32(jsb, 0x18);
    j->n = 0;
    why = "replay";
    if ((inc & E4_INCOMPAT_RECOVER) && be32(jsb, 0x1C) != 0) {
        if (e4j_replay(c) != 0)
            goto no2;
    } else if (inc & E4_INCOMPAT_RECOVER) {
        if (e4j_close(c) != 0)
            goto no2;
    }
    why = "journal upgrade";
    if (!(jinc & JBD2_IN_CSUM_V3)) {              /* as Linux does on a csum volume */
        jinc |= JBD2_IN_CSUM_V3 | JBD2_IN_REVOKE | (c->is64 ? JBD2_IN_64BIT : 0);
        wbe32(jsb, 0x28, jinc);
        jsb[0x50] = 4;
        if (e4j_sb_write(c, be32(jsb, 0x1C), j->seq) != 0 || e4_flush(c) != 0)
            goto no2;
    }
    pmm_free_page(ipg);
    ipg = 0;
    why = "orphan list";                          /* A8 §15.3 */
    if (e4_orphans(c) != 0)                       /* W30: skip this */
        goto no2;
    j->on = 1;
    return;
no2:
    j->sbpg = 0;
    j->jsbpg = 0;
no:
    if (claimed) e4_wr_release(c->bd);
    if (ipg) pmm_free_page(ipg);
    if (jpg) pmm_free_page(jpg);
    kputs("[ext4] read-only: ");
    kputs(why);
    kputs("\r\n");
}

/* ---- DDR-1218 A7 (P2a): block allocation, §14 ----------------------------- */

static uint64_t e4_sb_free(struct ext4_ctx *c) {
    const uint8_t *sb = e4_sb(c);
    return rd32(sb, 0x0C) | (c->is64 ? (uint64_t)rd32(sb, 0x158) << 32 : 0);
}

static uint64_t e4_sb_blocks(struct ext4_ctx *c) {
    const uint8_t *sb = e4_sb(c);
    return rd32(sb, 0x04) | (c->is64 ? (uint64_t)rd32(sb, 0x150) << 32 : 0);
}

/* The running transaction's copy of group g's descriptor. */
static uint8_t *e4_gd(struct ext4_ctx *c, uint32_t g, int *r) {
    uint64_t byte = (uint64_t)c->gd_block * c->block_size + (uint64_t)g * c->desc_size;
    uint8_t *b = e4j_get_r(c, byte / c->block_size, r);
    return b ? b + byte % c->block_size : 0;
}

static uint32_t e4_gd_free(struct ext4_ctx *c, const uint8_t *d) {
    return rd16(d, 0x0C) | (c->desc_size >= 64 ? (uint32_t)rd16(d, 0x2C) << 16 : 0);
}

static void e4_gd_set_free(struct ext4_ctx *c, uint8_t *d, uint32_t v) {
    wr16(d, 0x0C, (uint16_t)v);
    if (c->desc_size >= 64)
        wr16(d, 0x2C, (uint16_t)(v >> 16));
}

/* The descriptor's own checksum. */
static void e4_gd_csum(struct ext4_ctx *c, uint32_t g, uint8_t *d) {
    uint8_t le[4];
    wr32(le, 0, g);
    wr16(d, 0x1E, 0);
    uint32_t gc = crc32c(crc32c(c->j.fsseed, le, 4), d, c->desc_size);
    wr16(d, 0x1E, (uint16_t)gc);
}

/* §14.2: the bitmap's checksum into the descriptor, then the descriptor's. */
static void e4_gd_csums(struct ext4_ctx *c, uint32_t g, uint8_t *d, const uint8_t *bm) {
    uint32_t cs = crc32c(c->j.fsseed, bm, rd32(e4_sb(c), 0x24) / 8);  /* clusters/group */
    wr16(d, 0x18, (uint16_t)cs);
    if (c->desc_size >= 0x3C)
        wr16(d, 0x38, (uint16_t)(cs >> 16));
    e4_gd_csum(c, g, d);
}

/* A12 §19.1: the block bitmap of descriptor d; its checksum is checked
 * when the transaction takes its first copy. */
static uint8_t *e4_bitmap(struct ext4_ctx *c, const uint8_t *d, int *r) {
    uint64_t bb = rd32(d, 0x00);
    if (c->is64 && c->desc_size >= 64)
        bb |= (uint64_t)rd32(d, 0x20) << 32;
    int fresh = !e4_in_txn(c, bb);
    uint8_t *bm = e4j_get_r(c, bb, r);
    if (bm && fresh && c->vcs && !(rd16(d, 0x12) & E4_BG_BLOCK_UNINIT)) {
        int hi = c->desc_size >= 0x3C;
        uint32_t cs = crc32c(c->j.fsseed, bm, rd32(e4_sb(c), 0x24) / 8);
        uint32_t want = rd16(d, 0x18) | (hi ? (uint32_t)rd16(d, 0x38) << 16 : 0);
        if (!hi) cs &= 0xFFFFu;
        if (cs != want) {                         /* W56: if (0) */
            *r = e4_vbad(c, "bitmap", bb);
            return 0;
        }
    }
    return bm;
}

/* §14.2: one block, the first free one at or after `goal` in its group, then
 * from the group's start back to the goal, then each later group, wrapping
 * round. Groups with BLOCK_UNINIT are skipped. 0, -ENOSPC, -EFBIG or -EIO. */
static int e4_alloc(struct ext4_ctx *c, uint64_t goal, uint64_t *out) {
    const uint8_t *sb = e4_sb(c);
    uint32_t bpg = rd32(sb, 0x20), fdb = rd32(sb, 0x14);
    uint64_t nblk = e4_sb_blocks(c);
    if (bpg == 0 || nblk <= fdb)
        return -EIO;
    uint32_t ng = (uint32_t)((nblk - fdb + bpg - 1) / bpg);
    if (goal < fdb || goal >= nblk)
        goal = fdb;
    uint32_t g0 = (uint32_t)((goal - fdb) / bpg);
    int r = 0;
    for (uint32_t k = 0; k < ng; k++) {
        uint32_t g = (g0 + k) % ng;
        uint8_t *d = e4_gd(c, g, &r);
        if (!d)
            return r;
        if ((rd16(d, 0x12) & E4_BG_BLOCK_UNINIT) || e4_gd_free(c, d) == 0)
            continue;
        uint64_t gs = fdb + (uint64_t)g * bpg;
        uint32_t glen = nblk - gs < bpg ? (uint32_t)(nblk - gs) : bpg;
        uint8_t *bm = e4_bitmap(c, d, &r);
        if (!bm)
            return r;
        uint32_t from = k == 0 ? (uint32_t)(goal - gs) : 0;
        for (uint32_t s = 0; s < glen; s++) {
            uint32_t i = from + s < glen ? from + s : from + s - glen;
            if (bm[i >> 3] & (1u << (i & 7)))
                continue;
            bm[i >> 3] |= (uint8_t)(1u << (i & 7));             /* W8: drop this */
            e4_gd_set_free(c, d, e4_gd_free(c, d) - 1);         /* W9: drop this */
            e4_gd_csums(c, g, d, bm);
            *out = gs + i;
            return 0;
        }
    }
    return -ENOSPC;
}

/* §14.2: give data block pb back. -EIO if its bit is already clear. */
static int e4_free(struct ext4_ctx *c, uint64_t pb) {
    const uint8_t *sb = e4_sb(c);
    uint32_t bpg = rd32(sb, 0x20), fdb = rd32(sb, 0x14);
    if (bpg == 0 || pb < fdb || pb >= e4_sb_blocks(c))
        return -EIO;
    uint32_t g = (uint32_t)((pb - fdb) / bpg), i = (uint32_t)((pb - fdb) % bpg);
    int r = 0;
    uint8_t *d = e4_gd(c, g, &r);
    if (!d)
        return r;
    uint8_t *bm = e4_bitmap(c, d, &r);
    if (!bm)
        return r;
    if (!(bm[i >> 3] & (1u << (i & 7))))
        return -EIO;
    bm[i >> 3] &= (uint8_t)~(1u << (i & 7));
    e4_gd_set_free(c, d, e4_gd_free(c, d) + 1);
    e4_gd_csums(c, g, d, bm);
    return 0;
}

/* A8 §15.1: block 0's copy in the running transaction, made from the
 * in-memory page the first time it is asked for (§14.1). The in-memory page
 * takes its pending values once the commit is durable (e4j_commit). */
static uint8_t *e4_sb_txn(struct ext4_ctx *c, int *r) {
    int had = 0;
    for (int i = 0; i < c->j.n; i++)
        if (c->j.home[i] == 0)
            had = 1;
    uint8_t *b0 = e4j_get_r(c, 0, r);             /* W16: block 0 not journaled */
    if (!b0)
        return 0;
    if (!had)
        memcpy(b0, (const void *)(uintptr_t)c->j.sbpg, c->block_size);
    c->j.sbpend = 1;
    return b0 + 1024;
}

/* §14.1, §14.5a: `used` blocks more are in use (negative: freed), in block
 * 0's copy. */
static int e4_sb_account(struct ext4_ctx *c, int64_t used) {
    if (used == 0)
        return 0;
    int r = 0;
    uint8_t *sb = e4_sb_txn(c, &r);
    if (!sb)
        return r;
    uint64_t f = (rd32(sb, 0x0C) | (c->is64 ? (uint64_t)rd32(sb, 0x158) << 32 : 0)) -
                 (uint64_t)used;
    wr32(sb, 0x0C, (uint32_t)f);                   /* W10: drop these two */
    if (c->is64)
        wr32(sb, 0x158, (uint32_t)(f >> 32));
    e4_sb_csum_at(sb);
    return 0;
}

/* The inode's extent header, if P2a can change it: extents, depth 0, and
 * every extent initialised (§14.2; an uninitialised one's ee_len is 32768
 * plus its length, which e4_shrink must never read as a length). 0
 * otherwise. */
static uint8_t *e4_eh_ok(uint8_t *in) {
    uint8_t *eh = in + 0x28;
    if (!(rd32(in, 0x20) & EXT4_EXTENTS_FL) || rd16(eh, 0) != EXT4_EXTENT_MAGIC ||
        rd16(eh, 6) != 0 || rd16(eh, 2) > 4)
        return 0;
    uint16_t n = rd16(eh, 2);
    for (uint16_t i = 0; i < n; i++)
        if (rd16(eh, 12 + 12 * (uint32_t)i + 4) > 32768)
            return 0;                              /* an uninitialised extent */
    return eh;
}

/* §14.2: map logical block lb to pb, extending the last extent when both
 * continue it, else as a new extent. -EFBIG when the header already holds
 * mx extents (4 in an inode; A11: a leaf's eh_max). */
static int e4_ext_add(uint8_t *eh, uint32_t lb, uint64_t pb, uint16_t mx) {
    uint16_t n = rd16(eh, 2);
    if (n) {
        uint8_t *x = eh + 12 + 12 * (uint32_t)(n - 1);
        uint32_t xb = rd32(x, 0);
        uint16_t xl = rd16(x, 4);
        uint64_t xs = rd32(x, 8) | ((uint64_t)rd16(x, 6) << 32);
        if (xl < 32768 && xb + xl == lb && xs + xl == pb) {
            wr16(x, 4, (uint16_t)(xl + 1));
            return 0;
        }
    }
    if (n >= mx)
        return -EFBIG;                             /* W12: drop this check */
    uint8_t *x = eh + 12 + 12 * (uint32_t)n;
    wr32(x, 0, lb);
    wr16(x, 4, 1);
    wr16(x, 6, (uint16_t)(pb >> 32));
    wr32(x, 8, (uint32_t)pb);
    wr16(eh, 2, (uint16_t)(n + 1));
    return 0;
}

/* §14.2: the goal for the file's next block. */
static uint64_t e4_goal(struct ext4_ctx *c, uint32_t ino, const uint8_t *eh) {
    uint16_t n = rd16(eh, 2);
    if (n) {
        const uint8_t *x = eh + 12 + 12 * (uint32_t)(n - 1);
        return (rd32(x, 8) | ((uint64_t)rd16(x, 6) << 32)) + rd16(x, 4);
    }
    uint64_t blk;
    uint32_t off;
    if (e4_inode_loc(c, ino - (ino - 1) % c->inodes_per_group, &blk, &off) != 0)
        return 0;                                  /* the group's first inode */
    uint64_t itable = blk - (uint64_t)off / c->block_size;
    return itable + ((uint64_t)c->inodes_per_group * c->inode_size + c->block_size - 1) / c->block_size;
}

static uint64_t e4_iblocks(const uint8_t *in) {
    return rd32(in, 0x1C) | ((uint64_t)rd16(in, 0x74) << 32);
}

/* i_blocks moves by `nblk` fs blocks (sectors unless HUGE_FILE_FL). */
static void e4_iblocks_add(struct ext4_ctx *c, uint8_t *in, int64_t nblk) {
    int64_t unit = (rd32(in, 0x20) & E4_HUGE_FILE_FL) ? 1 : (int64_t)(c->block_size / 512);
    uint64_t v = e4_iblocks(in) + (uint64_t)(nblk * unit);   /* W14: drop this */
    wr32(in, 0x1C, (uint32_t)v);
    wr16(in, 0x74, (uint16_t)(v >> 32));
}

/* ---- DDR-1218 A11 (P3c): depth-1 extent trees, §18 ------------------------ */

static int e4_trim(struct ext4_ctx *c, uint8_t *eh, uint64_t nnb, int64_t *freed);
static uint8_t *e4_itxn(struct ext4_ctx *c, uint32_t ino, int *r);   /* A12 */

static uint16_t e4_leaf_max(struct ext4_ctx *c) {
    return (uint16_t)((c->block_size - 12) / 12);
}

/* §18.1: a leaf's tail checksum, seeded with inode ino's seed. */
static void e4_leaf_csum(struct ext4_ctx *c, uint32_t ino, const uint8_t *in, uint8_t *lf) {
    uint8_t le[4];
    wr32(le, 0, ino);
    uint32_t seed = crc32c(crc32c(c->j.fsseed, le, 4), in + 0x64, 4);
    uint32_t t = 12 + 12 * (uint32_t)rd16(lf, 4);
    wr32(lf, (int)t, crc32c(seed, lf, t));         /* W47: drop this */
}

/* §18.1: the extent header of a file that P3c can change: the inode's at
 * depth 0 (*lp = 0), or at depth 1 its single leaf, in the running
 * transaction (*lp = the leaf's block). 0 with *r set otherwise: more than
 * one leaf, a deeper tree, or any uninitialised extent (§18.9). */
static uint8_t *e4_feh(struct ext4_ctx *c, uint32_t ino, uint8_t *in, uint64_t *lp, int *r) {
    uint8_t *eh = in + 0x28;
    *lp = 0;
    *r = -EFBIG;
    if (!(rd32(in, 0x20) & EXT4_EXTENTS_FL) || rd16(eh, 0) != EXT4_EXTENT_MAGIC ||
        rd16(eh, 2) > 4 || rd16(eh, 6) > 1)
        return 0;
    if (rd16(eh, 6) == 1) {
        if (rd16(eh, 2) != 1)
            return 0;                              /* more than one leaf */
        uint64_t pb = rd32(eh, 16) | ((uint64_t)rd16(eh, 20) << 32);
        int fresh = !e4_in_txn(c, pb);
        eh = e4j_get_r(c, pb, r);                  /* W46: read it outside the transaction */
        if (!eh)
            return 0;
        *r = -EIO;
        if (rd16(eh, 0) != EXT4_EXTENT_MAGIC || rd16(eh, 6) != 0 ||
            rd16(eh, 4) > e4_leaf_max(c) || rd16(eh, 2) > rd16(eh, 4))
            return 0;
        if (fresh && !e4_leaf_ok(c, ino, in, eh)) { /* A12 §19.1 */
            *r = e4_vbad(c, "leaf", pb);
            return 0;
        }
        *r = -EFBIG;
        *lp = pb;
    }
    uint16_t n = rd16(eh, 2);
    for (uint16_t i = 0; i < n; i++)               /* §18.9: any uninitialised extent */
        if (rd16(eh, 12 + 12 * (uint32_t)i + 4) > 32768)
            return 0;
    return eh;
}

/* §18.1: map lb to a new block: into the inode at depth 0, converting to
 * depth 1 when a fifth extent is needed, or into the leaf at depth 1.
 * *meta counts the leaf blocks allocated. In the running transaction. */
static int e4_ext_append(struct ext4_ctx *c, uint32_t ino, uint8_t *in, uint32_t lb,
                         int64_t *meta) {
    uint64_t lp, pb = 0, np = 0;
    int r;
    uint8_t *eh = e4_feh(c, ino, in, &lp, &r);
    if (!eh)
        return r;
    r = e4_alloc(c, e4_goal(c, ino, eh), &pb);
    if (r != 0)
        return r;
    uint16_t cap = lp ? rd16(eh, 4) : 4;           /* W49: no limit for a leaf (§18.11 fix 2) */
    r = e4_ext_add(eh, lb, pb, cap);
    if (r == 0 && lp)
        e4_leaf_csum(c, ino, in, eh);
    if (r != -EFBIG || lp)
        return r;
    r = e4_alloc(c, pb + 1, &np);                  /* conversion: the leaf */
    if (r != 0)
        return r;
    uint8_t *lf = e4j_get_r(c, np, &r);
    if (!lf)
        return r;
    uint16_t n = rd16(eh, 2);
    memset(lf, 0, c->block_size);
    wr16(lf, 0, EXT4_EXTENT_MAGIC);
    wr16(lf, 2, n);
    wr16(lf, 4, e4_leaf_max(c));
    memcpy(lf + 12, eh + 12, 12 * (uint32_t)n);
    memset(eh + 12, 0, 48);
    wr16(eh, 2, 1);
    wr16(eh, 6, 1);                                /* W45: drop this */
    wr32(eh, 12, rd32(lf, 12));                    /* ei_block */
    wr32(eh, 16, (uint32_t)np);                    /* ei_leaf_lo */
    wr16(eh, 20, (uint16_t)(np >> 32));            /* ei_leaf_hi */
    e4_iblocks_add(c, in, 1);                      /* W48: drop this */
    (*meta)++;
    r = e4_ext_add(lf, lb, pb, e4_leaf_max(c));
    if (r == 0)
        e4_leaf_csum(c, ino, in, lf);
    return r;
}

/* §18.1: trim file inode in to nnb blocks. At depth 1 the leaf is trimmed;
 * once it holds four extents or fewer they move back into the inode and
 * the leaf is freed. *freed counts every freed block, the leaf included. */
static int e4_ftrim(struct ext4_ctx *c, uint32_t ino, uint8_t *in, uint64_t nnb,
                    int64_t *freed) {
    uint64_t lp;
    int r;
    uint8_t *eh = e4_feh(c, ino, in, &lp, &r);
    if (!eh)
        return r;
    r = e4_trim(c, eh, nnb, freed);                /* W51: keep the leaf's old count */
    if (r != 0 || !lp)
        return r;
    uint16_t n = rd16(eh, 2);
    if (n > 4) {
        e4_leaf_csum(c, ino, in, eh);
        return 0;
    }
    uint8_t *ih = in + 0x28;                       /* the collapse */
    memset(ih + 12, 0, 48);
    memcpy(ih + 12, eh + 12, 12 * (uint32_t)n);
    wr16(ih, 2, n);
    wr16(ih, 6, 0);
    r = e4_free(c, lp);                            /* W52: drop this and the count */
    if (r == 0)
        (*freed)++;
    return r;
}

static uint64_t e4_isize(const uint8_t *in) {
    return rd32(in, 4) | ((uint64_t)rd32(in, 108) << 32);
}

static void e4_set_isize(uint8_t *in, uint64_t v) {
    wr32(in, 4, (uint32_t)v);
    wr32(in, 108, (uint32_t)(v >> 32));
}

static int e4_reclaim_ok(struct ext4_ctx *c, uint32_t ino, uint8_t *in);

/* §14.1: the file's size becomes nsize (at least its size) and [off,
 * off + len) is written (src may be 0 when len is 0). New blocks are
 * allocated; every byte past the old size that the write does not cover
 * reads as zero. Data first and flushed (§2.3 step 2), then one commit.
 * Returns len, or -errno with nothing allocated. */
static int e4_grow_write(struct ext4_ctx *c, struct vfs_file *f, uint64_t off,
                         const uint8_t *src, uint32_t len, uint64_t nsize) {
    uint32_t ino = (uint32_t)f->cookie, bs = c->block_size;
    uint64_t bbp = pmm_alloc_page();
    if (!bbp)
        return -ENOMEM;
    uint8_t *bb = (uint8_t *)(uintptr_t)bbp;
    int r = 0;
    uint8_t *in = e4_itxn(c, ino, &r);            /* A12: first copy checked */
    if (!in)
        goto fail;
    uint64_t osize = e4_isize(in);
    if (nsize < osize)
        nsize = osize;
    uint64_t onb = (osize + bs - 1) / bs, nnb = (nsize + bs - 1) / bs;
    uint64_t lp = 0;
    const uint8_t *eh = e4_feh(c, ino, in, &lp, &r);
    if (!eh)
        goto fail;
    r = -EFBIG;
    if (nnb > (uint64_t)e4_leaf_max(c) * 32768u)   /* A11: one leaf */
        goto fail;
    uint64_t wend = off + len < osize ? off + len : osize;    /* the overwrite part */
    for (uint64_t lb = off / bs; len && off < wend && lb <= (wend - 1) / bs; lb++) {
        int un = 0;
        if (!e4_bmap_x(c, ino, in, (uint32_t)lb, &un) || un)
            goto fail;                             /* a hole or uninitialised */
    }
    for (uint32_t k = 0; k < rd16(eh, 2) && nnb > onb; k++) {  /* DDR-1277; FL4: drop this */
        const uint8_t *x = eh + 12 + 12 * k;
        if ((uint64_t)rd32(x, 0) + rd16(x, 4) > onb)
            goto fail;                             /* mapped past the size */
    }
    if (osize % bs && nsize > osize) {             /* §18.12 fix 1a (W62: drop) */
        int un = 0;                                /* the old last block's tail is zeroed */
        if (!e4_bmap_x(c, ino, in, (uint32_t)(onb - 1), &un) || un)
            goto fail;                             /* a hole or uninitialised */
    }
    r = -ENOSPC;
    if (nnb - onb > e4_sb_free(c))
        goto fail;
    int64_t meta = 0;                              /* A11: leaf blocks */
    uint64_t since = ktime_mono_ns();
    for (uint64_t lb = onb; lb < nnb; lb++) {      /* the plan, in the transaction */
        if (sched_breathe(&since) && !len) {       /* DDR-1277: killed. Data is still written */
            r = -EINTR;
            goto fail;
        }
        r = e4_ext_append(c, ino, in, (uint32_t)lb, &meta);
        if (r != 0)
            goto fail;
    }
    r = e4_sb_account(c, (int64_t)(nnb - onb) + meta);
    if (r != 0)
        goto fail;
    if (rd16(in, 0x1A) == 0) {                     /* §15.11: an open orphan */
        r = e4_reclaim_ok(c, ino, in);
        if (r != 0)
            goto fail;
    }
    /* step 2: the data. A block is touched if the write covers part of it,
     * if it is new, or if it is the old last block with a tail to zero. */
    r = -EIO;
    uint32_t otail = (uint32_t)(osize % bs);
    uint64_t lb0 = (off < osize ? off : osize) / bs;
    for (uint64_t lb = lb0; lb < nnb; lb++) {
        uint64_t bstart = lb * bs;
        int wcov = len && off < bstart + bs && off + len > bstart;
        int isnew = lb >= onb;
        int tail = lb + 1 == onb && otail && nsize > osize;
        if (!wcov && !isnew && !tail)             /* W17: drop "&& !isnew" */
            continue;
        uint64_t pb = e4_bmap(c, ino, in, (uint32_t)lb);
        if (!pb)
            goto fail;                             /* §18.12 fix 1b: never block 0 */
        uint64_t ws = off > bstart ? off - bstart : 0;
        uint64_t we = off + len < bstart + bs ? off + len - bstart : bs;
        if (isnew) {
            memset(bb, 0, bs);
        } else if (!wcov || ws != 0 || we != bs || tail) {
            if (e4_read_block(c, pb, bb) != 0)
                goto fail;
        }
        if (tail)
            memset(bb + otail, 0, bs - otail);    /* W18: drop this */
        if (wcov)
            memcpy(bb + ws, src + (bstart + ws - off), (uint32_t)(we - ws));
        if (e4_write_block(c, pb, bb) != 0)
            goto fail;
    }
    if (e4_flush(c) != 0)                          /* step 2 ends here */
        goto fail;
    if (nsize > osize)
        e4_set_isize(in, nsize);                   /* W13: drop this */
    e4_iblocks_add(c, in, (int64_t)(nnb - onb));
    uint32_t now = e4_now();
    e4_set_time(in, 0x0C, 0x84, now);              /* i_ctime, A5 */
    e4_set_time(in, 0x10, 0x88, now);              /* i_mtime, A5 */
    e4_inode_csum(c, ino, in);
    pmm_free_page(bbp);
    r = e4j_commit(c);
    if (r != 0)
        return r;
    if (nsize > f->size)
        f->size = nsize;
    return (int)len;
fail:
    e4j_drop(c);
    pmm_free_page(bbp);
    return r;
}

/* §14.1: free every block from logical block nnb on and trim the extents;
 * *freed counts them. In the running transaction. */
static int e4_trim(struct ext4_ctx *c, uint8_t *eh, uint64_t nnb, int64_t *freed) {
    uint16_t n = rd16(eh, 2);
    uint64_t since = ktime_mono_ns();
    while (n) {
        uint8_t *x = eh + 12 + 12 * (uint32_t)(n - 1);
        uint32_t xb = rd32(x, 0);
        uint16_t xl = rd16(x, 4);
        uint64_t xs = rd32(x, 8) | ((uint64_t)rd16(x, 6) << 32);
        if ((uint64_t)xb + xl <= nnb)
            break;
        uint32_t keep = xb >= nnb ? 0 : (uint32_t)(nnb - xb);
        for (uint32_t k = keep; k < xl; k++) {
            (void)sched_breathe(&since);           /* DDR-1277: killed or not, this ends */
            int r = e4_free(c, xs + k);
            if (r != 0)
                return r;
            (*freed)++;
        }
        if (keep) {
            wr16(x, 4, (uint16_t)keep);
            break;
        }
        n--;
    }
    wr16(eh, 2, n);
    return 0;
}

/* §14.1: shrink to nsize. Every block past the new last block is freed and
 * the extents trimmed; one commit. */
static int e4_shrink(struct ext4_ctx *c, struct vfs_file *f, uint64_t nsize) {
    uint32_t ino = (uint32_t)f->cookie, bs = c->block_size;
    int r = 0;
    uint8_t *in = e4_itxn(c, ino, &r);            /* A12: first copy checked */
    if (!in) {
        e4j_drop(c);
        return r;
    }
    int64_t freed = 0;
    r = e4_ftrim(c, ino, in, (nsize + bs - 1) / bs, &freed);   /* A11 */
    if (r != 0)
        goto fail;
    r = e4_sb_account(c, -freed);                  /* W15: account 0 */
    if (r != 0)
        goto fail;
    e4_set_isize(in, nsize);
    e4_iblocks_add(c, in, -freed);
    uint32_t now = e4_now();
    e4_set_time(in, 0x0C, 0x84, now);
    e4_set_time(in, 0x10, 0x88, now);
    e4_inode_csum(c, ino, in);
    r = e4j_commit(c);
    if (r == 0)
        f->size = nsize;
    return r;
fail:
    e4j_drop(c);
    return r;
}

/* ---- DDR-1218 A8 (P2b): names and inodes, §15 ------------------------------ */

static uint32_t e4_gd_ifree(struct ext4_ctx *c, const uint8_t *d) {
    return rd16(d, 0x0E) | (c->desc_size >= 64 ? (uint32_t)rd16(d, 0x2E) << 16 : 0);
}

static void e4_gd_set_ifree(struct ext4_ctx *c, uint8_t *d, uint32_t v) {
    wr16(d, 0x0E, (uint16_t)v);
    if (c->desc_size >= 64)
        wr16(d, 0x2E, (uint16_t)(v >> 16));
}

static uint32_t e4_gd_unused(struct ext4_ctx *c, const uint8_t *d) {
    return rd16(d, 0x1C) | (c->desc_size >= 64 ? (uint32_t)rd16(d, 0x32) << 16 : 0);
}

static void e4_gd_set_unused(struct ext4_ctx *c, uint8_t *d, uint32_t v) {
    wr16(d, 0x1C, (uint16_t)v);
    if (c->desc_size >= 64)
        wr16(d, 0x32, (uint16_t)(v >> 16));
}

/* The running transaction's copy of the group's inode bitmap. */
static uint8_t *e4_ibitmap(struct ext4_ctx *c, const uint8_t *d, int *r) {
    uint64_t bb = rd32(d, 0x04);
    if (c->is64 && c->desc_size >= 64)
        bb |= (uint64_t)rd32(d, 0x24) << 32;
    int fresh = !e4_in_txn(c, bb);
    uint8_t *ibm = e4j_get_r(c, bb, r);
    if (ibm && fresh && c->vcs && !(rd16(d, 0x12) & E4_BG_INODE_UNINIT)) {   /* A12 */
        int hi = c->desc_size >= 64;
        uint32_t cs = crc32c(c->j.fsseed, ibm, c->inodes_per_group / 8);
        uint32_t want = rd16(d, 0x1A) | (hi ? (uint32_t)rd16(d, 0x3A) << 16 : 0);
        if (!hi) cs &= 0xFFFFu;
        if (cs != want) {
            *r = e4_vbad(c, "ibitmap", bb);
            return 0;
        }
    }
    return ibm;
}

/* §15.1: the inode bitmap's checksum into the descriptor. */
static void e4_ibm_csum(struct ext4_ctx *c, uint8_t *d, const uint8_t *ibm) {
    uint32_t cs = crc32c(c->j.fsseed, ibm, c->inodes_per_group / 8);
    wr16(d, 0x1A, (uint16_t)cs);                          /* W25: drop these */
    if (c->desc_size >= 64)
        wr16(d, 0x3A, (uint16_t)(cs >> 16));
}

/* §15.1: s_free_inodes_count moves by `delta`, in block 0's copy. */
static int e4_sb_inodes(struct ext4_ctx *c, int32_t delta) {
    int r = 0;
    uint8_t *sb = e4_sb_txn(c, &r);
    if (!sb)
        return r;
    wr32(sb, 0x10, rd32(sb, 0x10) + (uint32_t)delta);
    e4_sb_csum_at(sb);
    return 0;
}

/* §15.1: an inode, the first free one at or after s_first_ino, in group g0
 * first, then the others in order; INODE_UNINIT groups are skipped. 0,
 * -ENOSPC, -EFBIG or -EIO. */
static int e4_ialloc(struct ext4_ctx *c, uint32_t g0, uint32_t *out) {
    const uint8_t *sb = e4_sb(c);
    uint32_t ipg = c->inodes_per_group, icount = rd32(sb, 0x00), first = rd32(sb, 0x54);
    if (ipg == 0 || ipg % 8 || icount == 0)
        return -EIO;
    uint32_t ng = (icount + ipg - 1) / ipg;
    int r = 0;
    for (uint32_t k = 0; k < ng; k++) {
        uint32_t g = (g0 + k) % ng;
        uint8_t *d = e4_gd(c, g, &r);
        if (!d)
            return r;
        if ((rd16(d, 0x12) & E4_BG_INODE_UNINIT) || e4_gd_ifree(c, d) == 0)
            continue;
        uint8_t *ibm = e4_ibitmap(c, d, &r);
        if (!ibm)
            return r;
        for (uint32_t i = 0; i < ipg; i++) {
            uint32_t ino = g * ipg + i + 1;
            if (ino < first || ino > icount || (ibm[i >> 3] & (1u << (i & 7))))
                continue;
            ibm[i >> 3] |= (uint8_t)(1u << (i & 7));
            e4_gd_set_ifree(c, d, e4_gd_ifree(c, d) - 1);     /* W24: drop this */
            uint32_t unused = e4_gd_unused(c, d);
            if (unused <= ipg && i >= ipg - unused)
                e4_gd_set_unused(c, d, ipg - i - 1);          /* W32: drop this */
            e4_ibm_csum(c, d, ibm);
            e4_gd_csum(c, g, d);
            if (c->nvino < 16)
                c->vino[c->nvino++] = ino;        /* A12: new, not checked */
            *out = ino;
            return e4_sb_inodes(c, -1);
        }
    }
    return -ENOSPC;
}

/* §15.1: inode ino's bit is cleared and the free counts rise. -EIO if the
 * bit is already clear. */
static int e4_ifree(struct ext4_ctx *c, uint32_t ino) {
    uint32_t ipg = c->inodes_per_group;
    if (ino == 0 || ipg == 0)
        return -EIO;
    uint32_t g = (ino - 1) / ipg, i = (ino - 1) % ipg;
    int r = 0;
    uint8_t *d = e4_gd(c, g, &r);
    if (!d)
        return r;
    uint8_t *ibm = e4_ibitmap(c, d, &r);
    if (!ibm)
        return r;
    if (!(ibm[i >> 3] & (1u << (i & 7))))
        return -EIO;
    ibm[i >> 3] &= (uint8_t)~(1u << (i & 7));             /* W23: drop this */
    e4_gd_set_ifree(c, d, e4_gd_ifree(c, d) + 1);
    e4_ibm_csum(c, d, ibm);
    e4_gd_csum(c, g, d);
    return e4_sb_inodes(c, 1);
}

/* §15.10: add block b to the set u[0..*n), counting it once. 0, or -EFBIG
 * when the set would pass E4J_MAX. */
static int e4_rc_add(uint64_t *u, int *n, uint64_t b) {
    for (int i = 0; i < *n; i++)
        if (u[i] == b)
            return 0;
    if (*n >= E4J_MAX)
        return -EFBIG;
    u[(*n)++] = b;
    return 0;
}

/* §15.9 items 1 and 6, §15.10, §18.7, §18.8: can e4_inode_free reclaim
 * inode ino in one transaction? Its extents must be ones e4_ftrim accepts
 * (e4_feh: depth 0, or depth 1 with one leaf), it must have no external
 * xattr block (i_file_acl, 0x68 and 0x76), and the release transaction must
 * fit E4J_MAX: 4 fixed blocks (the inode's table block, block 0, the inode
 * bitmap, the orphan predecessor's table block), at depth 1 the leaf block,
 * one block bitmap per group the extents and the leaf cover, one per
 * distinct descriptor block of those groups and the inode's. 0 or -EFBIG
 * (or e4_feh's error). */
static int e4_reclaim_ok(struct ext4_ctx *c, uint32_t ino, uint8_t *in) {
    uint64_t lp;
    int r;
    uint8_t *eh = e4_feh(c, ino, in, &lp, &r);
    if (!eh)
        return r;
    if (rd32(in, 0x68) != 0 || rd16(in, 0x76) != 0)
        return -EFBIG;
    const uint8_t *sb = e4_sb(c);
    uint32_t bpg = rd32(sb, 0x20), fdb = rd32(sb, 0x14), ipg = c->inodes_per_group;
    uint32_t bs = c->block_size, ds = c->desc_size;
    if (bpg == 0 || ipg == 0 || ino == 0 || bs == 0)
        return -EFBIG;
    uint64_t grp[E4J_MAX], gdb[E4J_MAX];
    int ng = 0, nd = 0, fixed = lp ? 5 : 4;
    uint32_t ig = (ino - 1) / ipg;
    if (e4_rc_add(gdb, &nd, ((uint64_t)c->gd_block * bs + (uint64_t)ig * ds) / bs) != 0)
        return -EFBIG;
    if (lp) {                                      /* §18.8: the leaf's own group */
        if (lp < fdb)
            return -EFBIG;
        uint64_t g = (lp - fdb) / bpg;
        if (e4_rc_add(grp, &ng, g) != 0 ||
            e4_rc_add(gdb, &nd, ((uint64_t)c->gd_block * bs + g * ds) / bs) != 0)
            return -EFBIG;
    }
    uint16_t n = rd16(eh, 2);
    for (uint16_t i = 0; i < n; i++) {
        const uint8_t *x = eh + 12 + 12 * (uint32_t)i;
        uint16_t xl = rd16(x, 4);
        uint64_t xs = rd32(x, 8) | ((uint64_t)rd16(x, 6) << 32);
        if (xl == 0)
            continue;
        if (xs < fdb)
            return -EFBIG;
        uint64_t g0 = (xs - fdb) / bpg, g1 = (xs + xl - 1 - fdb) / bpg;
        for (uint64_t g = g0; g <= g1; g++) {
            if (e4_rc_add(grp, &ng, g) != 0 ||
                e4_rc_add(gdb, &nd, ((uint64_t)c->gd_block * bs + g * ds) / bs) != 0)
                return -EFBIG;
            if (fixed + ng + nd > E4J_MAX)
                return -EFBIG;
        }
    }
    return fixed + ng + nd > E4J_MAX ? -EFBIG : 0;
}

/* §15.1: free inode ino, whose table copy `in` has links 0: its data blocks
 * (P2a's truncate path), its bit and counts, then i_dtime. In the running
 * transaction. */
static int e4_inode_free(struct ext4_ctx *c, uint32_t ino, uint8_t *in) {
    int rc = e4_reclaim_ok(c, ino, in);
    if (rc != 0)
        return rc;
    int64_t freed = 0;
    int r = e4_ftrim(c, ino, in, 0, &freed);       /* A11: depth 0 or 1 */
    if (r == 0)
        r = e4_sb_account(c, -freed);
    if (r == 0)
        r = e4_ifree(c, ino);
    if (r != 0)
        return r;
    e4_set_isize(in, 0);
    e4_iblocks_add(c, in, -freed);
    wr32(in, 0x14, e4_now());                              /* i_dtime */
    e4_inode_csum(c, ino, in);
    return 0;
}

/* The running transaction's copy of inode ino. */
static uint8_t *e4_itxn(struct ext4_ctx *c, uint32_t ino, int *r) {
    uint64_t blk;
    uint32_t off;
    if (e4_inode_loc(c, ino, &blk, &off) != 0) {
        *r = -EIO;
        return 0;
    }
    uint8_t *b = e4j_get_r(c, blk, r);
    if (!b)
        return 0;
    /* A12 §19.1: the first time this transaction takes inode ino, its bytes
     * are still the device's, so its checksum is checked; later takes may
     * see this transaction's own changes and are not. */
    for (int i = 0; i < c->nvino; i++)
        if (c->vino[i] == ino)
            return b + off;
    if (!e4_inode_ok(c, ino, b + off)) {
        *r = e4_vbad(c, "inode", ino);
        return 0;
    }
    if (c->nvino < 16)
        c->vino[c->nvino++] = ino;
    return b + off;
}

/* §15.1: a directory block's checksum tail (inode 0, rec_len 12, type 0xDE). */
static int e4_dtail_ok(const uint8_t *b, uint32_t bs) {
    return rd32(b, (int)bs - 12) == 0 && rd16(b, (int)bs - 8) == 12 &&
           b[bs - 6] == 0 && b[bs - 5] == 0xDE;
}

/* §15.1: the tail checksum, seeded with directory inode din's seed. */
static void e4_dir_csum(struct ext4_ctx *c, uint32_t dino, const uint8_t *din, uint8_t *b) {
    uint8_t le[4];
    wr32(le, 0, dino);
    uint32_t seed = crc32c(crc32c(c->j.fsseed, le, 4), din + 0x64, 4);
    wr32(b, (int)c->block_size - 4, crc32c(seed, b, c->block_size - 12));
}

static uint32_t e4_rec(uint32_t nl) { return (8u + nl + 3u) & ~3u; }

/* In block b: the entry for `name` (mode 0; its previous entry in *prev, -1
 * when first) or the entry with room for `need` more bytes after its own
 * (mode 1). The entry's offset, -1 if none, -2 if the block is malformed. */
static int e4_dir_at(const uint8_t *b, uint32_t bs, int mode, const char *name,
                     uint32_t n, int *prev) {
    uint32_t off = 0, end = bs - 12;
    int pv = -1;
    while (off < end) {
        if (end - off < 12)                        /* §17.8 item 1 */
            return -2;
        uint32_t ino = rd32(b, (int)off);
        uint16_t rec = rd16(b, (int)off + 4);
        uint8_t nl = b[off + 6];
        if (rec < 12 || (rec & 3) || off + rec > end || (ino && e4_rec(nl) > rec))
            return -2;
        if (mode == 0 && ino && nl == n && memcmp(b + off + 8, name, n) == 0) {
            *prev = pv;
            return (int)off;
        }
        if (mode == 1 && rec - (ino ? e4_rec(nl) : 0) >= n)
            return (int)off;
        pv = (int)off;
        off += rec;
    }
    return -1;
}

/* §15.1: directory din (a copy) block by block, read into scratch s. 0 with
 * *pb, *off (and *prev in mode 0); -ENOENT when no block has it; -EROFS for
 * a hole or a block without a tail; -EIO. */
static int e4_dir_scan(struct ext4_ctx *c, uint32_t dino, const uint8_t *din, uint8_t *s,
                       int mode, const char *name, uint32_t n, uint64_t *pb, int *off,
                       int *prev) {
    uint32_t bs = c->block_size;
    uint64_t nb;
    c->vbad = 0;
    c->lkerr = 0;                         /* DDR-1218 §19.7 */
    if (e4_dir_nblocks(c, din, &nb) != 0)
        return -EIO;
    for (uint64_t lb = 0; lb < nb; lb++) {
        int un = 0;
        uint64_t p = e4_bmap_x(c, dino, din, (uint32_t)lb, &un);
        if (!p || un)
            return (c->vbad || (!p && c->lkerr)) ? -EIO : -EROFS;
        if (e4_read_block(c, p, s) != 0)
            return -EIO;
        if (!e4_dblk_ok(c, dino, din, s))          /* A12 §19.1; §19.10 item 2 */
            return e4_vbad(c, "dir", p);
        if (!e4_dtail_ok(s, bs))
            return -EROFS;
        int o = e4_dir_at(s, bs, mode, name, n, prev);
        if (o == -2)
            return -EIO;
        if (o >= 0) {
            *pb = p;
            *off = o;
            return 0;
        }
    }
    return -ENOENT;
}

/* §15.1: a regular-file entry at offset off: in place of an empty first
 * entry, or in the slack after a used one. */
static uint32_t e4_dir_put(uint8_t *b, uint32_t off, uint32_t ino, const char *name, uint32_t nl) {
    uint16_t rec = rd16(b, (int)off + 4);
    if (rd32(b, (int)off)) {
        uint32_t used = e4_rec(b[off + 6]);
        wr16(b, (int)off + 4, (uint16_t)used);
        off += used;
        rec = (uint16_t)(rec - used);
    }
    wr32(b, (int)off, ino);
    wr16(b, (int)off + 4, rec);
    b[off + 6] = (uint8_t)nl;
    b[off + 7] = 1;                                        /* EXT4_FT_REG_FILE */
    memcpy(b + off + 8, name, nl);
    return off;
}

/* path's parent directory: *dino and a copy in din; *name, *nl the last
 * component. */
static int e4_parent(struct ext4_ctx *c, const char *path, uint8_t *din, uint32_t *dino,
                     const char **name, uint32_t *nl) {
    uint32_t len = 0;
    while (path[len])
        len++;
    uint32_t k = len;
    while (k && path[k - 1] != '/')
        k--;
    *name = path + k;
    *nl = len - k;
    if (*nl == 0)
        return -ENOENT;
    if (*nl > 255 || k >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    char pp[VFS_PATH_MAX];
    memcpy(pp, path, k);
    pp[k] = 0;
    int isd = 0;
    *dino = e4_resolve(c, pp, din, &isd);
    if (!*dino && (c->vbad || c->lkerr))
        return -EIO;                              /* A12 §19.1, §15.8 */
    return *dino && isd ? 0 : -ENOENT;
}

/* §15.1: the parent's mtime, ctime and checksum. */
static void e4_dir_touch(struct ext4_ctx *c, uint32_t dino, uint8_t *pin) {
    uint32_t now = e4_now();
    e4_set_time(pin, 0x0C, 0x84, now);
    e4_set_time(pin, 0x10, 0x88, now);
    e4_inode_csum(c, dino, pin);
}

/* §15.1: .create, an empty regular file. One transaction. */
static int ext4_create(void *ctx, const char *path, struct vfs_file *out) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)
        return -EROFS;
    uint32_t bs = c->block_size;
    uint64_t dp = pmm_alloc_page(), sp = pmm_alloc_page();
    int r = -ENOMEM;
    if (!dp || !sp)
        goto out;
    uint8_t *din = (uint8_t *)(uintptr_t)dp, *s = (uint8_t *)(uintptr_t)sp;
    uint32_t dino = 0, nl = 0;
    const char *name = 0;
    r = e4_parent(c, path, din, &dino, &name, &nl);
    if (r != 0)
        goto out;
    r = -EROFS;
    if ((rd32(din, 0x20) & E4_INDEX_FL) || !e4_eh_ok(din))
        goto out;                                  /* never converted (§15.1) */
    uint64_t pb = 0;
    int off = 0, prev = 0;
    r = e4_dir_scan(c, dino, din, s, 0, name, nl, &pb, &off, &prev);
    if (r == 0)
        r = -EEXIST;
    if (r != -ENOENT)
        goto out;
    r = e4_dir_scan(c, dino, din, s, 1, 0, e4_rec(nl), &pb, &off, &prev);
    int grow = r == -ENOENT;                       /* W28: -ENOSPC instead */
    if (r != 0 && !grow)
        goto out;
    uint32_t ino = 0;
    r = e4_ialloc(c, (dino - 1) / c->inodes_per_group, &ino);
    if (r != 0)
        goto fail;
    uint8_t *in = e4_itxn(c, ino, &r);
    if (!in)
        goto fail;
    uint32_t gen = rd32(in, 0x64) + 1;
    uint32_t xi = rd16(e4_sb(c), 0x15E);           /* s_want_extra_isize */
    if (xi < 4 || xi > c->inode_size - 128)
        xi = c->inode_size - 128 < 32 ? c->inode_size - 128 : 32;
    memset(in, 0, c->inode_size);
    wr16(in, 0x00, (uint16_t)(EXT4_S_IFREG | 0644));
    wr16(in, 0x1A, 1);                             /* i_links_count */
    wr32(in, 0x20, EXT4_EXTENTS_FL);
    wr16(in, 0x28, EXT4_EXTENT_MAGIC);             /* 0 entries, depth 0 */
    wr16(in, 0x28 + 4, 4);                         /* eh_max */
    wr32(in, 0x64, gen);
    wr16(in, 0x80, (uint16_t)xi);
    uint32_t now = e4_now();
    e4_set_time(in, 0x08, 0x8C, now);              /* atime */
    e4_set_time(in, 0x0C, 0x84, now);              /* ctime */
    e4_set_time(in, 0x10, 0x88, now);              /* mtime */
    if (128u + xi >= 0x98)
        e4_set_time(in, 0x90, 0x94, now);          /* crtime */
    e4_inode_csum(c, ino, in);
    uint8_t *pin = e4_itxn(c, dino, &r);
    if (!pin)
        goto fail;
    uint8_t *db;
    if (grow) {                                    /* §15.1: one more block */
        uint8_t *eh = e4_eh_ok(pin);
        uint64_t lb = (e4_isize(pin) + bs - 1) / bs;
        r = -ENOSPC;
        if (!eh)
            goto fail;
        r = e4_alloc(c, e4_goal(c, dino, eh), &pb);
        if (r == 0)
            r = e4_ext_add(eh, (uint32_t)lb, pb, 4);
        if (r == -EFBIG)
            r = -ENOSPC;
        if (r == 0)
            r = e4_sb_account(c, 1);
        if (r != 0)
            goto fail;
        db = e4j_get_r(c, pb, &r);
        if (!db)
            goto fail;
        memset(db, 0, bs);
        wr16(db, 4, (uint16_t)(bs - 12));
        wr16(db, (int)bs - 8, 12);                 /* the tail */
        db[bs - 5] = 0xDE;
        off = 0;
        e4_set_isize(pin, (lb + 1) * bs);
        e4_iblocks_add(c, pin, 1);
    } else {
        db = e4j_get_r(c, pb, &r);
        if (!db)
            goto fail;
    }
    e4_dir_put(db, (uint32_t)off, ino, name, nl);
    e4_dir_csum(c, dino, pin, db);                 /* W26: drop this */
    e4_dir_touch(c, dino, pin);
    r = e4j_commit(c);
    if (r == 0) {
        out->size = 0;
        out->cookie = ino;
        out->dirent_clus = 0;
        out->dirent_off = 0;
    }
    goto out;
fail:
    e4j_drop(c);
out:
    if (dp) pmm_free_page(dp);
    if (sp) pmm_free_page(sp);
    return r;
}

/* ---- DDR-1218 A10 (P3b): directories, §17 --------------------------------- */

/* §17.2: bg_used_dirs_count of inode ino's group moves by delta. */
static int e4_dirs_add(struct ext4_ctx *c, uint32_t ino, int delta) {
    uint32_t g = (ino - 1) / c->inodes_per_group;
    int r = 0;
    uint8_t *d = e4_gd(c, g, &r);
    if (!d)
        return r;
    uint32_t v = rd16(d, 0x10) | (c->desc_size >= 64 ? (uint32_t)rd16(d, 0x30) << 16 : 0);
    v = (uint32_t)((int64_t)v + delta);
    wr16(d, 0x10, (uint16_t)v);
    if (c->desc_size >= 64)
        wr16(d, 0x30, (uint16_t)(v >> 16));
    e4_gd_csum(c, g, d);
    return 0;
}

/* §17.2: 1 if directory inode `in` (a copy) holds only ".", ".." and empty
 * entries; 0 if not; negative on a hole, a malformed block or a read error.
 * s is scratch. */
static int e4_dir_empty(struct ext4_ctx *c, uint32_t dino, const uint8_t *in, uint8_t *s) {
    uint32_t bs = c->block_size;
    uint64_t nb;
    if (e4_dir_nblocks(c, in, &nb) != 0)
        return -EIO;
    for (uint64_t lb = 0; lb < nb; lb++) {
        int un = 0;
        uint64_t p = e4_bmap_x(c, dino, in, (uint32_t)lb, &un);
        if (!p || un)
            return -EIO;
        if (e4_read_block(c, p, s) != 0)
            return -EIO;
        if (!e4_dblk_ok(c, dino, in, s))           /* A12 §19.1 */
            return e4_vbad(c, "dir", p);
        uint32_t off = 0, end = e4_dtail_ok(s, bs) ? bs - 12 : bs;
        while (off < end) {
            if (end - off < 12)                    /* §17.8 item 1 */
                return -EIO;
            uint32_t ino = rd32(s, (int)off);
            uint16_t rec = rd16(s, (int)off + 4);
            uint8_t nl = s[off + 6];
            if (rec < 12 || (rec & 3) || off + rec > end)
                return -EIO;
            if (ino && !(nl == 1 && s[off + 8] == '.') &&
                !(nl == 2 && s[off + 8] == '.' && s[off + 9] == '.'))
                return 0;
            off += rec;
        }
    }
    return 1;
}

/* §17.2: the empty directory ino (fin, its transaction copy) is freed: its
 * blocks, its inode, bg_used_dirs_count, and the parent's link. */
static int e4_rmdir_free(struct ext4_ctx *c, uint32_t dino, uint8_t *pin, uint32_t ino,
                         uint8_t *fin) {
    uint8_t *eh = e4_eh_ok(fin);
    if (!eh)
        return -EIO;
    int64_t freed = 0;
    int r = e4_trim(c, eh, 0, &freed);             /* W43: skip this */
    if (r == 0)
        r = e4_sb_account(c, -freed);
    if (r == 0)
        r = e4_ifree(c, ino);
    if (r == 0)
        r = e4_dirs_add(c, ino, -1);
    if (r != 0)
        return r;
    wr16(fin, 0x1A, 0);
    e4_set_isize(fin, 0);
    e4_iblocks_add(c, fin, -freed);
    wr32(fin, 0x14, e4_now());                     /* i_dtime */
    e4_inode_csum(c, ino, fin);
    uint16_t pl = rd16(pin, 0x1A);
    if (pl > 2)
        wr16(pin, 0x1A, (uint16_t)(pl - 1));       /* 1 stays 1 (dir_nlink) */
    e4_inode_csum(c, dino, pin);
    return 0;
}

/* §15.1: .unlink. 1 when a name remains (links above 0); with name_only the
 * inode goes on the orphan list (§15.3) instead of being freed. */
static int ext4_unlink(void *ctx, const char *path, int name_only) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)
        return -EROFS;
    uint64_t dp = pmm_alloc_page(), sp = pmm_alloc_page();
    int r = -ENOMEM;
    if (!dp || !sp)
        goto out;
    uint8_t *din = (uint8_t *)(uintptr_t)dp, *s = (uint8_t *)(uintptr_t)sp;
    uint32_t dino = 0, nl = 0;
    const char *name = 0;
    char np[VFS_PATH_MAX];                         /* §18.10 item 2 */
    uint32_t pl0 = 0;
    while (path[pl0] && pl0 < VFS_PATH_MAX - 1) {
        np[pl0] = path[pl0];
        pl0++;
    }
    r = -ENAMETOOLONG;
    if (path[pl0])
        goto out;
    int slash = 0;
    while (pl0 > 1 && np[pl0 - 1] == '/') {        /* W59: drop this loop */
        pl0--;
        slash = 1;
    }
    np[pl0] = 0;
    r = e4_parent(c, np, din, &dino, &name, &nl);
    if (r != 0)
        goto out;
    r = -EINVAL;                                   /* §17.7 item 1: "." */
    if (nl == 1 && name[0] == '.')
        goto out;
    r = -ENOTEMPTY;                                /* ".." */
    if (nl == 2 && name[0] == '.' && name[1] == '.')
        goto out;
    uint64_t pb = 0;
    int off = 0, prev = -1;
    r = e4_dir_scan(c, dino, din, s, 0, name, nl, &pb, &off, &prev);
    if (r != 0)
        goto out;
    uint32_t ino = rd32(s, off);
    uint8_t *fin = e4_itxn(c, ino, &r);
    if (!fin)
        goto fail;
    int isdir = (rd16(fin, 0) & 0xF000) == EXT4_S_IFDIR;
    r = -EISDIR;
    if (!isdir && (rd16(fin, 0) & 0xF000) != EXT4_S_IFREG)
        goto fail;
    r = -ENOTDIR;                                  /* §18.10 item 2 (W60: drop) */
    if (slash && !isdir)
        goto fail;
    if (isdir) {                                   /* A10 §17.1 */
        r = -EFBIG;                                /* §17.7 item 3 */
        if (rd32(fin, 0x68) != 0 || rd16(fin, 0x76) != 0)
            goto fail;
        r = e4_dir_empty(c, ino, fin, s);          /* W42: r = 1 */
        if (r == 0)
            r = -ENOTEMPTY;
        if (r < 0)
            goto fail;
    } else if (rd16(fin, 0x1A) <= 1) {         /* §15.9 item 1: the last link */
        r = e4_reclaim_ok(c, ino, fin);
        if (r != 0)
            goto fail;
    }
    uint8_t *db = e4j_get_r(c, pb, &r);
    if (!db)
        goto fail;
    if (prev >= 0)
        wr16(db, prev + 4, (uint16_t)(rd16(db, prev + 4) + rd16(db, off + 4)));
    else
        wr32(db, off, 0);
    uint8_t *pin = e4_itxn(c, dino, &r);
    if (!pin)
        goto fail;
    e4_dir_csum(c, dino, pin, db);
    e4_dir_touch(c, dino, pin);
    if (isdir) {                                   /* A10 §17.2 */
        r = e4_rmdir_free(c, dino, pin, ino, fin);
        if (r != 0)
            goto fail;
        r = e4j_commit(c);
        goto out;
    }
    uint16_t links = rd16(fin, 0x1A);
    int more = links > 1;
    wr16(fin, 0x1A, (uint16_t)(links ? links - 1 : 0));    /* W27: keep links */
    if (more || name_only) {
        if (!more) {                               /* §15.3: onto the orphan list */
            uint8_t *sb = e4_sb_txn(c, &r);
            if (!sb)
                goto fail;
            wr32(fin, 0x14, rd32(sb, 0xE8));       /* W31: drop these two */
            wr32(sb, 0xE8, ino);
            e4_sb_csum_at(sb);
        }
        e4_set_time(fin, 0x0C, 0x84, e4_now());
        e4_inode_csum(c, ino, fin);
    } else {
        r = e4_inode_free(c, ino, fin);
        if (r != 0)
            goto fail;
    }
    r = e4j_commit(c);
    if (r == 0 && more)
        r = 1;
    goto out;
fail:
    e4j_drop(c);
out:
    if (dp) pmm_free_page(dp);
    if (sp) pmm_free_page(sp);
    return r;
}

/* §15.3: inode ino leaves the orphan list and is freed. One transaction. */
static int e4_orphan_free(struct ext4_ctx *c, uint32_t ino) {
    int r = 0;
    uint8_t *in = e4_itxn(c, ino, &r);
    if (!in)
        goto fail;                                 /* §19.9 item 1 */
    uint32_t next = rd32(in, 0x14);
    uint8_t *sb = e4_sb_txn(c, &r);
    if (!sb)
        goto fail;
    uint32_t head = rd32(sb, 0xE8), icount = rd32(sb, 0x00);
    if (head == ino) {
        wr32(sb, 0xE8, next);                      /* W29: drop these two */
        e4_sb_csum_at(sb);
    } else {
        uint32_t pred = 0, cur = head;
        uint64_t tp = pmm_alloc_page();
        r = -ENOMEM;
        if (!tp)
            goto fail;
        r = 0;
        for (uint32_t k = 0; cur && k < icount; k++) {
            if (e4_read_inode(c, cur, (uint8_t *)(uintptr_t)tp) != 0) {
                r = -EIO;                          /* §15.9 item 4 */
                break;
            }
            uint32_t nx = rd32((const uint8_t *)(uintptr_t)tp, 0x14);
            if (nx == ino) {
                pred = cur;
                break;
            }
            cur = nx;
        }
        pmm_free_page(tp);
        if (r == 0 && !pred && cur)
            r = -EIO;                              /* §15.9 item 4: bound hit */
        if (r != 0)
            goto fail;
        if (pred) {
            uint8_t *pi = e4_itxn(c, pred, &r);
            if (!pi)
                goto fail;
            wr32(pi, 0x14, next);
            e4_inode_csum(c, pred, pi);
        } else {
            kline k; kline_init(&k);
            kline_s(&k, "[ext4] orphan not listed ino="); kline_d(&k, ino);
            kline_s(&k, "\r\n"); kline_emit(&k);
        }
    }
    r = e4_inode_free(c, ino, in);
    if (r != 0)
        goto fail;
    return e4j_commit(c);
fail:
    e4j_drop(c);
    return r;
}

/* §15.1: .release, at the last close of an orphan. */
static void ext4_release(void *ctx, struct vfs_file *f) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)
        return;
    int r = e4_orphan_free(c, (uint32_t)f->cookie);
    if (r != 0) {
        kline k; kline_init(&k);
        kline_s(&k, "[ext4] release failed ino="); kline_d(&k, (uint32_t)f->cookie);
        kline_s(&k, " r=-"); kline_d(&k, (uint64_t)-r);
        kline_s(&k, "\r\n"); kline_emit(&k);
    }
}

/* §15.1: .links, i_links_count. */
static int ext4_links(void *ctx, const struct vfs_file *f) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    uint64_t inp = pmm_alloc_page();
    if (!inp)
        return -ENOMEM;
    int n = -EIO;
    if (e4_read_inode(c, (uint32_t)f->cookie, (uint8_t *)(uintptr_t)inp) == 0)
        n = rd16((const uint8_t *)(uintptr_t)inp, 0x1A);
    pmm_free_page(inp);
    return n;
}

/* §16.1: a name for inode ino in directory dino (pin: its transaction copy;
 * din: a copy read before the transaction, for the scan; s: scratch). The
 * first block with room, or one more block, as create does (§15.1). The
 * offset is found again in the transaction's copy, which earlier steps of
 * this transaction may have changed. Then the tail checksum and the
 * parent's times. */
static int e4_dir_add_t(struct ext4_ctx *c, uint32_t dino, const uint8_t *din, uint8_t *pin,
                        uint8_t *s, const char *name, uint32_t nl, uint32_t ino, uint8_t ft) {
    uint32_t bs = c->block_size;
    uint64_t pb = 0;
    int off = 0, prev = 0, r;
    r = e4_dir_scan(c, dino, din, s, 1, 0, e4_rec(nl), &pb, &off, &prev);
    if (r != 0 && r != -ENOENT)
        return r;
    uint8_t *db;
    if (r == -ENOENT) {
        uint8_t *eh = e4_eh_ok(pin);
        uint64_t lb = (e4_isize(pin) + bs - 1) / bs;
        if (!eh)
            return -ENOSPC;
        r = e4_alloc(c, e4_goal(c, dino, eh), &pb);
        if (r == 0)
            r = e4_ext_add(eh, (uint32_t)lb, pb, 4);
        if (r == -EFBIG)
            r = -ENOSPC;
        if (r == 0)
            r = e4_sb_account(c, 1);
        if (r != 0)
            return r;
        db = e4j_get_r(c, pb, &r);
        if (!db)
            return r;
        memset(db, 0, bs);
        wr16(db, 4, (uint16_t)(bs - 12));
        wr16(db, (int)bs - 8, 12);
        db[bs - 5] = 0xDE;
        off = 0;
        e4_set_isize(pin, (lb + 1) * bs);
        e4_iblocks_add(c, pin, 1);
    } else {
        db = e4j_get_r(c, pb, &r);
        if (!db)
            return r;
        off = e4_dir_at(db, bs, 1, 0, e4_rec(nl), &prev);
        if (off < 0)
            return -EIO;
    }
    db[e4_dir_put(db, (uint32_t)off, ino, name, nl) + 7] = ft;   /* A10: 1 or 2 */
    e4_dir_csum(c, dino, pin, db);
    e4_dir_touch(c, dino, pin);
    return 0;
}

static int e4_dir_add(struct ext4_ctx *c, uint32_t dino, const uint8_t *din, uint8_t *pin,
                      uint8_t *s, const char *name, uint32_t nl, uint32_t ino) {
    return e4_dir_add_t(c, dino, din, pin, s, name, nl, ino, 1);
}

/* §16.1: remove `name` from directory block pb, found again in the
 * transaction's copy. The inode number it held in *ino. */
static int e4_dir_del(struct ext4_ctx *c, uint32_t dino, uint8_t *pin, uint64_t pb,
                      const char *name, uint32_t nl, uint32_t *ino) {
    int r = 0, prev = -1;
    uint8_t *db = e4j_get_r(c, pb, &r);
    if (!db)
        return r;
    int off = e4_dir_at(db, c->block_size, 0, name, nl, &prev);
    if (off < 0)
        return -EIO;
    *ino = rd32(db, off);
    if (prev >= 0)                                 /* W35: skip the removal */
        wr16(db, prev + 4, (uint16_t)(rd16(db, prev + 4) + rd16(db, off + 4)));
    else
        wr32(db, off, 0);
    e4_dir_csum(c, dino, pin, db);
    e4_dir_touch(c, dino, pin);
    return 0;
}

/* §16.1: .link, a second name for a regular file. One transaction. */
static int ext4_link(void *ctx, const char *old_path, const char *new_path) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)
        return -EROFS;
    uint64_t dp = pmm_alloc_page(), sp = pmm_alloc_page(), ip = pmm_alloc_page();
    int r = -ENOMEM;
    if (!dp || !sp || !ip)
        goto out;
    uint8_t *din = (uint8_t *)(uintptr_t)dp, *s = (uint8_t *)(uintptr_t)sp;
    int isd = 0;
    uint32_t ino = e4_resolve(c, old_path, (uint8_t *)(uintptr_t)ip, &isd);
    r = (c->lkerr || c->vbad) ? -EIO : -ENOENT;   /* §16.7 item 1; §19.8 item 3 */
    if (!ino)
        goto out;
    r = -EPERM;
    if (isd || (rd16((const uint8_t *)(uintptr_t)ip, 0) & 0xF000) != EXT4_S_IFREG)
        goto out;
    uint32_t dino = 0, nl = 0;
    const char *name = 0;
    r = e4_parent(c, new_path, din, &dino, &name, &nl);
    if (r != 0)
        goto out;
    r = -EROFS;
    if ((rd32(din, 0x20) & E4_INDEX_FL) || !e4_eh_ok(din))
        goto out;
    uint64_t pb = 0;
    int off = 0, prev = 0;
    r = e4_dir_scan(c, dino, din, s, 0, name, nl, &pb, &off, &prev);
    if (r == 0)
        r = -EEXIST;                               /* W34: drop this check */
    if (r != -ENOENT)
        goto out;
    uint8_t *fin = e4_itxn(c, ino, &r);
    if (!fin)
        goto fail;
    uint16_t links = rd16(fin, 0x1A);
    r = -EMLINK;
    if (links >= 65000)
        goto fail;
    wr16(fin, 0x1A, (uint16_t)(links + 1));        /* W33: drop this */
    e4_set_time(fin, 0x0C, 0x84, e4_now());
    e4_inode_csum(c, ino, fin);
    uint8_t *pin = e4_itxn(c, dino, &r);
    if (!pin)
        goto fail;
    r = e4_dir_add(c, dino, din, pin, s, name, nl, ino);
    if (r != 0)
        goto fail;
    r = e4j_commit(c);
    goto out;
fail:
    e4j_drop(c);
out:
    if (dp) pmm_free_page(dp);
    if (sp) pmm_free_page(sp);
    if (ip) pmm_free_page(ip);
    return r;
}

/* §16.1: .rename of a regular file within the mount. A replaced file keeps
 * its entry's place and takes the source's inode; it loses a link and is
 * freed, or put on the orphan list when dst_held. 1 when it keeps another
 * name. One transaction. */
static int ext4_rename(void *ctx, const char *old_path, const char *new_path, int dst_held) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)
        return -EROFS;
    uint64_t op = pmm_alloc_page(), np = pmm_alloc_page(), sp = pmm_alloc_page();
    int r = -ENOMEM;
    if (!op || !np || !sp)
        goto out;
    uint8_t *odin = (uint8_t *)(uintptr_t)op, *ndin = (uint8_t *)(uintptr_t)np;
    uint8_t *s = (uint8_t *)(uintptr_t)sp;
    uint32_t odino = 0, onl = 0, ndino = 0, nnl = 0;
    const char *oname = 0, *nname = 0;
    r = e4_parent(c, old_path, odin, &odino, &oname, &onl);
    if (r == 0)
        r = e4_parent(c, new_path, ndin, &ndino, &nname, &nnl);
    if (r != 0)
        goto out;
    r = -EROFS;
    if ((rd32(odin, 0x20) & E4_INDEX_FL) || !e4_eh_ok(odin) ||
        (rd32(ndin, 0x20) & E4_INDEX_FL) || !e4_eh_ok(ndin))
        goto out;
    uint64_t opb = 0, npb = 0;
    int ooff = 0, noff = 0, prev = 0;
    r = e4_dir_scan(c, odino, odin, s, 0, oname, onl, &opb, &ooff, &prev);
    if (r != 0)
        goto out;
    uint32_t ino = rd32(s, ooff);
    r = e4_dir_scan(c, ndino, ndin, s, 0, nname, nnl, &npb, &noff, &prev);
    if (r != 0 && r != -ENOENT)
        goto out;
    uint32_t dst = r == 0 ? rd32(s, noff) : 0;
    if (dst == ino) {                              /* same file: nothing (POSIX) */
        r = 0;
        goto out;
    }
    uint8_t *fin = e4_itxn(c, ino, &r);
    if (!fin)
        goto fail;
    r = -EISDIR;
    if ((rd16(fin, 0) & 0xF000) != EXT4_S_IFREG)
        goto fail;
    uint8_t *din = 0;
    if (dst) {
        din = e4_itxn(c, dst, &r);
        if (!din)
            goto fail;
        r = -EISDIR;
        if ((rd16(din, 0) & 0xF000) != EXT4_S_IFREG)
            goto fail;
        if (rd16(din, 0x1A) <= 1) {                /* §16.6 item 1 */
            r = e4_reclaim_ok(c, dst, din);
            if (r != 0)
                goto fail;
        }
    }
    uint8_t *npin = e4_itxn(c, ndino, &r);
    if (!npin)
        goto fail;
    if (dst) {                                     /* ext4_setent: same place */
        uint8_t *db = e4j_get_r(c, npb, &r);
        if (!db)
            goto fail;
        int pv = -1;
        int o = e4_dir_at(db, c->block_size, 0, nname, nnl, &pv);
        r = -EIO;
        if (o < 0)
            goto fail;
        wr32(db, o, ino);
        e4_dir_csum(c, ndino, npin, db);
        e4_dir_touch(c, ndino, npin);
    } else {
        /* W37: odino, odin and its copy instead of the new parent's */
        r = e4_dir_add(c, ndino, ndin, npin, s, nname, nnl, ino);
        if (r != 0)
            goto fail;
    }
    uint8_t *opin = e4_itxn(c, odino, &r);
    if (!opin)
        goto fail;
    uint32_t was = 0;
    r = e4_dir_del(c, odino, opin, opb, oname, onl, &was);
    if (r == 0 && was != ino)
        r = -EIO;
    if (r != 0)
        goto fail;
    e4_set_time(fin, 0x0C, 0x84, e4_now());
    e4_inode_csum(c, ino, fin);
    int more = 0;
    if (dst) {
        uint16_t links = rd16(din, 0x1A);
        more = links > 1;
        wr16(din, 0x1A, (uint16_t)(links ? links - 1 : 0));
        if (more || dst_held) {                    /* W38: "more || 0" */
            if (!more) {                           /* §15.3: onto the orphan list */
                uint8_t *sb = e4_sb_txn(c, &r);
                if (!sb)
                    goto fail;
                wr32(din, 0x14, rd32(sb, 0xE8));
                wr32(sb, 0xE8, dst);
                e4_sb_csum_at(sb);
            }
            e4_set_time(din, 0x0C, 0x84, e4_now());
            e4_inode_csum(c, dst, din);
        } else {
            r = e4_inode_free(c, dst, din);        /* W36: skip this */
            if (r != 0)
                goto fail;
        }
    }
    r = e4j_commit(c);
    if (r == 0 && more)
        r = 1;
    goto out;
fail:
    e4j_drop(c);
out:
    if (op) pmm_free_page(op);
    if (np) pmm_free_page(np);
    if (sp) pmm_free_page(sp);
    return r;
}

/* ---- DDR-1218 A10 (P3b): mkdir ---- */

/* §17.2: .mkdir. One transaction. */
static int ext4_mkdir(void *ctx, const char *path, uint32_t mode, uint32_t uid, uint32_t gid) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    (void)uid; (void)gid;                /* DDR-1222 A1 item 11: 0:0 in P1 */
    if (!c->j.on || c->j.abort)
        return -EROFS;
    uint32_t bs = c->block_size;
    uint64_t dp = pmm_alloc_page(), sp = pmm_alloc_page();
    int r = -ENOMEM;
    if (!dp || !sp)
        goto out;
    uint8_t *din = (uint8_t *)(uintptr_t)dp, *s = (uint8_t *)(uintptr_t)sp;
    uint32_t dino = 0, nl = 0;
    const char *name = 0;
    char np[VFS_PATH_MAX];                         /* §17.7 item 6 */
    uint32_t pl0 = 0;
    while (path[pl0] && pl0 < VFS_PATH_MAX - 1) {
        np[pl0] = path[pl0];
        pl0++;
    }
    r = -ENAMETOOLONG;
    if (path[pl0])
        goto out;
    while (pl0 > 1 && np[pl0 - 1] == '/')
        pl0--;
    np[pl0] = 0;
    r = -EEXIST;                                   /* §18.10 item 1: the mount root (W58: drop) */
    if (pl0 == 1 && np[0] == '/')
        goto out;
    r = e4_parent(c, np, din, &dino, &name, &nl);
    if (r != 0)
        goto out;
    r = -EROFS;
    if ((rd32(din, 0x20) & E4_INDEX_FL) || !e4_eh_ok(din))
        goto out;
    uint64_t pb = 0;
    int off = 0, prev = 0;
    r = e4_dir_scan(c, dino, din, s, 0, name, nl, &pb, &off, &prev);
    if (r == 0)
        r = -EEXIST;                               /* W44: drop this check */
    if (r != -ENOENT)
        goto out;
    r = -EMLINK;                       /* §17.7 items 4, 5; after EEXIST, §17.9 item 2 */
    if (rd16(din, 0x1A) >= 65000)
        goto out;
    uint32_t ino = 0;
    r = e4_ialloc(c, (dino - 1) / c->inodes_per_group, &ino);
    if (r != 0)
        goto fail;
    uint8_t *pin = e4_itxn(c, dino, &r);
    if (!pin)
        goto fail;
    uint8_t *peh = e4_eh_ok(pin);
    uint64_t nb = 0;
    r = -EIO;
    if (!peh)
        goto fail;
    r = e4_alloc(c, e4_goal(c, dino, peh), &nb);
    if (r == 0)
        r = e4_sb_account(c, 1);
    if (r != 0)
        goto fail;
    uint8_t *in = e4_itxn(c, ino, &r);
    if (!in)
        goto fail;
    uint32_t gen = rd32(in, 0x64) + 1;
    uint32_t xi = rd16(e4_sb(c), 0x15E);           /* s_want_extra_isize */
    if (xi < 4 || xi > c->inode_size - 128)
        xi = c->inode_size - 128 < 32 ? c->inode_size - 128 : 32;
    memset(in, 0, c->inode_size);
    wr16(in, 0x00, (uint16_t)(EXT4_S_IFDIR | (mode & 07777u)));
    wr16(in, 0x1A, 2);                             /* "." and the parent's entry */
    wr32(in, 0x20, EXT4_EXTENTS_FL);
    wr16(in, 0x28, EXT4_EXTENT_MAGIC);
    wr16(in, 0x28 + 4, 4);                         /* eh_max */
    wr32(in, 0x64, gen);
    wr16(in, 0x80, (uint16_t)xi);
    uint32_t now = e4_now();
    e4_set_time(in, 0x08, 0x8C, now);
    e4_set_time(in, 0x0C, 0x84, now);
    e4_set_time(in, 0x10, 0x88, now);
    if (128u + xi >= 0x98)
        e4_set_time(in, 0x90, 0x94, now);
    r = e4_ext_add(e4_eh_ok(in), 0, nb, 4);
    if (r != 0)
        goto fail;
    e4_set_isize(in, bs);
    e4_iblocks_add(c, in, 1);
    uint8_t *db = e4j_get_r(c, nb, &r);
    if (!db)
        goto fail;
    memset(db, 0, bs);
    wr32(db, 0, ino);                              /* "." */
    wr16(db, 4, 12);
    db[6] = 1;
    db[7] = 2;                                     /* EXT4_FT_DIR */
    db[8] = '.';
    wr32(db, 12, dino);                            /* ".." (W41: inode 0) */
    wr16(db, 16, (uint16_t)(bs - 24));
    db[18] = 2;
    db[19] = 2;
    db[20] = '.';
    db[21] = '.';
    wr16(db, (int)bs - 8, 12);                     /* the tail */
    db[bs - 5] = 0xDE;
    e4_dir_csum(c, ino, in, db);
    e4_inode_csum(c, ino, in);
    r = e4_dirs_add(c, ino, 1);                    /* W40: skip this */
    if (r != 0)
        goto fail;
    uint16_t pl = rd16(pin, 0x1A);
    if (pl != 1)                                   /* 1 stays 1 (§17.7) */
        wr16(pin, 0x1A, (uint16_t)(pl + 1));       /* W39: drop this */
    r = e4_dir_add_t(c, dino, din, pin, s, name, nl, ino, 2);
    if (r != 0)
        goto fail;
    r = e4j_commit(c);
    goto out;
fail:
    e4j_drop(c);
out:
    if (dp) pmm_free_page(dp);
    if (sp) pmm_free_page(sp);
    return r;
}

/* §15.8: the orphan list's next link after ino, read into t; -EIO when ino
 * is out of range or unreadable. */
static int e4_orphan_next(struct ext4_ctx *c, uint32_t ino, uint8_t *t, uint32_t *next) {
    uint32_t icount = rd32(e4_sb(c), 0x00), first = rd32(e4_sb(c), 0x54);
    if (ino < first || ino > icount || e4_read_inode(c, ino, t) != 0)
        return -EIO;
    *next = rd32(t, 0x14);
    return 0;
}

/* §15.8: walk the whole list once before freeing anything. Two cursors
 * (Floyd): if they meet, the list is a cycle and nothing is freed. */
static int e4_orphan_walk(struct ext4_ctx *c, uint8_t *t) {
    uint32_t slow = rd32(e4_sb(c), 0xE8), fast = slow;
    while (fast) {
        if (e4_orphan_next(c, fast, t, &fast) != 0)
            return -EIO;
        if (!fast)
            break;
        if (e4_orphan_next(c, fast, t, &fast) != 0 ||
            e4_orphan_next(c, slow, t, &slow) != 0)
            return -EIO;
        if (fast && fast == slow) {
            kline k; kline_init(&k);
            kline_s(&k, "[ext4] orphan list cycle ino="); kline_d(&k, slow);
            kline_s(&k, "\r\n"); kline_emit(&k);
            return -EIO;
        }
    }
    return 0;
}

/* §15.3: at mount, after replay, every inode on the orphan list is freed,
 * one transaction each. Any inode the list cannot name safely stops it. */
static int e4_orphans(struct ext4_ctx *c) {
    uint32_t icount = rd32(e4_sb(c), 0x00), first = rd32(e4_sb(c), 0x54), n = 0, ino;
    uint64_t tp = pmm_alloc_page();
    if (!tp)
        return -ENOMEM;
    uint8_t *t = (uint8_t *)(uintptr_t)tp;
    int r = e4_orphan_walk(c, t);                  /* W32b: skip this */
    if (r != 0) {
        pmm_free_page(tp);
        return r;
    }
    while ((ino = rd32(e4_sb(c), 0xE8)) != 0) {
        r = -EIO;
        if (n >= icount || ino < first || ino > icount)
            break;
        if (e4_read_inode(c, ino, t) != 0 || rd16(t, 0x1A) != 0)
            break;                                 /* a linked orphan: no guess */
        r = e4_orphan_free(c, ino);                /* a clear bit: -EIO */
        if (r != 0)
            break;
        n++;
    }
    pmm_free_page(tp);
    if (n) {
        kline k; kline_init(&k);
        kline_s(&k, "[ext4] orphans freed="); kline_d(&k, n);
        kline_s(&k, "\r\n"); kline_emit(&k);
    }
    return r;
}

/* §14.1: .truncate. 0 or -errno. */
static int ext4_truncate(void *ctx, struct vfs_file *f, uint64_t len) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)
        return -EROFS;
    uint64_t inp = pmm_alloc_page();
    if (!inp)
        return -ENOMEM;
    int r = -EIO;
    if (e4_read_inode(c, (uint32_t)f->cookie, (uint8_t *)(uintptr_t)inp) == 0) {
        uint64_t osize = e4_isize((const uint8_t *)(uintptr_t)inp);
        if (len == osize)
            r = 0;
        else if (len < osize)
            r = e4_shrink(c, f, len);
        else {
            r = e4_grow_write(c, f, len, 0, 0, len);
            if (r > 0)
                r = 0;
        }
    }
    pmm_free_page(inp);
    return r;
}

/* §14.1: .free_units, the in-memory superblock's free block count. */
static long ext4_free_units(void *ctx) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on)
        return -ENOSYS;
    return (long)e4_sb_free(c);
}

/* A7 §14.3: VFS_PC_E4EXT. A11 §18.1: (depth << 16) | the leaf-level extent
 * count of f's inode (in-line at depth 0, in the leaves at depth 1). */
long ext4_probe_extents(void *ctx, const struct vfs_file *f) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    uint64_t inp = pmm_alloc_page();
    if (!inp)
        return -ENOMEM;
    const uint8_t *in = (const uint8_t *)(uintptr_t)inp;
    long n = -EIO;
    if (e4_read_inode(c, (uint32_t)f->cookie, (uint8_t *)(uintptr_t)inp) == 0 &&
        rd16(in, 0x28) == EXT4_EXTENT_MAGIC) {
        const uint8_t *eh = in + 0x28;
        if (rd16(eh, 6) == 0)
            n = rd16(eh, 2);
        else if (rd16(eh, 6) == 1) {
            long t = 0;
            for (uint16_t i = 0; i < rd16(eh, 2) && i < 4 && t >= 0; i++) {
                const uint8_t *lf = e4_leaf_get(c, (uint32_t)f->cookie, in,
                                                rd32(eh, 16 + 12 * i) |
                                                ((uint64_t)rd16(eh, 20 + 12 * i) << 32));
                t = lf ? t + rd16(lf, 2) : -EIO;
            }
            n = t < 0 ? t : (1L << 16) | t;
        }
    }
    pmm_free_page(inp);
    return n;
}

/* ---- VFS operations ------------------------------------------------------- */

static int ext4_open(void *ctx, const char *path, struct vfs_file *out) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    uint64_t inp = pmm_alloc_page();
    if (!inp) return -ENOMEM;                  /* §15.9 item 2 */
    uint8_t *inode = (uint8_t *)(uintptr_t)inp;
    int is_dir = 0;
    uint32_t ino = e4_resolve(c, path, inode, &is_dir);
    int rc = (!ino && c->lkerr) ? -EIO : -1;   /* §15.9 item 2 */
    if (ino && !is_dir) {
        out->size = rd32(inode, 4) | ((uint64_t)rd32(inode, 108) << 32);
        out->cookie = ino;
        out->dirent_clus = 0;
        out->dirent_off = 0;
        rc = 0;
    } else if (!ino && c->vbad) {
        rc = -EIO;                                /* A12 §19.1 */
    }
    pmm_free_page(inp);
    return rc;
}

static int ext4_read(void *ctx, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    uint64_t inp = pmm_alloc_page();
    if (!inp) return -1;
    uint8_t *inode = (uint8_t *)(uintptr_t)inp;
    c->vbad = 0;
    if (e4_read_inode(c, (uint32_t)f->cookie, inode) != 0) {
        pmm_free_page(inp);
        return c->vbad ? -EIO : -1;              /* A12 §19.1 */
    }
    uint64_t fsize = rd32(inode, 4) | ((uint64_t)rd32(inode, 108) << 32);

    uint64_t bbp = pmm_alloc_page();
    if (!bbp) { pmm_free_page(inp); return -1; }
    uint8_t *bb = (uint8_t *)(uintptr_t)bbp;
    uint8_t *outb = (uint8_t *)buf;
    uint32_t copied = 0;
    int rc = 0;
    c->lkerr = 0;
    while (copied < len && off + copied < fsize) {
        uint64_t fo = off + copied;
        uint32_t lblk = (uint32_t)(fo / c->block_size);
        uint32_t boff = (uint32_t)(fo % c->block_size);
        int un = 0;
        uint64_t pb = e4_bmap_x(c, (uint32_t)f->cookie, inode, lblk, &un);
        if (!pb) {
            if (c->lkerr)
                rc = -EIO;                         /* §18.13 fix 1: the leaf read failed */
            break;
        }
        if (un)                                    /* W61: §18.11 fix 3, unwritten reads as zeros */
            memset(bb, 0, c->block_size);
        else if (e4_read_block(c, pb, bb) != 0) {
            rc = -EIO;                             /* §18.13 fix 2 */
            break;
        }
        while (boff < c->block_size && copied < len && off + copied < fsize)
            outb[copied++] = bb[boff++];
    }
    pmm_free_page(bbp);
    pmm_free_page(inp);
    return rc ? rc : c->vbad ? -EIO : (int)copied;   /* §18.13; A12: a bad leaf */
}

static int ext4_readdir(void *ctx, const char *path, int index, char *name, uint32_t *size) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    uint64_t inp = pmm_alloc_page();
    if (!inp) return -1;
    uint8_t *inode = (uint8_t *)(uintptr_t)inp;
    int is_dir = 0;
    uint32_t ino = e4_resolve(c, path, inode, &is_dir);
    if (!ino || !is_dir) {
        pmm_free_page(inp);
        return (c->vbad || (!ino && c->lkerr)) ? -EIO : -1;   /* §19.9 item 2 */
    }

    uint64_t nblocks;
    if (e4_dir_nblocks(c, inode, &nblocks) != 0) {
        pmm_free_page(inp);
        return -EIO;
    }
    uint64_t bbp = pmm_alloc_page();
    if (!bbp) { pmm_free_page(inp); return -1; }
    uint8_t *bb = (uint8_t *)(uintptr_t)bbp;
    int count = 0, rc = -1;
    c->lkerr = 0;
    for (uint64_t lb = 0; lb < nblocks && rc != 0; lb++) {
        uint64_t pb = e4_bmap(c, ino, inode, (uint32_t)lb);
        if (!pb) { rc = -EIO; break; }             /* §19.6; DDR-1268: a hole is damage */
        if (e4_read_block(c, pb, bb) != 0) {
            rc = -EIO;                             /* §19.6: never list a stale block */
            break;
        }
        if (!e4_dblk_ok(c, ino, inode, bb)) {      /* A12 §19.1 */
            rc = e4_vbad(c, "dir", pb);
            break;
        }
        uint32_t off = 0;
        while (off + 8 <= c->block_size) {
            uint32_t dino = rd32(bb, off);
            uint16_t rec = rd16(bb, off + 4);
            uint8_t  nl  = bb[off + 6];
            if (!e4_rec_fits(off, rec, nl, c->block_size)) break;
            if (dino != 0 && nl > 0) {                 /* LN2: && nl <= 15 */
                if (count == index) {
                    for (int i = 0; i < nl; i++) name[i] = (char)bb[off + 8 + i];
                    name[nl] = 0;
                    if (size) *size = 0;
                    rc = 0;
                    break;
                }
                count++;
            }
            off += rec;
        }
    }
    pmm_free_page(bbp);
    pmm_free_page(inp);
    return rc;
}

/* ---- mount / register ---------------------------------------------------- */

static int ext4_mount(struct blk_device *bd, void **ctx) {
    if (!bd)
        return -1;
    uint64_t sp = pmm_alloc_page();
    if (!sp)
        return -1;
    uint8_t *blk0 = (uint8_t *)(uintptr_t)sp;
    /* DDR-1218: read the first 4 KiB (LBA 0..7); the superblock is the 1024
     * bytes at byte offset 1024. A writable mount keeps this page. */
    if (bd->read(bd, 0, blk0, 8) != 0) { pmm_free_page(sp); return -1; }
    uint8_t *sb = blk0 + 1024;
    if (rd16(sb, 0x38) != EXT4_MAGIC) { pmm_free_page(sp); return -1; }
    uint32_t log_bs = rd32(sb, 0x18), ds = rd16(sb, 0xFE);
    if (log_bs > 2) { pmm_free_page(sp); return -1; }   /* DDR-1268: before the shift */
    if ((rd32(sb, 0x60) & EXT4_INCOMPAT_64BIT) &&       /* DDR-1268: Linux' rule */
        (ds < 64 || ds > 1024 || (ds & (ds - 1)))) { pmm_free_page(sp); return -1; }

    struct ext4_ctx *c = (struct ext4_ctx *)kmalloc(sizeof(struct ext4_ctx));
    if (!c) { pmm_free_page(sp); return -1; }
    memset(c, 0, sizeof *c);           /* kmalloc does not zero (DDR-1218: c->j) */
    c->bd = bd;
    c->block_size = 1024u << log_bs;
    c->spb = c->block_size / 512u;
    c->inodes_per_group = rd32(sb, 0x28);
    c->inode_size = rd16(sb, 0x58);
    if (c->inode_size == 0) c->inode_size = 128;
    uint32_t feat_incompat = rd32(sb, 0x60);
    c->is64 = (feat_incompat & EXT4_INCOMPAT_64BIT) ? 1 : 0;
    c->desc_size = c->is64 ? ds : 32;
    c->gd_block = (c->block_size == 1024) ? 2 : 1;
    /* A12 §19.1: every metadata_csum volume with crc32c is verified on read,
     * read-only or writable; the seed is s_checksum_seed when the volume
     * records one, else crc32c(~0, s_uuid) (§2.2). */
    if ((rd32(sb, 0x64) & E4_RO_METADATA_CSUM) && sb[0x175] == 1) {
        c->vcs = 1;
        c->j.fsseed = (feat_incompat & E4_INCOMPAT_CSUM_SEED) ? rd32(sb, 0x270)
                                                            : crc32c(~0u, sb + 0x68, 16);
    }

    /* The scratch buffers are single 4 KiB pages, so only block sizes up to
     * 4096 (and a sane inode size) are supported. */
    uint32_t gmax = c->block_size * 8u;          /* §19.12 item 1: one bitmap block */
    if (c->block_size > 4096u || c->inode_size > c->block_size ||
        c->inode_size < 128 || (c->inode_size & (c->inode_size - 1)) ||   /* §19.10 item 1 */
        rd32(sb, 0x20) == 0 ||                           /* blocks per group */
        (!(rd32(sb, 0x64) & E4_RO_BIGALLOC) && rd32(sb, 0x20) > gmax) ||   /* §19.13 item 2 */
        rd32(sb, 0x24) == 0 || rd32(sb, 0x24) > gmax ||   /* clusters per group */
        c->inodes_per_group == 0 || c->inodes_per_group > gmax) {
        pmm_free_page(sp);
        kfree(c);
        return -1;
    }
    c->blkbuf = pmm_alloc_page();
    c->inobuf = pmm_alloc_page();
    c->leafbuf = pmm_alloc_page();                 /* A11 */
    c->leafpb = 0;
    if (!c->blkbuf || !c->inobuf || !c->leafbuf) {
        if (c->blkbuf) pmm_free_page(c->blkbuf);
        if (c->inobuf) pmm_free_page(c->inobuf);
        if (c->leafbuf) pmm_free_page(c->leafbuf);
        pmm_free_page(sp);
        kfree(c);
        return -1;
    }
    e4j_init(c, blk0, sp);             /* DDR-1218 §2.1: writable or not */
    if (!c->j.on)
        pmm_free_page(sp);
    *ctx = c;
    return 0;
}

static void ext4_umount(void *ctx) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (c->blkbuf) pmm_free_page(c->blkbuf);
    if (c->inobuf) pmm_free_page(c->inobuf);
    if (c->leafbuf) pmm_free_page(c->leafbuf);    /* A11 */
    if (c->j.on) {                     /* DDR-1218 */
        pmm_free_page(c->j.sbpg);
        pmm_free_page(c->j.jsbpg);
        e4_wr_release(c->bd);          /* A5 */
    }
    kfree(c);
}

/* DDR-1178 A4.2: the inode (cookie); dirent_clus is always 0 here. */
static uint64_t ext4_ident(void *ctx, const struct vfs_file *f) {
    (void)ctx;
    return (uint64_t)f->cookie | ((uint64_t)f->dirent_clus << 32);
}

/* DDR-1216 §3.2: ext4's own i_mode, i_uid and i_gid (low halves at 0, 2
 * and 24; high halves at 120 and 122). Read-only: setmode is -EROFS. */
static int ext4_getattr(void *ctx, const struct vfs_file *f, uint32_t *mode,
                        uint32_t *uid, uint32_t *gid) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    uint64_t inp = pmm_alloc_page();
    if (!inp)
        return -1;
    uint8_t *inode = (uint8_t *)(uintptr_t)inp;
    int r = -1;
    if (e4_read_inode(c, (uint32_t)f->cookie, inode) == 0) {
        *mode = rd16(inode, 0) & 07777;
        *uid = rd16(inode, 2) | ((uint32_t)rd16(inode, 120) << 16);
        *gid = rd16(inode, 24) | ((uint32_t)rd16(inode, 122) << 16);
        r = 0;
    }
    pmm_free_page(inp);
    return r;
}

/* DDR-1218 §2.5: one journaled inode-table block. -EROFS on a read-only
 * mount (DDR-1216 P2's answer, which smoke-vfs W5 still asserts). */
static int ext4_setmode(void *ctx, const struct vfs_file *f, uint32_t mode) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)                   /* DDR-1218 A3 */
        return -EROFS;
    uint32_t ino = (uint32_t)f->cookie;
    int r = -EIO;
    uint8_t *in = e4_itxn(c, ino, &r);            /* A12: first copy checked */
    if (!in) {
        e4j_drop(c);
        return r;
    }
    wr16(in, 0, (uint16_t)((rd16(in, 0) & ~07777u) | (mode & 07777u)));
    e4_set_time(in, 0x0C, 0x84, e4_now());        /* i_ctime, A5 */
    e4_inode_csum(c, ino, in);                    /* W1: drop this */
    return e4j_commit(c);
}

/* DDR-1218 §2.5, A7 §14.1: a write. Inside the size it overwrites in place
 * (P1); past it, it allocates and zero-fills (P2a). The data blocks are
 * written and flushed first (ordered data, step 2), then the inode (and any
 * bitmap, descriptor and block 0) commit as one transaction. A hole, an
 * uninitialised extent, or a fifth extent is -EFBIG. */
static int ext4_write(void *ctx, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len) {
    struct ext4_ctx *c = (struct ext4_ctx *)ctx;
    if (!c->j.on || c->j.abort)                   /* DDR-1218 A3 */
        return -EROFS;
    if (len == 0)
        return 0;
    if (off > ~0ull - len)
        return -EFBIG;
    return e4_grow_write(c, f, off, (const uint8_t *)buf, len, off + len);
}

/* ---- DDR-1268 self-test ---------------------------------------------------- */

/* A device over the real one that changes bytes on the way: the disk stays good. */
struct e4h {
    struct blk_device bd, *real;
    uint64_t at[2];
    uint32_t v[2], n[2], reads;
};
static int e4h_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t cnt) {
    struct e4h *h = (struct e4h *)bd->drv;
    int r = h->real->read(h->real, lba, buf, cnt);
    h->reads++;
    for (int k = 0; k < 2; k++)
        for (uint32_t i = 0; i < h->n[k]; i++) {
            uint64_t o = h->at[k] + i - lba * 512u;
            if (o < (uint64_t)cnt * 512u)
                ((uint8_t *)buf)[o] = (uint8_t)(h->v[k] >> (8 * i));
        }
    return r;
}
static void e4h_set(struct e4h *h, int k, uint64_t at, uint32_t v, uint32_t n) {
    h->at[k] = at; h->v[k] = v; h->n[k] = n;
}
static int e4h_mounts(struct e4h *h) {
    void *ctx;
    int r = ext4_mount(&h->bd, &ctx);
    if (r == 0)
        ext4_umount(ctx);
    return r;
}
static void e4h_d(kline *k, const char *s, int v) {
    kline_s(k, s);
    if (v < 0) { kline_c(k, '-'); v = -v; }
    kline_d(k, (uint64_t)v);
}

__attribute__((minsize)) void ext4_selftest_hostile(struct blk_device *bd) {
    static const uint16_t bad[4] = { 0, 32, 72, 2048 };
    struct e4h h;
    struct vfs_file f;
    void *ctx;
    char name[256];
    uint64_t blk;
    uint32_t off;
    memset(&h, 0, sizeof h);
    h.real = bd;
    h.bd.name = bd->name;
    h.bd.capacity_sectors = bd->capacity_sectors;
    h.bd.read = e4h_read;                          /* no write: always read-only */
    h.bd.drv = &h;
    if (ext4_mount(&h.bd, &ctx) != 0 ||
        e4_inode_loc((struct ext4_ctx *)ctx, EXT4_ROOT_INO, &blk, &off) != 0) {
        kputs("[ext4] hostile FAIL setup\r\n");
        return;
    }
    uint64_t root = blk * 4096u + off;             /* the gate's volume has 4 KiB blocks */
    kline k; kline_init(&k);
    e4h_d(&k, "[ext4] hostile X0 list=", ext4_readdir(ctx, "/", 9999, name, 0));
    e4h_d(&k, " open=", ext4_open(ctx, "/nothere", &f));
    e4h_set(&h, 0, 1024 + 0x18, 34, 4);
    e4h_d(&k, " .\r\n[ext4] hostile X1 r=", e4h_mounts(&h));
    kline_s(&k, " .\r\n[ext4] hostile X2 r=");
    for (int i = 0; i < 4; i++) {
        e4h_set(&h, 0, 1024 + 0xFE, bad[i], 2);
        e4h_d(&k, i ? "," : "", e4h_mounts(&h));
    }
    e4h_set(&h, 0, root + 4, 8 * 4096u, 4);        /* eight blocks, one of them there */
    e4h_d(&k, " .\r\n[ext4] hostile X3 list=", ext4_readdir(ctx, "/", 9999, name, 0));
    e4h_d(&k, " .\r\n[ext4] hostile X4 open=", ext4_open(ctx, "/nothere", &f));
    uint32_t twice = (uint32_t)(bd->capacity_sectors / 4);
    e4h_set(&h, 0, root + 4, twice * 4096u, 4);
    e4h_set(&h, 1, root + 0x28 + 12 + 4, twice, 2);     /* its extent maps them all */
    h.reads = 0;
    e4h_d(&k, " .\r\n[ext4] hostile X5 list=", ext4_readdir(ctx, "/", 9999, name, 0));
    e4h_d(&k, " few=", h.reads <= 4);
    e4h_d(&k, " . reads=", (int)h.reads);
    kline_s(&k, "\r\n");
    kline_emit(&k);
    ext4_umount(ctx);
}

static const struct vfs_fs_ops ext4_ops = {
    .name    = "ext4",
    .mount   = ext4_mount,
    .open    = ext4_open,
    .read    = ext4_read,
    .readdir = ext4_readdir,
    .umount  = ext4_umount,
    .write   = ext4_write,   /* DDR-1218 P1, A7: -EROFS when read-only */
    .truncate = ext4_truncate,     /* A7 §14.1 */
    .free_units = ext4_free_units, /* A7 §14.1 */
    .create = ext4_create,         /* A8 §15.1 */
    .unlink = ext4_unlink,         /* A8 §15.1 */
    .release = ext4_release,       /* A8 §15.1, §15.3 */
    .links = ext4_links,           /* A8 §15.1 */
    .link = ext4_link,             /* A9 §16.1 */
    .rename = ext4_rename,         /* A9 §16.1 */
    .rename_keeps_dst = 1,         /* A9 §16.1, DDR-1213 P2b.3 */
    .mkdir = ext4_mkdir,           /* A10 §17.2 */
    /* txn = NULL: every op is its own journal transaction */
    .ident = ext4_ident,     /* DDR-1178 A4.2 */
    .getattr = ext4_getattr, /* DDR-1216 P2 */
    .setmode = ext4_setmode,
};

void ext4_register(void) {
    vfs_register(&ext4_ops);
}
