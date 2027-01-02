# DDR-1270: SFS and the counters of a damaged volume

Status: built, gate `smoke-sfs-btree`, arms V1 to V7. Needs: DDR-1263. Ref: DDR-1246 (damaged tree nodes), DDR-1213 P2a (`failed` mounts, the free list on disk), DDR-1217 P1 (overflow extents), DDR-1264 (the fuzzer that found it).

Touches: `kernel/fs/sfs/sfs.c`, `kernel/main.c`, `Makefile` (gate `smoke-sfs-btree`).

## 1. What was found

The host fuzzer changed bytes of SFS volumes that hold files, mounted them and worked on them: 900 seconds, 395,820 inputs, 852 places in the code. Three findings, two causes.

1. **The volume does not mount again.** `next_free_block` in the superblock was 0. That number is the first block never used so far; the allocator hands out blocks from there. The mount takes it as it stands. The first new block is then block 0, the superblock. One `create` and the volume is gone.
2. **Truncate and unlink run nearly for ever** (two findings). An inode says how many overflow records it has (`xext_count`). `sfs_xext_free` looks up each of them, and goes on after one that is missing. The number is capped at 1,048,572, so a file without a single such record costs a million walks through the tree, with the lock of the volume held.

By reading, the same hole as 1 in three more places:

- **The journal's position** (`txn_log_start`). At 0, the next transaction writes its record over the superblock. Everything that ever made an SFS volume (`sfs_format`, `tools/mkfs_sfs`) puts it at block 3.
- **A journal record** brings its own `next_free` and root. It is protected by a CRC, which whoever makes the volume can compute.
- **The list of free runs** and the extents of an inode that is deleted. A run may lie behind `next_free`, over the journal, or so near the top of the numbers that start plus length wraps round to a small one. Such a run is handed out again as free.

## 2. Change

1. `sfs_counts_ok(c, root, next)`: `next` is at least 4 (blocks 0 to 3 are fixed), `next` lies behind the root, and the journal is block 3.
   - **Mount:** if this does not hold for what the mount goes on with, it marks itself `failed`, as it does after a failed write. Files can still be read, so they can be saved. Every change answers `-EIO`. The pass over orphaned inodes is left out, because it writes.
   - **Journal record:** one that does not pass is not replayed, like one with a wrong CRC.
2. `sfs_run_ok(c, start, count)`: the run begins behind block 0, ends at or before `next_free` (computed without a sum that can wrap) and does not contain the journal. `free_run` drops any other run, and so does the loading of the list. The two blocks of the list itself must pass too. A dropped run is a leak, never a reuse.
   Blocks 1 and 2 may be freed: they are the first root and the root directory's inode, and both move when they change.
3. `sfs_xext_free` stops at the first record that is missing. The driver adds records one after the other and never leaves a gap, so behind a missing one there is nothing. On a damaged volume the rest leaks.

**Not checked:** numbers that only make a volume wrong about itself, such as two files that claim the same blocks or a `next_inode` that has been used. They harm the volume's own files and nothing else. Finding them would mean reading the whole volume at every mount.

## 3. Gate

`smoke-sfs-btree`, new self-test `sfs_selftest_counts` after the ones of DDR-1246 and DDR-1263. Each arm makes a small volume, changes one number on the disk and mounts it again.

| Arm | Changed number | Wanted |
|---|---|---|
| V1 | new volume, `next_free` 2 | create answers `-EIO`, superblock as before |
| V2 | `next_free` = the root | the same, and an old file can be read |
| V3 | journal at block 0 | the same |
| V4 | a newer journal record with right CRCs and `next_free` 2 | not replayed: the old file can be read and create works |
| V5 | free list with a good run, one over the journal, one that wraps, one behind `next_free` | only the good run is loaded |
| V6 | inode with an extent over the journal, then unlink | unlink works, and no free run contains the journal |
| V7 | inode with 1,048,572 overflow records, then unlink | unlink works with fewer than 1,000 reads |

All seven were red on the driver before the repair. V2 was green there at first: the create did answer `-EIO`, but only after it had written over the root. So the arms read the old file again after the create.

| Mutant | Change | Expected red on |
|---|---|---|
| VC1 | `next` may be below 4 | V1 |
| VC2 | `next` may lie before the root | V2 |
| VC3 | the journal may be anywhere | V3 |
| VC4 | journal records are not checked | V4 |
| VC5 | the loading of the list does not check runs | V5 |
| VC6 | `free_run` does not check | V6 |
| VC7 | `sfs_xext_free` goes on after a missing record | V7 |

**Not gated:** leaving out the orphan pass on a failed mount, and the check of the list's own two blocks.

Then the host fuzzer runs on the repaired driver for at least as long as on the old one.
