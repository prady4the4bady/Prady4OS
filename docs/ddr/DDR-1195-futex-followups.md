# DDR-1195: futex follow-ups owed from #81 — a timeout that can end early, FF/FG without a blocked witness, a stale lock comment

Status: **design**. The code follows in the same PR. Platform: QEMU (TCG, 4 vCPU), `ubuntu-24.04`. Nothing here is verified on real hardware.
Owed from: #81 review (CodeRabbit thread 4435326775: one Major and one Minor finding; both deferred to a follow-up with the operator's knowledge), and my own note on `sched.c:880-883`.
Base: #101 head `d35da2e`. This PR edits the same `user/threadtest.c` and the same `smoke-thread` sentinel line, so it stacks on #101 and takes `dev/phase1` in once #101 merges.

## 1. A futex timeout can end up to one tick early (kernel defect)

**The claim.** DDR-1181 A1.1 says the timeout is "rounded **up** to 10 ms ticks (100 Hz), so a wait never ends early".

**The mechanism that breaks it.**
- `sys_futex` converts the timeout to `ticks = ceil(ns / 10 ms)` (`futex.c:193-194`).
- `sched_block_timeout` sets `block_deadline = g_ticks + ticks` (`sched.c:2553`), and the wait ends at the first tick where `g_ticks >= block_deadline` (`sched.c:2245`).
- `g_ticks` counts tick **edges**, not elapsed time. If the call lands δ before the next edge, the first counted tick arrives after only δ.
- So the real sleep is `(ticks − 1) × 10 ms + δ`, with `0 < δ ≤ 10 ms`. A 50 ms request (`ticks = 5`) can therefore end after a little over 40 ms.

**Why the gate did not see it.** FC measures with the vDSO clock, which advances in 10 ms steps on the same tick. Measured that way, every early wake looks like a whole number of ticks. FC also accepts `cms >= 40`, which passes a wake one tick early.

**The fix.** When `ticks > 0`, wait one more tick: `ticks + 1`. The sleep is then `ticks × 10 ms + δ`, which is at least the request. A zero timeout stays as it is (check the word, return `-ETIMEDOUT`, no sleep), as A1.1 specifies. This is the same choice Linux makes when it rounds a relative timeout to jiffies. **Cost:** up to one extra tick (10 ms) of latency on every timed wait.

**What the fix does not cover (CodeRabbit 4439813873): a late tick.**
- `g_ticks` is incremented in the timer IRQ (`idt.c:371`). If that CPU has IRQs masked across a tick edge, the edge is counted only when they are unmasked.
- A wait whose deadline is computed in that gap starts from a stale `g_ticks`. One edge it counts happened before the wait began, so the wait can still end early, by up to the IRQ-off time.
- The bound is therefore "never early by more than the longest IRQ-off section on the tick CPU". It is not "never early".
- Ring 3 cannot mask IRQs, so no probe can provoke the case, and **this residue is not gated**.
- Closing it needs a monotonic deadline: compare a TSC deadline in the wake check (`sched.c:2245`) as well as `g_ticks`. That needs kernel TSC calibration and a kernel-side test hook, so it belongs in its own DDR. The operator decides (#45).

## 2. FC measured below tick resolution

The vDSO clock cannot see a sub-tick early wake (§1), so FC changes how it measures:

1. **Calibrate.** The child counts `rdtsc` across three 100 ms vDSO windows, each starting and stopping on a tick edge, and takes the **median** count per ms. Ring 3 may run `rdtsc`: CR4.TSD is not set, and `user/benchtest.c` already uses it.
   - A preemption between an edge and its `rdtsc` read skews one window by up to one slice. The median throws one bad window away.
   - With a single window, a skew that overestimates the rate would make a correct kernel look early, and FC would go red on good code.
2. **Place the call just before an edge, and check the placement.** The child waits for a vDSO edge, then spins on the TSC for 9.5 ms, so the `FUTEX_WAIT` starts about 0.5 ms before the next edge. That is the worst case of §1.
   - A preemption during the spin could carry the call past the edge. The unfixed kernel would then sleep the full request and pass, which makes F2-9 vacuous on that run (CodeRabbit 4439813890).
   - So, just before the call, the child checks that 9.0–9.9 ms have passed since the edge and that the vDSO tick has not moved. If not, it re-places, up to 8 tries.
   - No placed try leaves `placed_try=0` and FC red. A misplaced trial can never count as a pass.
   - This only protects the mutant's sensitivity: on the fixed kernel, any placement sleeps at least the request.
3. **Request 55 ms** (`ticks = 6`) and require the TSC-measured sleep to be **≥ 55 ms**: it must not be early. The sentinel stays `PRADYOS_FUTEX_C timedout=-110 slept_ok=1`. `slept_ok` now means "not early", measured; it no longer means "at least 40 ms".

Expected values, with δ ≈ 0.5 ms and L = wake-to-run latency:

| Kernel | Sleep | Against 55 ms |
|---|---|---|
| fixed (`ticks + 1` = 7) | 6 × 10 + δ + L ≈ 60.5 + L | passes, with a 9 % margin for calibration error |
| without the fix (6) | 5 × 10 + δ + L ≈ 50.5 + L | fails while L < 4.5 ms |

The child prints `[thread] C ms_x100=<sleep in hundredths of a ms> tsc_per_ms=<n> placed_try=<n>`, so every run shows both margins and how many tries placement took.

**Vacuity check, before writing the arm:**
- **The unfixed tree turns FC red** whenever L < 4.5 ms.
- **The mutant can stay green** if L ≥ 4.5 ms on a loaded runner. If that happens, I will report FC as not shown red for F2-9 and redesign the arm. I will not lower the 55 ms bound below the request.

**Mutant F2-9 (new):** drop the `+1` in `sys_futex`. It should be red on FC with `slept_ok=0`.
**F2-7** (the timeout is ignored) stays red on FC: the call never returns `-ETIMEDOUT`, so `timedout=1`.

## 3. FF and FG must prove the waiter was asleep (CodeRabbit Major)

**The gap.**
- The FF/FG child sets `ready`, then calls `FUTEX_WAIT`. The parent waits for `ready` and then sleeps 100 ms on the assumption that the child is asleep (`threadtest.c` "the child is asleep").
- If `FUTEX_WAIT` returned at once, the child would exit before the wake and the kill:
  - the parent's wakes would find no waiter, so `private_isolated=1`;
  - reaping the already-dead child would give `killed_waiter=1`.
- So both arms can pass without testing a blocked waiter.

**The fix:**
- The child stores its `FUTEX_WAIT` result in a shared word that starts at 99 (`frc_f`). The value 99 means the call has not returned.
- The parent polls `SYS_GETPROCS` until the child's pid shows `THREAD_BLOCKED` (the `sy_blocked` helper from DDR-1193 Amendment 1 item 3). It checks this **before** the private wakes, and again **after** them together with `frc_f == 99`. So the wakes demonstrably met a sleeping waiter, and they did not release it.
- Then:
  - **FF** prints `private_isolated=1` only if the wakes returned 0 **and** the child is still blocked with `frc_f == 99`. The sentinel becomes `PRADYOS_FUTEX_F private_isolated=1 asleep=1`.
  - **FG** prints `killed_waiter=1` only if the child was blocked with `frc_f == 99` at the kill, **and** the kill reaped it. The sentinel stays the same.

**Vacuity check:** a tree whose `FUTEX_WAIT` returns at once now prints `asleep=0`, and FG then reports `killed_waiter=0`. That is the gap above, now red.

**Mutants:** F2-4 (PRIVATE flag ignored) and F2-5 (`sig_raise` does not wake a futex waiter) are re-run against the new arms. Each must again be red on FF or FG respectively, as CodeRabbit asked.

## 4. The stale lock comment at `sched.c:877-883`

The comment says "schedule() holds it ACROSS context_switch". That stopped being true at rq-2: the comment just below it (`sched.c:891`) says `schedule()` no longer takes `g_sched_lock`, and the #81 lock-order answer relies on that. The comment is rewritten to say what `irq_save` guards now: the ring insert and the topology paths. No code changes.

## 5. Amendments to other records (same PR)

- **DDR-1181 A1.1:**
  - "rounded **up** to 10 ms ticks …, so a wait never ends early" becomes "rounded up to 10 ms ticks, **plus one tick** when non-zero, so a wait never ends early (DDR-1195 §1)".
  - The FC row in A1.4 gets the 55 ms TSC check.
- **DDR-1181 A1.4 sentinel table:** FF gains `asleep=1`.

## 6. Honesty labels

- Futex timeout "never early, given ticks delivered on time": **gated by FC** (TSC, checked worst-case placement), QEMU only. Early by up to the tick CPU's IRQ-off time: **not gated** (§1). It depends on TCG's TSC staying in step with the PIT over about 360 ms. **Not verified on real hardware.**
- FF and FG: will be gated with a witness that the waiter was blocked.
- Cost of the fix: up to 10 ms extra latency per timed wait. Measured as `ms_x100`; nothing else is claimed.

## 7. Runs (smoke-thread, shard 2; QEMU TCG, 4 vCPUs, `ubuntu-24.04`)

The fixed tree and the mutants were built on head `b094260`, which stacks on #101 `d35da2e`. Each mutant changes one file, builds with 0 warnings, and gives its own `kernel.bin`.

| Tree | Run | Verdict | Measured |
|---|---|---|---|
| fixed `b094260` | [41392392306](https://github.com/prady4the4bady/Prady4OS/actions/runs/41392392306) | green | `[thread] C ms_x100=6085` (60.85 ms for a 55 ms request; predicted ≈ 60.5 ms + L); FF `asleep=1`; FG `killed_waiter=1` |
| F2-9 no extra tick (`futex.c`) | [41392431402](https://github.com/prady4the4bady/Prady4OS/actions/runs/41392431402) | **red on FC only** | `slept_ok=0`, `ms_x100=5071` (50.71 ms; predicted ≈ 50.5 ms + L, so L ≈ 0.2 ms); FF and FG green |
| F2-4 PRIVATE flag ignored (`futex.c`) | [41392434494](https://github.com/prady4the4bady/Prady4OS/actions/runs/41392434494) | **red on FF** | `private_isolated=0 asleep=0`: the cross-process wake reached the waiter. FG reads `killed_waiter=0` because it counts a kill only on a waiter confirmed asleep |
| F2-5 no `futex_kick` (`signal.c`) | [41396059384](https://github.com/prady4the4bady/Prady4OS/actions/runs/41396059384) | **red on FG only** | `killed_waiter=0`, then `THREAD FAIL: killed child never reaped`; FF green |

**What the runs show.** §1 is measured, not inferred: without the fix, a 55 ms timeout ended after 50.71 ms. **TCG only. Not verified on real hardware.**

## 8. Arm FC on a busy host (added 2027-01-02)

**What happened.** `smoke-thread` was red in CI on a pull request that does not touch futexes
([run 53300569326](https://github.com/prady4the4bady/Prady4OS/actions/runs/53300569326), shard 2):
`[thread] C ms_x100=0 tsc_per_ms=2595811 placed_try=0`. None of the 8 tries was placed (§2 item 2), so the
wait was never made. In 90 older logs the tries needed are 1 (71 times), 2, 3, 5 and 7.

**Why.** Shown with the same program on four virtual processors that share two busy ones:

1. **Eight tries are 160 ms.** A try fails when the host takes the processor away during the 9.5 ms spin, or
   shows the edge late. Here 1 try in 9 to 1 in 60 hits. One busy moment of the host is enough.
2. **The median of three windows is not safe.** A guest that gets no time loses ticks, so "100 ms" of ticks
   last longer, and the count per millisecond comes out too high: up to 8.0 million on a 2.1 GHz processor. A
   correct sleep of 101 ms was then read as 47 ms, "too early".
3. **One sleep proves little.** With more tries alone, mutant F2-9 (no extra tick) passed: its 50 ms sleep was
   woken late and read 61 ms.

**Change, in the test only.**

- It tries for 8 s instead of 8 times. What counts as placed stays as it is, and no placed wait stays red.
- Up to five placed waits, and the **shortest** counts. Any answer but `-ETIMEDOUT` stays and is red.
- The sleep is counted in the kernel's 10 ms clock, less the part of the first tick that was over (9.0 to 9.9 ms
  by the TSC). Clock and deadline count the same ticks, so a busy host can only make a wait longer. Good code
  reads at least 60 ms, the code without the extra tick 50 to 51 ms.
- The child must end by itself. If one of the later waits never comes back, `reap()` has to kill it (`ended=0`), and
  FC is red even when the waits before it were right (review finding on #274).
- Cycles in a millisecond, now only needed for the placement: the smallest of the three windows and the kernel's
  own rate (`mult` and `shift` of the clock page), because lost ticks make them too high.

The sentinel and the 55 ms stay.

**Measured** with the arm run 25 times in each boot, four virtual processors on two host processors, with 0, 1 and 2
busy programs beside them (rows with 50: 1 and 2 only):

| Version of the test | Good code green | F2-9 red |
|---|---|---|
| 8 tries, median of three windows | 0 of 1 (the red above, reproduced) | not run |
| 8 s, median of three windows | 32 of 50 | not run |
| 8 s, smallest of four values, one wait | 73 of 75 | passed in `smoke-thread` |
| the same, middle of three waits | 50 of 50 | 27 of 75 |
| **shortest of five, kernel's clock** | **75 of 75** | **75 of 75** |

**Limit.** The arm now checks that the timeout is not early in the kernel's own time. A tick that the host delivers
too early or too late is not its subject.

One case can read a good wait one tick short (not seen, found by reading the code): `timer_tick` counts `g_ticks` up
before it moves `wall_time_ns`. If the host stops the boot processor between the two, and another processor ends the
wait in that moment, the waiter reads the clock one tick behind. That is a few instructions once in 10 ms, and FC
would then be red, never falsely green. The order in the kernel stays as it is here; this change is test-only.

**Mutants**, built on this change: F2-9 (no extra tick) and F2-7 (the timeout is ignored), both red on FC.
F2-10 (the third 55 ms wait never times out) is red only through `ended=0`.
