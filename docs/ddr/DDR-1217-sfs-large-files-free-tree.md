# DDR-1217 — C2.3 item 1: SFS large files (P1) and the on-disk free tree (P2)

**Status:** design. No code in this PR.
**Checklist:** C2.3 "SFS large files (> 16 KiB), SFS on-disk free tree. Ref: DDR-1100."
**Order:** C2.2's last item ("permissions, ACLs, file locking") is built as
far as the operator allows: locks (DDR-1216 P1, #209) and stored owner/mode
(DDR-1216 P2) land first; enforcement and ACLs wait for C3.1 (#45
7724035606). The Dec 14 order (#45) says "then the next checklist item",
which is C2.3. P1 here is coded only after DDR-1216 P2 merges, because both
touch `struct sfs_inode` (§2.1).
**Labels:** QEMU (TCG) only, not verified on real hardware.

---

## 1. What exists (measured on `ed75219`, plus DDR-1216 P2's inode layout)

- **Inode** (`kernel/fs/sfs/sfs.h`): one 4 KiB block. `extent_count`
  (`uint16_t`) and `inline_extents[4]` (24 B each). After DDR-1216 P2 the
  tag is 3956 B and `uid` is the last 4 bytes (offset 4092).
- **Writes are append-only, one extent per call.** `sfs_write`
  (`sfs.c:1219`) refuses `off != size` with `-ENOSYS` and a fifth extent with
  `-EFBIG` (`sfs.c:1250`). `fd_write_user` issues one `vfs_write` per 4 KiB
  chunk, so a ring-3 file stops at 16,384 B. DDR-1100 §1 separates the three
  ceilings; only `inline_extents[4]` is a format limit.
- **Reads** (`sfs_read`, `sfs.c:1103`) walk the inline extents from the start
  on every call.
- **Freeing.** `sfs_inode_runs` (`sfs.c:1430`) returns at most five runs (four
  extents and the inode block) for unlink, rename-over and orphan reclaim;
  `sfs_truncate` collects the same five (`sfs.c:1348`). Runs go to
  `pending_runs[256]`, then `free_runs[256]` after the superblock write
  (DDR-1213 P2a). The on-disk list is two alternating blocks of 254 runs
  (`struct sfs_freelist_disk`). Allocation is exact-fit (`alloc_run`), else
  the high-water mark `next_free` moves. A full list leaks the rest (bounded),
  and nothing is freed while a snapshot exists (`free_run`).
- **The B+ tree has no delete.** Removal writes a tombstone through
  `bt_insert` (dirents: `sfs.c:1591`).
- **Key space** (`sfs.h:22-25`): `SFS_KEY_EXTENT` (`0x4000…`, "(inode<<20)|
  block_idx") is defined and **no code uses it** (grep: header only).
- **Mount does not read `features`.** `sfs.c` never tests the field. A kernel
  that predates a format extension therefore trusts every field it knows, and
  an A/B rollback (DDR-1171) can boot such a kernel on a disk this one wrote.

## 2. P1: more than four extents per file

### 2.1 Where the extra extents live

- **The inline four stay where they are**, and `extent_count` keeps meaning
  "inline extents in use", never more than 4. An older kernel reads
  `inline_extents[e]` for `e < extent_count`. If `extent_count` could exceed
  4 it would index into the tag bytes and read whatever blocks those bytes
  name, which could be another file's data. Keeping it at most 4 means an
  older kernel sees a file cut short at its fourth extent, never someone
  else's blocks.
- **New field `xext_count` (`uint32_t`)**: the number of overflow extents,
  taken from the tag's tail, just before `uid` (offset 4088). The tag
  shrinks from 3956 to 3952 B. Every inode written so far has zeros there:
  the kernel's one tag writer zeroes the tag before writing 24 bytes, and
  `mkfs_sfs` zeroes the block (DDR-1216 §3.1 checked both). So an old image
  reads `xext_count == 0`.
- **Overflow extent `i` (0-based)** is a B+ record under the reserved key:
  `SFS_KEY_EXTENT | (ino << 20) | (4 + i)`. Its value is
  `struct sfs_xext { struct sfs_extent_ref ref; uint64_t fpos; }` (32 B, in
  the slot's 264-byte union), where `fpos` is the file offset of its first
  byte. The unused `ext { start; count; }` union member goes.
- **Bounds.** At most `SFS_MAX_XEXT = (1 << 20) - 4` overflow extents (the
  key's 20 bits); past it `sfs_write` returns `-EFBIG`. The key has room for
  42 bits of inode number, and SFS inode numbers are 32-bit
  (`vfs_file.cookie` is a `uint32_t`), so that side never binds. (The first
  draft added a `1 << 42` check; the compiler showed it always false.)
- **Feature bit `SFS_FEAT_XEXT` (1u << 3)** is set in the superblock by the
  first commit that writes an overflow record, and never cleared. It records
  the volume's shape for tools and a later fsck; this kernel does not need it
  to read the volume. **No version bump:** `SFS_VERSION` stays 2, and an image
  without overflow records is byte-for-byte what it was.

### 2.2 Writing

`sfs_write` at `off == size`:

1. If `extent_count < 4`, as today.
2. Otherwise write the extent (`write_extent`, unchanged), insert its record
   with `fpos = size`, set `xext_count += 1` and the feature bit, CoW the
   inode and insert its key. All of this is one `sfs_commit`, so a crash keeps
   either the old file or the new one.
3. `sfs_defer_reserve` (DDR-1190 A3.17) counts against `4 + SFS_MAX_XEXT`
   instead of 4.

`fd_write_user`'s 4 KiB `CHUNK` is **not** raised (DDR-1100 §6 still
applies): with overflow extents, a ring-3 file grows by 4 KiB appends without
a 16 KiB ceiling.

### 2.3 Reading

- The inline extents are read as today; their `fpos` is the running sum.
- If the request reaches past the inline part and `xext_count > 0`, a
  **binary search over the overflow index** (`bt_search` per probe, comparing
  `fpos`) finds the first overflow extent that overlaps `off`. The read then
  takes the next index each time until the request is filled. A sequential
  read therefore costs `O(log n)` lookups to start, plus one lookup per extent
  it actually touches, instead of a walk from extent 0.
- A record that is missing, or a tombstone, before `4 + xext_count` is
  corruption: the read returns `-EIO`, never a short count.

### 2.4 Freeing (unlink, rename-over, orphan reclaim, truncate)

- One helper, `sfs_free_extents(c, ino, in)`, queues every run (inline,
  overflow, inode block) and tombstones each overflow record. It replaces
  `sfs_inode_runs`' fixed five-run arrays and `sfs_truncate`'s copy of them.
  The callers keep their order rule: runs are queued only after the key that
  stops naming them is in the tree (DDR-1213 P2a, P2c.1).
- `pending_runs` stays at 256. A large file that frees more than that leaks
  the rest. This is the existing bounded-leak policy. P2 removes it. Recorded,
  not hidden: P1's gate measures the leak (§2.6, X3).
- **Truncate.** `SFS_TRUNC_MAX` (64 KiB, read-then-rewrite) stays the bound
  on the **surviving length**. Truncating a large file to 64 KiB or less now
  works: the old extents, overflow included, are all freed. A larger
  surviving length stays `-EFBIG`, as today. `O_TRUNC` (length 0) takes the
  same path.

### 2.5 Host tools

`sfs_readback.c` and `mkfs_sfs` read and author inline extents only. They stay
as they are (DDR-1100 §4 records mkfs's packing). P1's gate checks large files
in-kernel, not with the host readback. Recorded as a limit.

### 2.6 P1 gate

**`smoke-vfs-bigwrite`, ring 3 (`user/bigwritetest.c`):**

| Arm | What | Sentinel |
|---|---|---|
| B (re-pointed) | the fifth 4 KiB write now succeeds | `ext5=4096` (was `ext5=-27`) |
| X1 | 64 appends of 4096 B (60 overflow extents), close, reopen, read all 262,144 B, byte-exact against a position pattern | `PRADYOS_BIGWRITE_X1 n=64 rd=262144 ok=1 .` |
| X2 | `lseek` to three offsets inside the overflow part, each 20 B straddling an extent boundary, read and compare | `PRADYOS_BIGWRITE_X2 ok=3 .` |

Arm B's old value pinned the format limit that P1 removes. The arm still
runs and still pins an exact value; `-EFBIG` itself, at `4 + SFS_MAX_XEXT`
extents, is **not gated** (about a million appends; out of reach under TCG).

**`smoke-fs-sfs-rw`, kernel self-test `sfs_selftest_xext`** (destructive, after
`sfs_selftest_lz4`, same scratch disk):

| Arm | What | Sentinel |
|---|---|---|
| X3 | a file of 12 extents (8 overflow); unlink; every overflow record is a tombstone and 13 runs were queued (a context counter of queued `free_run` calls; B+ copy-on-write frees no nodes, so the count is exact) | `[sfs] xext X3 tomb=8 runs=13 n=12 .` |
| X4 | the same 12-extent file, unmount, mount, read back byte-exact; `xext_count` and the feature bit survive | `[sfs] xext X4 rd=1 cnt=8 feat=1 .` |
| X5 | truncate the 12-extent file to 6000 B: size, content, and all old runs queued | `[sfs] xext X5 size=6000 ok=1 runs=13 .` |

A mutant first drafted for V32 (`fpos < want` for `<=`) is vacuous: it can
only start the walk one extent early, and the walk skips an extent that
does not overlap. Replaced before any run.

Vacuity, checked before writing them: on the unfixed tree the fifth write
returns `-27`, so B, X1 and X2 fail; the self-test does not exist, so X3 to X5
are missing.

### 2.7 P1 mutants (each must be red in CI on its own arm)

| Mutant | Change | Red on |
|---|---|---|
| V30 | the overflow record is not inserted (count still bumps) | X1 (`ok=0`), X4 |
| V31 | the read ignores overflow extents | X1 (`rd=16384`) |
| V32 | the search looks for the byte 20 past the one wanted, so a read starting 10 B before a boundary lands one extent late | X6 (`ok=0`; §2.9: X2 cannot see it) |
| V33 | unlink skips the overflow records | X3 (`tomb=0 runs=5`) |
| V34 | the inode CoW drops `xext_count` | X4 (`cnt=0`) |
| V35 | truncate frees inline runs only | X5 (`runs=5`) |

### 2.8 The free-space GC check and the BIGWRITE probe (Dec 17)

The first local run of P1 turned `smoke-vfs` and `smoke-shell` red on
`[sfs] free-space GC FAIL` (`grew=491`, threshold 170), while
`smoke-pagecache` on the same build passed (`grew=92`).

**Mechanism.** The GC check (`kernel/main.c`, DDR-762-v2) measures the SFS
volume's high-water mark (`next_free_block`) across ten create/write/fsync/
unlink cycles on `root_smnt`. It assumes nothing else allocates on that
volume during the window. The BIGWRITE probe is spawned on the same volume
about 130 lines earlier and runs concurrently. Before P1 it wrote a few
extents. X1 now writes 64 extents and inserts 60 overflow records, each a
B+ copy-on-write commit that never frees its old nodes. In the failing boot
the probe's arm B printed before the GC result and X1 after it
(`build/gatelogs/vfs.log.fail-15626`, lines 568, 571, 587), so X1 ran inside
the window. In the passing `smoke-pagecache` boot the GC result printed
before BIGWRITE started. The overlap is a scheduling race, which also
explains the spread on the unchanged tree (`grew=92` and `grew=126` on
`cd1f447`, local).

**Fix.** Spawn BIGWRITE after the GC check and the persisted free-list check,
in the same scope, so nothing of the probe's runs in the measurement window.
The threshold (170), the cycle count and every sentinel stay as they are.
The probe's own arms do not depend on when it starts.

**Gated by:** the existing GC check itself. With the spawn back in its old
place the check is red on this tree (measured above); moved, it must be
green in `smoke-vfs`, `smoke-shell` and `smoke-pagecache`. No new mutant:
the change removes a confound and adds no behaviour.

### 2.9 V32 was vacuous: user reads reach SFS page-aligned (Dec 17)

The local mutant screen ran V32 (`want + 20`) on `smoke-vfs-bigwrite`: every
arm green (`X1 n=64 rd=262144 ok=1`, `X2 ok=3`,
`build/gatelogs/scr-V32-smoke-vfs-bigwrite.serial` in the mutant tree).
**Mechanism:** a ring-3 read reaches `sfs_read` through the page cache
(DDR-1213 P2c), which reads whole 4 KiB pages. X1 and X2 write 4 KiB extents,
so every `sfs_read` starts exactly on an extent start, and `want + 20` stays
inside the right extent. X2's unaligned reads test the page cache, not the
overflow search. §2.7's claim for V32 was wrong.

**New self-test arm X6** (in `sfs_selftest_xext`, after X4's read-back, on
the same 12-extent file of 3000 B extents, read directly with `sfs_read`,
no page cache): three reads of 20 B, each starting 10 B before the start of
overflow extent 5, 7 and 11, compared with the written bytes. Sentinel
`[sfs] xext X6 ok=3 .` The self-test's bitmask gains 8; `main.c` reports
`overflow extents OK` only on 15.

**V32 (retargeted):** unchanged code (`want + 20`), target X6 (`ok=0`): the
search lands on the extent after the boundary and the read returns 10 B.
X1 and X2 stay green under it (above).

**Vacuity of X6:** on the tree before P1 the self-test does not exist, so the
line is missing. Under V31 (overflow ignored) X6 reads nothing past the
inline part, so it is red too; V32 is the only mutant red on X6 alone.

X2 stays as a user-level check of reads that straddle an overflow boundary
through the page cache; it has no mutant of its own.

## 3. P2: the on-disk free tree (amendment, Dec 17; design before code)

P2 is coded after P1 merges, on P1's head, as its own PR.

### 3.1 What P2 delivers

- **No full-list leak.** Today a run is dropped when `pending_runs[256]` or
  `free_runs[256]` is full (`free_run`, `sfs_pending_publish`), and the save
  writes at most 254 runs (`sfs_freelist_save`). P2 removes all three caps.
- **Coalescing.** Adjacent free runs merge into one.
- **Allocation can split a run.** Best fit: the smallest free run that holds
  the request, ties to the lowest start, split from its front.
- **Crash safety is kept as it is.** The free records commit with the same
  superblock (or journal record) as the root, so a crash never pairs a root
  with the wrong free set (DDR-1213 P2a).

### 3.2 Choosing between the two candidates

The outline named two candidates. Both are rejected in favour of a third:

1. **Free records in the main B+ tree** under `0xC000… | start`. Rejected:
   the B+ tree has no delete (§1). Every allocation removes or shrinks a
   free record, so each one would leave a tombstone, and the tree never
   shrinks. A busy volume's tree would grow without bound.
2. **A separate copy-on-write B+ tree updated in place per change.**
   Rejected for P2: allocating its nodes changes the free set it records, so
   every update needs a fixed point (nodes for the nodes). Correct versions
   exist, but the code is large for a 16 MiB test volume.
3. **Chosen: a free tree rebuilt whole at each commit, bottom-up.** The save
   already writes the whole list each commit; P2 keeps that and lets the
   list span several blocks under index blocks. Building bottom-up from a
   sorted list has no fixed-point problem, because the tree's own blocks are
   allocated **before** the list is serialised, from a count that is an
   upper bound (§3.4).

The cost of 3 is O(free runs) blocks written per commit. At 254 runs or
fewer it is one block, the same as today. The gate prints the leaf count, so
the cost is measured, not guessed.

### 3.3 On-disk shape

- **Leaf block** = today's `struct sfs_freelist_disk`, unchanged: magic
  `SFS_FREELIST_MAGIC` (`'SFFL'`), `count` (at most 254), runs sorted by
  `start` and coalesced. A volume with 254 runs or fewer has a one-leaf
  tree, byte-for-byte today's format.
- **Index block** (new), magic `SFS_FREEIDX_MAGIC` (`'SFFI'`), `count`
  (at most 254), `level` (1 = children are leaves), and entries
  `{ uint64_t first_start; uint64_t child; }` sorted by `first_start`.
- **Root:** `sb->free_extent_tree` and `journal.free_list_blk` name the root
  block, leaf or index, as they name the one block today.
- **`sb->free_list_alt` is written as 0.** The two-slot alternation is
  replaced: each commit's tree blocks are freshly allocated (§3.4), and the
  previous tree's blocks are freed through `pending_runs`.
- **Height** is at most 4 (254^4 runs is far above the `total_blocks / 2`
  runs any volume can have). Load refuses a deeper tree.
- **Feature bit `SFS_FEAT_FTREE` (1u << 4)** is set by the first commit that
  writes an index block, and never cleared. Like XEXT (§2.1), it records the
  volume's shape; this kernel does not need it to read the volume. **No
  version bump:** `SFS_VERSION` stays 2.

### 3.4 Save (one per commit, in `sfs_publish`, where `sfs_freelist_save` is)

1. **The previous tree's blocks join `pending_runs` first.** No root and no
   new tree uses them, so the new tree records them as free. Until the
   superblock write they stay in `pending_runs`, where nothing allocates
   from, so the published tree is never overwritten before it is replaced.
   They are added without `free_run`'s snapshot guard: a snapshot names a
   B+ tree root, never a free-tree block, so freeing one cannot touch a
   snapshot. (Through `free_run`, every commit with a snapshot present would
   leak the old tree's blocks.) The mount keeps the published tree's block
   numbers in memory (`tree_blks`, collected by the load and replaced at each
   publish). If the load rejected the tree (§3.6), the list is empty and
   those blocks leak.
2. `N = free_run_count + pending_run_count` is an upper bound on the runs
   this commit publishes. Coalescing and the allocations in step 3 can only
   lower it (taking a block from the front of a run keeps the count; taking
   a whole run lowers it by one).
3. From `N`, compute the leaf count `L = max(1, ceil(N / 254))` and the index
   blocks per level up to one root. Allocate that many single blocks with
   `alloc_block`, which takes only from `free_runs`, never from
   `pending_runs`. So no new tree block is a block the published root (or
   the published tree) still uses.
4. Merge `free_runs` and `pending_runs` (sorted) into one coalesced sequence
   and write it into the leaves in order, then the index levels. When the
   merged count needs fewer blocks than step 3 allocated, the extra blocks
   are not written; they stay with this tree in `tree_blks` and are freed
   with it at the next commit. (Returning them to `free_runs` instead could
   add runs after the count was fixed.)
5. Write every new block, then (as today) the journal record and the
   superblock name the new root.

A failed write sets `c->failed` and returns `-EIO`, as today. The new blocks
were taken from `free_runs`; `sfs_publish_failed` already drops pending runs
and restores the published state, so the failed tree's blocks leak (a leak,
never a reuse).

### 3.5 In memory

- `free_runs` and `pending_runs` become growable arrays (`kmalloc`, doubled
  and copied when full; **`kmalloc` does not zero**, so counts and capacities
  are set explicitly in `sfs_mount`). `free_runs` is kept sorted by `start`
  and coalesced; `pending_runs` is sorted at publish.
- If growing fails, the run is dropped (a leak, never a reuse) and
  `runs_leaked` counts it. The gate checks it is 0.
- `sfs_pending_publish` merges the pending runs into `free_runs` with
  coalescing.
- `alloc_run(n)` is best fit (§3.1). DDR-762-v2 chose exact fit so single-
  block requests would not nibble a freed extent run. Best fit keeps that:
  an exact match is still the smallest run that fits, and a one-block request
  takes the smallest run, not a large one. The existing free-space GC check
  (`grew` at most 170, DDR-1213) is the regression gate for this.
- The snapshot rule is unchanged: `free_run` frees nothing while a snapshot
  exists. Snapshots (C2.3 item 3) will need shared-block accounting; that is
  their design, not P2's.

### 3.6 Load (mount and journal replay)

- Read the root. `'SFFL'`: load it as one leaf, as today. `'SFFI'`: descend,
  at most 4 levels.
- **Reject the whole tree** (load nothing; the free space leaks, bounded and
  safe) on: a bad magic below the root, a count above 254, a level that does
  not decrease by one, a child at 0 or at or above `next_free`, runs not
  strictly increasing or overlapping, a run past `next_free`, or an
  `first_start` that does not match its child's first run. Today's load
  skips a bad run and keeps the rest; P2 rejects the tree instead, because a
  multi-block tree with one bad block has no trustworthy rest.
- An old single-block list with a nonzero `sb->free_list_alt` (written by an
  older kernel) loads as a leaf. Its alternate block leaks once: P2 does not
  guess whether that block is in use.

### 3.7 Rollback (DDR-1171)

- A volume with 254 free runs or fewer has a one-leaf tree in today's format,
  and `free_list_alt` 0. An older kernel loads it and allocates its own
  alternate block.
- A volume with more runs has an index root. An older kernel rejects it on
  the magic (`sfs_freelist_load` checks `'SFFL'`), so it loads no free list:
  the space leaks on that kernel, and it never hands out a block that is in
  use.

### 3.8 P2 gate: `sfs_selftest_ftree` (smoke-fs-sfs-rw, after xext)

On the scratch volume, through the real publish path (`alloc_run`,
`free_run`, `sfs_commit`, unmount and mount):

- **F1, more than 254 runs survive a remount.** Allocate 600 single blocks
  in a row, commit, free every other one, commit, unmount, mount. Sentinel
  `[sfs] ftree F1 runs=<n> reload=<n> leaves=<l> .`; passes when
  `runs >= 300`, `reload == runs` and `leaves >= 2`.
- **F2, coalescing.** Free the other 300, commit twice (so the freed runs
  are published and merged). Sentinel `[sfs] ftree F2 before=<a> after=<b> .`;
  passes when `a >= 290` and `b <= 8`. (`a` is below 300 when later commits
  take their tree blocks from the one-block holes, which best fit prefers;
  each such block can split the merged region, hence 8, not 1.)
- **F3, split.** On a fresh mount with one free run of 8 blocks at `s`,
  `alloc_run(1)` returns `s`, the remaining run is `(s+1, 7)`, and
  `next_free` does not move. Sentinel `[sfs] ftree F3 ok=1 .`.
- **F4, best fit.** Free runs of 16 blocks (lower start) and 1 block exist;
  `alloc_run(1)` takes the 1-block run. Sentinel `[sfs] ftree F4 ok=1 .`.
- **F5, crash after save.** With more than 254 runs published, save a new
  tree with `SFS_CRASH_AFTER_SAVE` after freeing more blocks (so its contents
  differ from the published tree), unmount without the superblock, mount:
  the published tree loads whole (`reload` equals the published count).
  Sentinel `[sfs] ftree F5 pub=<n> reload=<n> .`.
- **F6, the small tree stays in today's format.** After F2, the root block's
  first word is `'SFFL'` and `sb->free_list_alt` is 0. Sentinel
  `[sfs] ftree F6 ok=1 .`.
- `runs_leaked == 0` at the end, printed on F6's line.
- `main.c` prints `[sfs] ftree free tree OK` only when all six bits are set.
  The existing GC check (`grew` at most 170) must stay green.

### 3.9 P2 mutants (each must be red in CI on its own arm)

| Mutant | Change | Expected red |
|---|---|---|
| V40 | `sfs_pending_publish` drops runs above 254 (the old cap) | F1 (`reload` or `runs` short) |
| V41 | no coalescing in `sfs_pending_publish` | F2 |
| V42 | `alloc_run` exact fit only (today's rule) | F3 |
| V43 | `alloc_run` first fit (lowest start) | F4 |
| V44 | save writes the new tree over the published root block | F5 |
| V45 | save always writes an index root | F6 |

Vacuity, checked against today's code (P1 head) before writing the arms:

- F1, F2 and F3 fail on today's code: `free_runs[256]` and the 254-run save
  cap `runs`; nothing coalesces; exact fit bumps `next_free` for a one-block
  request against an 8-block run.
- F4, F5 and F6 pass on today's code. They are not proofs of new behaviour;
  they guard properties P2 could break (best fit must not become first fit;
  the published tree must survive a crash; a small tree must stay in today's
  format). F4 puts the 16-block run at the lower start, so first fit is
  visibly wrong. Their mutants V43, V44 and V45 show each can go red.

### 3.10 Existing checks that depend on where blocks land

P2 changes placement (coalescing and best fit), and some existing checks
assume today's placement. Each must still pass **unchanged**; P2 does not
edit an existing assertion.

- **I10, I10b, I10c** (`sfs_selftest_journal`, DDR-1213 P2a.2/P2a.3): the
  setup `st_reuse_setup` asserts that a 16-block write `B` inside a
  transaction starts exactly at the run `C`'s unlink freed (`*b0 == c0`).
  With coalescing, `C`'s 16 blocks can merge with a neighbour (its inode
  block, or a B+ tree block freed in the same commit), and best fit then
  splits the merged run from its front, which can start before `c0`.
- **The free-space GC check** (`grew` at most 170).
- **I8, I9** use `st_listed` and `st_staged`, which test overlap with any
  run, so coalescing does not change them.

If P2's placement breaks I10's setup, the code does not change the
assertion: that would be loosening a gate, which is on the operator's stop
list. Instead P2 stops and the choice goes to #45, with the measured
placement (where `C`'s blocks and their neighbours landed). The code is run
against these checks locally before any push.

### 3.11 Not gated

- The rollback behaviour of §3.7 (no older kernel boots in CI against an
  index-root volume). Recorded, not verified.
- The cost of large trees beyond the 16 MiB test volume.

## 4. Limits and follow-ups

- Overflow records freed by unlink become tombstones; the tree never shrinks
  (the same as dirents today).
- A large file written in 4 KiB appends costs one 272-byte leaf slot per
  extent, about 7% metadata. Merging a new extent into the last one when it is
  raw and physically adjacent is a later optimisation, not part of P1.
- Mid-file overwrite stays `-ENOSYS` (append-only, DDR-1089).
- An older kernel booted on a volume with overflow extents (DDR-1171 rollback)
  reads such a file only up to its fourth extent. Unlinking it there leaks the
  overflow blocks and leaves their records. That kernel's `sfs_write` refuses
  the file (`-EFBIG`), so it cannot corrupt it.

## 5. Size

P1 adds the overflow paths and one boot self-test to `kernel.bin`; a few KiB
is a guess. The default build on the DDR-1216 P1 head (`b495443`) is
1,782,336 B locally, 118,208 B under the 1,900,544 B gate (local, not
verified in CI). The binding `LOCKDEP=1` size is not measured on that head;
P1 measures both on its own head.

P1 on `757d081` (local, not verified in CI): default 1,790,528 B; `LOCKDEP=1`
1,811,008 B, 89,536 B under the gate. P2 replaces two fixed 256-entry arrays
in `struct sfs_ctx` with pointers (which shrinks the context, not
`kernel.bin`) and adds the tree save, load and one self-test; it measures
both builds on its own head.
