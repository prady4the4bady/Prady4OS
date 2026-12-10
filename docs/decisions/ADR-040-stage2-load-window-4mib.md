# ADR-040 — The stage-2 load window and the 4 MiB kernel window (supersedes ADR-039)

**Status:** ACCEPTED (binding). **Supersedes ADR-039** in full. AGENTS.md
requires a binding ADR to be superseded by a new ADR, and ADR-039 named its
own trigger. This is that ADR.
**Date:** 2026-12-05

## Context

ADR-039 (2026-08-21) made the stage-2 read window a contract of four coupled
numbers. Its ceiling was a 2 MiB PT_HI span. Its Consequences said:

> The next raise past ~56 chunks is no longer a chunk-count change — it is a
> PT_HI extension in two files, and this ADR must be superseded, not amended.

DDR-1183 then raised the window in steps, each authorized by the operator:

| Step | Chunks | What changed |
|---|---|---|
| DDR-1183 | 48 → 52 | the count |
| A1 | 52 → 53 | the count |
| A2 (#164) | 53 → 54 | **PT_HI extended to 4 MiB** (PT_HI2, both loaders) |
| A3, A4 | 54 → 56 | the count |
| A5 (#178) | 56 → 57 | the count |
| A6 | 57 → 58 | the count |

A2 made exactly the change ADR-039 named, so ADR-039 should have been
superseded then. It was not. Its table still read 48 chunks and a 2 MiB
ceiling. Codex's review of #178 found the gap (finding 4813701355). This ADR
closes it. It changes no number. It records the contract as the code
enforces it today, at 58 chunks (updated by DDR-1183 A6).

## Decision

### The coupled numbers

The values below are at DDR-1183 A6. The DDR-1183 amendments are the
running record of each change and its measurement.

| # | Quantity | Value at A6 | Lives in |
|---|---|---|---|
| 1 | stage-2 chunk count, and `KIMG_SIZE` | **58** (58 × 64 × 512 = 1,900,544 B) | `boot/stage2/stage2.asm` (`mov cx`, `KIMG_SIZE equ`) |
| 2 | size gate | **1,900,544 B** | `Makefile` (`-le`), `tools/ci/status_report.sh` |
| 3 | disk image | 2 MiB; holds 63 chunks from LBA 17 | `Makefile` `truncate -s 2M` |
| 4 | DDR-831 scratch sector | LBA 4095; the read ends at LBA 3729 | `stage2.asm`, installer |
| 5 | installer bound | `17 + kernel sectors < 4096` | installer |
| 6 | `KIMG_WINDOW` (the pristine copy at 8 MiB) | 0x1D0000; it ends at 0x9D0000, inside its 2 MiB page and below the 16 MiB PMM floor | `kernel/boot_info.h`, `stage2.asm` |
| 7 | kernel window (PT_HI + PT_HI2) | **4 MiB**, phys 0x400000..0x800000 | `stage2.asm`, `boot/uefi/loader.c`, `kernel/mm/vmm.c`, `kernel/kimg.c`, `Makefile` |

### The contract

1. **#1 and #2 are one number.** The Makefile's coupling assertion fails any
   build where the chunk count, `KIMG_SIZE` and the gate disagree. This is
   ADR-039 rule 2, now enforced by the build.
2. **The gate never admits an image the kernel window cannot map.** The
   Makefile asserts that `__bss_end` (physical) is at most 0x800000. That
   assertion is the load-bearing check in this chain, and it is never relaxed
   to make a build pass. This is ADR-039 rule 1 with the 4 MiB ceiling.
3. **The kernel window is implemented in more than one file.** Any change to
   it changes `stage2.asm` and `boot/uefi/loader.c` in the same commit, along
   with the protections in `vmm.c` and `kimg.c`. This is ADR-039 rule 6,
   widened to the files A2 touched.
4. **Raise the window; do not squeeze code to fit it.** This is the rule
   DDR-1183 A1, A3, A4 and A5 applied.
5. **The operator authorizes each raise.** These are boot-loader changes
   (#45 7302991087). Each raise is a DDR-1183 amendment, committed alone
   before the code, with the coupled numbers re-checked and the kernel
   window measured.
6. **A raise is not verified until its new tail has booted.** This is
   ADR-039's binding rule, kept unchanged: a window change is not verified
   until a kernel larger than the *previous* window has been booted, and
   ideally until the same kernel has been shown to fail at the old count. A
   short read loses the tail of the image, so a gate that only exercises early
   code passes against a broken load. A5 follows it: this PR's own builds
   (1,786,328 B) are under the old 56-chunk window, so A5 records the new tail
   (1,835,008 to 1,867,776 B) as not exercised here, and its first evidence is
   #177's flag builds booting on this base.

### Which ceiling binds next

At A6 the binding build is C2.1 P4b's `LOCKDEP=1`, at 1,868,248 B. The worst
case measured in A6 is a full 58-chunk window plus the largest BSS, 2,235,816 B
in all. That is 1,958,488 B under the 4 MiB window. So the window will not bind
first. The order is (DDR-1183 A6.2; five chunks remain before the first):

1. **The 2 MiB disk image at 63 chunks.** Coupled number 6 (`KIMG_WINDOW`) also binds at 64 chunks,
   because the KIMG copy would then fill its 2 MiB page.
2. **The kernel window at 0x800000**, far later.

DDR-1183 A6.3 proposes a structural fix for the operator to decide: moving the
gate-only probe ELFs out of `kernel.bin`.

## Consequences

- Raises up to 63 chunks remain DDR-1183 amendments under this ADR.
- **This ADR must itself be superseded** when any of these happen:
  - the window would pass 63 chunks (the disk image grows, or KIMG moves);
  - the kernel window must grow past 0x800000;
  - stage 2 stops reading a fixed number of chunks (for example, it learns
    the file size).
- ADR-039 stays in the tree as history, marked superseded.

QEMU (SeaBIOS and OVMF) only, not verified on real hardware.
