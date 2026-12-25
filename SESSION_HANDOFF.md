# SESSION_HANDOFF — current state only

Older checkpoints are in `docs/archive/SESSION_HANDOFF-2026-10-17.md`.

## State (2026-12-25)

- **dev/phase1 tip:** `5bdb053` (#251, DDR-1188 Amendment 11: a short sleep ends on time on a busy CPU; head `10515cf`, run 51680438922; OS1 to OS4 red on their own lines, #45 comment 8057134487). Before it, newest first:
  - `11eb672` (#249, DDR-1227: `SIGKILL` ends a thread inside its own signal handler; head `b1c99b0`, run 51631531380; KH1 and KH2 red, #45 comment 8042542070).
  - `87901d1` (#247, DDR-1200 Amendment 4, test code only: `smoke-rcu` arm RE starts its clock when its waiters are ready; head `8907bc9`, run 51527787770; U8 red, #45 comment 8040314145).
  - `1e20387` (#246, DDR-1226: SFS refuses to move a directory into itself; head `07031b5`, run 51514335104; R1 to R3 red, #45 comment 8022742244).
  - `96a1455` (#245, bookkeeping), `c9d6ba6` (#244, DDR-1219 P2, the virtio-blk I/O scheduler).
  - Older merges: `docs/V1_MASTER_CHECKLIST.md` has the merge, head, run and mutants of each item, and `git log --first-parent --merges origin/dev/phase1` lists them all. The long list that stood here is in this file's history, up to `5bdb053`.
- **Open PRs:** this one. #248 (DDR-1231, credential vault) and #250 (DDR-1233, Secure Boot and signed programs) are design only and wait for the operator.
- **Next, one PR at a time, in this order.** Every branch is pushed and passes its own gate locally (QEMU, not CI evidence). Each still needs `dev/phase1` merged in, a green run on its exact head, and its mutants red in CI.
  1. Older bugs: `fix-cow-fork` (DDR-1228), `fix-exec-args` (DDR-1229), `fix-exec-mm-lock` (DDR-1230).
  2. C2.3: `c23-snap-p3` (DDR-1219 P3, snapshots), `c23-auditlog-p1` (DDR-1221, audit log on disk).
  3. `probepack-b2-first` (DDR-1215 batch 2), then C3.1: `c31-accounts` (DDR-1222 P1, Amendments 2 to 7). Batch 2 goes first because C3.1's `LOCKDEP=1` kernel is over the size gate without it.
  4. C3.2 (DDR-1225): `c32-isolation` (P1, system call filter), `c32-pidns` (P2a), `c32-hostname` (P2b), `c32-mntns` (P3), `c32-netns` (P4a), `c32-userns` (P4b), `c32-rgroup` (P5a, CPU and disk rates), `c32-memlimit` (P5b, memory), `c32-mac` (P6a, access rules), `c32-mac2` (P6b).
  5. C3.3 (DDR-1232): `c33-harden` (P1, stack canaries), `probepack-b3` (DDR-1215 batch 3), `c33-cfi` (P2, checked indirect calls), `c33-user` (P3, canaries in programs), then `c33-argon2` (DDR-1234, BLAKE2b and Argon2id; no key, and nothing uses it yet).
  6. C4.1 (DDR-1235, USB): `c41-usb` (P1 descriptors, P2 device table, P3 mouse), `c41-hub` (P4, hubs). Mass storage (P5, P6) comes next.
- **Older bugs found while building C3.2.** Fixed: DDR-1226 (#246), DDR-1227 (#249), the `smoke-rcu` deadline (#247). Open:
  - DDR-1228: after `fork`, a system call that writes into a page both processes still share returns `-EFAULT` (`vmm_user_range_ok` wants a writable page, and only a ring-3 write breaks the sharing).
  - DDR-1229: `execve` keeps the arguments of every process in one buffer, so a program can get another process's strings. Shown by a failing local boot (`PRADYOS_ARGV_PAR done=1 bad=3`).
  - DDR-1230: `execve` frees page tables that memory reclaim may be walking. From reading the code; it needs swap on a disk and little free memory.
  - DDR-1231: `vault_put` and `vault_get` (`kernel/aether/vault.c`) share a static buffer without a lock. Two sovereign callers at once can lose a stored credential while both calls return 0. From reading the code, not reproduced. It handles secrets, so no code before the operator answers.
- **Real-hardware warning:** every build before `b9dd7f8` (#242) writes to attached disks whatever they hold (DDR-1224 §1, #45 7983079366). Do not run one on a machine with disks that matter. The fix is verified under QEMU only.
- **For the audit log PR:** `/persist` is mounted only in boots that pass the test-disk marker, so an installed system writes no `AUDIT.LOG` yet. DDR-1221 must say so.
- **Recorded, not fixed:** two `vfs_mount` calls can pick the same free slot, because the search runs outside any lock. Reachable when `SYS_INSTALL` (`install.c`) mounts or unmounts while the later boot mounts run (`main.c`, `vfs_mount(2)` and `vfs_mount_virtual("pdrive")`). It needs its own DDR.
- **Waiting on the operator:**
  - #248: may the vault lock be built (#45 8024167361).
  - #250: Secure Boot and signed programs (#45 8043660652).
  - C2.3 P2, the SFS free tree (design `c23-p2-ddr` `2dbf52d`, code `wip/c23-p2` `f31ef70`): coalescing breaks the placement that arms I10, I10b and I10c assume (#45 7824376760, option A recommended). Deleting a snapshot needs it too.
  - C3.1 P2 (#45 7895512068).
  - DDR-1216 P2.4 item 3, checks on B+ tree node reads and writes; three #214 review findings depend on it.
  - DDR-1218 §12.4, the page cache after a failed write.
  - The CWE-908 review thread on #233 (4993798871).
  - Not blocking: an IPC namespace (#45 7992796401); several mutants in one CI run (#45 8024223157).
- **Lost on Dec 17, rebuilt:** a container change lost five local, never-pushed branches. P3 (#202), P4 (#203) and P5 (#207) are rebuilt and merged; DDR-1216 P1 (locks, #209) and P2 (owner and mode, #212) are rebuilt and merged.
- **Operator pre-decision on C2.2 item 3 (#45 7724035606, Dec 15):** file locking (`flock`, `fcntl`) in C2.2; owner and mode fields stored on disk now in DDR-1213's compatible-extension style, every file owned by uid 0, one on-disk change; enforcement of permissions and ACLs waits for C3.1 (accounts are not pulled forward). Stop and ask if the design needs a version bump, a trust root or a scope change. DDR-1216 may be drafted before P2c merges; open its PR when the CI cap allows.
- **Operator answers to DDR-1215 §8 (#45 7682196520, Dec 14):** S1, not another window raise; a hash-pinned pack is not a trust-root change while it adds no key, secret or signing step (stop and ask if it would become a signed or verified-boot artifact, C3.3); installed images ship without the pack. After P1: C2.2 P2b and the rest of C2.2 in DDR-1213's order, then the next checklist item.
- **Earlier tip line:** `bf93d1f` (#181, C2.1 P3, working sets), `d9151ae` (#177, C2.1 P2, page cache), `23eea36` (#175, C2.1 P1b, encrypted swap and clock reclaim, `smoke-mempressure`).
- **Newest owner orders: 7600310981 and 7600369636 (Dec 11).** I may merge #186 myself (done, one-time exception; other boot-loader, KASLR, `stage2.asm`/`loader.c` PRs still wait for the operator). Then #188, bk-185, #189, each under the five conditions, then C2.2 P1 to P5 in DDR-1213's order. Section-4 answers: yes to all three. `.claude/settings.json` (219b578) must not be changed. For any other decision: take the safest option, record it in the DDR and on #45, carry on. Before them: 7517538153 (Dec 8).
- **Merge authority (7302991087, Dec 1):** I may merge my own PRs into `dev/phase1`, kernel PRs included, under the five conditions of 6594914166. Still the operator's: boot loaders and KASLR, the capability model beyond a gated fix, any loosening of a gate, mutant or `gate_shards.txt`, `.github/workflows` and merge settings, V1 scope or checklist order, force-push or branch deletion on `dev/phase1`. After each merge: one line on #45 (PR, merge SHA, green head SHA, run link); once a day, the list of merged PRs.
- **Kernel:** default `kernel.bin` 1,868,368 B (**32,176 B headroom**); the binding build is **`LOCKDEP=1` at 1,888,848 B (11,696 B headroom)**; `RCU_TORTURE=1` 1,884,752 B; `ZANCHOR_TEST=1` 1,872,464 B. Printed by CI on `10515cf`, the head merged as `5bdb053` (#251), run 51680438922, against the 1,900,544 B gate (DDR-1183 A6, 58 chunks). Five chunks remain before the 2 MiB disk image binds at 63 (DDR-1183 A6). **Local builds, not CI,** `LOCKDEP=1`, on this tip: with DDR-1228 to DDR-1230 1,892,944 B, with snapshots the same, with the audit log 1,897,040 B (**3,504 B headroom**). The size moves in steps of 4 KiB, so one more step in any of these five PRs is 592 B over the gate. Then batch 2, which takes 110,592 B out of the kernel, goes first.
- **Standing instructions: #45 7302991087 (Dec 1, merge authority, above) and 7240686448 (Nov 28, order and working rules).** Keep building in checklist order, one feature per PR: DDR, code, CI gate, mutants red. At most 3 CI runs at once. Start the next item while CI runs.
  - **Still wait for the operator on:** drafts #68 and #85 (the operator merges them); any key, secret, credential or trust-root step (C3.3: write the DDR, open the PR, stop); C6.2 branding.
  - **Blocker rule:** a red or inconclusive gate you cannot explain, a recurrence of an unnamed failure, or a CodeRabbit finding that shows the design is wrong: one blocker comment, mark the chunk BLOCKED, take the next unblocked chunk.
- **Order now (the operator's, 6993979920 and 7062649586):** C1.4, C1.5 and C1.7 are done; C1.6 is done (P4, shared text, #216). Next is Phase 2 onward by `Needs`, starting with C2.1. C11.1 stays last.
- **#135 (open):** the `-ENOMEM` mechanism is named and fixed (#142). Arm R was green in 5 CI runs on trees with P4 and the fix; it failed 2 of 6 with P4 before it. What P4 changes to raise the rate is not explained. Close it only after repeated green runs; a recurrence is a blocker.
- **Issues open:** #135, #143 (arm C2 `net_leak_ok=0`, 1 in 202 runs, no mechanism), #116, #117, #119.
- **Review threads left open for the operator:** the Codex `docs/build_status.md` notes on #136, #138, #140, #142, #148, #150, #154 and #156 (question in #45 6948599917).
- **Follow-ups recorded, not started:**
  - **SFS and FAT32 reads outside the lookup paths** (DDR-1213 P3.3 to P3.7): `bt_insert`, `bt_delete`, `sfs_dir_walk` and the data and inode reads off the lookup chain still ignore the device result; FAT32's `rd_data`/`rd_fat` likewise. There is no block-device fault injection to gate any of it. Also a FAT32 atomic replace (a failed `fat32_rename` after the VFS's name-only unlink of a held destination leaves it unnamed, P2b and P3.7 item 2).
  - `smoke-thread` arm G's false-red rate: lowered by #227 `f21dcc4` (DDR-1181 §4.9, bounded copy window). Red once since, on mutant KH2's run [51531225615](https://github.com/prady4the4bady/Prady4OS/actions/runs/51531225615) (shard 2): `G efault=18861 midcopy=0 ms=6000`, so the page was never unmapped between the check and the copy in 6 s. Not explained further. Earlier sightings: #156's `eb210ba`, K3 run 49185424606, lk9-V20 run 50151452642, the dev/phase1 push run 50516843819.
  - `smoke-scroll` "compositor saw no wheel": seen on #193's mutant B1 and on lock mutant lk9-V24c2, run [50172884903](https://github.com/prady4the4bady/Prady4OS/actions/runs/50172884903) (shard 3, gate 4 of 24), both on changes unrelated to input. Mechanism not named: the gate prints only the last 20 serial lines, so whether and when `PRADYOS_FOCUS` appeared is lost. Candidate, not verified: `wheel_inject.sh` waits at most 60 s for `PRADYOS_FOCUS` and then injects anyway. Next step: make the failure print the `PRADYOS_FOCUS` line and the injector's timestamps (a gate-output change for its own PR). Not labelled a flake.
  - `smoke-compositor` vblk stall on #218's `350b6d3`, run [50459981167](https://github.com/prady4the4bady/Prady4OS/actions/runs/50459981167) (shard 1): `[vblk] compl wait timeout unit=2 type=4 status=255 used_idx=8220 last_used=8220 avail_idx=8221` (an SFS flush the device never consumed; DDR-1148 reading (a)). That boot attaches no ext4 drive. Not attributed to the change; no fix exists. Not labelled a flake.
  - `smoke-schedclass` arm C (`early_ok=0`): **cause named and fixed, #251 (DDR-1188 A11).** The one-shot timer woke the sleeper but asked for no switch, and a second timeout, counted in ticks, could come first. A11 I12 lists the twelve failing boots that have A10's data line; all fit. The blocker record (#45 7871541853) is marked resolved and the chunk is no longer BLOCKED. A new red of arm C is a new failure.
  - the four other waits that ignore a handlerless SIGTERM (DDR-1206 §4); `signal_deliver` acting on default-terminate signals other than `SIGKILL` while a handler is active (DDR-1206 A1; `SIGKILL` is done, #249); the surface logging DDR-1199 proposes.
  - `user/sigsemtest.c`, two Minor review findings of #249 for the next change of that file: arm G should check the status that `wait4` returns, and the wait for the handler's report should have a time limit and its own failure message.
- **Lessons:**
  - `make smoke-shell` 5/5 (CLAUDE.md, non-negotiable 13) means five runs out of five. From about #244 on I ran it once for each change. From the next kernel PR on it is five runs on the final head, and the PR text gives the count.
  - A mutant that survives in CI can mean that the arm tested nothing in that boot. OS2 survived because the one-shots never fired in arm C4's spin; the arm now counts them and goes on until five did (#251).
  - A gate must name every image it needs. `smoke-usbmouse` (not merged yet) passed only where an earlier gate had left `build/fat.img` behind; without a file system the boot starts no program.
  - Read the whole text of a review before merging, not only its threads: findings outside the diff are in the body alone, and #243 was merged with one of them unanswered.
  - A finding about a test counts too: a check that counts only one error value (`tmo=`) passed with every read failed (#244).
  - A list of "every writer" must come from reading the drivers too, not only the callers in `main.c`: DDR-1224's first version missed the NVMe driver's own write test (CodeRabbit on #242).
  - A flag passed by a launcher must be read, not just found: the test-disk marker first counted by name, so the value `0` would have allowed the writes (CodeRabbit on #242).
  - A gate that waits for a line must empty its serial log first: the first `smoke-ownerdisk` matched the previous run's log and stopped QEMU before boot.
  - When a new privilege rule lands, list every path that creates a process: C3.1 missed the two agent-spawn calls, which gave a uid-1000 caller a root child (DDR-1222 A3, never on `dev/phase1`). List every system call that reaches another process or a shared device as well: `SYS_KILL` checked no ids, and input, screen and logs were open to every uid (DDR-1222 A4, never on `dev/phase1`).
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
  - shard 2 `smoke-schedclass` arm O `io_ok=0`: red once, on mutant V9g (run 50034840783): `peak=0 polls=4`; the 16 MiB raw read ended after about 40 ms and the I/O pressure value never rose above 0. Green runs read peak 8 to 16 over 7 to 22 polls. A timing margin in arm O; not fixed.
  - shard 9 `smoke-alttab` arm A "cycling did not rotate windows": red once, on #205's `c01c195` (job 154294019203); the job keeps 20 serial lines, no mechanism named.
  - shard 3 `smoke-scroll` "compositor saw no wheel": red once, on mutant B1 (run 48742544139), green on the PR head; the job kept only 20 log lines, no mechanism named.
  - shard 8 `smoke-rqstress` "CPU stops ticking" (DDR-987 §8), seen once on #80; not fixed.
  - A pull_request run that fails for a runner outage keeps `mergeable_state` `blocked` even after a green workflow_dispatch run on the same SHA. A fresh pull_request run clears it.
  - The `github-advanced-security` check fails with "exceeded your monthly quota" (#134); not a required check.
- **Open decision:** the futex `g_ticks` deadline, A/B in #45 6571670160.

## Next

- **C2.2 is done** (#212 `0902b33`, DDR-1216 P2; locks #209 `785f3ee`). Permission enforcement and ACLs moved to C3.1 (7724035606). Follow-ups from #212: SFS B+ tree node writes do not act on the device result (put to the operator, DDR-1216 P2.4 item 3); the mount-lock order in `link_r`, `vfs_links`, `readdir_r`, `vfs_txn_begin`; `sfs_set_extra`'s unchecked write; ext4 should refuse `inode_size < 128`.
- **C2.3 (DDR-1217, DDR-1218):** P1 (files past four extents) merged as #214 `2a3c489`. P2 (on-disk free tree) is blocked on the operator's answer to #45 7824376760 (the I10 placement change). Item 2 (ext4 journaled write, DDR-1218): P1 #218, P2a #220, P2b #222, P3a #224, P3b #228, P3c #233 and P3d #235 are merged. Follow-ups from #214, waiting on DDR-1216 P2.4 item 3: the 256-run reclaim leak (P2 removes it), extent blocks bounded by device capacity, rollback of a failed overflow insert. Older-kernel limits are in DDR-1217 §4.
- **Carried from #196's review:** both Minor findings are fixed in #205 (DDR-1215 Amendment 2), merged.
- **C1.6 is done** (P4, shared text, #216 `5717dd9`). DDR-1218 P3a (#224), P3b (#228), P3c (#233, `99384cd`) and P3d (#235, `6c9f122`) are merged; TRIM is merged (#238, `0abfac1`); the double mount (#241, `007affc`) and the boot disk writes (#242, `b9dd7f8`) are fixed; the I/O scheduler is merged (#244, `c9d6ba6`); next are the PRs listed under State, in that order, then C2.3 P2 once the operator answers #45 7824376760, then Phase 2 onward by `Needs`. Cosmetic, carried: `smoke-fs-ext4w`'s PASS echo omits M5 (the sentinel list checks it). C11.1 stays last.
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
