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
  first commit that writes an overflow record. It is advisory (§2.10 C): a
  crash replay or an older kernel can clear it while records remain, so it
  records the volume's shape for tools and a later fsck only when set; this
  kernel never reads it. **No version bump:** `SFS_VERSION` stays 2, and an image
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
  not hidden. Not gated: X3 (§2.6) checks that every run of a 12-extent file is
  queued, and no gate fills the 256-run queue (corrected; CodeRabbit on #214).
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

### 2.10 Review fixes before merge (CodeRabbit on `578fa99`, Dec 18)

Nine findings, each traced against the code before any change.

**A. Extent fields are trusted from disk (major, security).** [Certain] `ext_copy` sizes its buffer from `logical_len` (`order_for(llen)`) but fills it with `block_count` blocks, and on the LZ4 path hands `comp_len` to `lz4_decompress` with no check against the `block_count` blocks it read. A record with `logical_len = 1, block_count = 2` writes a block past a one-page buffer. The finding names the overflow records (`xext_get`); the same function reads the **inline** extents, so the gap predates P1 and covers both. Fix, in `ext_copy` (one place, both paths): `logical_len > 0`; a raw extent has `block_count == ceil(logical_len / 4096)`; an LZ4 extent has `comp_len > 0` and `block_count == ceil(comp_len / 4096)`; `block_start >= 1` and `block_start + block_count <= total_blocks`. Anything else is a read error (`-1`, as a failed decompress already is). These are exactly the shapes `write_extent` produces, so no valid image changes behaviour. Not gated: no boot test mounts a crafted image (the same reason as DDR-1213 P5.4).

**B. A full volume (major).** [Certain] `alloc_run` moves `next_free` past `total_blocks` without a check, and `write_extent` and the B+ tree writes discard the device's refusal, so on a full volume `sfs_write` can report success and publish a root naming blocks never written. The defect predates P1 (the comment on `sfs_defer_reserve` says "SFS keeps no space account"; at the base, many small files reach it as surely as one file's appends do here). Fix, proportionate to this PR: before it allocates anything, `sfs_write` requires `total_blocks - next_free` to cover the data's raw block count plus the worst case of its metadata at the tree's current depth `d` (each of the write's two B+ tree inserts copies at most two nodes per level and may add a root: `2 * (2d + 1)`, plus the inode block and one level of growth), and returns `-ENOSPC` otherwise. The check is conservative: blocks on the in-memory free list are not counted, so a nearly full volume can refuse a write that would have fitted. Space accounting in `alloc_run` itself and propagating failed node writes stay with the operator's pending decision on B+ tree node writes (DDR-1216 P2.4 item 3). Not gated (no boot test fills an SFS volume).

**C. The feature bit after a replay (minor).** [Certain] §2.1 says `SFS_FEAT_XEXT` is "never cleared". A crash after the journal record and before the superblock write replays the journaled root (which holds the records) but checkpoints the old superblock's feature word, and an older kernel writes its own feature word. §2.1 is corrected: the bit is advisory. This kernel never reads it; readers use each inode's `xext_count`. A clear bit does not mean a volume has no overflow records.

**D. An older kernel's truncate (major, architecture).** [Certain] §4 covered an older kernel's read, write and unlink, not its truncate. An older kernel that truncates a file with overflow records keeps the inode bytes that are now `xext_count` and leaves the records. If this kernel then appends to the file, it numbers the new record after the stale ones and a later read can return discarded bytes. Fix: both sides of the agreement are checked before they are used. `sfs_write` on a file with `xext_count > 0` requires the last overflow record to end at the inode's `size` (`fpos + logical_len == size`), else `-EIO`. `sfs_read`, before it uses the overflow records, requires the first to start where the inline extents end, else `-EIO`. An older kernel's truncate to zero or to a prefix breaks both, so the file reads its inline bytes and refuses any append that needs an overflow record instead of mixing old and new bytes (an append that fits in the inline extents neither reads nor extends the stale records, and the read stops at the inline end). Repairing such a file (dropping the stale records) is left to a later fsck. Not gated: no gate boots an older kernel.

**E. A 32-bit wrap in the size of the copy buffer (security, CodeRabbit's follow-up on A).** [Certain] `order_for(uint32_t bytes)` computes `bytes + 4095` in 32 bits. A raw extent with `logical_len = 0xfffff001` and the matching `block_count = 1048576` passes A's shape checks when a crafted superblock claims that many `total_blocks`; the sum wraps to 0, `order_for` returns order 0, and the copy writes 4 GiB into one page. The LZ4 path's `ex.block_count * SFS_BLOCK_SIZE` wraps the same way, and so does `write_extent`'s `len + len / 16 + SFS_BLOCK_SIZE` for a `len` near 4 GiB. Fix: `order_for` takes a `uint64_t` and every caller computes its byte count in 64 bits. An order that large is above `PMM_MAX_ORDER` (11), so `pmm_alloc_pages` returns 0 and the read fails with `-1`, the same error as A; no valid image changes behaviour, because no extent `write_extent` makes needs more than an order-10 (4 MiB) buffer. The read error stays `-1` (A's contract, the same as a failed decompress); `sfs_read` already returns it to the VFS. Not gated, for A's reason: no boot test mounts a crafted image.

**F. A failed device read inside the copy (security, CodeRabbit's second follow-up on A).** [Certain] `sfs_mount` takes `total_blocks` from the superblock without comparing it with the device's `capacity_sectors`, so a crafted superblock lets an extent pass A's volume check and still lie past the end of the device. `ext_copy` reads through `rd_block`, which discards the device's result; a failed read leaves the buffer as `pmm_alloc_pages` returned it, and `pmm` does not zero, so the copy hands stale physical memory to the reader. Fix, in `ext_copy` (both paths): every block read goes through `rd_block_chk` (DDR-1213 P3.5), and a non-zero result frees the buffers and returns `-1`, A's error. This covers any failed read, not only one past the device. Not changed here, recorded as a follow-up: a mount-time check of `total_blocks` against the device size. It would bound every SFS read, not only this copy, and it decides whether such a volume mounts at all, so it belongs with the B+ tree node-read and node-write checks already put to the operator (DDR-1216 P2.4 item 3). Not gated (no crafted-image boot test).

**G. The append checked only one end of the records (major, CodeRabbit on `0d0c8ce`).** [Certain] D's write side checks that the last overflow record ends at `size`; it does not check that the first starts where the inline extents end. After an older kernel's truncate to zero, four inline appends can bring the inline end exactly to a stale record's end (five 4,096-byte extents, then four 5,120-byte ones: both reach 20,480). The append is then accepted, and the read side's check refuses the whole file. Fix: when an append needs an overflow record and `xext_count != 0`, `sfs_write` checks both ends, the same two conditions the read side uses: the first record's `fpos` equals the sum of the four inline `logical_len`s, and the last ends at `size`. Otherwise `-EIO`. A valid chain meets both, so it stays appendable. Not gated (no gate boots an older kernel).

**H. A zero-length extent before the read offset (minor, CodeRabbit on `0d0c8ce`).** [Certain] `ext_copy` returns 0 ("no overlap") before A's `logical_len == 0` check, so a zero-length extent at or before the offset is skipped instead of refused, and a file made only of one returns a short read. Fix: the length check moves above the overlap test. Not gated.

**I. Buffered appends bypassed B's space check (major, CodeRabbit on `aff7c94`).** [Certain] B refuses in `sfs_write`, but the VFS append buffer first asks `sfs_defer_reserve` whether SFS would accept the buffered writes now (`vfs.h`, DDR-1190 A3.17), and that callback checked only the extent count. On a nearly full volume the append was admitted and its length returned, and then every flush failed with `-ENOSPC` while the buffer stayed dirty, so `fsync`, truncate and unmount kept failing on it. Fix: `sfs_defer_reserve` applies B's rule to the whole pending set. With `w = nwrites + 1` writes (the unsent buffered segments plus the one being admitted), it requires `total_blocks - next_free` to cover `ceil((new_end - dev_end) / 4096) + w` data blocks (each segment rounds up on its own) plus `w` times one write's metadata at the current depth, and refuses with `-ENOSPC` otherwise. The VFS then sends the write to `sfs_write`, which returns its own `-ENOSPC` at once. `sfs_space_ok` takes the write count, and `sfs_write` passes 1, so its rule is unchanged. This is a check, not a reservation: SFS still keeps no space account, so other writes can use the space between admission and flush (recorded, as in B). Not gated (no boot test fills an SFS volume).

**Answered, not changed (CodeRabbit on `aff7c94`, minor).** (1) A rollback of the overflow insert and its allocations when the inode insert fails: that is a B+ tree write-failure path, and propagating and undoing failed node writes is the operator's pending decision (DDR-1216 P2.4 item 3). (2) Admission does not check the chain ends of a file already damaged by an older kernel's truncate: such an append is admitted and its flush returns `-EIO`, which is D's refusal arriving at writeback instead of at the call. It touches only files an older kernel has already damaged, which are not gated. (3) The sector-number wrap for a block number of at least 2^61 is the device-bound follow-up under F.

**Not changed: more than 256 freed runs (CodeRabbit on `0d0c8ce`).** Unlinking a file with more overflow records than `pending_runs` holds tombstones the records and leaks the runs that do not fit. That is the bounded-leak policy §2.4 records for P1 ("P2 removes it"). It is not gated: X3 checks that all 13 runs of a 12-extent file are queued and never fills the queue (an earlier draft of this paragraph said X3 measures the leak; it does not). P2's on-disk free tree removes both the 256-run queue and the 254-run list.

The six P1 mutants (V30 to V35) are one-line edits of code these fixes do not touch. Each is checked to apply unchanged to the new head before its CI result counts.

## 3. P2: the on-disk free tree (outline; its own amendment before code)

What P2 must deliver:

- Free space that is **never leaked** by a full list: no 254-run on-disk cap,
  no 256-run in-memory cap. Runs coalesce with their neighbours. Allocation
  can split a run (first-fit by size), not only take an exact fit.
- The free records commit with the same root as the metadata, so a crash
  never pairs a root with the wrong free set (the problem DDR-1213 P2a solved
  with two list blocks).

The hard part, to settle in the P2 amendment: changing the free tree
allocates tree nodes, which changes the free tree. The candidates are:

1. Free records in the main B+ tree under the fourth key type
   (`0xC000… | start`). One root covers everything. Node allocation inside a
   commit is served from an in-memory batch, and the tree takes the batch's
   inserts and removals once, at commit, from the high-water mark.
2. A separate free tree named by `free_extent_tree`, written copy-on-write
   and published in the same superblock write.

Snapshots (C2.3 item 3) will need shared-block accounting. P2 keeps today's
rule (no freeing while a snapshot exists) and records it.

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
  the file (`-EFBIG`). Its truncate leaves stale records behind; §2.10 D makes
  this kernel refuse to use them. Its mount-time orphan recovery needs no file
  operation at all: if this kernel unlinks a held overflow file and stops
  before the last close, the older kernel's next mount frees the inline runs
  and the inode block, then drops the orphan entry, so the overflow records
  and runs stay allocated with nothing left for this kernel to retry
  (CodeRabbit on `ade5913`, answered on #214). Free capacity is lost; no
  other file's data is exposed. No new feature bit can prevent it: the older
  kernel never reads `features` at mount (§1), so it would ignore the bit.
  Prevention needs a mechanism the older kernel or the boot path enforces
  (for example A/B rollback refusing an older slot on a volume with overflow
  records), which is an operator decision (CodeRabbit 4974929083 on #215).

## 5. Size

P1 adds the overflow paths and one boot self-test to `kernel.bin`; a few KiB
is a guess. The default build on the DDR-1216 P1 head (`b495443`) is
1,782,336 B locally, 118,208 B under the 1,900,544 B gate (local, not
verified in CI). The binding `LOCKDEP=1` size is not measured on that head;
P1 measures both on its own head.
