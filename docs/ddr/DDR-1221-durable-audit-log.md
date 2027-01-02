# DDR-1221 — Durable on-disk audit log (C2.3 item 5)

Status: DESIGN (P1), before code.
Checklist: C2.3 "durable on-disk audit log (unblocked by SFS large files)".
[Certain] from the code at `dev/phase1` unless marked.

## 1. What exists

- **The ring.** `kernel/aether/aether_audit.c` keeps 4096 entries of 64 bytes in PMM memory. Each entry carries `chain = SHA-256(prev chain || timestamp || agent_pid || action_type || action_id || result)` (DDR-842); the first entry of a boot chains onto 32 zero bytes. `g_written` counts every append and never saturates (DDR-1098).
- **Readers.**
  - `SYS_READ_AUDIT` (37) copies up to 64 entries per call, with a cursor (DDR-1098). Its record (`struct aether_audit_entry_pub`) has **no chain value**: DDR-842 refused to widen it because three probes carry their own copy of the layout.
  - `SYS_VERIFY_AUDIT` (93) walks the retained window; `aether_audit_head` gives `(g_written, newest chain)`, which `SYS_LEDGER` (106) signs (DDR-1150).
- **Nothing is written to disk.** DDR-1095 and DDR-1098 recorded three blockers for a flusher: no cursor (fixed by DDR-1098), the ring-3 read API (64 per call, fixed by the cursor), and the 16 KiB SFS file ceiling. DDR-1217 P1 (#214) removed the ceiling: extents past the fourth live in B+ tree overflow records.
- **The durable volume.** `kernel/main.c` mounts an SFS disk in the `QEMU_SFS2` slot as `/persist` (`vfs_mount_point("persist", pi)`, DDR-1213 P4.1). `/sfs` is reformatted on every boot, so it cannot hold a durable log.

## 2. Design (P1)

### 2.1 The kernel writes the file, not ring 3

- The chain value never leaves the kernel: the public record has no chain field (DDR-842). A ring-3 flusher could copy the six payload fields, but its file could only be re-chained by the flusher itself, so it would prove nothing about the kernel's ring.
- So the flusher is kernel code. It reads the ring with a new internal reader that returns the chain value with each entry, and appends records to `/persist/AUDIT.LOG` through the VFS with a kernel capability (`CAP_FS_READ | CAP_FS_WRITE`).
- No new system call and no ABI change. `SYS_READ_AUDIT`, `SYS_VERIFY_AUDIT` and `SYS_LEDGER` are untouched.

### 2.2 The record (80 bytes, little-endian)

| Offset | Field | Meaning |
|---|---|---|
| 0 | `uint64_t seq` | the entry's sequence (`g_written` at its append); 0 in a header |
| 8 | `uint64_t timestamp` | as in the ring |
| 16 | `uint32_t agent_pid` | as in the ring |
| 20 | `uint32_t action_type` | as in the ring |
| 24 | `uint64_t action_id` | as in the ring; the lost count in a gap record; in a header, its own record index in the file |
| 32 | `uint32_t result` | as in the ring |
| 36 | `uint32_t kind` | 0 entry, 1 boot header, 2 gap |
| 40 | `uint8_t chain[32]` | the log's chain value as of this record: an entry's own; in a header or a gap, the value before it |
| 72 | `uint64_t magic` | `0x31474F4C54445541` ("AUDTLOG1") |

- **Entry** (`kind 0`): the ring entry, its sequence and its chain value, byte for byte.
- **Boot header** (`kind 1`): the first record a boot appends. Its `chain` is the last record's `chain` already in the file (32 zero bytes for a new file), and `action_id` is its own record index. The chain links each boot's segment to the one before it, and the index shows any record removed before the header. A boot number would need a backward scan for the previous header; the index needs only the file size.
- **Gap** (`kind 2`): written when the ring wrapped past entries the flusher had not yet written. `action_id` is the number lost, and `chain` is the value before the gap. The next entry cannot chain onto anything in the file, so verification re-anchors at its stored chain value. This is the same honest limit as `aether_audit_verify` after a wrap (DDR-842), made visible on disk.

### 2.3 The flusher

1. **Mount time.** After `/persist` mounts, `auditlog_init` opens or creates `AUDIT.LOG`, reads its last record's `chain`, and appends the boot header. Its cursor starts at sequence 1 of this boot.
   - **A torn tail** (a size that is not a multiple of 80, from a crash inside a write) cannot be cut off: [Certain] SFS is append-only (`sfs_write` refuses any offset but the size, DDR-1219 §8.8). The flusher pads it with zero bytes to the next record boundary and prints `[auditlog] torn tail padded` once. Verification accepts a slot without the magic only directly before a boot header, and counts it as torn.
2. **`auditlog_flush()`.** Under a flusher mutex (the VFS sleeps, so not the ring's spinlock):
   - first `vfs_fsync` the kernel's handle and re-open the file, so the write offset is the file's real size. [Certain] In P1 a task may append to the file (§2.5); the kernel's cached size would then be stale, and a write at a stale offset is refused by append-only SFS. A task that appends between the re-open and the write makes that flush fail; the cursor does not move and the next flush retries;
   - copy up to 64 entries from the cursor, with their chain values, under the ring lock (the DDR-1098 cursor arithmetic, reused);
   - if the first entry returned is later than the cursor, append a gap record first;
   - append the records with one `vfs_write_prepaid` at the end of the file, advance the cursor, and repeat until caught up. Not `vfs_write`: [Certain] `vfs_write` charges the calling task's ADR-032 write bucket (`current_thread->fs_write_budget`), and `SYS_SYNC` runs the flush in the caller's context. A task with an empty bucket would then stop audit records reaching the disk just by calling sync, and an agent's bucket would pay for the kernel's log. `vfs_write_prepaid` is the existing write-back path without the bucket (DDR-1178 A4);
   - then `vfs_fsync` the file, so a flush that returned is on the disk.
3. **Triggers.**
   - `SYS_SYNC` (127) calls `auditlog_flush()` before `vfs_sync_all()`. "Sync" therefore includes the audit log, and a test can make a flush happen at a known point.
   - A kernel thread calls it every 5 seconds (`AUDITLOG_PERIOD_TICKS`), so records reach the disk without anyone asking. It is not started when the probe `auditlog1` is enabled (DDR-804 opt-in): boot 1 of the gate then flushes only at the probe's syncs, so A1 to A3 do not depend on when the thread runs. Boot 2 starts it, and A6 gates it.
4. **No `/persist`.** Without a durable volume the flusher stays off and the boot prints `[auditlog] off: no /persist`. The ring works as before.

### 2.4 Verification is a ring-3 tool

- `auditverify` (a probe-pack program built with the existing `sha256_user.o`) reads the file and checks, in one pass:
  1. every record has the magic, and the size is a multiple of 80;
  2. inside a segment, each entry's chain equals `SHA-256(prev || the five fields)` in the exact order of `chain_step`; a segment's first entry chains onto 32 zero bytes; after a gap record the walk re-anchors;
  3. each header's `chain` equals the last chain value of the segment before it, and boot numbers count up by one;
  4. sequences strictly increase inside a segment.
- It prints the count of segments, entries and gaps and the first bad record index, or `ok`.

### 2.5 What it does and does not protect

- **[Certain] The chain is keyless.** SHA-256 over public fields detects corruption and careless edits. It does not stop a forger who recomputes the chain. Forgery resistance needs the signed head: `SYS_LEDGER` signs `aether_audit_head`, which equals the last chain value flushed when the ring and the file are caught up. Anchoring the file's tail to a signed head is P2 or later, not P1.
- **[Certain] Tail truncation is not detected in P1.** Removing the newest records leaves a valid shorter chain. Only an external anchor (the signed head) can show it.
- **The file is writable in P1.** Any task with `CAP_FS_WRITE` on `/persist` can append to or unlink `AUDIT.LOG`. Reserving it to the kernel is P2 (a VFS refusal keyed on the file's ident, not its name, so a hard link cannot get round it). P1 records this and does not claim tamper-resistance.
- **A removed log stays off.** When `AUDIT.LOG` is unlinked or renamed, each flush returns `-ENOENT` and `SYS_SYNC` passes it on, until the next start makes a new file. Nothing is written in its place, because a fresh file would hide that the old one went.
- **A write that stops half way repeats records.** The cursor moves only after a whole batch, so the next flush writes that batch again behind the padded tail. A reader must take the last of two records with one sequence number.
- **Growth is unbounded in P1.** About 80 bytes per audit entry. Rotation is P2.

### 2.6 Correction: the re-open is authorised against the table that holds the cap (found in the first local run)

[Certain] measured on the first local `smoke-auditlog` run (debug build, not pushed): boot 1 printed `[auditlog] on /persist/AUDIT.LOG header=0 periodic=0`, then the probe's first `SYS_SYNC` returned `-2`, and a debug line showed `vfs_open` returning -1 inside `alog_refresh` on the /persist mount.

**Mechanism** ([Certain] from the code). `vfs_open` checks its cap with `cap_ok`, which is `cap_authorize(current_thread->caps, cap, ...)` (`kernel/fs/vfs/vfs.c`). `auditlog_init` runs on the boot thread and keeps that thread's cap. `SYS_SYNC` runs the flush on the calling task's thread, whose cap table does not hold that handle, so the re-open in §2.3 item 2 is refused. A kernel thread does not help: `sched_create` gives each new thread an empty table (`kernel/proc/sched.c`, `cap_table_create`), so the periodic thread (§2.3 item 3) would be refused the same way. The writes are not affected: `vfs_write_prepaid` takes no cap.

**Fix.** The cap check stays; it runs against the table the cap was minted in:

- `auditlog_init` keeps a reference to the boot thread's cap table (`cap_table_get`), beside the cap.
- A new `vfs_open_as(table, cap, mnt, path, out)` is `vfs_open` with the cap checked in the given table instead of the caller's, on the given mount, with no `/persist`-style routing (`vfs_route` depends on the caller). `open_r` and it share one body.
- `alog_refresh` re-opens with `vfs_open_as(boot table, cap, ...)`.

Revoking the cap in the boot table still stops the flusher at its next re-open, so the log gains no authority it did not have at mount time. No other caller uses `vfs_open_as`.

**Seen while debugging, not changed here.** With `QEMU_SFS2` and `QEMU_NO_EXT4`, disk 3 is the `/persist` SFS image, and `main.c`'s early `vfs_mount(3)` (meant for ext4) mounts it a second time, so two SFS contexts share one device. DDR-1218 §18.12 recorded the same `vfs_mount` behaviour for ext4. The audit log writes only through the `/persist` mount. The duplicate mount is a separate defect for its own DDR, not part of P1.

**Second finding in the same local runs: the probe's buffer (gate code, not the kernel).** After the §2.6 fix, `SYS_SYNC` returned 0 but A1 to A3 still printed `mine=0`, `segs=0` and `recs=0`. A temporary debug line showed the log open on `fd=3` with `end=327840` (4,098 records), and the first `SYS_READ` returning `-14` (`EFAULT`). [Certain] `audittest`'s 4,000-byte record buffer was `static`, and `user/user.ld` links every probe into one read-and-execute segment (W^X by construction, no writable segment), so the kernel's copy-out to that buffer is refused. `scan()` also read an open failure and a read error as an empty log, which hid both faults. **Fix (gate):** the buffer moves to the stack (8 MiB, `USER_STACK_SIZE`); `scan()` fails with `AUDITTEST FAIL: open log` or `AUDITTEST FAIL: read log` instead of reporting an empty log.

**Gate.** A1 to A3 already fail on the unfixed tree (the first sync returns `-2`), so the fix is gated by the existing arms. No mutant is added: deleting the fix is the measured failure above.

### 2.7 Correction: the first boot of `smoke-trim` runs without the periodic thread

**Found** by mutant L3's CI run ([51977153516](https://github.com/prady4the4bady/Prady4OS/actions/runs/51977153516)): `smoke-trim` was red too, with `T3: ... (drop 0, want >= 896)`.

- [Certain] measured: L3 gives a drop of 0 in CI and on this machine. The unchanged branch passes with 928 here and 976 in CI (runs 51945688067 and 51952008741, mutants L1 and L2), where `dev/phase1` before this change gives 1024.
- [Likely] mechanism: `smoke-trim` trims `/persist` and then counts the blocks of the image file. The periodic thread writes `/persist/AUDIT.LOG` on that same disk, and SFS puts new blocks into the space that was just trimmed, so the host file grows again. The three measured values are multiples of 48 blocks below 1024: 0, 1 and 2 times 48. L3 writes the whole log each time, so it fills everything.
- **This is a defect of the test setup on this branch, not only of L3.** A third flush before the emulator ends would give 880, which is red with a correct kernel.
- **Repair:** the periodic thread is also kept off when the probe `trim1` is enabled. The limit of 896 is not touched. `SYS_SYNC` still flushes in that boot. A6 is what gates the thread, in `smoke-auditlog`'s second boot.

## 3. Gate: `smoke-auditlog` (new), two boots on `/persist`

A fresh `mkfs_sfs` image in the `QEMU_SFS2` slot, as `smoke-trim` and `smoke-snap`. Probe `audittest` (pack, built twice, `-DAUDIT_PHASE`) does the work and runs `auditverify`'s checks itself, linked with `sha256_user.o`.

| Arm | Boot | Line | What it shows |
|---|---|---|---|
| A1 | 1 | `PRADYOS_AUDLOG_A1 mine=1 .` | after `SYS_VERIFY_AUDIT` then `SYS_SYNC`, the file holds an `AR_AUDIT_READ` entry whose `agent_pid` is the probe's own pid |
| A2 | 1 | `PRADYOS_AUDLOG_A2 segs=1 bad=-1 .` | the whole file verifies, one segment, chained from zero |
| A3 | 1 | `PRADYOS_AUDLOG_A3 mine=2 dup=0 .` | a second verify then sync adds exactly the second entry; no sequence appears twice in the file |
| A4 | 2 | `PRADYOS_AUDLOG_A4 old=1 segs=2 link=1 bad=-1 .` | boot 1's entry (pid saved in `/persist/PID.TXT`) is still in the file; after a sync the file has two segments and the header link holds |
| A6 | 2 | `PRADYOS_AUDLOG_A6 mine=1 .` | a `SYS_VERIFY_AUDIT` with no sync, then a 7-second sleep: the periodic thread has flushed the entry |
| A5 | 2 | `PRADYOS_AUDLOG_A5 forged=bad .` | the probe appends one 80-byte entry with a wrong chain; verification now reports a bad index at that record |

- The arms run in the order shown. `AUDITTEST FAIL` is forbidden in both boots.
- **Why A1 is not vacuous.** The probe's pid is assigned by the kernel at spawn and the record is made by the kernel's `SYS_VERIFY_AUDIT` handler. A flusher that wrote anything but the ring's entries would not produce an entry with that pid and that result.
- **Why A5 exists.** A verifier that only ever sees an intact file would pass while returning `ok` unconditionally (the DDR-842 lesson).

### 3.1 Vacuity, written before the code

On `dev/phase1` no file is written, so `AUDIT.LOG` does not exist. A1 prints `mine=0` and fails; A2 prints `segs=0`; A3 prints `mine=0`; A4 prints `old=0 segs=0`; A6 prints `mine=0`. A5 appends to a file it creates and finds one bad record, so it **passes**; A5 gets its strength from mutant L5.

## 4. Mutants (P1), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| L1 | `SYS_SYNC` does not call `auditlog_flush` | A1 (`mine=0`: boot 1 has no periodic thread) |
| L2 | the record's chain is written as 32 zero bytes | A2 (`bad=0`) |
| L3 | each flush starts from sequence 1 instead of the kept cursor | A3 (`mine=3`, `dup` > 0: the second sync rewrites what the first wrote) |
| L4 | the boot header carries 32 zero bytes, not the file's last chain | A4 (`link=0`) |
| L5 | the probe's chain comparison always matches | A5 (`forged=ok`) |
| L6 | the periodic thread is never started | A6 (`mine=0`) |

**Local screen on the code commit `d18a9692`** (QEMU, not CI evidence; each mutant is red on its own arm only):

| Mutant | Printed |
|---|---|
| L1 | A1 `mine=0` (A3 `mine=0` follows) |
| L2 | A2 `bad=3`, not the `bad=0` predicted above. [Guessing] index 0 is the boot header and index 1 the gap record (boot 1 wraps the ring before its first flush); the entry after a gap re-anchors at its own stored chain, so the first entry whose chain is checked is index 3. |
| L3 | A3 `mine=3 dup=1` |
| L4 | A4 `link=0`, and `bad=4100`: the first entry after the zeroed header no longer chains from it |
| L5 | A5 `forged=ok`. Written as `(void)d; return 1;`: a bare `return 1;` leaves `d` set but unused, which `-Werror` refuses |
| L6 | A6 `mine=0` |

### 4.1 Timing

- L1 and L3 depend on boot 1 having no periodic flush, which is why `auditlog1` keeps the thread off (§2.3).
- A6 sleeps 7 seconds for a 5-second period. [Guessing] TCG keeps the 100 Hz tick close to wall time in these gates (`[hb] t=500` lines every 5 s of boot). If a CI run shows A6 red on the correct code, the sleep grows; A6's expected line does not change.

## 5. Size and not gated

- Size: [Guessing] about 3 KiB of `kernel.bin` (the flusher, the reader and the thread). `audittest` lives in the probe pack.
- Not gated:
  - a torn tail and its padding (a crash inside a flush): no gate can crash mid-write on SFS;
  - a task appending between the flusher's re-open and its write;
  - the gap record: a gate would have to wrap the ring between flushes;
  - the `[auditlog] off` path (every gate boot that uses it attaches `/persist`).

## 6. Stop-list check

- No key, secret or trust-root change: the chain is the existing SHA-256 chain, and `SYS_LEDGER`'s key is not touched.
- No boot loader, KASLR, workflow, branch-protection or merge-setting change.
- No gate is loosened: P1 adds one gate and one shard line.
- No system call is added; `SYS_SYNC` gains the flush.
- No on-disk filesystem format change: `AUDIT.LOG` is an ordinary SFS file.
- No V1 scope or checklist-order change. P2 (reserving the file to the kernel, rotation, anchoring the tail to a signed head) is recorded here and designed in its own amendment.

QEMU (TCG) only, not verified on real hardware.
