# DDR-1183 — The kernel size gate: what it is, and a raise to 52 chunks (operator item 5)

**Status:** ACCEPTED. Operator item 5 (#45/6229808666) asked that the basis for the `kernel.bin` size gate be recorded in its own DDR. Order 3 (#45/6282431738) delegates the decision.

## 1. What the gate is, measured

The `make image` size gate (`Makefile`, `-le 1572864` until this change) is **not a design budget**. It is the BIOS stage-2 read window.

- **The read.** `boot/stage2/stage2.asm` reads the kernel from LBA 17 in a **fixed** number of 64-sector chunks (`mov cx, 48`), through a 32 KiB INT13 bounce buffer. It copies each chunk to `KERNEL_PHYS` (4 MiB) and again to `KIMG_PHYS` (8 MiB, the installer's pristine copy, DDR-1143 §10.4).
- **Why the count is fixed.** Stage 2 never learns the file size, so a `kernel.bin` larger than chunks × 32 KiB would boot with its tail missing.
- **History.** The window was 24 chunks (DDR-733), then 32 (DDR-827), then 48 (DDR-960). Each raise came when probes stopped fitting. Every embedded ring-3 probe ELF costs a page-aligned 8,192 B or more.
- **Today.** At `a2ac698` (`dev/phase1`), `kernel.bin` is 1,540,490 B, leaving 32,374 B of headroom. The two probes already built are:
  - `smoke-accmode` (#72), +8,192 B;
  - `smoke-thread` (#76), +20,480 B with its kernel code.

  Together they leave 3,702 B. One more probe after that does not fit.

**The numbers coupled to the chunk count, all re-checked for this change:**

| # | Number | Where | Before | After |
|---|---|---|---|---|
| 1 | chunk count, and `KIMG_SIZE` | `stage2.asm` | 48 | **52** |
| 2 | size gate | `Makefile` | 1,572,864 B | **1,703,936 B** |
| 3 | disk image | `Makefile` `truncate -s 2M` | 2 MiB (holds 63 chunks from LBA 17) | unchanged |
| 4 | DDR-831 scratch sector | 4095 | read ends at LBA 3089 | read ends at LBA 3345; still clear |
| 5 | installer check `17 + kernel sectors < INST_ESP_LBA` | `install.c:333`, 4096 | holds | holds (3345 < 4096) |
| 6 | KIMG copy at 8 MiB | `stage2.asm`, `kernel/boot_info.h` `KIMG_WINDOW` | 0x180000 | **0x1A0000**: inside its own 2 MiB page and below the 16 MiB PMM floor |
| 7 | PT_HI (2 MiB higher-half span) | `stage2.asm`, `boot/uefi/loader.c` | — | unchanged; see below |

**The invariant that caps the count.** The size gate must never admit an image that PT_HI cannot map, so a full window plus the BSS must be ≤ 2 MiB.

- The BSS measured at `a2ac698` is 223,414 B.
- At 52 chunks, a full window plus that BSS is **1,927,350 B, 169,802 B under the span**.
- At 56 chunks it would be 2,058,422 B, only 38,730 B under, which is too little for a BSS that grows with features.

So 52 is the largest raise that keeps the invariant with room to spare. The next raise past about 54 chunks needs PT_HI extended, in both `stage2.asm` and `loader.c` (CLAUDE.md, Boot).

**The UEFI path** loads the exact file size and is not bound by the chunk count. The size gate is a BIOS-path bound.

## 2. Decision

1. Raise the window to **52 chunks**: `mov cx, 52`, `KIMG_SIZE equ 52 * 0x8000`, `KIMG_WINDOW 0x1A0000`. The size gate becomes `-le 1703936`.
2. **Make the coupling enforced, not commented.** A new Makefile assertion, next to the size gate, reads the chunk count and `KIMG_SIZE` from `stage2.asm` and the `-le` value from the Makefile itself. The build fails unless `chunks == KIMG_SIZE chunks` and `chunks × 32,768 == gate`. Before this change, the three were kept in step only by comments.
3. Update every live size/headroom pairing (`CLAUDE.md`, `docs/PRE_LAUNCH_CHECKLIST.md`) in the same change, as `ci-docstate-check` requires. The checklist's §"Size is not the constraint" paragraph is a dated analysis. It is reworded as historical ("then-current gate"), not recomputed.

## 3. Evidence and mutation check

- **Build:** `make image` passes, and stage 2 is 1,540 B (≤ 8 KiB).
- **The new assertion has three arms, each turned red by a mutant:**

| Mutant | Change | Result |
|---|---|---|
| S1 | `mov cx, 50` (chunk count alone) | build fails: `chunk count (50), its KIMG_SIZE (52)` |
| S2 | `KIMG_SIZE equ 48 * …` (copy size alone) | build fails: `chunk count (52), its KIMG_SIZE (48)` |
| S3 | size gate back to `-le 1572864` (gate alone) | build fails: `size gate (1572864 B …)` |

  All three were measured locally, in this container's `make image`. The assertion is a build step, so the CI `build` job runs it on every PR, and the mutant branches are dispatched to CI as well.
- **Boot:** every BIOS-path smoke gate boots through the 52-chunk read, and that run is the evidence that stage 2 still loads and copies correctly.
- **What is not exercised yet:** the window's new tail, from 1,572,864 to 1,703,936 B, is first used when `kernel.bin` grows past 1,572,864 B. No current gate reads kernel bytes there. The first PR that crosses that size is the first evidence for the tail, and it must say so.
- Emulated (QEMU, SeaBIOS) only; not verified on real hardware. Real firmware INT13 extended reads of 64 sectors are what DDR-733 already relies on, and that is unchanged.

## Amendment 1 (2026-11-19): 52 -> 53 chunks

**Why.** The binding build, `RCU_TORTURE=1`, reached **1,704,330 B**, 394 B over the 1,703,936 B gate. That is DDR-1208 (virtio-blk bounce buffers) on top of C1.5 P5. `.text` ends 23 B past a page boundary (`0x78017`), and section padding to 4 KiB adds the rest. DDR-1188 Amendment 7 had already recorded the remedy: raise the window, do not squeeze code to fit.

**The coupled numbers, re-checked** (the table in §1):

| # | Number | Before | After |
|---|---|---|---|
| 1 | chunk count and `KIMG_SIZE` (`stage2.asm`) | 52 | **53** |
| 2 | size gate (`Makefile`) | 1,703,936 B | **1,736,704 B** |
| 3 | disk image | 2 MiB | unchanged (holds 63 chunks) |
| 4 | DDR-831 scratch sector 4095 | read ends at LBA 3345 | read ends at LBA 3409; still clear |
| 5 | installer `17 + kernel sectors < 4096` | holds | holds (3409 < 4096) |
| 6 | `KIMG_WINDOW` (`kernel/boot_info.h`) | 0x1A0000 | **0x1A8000**; 8 MiB + 0x1A8000 = 0x9A8000, still inside its 2 MiB page |
| 7 | PT_HI (2 MiB span) | — | unchanged; see below |

**PT_HI, measured, not assumed.**
- The BSS is now **324,928 B**, up from 223,414 B when this record was written.
- A full 53-chunk window plus that BSS ends at phys **0x5F7540, 35,520 B under 0x600000**.
- §1 called a 38,730 B margin "too little for a BSS that grows with features". This raise is therefore not free headroom. It spends most of the remaining span.
- What keeps it safe is that the ceiling is **build-enforced**: the Makefile check after the size gate fails any build whose image plus BSS ends past phys 0x600000.
- So the next growth of either the image or the BSS by more than about 35 KB needs PT_HI extended in `stage2.asm` and `boot/uefi/loader.c`. The build will say so; nothing silently breaks.

**The coupling assertion (§2) is unchanged.** It reads all three numbers, so S1 and S2 still apply. Checked locally on this change: `mov cx, 52` with `KIMG_SIZE` and the gate at 53 fails the build with the DDR-1183 message.

**Evidence (added after both PRs merged).**
- Every BIOS-path gate booted through the 53-chunk read: #147's head `236a273`, run [44537776868](https://github.com/prady4the4bady/Prady4OS/actions/runs/44537776868), every job green (merged as `3971031`). Its first run, on `d20619b`, died in the package-install step before any gate booted.
- Stage 2 reads and copies all 53 chunks on every BIOS boot, whatever the kernel's size: the loop count in `stage2.asm` is fixed. So #147's run already read and copied the 53rd chunk on every BIOS-path gate. What it could not show is a kernel whose own bytes lie in that chunk: on #147 the binding build was 1,700,234 B (CodeRabbit on #149).
- The first evidence for the tail is #148 (DDR-1208): its `smoke-rcu` job booted the 1,704,330 B `RCU_TORTURE=1` kernel and passed, on head `4298fde`, run [44540005938](https://github.com/prady4the4bady/Prady4OS/actions/runs/44540005938) (merged as `43d62c1`). That kernel ends 394 B into the 53rd chunk: the whole chunk is read and copied, and the first 394 B of it are kernel bytes that the boot then used.

**The UEFI path** loads the exact file size and is unaffected. QEMU only, not verified on real hardware.

## Amendment 2 (2026-11-23): 53 -> 54 chunks, and a 4 MiB kernel window (PT_HI x 2)

**Ordered by the operator on #45 (comment 7111929379, item 2).** Option 1 of 7091904894. The PR is the operator's to merge (a boot-loader PR).

### A2.1 Why, measured (`dev/phase1` = `037a9e4`)

- **The image gate binds.** The `RCU_TORTURE=1` and `LOCKDEP=1` builds are **1,733,010 B**, 3,694 B under the 1,736,704 B gate (CI run 45212716257). The next 4 KiB page crossing fails the build. C1.6 P3b and #72 both grow the image.
- **PT_HI binds almost as soon.** In the `RCU_TORTURE=1` build, measured locally here:
  - `__bss_start` is phys 0x5A71C0;
  - `__bss_end` is phys 0x5F6B80;
  - the BSS is 326,080 B;
  - so image plus BSS ends **37,952 B under 0x600000**, the end of the one 2 MiB PT_HI page.
- **So a chunk raise alone buys nothing.** A full 54-chunk window plus today's BSS ends at phys 0x5FF9C0, 1,600 B under 0x600000. The window would grow by 32 KiB while the real ceiling stayed where it is. The operator's order puts both changes in one commit for this reason.

### A2.2 Decision

1. **The read window: 54 chunks.** `mov cx, 54`, `KIMG_SIZE equ 54 * 0x8000`, and the size gate `-le 1769472`. The coupling assertion (§2) reads all three, so they move together.
2. **The kernel window: 0x400000..0x800000, 4 MiB, in two PT pages.**
   - `PD_HI[0]` points to PT_HI and `PD_HI[1]` to a new PT_HI2. PT_HI2 maps phys 0x600000..0x800000 in 4 KiB pages.
   - The window ends exactly where stage 2's pristine copy begins (`KIMG_PHYS` = 8 MiB). Neither can overrun the other: the Makefile ceiling below stops the image at 0x800000, and the copy starts there.
   - **Stage 2:** PT_HI2 is the seventh boot table, at 0x306000. It sits inside 0x300000..0x400000, which already holds the six tables and is clear of the kernel. The zeroing loop covers seven tables.
   - **UEFI loader:** a second `pt_hi` page, mapped the same way.
3. **The UEFI loader claims the whole window, not just the file.**
   - Today it claims `size` bytes at 0x400000, so the BSS above the file is memory the firmware still considers free.
   - The kernel zeroes that BSS on entry. Nothing has broken because OVMF allocates top-down, but nothing prevents it either.
   - With a larger BSS the gap gets larger. The loader now claims 1,024 pages (4 MiB) at 0x400000, refuses a file larger than the window, and still reads exactly `size` bytes.
   - The claim comes before `build_page_tables` allocates, as today, so no table can land in the window.
4. **The kernel's W^X pass covers the new span (`vmm_protect_kernel`, DDR-757 and DDR-1046).**
   - It re-stamps and audits both PT pages (1,024 entries), not one. Without this, the second 2 MiB would stay RW and executable, including any BSS there.
   - The identity alias is two 2 MiB PD entries now, `PD[2]` and `PD[3]`. Both are made NX and read-only, and both are read back and audited.
   - The `PRADYOS_WX_ALIAS` line reports both. It reads present=1 only if both are present, rw=1 if either is writable, and nx=1 only if both are NX.
5. **`kimg.c`:** the UEFI copy must lie clear of the kernel window, 0x400000..**0x800000**.
   - The old bound also excluded 0x300000..0x400000, which holds stage 2's page tables. Those tables exist only on the BIOS path; the UEFI loader allocates its own from the firmware.
   - With the whole window claimed, and OVMF owning 0x800000 up, OVMF places the copy just below 0x400000. Measured locally: base 0x25C000, size 0x1A3192.
   - The old bound refused that copy (`[kimg] refused reason=base`), and `smoke-uefi` failed. That run is what found this item.
   - The BIOS copy is still required at exactly `KIMG_PHYS`.
6. **The Makefile ceiling** after the size gate becomes `__bss_end <= phys 0x800000`.
7. `KIMG_WINDOW` becomes 0x1B0000. 8 MiB + 0x1B0000 = 0x9B0000 is still inside its own 2 MiB page and below the 16 MiB PMM floor.

**The coupled numbers, re-checked** (the table in §1):

| # | Number | Before | After |
|---|---|---|---|
| 1 | chunk count and `KIMG_SIZE` (`stage2.asm`) | 53 | **54** |
| 2 | size gate (`Makefile`) | 1,736,704 B | **1,769,472 B** |
| 3 | disk image | 2 MiB | unchanged (holds 63 chunks) |
| 4 | DDR-831 scratch sector 4095 | read ends at LBA 3409 | read ends at LBA 3473; still clear |
| 5 | installer `17 + kernel sectors < 4096` | holds | holds (3473 < 4096) |
| 6 | `KIMG_WINDOW` (`kernel/boot_info.h`) | 0x1A8000 | **0x1B0000** |
| 7 | PT_HI span (`stage2.asm`, `loader.c`, `vmm.c`, `kimg.c`, `Makefile`) | 2 MiB, ceiling 0x600000 | **4 MiB, ceiling 0x800000** |

**Headroom after this change.** The `RCU_TORTURE=1` build has 36,462 B under the new image gate. A full 54-chunk window plus today's BSS ends 2,098,752 B under the new 0x800000 ceiling. The image gate binds again first. The next raise past 54 chunks needs no PT change until about 63 chunks, where the 2 MiB disk image also binds.

### A2.3 The gate: `smoke-ptspan` (a flag gate)

No current gate touches the kernel window above 0x600000, because no build reaches it. A mutant that dropped PT_HI2 would therefore pass every existing gate, so a gate of its own is needed.

- **`PTSPAN_PROBE=1`** (default 0) adds a 1 MiB BSS array to the kernel. It is not page-aligned: `kernel.ld` places `.bss` at an unaligned address, and a 4 KiB alignment makes `ld.lld` warn. It is BSS, so `kernel.bin` does not change; `__bss_end` moves past 0x600000.
- After `vmm_protect_kernel`, the probe:
  - writes a pattern to the array's first and last page and reads it back;
  - resolves the last page's PTE in the kernel address space;
  - prints `PRADYOS_PTSPAN end=<phys of __bss_end> hi=<1 if past 0x600000> rw=<1> nx=<1> ok=<1>`.
- **The gate builds the flagged kernel and boots it twice:**
  - BIOS, from the hard-disk image;
  - UEFI, from the ESP image under OVMF.
- Each boot must print the line with `hi=1 ok=1`, and `[wx] kernel W^X OK`. The gate then puts the default kernel back and checks its hash, as `smoke-rcu` does.
- It runs in the `flag-gates` job (it rebuilds the kernel) and is listed in `shard_check.sh`'s `EXCLUDE` with that reason.
- **Vacuity:** on `037a9e4` the flagged build fails at the Makefile ceiling (image plus BSS past 0x600000). With the ceiling raised but no PT_HI2, the BIOS boot faults zeroing the BSS. So the gate cannot pass on the unfixed tree.

### A2.4 Mutants

| Mutant | Change | Expected red |
|---|---|---|
| W1 | stage 2 leaves `PD_HI[1]` empty | every BIOS boot: the W^X pass prints `[wx] kernel W^X FAIL: no PD[1]` (a forbidden pattern); `smoke-ptspan` BIOS also cannot zero its BSS |
| W2 | the UEFI loader leaves its second PT unmapped | every UEFI boot (`smoke-uefi`, `smoke-iso-x86`'s UEFI arm, `smoke-ptspan` UEFI): `no PD[1]` |
| W3 | `vmm_protect_kernel` re-stamps only the first PT | `[wx] kernel W^X FAIL` in every boot: the second PT's entries stay executable |
| W4 | the alias hardening leaves `PD[3]` RW and executable | `[wx] kernel W^X FAIL` in every boot |
| W5 | the Makefile ceiling back at 0x600000 | the `PTSPAN_PROBE=1` build fails |
| S1' | `mov cx, 53` with `KIMG_SIZE` and the gate at 54 | the build fails (the coupling assertion, §3's S1) |
| W6 | `kimg_base_ok` keeps the old 0x300000 bottom for UEFI | `smoke-uefi`, and the UEFI arm of `smoke-iso-x86`: `[kimg] refused reason=base` |

**Not gated, stated:**
- **The UEFI whole-window claim.** A revert passes unless the firmware places something in the BSS range, which OVMF does not do today.
- **The `kimg.c` bound's top (0x800000).** The copy cannot land in the window once it is claimed. Its bottom moving to 0x400000 is gated: `smoke-uefi` requires `[kimg] src=uefi len=… sha=…` and forbids `[kimg] refused`. On this change it failed with the old bottom (mutant W6 below).
- **The 54th chunk's bytes.** They are first kernel bytes once `kernel.bin` passes 1,736,704 B. Stage 2 reads and copies all 54 chunks on every BIOS boot, as §3 explains. The first PR that crosses that size is the first evidence for the tail, and it must say so.

### A2.5 Found by mutant W5: the ceiling check never fired (measured)

**W5 stayed green in CI** (run 45333092972): the `PTSPAN_PROBE=1` build, whose `__bss_end` is phys 0x6EEB00, passed a ceiling of 0x600000.

- **Mechanism.** `make` runs recipes with `/bin/sh`, which is dash on Ubuntu.
  - dash parses a hex literal above `INT64_MAX` as `INT64_MAX`.
  - `0x$$end` (`0xffffffff802eeb00`) and `0xFFFFFFFF80000000` therefore both read as `INT64_MAX`.
  - Their difference is 0, so `phys` is always 0x400000, whatever the kernel's size.
  - bash computes the correct 0x6EEB00 from the same text. Measured locally: dash gives `4194304`, bash `7269120`.
- **So the `__bss_end` check DDR-733 added has never fired, in any build.**
  - The shipped kernels were nonetheless within their windows. The default build ends at phys 0x5EEB00, and A2.1's `RCU_TORTURE=1` numbers were computed with bash.
- **The fix:**
  - the recipe first requires the symbol to start with `ffffffff8` (the -2 GiB window), and fails otherwise;
  - it then strips the top 32 bits before doing arithmetic: `0x$${end#ffffffff} - 0x80000000 + 0x400000`, which dash evaluates correctly.
  - It is the only shell arithmetic on a higher-half address in the Makefile, `tools/` and the workflows. That was checked with grep; the other matches are fixture strings, not arithmetic.
- **W5 is re-run on the fixed head.** It must now fail the `PTSPAN_PROBE=1` build.

QEMU (SeaBIOS and OVMF) only, not verified on real hardware.

## Amendment 3 (2026-11-29): 54 -> 55 chunks

**Why, measured.** C2.1 P1a (DDR-1190 A1.11) adds:
- the swap code;
- the `SYS_SWAP_PROBE` probe `swaptest.elf`, embedded in `kernel.bin`;
- the `LOCKDEP=1` copy detector.

On `c21-p1-swap` (`3b63855` plus the gate wiring), with #173's streamed AEAD tag merged in, the builds measure:

| Build | Size | Against the 1,769,472 B gate |
|---|---|---|
| default | 1,753,496 B | 15,976 B under |
| `RCU_TORTURE=1` (the binding build) | 1,769,880 B | **408 B over**; the build fails at the size gate |

DDR-1190 A1.7 recorded this case in advance. If P1 does not fit, the window is raised in the same PR under a DDR-1183 amendment, and the gate is not loosened. Amendment 1 did the same for 394 B, under DDR-1188 A7's rule: raise the window, do not squeeze code.

**Squeezing was measured anyway.** The probe is built with no `-O` flag, so at `-O0`. Every optimisation level makes it larger:

| Level | `swaptest.elf` |
|---|---|
| `-O0` | 13,256 B |
| `-Os` | 21,176 B |
| `-O1` | 24,280 B |
| `-O2` | 35,192 B |

The unrolled 4 KiB fill loops grow with optimisation. So the schedclass probes' `-Os` remedy (`f3fccfd`) does not apply here.

**Decision:**
- `mov cx, 55` and `KIMG_SIZE equ 55 * 0x8000`;
- the size gate `-le 1802240`;
- `KIMG_WINDOW` 0x1B8000.

The coupling assertion (section 2) reads the chunk count, `KIMG_SIZE` and the size gate, so those move together. It does not read `KIMG_WINDOW` in `kernel/boot_info.h`: that one is changed by hand, with this table as the check (CodeRabbit on #174).

**The coupled numbers, re-checked** (the table in section 1):

| # | Number | Before | After |
|---|---|---|---|
| 1 | chunk count and `KIMG_SIZE` (`stage2.asm`) | 54 | **55** |
| 2 | size gate (`Makefile`) | 1,769,472 B | **1,802,240 B** |
| 3 | disk image | 2 MiB | unchanged (holds 63 chunks) |
| 4 | DDR-831 scratch sector 4095 | read ends at LBA 3473 | read ends at LBA 3537; still clear |
| 5 | installer `17 + kernel sectors < 4096` | holds | holds (3537 < 4096) |
| 6 | `KIMG_WINDOW` (`kernel/boot_info.h`) | 0x1B0000 | **0x1B8000**; 8 MiB + 0x1B8000 = 0x9B8000, still inside its 2 MiB page and below the 16 MiB PMM floor |
| 7 | kernel window, 0x400000..0x800000 (A2) | ceiling 0x800000 | unchanged; the Makefile check enforces image plus BSS within it. The `RCU_TORTURE=1` figure is measured in the PR. |

**The UEFI path** loads the exact file size into the 4 MiB window A2 claims. It is unaffected.

**Gate and mutant.** No new gate is needed:
- the coupling assertion already fails a build whose three numbers disagree;
- mutant S1'' (`mov cx, 54` with `KIMG_SIZE` and the gate at 55) must fail the build, as S1' did for A2;
- every BIOS-path gate boots through the 55-chunk read, because stage 2 reads all 55 chunks on every boot;
- the first evidence for the tail is `smoke-rcu` booting the 1,769,880 B `RCU_TORTURE=1` kernel. Its last 408 B lie in the 55th chunk.

**Headroom after.** The `RCU_TORTURE=1` build has 32,360 B under the new gate, and the default build 48,744 B. P1b (DDR-1190 A1.11) adds the disk backend and reclaim. The next raise needs no page-table change until about 63 chunks, where the 2 MiB disk image also binds.

QEMU (SeaBIOS and OVMF) only, not verified on real hardware. The operator merges this (a boot-loader change, #45 7240686448).

## Amendment 4 (2026-11-30): 55 -> 56 chunks

**Why, measured.** C2.1 P1b (DDR-1190 Amendment 2) adds:
- the disk swap store, reclaim and the mm ring;
- the `smoke-mempressure` probe `memtest.elf` (14,536 B, embedded in
  `kernel.bin`).

On `c21-p1b-reclaim`, with #174's head `fca7ac0` merged in (`afe30de`) and
arms D, K and M built (DDR-1190 A2.14), the builds measure, locally:

| Build | Size | Against the 1,802,240 B gate |
|---|---|---|
| default | 1,786,312 B | 15,928 B under |
| `RCU_TORTURE=1` (the binding build) | 1,802,696 B | **456 B over**; the build fails at the size gate |
| `LOCKDEP=1` | 1,802,704 B | 464 B over |

- **The cause.** The growth arrives a page at a time. `memtest.elf` going from
  12,776 B to 14,536 B crossed a section-alignment boundary, and the default
  build grew by exactly 4,096 B.
- **Recorded in advance.** DDR-1190 A1.7 and A2.14 named this remedy. The
  rule A1 and A3 followed applies again: raise the window, do not squeeze
  code.
- **Squeezing would not help anyway.** The probe is already built at `-O0`,
  and A3 measured that every optimisation level makes these probes larger.

**Decision:**
- `mov cx, 56` and `KIMG_SIZE equ 56 * 0x8000`;
- the size gate `-le 1835008`;
- `KIMG_WINDOW` 0x1C0000.

**The coupled numbers, re-checked** (the table in section 1):

| # | Number | Before | After |
|---|---|---|---|
| 1 | chunk count and `KIMG_SIZE` (`stage2.asm`) | 55 | **56** |
| 2 | size gate (`Makefile`) | 1,802,240 B | **1,835,008 B** |
| 3 | disk image | 2 MiB | unchanged (holds 63 chunks) |
| 4 | DDR-831 scratch sector 4095 | read ends at LBA 3537 | read ends at LBA 3601; still clear |
| 5 | installer `17 + kernel sectors < 4096` | holds | holds (3601 < 4096) |
| 6 | `KIMG_WINDOW` (`kernel/boot_info.h`) | 0x1B8000 | **0x1C0000**. 8 MiB + 0x1C0000 = 0x9C0000, still inside its 2 MiB page and below the 16 MiB PMM floor. |
| 7 | kernel window, 0x400000..0x800000 (A2) | ceiling 0x800000 | unchanged. The Makefile's image-plus-BSS check passes for all three builds, measured. |

**The UEFI path** loads the exact file size into A2's 4 MiB window. It is
unaffected.

**Gate and mutant.** As for A3, no new gate is needed.
- The coupling assertion already fails a build whose three numbers disagree.
- Mutant S1''' (`mov cx, 55` with `KIMG_SIZE` and the gate at 56) must fail
  the build, and is checked locally before the code commit.
- Every BIOS-path gate boots through the 56-chunk read.
- The first evidence for the tail is `smoke-rcu` booting the 1,802,696 B
  `RCU_TORTURE=1` kernel, whose last 456 B lie in the 56th chunk.

**Headroom after.** The `RCU_TORTURE=1` build has 32,312 B under the new gate,
and the default build 48,696 B. The next raise needs no page-table change
until about 63 chunks, where the 2 MiB disk image also binds.

QEMU (SeaBIOS and OVMF) only, not verified on real hardware. The operator
merges this, because it is a boot-loader change (#45 7240686448).

## Amendment 5 (2026-12-05): 56 -> 57 chunks

**Authorised by** the operator, #45 7444821313 item 1: 56 -> 57 chunks.
`KRELOC_RESERVE` is not shrunk.

**Why, measured.** C2.1 P2 (#177, DDR-1190 A3: the page cache and
`pcachetest.elf`) passes the 56-chunk gate in its default build, but not in
the two flag builds. The measurement was taken locally on #177's head
`a27a46c`. The kernel was rebuilt for each build after touching
`kernel/main.c`, and each build was identified by its hash.

| Build | Size | Against the 1,835,008 B gate |
|---|---|---|
| default | 1,827,288 B | 7,720 B under |
| `LOCKDEP=1` (the binding build) | 1,847,768 B | **12,760 B over**; the build fails at the size gate |
| `RCU_TORTURE=1` | 1,843,672 B | **8,664 B over** |

The overshoot is larger than in A3 and A4, which each missed by less than a
page. That is because P2 adds kernel code (the page cache, write-back and the
`SYS_FSYNC`/`O_TRUNC` paths) as well as a probe. The rule A1, A3 and A4
followed applies again: raise the window, do not squeeze code. Those
amendments also measured that the ring-3 probes only grow at higher
optimisation levels.

**Decision:**
- `mov cx, 57` and `KIMG_SIZE equ 57 * 0x8000`;
- the size gate `-le 1867776`, in `Makefile` and `tools/ci/status_report.sh`;
- `KIMG_WINDOW` 0x1C8000.

This PR carries the window only. #177 is then brought onto it and its
evidence is re-run on the new base.

**The coupled numbers, re-checked** (the table in section 1):

| # | Number | Before | After |
|---|---|---|---|
| 1 | chunk count and `KIMG_SIZE` (`stage2.asm`) | 56 | **57** |
| 2 | size gate (`Makefile`, `status_report.sh`) | 1,835,008 B | **1,867,776 B** |
| 3 | disk image | 2 MiB | unchanged; it holds 63 chunks from LBA 17 |
| 4 | DDR-831 scratch sector 4095 | read ends at LBA 3601 | read ends at LBA 3665; still clear |
| 5 | installer `17 + kernel sectors < 4096` | holds | holds (3665 < 4096) |
| 6 | `KIMG_WINDOW` (`kernel/boot_info.h`) | 0x1C0000 | **0x1C8000**. 8 MiB + 0x1C8000 = 0x9C8000, still inside its 2 MiB page (which ends at 0xA00000) and below the 16 MiB PMM floor. |
| 7 | kernel window, 0x400000..0x800000 (A2) | ceiling 0x800000 | unchanged; measured below |

**The 4 MiB kernel window at 57 chunks (operator item 1, measured).** The
Makefile fails any build whose `__bss_end` (image plus BSS, physical) passes
0x800000. Each build below was measured locally with the 57-chunk code
applied:

| Tree | Build | `kernel.bin` | `__bss_end` phys | Under 0x800000 |
|---|---|---|---|---|
| this PR (`212ffa6` + A5) | default | 1,786,328 B | 0x600440 | 2,096,064 B |
| this PR | `LOCKDEP=1` | 1,802,712 B | 0x608240 | 2,063,808 B |
| this PR | `RCU_TORTURE=1` | 1,802,712 B | 0x6084c0 | 2,063,168 B |
| #177 `a27a46c` + A5 | default | 1,827,288 B | 0x60bec0 | 2,048,320 B |
| #177 `a27a46c` + A5 | `LOCKDEP=1` | 1,847,768 B | 0x614cc0 | 2,011,968 B |
| #177 `a27a46c` + A5 | `RCU_TORTURE=1` | 1,843,672 B | 0x613f40 | 2,015,424 B |

The worst case is a full 57-chunk window (1,867,776 B) plus the largest BSS
measured. That BSS is 334,568 B: #177 `LOCKDEP=1` gives 0x614cc0 − 0x400000 −
1,847,768. The total is 2,202,344 B, which is **1,991,960 B under** the 4 MiB
window. The check passes with room to spare. The window, not the BSS, is
still what binds the next raise.

**The UEFI path** loads the exact file size into A2's 4 MiB window. It is
unaffected.

**Gate and mutant.** As in A3 and A4, no new gate is needed.
- The coupling assertion already fails a build whose three numbers disagree.
- Mutant S1'''' (`mov cx, 56`, with `KIMG_SIZE` and the gate at 57) must fail
  the build. It is checked locally before the code commit.
- Every BIOS-path gate boots through the 57-chunk read, because stage 2 reads
  all 57 chunks on every boot.
- **What this PR does not exercise:** the new tail, 1,835,008 to 1,867,776 B.
  This PR's own builds are at most 1,802,712 B and do not reach it. The first
  evidence for the tail is #177 on this base, through `smoke-lockdep` booting
  the 1,847,768 B `LOCKDEP=1` kernel. Its last 12,760 B lie in the 57th chunk.

**Headroom after** (this PR's tree):
- the default build has 81,448 B under the new gate;
- `RCU_TORTURE=1` has 65,064 B.

On #177 the binding `LOCKDEP=1` build has 20,008 B. The 2 MiB disk image binds
at 63 chunks, and no page-table change is needed before then.

QEMU (SeaBIOS and OVMF) only, not verified on real hardware. The operator
merges this, because it is a boot-loader change (#45 7444821313).

## Amendment 6 (2026-12-09): 57 -> 58 chunks, the pattern, and a structural fix (proposed)

**Authorised by** the operator, #45 7517538153 item 2: option (a), 57 -> 58
chunks, by the same procedure as A5. `KRELOC_RESERVE` and KASLR are not
touched. This is a boot-loader change, so the operator merges it.

### A6.1 Why, measured

C2.1 P4b (huge pages, DDR-1190, its own PR on top of this one) does not fit
the 57-chunk window in its `LOCKDEP=1` build. Measured locally on the P4b
prototype (`72468c0` plus P4b), reported on #45 7506022488:

| Build | Size | Against the 1,867,776 B gate |
|---|---|---|
| default | 1,847,768 B | 20,008 B under |
| `LOCKDEP=1` (the binding build) | 1,868,248 B | **472 B over** |
| `RCU_TORTURE=1` | 1,864,152 B | 3,624 B under |

P4b adds 2,272 B of `.text`. In the `LOCKDEP=1` build that pushes `.text`
1,191 B past its last 4 KiB page, and the sections behind it move by a page.
The rule A1 and A3 to A5 followed applies again: raise the window, do not
squeeze code.

**Decision:**
- `mov cx, 58` and `KIMG_SIZE equ 58 * 0x8000`;
- the size gate `-le 1900544`, in `Makefile` and `tools/ci/status_report.sh`;
- `KIMG_WINDOW` 0x1D0000;
- the coupled docs: `CLAUDE.md`, `SESSION_HANDOFF.md`,
  `docs/PRE_LAUNCH_CHECKLIST.md`, the table in ADR-040, and
  `docs/build_status.md`.

**The coupled numbers, re-checked** (the table in section 1):

| # | Number | Before | After |
|---|---|---|---|
| 1 | chunk count and `KIMG_SIZE` (`stage2.asm`) | 57 | **58** |
| 2 | size gate (`Makefile`, `status_report.sh`) | 1,867,776 B | **1,900,544 B** |
| 3 | disk image | 2 MiB | unchanged; it holds 63 chunks from LBA 17 |
| 4 | DDR-831 scratch sector 4095 | read ends at LBA 3665 | read ends at LBA 3729; still clear |
| 5 | installer `17 + kernel sectors < 4096` | holds | holds (3729 < 4096) |
| 6 | `KIMG_WINDOW` (`kernel/boot_info.h`) | 0x1C8000 | **0x1D0000**. 8 MiB + 0x1D0000 = 0x9D0000, still inside its 2 MiB page (which ends at 0xA00000) and below the 16 MiB PMM floor. |
| 7 | kernel window, 0x400000..0x800000 (A2) | ceiling 0x800000 | unchanged; measured below |

**The 4 MiB kernel window at 58 chunks (operator item 2, measured).** The
Makefile fails any build whose `__bss_end` (image plus BSS, physical) passes
0x800000. Each build below was measured locally with the 58-chunk code
applied. Each was rebuilt after touching `kernel/main.c` and identified by
its hash. All built with zero warnings.

| Tree | Build | `kernel.bin` | `__bss_end` phys | Under 0x800000 |
|---|---|---|---|---|
| this PR (`ebaa1b1` + A6) | default | 1,847,768 B | 0x610f00 | 2,027,776 B |
| this PR | `LOCKDEP=1` | 1,864,152 B | 0x618d00 | 1,995,520 B |
| this PR | `RCU_TORTURE=1` | 1,860,056 B | 0x617f80 | 1,998,976 B |
| P4b prototype (`72468c0` + P4b + A6) | default | 1,847,768 B | 0x610f00 | 2,027,776 B |
| P4b prototype + A6 | `LOCKDEP=1` | 1,868,248 B | 0x619d00 | 1,991,424 B |
| P4b prototype + A6 | `RCU_TORTURE=1` | 1,864,152 B | 0x618f80 | 1,994,880 B |

The worst case is a full 58-chunk window (1,900,544 B) plus the largest BSS
measured. That BSS is 335,272 B, from the `RCU_TORTURE=1` build. The total is
2,235,816 B, which is **1,958,488 B under** the 4 MiB window. The check
passes.

**The UEFI path** loads the exact file size into A2's 4 MiB window. It is
unaffected.

**Gate and mutant.** As in A3 to A5, no new gate is needed.
- The coupling assertion already fails a build whose three numbers disagree.
- Mutant S1''''' (`mov cx, 57`, with `KIMG_SIZE` and the gate at 58) must fail
  the build. It is checked locally before the code commit.
- Every BIOS-path gate boots through the 58-chunk read, because stage 2 reads
  all 58 chunks on every boot.
- **What this PR does not exercise:** the new tail, 1,867,776 to 1,900,544 B.
  This PR's largest build is 1,864,152 B and does not reach it. The first
  evidence for the tail is P4b on this base, through `smoke-lockdep` booting
  the 1,868,248 B `LOCKDEP=1` kernel. Its last 472 B lie in the 58th chunk.

### A6.2 The pattern (operator item 3)

This is the sixth raise of the window in three weeks, and the fourth in ten
days:

| Raise | Date | Chunks | What crossed |
|---|---|---|---|
| A1 | 2026-11-19 | 52 -> 53 | `RCU_TORTURE=1` with DDR-1208, 394 B over |
| A2 | 2026-11-23 | 53 -> 54 | `LOCKDEP=1` and `RCU_TORTURE=1`, 3,694 B under, before C1.6 P3b and #72 |
| A3 | 2026-11-29 | 54 -> 55 | C2.1 P1a, 408 B over |
| A4 | 2026-11-30 | 55 -> 56 | C2.1 P1b `RCU_TORTURE=1`, 456 B over |
| A5 | 2026-12-05 | 56 -> 57 | C2.1 P2 `LOCKDEP=1`, 12,760 B over |
| A6 | 2026-12-09 | 57 -> 58 | C2.1 P4b `LOCKDEP=1`, 472 B over |

A4, A5 and A6 are three in a row, each forced by one feature PR's flag
build. Each costs a DDR amendment, a boot-loader PR that only the operator
may merge, and a feature PR that waits on it.

**Headroom left after A6:**

| Limit | Binds at | Chunks left | Bytes left |
|---|---|---|---|
| The 2 MiB disk image, read from LBA 17 | **63 chunks.** The read ends at LBA 4049, clear of the DDR-831 scratch sector (4095) and the installer's ESP (4096). At 64 chunks the read would end at LBA 4113, past the image's last sector. | **5** | 163,840 B |
| The pristine copy's 2 MiB page (0x800000..0xA00000, row 6) | 64 chunks, where 0x200000 fills the page exactly | 6 | 196,608 B |
| The 4 MiB kernel window (row 7) | not before the disk. A full 63-chunk window plus a 335,272 B BSS ends 1,794,648 B under 0x800000. | — | — |

So the disk image binds first, five chunks from here. **[Likely]** At the
rate of the last ten days (four raises), five chunks last about two weeks of
feature work. After 63, every option below is a larger change than a raise.

### A6.3 A structural fix (proposed here; not started)

**Where the bytes are (measured on `cd3a624`, C1.5 memory PSI, default
build, 1,847,768 B).**
- `arch/x86_64/user_image.asm` incbins **92 user ELFs, 1,204,344 B: 65% of
  `kernel.bin`.**
- By name, about **927,232 B** of those are gate-only probes: the `*test*`
  ELFs plus `stackdemand`, `syscallfuzz` and `wxviol`. **[Likely]**: this
  split was made by name, not by reading each binary.
- About 277,112 B are product user space (`init`, `compositor`, `prism`,
  `aether_daemon`, `agent_base`, `cmusl`, `hello`).
- Everything else, the kernel itself and the 9,384 B install blobs, is
  643,424 B.

The window fills because every new gate adds a probe ELF to the kernel image,
not because the kernel grows.

**Options:**

| Option | What it is | What it buys | What it costs |
|---|---|---|---|
| **S1, split the image** | Probe ELFs move out of `kernel.bin` into a separate probe image on a second drive that gate runs attach. The kernel loads a probe by name through the block layer when a gate starts it. | About 0.93 MB out of `kernel.bin`, to about 0.92 MB (about 29 chunks). The window stops binding for the foreseeable future, and the installed kernel stops carrying test code. | A probe loader on the path of every probe gate. Those gates then also depend on the block driver (they already boot with a disk). Touches `user_image.asm`, the Makefile probe rules, the probe-spawn path, and the QEMU runner (a second drive). **Not a boot-loader change; no change to the chunk count or KASLR.** |
| S2, a size-driven read | Stage 2 reads the chunk count from a word the Makefile writes, not from a constant. | No more per-raise PRs, up to 63 chunks. | **No capacity:** the disk image still binds at 63. A boot-loader change. |
| S3, a larger disk image | 4 MiB, moving the DDR-831 scratch sector and the installer's ESP LBA. | The disk limit moves to about 127 chunks. | The pristine copy's page then binds at 64, so `KIMG_PHYS` and the PMM floor move too. Many coupled numbers, and a boot-loader change. It postpones the limit; it does not remove it. |
| S4, compression | A compressed `kernel.bin`, decompressed by stage 2. | Roughly 2x. | A decompressor in 16-bit real-mode code. The highest boot risk for the least clarity. Not recommended. |

**Recommendation: S1.** It removes the cause, test code living inside the
kernel image, instead of moving the limit. It is also the only option that is
not a boot-loader change. S2 could be added later, independently.

**This is the operator's decision, and it is made once.** Until it is made,
the next feature whose flag build crosses 1,900,544 B needs an Amendment 7.

QEMU (SeaBIOS and OVMF) only, not verified on real hardware.
