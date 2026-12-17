# SESSION_HANDOFF — current state only

Older checkpoints are in `docs/archive/SESSION_HANDOFF-2026-10-17.md`.

## State (2026-12-17)

- **dev/phase1 tip:** `1e569dd` (#201, DDR-1216 design: file locking and owner/mode on disk; head `13023a0`, run 49957257505; docs only, not gated; CodeRabbit's two findings fixed in the design as P1.5). Before it: `de3e30b` (#200, C2.2 P2c, SFS truncate reclaim and orphan list; head `48cec18`, run 49545515501; V4r, V4e, V4l, V4m red on their own arms, 7792287273), `da007a9` (#199, bookkeeping), `4ad7f43` (#197, C2.2 P2b; head `208819e`, run 49216254414), `2e47610` (#198), `57f4efa` (#196, DDR-1215 P1, probe pack), `db328ef` (#195), `5657320` (#194), `4d1e19e` (#193), and the Dec 11 merges `e3999ae` (#192), `afe92a2` (#191), `5caa9e2` (#189), `687284e` (#190), `94cf3b5` (#188), `411d1dd` (#186).
- **Open:** #202 (C2.2 P3, name cache; head `8d62258`; mutants `mut/p3n-V6`, `mut/p3n-V7`, `mut/p3n-V8` pushed, each built with zero warnings, waiting for CI slots) and this bookkeeping PR.
- **Lost on Dec 17 and being rebuilt:** a container change lost five local, never-pushed branches: P3 (rebuilt as #202), P4 (mount points), P5 (hard links), DDR-1216 P1 (locks, FL1 to FL15) and P2 (owner and mode). Their designs survive in DDR-1213 §2 and DDR-1216. The operator chose to rebuild them in order and push each branch as soon as it builds.
- **Operator pre-decision on C2.2 item 3 (#45 7724035606, Dec 15):** file locking (`flock`, `fcntl`) in C2.2; owner and mode fields stored on disk now in DDR-1213's compatible-extension style, every file owned by uid 0, one on-disk change; enforcement of permissions and ACLs waits for C3.1 (accounts are not pulled forward). Stop and ask if the design needs a version bump, a trust root or a scope change. DDR-1216 may be drafted before P2c merges; open its PR when the CI cap allows.
- **Operator answers to DDR-1215 §8 (#45 7682196520, Dec 14):** S1, not another window raise; a hash-pinned pack is not a trust-root change while it adds no key, secret or signing step (stop and ask if it would become a signed or verified-boot artifact, C3.3); installed images ship without the pack. After P1: C2.2 P2b and the rest of C2.2 in DDR-1213's order, then the next checklist item.
- **Earlier tip line:** `bf93d1f` (#181, C2.1 P3, working sets), `d9151ae` (#177, C2.1 P2, page cache), `23eea36` (#175, C2.1 P1b, encrypted swap and clock reclaim, `smoke-mempressure`).
- **Newest owner orders: 7600310981 and 7600369636 (Dec 11).** I may merge #186 myself (done, one-time exception; other boot-loader, KASLR, `stage2.asm`/`loader.c` PRs still wait for the operator). Then #188, bk-185, #189, each under the five conditions, then C2.2 P1 to P5 in DDR-1213's order. Section-4 answers: yes to all three. `.claude/settings.json` (219b578) must not be changed. For any other decision: take the safest option, record it in the DDR and on #45, carry on. Before them: 7517538153 (Dec 8).
- **Merge authority (7302991087, Dec 1):** I may merge my own PRs into `dev/phase1`, kernel PRs included, under the five conditions of 6594914166. Still the operator's: boot loaders and KASLR, the capability model beyond a gated fix, any loosening of a gate, mutant or `gate_shards.txt`, `.github/workflows` and merge settings, V1 scope or checklist order, force-push or branch deletion on `dev/phase1`. After each merge: one line on #45 (PR, merge SHA, green head SHA, run link); once a day, the list of merged PRs.
- **Kernel:** default `kernel.bin` 1,712,600 B (**187,944 B headroom**); the binding build is **`LOCKDEP=1` at 1,733,080 B (167,464 B headroom)**, printed by CI on `3ef01c7`, the head merged as `57f4efa` (#196, DDR-1215 P1), run 49180017189, against the 1,900,544 B gate (DDR-1183 A6, 58 chunks). Five chunks remain before the 2 MiB disk image binds at 63 (DDR-1183 A6.2). DDR-1215 P1 moved the eight crypto-vector probes (about 165 KB) into the fw_cfg probe pack; later batches follow DDR-1215's phases. CI and test builds attach the pack; installed and production images ship without it (operator, 7682196520). **Every boot now runs slid:** the kernel is at `KERNEL_VIRT + s·2 MiB`, `s` in `[1, 510]`. Resolve a printed code address with `sym_at.sh` as before: printers unslide (`kaslr_unslide`); raw data pointers do not. Under TCG's default `qemu64` the slot comes from the TSC (`weak`). The kernel window is 0x400000..0x800000 in two PT pages (`PD_HI[s]`, `PD_HI[s+1]`). NSI: max 131 (130 `SYS_MLOCK`, 131 `SYS_MUNLOCK`); next free 132; `MAX_SYSCALLS` 192. PTE software bits: 9 COW, 10 SHARED, 11 DYING, 52 SHMEM, 53 EVERW (DDR-1189 A4), 55 LOCKED (DDR-1190 A5). DDR numbers: next free is 1217 (1216 is DDR-1216, C2.2 item 3). Before allocating a DDR for a checklist item, search `docs/ddr` and `docs/decisions` for that item's ID first.
- **Standing instructions: #45 7302991087 (Dec 1, merge authority, above) and 7240686448 (Nov 28, order and working rules).** Keep building in checklist order, one feature per PR: DDR, code, CI gate, mutants red. At most 3 CI runs at once. Start the next item while CI runs.
  - **Still wait for the operator on:** drafts #68 and #85 (the operator merges them); any key, secret, credential or trust-root step (C3.3: write the DDR, open the PR, stop); C6.2 branding.
  - **Blocker rule:** a red or inconclusive gate you cannot explain, a recurrence of an unnamed failure, or a CodeRabbit finding that shows the design is wrong: one blocker comment, mark the chunk BLOCKED, take the next unblocked chunk.
- **Order now (the operator's, 6993979920 and 7062649586):** C1.4, C1.5 and C1.7 are done; C1.6 is done but for P4 (shared text, needs C2.1). Next is Phase 2 onward by `Needs`, starting with C2.1. C11.1 stays last.
- **#135 (open):** the `-ENOMEM` mechanism is named and fixed (#142). Arm R was green in 5 CI runs on trees with P4 and the fix; it failed 2 of 6 with P4 before it. What P4 changes to raise the rate is not explained. Close it only after repeated green runs; a recurrence is a blocker.
- **Issues open:** #135, #143 (arm C2 `net_leak_ok=0`, 1 in 202 runs, no mechanism), #116, #117, #119.
- **Review threads left open for the operator:** the Codex `docs/build_status.md` notes on #136, #138, #140, #142, #148, #150, #154 and #156 (question in #45 6948599917).
- **Follow-ups recorded, not started:**
  - **VFS open-file references** (operator #45 7444821313 item 3): a tracked item under C2.2, with a new DDR after C2.1. Until then the DDR-1190 A3.16 limit (after unlink plus create, a stale handle sees the new file) is ACCEPTED as recorded for C2.1 P2.
  - `smoke-thread` arm G's false-red rate. It needs at least one mid-copy fault, and the count per run varies from 3 to 14 in CI. It read 0 on #156's `eb210ba` (comment 7049823991) and again on mutant K3's run [49185424606](https://github.com/prady4the4bady/Prady4OS/actions/runs/49185424606) (shard 2, `midcopy_ok=0`; K3 changes only the absent-pack branch, which `smoke-thread` never reaches). Making G run until a hit or a time bound is a gate change for its own PR.
  - the four other waits that ignore a handlerless SIGTERM (DDR-1206 §4); `signal_deliver` acting on default-terminate signals while a handler is active (DDR-1206 A1); the surface logging DDR-1199 proposes.
- **Lessons:**
  - A probe that sets per-thread state to prove a refusal must give that state back. DDR-1214: the ADR-032 proof left the init thread's write bucket empty and stamped with the current tick, so its next writes in that tick failed; on the ISO's fast ramdisks that lost the boot ELFs. It showed only as an unrelated mutant's (V4t) shard 0 red.
  - A cleanup path can repay a mutant's damage before the arm reads it: C18b survived on the M6 head because arm A's child exited before Y0 sampled, and the exit release (M6.2) lowered the leaked count. Keep the actor alive until the check has read (M6.5), and make the check prove it was (`held=1`, M6.6).
  - `SYS_WAIT4` with `WNOHANG` returns `-EAGAIN` for a running child here, not 0 (`sys_wait.c:50`). A poll that stops on any negative result stops at once (my first M6.6 draft, caught locally).
  - Read a review finding's whole path before writing the correction: my first A6.7 text said a small `mlock` in a huge area got through; CodeRabbit showed `swap_leaf_mark_locked` refused it too.
  - Two arms on one page share state: a mutant that breaks the first can red the second too (M8e reds H3 through page `L`). Predict a mutant's arms from the state each arm reads, not from the code path each arm names.
  - Never `git commit -a` in a worktree whose `third_party/musl` and `third_party/lwip` are symlinks: it stages them. Name the files.
  - Commit a DDR on its own, before the code it governs (AGENTS.md). Codex flagged #173 for landing both in one commit.
  - A gate that tampers must reach the cipher's real length. RFC vectors are short, and the AEAD's 1 KiB fail-open passed all of them; only `smoke-swapent`'s 4 KiB pages exposed it (DDR-1211).
  - A merge that applies cleanly can still be wrong: #85's `loader.c` merged without a conflict into a tree whose kernel window had grown to two PT pages, and kept drawing slot 511, which maps past the PD page (DDR-1179 A4.8). Recheck every bound a merged hunk depends on.
  - A sweep that goes by name misses printers: A4.4 unslid the printers called `rip`, and review found `freed_by`, `now_by`, `at`, `held_at` and `ret` after it (A4.9). Search for every printed value that can hold a code address.
  - Push work as soon as it builds. A container replacement lost an uncommitted build once, and on Dec 17 lost five unpushed branches (P3, P4, P5, the lock code, the owner/mode code). A local commit is not safe; a pushed branch is.
  - Never `git checkout <file>` to drop a mutant from a tree with uncommitted work; revert the mutant with its own script.
  - A probe's design assumption about kernel state must be checked by running it before the gate is trusted.
  - A probe arm that a mutant can damage must restore what it snapshots whatever the call returned.
  - `hygiene_check.sh` runs `make` targets: never run it while a local gate loop is using the same build directory.
  - An arm can pass on a path the mutant does not touch. C12b survived arm L1 because `nanosleep`'s tick backstop woke the sleeper before the deadline either way (DDR-1188 A7). When a mutant survives, measure what actually ended the operation before changing a threshold.
  - In the `LOCKDEP=1` build, the hooks run on every spinlock from the first instruction of `kmain`: test the on flag before reading `%gs` (DDR-1209 D3; a mutant that read `this_cpu()` first faulted the boot).
  - Chain a commit after hygiene with `&&`, never `;`: `0bd108b` was committed while hygiene was red (a naked C `_start` in a probe; `ci-start-align-check`).
  - A gate recipe runs under `/bin/sh` (dash): no `16#` arithmetic; use `0x` literals.
  - Let reviews settle before dispatching mutants: on #156 two rounds of review fixes changed the code head, and the mutants ran three times (v1, v2, v3).
  - Before a gate run, make sure `build/` holds the default kernel: a stale `LOCKDEP=1` kernel became `smoke-lockdep`'s recorded baseline once (it failed safe).
- **Known CI defects:**
  - `SURFDESTROY FAIL: reuse slot not reused`: third sighting on `dev/phase1` `2e47610`, shard 2, `smoke-blk-integrity` (run 49208206063), recorded in DDR-1199 §2.1; unexplained, not closed.
  - shard 3 `smoke-scroll` "compositor saw no wheel": red once, on mutant B1 (run 48742544139), green on the PR head; the job kept only 20 log lines, no mechanism named.
  - shard 8 `smoke-rqstress` "CPU stops ticking" (DDR-987 §8), seen once on #80; not fixed.
  - A pull_request run that fails for a runner outage keeps `mergeable_state` `blocked` even after a green workflow_dispatch run on the same SHA. A fresh pull_request run clears it.
  - The `github-advanced-security` check fails with "exceeded your monthly quota" (#134); not a required check.
- **Open decision:** the futex `g_ticks` deadline, A/B in #45 6571670160.

## Next

- **C2.2 (DDR-1213, DDR-1216), in the operator's order (7600310981, 7682196520, 7724035606):** P1, P2a, P2b, P2c and the DDR-1216 design are merged. Next: P3 (#202), then rebuild P4, P5, DDR-1216 P1 (locks; P1.4's DDR-967 wait of 2000 ticks goes with it) and P2 (owner and mode), each with its mutants in CI, at most 3 runs at a time.
- **Carried from #196's review (Minor, both fail closed today):** `pack_init` keeps `PK_BAD` when its one-page allocation fails, so a later `probe_get` never retries and reports `why=pack` (return `-ENOMEM`, leave `PK_UNINIT`); `boot_test.sh` passes `QEMU_PROBEPACK` to `-fw_cfg` without doubling commas (`${QEMU_PROBEPACK//,/,,}`, as `QEMU_PROBES` does). Both go into DDR-1215's next phase PR.
- Then C1.6 P4 (shared text, needs C2.1), then Phase 2 onward by `Needs`. C11.1 stays last.
- **C2.1 gaps, recorded:** no mutant shows the at-rest scan (arm C), arm D or arm K red (P1b); a failing swap device is not gated (A2.18, and so A4.11); a floor regression under 16 frames is not gated (A2.20); repayment (A4.10, M23c) is timing-dependent and not gated; a thread that never makes a syscall is not made to repay. P4b: the soft limit counts evictable 4 KiB leaves only (DDR-1190 A6.7, kept on review).
- **#72 (DDR-1182, fd access mode)** is merged (`a0f864b`). Its zero-length-write Minor (`write(ro_fd, p, 0)` returns `-EBADF`) is a recorded follow-up.
- The operator closes the parked drafts (7111929379 item 5); #88 is one.
- DDR-1208 follow-up, not started: the virtqueue is not given back when a virtio-blk probe fails after queue setup (predates DDR-1208; noted on #148).

## Open blockers

- The Dependabot alerts API returns 403 to this session; triage is done with `npm audit`.
- `mkfs.fat` and QEMU are not preinstalled; `apt-get install -y dosfstools mtools qemu-system-x86` lets smoke gates boot locally for screening. CI is the evidence.
- A mutant that only changes `ZANCHOR_TEST` code must be built locally with `ZANCHOR_TEST=1` (`make build/kernel.bin ZANCHOR_TEST=1`). A mutant that only changes `RCU_TORTURE` code must be built with `RCU_TORTURE=1` (`make build/kernel.bin RCU_TORTURE=1`). The default build compiles neither. The flag reaches the compile through `KCFLAGS`, which no target depends on. `build/kernel.bin` depends on the sources, not on the `.o` files, so removing `.o` files does not force a rebuild: touch a kernel source first (the smoke targets touch `kernel/proc/rcu.c` or `kernel/proc/sched.c`) and check the result by hash. Afterwards, touch it again, run `make build/kernel.bin` without the flag, and check the default hash (CodeRabbit on #122 and #124).

## Resume prompt

Read CLAUDE.md, then this file, then issue #45 in full, including owner comments. Follow the newest owner comment first. Continue with "Next".
