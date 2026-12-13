# DDR-1214: the ADR-032 budget proof gives the init thread its bucket back

Status: **proposed** (design commit; code follows in its own commit).
Decision basis: #45 comment 7600369636 ("take the safest option, record it in
the DDR and on #45, and carry on"). Root-cause fix of a defect found while
judging the V4t mutant of #192. No gate is loosened.
Platform: QEMU (TCG) only, not verified on real hardware.

## 1. What failed

- CI run [48716326820](https://github.com/prady4the4bady/Prady4OS/actions/runs/48716326820)
  (`mut/p2a8-V4t`, #192), shard 0, job 149752251891: `smoke-iso-userspace`
  failed on `[iso-user] FAIL: surface lifecycle`, with `0 such lines` of
  compositor or surface-client output.
- The DDR-1192 artifact `iso-user-log-shard-0` (id 16490576174) shows why: on the
  ISO's SFS scratch volume (blk2) the kernel printed
  `[sfs] 64K write/read FAIL, grow FAIL` and `[sfs] hier dirs FAIL`, and then
  `[user] SFS write failed for` every boot-loaded ELF, `COMPOSIT.ELF` and
  `SURFTEST.ELF` among them. No compositor and no surface client ever ran.

## 2. Mechanism (measured)

`kernel/main.c` runs the ADR-032 token-bucket proof on the init thread just
before the SFS self-test:

1. it sets `fs_write_budget = 0` and rewinds `fs_budget_tick` 8 ticks, so one
   4 KiB write must refill and succeed;
2. it sets `fs_write_budget = 0` and `fs_budget_tick = g_ticks + 1000000`, so
   the next write must be refused.

The refused write still runs `budget_refill()`, which ends by setting
`fs_budget_tick = now` (`kernel/fs/vfs/vfs.c`). The proof never restores either
field. So the init thread leaves the proof with **an empty bucket stamped with
the current tick**. Every later `vfs_write` of the init thread in the same
10 ms tick returns `-EAGAIN` (`vfs.c`, DDR-1089). After one tick, the refill
(256 KiB per tick) hides the damage.

- **The non-ISO boots** do enough between the proof and the SFS test (FAT and the
  provisioned-root work) that a tick always passes. Every `smoke-fs-sfs-rw` and
  `smoke-sfs-dirs` log on record prints `byte-exact OK`.
- **The ISO boot** has only fast ramdisks, so the SFS test often starts inside the
  same tick as the proof.

Measured locally, same QEMU command line as `smoke-iso-userspace`:

| Build | Boots | `64K write/read` |
|---|---|---|
| `dev/phase1` `afe92a2` | 6 | FAIL 6 of 6 |
| #192 head `b8de12f` | 6 | FAIL 4 of 6 |
| `mut/p2a8-V4t` `d22b42d` | 6 | FAIL 6 of 6 |

The rate varies between binaries only because the boot's timing shifts.
An instrumented `afe92a2` (printing values only, no logic change), 4 boots:
- **FAIL (3 boots):** just before the 64 KiB write, `fs_write_budget=0` with
  `fs_budget_tick == g_ticks`; the write returned `-11` (`-EAGAIN`).
- **OK (1 boot):** `g_ticks == fs_budget_tick + 1`.

Before the proof, the bucket was `0xFEEDB` (2 boots).

So the gate's red on V4t is not caused by V4t (one removed flush; the ramdisk
flush is a no-op) nor by #192. It is this `dev/phase1` defect. Whether a later
ELF write also lands in the same tick decides whether `surface lifecycle` goes
red, which makes it intermittent.

**DDR-1199 §3.** The original unexplained `surface lifecycle` failure (run
40230621123) left no artifact, so this mechanism is **consistent with it but not
proven** to be it. DDR-1199 §3 stays as written; this record does not close it.

## 3. Decision

The proof saves `fs_write_budget` and `fs_budget_tick` before it starts and
restores both when it ends. The proof itself is unchanged: same two writes, same
two expectations, same sentinels.

**Size.** After #192, `LOCKDEP=1` has 25 B of `.text` before the next 4 KiB step
of the 1,900,544 B gate (DDR-1213 P2a.5), and the restore costs more than that:
two loads and two stores through `current_thread`, plus the check. Measured on
`afe92a2` by the end of the last `.text` symbol (`ethernet_output`):

| Variant | `LOCKDEP=1` end | Change |
|---|---|---|
| base | `0x...891b7` | 0 |
| restore inline | `0x...89287` | +208 B |
| restore in its own `noinline, minsize` function | `0x...89237` | +128 B |
| the line above plus `minsize` on `part_selftest` | `0x...89217` | +96 B |
| the own-function line plus `minsize` on `fs_test_thread` | `0x...89147` | **−112 B** |

So the proof moves into its own
`static __attribute__((noinline, minsize)) void fs_budget_proof(cap_t, int)`, and
`fs_test_thread`, the 27.8 KB self-test thread that calls it, is compiled with
`minsize` (0x6cbf to 0x6939 B, the moved proof included). `minsize` changes
code generation only, not behaviour; the thread runs only the boot self-tests.
The default build moves the same way. Sizes on the merged tree go on the PR.

**Rejected alternatives:**
- **Give the SFS self-test a `~0ull` budget**, as two other self-tests do. That
  fixes this one test and leaves every other later write of the init thread,
  the ISO's ELF placement included, exposed.
- **Wait a tick before the SFS test.** That hides the state instead of removing it.
- **Leave it.** It reaches a release gate (`smoke-iso-userspace`) at random.

## 4. Gates

### Arm B, in `smoke-fs-budget`

`PRADYOS_FS_BUDGET_OK` now also requires that, after the proof, both fields
equal their saved values. Without the restore, the bucket is 0 against a saved
~1 MiB, so the line prints `PRADYOS_FS_BUDGET_FAIL`. That is already forbidden,
and the sentinel is unchanged.

**Vacuity:** on the unfixed tree there is no restore, so adding this
check alone makes the arm red, deterministically.

### Arm I, in `smoke-iso-userspace`

Right after the root-mounted check, the gate requires two lines in
`build/iso_user.log`:
- `byte-exact OK` (the 64 KiB line's verdict; matched alone because it is one
  `kputs`, while `[sfs] 64K write/read ` is a separate one, and a boot printed
  another thread's line between the two halves of that line);
- `[sfs] hier dirs OK`.

It also fails on any `[user] SFS write failed`. Each check prints its own FAIL
line. These are the lines that went wrong in §1, and the non-ISO gates
(`smoke-fs-sfs-rw`, `smoke-sfs-dirs`) already require the first two on virtio-blk.

**Vacuity:** on `afe92a2`, the 64 KiB line was FAIL in 6 of 6 local
boots, so the arm is red on the unfixed tree. It is not red every time, which is
why arm B exists too.

### Mutants (each changes `kernel/main.c` only)

- **B1:** drop the restore. Expected: red on arm B (`PRADYOS_FS_BUDGET_FAIL`) in
  `smoke-fs-budget`, deterministically.
- **B2:** keep the restore and the check (arm B stays green), then leave the bucket
  in the proof's refusing state: `fs_write_budget = 0`,
  `fs_budget_tick = g_ticks + 1000000`. Expected: red on arm I in
  `smoke-iso-userspace`. The reason is not that no refill can happen for
  10,000 s: the first refused write stamps `fs_budget_tick = now`, so a later
  tick refills again. It is that between `fs_budget_proof(cap, mnt)` and the
  64 KiB `vfs_write` in `fs_test_thread` the init thread makes no budgeted write,
  so the 64 KiB write is the first to meet the empty bucket with a future tick,
  gets `-EAGAIN`, and `byte-exact OK` never prints (corrected after CodeRabbit
  on #193, comment 4885011959). Other SFS gates (`smoke-fs-sfs-rw`,
  `smoke-sfs-dirs`) may also go red; that is allowed.

### CI evidence (#193, head `722a349`, merged as `4d1e19e`)

- Head green on all 20 jobs: run
  [48742548346](https://github.com/prady4the4bady/Prady4OS/actions/runs/48742548346).
- **B1** (`mut/ddr1214m-B1`, run
  [48742544139](https://github.com/prady4the4bady/Prady4OS/actions/runs/48742544139)):
  red on arm B (`PRADYOS_FS_BUDGET_FAIL`, shard 8) and arm I (shard 0,
  `SFS 64K write/read`). Also red on shard 3 `smoke-scroll` ("compositor saw no
  wheel"), mechanism not established; the same shard is green on the head.
- **B2** (`mut/ddr1214m-B2`, run
  [48749594412](https://github.com/prady4the4bady/Prady4OS/actions/runs/48749594412)):
  red on arm I (shard 0, `SFS 64K write/read`). It is also red on most other
  shards through existing checks: the global forbidden `hier dirs FAIL`
  (disk boots), and `smoke-fs`'s required `byte-exact OK` (shard 9). Shard 8
  stopped at `smoke-rqstress` before reaching `smoke-fs-budget`, so CI did not
  show arm B green under B2; locally on `afe5bc0` it was green.

## 5. Honesty labels

- QEMU (TCG) only, not verified on real hardware.
- No open defect is declared closed: OPEN-1, OPEN-2, OPEN-12, OPEN-13, U1–U3,
  and the DDR-1199 §3 record stay as they are.
- No assertion is weakened. Arm B adds a condition to an existing sentinel; arm I
  adds three checks.
