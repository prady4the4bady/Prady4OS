# DDR-1246: SFS checks a tree node before it uses it

Status: design. QEMU only, not verified on real hardware.

## 1. What is wrong

SFS keeps names, inodes and overflow extents in one B+ tree on the disk. The kernel reads a
node into a page and uses it as it is. Four things in it are never checked:

1. **The count.** `nkeys` is 16 bits from the disk. A leaf holds at most 14 records and an
   inner node 254.
   - `bt_insert_rec` copies `nkeys` records of 272 bytes into one page. A count of 65,535
     writes 17 MB over the memory after it.
   - `sfs_dir_walk` puts `nkeys` child numbers into an array of 255 on the kernel stack.
   - `bt_search_root` reads as far as the count says.
2. **The shape.** A loop in the tree is followed for ever by a lookup, and until the kernel
   stack (16 KiB) is used up by a listing or an insert. One level of a listing alone takes
   more than 2 KiB of stack.
3. **The read itself.** `bt_insert_rec` and `sfs_dir_walk` do not look at the device's answer.
   After a failed read the "node" is what the page held before.
4. **A failed walk counts as "empty".** Removing a directory, and renaming onto one, ask
   `sfs_dir_walk(...) == 1` ("has an entry"). -1 (no memory, now also a bad node) reads as
   "empty", and a directory with files in it is removed.

Two smaller ones of the same kind: the count of overflow extents (`xext_count`, 32 bits) is
used as a loop bound without its limit, and block numbers in inner nodes are not compared
with the size of the volume.

A disk that somebody else wrote can hold all of this, and so can a disk that is damaged.

## 2. The artefact

CI run 51958760267, job 160648977801 (mutant DM3 of DDR-1223 A1, which mounts the scratch disk
as `/persist` and then formats it under that mount). `smoke-dmount` was expected to miss a
line. The kernel panicked instead: a write to 0xFEE000B0 (the interrupt controller) found no
mapping, in the interrupt that came during

    pc_writeback > pc_ab_flush > sfs_write > bt_insert > bt_insert_rec

at the instruction after the `memcpy` of one record. The addresses were resolved in the same
kernel, built again from 3af4e39a. The controller's page is mapped at boot and never unmapped,
so the table that maps it was overwritten.

What the count was in that boot is **not in the log**. Section 6 has what the traced boots say.

## 3. The change

One function reads every node, `rd_node(c, blk, n, lo, last, depth)`. It returns 0, or -EIO when

- `depth` is 8 or more (seven full levels hold more records than any volume has blocks);
- `blk` is 0 or not below `total_blocks`;
- the device's read failed;
- `flags` is neither exactly LEAF nor exactly INTERNAL;
- `nkeys` is above 14 (leaf) or 254 (inner), or an inner node has none;
- the keys do not rise strictly, or one is outside `lo` to `last`: what the inner node above says
  this child holds.

The last rule is what makes a walk end. Two children of a node never share a key, so a block
that is reached twice breaks it, and so does a loop. Both writers of SFS (the kernel and
`mkfs.sfs`) keep this order already.

The first refusal on a mount prints `[sfs] bad node blk=<n> why=<c> .`; later ones are silent.

- `bt_insert_rec`, `bt_search_root`, `sfs_dir_walk` and `sfs_space_ok` use it.
- `sfs_dir_walk` keeps the node's page while it goes down instead of copying the child numbers
  to the stack: a page per level, not 2 KiB of stack.
- `bt_insert` returns the reason. Nothing is published after a failed insert (as today).
- Removing a directory and renaming onto one go on only when the walk says 0.
- `sfs_xext_free` stops at `SFS_MAX_XEXT`.
- `sfs_open` and `inode_block_of_root` look at the device's answer when they read an inode's
  block. Before, a failed read gave a size and extents left over in the page, and a write could
  put them back on the disk.

Added after the review of PR #266:

- `sfs_open_ident` looks at that answer too. An open takes this way first, unless a part of the
  path is longer than 40 bytes (then `sfs_open`) or the file is open already (then neither), so the
  check in `sfs_open` alone changed next to nothing for a program.
- `sfs_read` and `sfs_truncate` return -EIO when the inode cannot be read, as `sfs_write` does.
  They returned -1, which is also -EPERM.
- `sfs_space_ok` has three answers: 1, 0 for "no space", or the error. A damaged tree was reported
  as a full disk (-ENOSPC).
- `mkfs.sfs` refuses two entries with one key: the same name twice in a directory, or two names
  with the same hash. It wrote both before; the kernel took the first one, and since this change
  it would refuse the whole node.

No change on the disk, no new call.

## 4. Gate

`smoke-sfs-btree` gets more required lines. The kernel's self-test `sfs_selftest_badnode`
formats the scratch disk and mounts it. Per arm it writes a damaged node to a free block, makes
it the root in memory, and calls the four ways into the tree: lookup, insert, listing, and the
space count. N7 and N8 use files and directories through the usual calls.

| Arm | Damage | Expected |
|---|---|---|
| N1 | leaf with 15 records | all four fail with -EIO |
| N2 | inner node with 255 keys | the same |
| N3 | flags 3 | the same |
| N4 | inner node whose child is itself | the same |
| N5 | inner node whose child is outside the volume | the same |
| N6 | leaf with two records exchanged | the same |
| N7 | the node read fails (the disk says no) while a directory with a file is removed, and while a directory is renamed onto it | both refused, the file is still there |
| N9 | eight right inner nodes above the good root, one level too many | refused |
| N10 | the block of a file's inode cannot be read | open by name, open by number, read and truncate give -EIO |
| N8 | nothing: the good node again | create, lookup and list work, and the disk mounts again |

Line per arm: `[sfs] badnode N<i> ok=1 .`; a failing arm prints `ok=0` with what it got.
N1 to N6 and N9 also want the right reason (`why`): without the count check, N2 would still be
refused, by whatever the memory after the page makes of the order check.
A count far above the limit is not used in the gate: with the old code it would destroy the
kernel before it can print. 15 records overrun the page by 256 bytes.

| Mutant | Change | Red on |
|---|---|---|
| ND1 | a leaf's count is not checked | N1 |
| ND2 | an inner node's count is not checked | N2 |
| ND3 | the flags are not checked | N3 |
| ND4 | the range is not checked | N4 (the depth stops it: the wrong reason) |
| ND5 | the block number is not checked | N5 |
| ND6 | the order is not checked | N6 |
| ND7 | a failed walk counts as empty | N7 |
| ND8 | the depth is not checked | N9 |
| ND9 | open by number does not look at the read | N10 |
| ND10 | a damaged tree counts as "no space" | N1 (and N2 to N6, N9) |

## 5. Limits

- The contents of a record are not checked beyond what DDR-1217 §2.10 does for extents.
- A listing that meets a bad node ends early, as it ends at its last name: `readdir` has one
  answer for both. `[sfs] bad node` on the console tells them apart.
- Nodes have no checksum. A damaged record with the right order is not noticed.

## 6. The traced boots

Four local boots of the same mutant, with added print-outs (kernels not pushed). None of them
crashed, and none met a bad count. What they show:

- The kernel prints the device of every SFS mount. `/persist` stays mounted on the scratch disk
  while the self-tests format that same device again and again (more than 30 mounts of it in
  one boot).
- Kernel memory still holds changed file pages of the old mount. In the third and the fourth
  boot (ticks 693 and 704, during the self-tests) they were written out through it. It started from its old
  root, block 18 of a disk that had been formatted many times since. That is the call path of the
  CI panic, and nothing in the added code caused this write.
- The two mounts then hand out the same free blocks, each from its own list.

So a block that the old mount takes for a tree node can hold anything the tests wrote there. In
these boots it held something with a valid count. That it held a bad one in the CI boot is
**likely, not proven**: it is the only way found for `bt_insert_rec` to write outside its page.

DDR-1223 A1 removes that second mount. This record removes what made it a crash: with it, such a
block is refused.
