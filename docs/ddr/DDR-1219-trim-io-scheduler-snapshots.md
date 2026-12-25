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
- **`vfs_trim` follows DDR-1220** (merged in #230 while P1 was stacked). It loads the mount's driver table once, with `mnt_fs`. It answers `-ENODEV` when there is no table and `-ENOSYS` when the table has no `trim`. It takes the lock with `mnt_lock_same`, which gives `-EIO` if the mount was unmounted or replaced in between. It then calls the `trim` it checked. The first P1 code read `m->fs->trim` before the lock, so an unmount between `mnt_get` and the read dereferenced a cleared table. [Certain] Found by reading the code while merging `dev/phase1` into `c23-trim-p1`; there is no failing artefact. Not gated: the window needs an unmount to land between two loads, which no gate can schedule (DDR-1220 gives the same reason for its own sites).
- **SFS `trim`**, all under the mount lock, so no allocation can reuse a run while it is being discarded:
  1. if a transaction is open, return `-EBUSY` without committing it (the caller finishes the transaction and retries). Otherwise publish a commit and `blk_flush` the device, so every run on the free list is free in the durable tree;
  2. `blk_discard` each run on the in-memory free list;
  3. return the sum of discarded sectors.
- Runs that `free_run` leaked (list full, or a snapshot present) are not on the list and are not trimmed. Recorded, not gated.

### 3.3 Gate: `smoke-trim` (new), arms T0 to T3, two boots

**Which disk.** [Certain] The `/sfs` disk (blk2) is reformatted on every boot (`kernel/main.c:4093`, after the destructive journal and snapshot self-tests), so it cannot carry a file into a second boot. The gate uses the persistent host-made SFS disk instead, mounted at `/persist` (the `QEMU_SFS2` slot, DDR-1213 P4.1), with an image of its own:

- the host makes `build/trim_sfs.img` with `mkfs.sfs --blocks 4096` (16 MiB), then `fallocate`s it to full allocation;
- `boot_test.sh` gains `QEMU_SFS2_IMG` (another image for the `QEMU_SFS2` slot, as `QEMU_EXT4_IMG` does for ext4; a named image that does not exist is an error) and `QEMU_SFS2_DISCARD=1` (adds `discard=unmap` to that `-drive` only). Every other gate's command line is unchanged.

[Certain] Measured with QEMU 8.2.2's `qemu-io` on an ext4 host: a fresh 16 MiB `mkfs.sfs` image has 32 allocated 512-byte blocks (`stat -c %b`); after `fallocate`, 32768; after a 1 MiB discard, 30720, a drop of exactly 2048.

**Boot 1** (`QEMU_PROBES=trim1`): the guest writes and fsyncs `/persist/KEEP.BIN` (64 KiB, a known pattern), writes and fsyncs `/persist/TRIM.BIN` (512 KiB), unlinks `TRIM.BIN`, then calls `SYS_FSTRIM("/persist")`.
**Measured before the code commit, and the two corrections they forced.**
- [Certain] With a 1 MiB `TRIM.BIN` the trim reported `runs=253 sectors=2024` (T1 `r=2024 ok=0`); with 512 KiB, `runs=125 sectors=1000`. Both are exactly 3 blocks short of the file. An earlier draft of this section blamed the free list's 256-run cap; that was wrong (253 is under the cap), and is withdrawn.
- [Certain] With a temporary trace of free-run reuse added to `alloc_run` (never committed), the same build found all 128 runs (`r=1024`) and no run was reused after the unlink: the shortfall depends on timing, not on the allocator.
- [Likely] The mechanism: SFS defers buffered writes (DDR-1190 A3.17, `defer_reserve`). When the probe unlinked `TRIM.BIN`, its last pages could still be unallocated in the page cache, so fewer blocks were freed than the file's length. The kernel was right; the probe's assumption was wrong. **Correction 1:** the probe calls `SYS_FSYNC` on each file before closing it. With it, two consecutive runs both printed `runs=129 sectors=1032` (128 file blocks and one metadata run) and passed T0 to T3.
- [Certain] In both runs the host saw a drop of exactly 1024 against 1032 trimmed: one trimmed block was reused by an allocation after the trim, which is legal. **Correction 2:** T3 requires a drop of at least 896 (seven-eighths of the file), not 1024, so a correct kernel that reuses a few trimmed blocks afterwards is not red. 896 is far from X4's 0. T1 still requires 1024: the trim itself must account for every freed block of the file.
- The file stays 512 KiB: 1 MiB would be 256 one-block runs plus metadata runs, past the free list's 256 entries (§3.6).

**Boot 2** (`QEMU_PROBES=trim2`), same image: the guest reads `KEEP.BIN`. The page cache starts empty, so the bytes come from the disk.

| Arm | Where | Line or check | What it shows |
|---|---|---|---|
| T0 | kernel, boot 1 | `[sfs] trim T0 snaps=0 runs=` (printed by SFS `trim`) | the volume holds no snapshot, so `free_run` queued the freed runs (§1) |
| T1 | guest, boot 1 | `PRADYOS_TRIM_T1 r=<n> ok=1 .`, `ok=1` iff `r >= 1024` | the freed 512 KiB was discarded, as the kernel reports it |
| T2 | guest, boot 2 | `PRADYOS_TRIM_T2 keep=ok .` | the volume mounts and `KEEP.BIN` is byte-exact after the trim. It does not check every live block: a zeroed free-list block, for example, is dropped at mount without failing T2 |
| T3 | host, after boot 1 | `stat -c %b` before boot 1 minus after boot 1 is at least 896 | the discards reached the host file: the device saw them, not only the kernel's counter |

[Likely] The CI runner's filesystem punches holes on discard as this container's ext4 does. T3 is checked on the first correct-code CI run. If the runner's filesystem does not punch holes, the arm is redesigned before merge, never relaxed.

### 3.4 Mutants (P1), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| X1 | the driver does not negotiate `VIRTIO_BLK_F_DISCARD` | T1 (`r=-38`) |
| X2 | SFS `trim` skips the free list and returns 0 | T1 (`r=0`) |
| X3 | the driver writes 0 in the discard segment's `sector` field | T2 (the discard lands on the volume's first megabyte: the superblock and early blocks; boot 2 cannot mount or read `KEEP.BIN`) |
| X4 | the driver completes a discard without queueing it to the device | T3 (no hole; T1 still reports at least 1024) |

**The arms are judged in the order T1, T2, T3.** T3 is measured right after boot 1 and judged after boot 2. Under X3 every run's discard starts at sector 0, so the runs' ranges overlap and may punch fewer than 896 sectors: T3 can fail too, but T2 is judged first. X4 leaves the disk untouched, so T1 and T2 pass and T3 is the first red arm. X2 also leaves T3 short, but T1 is judged first. Each mutant's first red arm is its own.

### 3.5 Vacuity, written before the code

On today's tree `SYS_FSTRIM` is not registered: T1 prints `r=-38` and fails (`ok=0`); T0's line is never printed (SFS has no `trim`); T3 sees no drop; T2 passes, as it must (it guards the data, not the trim). `QEMU_SFS2_IMG` and `QEMU_SFS2_DISCARD` do not exist yet, so the gate cannot start on today's harness.

### 3.6 Size and not gated

- Size: [Guessing] about 2 KiB of `kernel.bin`. The binding build has 44,480 B of headroom (`LOCKDEP=1`, run 50557166518).
- **Limit:** runs past the free list's 256 entries leak and are not trimmed. Not a defect of P1; DDR-1217 P2 removes the cap.
- Not gated: discard on `/sfs` (blk2, reformatted every boot, §3.3); splitting at `max_discard_sectors` (QEMU reports a large maximum); `discard_sector_alignment` (§3.7); NVMe and AHCI discard (not implemented, `-ENOSYS`); leaked runs.

### 3.7 Codex on #238 (review 6438766243, P2): honour `discard_sector_alignment`

**Finding.** [Certain] §3.1 says the driver reads `discard_sector_alignment` (config offset 44), but the P1 code reads only `max_discard_sectors` (offset 36). `vblk_discard` sends every range as given and splits it at the maximum, so a device that advertises an alignment larger than SFS's 8-sector block can get a discard whose start or length is not a multiple of it. The virtio spec gives the field so the driver can split on it (virtio 1.1 §5.2.4); a device may reject a misaligned discard, and `sfs_trim` stops at the first error, so the runs after it are not trimmed. Found by reading the code against §3.1; there is no failing artefact. QEMU's default alignment divides SFS's 4 KiB blocks, which is why `smoke-trim` passes.

**Change (the safest of the choices: discard less, never more).**
1. At probe, read offset 44; 0 means no constraint (alignment 1). Round `max_discard` down to a multiple of the alignment; if that leaves 0, the device cannot take one aligned piece and discard is turned off (`has_discard = 0`, so `blk_discard` answers `-ENOSYS`).
2. `vblk_discard` discards only the aligned interior of `[lba, lba + count)`: the start is rounded up and the end down to the alignment. A range with no aligned interior sends nothing. Discard is advisory (§3.1), so leaving the unaligned edges in place is legal; sending a misaligned range is not.
3. The `discard` op returns the sectors it sent (`>= 0`) or a negative errno, as a `long` (a `u32` count does not fit an `int`). `blk_discard` and the partition op pass it through, and `sfs_trim` adds what each call returns, not what it asked for, so `SYS_FSTRIM`'s count is the sectors actually sent (§3.2 item 3).

**Gate.** Unchanged. Under QEMU's default alignment every SFS run is aligned, so T1 still reads `r=1032` (all of it sent). Not gated: the clipping itself (no gate attaches a device with a large `discard_granularity`) and the turn-off in item 1. **Vacuity:** a gate arm for the clip would need a second `smoke-trim` device configuration; not added in P1.

### 3.8 CodeRabbit on #238 (review 6472991662, Major): a run whose discard failed must not be reused

**Finding.** [Certain] from the code at `b905599`: `submit()` returns `-EIO` after a 500-tick wait while the request is still queued to the device (`kernel/drivers/blk/virtio_blk.c`, the completion-wait timeout). `sfs_trim` then returns the error and leaves the run on `free_runs`. A later write can take that run by exact fit (`alloc_run`), and virtio lets a device complete requests out of order (virtio 1.1 §5.2), so the stale discard can zero the new data. Found by the review; there is no failing artefact.

**Change (the safest of the choices: leak, never reuse).** When a run's discard returns an error, `sfs_trim` removes that whole run from `free_runs` before it returns the error. The run is leaked, which SFS already treats as safe (§3.2). This is done for every error, not only a timeout: `discard` does not say which one it was. A device that fails every discard loses one run per `SYS_FSTRIM` call, and each such call reports the error.

**The free list on disk (CodeRabbit's reply 5027574141).** [Certain] `sfs_umount` saves nothing, so after the change above the published list on disk still names the run, and a remount in the same boot would load it back. Nothing can reach that today: there is no unmount system call, and `vfs_unmount` is called only by the installer, on the partition it has just formatted, and by boot self-tests. It costs one line to close, so it is closed: after dropping the run, `sfs_trim` publishes a commit, which saves the list without it. It then returns the discard's error, whatever the commit returned. If the commit fails too, the mount is marked failed, as after any failed commit, and refuses later writes; a remount after that could still read the old list. A new boot resets the device, so the request cannot outlive it.

**Gate: arm T4, in `smoke-fs-sfs-rw`.** The first version of this section said no gate can test this, because QEMU cannot be made to hold a discard. That was wrong: CodeRabbit pointed out that a fake `discard` op tests the error path. A boot self-test on the scratch disk, `sfs_selftest_trimfail`:
1. formats and mounts, writes a 64 KiB file (one 16-block run) and unlinks it, so the run is on the free list;
2. replaces the device's `discard` op with one that returns `-EIO` for that run and reports success for any other, calls `sfs_trim`, and restores the op;
3. checks the run in memory, unmounts without a commit, mounts again and checks the list loaded from disk.

| Line | What it shows |
|---|---|
| `[sfs] trimfail set=1 eio=1 mem=1 disk=1 keep=1 .` | `set`: the run was on the free list before the trim. `eio`: the trim returned the error. `mem`, `disk`: the run is on neither list after it. `keep`: the file's freed inode block is still on the list loaded from disk, so the trim dropped one run, not the list |

| Mutant | Change | Target arm |
|---|---|---|
| X5 | the failed run is not dropped | T4 (`mem=0`) |
| X6 | no commit after the drop | T4 (`mem=1 disk=0`) |

**Vacuity:** on the tree before this section (`b905599`) the run stays on both lists, so T4 prints `mem=0 disk=0` and fails. On `35d928c`, which drops the run but does not commit, it prints `mem=1 disk=0` and fails.

**Not gated:** a real device that completes a timed-out discard after the run is reused, and the failure of the commit after the drop.

**Recorded after review on #238 and #240 (not fixed here):**
- **A limit nothing reaches today.** If an unmount system call is ever added, this double failure must be closed first: the discard fails, the commit after it fails, and the volume is mounted again in the same boot, which reads the old list.
- **Fixed by DDR-1223 (#241, `007affc`): one SFS disk could be mounted more than once, and the mounts did not share allocator state.** The rest of this item describes the code before that fix. [Certain] from the code at `0abfac1`: `vfs_mount` does not check whether the device is already mounted, and boot (`kernel/main.c`) mounts up to three times by disk number.
  - The default root is the first disk that mounts; `ext4_mnt` is the fourth disk; `/persist` is the last disk, if it starts with the SFS magic.
  - If the last disk holds SFS and is also the first disk that mounts, user programs write through `/` while a sovereign caller can write or trim through `/persist`. Each context has its own free list, so either one can allocate over the other's data, and a trim on `/persist` can discard blocks that `/` has just written.
  - If the fourth disk is also the last one, `ext4_mnt` is another context on it. Nothing writes through that one.
  - A disk that `install.c` wrote and the live ISO do not reach this on their own: their last disk is a blank RAM disk. No gate boots the bad layout. Found by the review; there is no failing artefact.
  - The fix needs its own design record. It goes in before the audit log (DDR-1221), which makes the kernel itself write to `/persist`.

## 4. P2 outline: I/O scheduler

The slot wait list becomes ordered by the waiter's scheduling class (DDR-1188: real-time before normal before idle), FIFO within a class, with aging: a waiter passed over for more than a fixed number of grants is promoted, so idle-class I/O cannot starve. Its gate must be deterministic under TCG: a probe that forces one free slot and records the grant order of queued waiters of known classes, rather than a timing measurement. Arms, mutants and vacuity go in Amendment 1, before P2's code. Amendment 1 is §7, and corrects this outline's class list.

## 5. P3 outline: snapshot interface

`SYS_SNAPSHOT(mount_path, op, arg)`: create (returns the id), list (ids into a user buffer), and open read-only by id (through `sfs_open_version`). Writes through a snapshot handle stay `-EROFS`. The 16-root limit returns `-ENOSPC`. Deletion is P4. Arms, mutants and vacuity go in Amendment 2, before P3's code. Amendment 2 is §8; a write to a snapshot fd is `-EBADF` (the fd is read-only), not `-EROFS`.

## 6. Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened; P1 adds one gate, and two opt-in `boot_test.sh` variables (`QEMU_SFS2_IMG`, `QEMU_SFS2_DISCARD`) that no existing gate sets. One system call is added in P1 (137). No on-disk format change in P1 or P2; P3 uses the existing superblock snapshot table. No V1 scope or checklist-order change: P4's dependency on DDR-1217 P2 is recorded, not worked around.

QEMU (TCG) only, not verified on real hardware.

## 7. Amendment 1 (before P2 code): the I/O scheduler

[Certain] from the code at `1aaa2ee` (`kernel/drivers/blk/virtio_blk.c`, `kernel/proc/sched.c`, `kernel/proc/sched.h`) unless marked.

### 7.1 What exists

- A virtio-blk unit has 8 request slots (`VBLK_NREQ`). A submitter that finds none free joins the unit's slot wait list (`slot_head`/`slot_tail`, linked through `tcb.blk_wait_next`, DDR-878) at the tail and blocks for at most 500 ticks.
- Every path that frees a slot calls `slot_wake_one`, which pops the **head**: the list is strictly FIFO. The woken thread re-scans the slots; if another CPU took the freed slot first, it joins the tail again (a spurious wake is safe, DDR-878).
- **Correction to §4.** The outline says "real-time before normal before idle". DDR-1188 has no idle class. Its classes are `SCHED_OTHER`, `SCHED_FIFO`, `SCHED_RR` and `SCHED_DEADLINE`, and the scheduler's own order is `sched_eff_prio`: 100 for deadline, 1 to 99 for real-time, 0 for normal, raised by kmutex inheritance. P2 orders by that key. Aging then protects normal-class waiters from a stream of real-time ones.

### 7.2 Design

1. **The list stays in arrival order; only the pick changes.** Enqueue still appends at the tail. `slot_wake_one` walks the list (under `compl_lock`, as now) and pops one waiter by this rule:
   - (a) **aged first:** a waiter that has seen `IOS_AGE` (4) or more grants since it first joined is picked before any other; among the aged, the oldest ticket goes first;
   - (b) otherwise the highest `sched_eff_prio`, read at the pick;
   - (c) ties go to the oldest ticket, which is FIFO within a class.
2. **Two new `tcb` fields.** They are appended after `fork_snap` and before the `LOCKDEP` block, so no pinned offset moves. Each is initialised to 0 in `sched_create_state` (`kmalloc` does not zero).
   - `blk_wait_tkt`: the unit's ticket counter (`v->ios_tkt++`) when the thread first joined, used by rules (a) and (c).
   - `blk_wait_g0`: the unit's grant counter (`v->ios_grants`) when it first joined. `slot_wake_one` adds 1 to `ios_grants` for every pop.
3. **A spurious-wake re-queue keeps both fields.** `submit()` takes a ticket only on its first wait in a call. A thread that lost the freed slot to another CPU goes back on the list keeping its place in line and its age. Without this, a normal waiter could be pushed back each time it loses a race, and aging would bound nothing.
4. **Starvation bound.** At most `IOS_AGE` grants go to waiters that are not aged while a waiter is not yet aged. After that, only aged waiters with older tickets go ahead of it.
5. **Cost.** The pick walks the list, which holds one entry per blocked submitter on that unit. It runs under `compl_lock`, as the head pop does today.
6. **Not changed:** a submitter that finds a free slot takes it without joining the list, as today. `blk_slot_unlink` (DDR-1156 §3) is unchanged.

### 7.3 Gate: `smoke-blkslot` gains probe `iosched`, arms I0 to I2

The same boot as today (`QEMU_PROBES=blkslotwait,iosched`, the blank scratch disk) runs `vblk_iosched_selftest()` after `vblk_slotwait_selftest()`. It uses the real `submit()` path; only the occupied slots are a fixture, as in DDR-1156 §4.

**Method.** For each arm:
1. All 8 slots of the scratch unit are taken as fixtures.
2. Waiter threads are created one at a time. The test creates the next one only after the list holds the previous one, so the arrival order is fixed.
3. Each waiter sets its class, then reads sector 0 through `submit()`.
4. One fixture slot is freed and `slot_wake_one` is called once. Each woken waiter takes that slot, reads sector 0 from the scratch disk, and frees the slot when the read completes. That free wakes the next waiter, so one slot serves every waiter in turn.
5. While the probe runs, `slot_wake_one` records each popped `tcb` in a trace. The probe prints the arrival index of each grant, in grant order.
6. The test frees the fixtures and checks that the list is empty.

**How a probe thread gets a class.** The probe plays init, as the arm-P launcher does (`kernel/main.c`, DDR-1188 A4 S3).
- It calls `sched_grant(t, CAP_SCHED_RT)` on each real-time waiter before releasing it. The waiter then calls `sched_setsched_self(SCHED_FIFO, p, 0, 0)` before it submits.
- [Certain] Every thread made by `sched_create` has its own capability table (`sched_create_state`), and `sched_grant` refuses only agents and a missing table.
- A waiter whose grant or class change fails is traced as `9` in place of its index, so the arm goes red instead of passing on the wrong order.

In the table, `O` is a normal-class waiter and `Rn` is real-time at priority n, listed in arrival order (index 0 first).

| Arm | Arrival order | Line | What it shows |
|---|---|---|---|
| I1 | O, O, O | `PRADYOS_IOS_I1 order=0,1,2 .` | FIFO within a class |
| I0 | O, R10, O, R20, R10 | `PRADYOS_IOS_I0 order=3,1,4,0,2 .` | R20 before both R10, both R10 before both O |
| I2 | O, R10, R10, R10, R10, R10 | `PRADYOS_IOS_I2 order=1,2,3,4,0,5 .` | aging: after 4 grants pass it, the normal waiter goes before the fifth real-time one |
| — | — | `PRADYOS_IOS clean=1 err=0 .` | the list is empty after every arm, and every waiter's read finished and returned 0 |

The lines go in `EXTRA_SENTINEL` in the order I1, I0, I2, then `clean`. Each is built with `kline` and printed in one `kline_emit` (DDR-1055), so another thread, on this CPU or another, cannot split a required line. [Certain] The P2 code up to `6f7edae` used several `kputs` calls; found by re-reading the diff before the PR opened, with no failing artefact. `PRADYOS_IOS FAIL` is forbidden. The gate's existing arms (`clean`, `notblocked`, `t9`, arm B) are unchanged.

**Read results (PR #244 review, before the fix).** The last line was `tmo=`, and it counted only `-EIO`, the slot-wait and completion timeouts. [Certain] `submit()` also returns `-1` when `virtq_add` fails and when the device reports an error. Both paths free the slot and wake the next waiter, so the grant order stays right and the gate would pass with every read failed. The line is now `err=`, the number of waiters whose read returned anything but 0 or did not finish. This is a stricter check. No failing run showed it; it was found by review.

**Cleanup after a failed read (second PR #244 review, before the fix).** [Certain] from the code, on `46216cb`:

1. When a read times out, `submit()` keeps its slot (`used` and `orphan` stay 1), because the device still owns the slot's header, status byte and bounce buffer (DDR-1208 D2). The probe's cleanup cleared `used` on all 8 slots without looking at `orphan`. The next arm's first reader would then reuse memory the device can still write, and the late completion would free that slot under it.
2. A reader that had not finished by the arm's deadline kept its entry in the probe's table, which the next arm fills again.
3. A real-time reader kept its class. A kernel thread that returns is never reaped, so each one stays counted in `g_rt_threads`, and every later timer tick takes the real-time path.
4. The trace recorded grants on every disk, not only on the probe's.

The gate is already red in cases 1 and 2 (`err=` is not 0), so they do not hide a failure; they damage the rest of that boot. Case 4 could make a good run red.

The probe now takes the 8 slots only if none is in use or orphaned, and otherwise the arm does not run. During an arm only slot 0 carries real requests, so the cleanup frees slots 1 to 7 and leaves slot 0 to its last reader, or to the late completion. A reader that was woken before the cleanup but has not run yet can still take one of the freed slots, as any request can.

No further arm runs after either of these:

- **An arm that could not start.** Its own line is missing, and `err=` is not 0.
- **An arm with a reader that has not finished.** Its own line is printed, and the lines of the later arms are missing. `err=` counts that reader. A reader that was refused its real-time class is the exception: it shows as `9` in the arm's order instead.

The probe looks at the readers of an arm twice: when it prints the arm's line, and again at the end. A reader that finishes between the two is counted in `err=`, and the next arm does run.

The probe needs a disk of its own (`QEMU_BLKSCRATCH=1`), as DDR-1156's does. That variable attaches the disk only if `build/blkslot.img` exists, so run the probe with `make smoke-blkslot`, which makes the image and sets the variables. On a disk in use it would drop other waiters from the list.

A real-time reader returns to `SCHED_OTHER` before it reports that it is done. `slot_wake_one` records a grant only for the probe's disk.

Measured in local boots with the first read of arm I1 held back by hand until it timed out (the change that does this is not in the tree, and CI does not run it):

| | probe at `46216cb` | probe with this fix |
|---|---|---|
| a slot the device still owned was claimed | yes, once | no |
| arm I0 | `order=3,1,4,4,0,2` (reader 4 granted twice) | not run |
| last line | `err=3` | `err=4` |

Real-time threads left after the probe: 8 at `46216cb`; 0 with the fix, in a boot without the stall where all three arms ran.

### 7.4 Mutants (P2), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| IO1 | the pick ignores priority (rule b removed) | I0 (`order=0,1,2,3,4`) |
| IO2 | ties go to the newest ticket (rule c reversed) | I1 (`order=2,1,0`) |
| IO3 | aging removed (rule a) | I2 (`order=1,2,3,4,5,0`) |
| IO4 | the probe's waiters read a sector past the end of the disk, so the device fails each read | last line (`err=14`) |

- IO1 leaves I1 green, because all three waiters there are normal class.
- IO2 also reddens I0, where the two R10 waiters swap, and I2 (`order=5,4,3,2,1,0` in CI). I1 is listed first, so I1 is its first red arm.
- IO3 leaves I1 and I0 green: no waiter is aged while a higher-priority one remains.
- IO4 leaves I1, I0 and I2 green, because a failed read still frees its slot in order. It changes the probe, not the scheduler: it shows that the result check can fail. With the old `tmo=` line it would pass.

### 7.5 Vacuity, written before the code

On today's tree (strict FIFO), with the probe and its trace added but `slot_wake_one` unchanged:
- I0 prints `order=0,1,2,3,4` and fails;
- I2 prints `order=0,1,2,3,4,5` and fails;
- **I1 passes.** FIFO within a class is what today's code already does. I1 guards the new pick against breaking it, and IO2 shows I1 can fail.

### 7.6 Size and not gated

- Size: [Guessing] under 1 KiB of `kernel.bin` for the pick and the two fields, and about 1.5 KiB for the probe.
- Not gated:
  - The re-queue keeping its ticket and age (item 3). It needs another submitter to take the freed slot between the wake and the re-scan, a race no gate can force under TCG.
  - `SCHED_DEADLINE` and kmutex-inherited priority. Both reach the pick only through `sched_eff_prio`, which DDR-1188's gates cover.
  - A waiter whose priority changes while it waits: the pick reads the key when it picks.
  - NVMe and AHCI, which have no slot wait list.
  - The probe's cleanup after a timed-out or unfinished read, and its trace ignoring other disks. Each needs a device that stalls, or a second busy disk; the gate's own disks do neither.
- `IOS_AGE` is 4. It is a fixed constant, not a tunable.

### 7.7 Stop-list check

- No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change.
- No gate is loosened: `smoke-blkslot` gains three arms and one check, and its shard line and timeout are unchanged.
- No system call is added. Two `tcb` fields are appended, with initialisers.
- No on-disk format change. No V1 scope or checklist-order change.

QEMU (TCG) only, not verified on real hardware.

## 8. Amendment 2 (before P3 code): the snapshot interface

[Certain] from the code at `5c9aa6a` (P2's head) unless marked.

### 8.1 What exists

- SFS already has everything below the VFS:
  - `sfs_snapshot` captures `root_btree` into `snapshots[16]` and publishes the superblock. An unpublished snapshot is not kept (DDR-1213 P2a.2).
  - `sfs_open_version` builds a handle whose `dirent_clus` holds the snapshot root.
  - `sfs_read` reads through that root (`sfs.c:1187`). Every SFS write, truncate and unlink path refuses a handle with `dirent_clus != 0` (`-EPERM`).
  - `sfs_ident` folds `dirent_clus` into the page-cache key, so a file and its snapshot version never share cached pages (DDR-1178 A4.2).
- What is missing: no VFS op, no system call, and no way for a program to list snapshots.
- **Limit carried from SFS:** `sfs_open_version` looks the name up in the root directory only. `name_len_of` counts the whole remaining path, so a nested path such as `D/F` is hashed as one root name and is not found (`-ENOENT`). It never opens `D`.
- **The hazard P3 exposes.** While any snapshot exists, `free_run` frees nothing (§1), and deletion is P4, which waits on the operator (DDR-1217 P2, #45 7824376760). A created snapshot therefore stops space reuse on its volume until P4 lands.

### 8.2 Design

1. **`SYS_SNAPSHOT` (138): `(path, op, arg)`.** 138 is the next free number on the stack: [Certain] `SYS_FSTRIM` is 137 on P1, and nothing on P2 adds one. This is re-checked against `kernel/syscall/syscall.h` on the base at code time.

   | op | name | `path` | `arg` | result |
   |---|---|---|---|---|
   | 0 | create | the mount root (`/persist`) | 0 | the new id (> 0) |
   | 1 | list | the mount root | user buffer of 16 `uint64_t` | the count, ids copied in creation order |
   | 2 | open | a file on the mount (`/persist/S.TXT`) | snapshot id | a new read-only fd |

   - Any other op is `-EINVAL`.
   - A path that is not the mount root for create or list is `-EINVAL`.
   - A filesystem without the op is `-ENOSYS` (ext4, FAT32, pdrive).
   - An unknown id or name is `-ENOENT`. A seventeenth snapshot is `-ENOSPC`.
2. **Authority (the safest option, recorded).**
   - **create** needs `CAP_FS_WRITE`, and is refused with `-EPERM` to an agent (`is_agent`) and to a rollback task (DDR-1171). A snapshot stops space reuse on the whole volume until P4. Within V1 nothing can undo that, so an agent, whose writes are budgeted and rolled back, must not be able to cause it. This follows DDR-1188 K1, where an agent may not take a real-time class.
   - **list** and **open** need `CAP_FS_READ`.
3. **Create writes back first.** Under the mount lock, `vfs_snapshot` writes back the mount's dirty cached pages (`pc_writeback_mount`, as `vfs_trim` does), then calls the driver. SFS's `snap_create` captures the root and publishes. Without the write-back, a snapshot would miss data still held in the page cache.
4. **Open builds a description of its own.**
   - `vfs_open_snap` follows `open_desc_r`, but calls the driver's `open_version`. It binds the handle to the inode table under `fs->ident`, which differs from the live file's key, so it never joins a live file's shared inode.
   - The fd is installed `O_RDONLY`, so every write path refuses it with `-EBADF` before it reaches the driver (`fd_can_write`, DDR-1182). SFS's `-EPERM` stays as the second line.
5. **VFS ops.** Two optional members are appended to `struct vfs_fs_ops`:
   - `snap(ctx, op, ids)` for create and list;
   - `open_version(ctx, path, id, out)`.

   Both are loaded once with `mnt_fs` and called after `mnt_lock_same` (DDR-1220).

### 8.3 Gate: `smoke-snap` (new), arms N0 to N7, two boots on `/persist`

The disk follows `smoke-trim` (§3.3): a fresh `mkfs_sfs` image attached as `/persist` (`QEMU_SFS2_IMG`), because `/sfs` is reformatted on every boot. A new probe program, `snaptest`, is built twice (`-DSNAP_PHASE`) and is carried in the probe pack (DDR-1215).

| Arm | Boot | Line | What it shows |
|---|---|---|---|
| N0 | 1 | `PRADYOS_SNAP_N0 r=-38 .` | create on `/fat` (FAT32 has no op) is `-ENOSYS` |
| N1 | 1 | `PRADYOS_SNAP_N1 id=ok n=1 same=1 .` | `S.TXT` is written `v1`; create returns an id > 0, and list returns that one id |
| N2 | 1 | `PRADYOS_SNAP_N2 snap=v1 live=v2 .` | `S.TXT` is truncated to 0, written `v2` and synced (§8.8); a live fd reads `v2` first (its page is now cached), then the snapshot fd reads `v1` |
| N3 | 1 | `PRADYOS_SNAP_N3 wr=-9 .` | a write to the snapshot fd is `-EBADF` |
| N4 | 1 | `PRADYOS_SNAP_N4 bad=-2 nest=-2 .` | open with an unknown id, and of a nested path, are both `-ENOENT` |
| N6 | 1 | `PRADYOS_SNAP_N6 snap2=v2x snap1=v1 .` | `x` is appended to `S.TXT` (an SFS append waits in the page cache's append buffer, DDR-1190 A3.17), a second snapshot is taken, and it reads `v2x`; the first still reads `v1` |
| N5 | 1 | `PRADYOS_SNAP_N5 made=14 full=-28 .` | 14 more creates succeed (16 retained), and the seventeenth is `-ENOSPC` |
| N7 | 2 | `PRADYOS_SNAP_N7 n=16 snap=v1 .` | after a reboot, list returns 16 ids, and the first snapshot still reads `v1` from the disk |

The arms run in the order shown. `SNAPTEST FAIL` is forbidden in both boots.

### 8.4 Mutants (P3), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| SN1 | `vfs_snapshot` skips the page-cache write-back | N6 (`snap2=v2`: the appended byte is still in the append buffer) |
| SN2 | open installs the fd with the caller's access mode `O_RDWR` | N3 (`wr=-1`: SFS's `-EPERM` answers instead) |
| SN3 | `snap_create` does not publish the superblock | N7 (`n=0` after the reboot) |
| SN4 | `vfs_open_snap` keys the handle as the live file (the key without the root) | N2 (`snap=v2`: the snapshot fd reads the live file's cached page) |
| SN5 | the limit check refuses at 15 retained, not 16 | N5 (`made=13`) |

SN5 is an off-by-one in the safe direction, so it cannot write past the array.

### 8.5 Vacuity, written before the code

On P2's tree, `SYS_SNAPSHOT` is not registered, so every call returns `-ENOSYS` (38).
- N0 prints `r=-38` and **passes**. N0 shows that a driver without the op refuses; it does not show that the call exists, and N1 to N7 cover that.
- N1 to N6 fail: create returns `-38`, and no snapshot can be opened.
- N7 fails: `n=-38`.

### 8.6 Size and not gated

- Size: [Guessing] about 2 KiB of `kernel.bin`. `snaptest` lives in the probe pack, not in `kernel.bin`.
- Not gated:
  - the agent and rollback-task refusals of create: no probe runs as an agent or a rollback task on `/persist`;
  - a snapshot on a volume that fills while it is held: freed space is not reused (§1), and no gate fills a volume;
  - nested paths in a snapshot (the SFS limit in §8.1).

### 8.8 Correction to N2 (found at code time)

- **What failed.** The first P3 code wrote `v2` over byte 0 of `S.TXT`, as §8.3 said. Locally the write returned `-38`, and the probe stopped with `SNAPTEST FAIL: write -38` after N1.
- **Mechanism.** [Certain] SFS is append-only: `sfs_write` refuses any write whose offset is not the file's size with `-ENOSYS` (the `off != in->size` check, DDR-956's precedent). §8.3 assumed an in-place overwrite that SFS does not have.
- **Correction.** N2 now changes the file the only ways SFS allows: `ftruncate(fd, 0)`, then a 2-byte append of `v2`, then `fsync`. The fsync writes the append back, so the live read caches a page under the live key, which is what SN4 needs. It also keeps the write-back out of N2, so SN1 still lands on N6 only.
- The truncate cannot touch the snapshot's blocks: while any snapshot exists, `free_run` frees nothing (§1).
- N2's expected line, the other arms and the mutants are unchanged.

### 8.9 Correction to N6 (found by the local mutant screen)

- **What failed.** On the P3 head (`959b63f2`), SN1 survived the local screen: `smoke-snap` passed, with N6 printing `snap2=v2x`. It survived again in two plain reruns. A build with prints in `vfs_write_part` and `pc_ab_flush` killed it (`snap2=v2`), so the prints changed the outcome.
- **Mechanism.** [Certain] A debug build that records values without printing until after N6 shows how N6's 1-byte append was handled:
  - `pc_ab_write` refused it at its last `return 0`, with no buffer: `ab` was null;
  - all 16 append-buffer slots (`PC_AB`) were held by files of other mounts (`o=16`), and none by `/persist` (`s=0`);
  - the slot search only writes back a buffer of the writer's own mount (A3.17), so it found nothing to free, and the append went to the disk at once.
  
  So no append was waiting when create ran, and SN1's skipped write-back had nothing to skip. With prints on the path, the other mounts' buffers had been written back by then, a slot was free, and the append waited. N6's precondition depended on what other mounts held at that moment.
- **Not a data defect.** A refused append is written through, which is correct and durable; only the deferral is lost. Whether a full table should take a slot from another mount is a page-cache question (DDR-1190 A3.17), not P3's. It is recorded here and not changed.
- **Correction.** N6 now makes its precondition hold and proves it, using the existing sovereign probe op `VFS_PC_RESV` (`-ENOENT` when the file has no append buffer):
  1. `SYS_SYNC` first. It writes back every mount's buffers, which frees their slots.
  2. The 1-byte append of `x`.
  3. `VFS_PC_RESV` on the fd: `held=1` when it answers `>= 0` (the append waits), else `held=0`.
  4. Create, then `VFS_PC_RESV` again: `after=-2` when create wrote the buffer back.
  5. Both snapshots are read as before.
- **New expected line:** `PRADYOS_SNAP_N6 held=1 after=-2 snap2=v2x snap1=v1 .`
- **Why this is not a weaker gate.** The old line could pass with no append waiting. The new line fails in that case (`held=0`): a full table now turns the gate red instead of letting it pass without testing anything. Under SN1, `after` is `>= 0` and `snap2=v2`, two signals on the same arm.
- **Not gated:** a table that fills again in the few instructions between the sync and the append. That shows as `held=0` (red), never as a false pass.

#### SN3's observed value

§8.4 predicted N7 `n=0` under SN3. The screen printed `PRADYOS_SNAP_N7 n=1 snap=v1 .`, still red on N7 only.
- [Certain] In N6, create writes the append buffer back before the driver's snapshot op, and that write-back publishes the superblock while one snapshot exists. Every later create is unpublished under SN3, so the reboot finds one.
- SN3's target arm is unchanged; only the predicted value was wrong.

#### Screen results on `959b63f2` (local, QEMU only)

| Mutant | Arm that failed | Printed |
|---|---|---|
| SN1 | none (survived; mechanism above) | `N6 snap2=v2x` |
| SN2 | N3 | `wr=-1` |
| SN3 | N7 | `n=1` |
| SN4 | N2 (and N6) | `snap=v2`; N6 `snap1=v2x` |
| SN5 | N5 | `made=13` |

SN4 also fails N6, through the same wrong key: N6's `snap1` read goes through the cached page of the live file. N2 runs first, so the gate stops on N2.

### 8.7 Stop-list check

- No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change.
- No gate is loosened: P3 adds one gate and one shard line.
- One system call is added (138).
- No on-disk format change: P3 uses the existing superblock snapshot table.
- No V1 scope or checklist-order change. Deletion and reclaim stay in P4, which waits on DDR-1217 P2.

QEMU (TCG) only, not verified on real hardware.
