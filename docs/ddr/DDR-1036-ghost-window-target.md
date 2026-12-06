# DDR-1036 — the click injector cannot tell a live window from a ghost

**Status:** DESIGN (implementation to follow)
**Date:** 2026-09-01
**Queue item:** appended 2026-09-01, third of the three residuals the operator named
**Scope:** gate harness + one compositor print. No kernel change.

---

## §1 — The defect, measured

`tools/qemu_runner/mouse_inject.sh`'s `resolve_geometry` (line 80) takes its
click target from what the compositor *says* it drew — the DDR-910 fix that
removed hardcoded pixels, and which was right. It scans the serial log in
reverse for the newest `PRADYOS_WM_GEOM … title=<T>` and reads the requested
field.

**The serial log is append-only.** A window that has since been destroyed still
has its last `PRADYOS_WM_GEOM` line sitting in that log, and nothing in the line
says the window is gone. So the injector resolves a dead window's last known
geometry and clicks it. **Measured at 45 clicks on a dead window in one capture**
(DDR-1028).

This is the residual DDR-1028 named and did not fix. DDR-1028 fixed the *timing*
(`PRADYOS_INPUT_READY` + `GRACE_SECS` 4 → 12, 6/6 from a pooled ~6/14) so the
click now arrives while `surfacetest`'s window C still exists. It did not fix
the injector's inability to *notice* when a target has gone.

## §2 — Why this is worth fixing rather than living with

It is harness-only — no product impact — but it degrades the harness in the
direction that matters: **it makes a gate's failure message wrong.** DDR-1028
§ records `smoke-wmclose` reporting *"close box click did not close"* about a
window that no longer existed. A gate that misattributes its own failure costs a
session, and this one already has.

It also removes an assumption the harness currently cannot check, which is the
same shape as DDR-910's original fix.

## §3 — The design

**One new compositor line, and one parser rule.**

### §3.1 — `PRADYOS_WM_GONE title=<T> id=<N>`

The geometry publish block (`compositor.c:1439`) already iterates the **live**
surfaces each time it republishes. So the compositor knows exactly which titles
it published last round and which are no longer present. It emits one
`PRADYOS_WM_GONE` per title that has dropped out.

**Why a separate line rather than a field on `WM_GEOM`:** a gone window emits no
`WM_GEOM` at all — that is the whole problem — so the record cannot ride on the
line whose absence is the symptom.

**Appended, never inserted**, per the discipline the `WM_GEOM` block already
documents at length: `drag_inject.sh` isolates fields with `${geom##*dg=}` and
`mouse_inject.sh` scans tokens with `startswith(field + "=")`, so a *new line*
is inert for both until they are taught to read it.

### §3.2 — Newest-line-wins, over both record types

`resolve_geometry` already scans in reverse and takes the newest match, with the
comment *"newest wins: layout can change"*. The rule extends naturally:

> Scan in reverse. The **first** line mentioning `title=<T>` decides. If it is a
> `WM_GEOM`, the window is live — use it. If it is a `WM_GONE`, the target is a
> ghost — do not click.

This handles surface-slot recycling for free: the 16 slots recycle immediately
(DDR-998), and a title that is destroyed and recreated emits `GONE` then a fresh
`GEOM`, so newest-wins reports live, correctly.

On a ghost, `resolve_geometry` returns `False`, which the existing wait loop
(line 141) already treats as "not ready yet" and retries until its deadline —
so a target that is *about* to be recreated is waited for, and one that never
comes back times out with the existing `[inject] TIMEOUT` message rather than
silently clicking empty space.

## §4 — Blast radius, and why it needs stating

`mouse_inject.sh` is used by **seven** gates: `smoke-mouse`, `smoke-wmclose`,
`smoke-wmmax`, `smoke-wmmin`, `smoke-perrestore`, `smoke-surfclose`,
`smoke-agent-click`. All seven must be re-run.

**The regression to watch for is a new timeout**, not a new wrong click: if any
gate legitimately clicks a window *after* its last geometry publish, the new
rule would refuse and that gate would time out. The reason to expect this is
safe is DDR-997, which fixed `PRADYOS_WM_GEOM` being republished only on a
surface-count or focus change — it is now republished continuously, so a live
window always has a `WM_GEOM` newer than any `WM_GONE`. **That is a reason to
expect safety, not evidence of it**; the seven gates are the evidence, and if
one of them times out, that is a real finding about the publish cadence rather
than something to tune around.

## §5 — The gate, and the mutant

**No new gate.** `smoke-wmclose` is already the scenario — `surfacetest`'s window
C self-closes — and adding a gate for a harness property that an existing gate
exercises would be duplication.

**The arm:** the injector prints `[inject] target gone title=<T>` when it
refuses, and `smoke-wmclose` asserts that a click is never issued against a
title whose newest record is `WM_GONE`.

**M1 — delete the `WM_GONE` print from the compositor.** The parser then sees
only the stale `WM_GEOM`, resolves the ghost, and clicks it: the pre-fix
behaviour. This is the mutation that proves the new line is what carries the
information, rather than the parser change appearing to work for another reason.

**M2 — keep the print, ignore it in the parser.** Same observable outcome by a
different route; it separates "the compositor publishes it" from "the parser
acts on it", which §7's dead-arm rule requires, because a single mutant that
defeats both cannot say which half is load-bearing. That is DDR-1033's lesson,
and DDR-1034 §2 applied it; it applies here too.

## §5.1 — CORRECTION: §5 claimed coverage this design did not have

**§5 above is wrong and is corrected here rather than edited away.** It said
*"No new gate. `smoke-wmclose` is already the scenario — `surfacetest`'s window C
self-closes"*, and asserted an arm on `[inject] target gone`. Measured after
implementing:

| gate | `PRADYOS_WM_GONE` | `[inject] target gone` |
|---|---|---|
| `smoke-surfclose` | **3** (ALPHA id=0, GAMMA id=2, BETA id=1) | 0 |
| the other six | 1 each | 0 |

So **the compositor half works** — the record is published in every one of the
seven gates — but **the parser's refusal path is never taken**, and, worse,
**no gate asserted on any of it.** Both mutants in §5 would therefore have
passed every gate. That is the dead-arm class, in a DDR that cites the dead-arm
class.

**Why §5's reasoning failed, and it is not a slip:** DDR-1028 *fixed* the timing
that made window C a ghost (`PRADYOS_INPUT_READY` + `GRACE_SECS` 4 → 12, 6/6
from a pooled ~6/14). The click now lands while C still exists. **The earlier fix
removed the scenario this fix needs**, and §5 asserted the scenario still existed
without checking. Two changes to the same subsystem, the second reasoning from
the first's pre-fix behaviour.

**A methodology defect on top of it, and it is DDR-1023's exactly.** The first
measurement I made of this reported "zero `PRADYOS_WM_GONE` in all seven gates"
— from grepping `build/gatelogs/g_smoke-*.out`, which is **make's stdout**, not
the serial capture. The serial logs are `build/surfclose.log` and friends. That
grep was vacuous and briefly supported the opposite conclusion. DDR-1023 §
recorded this same error and required "a future campaign must point SERIAL_LOG
at a per-run path and assert the file contains boot output before scanning it."
**Scan the serial log, never the make log.**

### What is now covered, and what is not

- **COVERED:** `smoke-surfclose` asserts `PRADYOS_WM_GONE .*title=ALPHA`. Deleting
  the compositor print now reddens that gate. This is the arm that should have
  existed from the start.
- **NOT COVERED:** the parser's refusal. No gate points the injector at a title
  whose newest record is `WM_GONE`, so `resolve_geometry`'s new branch is
  unexercised and its mutant (§5 M2) remains uncatchable. **Recorded as
  uncovered, not claimed as tested** — the same treatment DDR-1031 gave its
  `invlpg`.
- **What would cover it:** a gate that creates a surface, waits for its
  `WM_GEOM`, destroys it, and only then starts the injector against that title,
  asserting `[inject] target gone` and a clean `[inject] TIMEOUT` rather than a
  click. That is a new gate, not an arm on an existing one, because every
  existing pointer gate is built to click a window that is *there*.

## §6 — What this does NOT do

- It does not make the compositor's geometry publishing transactional. A window
  destroyed *between* the parser's read and the injector's click is still
  clicked. The window for that is one poll interval, versus the current
  unbounded staleness — a large reduction, not an elimination, and it is stated
  as such.
- It does not touch the kernel, any syscall, or the input path.
- It has no bearing on OPEN-1, OPEN-2, OPEN-12 or OPEN-13.


## §5.2 — The arm's first draft was itself wrong, and that is worth recording

The assertion was first written as `grep -aq "PRADYOS_WM_GONE title=ALPHA"`.
The emitted line is `PRADYOS_WM_GONE id=0 title=ALPHA` — **`id=` sits between
the two halves**, so the pattern could never match and the arm would have made
`smoke-surfclose` permanently red rather than testing anything.

Caught by checking the predicate against a real capture before committing, not
by running the gate. That check costs nothing and should be routine: **a new
sentinel assertion is a claim about exact bytes, so match it against a capture
that already exists rather than against what the `printf` looks like in the
source.** §INV.5 makes the same point for `PRADYOS_WM_GEOM` parsers — isolate
the field, do not assume two fields are adjacent. The fixed pattern
(`PRADYOS_WM_GONE .*title=ALPHA`) also survives a future field being appended,
which the concatenated form would not have.

## §8 — Measured

### §8.1 — The arm works, and M1 proves it

| build | compositor | `smoke-surfclose` | log | `PRADYOS_WM_GONE` |
|---|---|---|---|---|
| clean | `d2ea4c4401b0ee46` | **PASS** — "WM_GONE published" | 33 520 B | **3** (ALPHA id=0, GAMMA id=2, BETA id=1) |
| **M1** — compositor print deleted | `85ac81c5f5ce1799` | **FAIL** at `Makefile:3270` | 33 437 B | **0** |

M1 fails at **the new arm's own line**, with the arm's own diagnostic
(`no WM_GONE lines at all`), on a **full, healthy boot** — the log is within
0.3 % of the clean run's size, so this is a real catch rather than a boot that
never produced output. Before this arm existed, M1 passed every gate in the tree.

Kernel hashes differ between the two (`f7b1ee59198c3919` vs
`2cea60d33557d5fc`) only because `compositor.elf` is embedded; the binding
artefact for a compositor-side change is the **compositor** hash, per DDR-1027.

**Still uncovered:** `resolve_geometry`'s refusal branch (§5.1). M2 — keep the
print, ignore it in the parser — remains uncatchable, because no gate points the
injector at a ghost. Not run, and not counted.

### §8.2 — A process error that VOIDED a first set of results

The first attempt at §8.1 produced `clean rc=2` and `M1 rc=2`. Read naively that
is "the mutant failed as designed" — and it was **wrong**, because the *clean*
build failed too, with `build/surfclose.log` at **0 bytes**.

Cause: two background jobs. One was looping `smoke-perrestore` three times; the
other waited for QEMU to go idle and then ran `smoke-surfclose`. A single
`pgrep` landed in the gap **between** two runs of the loop, read "idle", and
started a second QEMU alongside the third perrestore run — the concurrency
§NON-NEGOTIABLE 12 forbids. The empty capture was contention, not a defect.

**The lesson is narrower than "check for QEMU", which §INV.3 already says.** A
point-in-time check against a *loop that starts new instances* is not a check at
all. The fix used for the re-run: require **8 consecutive idle samples** before
proceeding. Better still, do not have two QEMU-using jobs in flight at once.

Both void readings were discarded rather than reported. A mutant result is only
meaningful against a clean run taken under the same conditions — which is why
the clean arm is in the table above and not assumed from an earlier session.

## §9 — `smoke-ghostclick`: the parser half, and what building it turned up

§5.1 recorded the parser's refusal branch as uncovered and named the gate that
would cover it. Built as `smoke-ghostclick` (shard 9, strict; 169 gates).

### §9.1 — Measured

| build | `smoke-ghostclick` | ghost injector said |
|---|---|---|
| clean | **PASS** | `target gone title=ALPHA — not clicking`, then a clean `TIMEOUT` |
| **M2** — parser ignores the `WM_GONE` record | **FAIL** at `Makefile:3312` | `geometry for ALPHA: close=4932,3887` (it resolved a dead window) |

Serial ordering on the passing run: `PRADYOS_WM_GEOM …title=ALPHA` at line 437,
`PRADYOS_WM_GONE id=0 title=ALPHA` at 459 — newest-wins reaches the GONE first.
The closer injector reports `observed 'PRADYOS_WM_CLOSE id=0 owner=1' after 6
click(s)`, so the ghost is created by a real close, not by teardown.

With M1 (DDR-1036 §8.1) both halves are now covered: the compositor's record and
the parser's refusal, each with a mutant that lands on its own gate.

### §9.2 — The gate needed TWO injectors, and the first draft could never pass

**In this scenario ALPHA becomes a ghost BECAUSE an injector clicks its close
box.** The first draft had only the waiting injector, so nothing ever closed
ALPHA and the sentinel could not fire: *the event that creates the ghost is the
click the gate is about to refuse to make.* ALPHA did eventually disappear — at
line 486 of a 494-line log, during end-of-boot teardown — which is exactly why
this read as a timing problem through two rounds of plausible, wrong fixes.

Read `smoke-surfclose`'s recipe for *what makes the window close* before writing
a gate that depends on it closing.

### §9.3 — Two harness defects found on the way, one fixed and one deliberately not

**(a) An assertion pattern that cannot match.** The compositor prints
`PRADYOS_WM_GONE id=0 title=ALPHA`; the first assertion was
`PRADYOS_WM_GONE title=ALPHA` — the two halves concatenated with the `id=` field
between them dropped. The `smoke-surfclose` arm happened to use
`PRADYOS_WM_GONE .*title=ALPHA` and was fine; this gate had the flaw twice, in
the assertion *and* in the readiness sentinel. Same shape as DDR-1013's drifted
probe constant: **nothing cross-checks an assertion string against the format
actually emitted.**

**(b) `mouse_inject.sh`'s readiness loop FALLS THROUGH SILENTLY.** It polled for
60 s and then injected anyway, so a sentinel that never appears does not fail —
the injector proceeds and clicks against whatever geometry is in the log. That
is the stale-target behaviour this DDR exists to prevent, sitting in the harness
the whole time, and it is what made the first two runs confusing.

- **Fixed:** the ceiling is now `READY_TIMEOUT_S` (default 60, unchanged for the
  seven existing callers; this gate uses its own value).
- **NOT fixed, deliberately:** the fall-through itself. Making an expired
  sentinel fatal is the right long-term shape, but the other gates may depend on
  proceeding, and changing that days from a release is a wider blast radius than
  this DDR is taking. **Recorded as a residual, not silently carried.**

`smoke-wmclose` was re-run green after the harness change, since the default
path is shared by seven gates.
## §10 — `smoke-perrestore`: the fall-through raced the dock (2026-12-05)

**Approved** by the operator, #45 7444821313 item 2. The order is to keep every
assertion unchanged and to show three passing runs out of three.

**The failure, from CI** (#177, `41fcd1a`,
[job 143507179040](https://github.com/prady4the4bady/Prady4OS/actions/runs/46894374464/job/143507179040)).
`smoke-perrestore` starts three injectors at once. The second and third depend
on the earlier clicks:

1. BETA's minimize, waiting for `PRADYOS_AMBIANCE_OK`;
2. ALPHA's minimize, waiting for `PRADYOS_WM_MIN id=1`;
3. BETA's dock tile, waiting for `PRADYOS_WM_DOCK n=2`.

Each injector's readiness wait is the default 60 s, measured from the gate's
start, not from its predecessor's click. On that run BETA minimized 64 s in.
The third injector's wait had already expired, so by (b) above it clicked
anyway, at BETA's single-tile position (`tile=1793`). That restored BETA before
ALPHA was minimized, so `DOCK n=2` never appeared and the gate failed. On a
passing run (`968e949`, job 143378038468) BETA minimized at 53 s, the waits held,
and the tile click landed at `tile=4996`.

**The change.** The two dependent injectors get `READY_TIMEOUT_S=140`. That is
longer than any point at which their sentinel can still appear inside the boot's
own `timeout 150`, so they can no longer fire early. The first injector keeps
the default 60 s and its fall-through. That is safe for a different reason than
the one first written here: if `PRADYOS_AMBIANCE_OK` arrives after 60 s, the
injector stops waiting for it but then enters its own geometry wait
(`mouse_inject.sh`, `while not resolve_geometry()`, bounded by
`INJECT_TIMEOUT_S`, default 60 s, which starts after the readiness wait) and
clicks BETA's live minimize box once BETA's geometry is published. If the
geometry never appears, it exits without clicking. Its click has no precondition
beyond BETA existing, which that wait already covers, so a late compositor
cannot make it click the wrong target, and the two dependent injectors can still
complete. No assertion enforces a 60 s readiness deadline; the gate checks the
resulting events (`WM_MIN id=1`, `WM_MIN id=0`, `WM_DOCK n=2`, `WM_UNMIN id=1`).
(Corrected 2026-12-06, CodeRabbit on #179: the earlier sentence said a run that
had not reached the sentinel in 60 s "fails on its own assertions", which is not
what the code does.)

**What it does not change:**
- no assertion, sentinel, expectation string or the QEMU `timeout 150`;
- the fall-through for every other caller, which stays as recorded in (b).

The gate can only get stricter: a click now waits for its precondition instead
of guessing. If a sentinel never appears, the injector still falls through
after 140 s, and the gate's own `grep` assertions fail as before.

**Evidence.** Three consecutive local runs of `smoke-perrestore` on the change
must pass, plus the CI run on the PR head. The results are in the PR. QEMU
(TCG) only, not verified on real hardware.

### §10.1 — 140 s does not outlast QEMU: the dependent injectors fail closed (2026-12-05)

**The gap** (Codex on #179, finding 4813800273). §10 says 140 s is longer
than any point at which the sentinel can still appear inside `timeout 150`.
That is wrong, for two reasons:

- the injectors start before the `timeout 150` line, so QEMU's 150 s ends
  later than the injectors' clocks would suggest;
- 140 < 150 in any case.

If `PRADYOS_WM_DOCK n=2` first appears between 140 s and the end of QEMU's
run, the third injector has already fallen through by (b). It resolves BETA's
single-tile geometry and clicks it: the same race §10 set out to remove, now
in a narrower window.

**The change.** `mouse_inject.sh` gains an opt-in, `READY_FAIL_CLOSED=1`.
When it is set and the readiness wait expires without the sentinel, the
injector prints one line and exits 1 without clicking. Only the two dependent
injectors of `smoke-perrestore` set it.

- **Every other caller** keeps the fall-through recorded in (b), unchanged,
  since other gates may depend on it.
- **For `smoke-perrestore`,** a late sentinel can no longer produce a click
  against stale geometry. If the precondition never appears in time, no
  click happens, `PRADYOS_WM_UNMIN id=1` never appears, and the gate's
  existing assertion fails loudly.
- No assertion, sentinel, expectation string or QEMU timeout changes. The
  140 s wait stays as approved.

**Evidence.** The same as §10: three consecutive local passes on the change,
and the CI run on the PR head, reported in the PR. QEMU (TCG) only, not
verified on real hardware.
