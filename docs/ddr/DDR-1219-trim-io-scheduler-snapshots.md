# DDR-1219: C2.3 item 4, TRIM, I/O scheduler and snapshots

Status: DESIGN (before any code). Checklist: C2.3, "snapshots (copy-on-write), TRIM, I/O scheduler".
Date: 2026-12-20. QEMU (TCG) only, not verified on real hardware.

Claims are tagged [Certain] (measured or read in the tree), [Likely] or [Guessing].

## 1. What exists

- **Snapshots (SFS, slice 4h).** [Certain] `kernel/fs/sfs/sfs.c` `sfs_snapshot` captures the current B+ tree root into the superblock's `snapshots[16]`, and `sfs_open_version` opens a file read-only through a retained root. The only caller is the destructive kernel self-test `sfs_selftest_snapshot` (`kernel/main.c`). No system call creates, lists or opens a snapshot.
- **Snapshots stop all block reuse.** [Certain] `free_run` (`sfs.c:218`) refuses to queue a freed run while `snapshot_count != 0`, because any retained root may still reference the block. Freed space leaks until no snapshot exists. Deleting a snapshot and reclaiming only its blocks needs a reachability sweep feeding the free list, which is the free tree's work (DDR-1217 P2), parked on #45 7824376760.
- **TRIM.** [Certain] No driver sends a discard: `kernel/drivers/blk/virtio_blk.c` knows request types IN, OUT and FLUSH only, and `struct blk_device` has `read`, `write` and `flush`.
- **I/O scheduling.** [Certain] virtio-blk runs `VBLK_NREQ` request slots concurrently. When all are busy, a submitter sleeps on a FIFO (`slot_head`/`slot_tail`, DDR-878) and is woken in arrival order. There is no priority, class or deadline ordering anywhere on the block path.

## 2. Order and split (the safest of the choices)

| Part | What | Depends on |
|---|---|---|
| P1 | TRIM: virtio-blk discard, `blk_discard`, an explicit `SYS_FSTRIM` on SFS | nothing |
| P2 | I/O scheduler: class-ordered slot wait list with aging | nothing |
| P3 | Snapshot interface: create, list, open read-only by id | nothing |
| P4 | Snapshot deletion and space reclaim | DDR-1217 P2 (operator, #45 7824376760) |

P1 to P3 go in that order, one PR each, each with its own amendment (gate arms, mutants, vacuity) written before its code. P4 waits for the operator's answer on the free tree. This is a dependency, not a scope change: the checklist item stays one item and is ticked only when P4 is done too.

**Why TRIM is explicit, not on every free.** Discarding a run the moment `free_run` queues it would discard blocks that the last committed tree still references. SFS frees a run "until the commit" (`sfs.c:1578`): if the system stops before the commit, the replayed tree points at the discarded, now-zero blocks. An explicit trim that runs only after a commit and a device flush has no such window. It is also the smaller change: the write path is untouched. This is the safest choice of the two.

## 3. P1 design: TRIM

### 3.1 Driver

- Negotiate `VIRTIO_BLK_F_DISCARD` (feature bit 13). Read `max_discard_sectors` (config offset 36), `max_discard_seg` (40) and `discard_sector_alignment` (44) (virtio 1.1 §5.2.4).
- Request type `VIRTIO_BLK_T_DISCARD` (11): header, one 16-byte segment `{ u64 sector; u32 num_sectors; u32 flags = 0 }`, status byte. One segment per request; a range longer than `max_discard_sectors` is split.
- `struct blk_device` gains an optional `discard(bd, lba, count)` op. `blk_discard(dev, lba, count)` returns `-ENOSYS` when the op is absent or the feature was not negotiated, never 0. A partition device adds its start, as `read` and `write` do (`blk_part.c`).
- Discard is advisory: a device may ignore it. Nothing reads discarded blocks expecting zeros.

### 3.2 `SYS_FSTRIM` (137)

- `(mount_path) -> trimmed sectors (>= 0) | -errno`. Requires `CAP_FS_WRITE`; a rollback task gets `-EPERM` (DDR-1171). 137 is the next free number on the stack: [Certain] `origin/dev/phase1` ends at 135 (`SYS_FCHMOD`), and P3b (`c23-ext4w-p3b`) takes 136 (`SYS_MKDIR`). Re-verified against `kernel/syscall/syscall.h` on the base at code time.
- The VFS gains an optional `trim(ctx)` op. A filesystem without it answers `-ENOSYS`: ext4, FAT32 and pdrive in P1.
- **SFS `trim`**, all under the mount lock, so no allocation can reuse a run while it is being discarded:
  1. commit the open transaction and `blk_flush` the device, so every run on the free list is free in the durable tree;
  2. `blk_discard` each run on the in-memory free list;
  3. return the sum of discarded sectors.
- Runs that `free_run` leaked (list full, or a snapshot present) are not on the list and are not trimmed. Recorded, not gated.

### 3.3 Gate: `smoke-trim` (new), arms T1 to T3

The SFS drive in this gate gets `discard=unmap` on its `-drive` line. That is a gate harness line in the Makefile, not a workflow change.

| Arm | Where | Line or check | What it shows |
|---|---|---|---|
| T1 | guest | `PRADYOS_TRIM_T1 r=<sectors> ok=1` with `r >= 2048` | after writing a 1 MiB file `/sfs/TRIM.BIN` and unlinking it, `SYS_FSTRIM("/sfs")` reports at least 1 MiB trimmed |
| T2 | guest | `PRADYOS_TRIM_T2 keep=ok` | a second file `/sfs/KEEP.BIN` (64 KiB, a known pattern) written before the trim reads back byte-exact after it |
| T3 | host | allocated 512-byte blocks of the SFS image file (`stat -c %b`) after the boot, minus before the boot, is below 2048 | the freed megabyte really left the host file: the discards reached the device at the right offsets |

[Certain] Measured with QEMU 8.2.2 on an ext4 host: after writing 8 MiB into a 16 MiB sparse raw image, `stat -c %b` was 16384; after a 4 MiB discard, 8192. [Likely] The CI runner's filesystem also punches holes on discard; T3 is checked first on a correct-code CI run, and if the runner's filesystem does not punch holes the arm is redesigned before merge, never relaxed.

### 3.4 Mutants (P1), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| X1 | the driver does not negotiate `VIRTIO_BLK_F_DISCARD` | T1 (`r=-38`) |
| X2 | SFS `trim` skips the free list and returns 0 | T1 (`r=0`) |
| X3 | the partition device drops its start offset on discard | T2 (`KEEP.BIN` overwritten by zeros) |
| X4 | the driver completes a discard without queueing it | T3 (no hole) |

[Guessing] X3 lands on T2 only if `KEEP.BIN` sits within the first megabyte's worth of offset below the freed range; the code commit's vacuity check measures where SFS places it, and the layout is pinned before the mutant is run.

### 3.5 Vacuity, written before the code

On today's tree `SYS_FSTRIM` is not registered: T1 prints `r=-38` and fails; T2's line is not printed; T3 sees the full megabyte still allocated. Every arm is red on the unfixed tree. The gate image must have `snapshot_count == 0` (else `free_run` leaks every run and T1 sees 0); checked on the image at code time and asserted in the guest (`PRADYOS_TRIM_T0 snaps=0`).

### 3.6 Size and not gated

- Size: [Guessing] about 2 KiB of `kernel.bin`. The binding build has 44,480 B of headroom (`LOCKDEP=1`, run 50557166518).
- Not gated: splitting at `max_discard_sectors` (QEMU reports a large maximum); `discard_sector_alignment`; NVMe and AHCI discard (not implemented, `-ENOSYS`); leaked runs.

## 4. P2 outline: I/O scheduler

The slot wait list becomes ordered by the waiter's scheduling class (DDR-1188: real-time before normal before idle), FIFO within a class, with aging: a waiter passed over for more than a fixed number of grants is promoted, so idle-class I/O cannot starve. Its gate must be deterministic under TCG: a probe that forces one free slot and records the grant order of queued waiters of known classes, rather than a timing measurement. Arms, mutants and vacuity go in Amendment 1, before P2's code.

## 5. P3 outline: snapshot interface

`SYS_SNAPSHOT(mount_path, op, arg)`: create (returns the id), list (ids into a user buffer), and open read-only by id (through `sfs_open_version`). Writes through a snapshot handle stay `-EROFS`. The 16-root limit returns `-ENOSPC`. Deletion is P4. Arms, mutants and vacuity go in Amendment 2, before P3's code.

## 6. Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened; P1 adds one gate and one `-drive` option in that gate's own Makefile target. One system call is added in P1 (137). No on-disk format change in P1 or P2; P3 uses the existing superblock snapshot table. No V1 scope or checklist-order change: P4's dependency on DDR-1217 P2 is recorded, not worked around.

QEMU (TCG) only, not verified on real hardware.
