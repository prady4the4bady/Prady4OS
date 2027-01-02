/* kernel/fs/sfs/sfs.h — SOVEREIGN Filesystem (SFS) on-disk format + API.
 *
 * Inode-based copy-on-write B+ tree store (ADR-018). 4 KiB blocks. The B+tree
 * is keyed by sorted uint64 with type flags in the high bits (DIR/INODE/EXTENT).
 * Inodes live in their own 4 KiB blocks (header + ~4 KiB metadata tag); the
 * INODE-keyed tree entry holds the inode block pointer so CoW can relocate it.
 * Slices: 4d format/mount; 4e B+tree create/lookup/open; 4f extents r/w;
 * 4g journal; 4h snapshots; 4i LZ4 + tags.
 */
#pragma once
#include <stdint.h>

struct blk_device;                     /* kernel/drivers/blk/blk.h */

#define SFS_MAGIC      0x53465331ull   /* "SFS1" little-endian                 */
#define SFS_VERSION    2u              /* v2: B+tree + inodes (slice 4e)        */
#define SFS_BLOCK_SIZE 4096u
#define SFS_SECTORS_PER_BLOCK (SFS_BLOCK_SIZE / 512u)   /* 8 sectors/block      */
#define SFS_FREELIST_MAGIC 0x4C465346u  /* 'SFFL': first word of a free-list block */

/* B+tree key-type flags (top bits of the uint64 key). */
#define SFS_KEY_TYPE_MASK 0xC000000000000000ull
#define SFS_KEY_DIR       0x0000000000000000ull   /* (parent_inode<<32)|hash32  */
#define SFS_KEY_INODE     0x8000000000000000ull   /* | inode_number             */
#define SFS_KEY_EXTENT    0x4000000000000000ull   /* | (inode<<20)|block_idx    */

/* Inode flags. */
#define SFS_I_DIR   (1u << 0)
#define SFS_I_LZ4   (1u << 1)          /* >=1 extent is LZ4-compressed (slice 4i) */

/* Per-extent flags. */
#define SFS_EXT_LZ4 (1u << 0)          /* this extent's blocks hold LZ4 data      */

/* Inode flags (sfs_inode.flags; distinct from the per-extent flags above and the
 * sfs_node type flags). DDR-738: mark a directory inode. */
#define SFS_INO_DIR (1u << 0)          /* inode is a directory (holds DIR entries) */
#define SFS_MODE_SET (1u << 15)        /* DDR-1216 §3.1: mode holds stored bits */

#define SFS_ROOT_INODE 1ull            /* inode number of the root directory     */
#define SFS_MAX_SNAPSHOTS 16u          /* retained snapshot roots in the superblock */

/* Feature bits negotiated at mount (none active yet). */
#define SFS_FEAT_VERSIONING (1u << 0)
#define SFS_FEAT_TXN_LOG    (1u << 1)
#define SFS_FEAT_LZ4        (1u << 2)
#define SFS_FEAT_XEXT       (1u << 3)   /* DDR-1217 P1: overflow extent records */

/* A retained snapshot: an immutable B+ tree root captured at a generation. */
struct sfs_snap {
    uint64_t id;                       /* snapshot id (the generation captured)  */
    uint64_t root;                     /* B+ tree root block for this version    */
};

/* Superblock (block 0), padded to a full 4 KiB block. */
#define SFS_MAX_ORPHANS 32u            /* DDR-1213 P2 amendment A */

struct sfs_superblock {
    uint64_t magic;
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t root_btree;               /* block # of the current B+ tree root   */
    uint64_t snapshot_root;            /* latest committed snapshot root (4h)    */
    uint64_t free_extent_tree;         /* free-space B+ tree root (4h; 0 = none) */
    uint64_t txn_log_start;            /* journal first block (4g)               */
    uint32_t txn_log_blocks;           /* journal length in blocks (4g)          */
    uint32_t features;                 /* SFS_FEAT_*                             */
    uint64_t generation;               /* bumped on every committed transaction  */
    uint64_t next_free_block;          /* high-water allocator until free tree   */
    uint64_t next_inode;               /* next inode number to hand out          */
    uint64_t free_block_count;         /* informational free-block estimate      */
    uint32_t checksum;                 /* CRC32 of the superblock (0 = unset)    */
    uint32_t snapshot_count;           /* number of retained snapshots           */
    struct sfs_snap snapshots[SFS_MAX_SNAPSHOTS];   /* 256 bytes                 */
    /* DDR-1213 P2 amendments A and B: taken from `reserved`, which an image
     * from before P2 has zeroed, so it reads as "no alternate list block, no
     * orphans". `free_extent_tree` names the current free-list block and
     * `free_list_alt` the other one, which the next save writes. */
    uint64_t free_list_alt;
    uint32_t orphan_count;             /* P2c fills it; P2a always writes 0      */
    uint32_t orphan_pad;
    uint64_t orphans[SFS_MAX_ORPHANS];
    uint8_t  reserved[3464];           /* pad to 4096 (632 B of fields above)    */
};
_Static_assert(sizeof(struct sfs_superblock) == 4096, "sfs superblock != 4096");

/* B+tree node types. */
#define SFS_NODE_LEAF     1u
#define SFS_NODE_INTERNAL 2u

/* One extent. Each write produces one, which may be independently
 * LZ4-compressed (so a compressed file can still be appended). */
struct sfs_extent_ref {
    uint64_t block_start;              /* first physical block                   */
    uint32_t block_count;             /* physical blocks (compressed or raw)     */
    uint32_t logical_len;              /* uncompressed bytes this extent holds    */
    uint32_t comp_len;                 /* compressed bytes (0 = stored raw)       */
    uint32_t flags;                    /* SFS_EXT_LZ4                             */
};                                     /* 24 bytes */

/* DDR-1217 P1: overflow extent i of inode ino is the B+ record
 * SFS_KEY_EXTENT | (ino << 20) | (4 + i); fpos is its first byte's file
 * offset. A tombstone (freed) has ref.block_count == 0. */
struct sfs_xext {
    struct sfs_extent_ref ref;
    uint64_t fpos;
};                                     /* 32 bytes */
#define SFS_MAX_XEXT   ((1u << 20) - 4u)
static inline uint64_t sfs_xkey(uint64_t ino, uint32_t idx) {
    return SFS_KEY_EXTENT | (ino << 20) | (uint64_t)idx;
}

/* Leaf slot value, interpreted by the key type. */
struct sfs_dirent {                    /* DIR */
    uint64_t inode_num;
    uint8_t  name_len;
    char     name[255];
};                                     /* 264 bytes */

struct sfs_leaf_slot {
    uint64_t key;
    union {
        struct sfs_dirent dir;                          /* SFS_KEY_DIR    */
        struct { uint64_t inode_block; } ino;           /* SFS_KEY_INODE  */
        struct sfs_xext xext;                           /* SFS_KEY_EXTENT */
        uint8_t raw[264];
    } v;
};                                     /* 8 + 264 = 272 bytes */

/* Internal slot: separator key + the child that holds keys >= it. The leftmost
 * child (keys < slot[0].key) is stored in the node's `child0` field. */
struct sfs_int_slot {
    uint64_t sep;
    uint64_t child;
};                                     /* 16 bytes */

#define SFS_NODE_HDR_BYTES 32u         /* flags..child0, before the slot union   */
#define SFS_LEAF_MAX  ((SFS_BLOCK_SIZE - SFS_NODE_HDR_BYTES) / sizeof(struct sfs_leaf_slot)) /* 14  */
#define SFS_INT_MAX   ((SFS_BLOCK_SIZE - SFS_NODE_HDR_BYTES) / sizeof(struct sfs_int_slot))  /* 254 */

struct sfs_node {
    uint16_t flags;                    /* SFS_NODE_LEAF | SFS_NODE_INTERNAL */
    uint16_t nkeys;
    uint32_t reserved0;
    uint64_t next_leaf;                /* leaf chaining (0 if none/internal)    */
    uint64_t generation;
    uint64_t child0;                   /* internal: leftmost child block         */
    union {
        struct sfs_leaf_slot leaf[SFS_LEAF_MAX];
        struct sfs_int_slot  intern[SFS_INT_MAX];
        uint8_t raw[SFS_BLOCK_SIZE - SFS_NODE_HDR_BYTES];
    } u;
};                                     /* exactly SFS_BLOCK_SIZE */

/* Inode record — its own 4 KiB block. At most 4 extents inline
 * (extent_count); DDR-1217 P1: xext_count more as B+ records. */
struct sfs_inode {
    uint64_t size;                     /* logical (uncompressed) size            */
    uint32_t flags;
    uint32_t reserved0;
    uint64_t ctime;
    uint64_t mtime;
    uint16_t extent_count;
    uint16_t mode;                     /* DDR-1216 §3.1: 07777 bits | SFS_MODE_SET */
    uint32_t gid;                      /* DDR-1216 §3.1: 0 until C3.1 */
    struct sfs_extent_ref inline_extents[4];            /* 96 bytes */
    uint8_t  tag[SFS_BLOCK_SIZE - (8+4+4+8+8+2+2+4+96) - 8]; /* 3952 B metadata tag */
    uint32_t xext_count;               /* DDR-1217 P1: overflow extents (B+ records) */
    uint32_t uid;                      /* DDR-1216 §3.1: the old tag's last 4 bytes */
};                                     /* exactly SFS_BLOCK_SIZE */
_Static_assert(sizeof(struct sfs_inode) == SFS_BLOCK_SIZE, "sfs_inode is one block");
_Static_assert(__builtin_offsetof(struct sfs_inode, uid) == 4092, "uid at the old tag's tail");
_Static_assert(__builtin_offsetof(struct sfs_inode, xext_count) == 4088,
               "xext_count just before uid, in the old tag's zeroed tail");

/* Hash a name component to 32 bits (FNV-1a). */
static inline uint32_t sfs_name_hash32(const char *s, int len) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619u;
    }
    return h;
}

/* Register the SFS driver with the VFS (probe claims a disk iff block 0 is a
 * valid SFS superblock). */
void sfs_register(void);

/* Format `bd` as an empty SFS volume (superblock + empty root leaf + root-dir
 * inode). In-kernel mkfs; conceptually CAP_FS_SFS_ADMIN. 0 on success. */
int  sfs_format(struct blk_device *bd);
/* DDR-1143 §10.2: write barriers SFS has issued since boot (all mounts). */
uint64_t sfs_barrier_count(void);

/* Journal self-test (slice 4g, destructive — reformats `bd`). Exercises three
 * crash scenarios end-to-end with real mount/unmount cycles and returns a
 * bitmask: bit0 abort-discards, bit1 commit-persists, bit2 torn-commit-replays.
 * 7 = all passed. */
int  sfs_selftest_journal(struct blk_device *bd);

/* Snapshot self-test (slice 4h, destructive). Writes v1, snapshots, grows to v2,
 * then reads v1 back through the snapshot and verifies it is unchanged. Returns
 * a bitmask: bit0 snapshot-read-intact, bit1 current-reflects-v2. 3 = passed. */
int  sfs_selftest_snapshot(struct blk_device *bd);

/* LZ4 + metadata-tag self-test (slice 4i, destructive). Writes a 128 KiB highly
 * compressible file (must land in <32 blocks, LZ4 flagged), reads it back exact,
 * and round-trips a metadata tag across a remount. Returns a bitmask: bit0
 * compressed, bit1 readback-exact, bit2 tag-roundtrip. 7 = passed. */
int  sfs_selftest_lz4(struct blk_device *bd);
/* DDR-1217 P1: overflow extents, arms X3 X4 X5 (destructive). 7 = all held. */
int  sfs_selftest_xext(struct blk_device *bd);
void sfs_selftest_trimfail(struct blk_device *bd);   /* DDR-1219 §3.8 T4 */
void sfs_selftest_badnode(struct blk_device *bd);    /* DDR-1246 N1..N10 */
void sfs_selftest_full(struct blk_device *bd);       /* DDR-1263 E1..E7 */
void sfs_selftest_counts(struct blk_device *bd);     /* DDR-1270 V1..V7 */
void sfs_selftest_access(struct blk_device *bd);     /* DDR-1222 A8 A1..A4 */

/* DDR-762-v2: read the committed superblock's high-water block (next_free_block)
 * straight off the device — lets a self-test observe block reuse (free-space GC)
 * without an exhaustion loop. Returns 0 if the block isn't a valid SFS super. */
uint64_t sfs_read_next_free(struct blk_device *bd);

/* DDR-889 (item 31): runs in the PERSISTED free list, or -1 when the superblock
 * names none or the block fails its magic check. */
long     sfs_read_freelist_count(struct blk_device *bd);
