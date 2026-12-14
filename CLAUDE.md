# PRADYOS — Claude Code session rules

PRADYOS Sovereign Edition is a from-scratch, bare-metal, AI-native OS for x86_64.
This file is kept short on purpose; it loads in every session. The full former
CLAUDE.md (invariants, history, old backlog tables) is preserved at
`docs/archive/CLAUDE-2026-10-17.md`. Read it **only when a task needs it**
(index: `docs/archive/README.md`).

## First actions, every session

1. Call `graph_session_primer` (pradyos-graph MCP; CLI: `node tools/graph_mcp/server.js primer`).
2. Read `docs/VISION.md` (the operator's vision; it wins on conflicts).
3. Read `SESSION_HANDOFF.md` (current state only).
4. Read issue #45 in full, including every owner comment (`prady4the4bady`). The **newest** owner comment wins over anything older, including this file.
5. Continue from the next unticked item in `docs/V1_MASTER_CHECKLIST.md`.

## Authority and work order

- Issue #45 owner comments are the standing authorization (6177490081, 6177525415, 6195615129, 6199670683, 6199872798, 6200777349, 6201120568, 6201467383, 6201619419, 6229808666, 6233854639, 6256077528, 6256365961, 6282431738, 6301435736, 6594914166, 6618228303, 6647074754, 6655226539, 6761846242, 6983608675, 6993979920). 6993979920 (Nov 19) is the standing instruction for the rest of V1: build every chunk in checklist order and merge each PR yourself under the five conditions of 6594914166; it lists what still waits for the operator.
- Work order is `docs/V1_MASTER_CHECKLIST.md`. C11.1 (Rust and build system) stays **last** in build order.
- Before each step and before each merge, re-check #45 for new owner comments and follow them first.
- Never idle while an unblocked item exists. Stack the next item while CI runs.
- If something blocks you, post one comment on #45 with the exact blocker, then continue with the next unblocked item. Never work around a permission refusal.
- No `v1.0.0` tag and no promotion to `main` until blocks A to K are done and the release order in 6177525415 is satisfied.

## Merge rule (6229808666 item 1; supersedes the old three-greens rule)

- Merge a PR when **one** full `pradyos-ci` run is green on its **exact head SHA**. Do not start extra runs on a SHA that already has a run.
- Use a **merge commit**, not squash (6177490081).
- A new gate merges only after its mutants have been run in CI and **shown red**. A gate never seen red proves nothing.
- After every merge:
  - tick `docs/V1_MASTER_CHECKLIST.md` and record the merge SHA;
  - update `SESSION_HANDOFF.md` (short form);
  - post one short status comment on #45 (merged, open, approximate tokens used, graph_* calls made).
- The gh GraphQL API is blocked. Use REST:
  - mark ready: `POST repos/{o}/{r}/pulls/{n}/ccr/ready_for_review`
  - merge: `PUT .../pulls/{n}/merge` with `merge_method=merge` and `sha=`

## Non-negotiables

1. **Root-cause fixes only.** No fix without a named mechanism from a real failing artefact.
2. **Design before code.** Write the DDR, then implement.
3. **Every new gate gets a mutation check.** Mutants must land on different arms. Check every arm for vacuity *before* writing it: would it pass on the unfixed tree?
4. **Zero warnings at `-Werror`.** Never suppress; fix the cause.
5. **Measured evidence in every claim.** Every claim carries a CI run link or is labelled "not verified".
6. **Honesty labels:**
   - every feature is labelled gated (name the gate), emulated-verified, or not verified on real hardware;
   - never label anything ASI;
   - no quantum speedup claims;
   - never claim an open defect (U1, U2, U3, OPEN-1, OPEN-2) is closed without review.
7. **No weakened assertions, no skipped gates, no deleted gates to get green.** A failing gate means stop and fix.
8. **Clean repo at all times.** Gate logs go under `build/gatelogs/`, never `/tmp`.
9. **`GLOBAL_FORBIDDEN` (in `tools/qemu_runner/boot_test.sh`) is append-only.**
   - Insert new entries BEFORE the final list line.
   - Never put a comment inside its `printf`.
   - Verify after any edit with `source <(sed -n '/^GLOBAL_FORBIDDEN=/,/current FAIL.)"$/p' tools/qemu_runner/boot_test.sh)`; the count must be **79** (DDR-1215 P1 added the 79th, `[probe] REFUSED`).
10. **DDR numbers.** Before allocating, confirm the number is unused in BOTH `docs/ddr/` and `docs/decisions/` (`ls docs/ddr docs/decisions | grep DDR-<N>`). Free range: **DDR-1178+**.
11. **`kmalloc` does not zero.** Every new `struct tcb` field needs an explicit initialiser in `sched_create_state`.
12. **One QEMU at a time.** Pre-flight check: `pgrep -f "[q]emu-system-x86_64"`.
13. **Before every commit:** `bash tools/ci/hygiene_check.sh` must pass all eleven checks, and `make smoke-shell` must pass 5/5 locally when the kernel changed.
14. **An address does not identify a binary.** Resolve every RIP against its own binary's `kernel.elf`, using python3 (`tools/ci/sym_at.sh`), never awk.
15. **Performance claims need a denominator.** Under TCG, report static instruction counts, not speedups.

## Hard-won facts (full list in the archive, §INV)

- **Build:**
  - `build/kernel.bin` depends on the sources, not on the `.o` files or `KCFLAGS` (`Makefile:490`): a `-D` flag alone does not rebuild it, and removing `.o` files does not either. Touch a kernel source first, then verify by **hash**, never by size (CodeRabbit on #124).
  - `TIMEOUT_S=<n> make smoke-x` is ignored; use `make TIMEOUT_S=<n> smoke-x`.
  - `kputhex` already prints `0x`; `kprintf` does not exist.
- **Size:** `kernel.bin` is **1,876,440 B** against the 1,900,544 B size gate — **24,104 B of headroom** in the default build (DDR-1183 Amendment 6: 58 stage-2 chunks; A2's 4 MiB kernel window, ceiling phys 0x800000, is unchanged). Printed by CI on `722a349`, the head merged as `4d1e19e` (#193, DDR-1214), run [48742548346](https://github.com/prady4the4bady/Prady4OS/actions/runs/48742548346): `kernel: build/kernel.bin (1876440 bytes)`. **The `LOCKDEP=1` build binds:** 1,896,920 B in the same run (`flag-gates (smoke-lockdep)`) — **3,624 B of headroom**, and only **121 B of `.text` slack** before its next 4 KiB page, which would take it to 1,901,016 B, over the gate (local measurement on the merged tree, end of the last `.text` symbol against the page boundary; not printed by CI). `RCU_TORTURE=1` is also 1,896,920 B (`flag-gates (smoke-rcu)`); `ZANCHOR_TEST=1` printed 1,876,440 B (`flag-gates (smoke-zanchor)`). The flag builds run the same `-le 1900544` check in `make image`. How to get room back is the operator's decision (#45 7604548717).
- **NSI:** max defined 131 on this branch (130 `SYS_MLOCK`, 131 `SYS_MUNLOCK`, DDR-1190 A5, C2.1 P4a; 129 `SYS_MEM_SOFTLIMIT`, DDR-1190 A4.4, C2.1 P3; 128 `SYS_PCACHE_PROBE`, 126 `SYS_FSYNC`, 127 `SYS_SYNC`, DDR-1190 Amendment 3, C2.1 P2; 125 `SYS_SWAP_PROBE`, DDR-1190 A1.12; 124 `SYS_PSI`, DDR-1188 Amendment 6; 122 `SYS_SCHED_SETSCHED`, 123 `SYS_SCHED_GRANT`, DDR-1188 Amendment 4; 120 `SYS_CLOCK_GETTIME`, 121 `SYS_NANOSLEEP`, DDR-1188 P1 and Amendment 1); 119 is `SYS_MSYNC` (DDR-1178 A4), 112–115 are DDR-1178 A2 SysV (#78), 116 `SYS_SHM_OPEN` is DDR-1178 A3 (#80), 117 `SYS_FUTEX`, 118 `SYS_SCHED_CPU`, so next free is 132 (verify against `kernel/syscall/syscall.h`). `MAX_SYSCALLS` is 192 (DDR-1190 A3.12).
- **Boot:** PT_HI is implemented twice, in `boot/stage2/stage2.asm` and `boot/uefi/loader.c`; change both together. Since DDR-1183 A2 it is two PT pages (a 4 MiB window, 0x400000..0x800000), and `vmm_protect_kernel` (`kernel/mm/vmm.c`) and `kimg_base_ok` (`kernel/kimg.c`) encode the same span.
- **`[apfreeze]`** has at least five producers. Resolve its RIP before naming a cause.
- **Container limits:** `mkfs.fat` and QEMU are not preinstalled. `apt-get update && apt-get install -y dosfstools mtools qemu-system-x86` makes smoke gates boot locally (done 2026-11-13; `smoke-rcu` booted). Local runs screen; CI is the evidence.

## Open defects (do not claim closed)

- **OPEN-1, route 1:** stated OPEN (DDR-1124).
- **OPEN-2:** the double-dispatch mechanism was fixed and confirmed (DDR-1139). OPEN-2 as a whole is not declared closed.
- **U1/U2/U3:** recorded (DDR-1155), no mechanism named.
- **OPEN-12/13:** open, instrumented.

## Where things are

| Need | File |
|---|---|
| Work order and checkboxes | `docs/V1_MASTER_CHECKLIST.md` |
| What exists, with gates | `docs/FEATURE_STATUS.md` |
| Current state | `SESSION_HANDOFF.md` |
| Design records | `docs/ddr/`, `docs/decisions/` |
| History and invariants | `docs/archive/` |
| Code graph | `tools/graph_mcp/CLAUDE_GRAPH_USAGE.md` |

## Graph usage (6229808666 item 8; DDR-1176: recommended, not mandatory)

- Call `graph_session_primer` at session start.
- `graph_query` / `graph_files` / `graph_deps` are recommended before opening or editing files; plain grep is acceptable (DDR-1176 measured no token win).
- `graph_blast_radius` before a refactor or signature change. Its output is a name-matched superset: a starting list, not a reading list.
- Run `graph_rebuild` after structural changes.
- Do not add a second code-graph tool.
- Report graph_* call counts in every status comment.

## Recent DDRs (one line each; details in the DDR file)

- 1171: rollback on rejection, smoke-rollback.
- 1172: Dependabot triage (`tools/graph_mcp`).
- 1173: dispositions of open docs PRs #27, #31, #36. #31 merged (a dated audit record), #27 closed (superseded by the #45 owner orders and the checklist), #36 closed (a third status list beside `V1_MASTER_CHECKLIST.md` and `FEATURE_STATUS.md`) (see `docs/ddr/DDR-1173-open-docs-pr-dispositions.md`).
- 1174: POSIX signal semantics, smoke-sigsem; post-merge mutant evidence and syscall-exit slow-path analysis in §5–§6.
