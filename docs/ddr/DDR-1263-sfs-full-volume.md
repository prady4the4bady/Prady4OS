# DDR-1263: SFS, a full disk and a failed write

- Status: built; gate `smoke-sfs-btree`, arms E1 to E7
- Date: 2026-12-29
- Needs: DDR-1246 (#266)
- Touches: `kernel/fs/sfs/sfs.c`, `kernel/main.c`, `Makefile` (gate `smoke-sfs-btree`)

## 1. What was found

The checking kernel of DDR-1262 was booted by hand with its disks in an order that made SFS use a disk
of 512 blocks (2 MiB). It reported that `bt_insert_rec` used a block of memory that nobody had written.
A second boot printed the read behind it: block 513 of a disk that ends at block 511. After that the
kernel followed what happened to be in the page as a tree node and stopped with a general protection
fault. (That kernel did not have DDR-1246 yet. With DDR-1246 the node is refused, so the kernel does
not fall over. The volume is lost all the same.)

How it gets there, from the code:

1. `alloc_run` raises `next_free` and never compares it with `total_blocks`. Only `sfs_write` and
   `sfs_defer_reserve` ask `sfs_space_ok` first. Create, mkdir, link, rename, unlink, chmod and truncate
   do not.
2. The new tree nodes and most new inodes are written with the result of `wr_block` thrown away.
3. `sfs_publish` then writes a superblock that names the new root.

The volume now begins at a block that does not exist. Nothing on it can be found again, though every
file is still there. A **write error** in a tree node, on a disk with plenty of room, takes the same way
from step 2 on.

A second hole lies beside it. `sfs_do_create` makes two inserts. If the second fails, it returns without
putting the first back. The next operation that succeeds publishes an inode without a name.

The second review of #266 found another way to the same hole: `sfs_space_ok` measures the depth of the tree
on its left edge. A tree made by hand may be two nodes deep there and seven elsewhere, and a write then
takes more blocks than the check has allowed for. The bound in `alloc_run` closes that way too, so the
estimate stays as it is. A larger one would refuse good writes on a disk that is nearly full.

## 2. Design

### 2.1 One error for the operation

`struct sfs_ctx` gets `int err`: 0, or the first error since the last commit or undo.

- `alloc_run`: a run that would end behind `total_blocks` sets `err = -ENOSPC`, leaves `next_free` as it
  is and returns `total_blocks`, a block that cannot be written.
- `wr_block`: with `err` set, or for a block at or behind `total_blocks`, it writes nothing and returns
  the error. If the disk refuses, it sets `err = -EIO`.
- `bt_insert`: returns `err` if it is set, and then does not move `root_btree`.

So nothing is written after the first error, and the callers do not each need a check.

### 2.2 Going back

- `sfs_op_begin` keeps the root, the counters, the number of waiting runs and the list of orphans.
  `sfs_op_fail` puts them back, clears `err` and returns what it was.
- Every operation that changes the tree uses the pair: create, mkdir, write, truncate, unlink, link,
  rename, chmod, drop of an orphan, and the writes of the append buffer. The copies of two or three
  fields that some of them make today go away.
- `sfs_commit` with `err` set publishes nothing and returns it. Inside a transaction too, where it
  returns 0 today without looking.
- The callers return the error that `sfs_commit` gives instead of a fixed -EIO, so a program sees
  `-ENOSPC` for a full disk.

The two blocks of the free list are allocated by the first commit of a volume. If the disk is full then,
that is `err` as well, not a failed mount: nothing has been written yet.

A failure while the free list, the journal or the superblock is written stays what it is (DDR-1213
P2a): the mount refuses all further changes, because the disk may hold either state.

### 2.3 Errors that got another name (from the same review)

- `sfs_do_create` returns what `bt_insert` said, not -1. `sfs_create` made -ENOSPC of it, a full disk
  where a node is damaged.
- `sfs_walk` returns -EIO and -ENOMEM of a lookup, and does not go on to create the directory. `sfs_create`
  passes them on; they were -ENOENT.
- `sfs_open_ident` returns -EIO and -ENOMEM of the search; they were -ENOENT.
- `mkfs.sfs` ends with an error if its files need more blocks than `--blocks` says. It wrote an image whose
  root lies behind its own end.

### 2.4 Nothing changes on the disk

No field, no version. A volume that was written before reads as before. A volume that already names a
root outside itself is refused by DDR-1246; this change does not repair it.

## 3. Gate

New arms in `smoke-sfs-btree`, in the kernel's own SFS test, on the scratch disk:

| Arm | What | Today |
|---|---|---|
| E1 | disks of 40, 41 and 42 blocks; on each, create files until it refuses. The error is -ENOSPC | on one of the three the last create says that it worked |
| E2 | the same volumes, still mounted: every file made before is found | lost |
| E3 | mounted again: the same | lost on that one |
| E4 | for each of create, mkdir, link, rename, chmod, truncate, unlink, write: let the 1st, 2nd, 3rd … write of the operation fail. The operation reports an error, and after mounting again the volume holds exactly what it held before | lost for every write of a node |
| E5 | the same, still mounted, for the writes before the commit: the volume holds what it held before, and the same operation without a fault succeeds | lost |
| E6 | a create in a transaction whose second insert fails, then another create, then the commit: the volume has the second file, and no inode without a name | the inode is there |
| E7 | the root is a block behind the end: create of `D/Z` and opening by number both say -EIO | -ENOENT |

Three sizes, because a create takes three blocks: an inode and two nodes. Where the disk ends at the
first node, the second insert reads it back and refuses, and nothing is published. The first version of
the arms had only 40 blocks, which is that case, and E1 and E3 were green on the old code.

E4 counts how many writes it let fail and wants at least two for each operation, so that it cannot pass
without having tried.

Before the repair is written the arms run on the old code, and each has to be red there.

Mutants: EF1 `alloc_run` without the comparison (E1), EF2 `wr_block` without keeping the disk's error
(E4), EF3 create does not go back (E6), EF4 `sfs_op_fail` without
the root (E4 and E5), EF5 `sfs_op_fail` without clearing `err` (E4, E5 and E6: the first error stops everything
after it), EF6 `sfs_walk` goes on after an error (E7). All six are red locally on these arms; EF1 is red on E2 and
E3 as well, EF2 on E5 and E6.
The refusal of `mkfs.sfs` is tried by hand; no gate covers it.

The look at `err` in `sfs_commit` has no mutant: `bt_insert` refuses before it, so it is a second line only.

## 4. Limits

- **On a full disk nothing can be deleted.** Deleting writes new tree nodes too. SFS takes back single
  blocks and runs only when a run of exactly that length is asked for. A reserve for deleting belongs to
  the free-space tree (C2.3 P2), which waits for the operator (question 7824376760).
- An operation that is undone does not give back the free runs it had taken for reuse. They are lost until
  the next mount reads the list from the disk. A leak, never a block used twice.
- A read error is DDR-1246's subject, not this one's.
- A disk that says "written" and has not is not noticed. SFS has no checksums on tree nodes.
