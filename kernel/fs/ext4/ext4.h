/* kernel/fs/ext4/ext4.h — ext4 compatibility driver (Phase 4j, DDR-1218).
 *
 * Enough ext4 to mount a volume, walk the root (and nested) directories, and
 * read regular files via the extent tree. DDR-1218 P1: a volume that passes
 * the write-mount policy takes journaled setmode and in-place writes;
 * create/unlink are not provided yet (P2). Modern mkfs.ext4 (extents + optional 64-bit) is supported;
 * legacy block-mapped inodes and multi-level extent trees are later work.
 */
#pragma once

void ext4_register(void);   /* register the ext4 driver with the VFS */

/* DDR-1218 §3: test-only. The next ext4 transaction stops after its commit
 * block is durable, prints [ext4] crash-after-commit and never returns. The
 * only caller is SYS_PCACHE_PROBE's VFS_PC_E4CRASH, which a boot without the
 * ext4w probe refuses. */
void ext4_arm_crash(void);

/* DDR-1218 A7 §14.3: test-only, through SYS_PCACHE_PROBE's VFS_PC_E4EXT
 * (refused unless the boot selected ext4w or ext4w3). The in-line extent
 * count of f's inode, or -errno. */
struct vfs_file;
struct blk_device;
void ext4_selftest_hostile(struct blk_device *bd);   /* DDR-1268, only for smoke-fs-ext4 */
long ext4_probe_extents(void *ctx, const struct vfs_file *f);
