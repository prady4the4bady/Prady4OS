# PRADYOS v1 master checklist

Operator-approved scope (issue #45, comments 6201120568, 6201467383, 6201619419):
**v1 contains the whole OS.** Claude works this file top to bottom.

## How to use this file (Claude: read first)

1. Find the first chunk whose status is not `DONE` and whose `Needs` are all `DONE`.
2. Build it. Every item needs a CI-registered gate (`smoke-*`, registered in `tools/ci/gate_shards.txt`) and a mutation check. No gate means not done.
3. Root-cause fixes only. No patchwork. Keep the repo clean and organized.
4. When the chunk's exit gate is green and merged: tick its boxes, set status to `DONE`, record the merge SHA, cut a release-candidate ISO, run the VirtualBox gate on it, post a short status comment on issue #45, update `SESSION_HANDOFF.md`.
5. Return to this file and take the next chunk. Do not stop between chunks. Do not ask the operator.
6. If a chunk is blocked: post one blocker comment on issue #45, mark it `BLOCKED(reason)`, continue with the next unblocked chunk.
7. Structure may change if a DDR records why. Update this file in the same PR.
8. Honesty labels in every status line: `gated`, `emulated-verified`, `not verified on real hardware`. Never label anything ASI. Quantum: interface plus simulator only, no speedup claims.
9. Operator order rule: C11.1 (Rust and build system) is ALWAYS the last chunk built. Do not pull it forward.

Status words: `TODO`, `IN-PROGRESS`, `BLOCKED(reason)`, `DONE`. The baseline for what already exists is `docs/FEATURE_STATUS.md`; update it as chunks complete.

Names marked `(name TBD)` for gates are placeholders; Claude chooses the real name.

---

## Phase 0. Housekeeping

### C0.1 Baseline and Dependabot
Status: IN PROGRESS. Needs: none.
- [x] Full gate run on the current `dev/phase1` tip; fix anything red at the root (run 39105021641, green)
- [x] Dependabot (DDR-1172): #19 closed (superseded by #48); merged #9 `3c1708d`, #7 `55b125d`, #8 `02ede03`, #30 `bca2795`, #33 `52b35f3`; #42 closed red (web-tree-sitter 0.25+ has no default export)
- [x] Open docs PRs #27, #31, #36: read, merge or close, record why (DDR-1173)
- [x] DDR-1171 rollback implementation on `rollback-ddr1171`: merged via #51 as `db5d701` (head `3795348` green, run 38989261040). Open owner question: the `sys_open` access-mode gap recorded in DDR-1171 is not fixed.
Exit gate: all existing gates green on one SHA; open-PR list clean.

---

## Phase 1. Kernel foundations

### C1.1 Signals and EINTR
Status: DONE. PR #52 merged `71d482e`; mutants M1–M4 shown red post-merge, gate fix and evidence in PR #53 merged `6edd623` (DDR-1174 §6). Needs: C0.1. Ref: DDR-1090, DDR-1174.
- [x] `sigprocmask`, `SA_SIGINFO`, `SIGCHLD`, `SA_RESTART`, EINTR semantics
  - Follow-up: #249 `11eb672` (DDR-1227: `SIGKILL` ends a thread that is inside one of its own signal handlers; arms G and H; head `b1c99b0`, run [51631531380](https://github.com/prady4the4bady/Prady4OS/actions/runs/51631531380); mutants KH1 red on G, run [51514650656](https://github.com/prady4the4bady/Prady4OS/actions/runs/51514650656), and KH2 red on H, run [51531225615](https://github.com/prady4the4bady/Prady4OS/actions/runs/51531225615)). Not gated: each sender of `SIGKILL` by itself, and `SIGKILL` pending together with a lower-numbered signal that has a handler. QEMU (TCG) only, not verified on real hardware.
Exit gate: `smoke-sigsem` (shard 6, strict).

### C1.2 Cross-CPU TLB shootdown
Status: DONE. Needs: C0.1. Ref: DDR-1075, DDR-1077, DDR-1177.
- [x] IPI-based TLB shootdown on unmap/mprotect: #57 `e6c2e16` (DDR), #58 `5e4ccf5` (code and gate). Gate green on 912ff68 (run 39141624725); M2 red (run 39141621302), M3 red (run 39141625093). mprotect is covered by C1.4 arm D. Emulated (TCG) only, not verified on real hardware.
Exit gate: `smoke-tlbshoot` (in-kernel probe, arms A-C, 4 CPUs; DDR-1177 Amendment 2). M2 and M3 shown red in CI before merge.

### C1.3 Shared memory
Status: DONE (P1, P2, P3 and P4 merged; P4 as #103 `8d69135`). Needs: C1.2. Ref: DDR-1038, DDR-1178.
- [x] P1 anonymous `MAP_SHARED` across fork: #63 merged as `a2ac698` (the DDR from #62 rides in the same merge). Gate `smoke-shm` (shard 0), arms A-F, green on `3c6865a` (run 39425747997). Mutants M1-M7 red on `80889fd` (DDR-1178 §4). Emulated (TCG) only, not verified on real hardware.
- [x] P2/P3 SysV and POSIX shared memory: decisions D1-D3 recorded (DDR-1178 Amendment 1, #70 merged as `2bda85d`); P2 is #78, merged as `287ae93` (head `1b51a36`, run [41581394086](https://github.com/prady4the4bady/Prady4OS/actions/runs/41581394086); S2-1 to S2-8 red per DDR-1178 A2.3/A2.4). P3 is #80, merged as `9105001` (head `e926ddd`, run [41636299964](https://github.com/prady4the4bady/Prady4OS/actions/runs/41636299964); S3-1, S3-2, S3-4, S3-5, S3-6 red on that head, S3-3 on `6943d97`, DDR-1178 A3.4). QEMU TCG only, not verified on real hardware
- [x] P4 shared file mappings with write-back: decisions D4-D5 recorded in the same amendment (#70, `2bda85d`); #103 merged as `8d69135` (DDR-1178 Amendment 4, NSI 119 `SYS_MSYNC`).
  - Head `5f8e31a`, run [41748812981](https://github.com/prady4the4bady/Prady4OS/actions/runs/41748812981).
  - `smoke-shm` arms FA–FJ, booted with `QEMU_SMP=4`.
  - S4-1 to S4-7 and S4-9 are red on their own arms (DDR-1178 A4.9). S4-2 is red on FH, so the msync TLB flush is gated.
  - **Not gated:**
    - ~~the write-back authorization-context fix: S4-8 survived, follow-up #108~~ **gated since #134 `03a3326`** (DDR-1178 §A4.10): arm FR makes the reaper do the last `mm_put`. Head `a1c2a31` green (run [43867788293](https://github.com/prady4the4bady/Prady4OS/actions/runs/43867788293)); S4-8 red on FR only (`reaper=0x00`, run [43867799425](https://github.com/prady4the4bady/Prady4OS/actions/runs/43867799425)). Not gated: a reaper release that fails for another reason than authorisation;
    - the io_uring growth refusal;
    - J/L cross-CPU false passes;
    - two concurrent first mappers.
  - QEMU TCG only, not verified on real hardware.
Exit gate: `smoke-shm` (P1 arms A-F; P2-P4 arms are added with their parts).

### C1.4 Threads and synchronization
Status: IN PROGRESS. Needs: C1.1, C1.2, C1.3. Merged: #76 `3358b35` (P1c, DDR-1181: `SYS_THREAD_CREATE`/`EXIT`, thread groups, `smoke-thread`), #91 `f0e1bb6` (P1d, DDR-1186: `SYS_SCHED_CPU`, cross-CPU arms D/E/M/G). #81 `cc99745` (P2, DDR-1181 Amendment 1: `SYS_FUTEX`), #101 `9306963` (P3a, DDR-1193: `psync.h`), #102 `ca53351` (DDR-1195: futex timeout +1 tick, FC/FF/FG witnesses; head `6f59e7c` green on run [41573162001](https://github.com/prady4the4bady/Prady4OS/actions/runs/41573162001)). #114 `97f0397` (DDR-1200, RCU design, docs only). Two defect fixes from operator #45 6761846242: #120 `9dba21f` (DDR-1202, #112: `mprotect` copies a shared private page before adding write; head `8b676d3` green on run [43139028277](https://github.com/prady4the4bady/Prady4OS/actions/runs/43139028277); mutants P1–P3 red on arms F, H, G; `smoke-shm` arm E shown not to gate the SHMEM exemption) and #118 `baac4dd` (DDR-1201, #115: the timer-tick sweep starts on the ring; head `5bb8651` green on run [43145274402](https://github.com/prady4the4bady/Prady4OS/actions/runs/43145274402); `smoke-zanchor` arms A and B; Z1 red on B, Z2 red on A, both on that head). The `map_core` guard, 6761846242 item 5: #137 `2506c94` (DDR-1203 and Amendment 1: a USER leaf is refused under a kernel-shared top-level entry or into the kernel master; `smoke-mapguard` arms G-A to G-D; head `051c112` green on run [44105667165](https://github.com/prady4the4bady/Prady4OS/actions/runs/44105667165); M1 red on G-A and G-B, M2 on G-C, M3 on G-A, G-B and G-C). QEMU only, not verified on real hardware. Every run below is on `ubuntu-24.04`, pinned by #97 `757983b` (DDR-1191). Cross-CPU TLB coherence for threads: gated (`smoke-thread` D, E, M), QEMU only, not verified on real hardware. Arm G's bounded copy window: #227 `f21dcc4` (DDR-1181 §4.9: the copier runs at least 1500 ms, then until its first mid-copy fault, at most 6000 ms; head `801dbe3`, run [50580868445](https://github.com/prady4the4bady/Prady4OS/actions/runs/50580868445); T8 and G1b red on G, #227 comment 7881898512).
- [x] futex: #81 `cc99745` (DDR-1181 Amendment 1, `SYS_FUTEX` NSI 117). `smoke-thread` arms FA–FJ green on head `547e1c5` (run [41272172932](https://github.com/prady4the4bady/Prady4OS/actions/runs/41272172932)); F2-1 to F2-8 each red on its own arm on that head (runs 41274796623, 41274798202, 41275022079, 41277251600, 41277253535, 41279654646, 41279656521, 41282177441; table in #81 comment 6554928498). Merged head `5997083` (only CI files and docs added) green on run [41299374169](https://github.com/prady4the4bady/Prady4OS/actions/runs/41299374169) attempt 2; attempt 1 failed `smoke-part` on a console line split by another CPU (DDR-1194). The known limit of DDR-1181 A1.3 (a handlerless default-terminate signal other than SIGKILL did not end a FUTEX_WAIT) is closed by #133 `0f16c16` (DDR-1206 and its Amendment 1): arms FK and FL. Head `2996628` green (run [44055028121](https://github.com/prady4the4bady/Prady4OS/actions/runs/44055028121)); F2-10 red on FK only (run [44055045345](https://github.com/prady4the4bady/Prady4OS/actions/runs/44055045345)), F2-11 red on FL only (run [44055053599](https://github.com/prady4the4bady/Prady4OS/actions/runs/44055053599)). Not done: four other waits with the same gap (DDR-1206 §4), and `signal_deliver` acting on default-terminate signals while a handler is active. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
- [x] pthreads / `CLONE_VM`, thread-local storage. Kernel part: #76 `3358b35` (`CLONE_VM` threads, per-thread TLS, CLEARTID, group exit; `smoke-thread` A, B, C, F). User-space library: #111 `2a508d5` (DDR-1197 and its Amendment 1). It is `pthr.h` on `psync.h`, gated by `smoke-thread` arms PA–PO. Head `5bab41c` green (run 42353336050); mutants R1–R8 red, each on its own arm (runs 42353410272–42361007239). Not gated: a fork during `pthr_create`, a self-detach, a read below the stack, a frame larger than one page (Amendment 1 items 9–11). ELF `__thread` is not part of it and goes with C1.6's loader. Emulated (TCG) only, not verified on real hardware.
  - **#135, an intermittent `PTHR_R` "R create" refusal (open):** #141 `a50e509` (DDR-1197 Amendment 2) makes arm R print the refusing step and its return code; head `8bcc0fa` green (run [44342915679](https://github.com/prady4the4bady/Prady4OS/actions/runs/44342915679)); no gate change, so no mutants. It named the step: `SYS_THREAD_CREATE` returned `-ENOMEM` (step 6). #142 `2ca1ea2` (DDR-1207) removes the named mechanism. The kheap large-allocation registry was full at 256 entries, because each thread holds two (its tcb and kernel stack) until its RCU grace period ends. It now holds 1024. Gate `smoke-thread` arm KL; head `473b983` green (run [44387890143](https://github.com/prady4the4bady/Prady4OS/actions/runs/44387890143)); mutant K1 red on KL (`got=182 ok=0`, run [44387887320](https://github.com/prady4the4bady/Prady4OS/actions/runs/44387887320)). #135 stays open until arm R is green over repeated CI runs. QEMU only, not verified on real hardware.
  - `execve` resets the FS base (the DDR-1197 §10 item, #110): #131 `b2181de` (DDR-1205). `smoke-execve-argv` requires `PRADYOS_EXEC_FS reset=1`. Head `942e452` green (run [43832412537](https://github.com/prady4the4bady/Prady4OS/actions/runs/43832412537)); mutant E1 red on that gate (run [43832419536](https://github.com/prady4the4bady/Prady4OS/actions/runs/43832419536)). Not changed: the user GS base. QEMU (TCG) only, not verified on real hardware.
- [x] mutex, semaphore, condition variable, barrier (DDR-1193; priority inheritance moved to C1.5, DDR-1193 D1): #101 `9306963`, `user/include/psync.h`. `smoke-thread` SA, SW, SB, SC, SH, SD green on `2bd99ca` (run [41364910443](https://github.com/prady4the4bady/Prady4OS/actions/runs/41364910443)) and on the merged head `d35da2e` (run [41384755109](https://github.com/prady4the4bady/Prady4OS/actions/runs/41384755109)). Y1–Y6 each red on its own arm (runs 41367275758, 41371310617, 41371312750, 41374490031, 41375830310, 41380005173; DDR-1193 Amendment 1). SA catches Y1 only probabilistically (one lost update); MTTCG not verified. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
- [x] RCU. Designed in DDR-1200: kernel RCU (IF-off read sides, tick-counter grace periods), first consumer the timer-tick ring sweep, gate `smoke-rcu` with mutants U1–U9 (U7, U9 and the locked increment stated possibly not gated). The code is authorized by #45 6761846242 item 3, which required #115 merged first (done: #118 `baac4dd`). Split into two parts (DDR-1200 Amendment 1). **P5a merged: #123 `3f9be84`** (the grace-period core, `smoke-rcu` arms RA/RB/RC; head `57eb09f` green on run [43395743995](https://github.com/prady4the4bady/Prady4OS/actions/runs/43395743995); U1, U2, U3 red on that head; the locked tick increment stated not gated). **P5b merged: #125 `31edffa`** (the lockless timer-tick sweep on RCU and the deferred tcb free, DDR-1200 Amendments 2–3; `smoke-rcu` arms RD/RE/RF; head `4a38f9b` green on run [43689673463](https://github.com/prady4the4bady/Prady4OS/actions/runs/43689673463); on that head U4 red on RD (`tick_lock=14061`, run 43689812721), U6 red on RF (`bad_node=3`, run 43689814920), U8 red on RE (`sat_acts_ok=0`, run 43692434958), U9 red on RF (`hold_rounds=0`, run 43695818932); U5 and U7 survived on `ba67511` and are recorded not gated in Amendment 3). P5b changes the default build (the sweep runs on every tick and `sched_free_tcb` defers through RCU); only the counters, RF hooks and poison are `RCU_TORTURE`-only. Default `kernel.bin` measured at `31edffa`: 1,638,794 B, sha256 prefix `23ff2ca01b49b863`. QEMU only, not verified on real hardware.
  - Test follow-up: #247 `87901d1` (DDR-1200 Amendment 4: arm RE makes its 64 waiters before it sets their deadline; head `8907bc9`, run [51527787770](https://github.com/prady4the4bady/Prady4OS/actions/runs/51527787770); U8 red on RE only, run [51522120922](https://github.com/prady4the4bady/Prady4OS/actions/runs/51522120922)). The default kernel is byte-identical.
- [x] deadlock detection (lock-order checking): #152 `b8ab375` (DDR-1209). A `LOCKDEP=1` build only; the shipped kernel checks nothing and is byte-identical to `dev/phase1` (local `cmp`, sha256 `26f99e18…`). Gate `smoke-lockdep` (ci.yml `flag-gates`), arms LA–LE; arm LA reads the line `ldsum` prints after freezing the checker at about 240 s. Head `b555f78` green, 19 of 19 jobs (run [44727605346](https://github.com/prady4the4bady/Prady4OS/actions/runs/44727605346)). Mutants LD1–LD7 on `677b3db` (the code head; `b555f78` is docs only), each red only in `flag-gates (smoke-lockdep)` on its own arm: LD1 on LB/LC/LE (run 44725800972), LD2 on LC (44735739624), LD3 on LD (44748203949), LD4 on LE, and LB/LC (44748207799), LD5 on LA (`LOCKDEP INVERSION`, 44725797663), LD6 on LA's order rule (44732534223), LD7 on LA's missing final line (44733069969). Not covered (DDR-1209 §6): interrupt safety, sleeping locks, ordered same-class nesting, locks taken after the freeze. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
- [x] REQUIRED (DDR-1177 Amendment 2, #45/6251086742 item 3): TLB shootdown arm D, `mprotect` read-only on one CPU makes a write on another CPU fault. #91 `f0e1bb6` (DDR-1186): green on head `a4a508a` (run [41224958867](https://github.com/prady4the4bady/Prady4OS/actions/runs/41224958867)); mutant T4 red on D only (`prot_stale=19570159`, run [41228026512](https://github.com/prady4the4bady/Prady4OS/actions/runs/41228026512)). QEMU (TCG, 4 vCPU) only, not verified on real hardware.
- [x] REQUIRED (same): TLB shootdown arm E, the user-space `munmap`/remap stale-read test with `CLONE_VM` threads. #91 `f0e1bb6`: mutant T5 red on E (`stale=9118354`, run [41228028822](https://github.com/prady4the4bady/Prady4OS/actions/runs/41228028822)). QEMU only, not verified on real hardware.
- [x] REQUIRED (same, item 5): a gate that catches DDR-1177 mutant M4 (frame freed before every CPU acked), via a poison-on-free reader thread. Owner: the agent working this checklist. M4 must be shown red. #91 `f0e1bb6`: arm M; mutant T6 (M4) red on M only (`poison=18942`, run [41230409176](https://github.com/prady4the4bady/Prady4OS/actions/runs/41230409176)). QEMU only, not verified on real hardware.
Exit gate: threads and lock gates (names TBD) incl. race stress, plus the three DDR-1177 items above.

### C1.5 Scheduler classes
Status: DONE (P1 to P6 and memory PSI merged; DDR-1188 §3 and Amendment 8). Needs: C1.4.
- [x] **P1, the time ABI** (DDR-1188 P1, Amendments 1–2): #130 `ec6187d`. `CLOCK_MONOTONIC` and `CLOCK_REALTIME` on the TSC through the vDSO (K7), `SYS_CLOCK_GETTIME` (120), `SYS_NANOSLEEP` (121), the per-AP TSC skew measurement, and gate `smoke-schedclass` arms A, B, B2 and B3.
  - Green on the final head `5317bf5` (run [43775518109](https://github.com/prady4the4bady/Prady4OS/actions/runs/43775518109)).
  - Mutants, each built on `5317bf5` and red: C1 on arm A (`back=110`, run 43790409362); C2 on arm B (`slept_ok=1`, run 43790413646); C2b on arm B2 and also B3 (`usr1_ms=5008 eintr=0`, run 43775724179); C2c on arm B3 only (`term_ms=5009`, run 43775726375).
  - Not gated: C1b (the reader's seqlock retry, A1-3) and A2-2 (the `lfence` before the reader's TSC sample).
  - P1 does not tick any of the three items below: it is only the clock part of the third. P2 (one-shot timers) to P6 (tickless) remained after it.
  - QEMU (TCG, 4 vCPU) only, not verified on real hardware.
- [x] **P2, one-shot LAPIC timers** (DDR-1188 Amendment 3): #136 `5086ec6`. `nanosleep` arms a one-shot on the LAPIC count between ticks (T1–T5: an 8-slot per-CPU table, a budget of 1 000 one-shots per thread per 1 s window, 50 µs spacing). Gate `smoke-schedclass` arms C and M.
  - Green on the final head `a10315a` (run [44087243331](https://github.com/prady4the4bady/Prady4OS/actions/runs/44087243331): `early=48 of 50`, `sleeps=1042`).
  - Mutants on `a10315a`: C3 red on arm C and on arm M (`early=6`, `sleeps=102`, run 44087238859); C13 red on arm M only (`sleeps=2040`, run 44087247529).
  - Not gated (Amendment 3): T5 spacing, the table-full path, a cancel from another CPU, the tick delay, the five review fixes. TSC-deadline mode is not built.
  - Open on review: T5's floor is measured from the previous expiry and the count rounds down (under one LAPIC count short). P3 rounds up and rewords T5 (#45 6950265363).
  - P2 does not tick the three items below either; it is the high-resolution part of the third. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
  - Follow-up, Amendment 11: #251 `5bdb053`. A one-shot wake now switches to the sleeper when an ordinary thread is running on that CPU, the tick timeout can no longer come first, and the displaced thread is charged for its time. New arms C3 and C4. Head `10515cf`, run [51680438922](https://github.com/prady4the4bady/Prady4OS/actions/runs/51680438922); mutants OS1 to OS4 red on their own lines, #45 comment 8057134487. This was the cause of arm C's `early_ok=0` failures (blocker #45 7871541853). Not gated: the guard for a CPU in the middle of a switch, the rest of the slice that the displaced thread keeps, and an idle CPU taking the thread instead. QEMU (TCG) only, not verified on real hardware.
- [x] real-time classes (FIFO, RR, deadline), with `kmutex` priority inheritance (DDR-1193 D1). **Done in P3 and P4:**
  - **P3** (DDR-1188 Amendment 4): #138 `1c4e6bc`. `SCHED_FIFO` and `SCHED_RR` ahead of the fair class on the one run queue, wake-up preemption on the tick, the 19-of-20-tick RT throttle (K2), `RES_SCHED` with `SYS_SCHED_SETSCHED` (122) and `SYS_SCHED_GRANT` (123), one-level `kmutex` priority inheritance (DDR-1193 D1).
  - Green on the final head `45e8319` (run [44217157028](https://github.com/prady4the4bady/Prady4OS/actions/runs/44217157028): D `late=0 of 50`, N `late=2 of 50`, G `w=5,5,5,5,5`, P `wait_ms=245`).
  - Mutants on `45e8319`, each red on its own arm: C4 on D (and F), C5 on E, C6 on F, C7 on G, C8 and C8b on H, C14 on N (and P), C16 on P (runs 44217188590, 44225784701, 44225787466, 44225881136, 44231915094, 44231917549, 44237822831, 44217191755).
  - Not gated (Amendment 4): cross-CPU priority, RT priority on steal, a successful grant and its spread to threads, the missed-copy fork case, transitive inheritance, priority-ordered hand-off, the higher-priority head re-queue, the T5 floor and per-window bound. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
  - **P4** (DDR-1188 Amendment 5): #140 `449cd7f`. `SCHED_DEADLINE` (policy 3 of `SYS_SCHED_SETSCHED`, no new NSI) for pinned threads: EDF in front of the RT classes, a constant-bandwidth server charged by tick sampling, the CBS wake rule, and admission at 0.90 per CPU (K4). Arms I, J and Q; the probes compile at `-Os` (the `smoke-rcu` size fix).
  - Green on the final head `b869d4e` (run [44398576450](https://github.com/prady4the4bady/Prady4OS/actions/runs/44398576450): I `rc=0,0,-16,0,0`, J `afirst=100 of 100`, Q `w=90,90,90`).
  - Mutants on `b869d4e`, each red on its own arm only: C9 on I (`rc=0,0,0,0,0`, run [44398599436](https://github.com/prady4the4bady/Prady4OS/actions/runs/44398599436)), C10 on J (`afirst=0 of 100`, run [44403448352](https://github.com/prady4the4bady/Prady4OS/actions/runs/44403448352)), C17 on Q (`w=5,5,5`, run [44407139339](https://github.com/prady4the4bady/Prady4OS/actions/runs/44407139339)).
  - Not gated (Amendment 5): deadline inheritance through a `kmutex`, the work-conserving run of a CBS-throttled thread, the wake rule's keep-the-deadline branch, `-EBUSY`/`-EINVAL` paths, share release on `tcb` free, preemption between two deadline threads. Two minor review notes (CodeRabbit on #140) are fixed on P5. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
- [x] pressure stall information (CPU, memory, I/O). **CPU and I/O done (P5); memory done after C2.1 (DDR-1188 Amendment 8):**
  - **P5** (DDR-1188 Amendment 6): #145 `fa96706`. `some` over a 100-tick sliding window: per CPU (a READY thread waiting, excluding a thread queued by its own `yield()`), and system-wide for virtio-blk reads (from submit until completion or timeout). `SYS_PSI` (NSI 124). It also carries two P4 review fixes (`rt_tick` spent budget, the `rq_pop` K2 fallback).
  - Green on the final head `40f1f39` (run [44482663825](https://github.com/prady4the4bady/Prady4OS/actions/runs/44482663825): K `load=100 idle=0`, O `peak=7 after=0`).
  - Mutants on `40f1f39`: C11 red on K (`load=0`, run [44482747067](https://github.com/prady4the4bady/Prady4OS/actions/runs/44482747067)), C11b red on K0 and O (`idle=100`, `after=51`, run [44482849701](https://github.com/prady4the4bady/Prady4OS/actions/runs/44482849701)), C15 red on O (`peak=0`, run [44488552525](https://github.com/prady4the4bady/Prady4OS/actions/runs/44488552525)).
  - Not gated (Amendment 6): the yield exclusion and its timing, I/O sampling only on CPU 0, writes and flushes, the busy-lock sample, the two carried P4 fixes, op 5 keeping its buffer after a timeout. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
  - **DDR-1208** (found reviewing P5): #148 `43d62c1`. A timed-out virtio-blk request no longer leaves the device holding caller memory: per-slot 32 KiB bounce buffers, and a timed-out slot is held until its late completion. Asked for by the operator. Green on the final head `4298fde` (run [44540005938](https://github.com/prady4the4bady/Prady4OS/actions/runs/44540005938)): `smoke-vblklate` arms Q `held=1 done_stale=0 late=1 freed=1 done_real=1` and B `via=1 sig=1`. Mutants on `4298fde`, each red on its own arm only: Q1 (`held=0`, run [44540119698](https://github.com/prady4the4bady/Prady4OS/actions/runs/44540119698)), B1 (`via=0`, run [44549127906](https://github.com/prady4the4bady/Prady4OS/actions/runs/44549127906)). Not gated (DDR-1208 §3): a real late completion after a 5 s stall, the 64-sector split, eight orphaned slots, the probe failure path. It needed DDR-1183 Amendment 1 (#147 `3971031`, stage-2 window 52 -> 53 chunks, run [44537776868](https://github.com/prady4the4bady/Prady4OS/actions/runs/44537776868)). QEMU (TCG, 4 vCPU) only, not verified on real hardware.
  - **Memory** (DDR-1188 Amendment 8): #185 `902061e`. System-wide memory `some`: a tick is stalled while a thread is in `swap_reclaim`, in the working-set repay pass (M6.1), or swapping its own page in. Each thread keeps its own depth (`tcb.psi_mem`), released at exit (M6.2). `SYS_PSI` `res` 2, no new NSI. The system-wide windows are sampled on the CPU with `is_bsp` (M6.3), and a stale slot-0 `is_bsp` is cleared when the BSP moves (M6.4). Gate `smoke-mempressure` arms Y and Y0.
  - Green on the final head `00ad2d6` (run [48462578586](https://github.com/prady4the4bady/Prady4OS/actions/runs/48462578586), 20/20; local Y `peak=100`, Y0 `after=0 held=1`).
  - Mutants on `00ad2d6`, each red on its own arm only: C18 on Y (`psi_ok=0 peak=0`, run [48462632917](https://github.com/prady4the4bady/Prady4OS/actions/runs/48462632917)), C18b on Y0 (`idle_ok=0 after=100 held=1`, run [48462635656](https://github.com/prady4the4bady/Prady4OS/actions/runs/48462635656)). Evidence comment 7575432110.
  - C18b survived on the M6 head: arm A's child was reaped before Y0 sampled, and its exit release (M6.2) repaid the leak. Since M6.5 and M6.6, arm A's child stays alive until MAIN has read Y and Y0, and Y0 requires `held=1`.
  - Not gated (Amendment 8 M4, M6): the swap-in half of the count on its own, the `mlock` fault-in path, the repay path, the exit release on correct code, the BSP at a roster index other than 0 (M6.3, M6.4), `-EINVAL` for `res` 3. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
- [x] CPU frequency and tickless timers, high-resolution clocks. **Done in P1, P2 and P6:** the clocks are P1 (`CLOCK_MONOTONIC`/`CLOCK_REALTIME` on the TSC), the high-resolution timers P2 (LAPIC one-shots); tickless is P6. "CPU frequency" is a CPUID report only (`[cpufreq] hwp= eist=`, HWP and EIST bits), with no frequency control (DDR-1188 A7 T8).
  - **P6** (DDR-1188 Amendment 7): #150 `0ae6251`. An idle AP stops its tick for at most 1 s (`NOHZ_MAX_TICKS`), counting to the earliest sleeper's deadline when that comes first; the BSP never stops. The clock catches up by `max(k, 1)` ticks, PSI records the skipped ticks as unstalled, and RCU treats a stopped CPU as quiescent. Probe-only ops 6–8 of `SYS_SCHED_CPU` (isolate, timer-interrupt count, timed `synchronize_rcu`). Gate `smoke-schedclass` arms L, L1, L2.
  - Green on the final head `304a781` (run [44687523048](https://github.com/prady4the4bady/Prady4OS/actions/runs/44687523048)).
  - Mutants on `304a781`, each red on its own arm only: C12 on L (run [44687627569](https://github.com/prady4the4bady/Prady4OS/actions/runs/44687627569)), C12b on L1 (run [44687624768](https://github.com/prady4the4bady/Prady4OS/actions/runs/44687624768)), C12c on L2 (run [44691904269](https://github.com/prady4the4bady/Prady4OS/actions/runs/44691904269)).
  - L1 was redefined after C12b survived on the previous head `d83db5b` (run 44676499866): with a 20 ms sleep, nanosleep's tick backstop woke the sleeper at or before its deadline, so the arm could not see whether the stop counted to it. L1 now sleeps 20.1 ms and needs 40 of 50 wakes under 2 ms late (DDR-1188 A7).
  - Not gated (Amendment 7): the 1 s bound as a backstop, the deadline clock and the K2 window across a stop, the PSI catch-up, the mailbox check before a stop, the CPUID report, the isolate op's drain. QEMU (TCG, 4 vCPU) only, not verified on real hardware.
Exit gate: `smoke-schedclass` (arms A, B, B2, B3, C, C3, C4, M, D, E, F, G, H, HA, N, P, I, J, Q, K, K0, O, L, L1, L2) and `smoke-mempressure` arms Y and Y0 (memory PSI).

### C1.6 Dynamic linking and loader
Status: DONE (P1 #154, P2 #156, P3a #158, P3b #166 and P4 #216 merged, DDR-1189). Needs: C1.3.
- [x] ELF dynamic loader, relocation, shared libraries, shared text pages. **P3a (the kernel half) merged:** #158 `8442c87` (DDR-1189 Amendment 3): `PT_INTERP` loaded by the kernel (the interpreter mapped page by page from the file at an 18-bit base in `[USER_PIE_TOP, USER_IMAGE_TOP)`, `AT_BASE`, no kernel relocation), L1 W^X-across-time in `mmap` and `mprotect`, and `MAP_FIXED` over the caller's own private areas. Gate `smoke-dynlink` arms F0–F6, M0–M7, D0a–D0c and D0r (shard 8). Head `4f6220d` green, 19 of 19 jobs (run [45075944820](https://github.com/prady4the4bady/Prady4OS/actions/runs/45075944820)); the code head `247f9fd` was green after one re-run (run 45011208867; shard 3 hit the console splice that #160, DDR-1210, fixes). Fifteen mutants ran on `247f9fd`, each red only in shard 8: runs #2521–#2536 (D7 on F4, M4 and F6; D7b on F2 and F6; D4' on C4 and D0r; the others on one arm each). The two conservative limits A3 recorded are lifted by **#162 `037a9e4`** (DDR-1189 Amendment 4, operator 7086434729): the write history is per page (`PTE_SW_EVERW`, PTE bit 53) and a whole-area L1 replacement sets `x_ok`. New arms F7, F8a–F8c, M8, M8p, M8r, M8w, M8n; head `a3acf52` green, 20 of 20 (run [45212716257](https://github.com/prady4the4bady/Prady4OS/actions/runs/45212716257)); twelve mutants (U, D7f, D7g, D7h, D7i, D7j, D7l, D9g, D9h, D9i, D9j, D9k; there is no D7k) on `4317d8a`, each red on its intended arms in shard 8, runs #2544–#2555 (D7g on F5, F7, F8a and F8b; U on F7 and M8; the others on one arm each). **P3b (musl's own `ld.so`/`libc.so`) merged:** #166 `bb9939d` (DDR-1189 Amendment 5). `tools/build_musl_so.sh` builds musl's shared `libc.so` with musl's own `configure` and `make` against the NSI (848,080 B, on the FAT image only); `fstat` now reports `st_dev`/`st_ino` from `vfs_ident`, the one kernel change. New `smoke-dynlink` arms D and E (a musl program bound to `libtest.so` and `libc.so`), G (a `DT_TEXTREL` library refused by the kernel's `-EACCES`) and F9 (`mprotect` W+X on a page L1 would allow); C4 re-pointed. Head `72ccc54` green, 21 of 21 (run [45450942178](https://github.com/prady4the4bady/Prady4OS/actions/runs/45450942178)). Mutants red: D10 on D, E and G; D5 and D5b on E; D8b on G; D11 at the build (`build_musl_so.sh`'s own NSI check). D8 was green on `a4de364` (L1 refuses arm G's pages anyway) and is red on F9 only on `6de58a9` (run 45388063822). QEMU (TCG) only, not verified on real hardware. **P4 (shared text pages) merged:** #216 `5717dd9` (DDR-1189 Amendment 6 and the A6.8 review fixes): a four-entry kernel cache of immutable frames (`kernel/fs/vfs/textcache.c`) shared by the interpreter mapping, `mmap` and `MAP_FIXED` replacement under the A3 `x_ok` condition, dropped after every write, truncate and name change (except `unlink_r`'s result 1, where a name remains and the inode keeps its identity and bytes; A6.8 item 4). Gate `smoke-dynlink` arms H1–H5 (shard 8). Head `9f4b08d` green, 21 of 21 (run [50446382843](https://github.com/prady4the4bady/Prady4OS/actions/runs/50446382843)). Mutants D9 to D9d on `eb15d69` and D9e rebuilt on `9f4b08d`, each red on its own arm: D9 on H1 (run 50236657337), D9b on H2 (50238653042), D9c on H3 (50243464082, also smoke-swapent O), D9d on H4 (50247853570), D9e on H5 (50450112480); evidence in #216 comment 7862470995. Not gated: the A6.7 list and the four A6.8 fixes. QEMU (TCG) only, not verified on real hardware.
- [x] user-space ASLR. **P1 (stack top and mmap base) merged:** #154 `0d464e1` (DDR-1189 Amendment 1). Gate `smoke-dynlink` arms A and B (shard 8). Head `da6ce27` green, 19 of 19 jobs (run [44778658685](https://github.com/prady4the4bady/Prady4OS/actions/runs/44778658685)). Mutants D1, D2 and D2b ran on `9b99b13`, the code head; `da6ce27` only merges docs. Each was red only in shard 8, on its own arm: D1 on A (run 44761801440), D2 on B (44761806644), D2b on B (44768583641). **P2 (static PIE: a random image base for `ET_DYN`) merged:** #156 `d397412` (DDR-1189 Amendment 2). Gate `smoke-dynlink` arm C as C1–C5 (shard 8). Head `1c2fe07` green, 19 of 19 jobs (run [44811275717](https://github.com/prady4the4bady/Prady4OS/actions/runs/44811275717)). Mutants D3–D3e ran on `1c2fe07` itself, each red only in shard 8, on its own sub-arm: D3 on C1 (run 44811388321), D3b on C2 (44811470384), D3c on C3 (44816943628), D3d on C4 (44820346006), D3e on C5 (44821635927). `ET_EXEC` images stay at their link addresses; only `ET_DYN` images move. Strength is bounded by DDR-1189 L3 (16 and 18 bits). QEMU (TCG) only, not verified on real hardware.
Exit gate: `smoke-dynlink` (shard 8).

### C1.7 KASLR
Status: DONE (DDR-1179 steps 2 to 4, rebuilt as fresh PRs per #45 7062649586 item 3, merged by the operator under K4). Needs: C0.1. Ref: DDR-1051, DDR-1179 (Amendment 4 is the recheck against the loader, user ASLR and the kernel-size changes).
- [x] the kernel image runs at a random 2 MiB slot, `s` in `[1, 510]`, in both loaders (about 9 bits).
  - **Step 2, the relocation table:** #168 `a7b8b24` (DDR-1179 A1, A4). `.kreloc` holds the `R_X86_64_64` and `32S` fields as LEB128 deltas in an 8,192 B reservation. Every build checks it twice: `kreloc.py --verify` decodes it back out of the section, and `--slide-check` relinks 2 MiB higher and requires the relocated image to be byte-identical. Head `a690ca0` green, 20 of 20 (run [45589149161](https://github.com/prady4the4bady/Prady4OS/actions/runs/45589149161)). Mutants K2-1 to K2-4 red at build time (runs 45563141034, 45563144125, 45563360435, 45563427183).
  - **Step 3, the applier, still at slot 0:** #169 `6b44a76` (DDR-1179 A2, A4.7). `boot.asm` applies the table; `kreloc_selfcheck` prints `[kaslr] table ok entries=N`. Every printer of a code address unslides (`kaslr_unslide`); W^X walks `PD[slot]` and `PD[slot+1]`. Head `2f67c22` green, 20 of 20 (run [45708057207](https://github.com/prady4the4bady/Prady4OS/actions/runs/45708057207)). Mutants K3-1 to K3-4 red (runs 45611084777, 45611169106, 45611259722, 45611345242).
  - **Step 4, slot choice:** #170 `3890e4c` (DDR-1179 A3, A4.8, A4.9). RDSEED, else RDRAND, else the TSC (`weak`, K2); the slot is printed on the serial console only (K1). Both loaders were fixed from #85's `% 511` to `% 510`: with the two-page kernel window, slot 511 would map one entry past the PD page. Review fixes in A4.9: the UEFI handoff binds RDI, RSI and RAX by constraint, four more printers unslide, `.DELETE_ON_ERROR`. Head `324a68a` green, 20 of 20, every gate booting slid (run [45750629607](https://github.com/prady4the4bady/Prady4OS/actions/runs/45750629607)). Mutants M1 to M5 ran on `926b8dc`, each red on its own arm: M1 table check (`bad=389`, run 45712055781), M2 arm B (`applied=0`, 45722479522), M3 arm C (1 distinct slot, 45722553890), M4 arm D (raw RIP resolves to `__bss_end`, 45722619693), M5 arm E (`W^X FAIL: no PD[slot]`, 45732427576).
  - Not gated: the `kheap` and `sched` printer lines (A4.9). Limits: about 9 bits, a probabilistic hurdle that any kernel-address leak defeats (raw data pointers in dumps are such a leak, §2.5); a TSC slot is labelled `weak` and not counted as protection, and in CI only the `smoke-kaslr` boots get RDSEED. QEMU (TCG) only, not verified on real hardware.
Exit gate: `smoke-kaslr` (arms A to E, 3 boots with RDRAND and RDSEED, shard 8), plus the build-time `--verify` and `--slide-check`.

---

## Phase 2. Memory and storage

### C2.1 Virtual memory extensions
Status: IN PROGRESS (design rechecked: DDR-1190 Amendment 1, #172 `5a7a0d0`; P1 is split into P1a and P1b, A1.11; A1.12 records what building P1a found). Needs: C1.3 (done). **Prerequisite merged:** #173 `a93197d` (DDR-1211). The AEAD tag is now streamed: the old 1 KiB MAC buffer gave every longer message a zero tag on both seal and open. P1a's `smoke-swapent` found it. `smoke-aead` arms L1–L4; mutants A1–A3 red. **P1a merged:** #174 `9c38e95` (DDR-1190 A1.11, A1.12; merged by the operator). Swap entry, RAM store, walkers, pin API, `SYS_SWAP_PROBE` (NSI 125), gate `smoke-swapent`. Head `fca7ac0` green 20 of 20 (run [46377082026](https://github.com/prady4the4bady/Prady4OS/actions/runs/46377082026)); mutants M14, M14b, M14c, M15, M16, M17, M18, M3b, M3c and M3d red on it (#174 comment 7277784215). QEMU (TCG) only, not verified on real hardware. **P1b merged:** #175 `23eea36` (DDR-1190 Amendment 2, A2.1–A2.20; DDR-1183 A4, the stage-2 window to 56 chunks; merged by the operator). Encrypted disk swap store, clock reclaim under memory pressure, gate `smoke-mempressure` (arms A, B, C2, C, J, D, K, M; shard 7). Head `94c59e5` green 20 of 20 (run [46622159391](https://github.com/prady4the4bady/Prady4OS/actions/runs/46622159391)). Mutants red: M3b (C2), M1 (A), M2, M3, M4 (B), M13 (M), M10 (J's floor line, run [46617728816](https://github.com/prady4the4bady/Prady4OS/actions/runs/46617728816)), M11 (`[apfreeze]` only) — #175 comments 7303269812 and 7308719808. Shown red by no mutant: the at-rest scan (arm C), arm D, arm K. QEMU (TCG) only, not verified on real hardware. **P2 merged:** #177 `d9151ae` (DDR-1190 Amendment 3, A3.1–A3.16; merged by me under 7302991087). A page cache in the VFS keyed `(mount, ident, page)`, at most 1/16 of the PMM's frames; every filesystem's writes are deferred (A3.17, operator 7324165408): an overwrite of cached pages on FAT32 and pdrive waits in the cache, and an append on FAT32, pdrive or SFS waits in a per-file append buffer (up to 64 KiB), SFS written back in its crash order (data before the record that names it); write-back by the `pcwb` thread after 5 s, `SYS_FSYNC` (126), `SYS_SYNC` (127) and unmount; `swap_frame_alloc` drops clean pages below the low watermark. Gate `smoke-pagecache` (shard 7). Head `6346466` green 20 of 20 (run [47656191078](https://github.com/prady4the4bady/Prady4OS/actions/runs/47656191078)); mutants V7, M21, M21b and M22 rerun in CI on that head, each red only on its own arms (#177 comment 7461965010). Recorded limit A3.16 (no VFS open-file references) accepted by the operator (7444821313 item 3); tracked under C2.2. QEMU (TCG) only, not verified on real hardware. **P3 merged:** #181 `bf93d1f` (DDR-1190 Amendment 4, A4.1–A4.11; DDR-1212; merged by me under 7302991087). `SYS_MEM_SOFTLIMIT` (129) sets a soft limit on the caller's resident mmap-arena pages (own process only; `fork` copies it); reclaim's first phase takes from over-limit processes before the clock ring; an over-limit mm the first phase cannot lock repays its excess at its next valid syscall (A4.10); a stopped first phase ends the pass (A4.11). DDR-1212: `sys_fork` builds the child from a syscall-entry snapshot taken before it can sleep. Gate `smoke-mempressure` arms G, G0, J and FS (shard 7; the 672 bound unchanged, 7444784660). Head `f624ce0` green 20 of 20 (run [47740645305](https://github.com/prady4the4bady/Prady4OS/actions/runs/47740645305)); mutants red in CI: M23 on G only (merged tree, run [47687507321](https://github.com/prady4the4bady/Prady4OS/actions/runs/47687507321)), M23b on G0 only, F1 on FS only (#181 comment 7471347134). Not gated: M23c (repayment, timing-dependent) and A4.11 (no arm fails the device). QEMU (TCG) only, not verified on real hardware. **P4a merged:** #183 `72468c0` (DDR-1190 Amendment 5, A5.1–A5.4; merged by me under 7302991087). `SYS_MLOCK` (130) and `SYS_MUNLOCK` (131) on whole pages of one private mmap area: a locked leaf carries `PTE_SW_LOCKED` (bit 55) and reclaim never evicts it; at most 16 locked pages per process; shared areas (`shm`-backed or anonymous `MAP_SHARED`) are refused; the lock survives `mprotect` and a COW break, and `fork` does not copy it. Gate `smoke-mempressure` arms H0, H, H1, H2, H5, H4, H3 (shard 7). Head `6e1d3c2` green 20 of 20 (run [47845053767](https://github.com/prady4the4bady/Prady4OS/actions/runs/47845053767)); mutants red in CI (#183 comment 7494065665): M8 on H0, H, H4, H3; M8b on H1; M8c on H2; M8d on H3; M8e on H4 and H3 (H3 through the shared page `L`); M8f on H5. Not gated: agents' `-EPERM`; the prefault's error path. QEMU (TCG) only, not verified on real hardware. **P4b merged:** #188 `94cf3b5` (DDR-1190 Amendment 6, A6.1–A6.9; merged by me under 7302991087, after #186 `411d1dd`, DDR-1183 A6, raised the size gate to 1,900,544 B). `MAP_HUGETLB` maps private anonymous areas with 2 MiB leaves (order-9 blocks, zeroed); fork copies them, munmap and teardown free them, futex and the user-range checks resolve them; they are never swapped; `mlock` in one succeeds without marking. Gate `smoke-mempressure` arms I and I0–I9 (shard 7). Head `ca2a68a` green 20 of 20 (run [48658898335](https://github.com/prady4the4bady/Prady4OS/actions/runs/48658898335)); mutants M24 and M24b–M24k red in CI on `c94fdd6`, each on its own arms (#188 comment 7585544186). Sizes printed: default 1,860,056 B, `LOCKDEP=1` 1,876,440 B. QEMU (TCG) only, not verified on real hardware.
- [x] swap device, page replacement (clock/LRU-approximation), working-set control — P1a #174 `9c38e95`, P1b #175 `23eea36`, P3 #181 `bf93d1f`
- [x] page cache with dirty-page write-back — P2 #177 `d9151ae`
- [x] huge pages, `mlock` — `mlock`: P4a #183 `72468c0`; huge pages: P4b #188 `94cf3b5`
Exit gate: `smoke-mempressure` (P1b, P3), with `smoke-swapent` (P1a) and `smoke-pagecache` (P2); P4a's arms are H0, H, H1, H2, H5, H4 and H3 in `smoke-mempressure`; P4b's (huge pages) are I and I0–I9 in `smoke-mempressure`.

### C2.2 VFS layer and file semantics
Status: DONE (permission enforcement and ACLs moved to C3.1, 7724035606). Needs: C2.1 (done). **Design merged:** #189 `5caa9e2` (DDR-1213: five phases P1 to P5; P2 lands as P2a, P2b and P2c, amendment B; the operator's answers in #45 7600369636). **P1 merged:** #191 `afe92a2` (open file descriptions shared across `fork`/`dup`/`dup2`; gate `smoke-vfs` arms O1 to O4; head `f675e2b`, run [48682405612](https://github.com/prady4the4bady/Prady4OS/actions/runs/48682405612); mutants V1, V2, V3b red on their own arms, #45 7608634684). **P2a merged:** #192 `e3999ae` (SFS free-list safety: copy-on-write free list, SJX1 journal area; arms I8 to I10c in `smoke-fs`, `smoke-part` pins; head `b8de12f`, run [48716257194](https://github.com/prady4the4bady/Prady4OS/actions/runs/48716257194); mutants V4g, V4h, V4i, V4k, V4r, V4s, V4t red, #192 comment 7614019007). **Fix merged:** #193 `4d1e19e` (DDR-1214: the ADR-032 budget proof restores the init thread's write bucket; arm I in `smoke-iso-userspace`; head `722a349`, run [48742548346](https://github.com/prady4the4bady/Prady4OS/actions/runs/48742548346); mutants B1, B2 red, #193 comment 7616020936). **Size room:** the operator chose S1 (#45 7682196520): DDR-1215 design merged as #195 `db328ef` (head `6bb2d1f`, run [49170411634](https://github.com/prady4the4bady/Prady4OS/actions/runs/49170411634); docs only, not gated). **P2b merged:** #197 `4ad7f43` (the VFS inode table and orphans: an unlinked or renamed-over file stays readable through its open handles on FAT32 and SFS; arms I1, I2F, I3, I4, I4B, I7, I11, I13, I14 (FAT32) and I1B, I2S, I5 (SFS) in `smoke-vfs`, R0 in `smoke-pagecache`; head `208819e`, run [49216254414](https://github.com/prady4the4bady/Prady4OS/actions/runs/49216254414); mutants V4 to V4j, V4n, V4o, V4p2, V4q red on their own arms, #197 comment 7733351563). **P2c merged:** #200 `de3e30b` (SFS truncate reclaim and a crash-safe orphan list: a shrinking `truncate` frees its runs, an unlinked file still open is freed at the next mount; arm I6 in `smoke-vfs`, I12, I12b, I12c in `smoke-fs`; head `48cec18`, run [49545515501](https://github.com/prady4the4bady/Prady4OS/actions/runs/49545515501); mutants V4r, V4e, V4l, V4m red on their own arms, #200 comment 7792287273). **Item 3 design merged:** #201 `1e569dd` (DDR-1216, the operator's pre-decision #45 7724035606: `flock` and `fcntl` record locks; owner, group and mode stored on SFS with uid 0, enforcement waits for C3.1; P1.1 to P1.5 and P2.1; head `13023a0`, run [49957257505](https://github.com/prady4the4bady/Prady4OS/actions/runs/49957257505); docs only, not gated). **P3 merged:** #202 `3b6fa7d` (a per-mount name cache for SFS and FAT32; arms D1 to D3S and D4S in `smoke-vfs`; head `bb17034`, run [50007001110](https://github.com/prady4the4bady/Prady4OS/actions/runs/50007001110); mutants V8, V7, V6, V7c red, #202 comment 7801717321; P3.4 to P3.7, read errors on the lookup and type-check paths, not gated). **P4 merged:** #203 `10baa5b` (mount points `/fat`, `/sfs`, `/ext4`, `/persist`, routed only for sovereign threads until C3.1 (P4.5); a cross-filesystem rename returns `-EXDEV`; arms M1, M2, M3, M3B, M3C, M5 in `smoke-vfs`; head `3d71ce6`, run [50034808617](https://github.com/prady4the4bady/Prady4OS/actions/runs/50034808617); mutants V9, V10, V9b, V9c (on `95d23bc`) and V9d, V9e, V9f, V9g (on `3d71ce6`) red on their own arms, #203 comment 7806398623; the `/ext4` filesystem-name check at bind time is not gated). **P5 merged:** #207 `e6570e0` (hard links: `SYS_LINK` 132, SFS keeps extra names in `sfs_inode.reserved0`, unlink and rename of a name with others lower the count instead of freeing; FAT32 and pdrive `-EPERM`, ext4 `-EROFS`; `fstat` reports `st_nlink`; arms L1 to L9 in `smoke-vfs`; head `7d224d5`, run [50080597840](https://github.com/prady4the4bady/Prady4OS/actions/runs/50080597840); mutants V11 to V17 red on their own arms, #207 comment 7814210574; P5.4, a failed link-count read stops SFS `unlink`, `rename` and `link` before any change with `-EIO`, or `-ENOMEM` when no page is free; `rename` and `link` return that code, `unlink` reports `-ENOENT` because `sys_unlink` collapses every backend error (`kernel/syscall/sys_file.c`); `fstat` falls back to 1; not gated). **Fix merged:** #205 `425cbf1` (DDR-1215 A2: the probe-pack loader retries after a failed page allocation, and the runner escapes commas in the pack path; head `47b27fd`, run [50060306653](https://github.com/prady4the4bady/Prady4OS/actions/runs/50060306653); not gated). DDR-1213 P1 to P5 are all merged. **DDR-1216 P1 merged:** #209 `785f3ee` (`flock` and `fcntl` record locks on FAT32 and SFS: shared and exclusive `flock`, byte-range `F_SETLK`/`F_SETLKW`/`F_GETLK` with splitting and merging, deadlock refusal `-EDEADLK`, release on close and exit, at most 256 records system-wide and 32 POSIX records per process; arms FL1 to FL16 in `smoke-vfs`; head `ae04eca`, run [50134686777](https://github.com/prady4the4bady/Prady4OS/actions/runs/50134686777); mutants V18 to V24e red on their own arms, #209 comment 7824869404; P1.10.1 and P1.10.2, the reference count across a sleep and a flock grant clearing its description's own records, not gated). **Next:** DDR-1216 P2 (owner and mode). QEMU (TCG) only, not verified on real hardware. **Room made:** #196 `57f4efa` (DDR-1215 P1, the operator's S1 choice in #45 7682196520: the eight crypto-vector probes moved out of `kernel.bin` into a hash-pinned fw_cfg probe pack; gate `smoke-probepack` arms P, PX, PX2, PA; head `3ef01c7`, run [49180017189](https://github.com/prady4the4bady/Prady4OS/actions/runs/49180017189); mutants K1, K2, K3 red on their own arms, #196 comment 7684237214).
- [x] one VFS over FAT32, SFS, ext4; inode and dentry caches; hard links. Mount points #203 `10baa5b`, inode table #197 `4ad7f43`, name (dentry) cache #202 `3b6fa7d`, hard links #207 `e6570e0`. Hard links exist on SFS only: FAT32 has no on-disk form for them (`-EPERM`) and ext4 is mounted read-only (`-EROFS`).
- [x] open-file references in the VFS: #197 `4ad7f43` (DDR-1213 P2b: an unlinked or renamed-over file stays readable through its open handles on FAT32 and SFS; arms I1, I2F, I3, I4, I4B, I7, I11, I13, I14 (FAT32) and I1B, I2S, I5 (SFS) in `smoke-vfs`) and #200 `de3e30b` (P2c: the SFS orphan list frees it at the next mount). This closes the DDR-1190 A3.16 limit for FAT32 and SFS.
- [x] permissions, ACLs, file locking. File locking #209 `785f3ee` (DDR-1216 P1: `flock` and `fcntl` record locks, `smoke-vfs` arms FL1 to FL16; head `ae04eca`, run [50134686777](https://github.com/prady4the4bady/Prady4OS/actions/runs/50134686777)). Owner and mode stored on SFS, all uid 0, `SYS_FCHMOD` 135: #212 `0902b33` (DDR-1216 P2 to P2.4; arms W1, W2, W4, W5 in `smoke-vfs` and W3k in the SFS self-test; mutants V25 to V27 red on their own arms; head `0c7a942`, run [50198682337](https://github.com/prady4the4bady/Prady4OS/actions/runs/50198682337)). **Moved to C3.1 by the operator (7724035606):** permission enforcement and ACLs; the ACL storage question is open (DDR-1216 §6). Not gated: the stored uid and gid, and the P2.3/P2.4 error paths. Follow-ups: SFS B+ tree node writes unchecked (put to the operator, DDR-1216 P2.4 item 3); the mount-lock order in `link_r`, `vfs_links`, `readdir_r`, `vfs_txn_begin`; `sfs_set_extra`'s unchecked write; ext4 should refuse `inode_size < 128`.
Exit gate: `smoke-vfs` (O, I, FL and W arms) and the SFS self-test arms in `smoke-fs-sfs-rw`.

### C2.3 Filesystem completion
Status: IN PROGRESS. Needs: C2.2 (done). **Design:** DDR-1217 (SFS large files and free tree, P1 and P2).
- [ ] SFS large files (> 16 KiB), SFS on-disk free tree. Ref: DDR-1100.
  - Large files done: #214 `2a3c489` (DDR-1217 P1: extents past the fourth live in B+ tree overflow records; arms X1 to X6 in `smoke-vfs-bigwrite` and `smoke-fs-sfs-rw`; mutants V30 to V35 red on their own arms, #214 comment 7833597791; head `ade5913`, run 50241789235). Review fixes §2.10 A to I are not gated (no boot test fills an SFS volume, boots an older kernel or mounts a malformed image).
  - Free tree (P2): blocked on the operator's answer to #45 7824376760.
- [ ] ext4 write (journaled)
  - P1 done: #218 `36387b3` (DDR-1218 P1 with Amendments 4 to 6: journaled `fchmod` and in-place overwrite, JBD2 replay at mount, wrap-aware revoke, `_extra` times, journal geometry checks; `smoke-fs-ext4w` arms E1 to E8, C1, J1 to J4; head `00691cd`, run [50467630353](https://github.com/prady4the4bady/Prady4OS/actions/runs/50467630353); mutants W1 to W7 and W19 to W22 red on their own arms, #218 comment 7866398253). Not gated: the `s_start` refusal, the second-writable-mount refusal. §12.4 (cache after a failed write) waits for the operator.
  - P2a done: #220 `ed5e5f4` (DDR-1218 Amendment 7 and its corrections: journaled block allocation, growing writes and truncate; head `3063afd`, run [50488232180](https://github.com/prady4the4bady/Prady4OS/actions/runs/50488232180); mutants W8 to W18 and W8b red on their own arms, #220 comment 7871406031). W18 also reddened `smoke-schedclass` arm C (`early_ok=0`), recorded unexplained, not called a flake.
  - P2b done: #222 `fb866ae` (DDR-1218 Amendment 8 and review fixes §15.8 to §15.11: journaled create, unlink, the orphan list and mount-time orphan recovery; head `6391156`, run [50549039173](https://github.com/prady4the4bady/Prady4OS/actions/runs/50549039173); mutants W23 to W32 and W32b red on their own arms, #222 comment 7876768715). Not gated: §15.9 fixes 1 to 7 (3 needs a second image without `filetype`, 7 changes a value no arm reads), §15.10 and §15.11. W29 and W32 also reddened `smoke-schedclass` arm C (`early_ok=0`), recorded unexplained, not called a flake.
  - P3a done: #224 `5c44858` (DDR-1218 Amendment 9: journaled `link` and `rename`; head `76243db`, run [50557166518](https://github.com/prady4the4bady/Prady4OS/actions/runs/50557166518); mutants W33 to W38 red on K2, K3, Q1, Q2, Q3, Q4, #224 comment 7879579574; the two review fixes, §16.7, ride P3b, not gated).
  - P3b done: #228 `9aaf86b` (DDR-1218 Amendment 10 with §16.7, §17.7 and §17.8: `mkdir` and removing an empty directory; head `f6bc0c7`, run [50628394354](https://github.com/prady4the4bady/Prady4OS/actions/runs/50628394354); mutants W39 to W44 and W44b red on H14, H15, H16, M3, M3B, M2 and M5, #228 comment 7887962777; review fixes not gated). QEMU (TCG) only, not verified on real hardware.
  - The §17.7 item 2 follow-up (VFS functions reading `m->fs` before the live mount lock): #230 `4d806ae` (DDR-1220 A1 and A2; head `2077992`, run [50616037648](https://github.com/prady4the4bady/Prady4OS/actions/runs/50616037648); not gated). A3 (mount slot written under the mount lock): #231 `2723bbb` (head `58790a6`, run [50641183568](https://github.com/prady4the4bady/Prady4OS/actions/runs/50641183568); not gated).
  - P3c done: #233 `99384cd` (DDR-1218 Amendment 11 with §18.10 to §18.12: depth-1 extent trees, mkdir/unlink path fixes, unwritten extents read as zeros; head `cc76152`, run [50681422634](https://github.com/prady4the4bady/Prady4OS/actions/runs/50681422634); mutants W45 to W52 and W58 to W62 red on their own arms, #45 comment 7896535379). W59 also reddened `smoke-schedclass` arm C (`early=10 of 50`), recorded unexplained, not called a flake. CodeRabbit's CWE-908 thread (4993798871) stays open for the operator; the fix is gated by U1 and W61. QEMU (TCG) only, not verified on real hardware.
  - P3d done: #235 `6c9f122` (DDR-1218 Amendment 12 with §19.6 to §19.13: read-side checksum verification, superblock bounds, replay keeps the mounted geometry, BIGALLOC stays read-only; DDR-1055 Amendment 1, SFS self-test lines through `kline`; head `65afa07`, run [50747745804](https://github.com/prady4the4bady/Prady4OS/actions/runs/50747745804); mutants W53 to W57 and W63 red on V1 to V6, #235 comment 7908541693). Not gated: §19.6, §19.7, §19.8 items 2 and 3, §19.9 items 1 and 2, §19.10, §19.11 item 1, §19.12 item 1, §19.13, DDR-1055 A1. W53 also reddened `smoke-schedclass` arm C (`early=0 of 50`), recorded unexplained, not called a flake. QEMU (TCG) only, not verified on real hardware.
  - Item 2 is done except §12.4, which waits for the operator. Item 3 is in progress below; then the audit log (`c23-auditlog-p1`, DDR-1221) for item 4.
- [ ] snapshots (copy-on-write), TRIM, I/O scheduler
  - TRIM done: #238 `0abfac1` (DDR-1219 P1 with §3.7 and §3.8: `SYS_FSTRIM` 137, virtio-blk discard, SFS returns its free runs to the device; `smoke-trim` arms T0 to T3 and `smoke-fs-sfs-rw` arm T4; head `c3d3f98`, run [51245979176](https://github.com/prady4the4bady/Prady4OS/actions/runs/51245979176); mutants X1 to X6 red on their own arms, #238 comment 7982804561). Not gated: §3.7, a real device that completes a timed-out discard after the run is reused, and a failed commit after the drop. The double mount found in its review (DDR-1219 §3.8) is fixed by #241, below. QEMU (TCG) only, not verified on real hardware.
  - Double mount fixed: #241 `007affc` (DDR-1223: the boot's ext4 mount and `/persist` reuse a disk's live mount, `vfs_mount_shared`; a plain `vfs_mount` still makes a new context; `smoke-dmount` arms B1 and B2; head `e6ed253`, run [51279167761](https://github.com/prady4the4bady/Prady4OS/actions/runs/51279167761); mutants DM1 and DM2 red, #241 comment 7986395582). DM1 also reddened `smoke-schedclass` arm C, recorded unexplained, not called a flake. QEMU (TCG) only, not verified on real hardware.
  - Boot no longer writes to other people's disks: #242 `b9dd7f8` (DDR-1224: boot self-tests write only when the launcher passes the test-disk marker with the value `1`; otherwise disks that are not ours are neither mounted nor written and the root is a RAM disk; `smoke-ownerdisk` arms U1 to U5; head `a578927`, run [51310780286](https://github.com/prady4the4bady/Prady4OS/actions/runs/51310780286); mutants UD1 to UD6 red, one disk each, #242 comment 7992783077). UD2 also reddened `smoke-schedclass` arm C, recorded unexplained, not called a flake. Not gated: AHCI disks, an installed disk that is not the only disk (it boots to the RAM root), and seven or more disks (boot stops before user space; without the marker nothing is written). QEMU (TCG) only, not verified on real hardware.
  - I/O scheduler done: #244 `c9d6ba6` (DDR-1219 Amendment 1, P2: when every request slot of a virtio-blk disk is taken, a freed slot wakes the waiting reader with the highest priority, equals in order of arrival, and one that has watched four grants before any that has not. The slot is not reserved for the woken reader: another request can take it first; `smoke-blkslot` arms I1, I0, I2 and the `err=` line; head `d15725d`, run [51352375624](https://github.com/prady4the4bady/Prady4OS/actions/runs/51352375624); mutants IO1 to IO4 red on their own lines, #244 comment 7999478413). Not gated: a re-queued reader keeping its place, `SCHED_DEADLINE` and inherited priority, and the probe's cleanup after a read that timed out. NVMe and AHCI have no waiting list, so nothing changes there. QEMU (TCG) only, not verified on real hardware.
  - Moving a directory into itself: #246 `1e20387` (DDR-1226: SFS answers `-EINVAL`; before, the directory was lost with everything in it; `smoke-vfs` line `D5S`; head `07031b5`, run [51514335104](https://github.com/prady4the4bady/Prady4OS/actions/runs/51514335104); mutants R1 to R3 red on their own fields, #45 comment 8022742244). FAT32 and ext4 refuse to rename any directory. QEMU (TCG) only, not verified on real hardware.
  - Next: snapshots (`c23-snap-p3`, P3). Deleting a snapshot (P4) needs the SFS free tree (#45 7824376760).
- [ ] durable on-disk audit log (unblocked by SFS large files)
Exit gate: large-file, ext4-write, snapshot and durable-audit gates (names TBD).

---

## Phase 3. Identity and security

### C3.1 Accounts and authentication
Status: TODO. Needs: C2.2.
Carried from C2.2 by the operator (7724035606): permission enforcement on the owner and mode SFS stores (DDR-1216 §3, all uid 0 until now), and ACLs (the storage question is open, DDR-1216 §6).
- [ ] users, groups, login, password hashing
Exit gate: login gate (name TBD).

### C3.2 Isolation
Status: TODO. Needs: C1.4, C3.1.
- [ ] namespaces (process, network, mount, hostname, IPC, user)
- [ ] cgroups-style resource groups (CPU quota, memory limit, I/O)
- [ ] op-level syscall filtering (account for `io_uring` bypass)
- [ ] mandatory access control hooks
Exit gate: isolation and escape-attempt gates (names TBD).

### C3.3 Cryptographic platform
Status: TODO. Needs: C3.1.
- [ ] disk encryption, TPM support (measured boot, sealed keys)
- [ ] secure boot, code signing of binaries and updates
- [ ] stack canaries, control-flow integrity
Exit gate: encrypted-boot and signed-binary gates (names TBD).

### C3.4 Network security
Status: TODO. Needs: C4.2 (network stack).
- [ ] general stateful firewall and traffic shaping (beyond egress allowlist)
Exit gate: firewall gate (name TBD).

---

## Phase 4. Devices and connectivity

### C4.1 USB
Status: TODO. Needs: C1.4. Ref: xHCI keyboard gated (DDR-1167).
- [ ] hubs, mouse, mass storage, descriptors hardening
Exit gate: usb-hub, usb-mouse, usb-storage gates (names TBD).

### C4.2 Network stack
Status: TODO. Needs: C1.4. Ref: DDR-988, DDR-1104.
- [ ] IPv6, TLS, TAP, completion of deferred net work
Exit gate: ipv6, tls, tap gates (names TBD).

### C4.3 Wireless
Status: TODO. Needs: C4.2, C3.3.
- [ ] Wi-Fi, Bluetooth (honest label: not verified on real hardware if only emulated)
Exit gate: emulated wireless gate (name TBD).

### C4.4 Storage IRQ and audio
Status: TODO. Needs: C1.4.
- [ ] NVMe completion IRQ
- [ ] HDA audio and mixer
Exit gate: nvme-irq, audio gates (names TBD).

### C4.5 GPU, display, power
Status: TODO. Needs: C1.5.
- [ ] GPU acceleration path (virtio-gpu first), multi-monitor
- [ ] power management, suspend, battery
- [ ] touch and accessibility input
- [ ] printing
Exit gate: gpu, suspend, accessibility gates (names TBD).

---

## Phase 5. Platform services

### C5.1 Packages and updates
Status: TODO. Needs: C3.3, C2.3.
- [ ] package manager, content-addressed signed packages, signed atomic updates, rollback
- [ ] configuration store
- [ ] crash dumps
- [ ] i18n and locale
Exit gate: update-and-rollback gate (name TBD).

### C5.2 Virtualization
Status: TODO. Needs: C2.1, C3.2.
- [ ] hypervisor support (VT-x, AMD-V), checkpoint and restore
Exit gate: guest-boot gate (name TBD).

---

## Phase 6. Desktop and branding

### C6.1 Desktop completion
Status: TODO. Needs: C4.5.
- [ ] taskbar magnify, Horizon animated mesh, agent panel graphs (CPU sparkline, memory graph, action histogram)
- [ ] Sovereign/Manual switch polish
Exit gate: extends smoke-mode, smoke-horizon, smoke-agentpanel.

### C6.2 Original branding
Status: TODO. Needs: none (run in parallel).
- [ ] logo, wordmark, icon set from scratch in `assets/brand/`, SVG source, documented grid, stroke and radius
- [ ] no copying or tracing of any existing OS or icon pack; DDR records the rule
- [ ] icon gate: exists, fits grid, renders at 16/24/32/64 px
Exit gate: icon gate (name TBD). Operator reviews by eye before v1.

---

## Phase 7. Agent layer (AETHER)

### C7.1 Agent capabilities
Status: TODO. Needs: C3.2. Ref: Block 3.
- [ ] UI-state reading, input injection
- [ ] sandboxed shell and browser
- [x] rollback on rejection (DDR-1171): #51 `db5d701`, gate `smoke-rollback`. Emulated (TCG) only, not verified on real hardware.
- [ ] kernel policy hooks: agents propose tunings; kernel validates against fixed bounds and audits; agents never run scheduler, memory or security decisions directly
Exit gate: each capability has a gate plus a negative gate.

### C7.2 Domain agents
Status: TODO. Needs: C7.1. Ref: F#66-F#75.
- [ ] domain agents built on `user/agent_base.c`
Exit gate: one gate per agent.

### C7.3 Inference
Status: TODO. Needs: C4.2, C3.2.
- [ ] local inference (Ollama) gated where possible
- [ ] cloud inference (K1, DDR-793 now in scope) with egress and privacy gates
- [ ] quantum interface plus simulator path (K4), no speedup claims
Exit gate: cloud-bridge egress gate, privacy gate.

### C7.4 Adversarial gates
Status: TODO. Needs: C7.1.
- [ ] prompt injection, self-approval, budget overrun, egress bypass, sandbox escape
Exit gate: adversarial gate set.

---

## Phase 8. Architectures and chipset variants

### C8.1 Variants
Status: TODO. Needs: Phase 1 through 5 stable.
- [ ] x86_64 CPU-family variants (runtime dispatch beyond ERMS/NX/SMEP/SMAP/MCE)
- [ ] aarch64 and riscv64 as QEMU-gated builds (record limits)
- [ ] Apple Silicon: only what can be built and tested without hardware; else document as not verified
Exit gate: per-variant boot gate.

---

## Phase 9. Test and harden

### C9.1 Sanitizers
Status: TODO. Needs: Phases 1 to 7.
- [ ] KASAN-style, UBSAN, KCSAN-style race detection, uninitialized-memory checks, all gated

### C9.2 Fuzzing
Status: TODO. Needs: C9.1.
- [ ] coverage-guided syscall fuzzer (syzkaller-style: descriptions, VM executor, corpus, triage)
- [ ] parser and driver fuzzing (ELF loader, filesystems, USB descriptors, network stack, IPC)
- [ ] run until coverage plateaus; record hours

### C9.3 Security sweep
Status: TODO. Needs: C9.2.
- [ ] dependency and secret scanning
- [ ] every bug: root-cause fix, regression gate, mutation check
- [ ] report fuzz hours, bugs found and fixed, anything still open; never claim 'no vulnerabilities'

---

## Phase 10. Release

### C10.1 v1 ISO
Status: TODO. Needs: every chunk except C11.1 DONE, or recorded as an honestly-labelled exception.
- [ ] one release SHA, full regression green
- [ ] VirtualBox install-and-boot gate green
- [ ] readiness report on issue #45: every feature labelled gated / emulated-verified / not verified on real hardware
- [ ] tag v1.0.0, promote `dev/phase1` to `main`, attach ISO and SHA-256 to the release

---

## Phase 11. Last in build order (operator rule)

### C11.1 Rust and build system (was C8.2)
Status: TODO. Needs: C10.1. Always built last.
- [ ] Rust only where a DDR shows a measured safety or speed win
- [ ] Makefile/CMake hybrid only if a DDR justifies it
- [ ] Because this lands after hardening and the v1 tag: any merged change re-runs the C9.1 to C9.3 gates and the C10.1 release gate, and ships as a patch release (v1.0.x), never silently
Exit gate: DDR with measured results; C9 and C10 gates green again on the new SHA.
