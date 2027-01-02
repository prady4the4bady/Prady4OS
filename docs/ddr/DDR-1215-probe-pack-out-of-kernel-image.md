# DDR-1215: gate-only probe ELFs leave `kernel.bin` for a hash-pinned probe pack

Status: PROPOSED, design only. Nothing here is built. The choice between this
design (DDR-1183 A6.3 option S1) and a further window raise (an A7) is the
operator's (#45 7604548717, 7616088313). If the operator picks the window
raise, this DDR is closed unmerged.

Scope: the kernel image size gate (DDR-1183), the boot-time probe loads in
`kernel/main.c`, `arch/x86_64/user_image.asm`, the Makefile probe rules, and
the QEMU command lines of the gates. No boot-loader change, no change to the
stage-2 chunk count, no KASLR change.

## 1. The problem

The `LOCKDEP=1` build binds the 1,900,544 B gate. CI printed it at
1,896,920 B on `722a349` (#193,
[run 48742548346](https://github.com/prady4the4bady/Prady4OS/actions/runs/48742548346)).
That leaves 3,624 B of headroom. Measured locally on the merged tree, its `.text`
ends 121 B before the next 4 KiB page. A change that adds more than 121 B of
`.text`, or a new probe ELF in `.rodata`, takes that build to at least
1,901,016 B, which is over the gate. So almost every kernel PR is now blocked,
not only C2.2 P2b.

## 2. Where the bytes are (measured on `722a349`, default build)

- `arch/x86_64/user_image.asm` has 93 `incbin` lines totalling **1,221,632 B**,
  65% of the 1,876,440 B `kernel.bin`. The figure is `stat -c %s` of each
  `build/*.elf` it names.
- Product user space is 7 ELFs, **277,112 B**: `init`, `compositor`, `prism`,
  `aether_daemon`, `agent_base`, `cmusl` and `hello`.
- The other 86 are **944,520 B**. [Likely] all of them are gate probes. This
  split was made **by name** (the `*test*` ELFs plus `wxviol`, `syscallfuzz`,
  `stackdemand`, `nethammer`, `schedagt`), not by reading each call site.
  P1 confirms each one from its call site before moving it (§6).
- **Most probes do not run on every boot** (corrected after Codex 4906433120
  on #195). Many probe loads sit inside `probe_enabled("<name>")`
  (`kernel/drivers/fwcfg/fwcfg.c:113`), which returns 0 unless the gate passes
  that name through `QEMU_PROBES` (fw_cfg; `tools/qemu_runner/boot_test.sh:618`).
  There are 69 `probe_enabled(` sites in `kernel/main.c`. The crypto-vector
  probes P1 would move are all behind one.
  - [Likely] About 24 probe ELFs load on every boot, unguarded: for example
    `SYSTEST`, `SURFTEST`, `SOVEGRESS`, `TIME`, `KILL`, `SYSCALLFUZZ`. The rest,
    about 62, load only when a gate selects them.
  - These counts come from a 25-line-context scan for a guard before each
    `*_elf_end` use, not from reading every site. P1 confirms each one.
  - The loads go through `user_boot_from_sfs_rooted` (`kernel/main.c:587`) and
    about 60 open-coded `*_elf_end - *_elf` sites.

The window fills because every new gate adds a probe ELF to the kernel image,
not because the kernel itself grows.

## 3. Decision (proposed): a probe pack on its own read-only drive

### 3.1 What moves

The 86 probe ELFs leave `user_image.asm`. The 7 product ELFs stay embedded.
`hello` stays because Phase 5a's load-from-SFS proof uses it; it is 4,384 B.

### 3.2 The pack

- `build/probes.img` is a raw image the Makefile builds from the probe ELFs
  with a new host tool, `tools/probepack.py`.
  - LBA 0 holds a header: magic `PRDYPRB1`, a version, and an entry count.
  - Then comes a table of `{name[16], offset, length}`.
  - The ELFs follow, each 512-aligned.
- The same tool writes `build/probe_pins.c`, which is compiled into the kernel.
  It is a table of `{id, name, length, SHA-256}` for each probe.
- **The kernel trusts its own table, not the pack's.** The pack table only
  locates the bytes. Before a probe is used, the kernel checks its length and
  SHA-256 against the pinned entry. The pack cannot add a probe, rename one,
  or change one byte of one that the kernel did not pin at build time.
- The pack is attached read-only (`readonly=on`). Nothing in the kernel writes
  to it.

### 3.3 The kernel side

- After block-device init, `probe_pack_init()` scans the registered block
  devices for the magic at LBA 0 and keeps the first match. The reads are raw
  `blk` reads, not VFS writes, so they spend nothing from any thread's ADR-032
  write bucket. This avoids a DDR-1214-style interaction.
- The call sites keep their shape. One new call replaces each pair of
  `xxx_elf`/`xxx_elf_end` symbols:
  `int probe_get(enum probe_id id, uint64_t *phys, uint32_t *len)`.
  - It allocates PMM pages for the probe, reads it, and verifies the length
    and hash.
  - It returns 0 or a negative errno. The caller frees the pages after the
    existing SFS or FAT32 write, as it does today with its read buffer.
  - The largest probe today is `mldsatest`, 72,536 B, well under the existing
    256 KiB `USER_ELF_MAX`.
- What gets printed (one `kline` each, so another CPU cannot split the line):
  - pack missing: `[probe] pack absent`, once, and `[probe] skip NAME` at each
    site. That probe's gate then fails on its own missing required patterns,
    so a missing pack is never a silent green.
  - pinned length or hash mismatch: `[probe] REFUSED NAME why=len` or
    `[probe] REFUSED NAME why=hash`. The length is compared first, so each
    refusal names exactly one cause (the PX2 arm in §7 depends on this).
  - pack found and its header valid: `[probe] pack ok n=<count>`, once.
  - `[probe] REFUSED` is appended to `GLOBAL_FORBIDDEN`, after the 78 existing
    entries. **That list only reaches the gates that scan it:** every gate run
    through `tools/qemu_runner/boot_test.sh`, plus the four Makefile recipes
    that call `tools/qemu_runner/scan_forbidden.sh`. The other direct-QEMU recipes do
    not scan it. `smoke-iso-x86` (`Makefile:1460-1492`), for one, only greps
    `NEXUS KERNEL OK` and `[uefi] handoff`. §3.4 says what P1 does about the
    recipes that carry the pack.
- Installed systems have no pack. The roughly 24 probes that load unguarded on
  every boot stop running there, and the boot prints the `pack absent` line
  once. The guarded probes already never run on an installed system, which has
  no `QEMU_PROBES` fw_cfg field. **This is a behaviour change for the unguarded
  ones**, named here for the operator (§8 question 3).

### 3.4 The runner side

- A Makefile variable, `PROBE_DRIVE`, is added to the `-drive`/`-device` pair
  of every gate's QEMU command line:
  - `tools/qemu_runner/boot_test.sh` gets it once, next to `BOOTDISK`;
  - each of the 34 direct `qemu-system-x86_64` recipes in the Makefile gets it,
    including the ISO gates (`smoke-iso-x86`, `smoke-iso-userspace`) and the
    UEFI ones.
- A missed recipe is red **only where the recipe's required patterns come
  from a moved probe**: the probe prints `skip` instead of its pass line, and
  the pattern is missing. A recipe whose patterns do not come from a probe
  (for example `smoke-iso-x86`, which checks only `NEXUS KERNEL OK` and
  `[uefi] handoff`) stays green with the pack missing, and it also does not
  scan `GLOBAL_FORBIDDEN`. So P1 adds, to every direct recipe it gives
  `PROBE_DRIVE`:
  - a required `[probe] pack ok` line, so a missing or unreadable pack drive
    is red there;
  - a `[probe] REFUSED` scan, through `tools/qemu_runner/scan_forbidden.sh` as the four
    existing callers do, so a corrupted pack is red there too.
  - P1 lists each direct recipe it touches and which of the two checks it
    already had. A recipe that boots no probe does not get `PROBE_DRIVE` and
    gets neither check.
- Drive count: `VBLK_MAX` is 8 (`kernel/drivers/blk/virtio_blk.c:31`). Gates
  attach at most four virtio disks today (boot, FAT, SFS, ext4), so the pack
  is the fifth. [Guessing] Partition-registering gates (`blk_part.c` registers
  partitions as block devices) could approach `BLK_MAX`; P1 measures the peak
  device count per gate before relying on this.

### 3.5 CI

- [Likely] No workflow change is needed:
  - the build job uploads `build/` with `!build/*.img` excluded
    (`.github/workflows/ci.yml:227`), and each shard rebuilds images with
    make;
  - `probes.img` rebuilds the same way from the uploaded ELFs, and the shards
    already check `kernel.sha256`;
  - the pinned hashes come from the same ELFs.
- If P1 finds a workflow change is needed after all, that part goes to the
  operator (stop list).

## 4. What it buys

- [Likely] `kernel.bin` drops by about 0.94 MB, from 1,876,440 B to roughly
  0.94 MB. The loader adds about 1–2 KiB of `.text`, and the pin table adds
  86 × 64 B ≈ 5.5 KiB of `.rodata`. Page rounding moves the result by up to
  8 KiB. The real numbers come from CI on each phase.
- That is about 29 of the 58 stage-2 chunks. The window stops binding for the
  foreseeable future, without a boot-loader change.
- The installed kernel stops carrying test code.

## 5. What it costs, and the risks

- **Boot time.** `probe_get` reads and hashes only the probes a boot actually
  loads: the roughly 24 unguarded ones plus the ones the gate selects. It does
  not read the whole 0.94 MB pack. **Not measured.** P1 measures it
  on its batch and reports ticks per probe. A large increase would show up in
  the slow gates' timeouts first (`smoke-rqstress` already takes about 200 s
  in CI).
- **ISO gates gain a disk.** Today `smoke-iso-userspace` boots with no disk
  at all. With S1 its probes (for example `SURFTEST.ELF`) come from the pack
  drive. The ISO's product path (ramdisk root, PRISM) still runs with no disk
  in an installed or live use. The gate no longer shows the probes working
  disk-free; that is the point of the change.
- **Probe gates now depend on virtio-blk at a second place.** They already
  boot from a virtio-blk disk.
- **About 60 call sites change**, mechanically. P2 moves them in batches, one
  batch per PR, so a mistake is caught by one batch's gates.
- **One more failure line in `GLOBAL_FORBIDDEN`** (79 entries after P1). It is
  append-only, inserted before the final list line, and checked with the
  CLAUDE.md §9 command.

## 6. Phases

**P1 must pay for itself in the same PR.** It adds about 1–2 KiB of loader
code to a build with 121 B of `.text` slack. So P1 is the infrastructure plus
the first batch moved: the crypto-vector probes (`hkdftest`, `x25519test`,
`sha512test`, `aeadtest`, `ed25519test`, `sha256test`, `shaketest`,
`mldsatest`: 165,504 B together, measured on `722a349`, against about 1–2 KiB
of new loader code and one possible extra `.text` page). These are self-contained vector
checks with no product role. P1 confirms that from each call site before it
moves them.

**P2…Pn** move the rest in batches grouped by gate shard. Each batch removes
its `incbin` lines in the same PR, so the size win lands as it goes, and each
PR is gated by its own probes' gates.

## 7. Gate and mutants for P1

New gate `smoke-probepack`, three arms. Each was checked for vacuity, meaning
whether it would pass on the unfixed tree:

- **Arm P (pack present):** boot with the pack drive and require
  `[probe] pack ok n=<count>` plus one moved probe's existing pass line.
  - Unfixed tree: no `[probe]` line exists, so red. Not vacuous.
- **Arm PX (one byte flipped):** boot with a copy of the pack that has one
  byte flipped inside one moved probe. Require `[probe] REFUSED <that name>`,
  and require that the probe's pass line is **absent** and the other moved
  probes' pass lines are present.
  - Unfixed tree: no `REFUSED` line, so red.
  - This arm cannot run under the global forbidden list, because it prints
    `REFUSED` on purpose. It runs through `boot_test.sh`'s per-gate
    `FORBIDDEN_SENTINEL`-style override, as other deliberate-failure arms do;
    P1 names the exact mechanism.
- **Arm PA (no pack drive):** select one moved probe through `QEMU_PROBES`
  (so its call site runs), boot with no pack drive, and require
  `[probe] pack absent`, `[probe] skip <that name>` and `PRISM_READY`. Forbid
  that probe's pass line and any `[boot-load] FAILED` line.
  - Unfixed tree: no `pack absent` line, so red.
  - Without the selection the guarded call site never runs, so no `skip`
    line could be required and K3 would pass PA. That is why PA selects.
- **Arm PX2 (table length lies):** boot with a pack whose table entry for one
  moved probe claims one sector more than the pinned length (the extra sector
  is zero-filled, so the bytes up to the pinned length are intact). Require
  `[probe] REFUSED <that name> why=len`.
  - Unfixed tree: no `REFUSED` line, so red.
  - Runs under the same per-gate override as PX.

Mutants (each changes the loader only; predicted from the state each arm reads):

| Mutant | Change | Expected red |
|---|---|---|
| K1 | skip the SHA-256 compare | PX (the flipped probe runs and passes or crashes; `REFUSED` absent) |
| K2 | skip the length check and trust the pack table's length | PX2 (the hash then runs over the longer table length and fails, so the line reads `why=hash`, not the required `why=len`) |
| K3 | when the pack is absent, run the embedded-era path (return 0 with a zero length) instead of `skip` | PA (`skip <name>` missing, and the zero-length ELF prints `[boot-load] FAILED`) |

K1 and K2 land on different arms (PX and PX2), and K3 on PA. If P1 finds that
PX2 cannot tell K2 from a correct loader (for example because the length and
hash compares cannot be ordered as §3.3 says), P1 records K2 as **not
covered** rather than counting it.

## 8. Questions for the operator

1. **S1, or a further window raise (A7, 58 → 59 chunks, gate 1,933,312 B)?**
   The recommendation is S1 (DDR-1183 A6.3): each raise buys about 32 KiB, and
   C2.2 still has P2b, P2c, P3, P4 and P5 to land.
2. **Is a hash-pinned probe pack a "trust root" change** under the stop list
   (7302991087)? It adds no key and no signature. The kernel pins SHA-256
   digests of code it already carries today. Some probes boot with
   `sovereign=1` (for example `SOVEGRESS.ELF`, `kernel/main.c:2459`), so the
   pin is what stops a modified pack from running code with that authority.
3. **Installed systems stop running the roughly 24 unguarded probes at
   boot.** Today they run them; the guarded ones already do not. Is that
   acceptable for V1? (Recommendation: yes. An installed system should not run
   test code.)

## 9. Honesty labels

- QEMU (TCG) only, not verified on real hardware.
- All sizes in §2 are local `stat` figures on `722a349`, except the CI-printed
  1,876,440 B and 1,896,920 B. §4's savings are estimates until P1's CI run
  prints them.
- No open defect is declared closed: OPEN-1, OPEN-2, OPEN-12, OPEN-13, U1–U3
  and DDR-1199 §3 stay as recorded.

## 10. Operator answers (#45 comment 7682196520, Dec 14)

1. **S1, not another window raise.** P1 and the later batches go ahead in §6's
   order. The stage-2 window is not raised again for this.
2. **Not a trust-root change, on conditions.** The pack adds no key, secret or
   signing step. The length and SHA-256 pins are generated at build time and
   live in `kernel.bin`. A length or hash mismatch is refused, fail closed, and
   `[probe] REFUSED` stays in `GLOBAL_FORBIDDEN`. No code path may load the
   pack as trusted product code. **If a later step would make the pack a signed
   or verified-boot artifact, stop and ask the operator (C3.3).**
3. **Installed systems stop running the test probes at boot.** Installed and
   production images ship without the pack. CI and test builds keep it and keep
   running the probes.

## Amendment 1 (P1, before code): the pack travels over fw_cfg, not a disk

Written before the P1 code, after reading the call sites the design touches.
§3.2's file format, §3.3's pins and refusal rules and §7's arms stand; what
changes is how the pack reaches the kernel, and three details §7 left open.

### A1.1 Why not a virtio disk (measured on `db328ef`)

A fifth virtio-blk disk shifts block indices that `kernel/main.c` hard-codes:

- `vfs_mount(3)` is the ext4 disk when `blk_count() > 3` (`main.c:2107`);
- the **last** device is peeked for a host-authored SFS image
  (`blk_count() - 1`, `main.c:2120-2121`; DDR-768/769/770 gates);
- index 2 is formatted as the scratch SFS disk (`main.c:2170`);
- the installer paths test `blk_count() != 1` (`main.c:1836`) and
  `blk_count() == 0` (`main.c:5365`).

Attached last, the pack breaks the DDR-768 peek; attached anywhere else, it
moves ext4 or SFS. Making every one of those sites skip the pack is a wider
change than P1 and a new way to break gates that do not use probes.

### A1.2 The transport: one fw_cfg file

- The runner passes `-fw_cfg name=opt/org.pradyos/probepack,file=<pack>`.
  The kernel already reads fw_cfg for `QEMU_PROBES`
  (`kernel/drivers/fwcfg/fwcfg.c`, DDR-804). `fwcfg_init` now also records the
  pack file's selector and size during the same directory walk.
- **One file, not one per probe:** QEMU's fw_cfg directory has a fixed number
  of file slots, and the kernel clamps its walk at 64 entries
  (`FWCFG_MAX_ENTRIES`). 86 probe files would not fit; one pack does.
- Reads use the existing legacy data port (`0x511`, one byte per `inb`),
  sequential from offset 0 after a select, so reaching a probe at offset X
  costs X discarded reads. P1 reads at most about 165 KB per boot. **Boot time
  is measured in P1, not assumed.** If later batches make it matter, the fw_cfg
  DMA interface (`0x514`) is the follow-up, with its own DDR.
- Real hardware has no fw_cfg device, so an installed system reports `pack
  absent` and skips the probes, which is §10 answer 3. The pack is not a block
  device, so nothing can mount it or write it.
- The file is `build/probes.pack`, not `.img`. CI's build job uploads `build/`
  except `*.img` and `*.iso` (`.github/workflows/ci.yml:236-239`), so the pack
  reaches every shard with `kernel.bin`, and **no workflow change** is needed.
  It is produced inside the `$(KERNEL_BIN)` recipe from the same ELFs as the
  pins, so the two cannot drift.

### A1.3 The runner side for P1

- All eight moved probes are selected only by gates that run through
  `tools/qemu_runner/boot_test.sh` (`smoke-hkdf`, `smoke-x25519`,
  `smoke-sha512`, `smoke-aead`, `smoke-ed25519`, `smoke-sha256`, `smoke-shake`,
  `smoke-mldsa`; `Makefile:3518-3540, 4061-4074, 5509-5533`). So P1 changes
  only `boot_test.sh`. §3.4's direct-recipe checks apply to the first later
  batch that moves a probe a direct recipe uses; that batch's PR lists them.
- `boot_test.sh` attaches the pack when `QEMU_PROBEPACK` (default
  `build/probes.pack`) names an existing file. `QEMU_PROBEPACK=none` boots
  without it (arm PA).

### A1.4 Kernel lines (final for P1)

- `[probe] pack ok n=<count> bytes=<size>`, once, at the first fetch, when the
  header is valid.
- `[probe] pack absent`, once, at the first fetch, when there is no fw_cfg file.
- `[probe] skip <name>`, at each fetch while the pack is absent.
- `[probe] REFUSED <name> why=<cause>`, fail closed, with exactly one cause:
  - `why=pack`: bad magic, version or count in the header;
  - `why=missing`: no table entry, or more than one, for that name;
  - `why=len`: the table's length is not the pinned length (checked before any
    data is read or hashed);
  - `why=range`: offset plus length runs past the fw_cfg file;
  - `why=hash`: the SHA-256 of the bytes read is not the pinned digest.
- `[probe] LOADFAIL <name> rc=<rc>` when a verified image fails `elf_load`.
  Today the `hkdf`, `x25519`, `sha512`, `aead` and `ed25519` sites print nothing
  on a failed load (`main.c:2662-2715`); that is the silent-failure shape
  OPEN-11 recorded, so P1's shared spawn helper reports it for all eight.

### A1.5 The forbidden-list exception the PX arms need

- `[probe] REFUSED` joins `GLOBAL_FORBIDDEN` as entry 79, inserted before the
  final list line.
- Arms PX and PX2 print it on purpose. The only switch today is
  `SKIP_GLOBAL_FORBIDDEN` (`boot_test.sh:490`), which drops **all** 78 other
  entries: a panic during the arm would then pass.
- P1 adds `GLOBAL_FORBIDDEN_ALLOW` to `boot_test.sh`: a newline list of entries
  removed from the global list for that one run.
  - Each must equal an existing entry exactly, or the harness fails before
    booting, so a typo cannot silently allow nothing or the wrong thing.
  - Unset (every existing gate), the list is unchanged. **Nothing an existing
    gate checks is loosened.**
  - The arms that set it also **require** the specific `REFUSED <name> why=`
    line, so the allowed pattern is asserted, not ignored.

### A1.6 Arms and mutants, as built

Gate `smoke-probepack`, four boots through `boot_test.sh`, each with
`QEMU_PROBES=hkdf,x25519`:

| Arm | Pack | Requires | Forbids |
|---|---|---|---|
| P | `build/probes.pack` | `[probe] pack ok n=8`, `PRADYOS_HKDF_VECTORS_OK`, `PRADYOS_X25519_VECTORS_OK` | `[probe] skip`, `[probe] LOADFAIL` (and all 79 global entries) |
| PX | `build/probes_px.pack`: one byte of `hkdftest` flipped | `[probe] REFUSED hkdftest why=hash`, `PRADYOS_X25519_VECTORS_OK` | `PRADYOS_HKDF_VECTORS_OK`, `[probe] LOADFAIL` (globals minus `[probe] REFUSED`) |
| PX2 | `build/probes_px2.pack`: `hkdftest`'s table length one sector over the pin, zero-filled, bytes up to the pin intact | `[probe] REFUSED hkdftest why=len`, `PRADYOS_X25519_VECTORS_OK` | `PRADYOS_HKDF_VECTORS_OK`, `[probe] LOADFAIL` (globals minus `[probe] REFUSED`) |
| PA | none | `[probe] pack absent`, `[probe] skip hkdftest`, `[probe] skip x25519test`, `PRISM_READY` | `PRADYOS_HKDF_VECTORS_OK`, `[probe] LOADFAIL` |

Vacuity, checked arm by arm against the unfixed tree (`db328ef`): no `[probe]`
line exists there, so P, PX, PX2 and PA are each red on their first required
line.

| Mutant | Change | Red on |
|---|---|---|
| K1 | skip the SHA-256 compare | PX (no `REFUSED`; the flipped probe loads) |
| K2 | skip the length compare and use the table's length | PX2 (the hash then covers the extra sector, so the line reads `why=hash`) |
| K3 | when the pack is absent, return success with a zero length instead of `skip` | PA (no `skip` line; `elf_load` of zero bytes prints `LOADFAIL`) |

Each mutant is predicted to be green on the arms it does not target: K1 still
refuses on length in PX2 and skips in PA; K2 still refuses on hash in PX and
skips in PA; K3 changes only the absent path. CI shows which arms each mutant
actually turns red.

### A1.7 Size, predicted and then measured

- P1 removes eight `incbin` blocks: 165,504 B on `722a349`.
- It adds the loader (`kernel/probe/probepack.c`), a fw_cfg read helper, eight
  pins (8 × 48 B) and the spawn helper. [Likely] under 4 KiB in total.
- CI on the P1 head prints the real sizes for the default and `LOCKDEP=1`
  builds. They go in the PR and in CLAUDE.md's size line after merge.

## Amendment 2 (before code): two fail-closed defects from #196's review

CodeRabbit raised both on #196 as Minor. Both fail closed today; neither lets
an unpinned image run. They are fixed here so the pack does not keep them.

### A2.1 A failed table-page allocation sticks for the whole boot

- **Mechanism (`kernel/probe/probepack.c`, `pack_init`):** the state becomes
  `PK_BAD` before `pmm_alloc_pages(0)`. When that allocation fails,
  `pack_init` returns with the state still `PK_BAD`, and every later
  `probe_get` refuses with `why=pack` without trying again. A transient
  shortage at the first fetch therefore refuses every probe for the rest of
  the boot, and the line names the wrong cause (a bad header).
- **Fix:** the allocation happens before the state changes. If it fails, the
  state stays `PK_UNINIT` and `probe_get` returns `-ENOMEM`; the next fetch
  tries again. Only a header that was read and found bad sets `PK_BAD`.
  `probe_spawn` (`kernel/main.c`) already prints `[probe] LOADFAIL <name>
  rc=-12` for any result other than `-ENOENT` and `-EACCES`, so the failure
  is named on one line with its real cause and no new line is added.
- **Also fixed on the same path:** the three header checks that set `PK_BAD`
  after the allocation kept the page. They now give it back. One page per
  boot, at most; recorded so the code matches the text.
- A gate that selected the probe still requires its own success sentinel,
  and the `smoke-probepack` arms forbid `[probe] LOADFAIL`, so a probe lost to
  `-ENOMEM` turns its gate red rather than passing silently.
- **Not gated:** there is no PMM fault injection to make the one-page
  allocation fail at the first fetch. The fix is read from the code.

### A2.2 A pack path with a comma breaks the QEMU command line

- **Mechanism (`tools/qemu_runner/boot_test.sh`):** QEMU splits a `-fw_cfg`
  option at each single comma, so `file=<path>` ends at the first comma in
  the path, and the rest becomes an unknown option. QEMU then refuses to
  start. `QEMU_PROBES` beside it already doubles its commas (the QEMU escape);
  `QEMU_PROBEPACK` did not.
- **Fix:** the runner doubles the commas in the path the same way. The
  existence check still tests the path as given.
- **Not gated:** every gate passes a fixed path under `build/` with no comma.
  An arm for it would add a boot to every CI run for a path no gate uses.

## Amendment 3 (before code): batch 2, eight programs from shard 4

**Why now.** What comes next no longer fits. With DDR-1188 A12, DDR-1237,
DDR-1238, DDR-1229, DDR-1230 and the snapshots (DDR-1219 P3), the `LOCKDEP=1`
kernel has 3,504 B left under the 1,900,544 B gate. With the audit log
(DDR-1221) as well, it is 1,901,136 B, 592 B over (local builds, 2026-12-25).
Raising the gate would mean changing the boot loader, which is the operator's
decision. The batch is not a checklist item, and the checklist's order does not
change.

**What moves** (stripped ELF sizes; 106,448 B in all): `vfstest`, `agstest`,
`privacynettest`, `ftrunctest`, `dnstest1`, `dnstest2`, `dnstest3`,
`auditchaintest`. Every launch site is already behind `probe_enabled`, so no
default boot and no installed system starts any of them, before or after.

**A3.1 Rules kept at each site.** Authority flags, root mount and `smnt_pid`
are set on the blocked thread, before `sched_unblock`. `aether_audit_tamper()`
still runs before the audit-chain program loads. `netallow_add` still runs
before the privacy program, and between DNS phases 1 and 2.

**A3.2 Arguments.** `VFSTEST3` and `VFSTEST4` take an `argv`. `probe_spawn`
becomes `probe_spawn_args(pin, name, args)` with a wrapper that passes no
arguments. `elf_load_args` with none is `elf_load` (`elf.h`). The checks in
`probe_get` do not change.

**A3.3 Failure lines.** A program that does not load prints `[probe] LOADFAIL`,
`REFUSED` or `skip`. `smoke-vfs` forbids `vfs probe FAILED to load`; that line
stays in the kernel, so the forbidden text can still appear. The AGS and
audit-chain `elf_load FAILED rc=` lines go: no gate names them, and `LOADFAIL`
carries the same code.

**A3.4 Gates and mutants.** No new behaviour, so no new gate. `smoke-probepack`
counts the pack exactly: 17 becomes 25. Each moved program is run by its own
gate, whose sentinel is missing if the program does not start. K1 to K3 (§7)
already cover the loader. One new mutant, for the new argument path:

| Mutant | Change | Red on |
|---|---|---|
| K4 | `probe_spawn_args` drops `args` | `smoke-vfs`, the mount-point arms (M1 to M3C, M5) |

**A3.5 Not covered.** `skip` is not in every gate's forbidden list; a missing
pack shows as a missing sentinel, as in P1. QEMU (TCG) only, not verified on
real hardware.

## Amendment 4 (before code): batch 3, six programs

**Why now.** The stack canaries (DDR-1232 P1) leave the `LOCKDEP=1` kernel
28,016 B under the size gate: 1,872,528 B, local build of `c33-harden`
`6e2fff9e`. The next step of that design, the call checks, costs about
21,000 B. The fixes DDR-1227 to DDR-1230 are not in that tree yet and need
room as well.

**What moves** (stripped ELF sizes; 147,176 B in all): `acctest` 38,200,
`stackdemand` 30,760, `shmtest` 28,496, `pcachetest` 21,160, `dyntest` 14,592,
`accrottest` 13,968. Every launch site is already behind `probe_enabled`, so
no default boot and no installed system starts any of them, before or after.
The timing tests (`threadtest`, `schedtest`) and the memory-pressure tests
(`memtest`, `swaptest`) stay in the kernel for now.

**A4.1 Rules kept at each site.** Authority flags, the root mount and
`smnt_pid` are set on the blocked thread, before `sched_unblock`: `accrottest`
once sovereign and once as an agent, `shmtest` on the FAT mount, `pcachetest`
sovereign, and its second instance on the SFS mount with its `smnt_pid` slot.

**A4.2 Arguments.** The second `pcachetest` takes an `argv`, through
`probe_spawn_args` (A3.2).

**A4.3 Failure lines.** `smoke-stack-demand` and `smoke-pagecache` forbid
`FAILED to load` lines; those lines stay in the kernel. The two `ACCROT ...
elf_load FAILED rc=` lines go: no gate names them, and `LOADFAIL` carries the
same code.

**A4.4 Gates and mutants.** No new behaviour, so no new gate and no new
mutant. `smoke-probepack` counts the pack exactly: 38 becomes 44. Each moved
program is run by its own gate, whose sentinel is missing if the program does
not start: `smoke-acc`, `smoke-acc-rotate`, `smoke-stack-demand`, `smoke-shm`,
`smoke-pagecache`, `smoke-dynlink`. K1 to K4 cover the loader.

**A4.5 Free memory.** The loader copies a program into free pages and gives
them back before the program runs. `smoke-shm` compares free pages only while
it runs, so the copy does not count.

**A4.6 Not covered.** As A3.5. QEMU (TCG) only, not verified on real hardware.

## Amendment 5 (before code): batch 4, 27 programs

**Why now.** The NVMe work (DDR-1241 P1) leaves the `LOCKDEP=1` kernel
14,312 B under the size gate: 1,886,232 B, local build of `c44-nvme-irq`
`acd3d265`. The audio driver and mixer that come next need more than that.

**What moves** (stripped ELF sizes; 203,968 B in all): `accmodetest`,
`actiondagtest`, `actiondeltest`, `actionexptest`, `actionhypotest`,
`actionipctest`, `actionquerytest`, `actionreadtest`, `actionspawntest`,
`argvtest`, `budgettest`, `ckpttest`, `coderewritetest`, `disktest`,
`exptest`, `fat32mctest`, `ipctest`, `killagenttest`, `killblocktest`,
`lockboxtest`, `modkeystest`, `mprotecttest`, `polltest`, `rbtest`,
`renametest`, `sigpipetest`, `sigsemtest`. Every launch site is already behind
`probe_enabled`, so no default boot and no installed system starts any of
them, before or after.

**A5.1 Rules kept at each site.** Only the call that loads the program
changes. Authority flags, the root mount and `smnt_pid` are set on the blocked
thread before `sched_unblock`, as before.

**A5.2 What stays.** The programs of a default boot, the timing tests
(`threadtest`, `schedtest`, `schedagt`, `benchtest`), the memory-pressure
tests (`memtest`, `swaptest`), `nethammer`, and the programs whose launch code
has another form (for example `ledgertest` and `domcaptest`, started once per
role). They can follow in a later batch.

**A5.3 Failure lines.** All `FAILED` lines stay in the kernel. `LOADFAIL`
adds the code.

**A5.4 Gates and mutants.** As A4.4: no new gate, no new mutant.
`smoke-probepack` counts the pack exactly: 51 becomes 78. Each moved program is
run by its own gate, whose sentinel is missing if the program does not start.
`smoke-modkeys` starts QEMU itself instead of through `boot_test.sh`, so it now
attaches the pack with its own `-fw_cfg` line.

**A5.5 Not covered.** As A3.5. QEMU (TCG) only, not verified on real hardware.

## Amendment 6 (before code): batch 5, the timing and memory tests

**Why now, before batches 3 and 4.** The updates of lwIP and musl (DDR-1272,
DDR-1273) add up to 24 KB. Two branches that come later have only 14,312 B
(NVMe by interrupt) and 8,536 B (the agents' window input) left under the size
gate with `LOCKDEP=1`. Batches 3 and 4 move other programs and come later, with
their own amendments 4 and 5.

**What moves** (stripped ELF sizes; 129,848 B in all): `threadtest` 51,856,
`memtest` 34,680, `schedtest` 24,984, `swaptest` 13,656, `schedagt` 4,672.
Every launch site is already behind `probe_enabled`, so no default boot and no
installed system starts any of them, before or after.

**A6.1 Why they can go.** They measure time or free memory. Neither is
touched: the loader reads and checks a program before the program's thread can
run, and gives its pages back before that too. `schedtest` stays blocked until
`schedagt` is loaded and marked as an agent, as before.

**A6.2 Rules kept at each site.** Authority flags and the scheduler grant are
set on the blocked thread, before `sched_unblock`. `swaptest` is loaded once
per role, with its `argv`, through `probe_spawn_args` (A3.2).

**A6.3 Failure lines.** All `FAILED` lines stay. `LOADFAIL` adds the code.

**A6.4 Gates and mutants.** No new gate, no new mutant.
`smoke-probepack` counts the pack exactly: 26 becomes 31. The programs are run
by `smoke-thread`, `smoke-schedclass`, `smoke-swapent`, `smoke-mempressure` and
the flag gates that select the same probes; their sentinels are missing if a
program does not start.

**A6.5 Not covered.** As A3.5. QEMU (TCG) only, not verified on real hardware.

## Amendment 7 (before code): batch 6, the last programs only a gate starts

**Why now, before batches 3 and 4.** The kernel with the address checks
(DDR-1262) and the repairs merged up to #270 has 8,520 B left under the size gate
with `LOCKDEP=1` (local build, Jan 2), and batch 5 is already in it. The updates of
lwIP and musl (DDR-1272, DDR-1273) still add up to 24 KB.

**What moves** (stripped ELF sizes; 38,400 B in all): `invarianttest` 7,128,
`nethammer` 7,000, `agentmemtest` 6,448, `vaulttest` 6,416, `benchtest` 5,864,
`spawndepthtest` 5,544. Every launch site is already behind `probe_enabled`, so
no default boot and no installed system starts any of them, before or after.

**A7.1 Rules kept at each site.** Authority flags are set on the blocked thread,
before `sched_unblock`. `agentmemtest`, `vaulttest` and `nethammer` are loaded
once per instance, as before: each instance keeps its own flags and its own
success line.

**A7.2 Failure lines.** All `FAILED` lines stay. `LOADFAIL` adds the code.

**A7.3 Gates and mutants.** No new gate, no new mutant.
`smoke-probepack` counts the pack exactly: 31 becomes 37. The programs are run
by `smoke-agentmem`, `smoke-invariants`, `smoke-nethammer`, `smoke-vault`,
`smoke-spawndepth` and `smoke-bench`; their sentinels are missing if a program
does not start.

**A7.4 What stays.** The programs that every boot starts, and `bigwritetest`,
`rootmounttest` and `sfsroottest`, which start when their disk is there. Moving
them would change the default boot of an image without the pack; that is a later
batch.

**A7.5 Not covered.** As A3.5. QEMU (TCG) only, not verified on real hardware.

## Amendment 8 (before code): batch 7, the test programs of every boot

**Why now.** With the third round of repairs merged up, the kernel at the top of
the line (C9.2) has 4,400 B left under the size gate with `LOCKDEP=1` and 3,472 B
with `SAN=fuzz` (local builds, Jan 2). The size gate is not raised for this
(section 10, answer 1).

**What moves** (stripped ELF sizes, 235 KB in all): `cmusl` 30,792,
`surfacetest` 35,128, `inputtest` 30,960, `bigwritetest` 8,768, `ledgertest` 8,088,
`systest` 7,744, `setnametest` 7,176, `surfdestroytest` 6,360, `domcaptest` 6,336,
`timetest` 5,912, `fsrmtest` 5,680, `rootmounttest` 5,640, `egressaudittest` 5,608,
`rtcmonotest` 5,592, `syscallfuzz` 5,400, `dmesgtest` 5,336, `sysinfotest` 5,272,
`sovegresstest` 5,272, `sfsroottest` 5,256, `agentmetricstest` 5,256,
`capnettest` 5,208, `killtest` 5,160, `metrictest` 5,080, `tlstest` 4,512,
`fputest` 4,440, `exectest` 4,368, `wxviol` 4,336.
The pin table grows by 27 entries.

**What stays:** `hello` (section 3.1) and the six programs of the product: `init`,
`prism`, `aether_daemon`, `agent_base`, `compositor`, `printd`.

**A8.1 What changes for a machine without the pack.** This is the change that
section 3.3 named and the operator approved (section 10, answer 3): an installed
system and a live ISO start none of these programs any more. They print
`[probe] pack absent` once and one `skip` line for each. Two effects a person can
see: `inputtest` no longer takes the first key that is pressed after the start,
and `surfacetest` no longer opens its windows on the desktop.
`/EXECTEST.ELF` is not written to the boot volume either.

**A8.2 The same way in.** The programs that go through SFS (written, read back,
then loaded) still do: a helper fetches the verified bytes and hands them to
`user_boot_from_sfs`, so the filesystem load path keeps its work and the order of
the starts stays. The others use `probe_spawn` and `probe_spawn_args`; root and
authority are set on the blocked thread, before `sched_unblock`, as before.
`/EXECTEST.ELF` is written from the verified bytes.

**A8.3 The pack's table.** 112 programs become 139. The kernel took at most 128
entries; the limit becomes 168, which is what one page holds
(16 + 168 * 24 = 4,048 B), with a static assertion. `tools/probepack.py` refuses
to build a larger pack.

**A8.4 The cost of a read.** The fw_cfg file is read from its start each time
(A1.2), so a program far back in the pack costs more. 2,211 measured loads under
TCG take 392 ms per MiB. The programs of every boot therefore stand first in the
pack, the small ones before the large ones. Measured on one
boot up to PRISM under TCG: 23 loads, 235 ms together, the longest 48 ms (`cmusl`).

**A8.5 The tests keep their programs.** A test that starts QEMU itself gets the
pack from the one place that already marks a test machine: the Makefile's
`TESTDISKS`. `flood_gate.sh` and `gop_gate.sh` get it too, and so does
`smoke-iso-userspace`, whose surface arm needs `surfacetest`: the harness offers
the pack, the ISO itself does not contain it. No required line is taken away from
any test. Three tests stay without the pack on purpose and cover the shipped form:
`smoke-ownerdisk` (three boots up to PRISM and a finished agent), `smoke-iso-x86`
and the installer's test.

**A8.6 Gates and mutants.** No new gate. `smoke-probepack` counts the pack
exactly: 112 becomes 139. Its arm PA (no pack) also requires the `skip` line of the
first and of the last program of a boot, and forbids `PRADYOS_MUSL_OK`, so that an
embedded copy left behind is red. Mutant K5: `systest` is not fetched from the pack
at its start site; arm PA is red on the missing `skip` line, and `smoke-sysio` on
its own line.

**A8.7 Not covered.** As A3.5. QEMU (TCG) only, not verified on real hardware.
