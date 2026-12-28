# DDR-1256: the domain agents (C7.2, F#66 to F#75)

Status: design. On top of DDR-1254 P5. QEMU only, not verified on real hardware.
F#68 (metric lockbox) and F#76 (audit chain) exist already (DDR-1022 §3).

## 1. What an agent is here

There is one agent program, `user/agent_base.c`. With a task it does not know it writes one fixed
file. DDR-1022 left the nine agents out for a good reason: an agent that only prints its name has
a gate that shows nothing.

So the rule is: **an agent is a loop with an effect that can be measured.**

1. It collects its input (files, shared memory, results that only the kernel can write).
2. It asks a model.
3. It checks the answer in code. An answer that does not fit is refused, never repaired.
4. It acts, through the actions a human or the policy approves (DDR-1254).
5. It leaves a record.

**What the gates show:** the loop. Which input reached the model, which answers were refused, what
changed, what needed approval. In CI the model is a script on the host that gives fixed answers,
right and wrong ones. **They do not show that an agent is clever.** That depends on the model, and
inference is C7.3.

An answer from a model is text from outside, like a web page. No step may do something because the
answer says so; the code decides what an answer can cause. C7.4 attacks exactly this.

## 2. The parts

| Part | Agent | Loop | Effect the gate measures |
|---|---|---|---|
| P1 | the frame, and F#75 lineage memory | §3 | a later agent's question contains what an earlier one of its kind learned, also after a restart of the machine |
| P2 | F#69 inventor | §5: predicts what a small program gives, writes it, the kernel runs it, looks at the result, again. Ends with a claim | the result of the first run is in the second question; only a prediction that came true becomes a claim |
| P3 | F#72 verifier | §6: takes a claim, runs the program itself and asks **another** model whether the value supports the sentence. A human approves what is kept | a false value, and a true value that the second model rejects, are both refused; the claim's own model is never asked |
| P4 | F#70 tournament | several lines of programs, scored by the kernel's results; the best two of each generation go on | a line that wins by being a copy is thrown out; each generation waits for a human |
| P5 | F#67 healer | an agent failed: collect its last records, ask for a diagnosis and a changed task, try the changed task, keep it or put the old one back | a repair that fails again is taken back |
| P6 | F#71 world model | condenses memory, windows and results into one short text, and sends a hint to an agent that has nothing to do | the text changes when the world does; a busy agent gets no hint |
| P7 | F#66 architect | turns a request into a design record, a C stub and a gate, as files in one directory | one approval for the whole set; a file outside the directory is refused |
| P8 | F#73 plain-language control | a window: the operator types a wish, the model picks one command from a fixed list, the operator confirms | a command that is not on the list is refused; nothing happens without the confirmation |
| P9 | F#74 finding skills | reads a list of skills from an allowed address, tries one in a sandbox (DDR-1254 P4), keeps it apart until a human approves | a skill that fails in the sandbox never gets out. From the internet itself only with TLS, which waits for the operator (#45, 8077807294) |

Each part is one PR with its own gate and mutants, and gets its own section here before its code.
The parts that give an agent something new say so, and the operator merges those.

## 3. P1: the frame, and lineage memory

**3.1 The config file** gets two kinds of line. Without them everything is as before.

    model=10.0.2.100:11434/llama3
    agent=0:file:write a note about the boot

- `model=` (at most two): address, port and name. The address must also be allowed by `net=`.
- `agent=<slot>:<kind>:<goal>` (at most 16). Agents in different slots run at the same time, those
  with the same slot one after the other. With such a line the `task=` agent is not started.

**3.2 Shared memory gets two reserved prefixes.** `cfg/` (the models) and `lin/` (the lineage) can
be written by the sovereign only: an agent gets -EPERM. Before, any agent with `CAP_MEMORY` could
write every key. The rest stays shared, as DDR-836 says. The table grows from 64 to 128 records;
the first 64 can be taken by the sovereign only, so agents cannot use up the room for the lineage.
It also gets a lock: it had none, and from now on agents on several processors write into it.

**3.3 The right.** `TASK_FLAG_ROLE` (32) gives an agent `CAP_MEMORY`. The daemon sets it for agents
from an `agent=` line.

**3.4 Asking.** One function, `ask(model, question, answer)`: the Ollama call `POST /api/generate`
over the socket calls, as HTTP/1.0 (so the answer never comes in chunks), with escaping in both
directions, a limit of 4 KiB for the answer and of 60 seconds. The answer is read as lines
`NAME: value`. A missing or doubled name, or a value that is too long, is a bad answer. The next
question says what was wrong. After three bad answers the agent gives up, exit code 1.

**3.5 The kind `file`** (KRYOS). It asks for `PATH:`, `TEXT:` and `NOTE:` (for later agents). The path
must be a plain name in the root directory of the boot volume, letters, digits and one dot, and no
file may have that name yet. Then `ACTION_WRITE_FILE`, wait, write, read back.

**3.6 Lineage.** An agent writes what it learned, at most 200 bytes, under `out/<slot>`,
before it acts. The daemon reaps it. Only for exit code 0 it appends that text to
`/etc/aether/lineage.<kind>` and keeps the last four texts of each kind in `lin/<kind>/0` to `3`.
At the start of the machine it fills them from the file. Every agent puts the texts of its kind
in front of its first question, marked as notes of earlier agents and not as orders.

So a killed or failed agent leaves nothing, and the agent itself has no say in that.

### Gate `smoke-agent-lineage`

Two boots on one SFS image, the second one in manual mode, where nobody approves anything. The model is `tools/ci/modelserver.py`, started by QEMU for each
connection (`guestfwd ... -cmd:`). It answers from a script and writes every question to a file.
The host checks that file, the guest prints what it did.

| Arm | Shows | Expected |
|---|---|---|
| A1 | the goal reaches the model, the answer becomes a file | question 1 has the goal and no notes; `file=1` |
| A2 | the next agent of the kind | its question has the first one's note |
| A3 | second boot: an agent writes its note and is then not approved | `file=0`, exit code 1, and its note is not in the next agent's question |
| A4 | bad answers: no `PATH:`, two of them, a path with a directory | three questions, each new one says why; no file, exit code 1 |
| A5 | a program with `CAP_MEMORY` writes `cfg/x` and `lin/x` (in `smoke-agentmem`) | `-1 -1`, and `out/x` works |
| A6 | second boot | the first question has the notes of the first boot, the oldest first |

| Mutant | Change | Red on |
|---|---|---|
| RL1 | the notes are not put into the question | A2 |
| RL2 | the exit code is not looked at | A3 |
| RL3 | a doubled name is accepted | A4 |
| RL4 | the path is not checked | A4 |
| RL5 | the reserved prefixes are not checked | A5 |
| RL6 | the daemon does not read the file at the start | A6 |
| RL7 | the file is written without the approval | A3 (`file=1`) |

**Not covered:** the time limit of a question; the new lock (two agents would have to write in the
same microsecond); the 64 records kept for the sovereign; a real model (`smoke-agent-live`, not in CI); an
answer in several network pieces is, because the script sends it in two.

## 4. P1 as built

`user/agent_role.h` (the agent), `user/aether_roles.h` (the daemon), `tools/ci/modelserver.py` and
`tools/ci/rolegate.py` (the host).

## 5. P2: the inventor (F#69)

F#69 asks for "hypothesis, experiment, build, test, commit". A program that an agent writes and
the machine runs exists here in one safe form: the kernel's experiment machine (DDR-1034), 9
operations on a stack, no memory, at most 4096 steps, and results that only the kernel can write.

**5.1 The right.** `TASK_FLAG_EXEC` (64) opens that door (`exec_grant`). The daemon sets it for the
kinds that need it, `invent` here.

**5.2 The loop.** The question explains the machine in ten lines and asks for

    CLAIM: one sentence
    PROGRAM: PUSH 6, PUSH 7, MUL, HALT
    EXPECT: 42
    NOTE: what a later agent should know

The agent translates the program itself: names, whole numbers, `JNZ` with a distance counted in
bytes. A word it does not know, a number that does not fit or more than 256 bytes is a bad
answer. Then `SYS_RUN_EXPERIMENT`. The result goes into the next question, for example "gave 41,
you expected 42" or "was stopped after 4096 steps". At most 5 runs.

**5.3 The end.** Only when the kernel's value is the expected one, the agent writes
`claim/<slot>`, one line `value; program; sentence`, and ends with 0. This is a claim and
not a fact: the model wrote both the sentence and the program, and the value says nothing about
the sentence. That is what P3 is for. Nothing is kept or offered to other agents before.

**5.4 The kernel's result ring gets a lock.** Two agents on two processors could take the same
record (`++g_exp_seq` and the record without a lock).

### Gate `smoke-agent-invent`

One boot, the scripted model of P1. The test program `rolewatch` (in the probe pack, sovereign) reads the
kernel's results and `claim/<slot>` after the agents have ended, so the gate does not rely on what the agents print.

| Arm | Shows | Expected |
|---|---|---|
| I1 | wrong prediction first, then the right one | runs in the kernel's ring: 41, 42; the second question has "gave 41, you expected 42" |
| I2 | a program that never ends, then a right one | status -40 in the ring; the next question says it was stopped |
| I3 | five wrong predictions | five runs, exit code 1, no claim |
| I4 | a word that is no operation, a number that is too large | no run for them; the next question says which |
| I5 | the claim | sentence, program and value as the kernel gave it, for the first two agents only |

| Mutant | Change | Red on |
|---|---|---|
| IV1 | the prediction is not compared | I1 |
| IV2 | the result is not put into the question | I1 |
| IV3 | the claim is written also without a success | I3 |
| IV4 | an unknown word is skipped | I4 |

**Not gated:** the lock of 5.4; that only the kind `invent` gets the door (the door itself is
gated by `smoke-runexp`).

## 6. P3: the verifier (F#72)

F#72: "cross-checks every experiment with a different model before it enters the hypothesis tree".

**6.1 Which model, says the daemon.** `agent=<slot>:<kind>@<n>:<goal>` picks the n-th `model=` line,
0 without `@`. The daemon writes the chosen one to `cfg/model/<slot>` before it starts the agent, so an agent
has no say in it. Two equal `model=` lines count as a bad line.

**6.2 From a claim to a verifier.** When an inventor has ended with 0, the daemon reads its claim and puts a
job `verify` in front of the slot's other jobs, with the claim as its goal and the first model
that is not the inventor's. Is there none, nothing is verified and nothing is kept; the daemon says so.
The operator can also write a claim into the config: `agent=2:verify:42; PUSH 6, PUSH 7, MUL, HALT; a sentence`.

**6.3 What the verifier does**

1. It translates the program and lets the kernel run it. Another value, or none: refused, and no
   model is asked. (Any agent can write `claim/<slot>`, so the value can be false.)
2. It asks its model for `VERDICT: yes`, `no` or `unknown` and `WHY:`. The question has the sentence, the program and
   the value, and says that the sentence comes from another agent. Only `yes` goes on.
3. It proposes `ACTION_KEEP_FACT` (25) with sentence and value. This type always waits for a human
   (`aether_action_forces_pending`), in sovereign mode too. F#69: "human approves the final commit only".
4. It ends with 0 only if that was approved.

**6.4 What is kept.** The daemon adds the sentence and the value to the notes of the kind `facts`
(3.6), so the last four are in `lin/facts/`, all are in a file, and a restart keeps them. An
inventor's question has them, as "Facts that were verified and approved".

### Gate `smoke-agent-verify`

Two boots. The test program approves every fact except the one with the word "seventy".

| Arm | Shows | Expected |
|---|---|---|
| V1 | an inventor on model 0, another on model 1 | their claims are judged by model 1 and by model 0; two facts |
| V2 | a claim with a false value | no question for it, exit code 1 |
| V3 | a true value, the model says `no`; another one `unknown` | exit code 1, nothing proposed |
| V4 | the model says `yes`, the human does not | waited for a decision; exit code 1 |
| V5 | second boot with one model | no question for the claim; the daemon says why |
| V6 | an inventor after all that | its question has the facts of V1, and none of V2 to V4 |

| Mutant | Change | Red on |
|---|---|---|
| VF1 | the value is not compared | V2 |
| VF2 | the verifier gets the inventor's model | V1 |
| VF3 | `unknown` counts as `yes` | V3 |
| VF4 | the new action type does not wait for a human | V4 |
| VF5 | the exit code does not depend on the decision | V4 |
| VF6 | with one model the claim is checked by that one | V5 |

**Limit:** the daemon trusts the verifier's exit code. The verifier is the same program as every agent, started
by the kernel from its own image; what a model says cannot change its code. The decision itself is in the audit log.

## 7. P4: the tournament (F#70)

F#70: "scores parallel genome lineages, rejects premature convergence, `CAP_SOVEREIGN` per generation".
Written before its code.

**7.1 What is bred.** `agent=<slot>:contest:<number>` looks for the cheapest program that gives the number. A
line is one program and its descendants. The machine has no input, so `PUSH <number>, HALT` would always win; therefore a
program may only push 0 to 9.

**7.2 The score comes from the kernel.** After each run the agent reads the kernel's record of it (DDR-1034, `SYS_EXP_RESULT`).
Cost = bytes of the program + steps, both from the record. Another value, or no result: no score.

**7.3 A generation**

1. The first one has four lines, each with a question of its own. A program that does not give the number ends its line.
   The two cheapest lines go on.
2. In every later one the model gets the program and the cost of a line and is asked for a cheaper one, once for each line. A
   child takes the place of its parent only if it costs less.
3. The agent proposes `ACTION_EVOLVE_GENOME` (12) with both programs and their costs. That type always waits
   for a human (DDR-842). Only an approved generation counts. Refused or not answered: the contest ends, and the last approved
   generation is the result.
4. It also ends when no line got cheaper, and after four generations.

**7.4 Against premature convergence.** Two rules. A program that is, byte for byte, one that any line has or had, is not
run; the model is told so and asked again. And the two that go on are always from two different lines, never
a parent and its child: a line that is far ahead cannot push out the other one.

**7.5 What is kept.** The cheapest program of the result is the agent's note, so `lineage.contest` is the archive of all contests, and the
next one has it in its questions. No approved generation: exit code 1 and no note.

### Gate `smoke-agent-contest`

The number is 4096. The test program approves two generations and refuses the third.

| Arm | Shows | Expected |
|---|---|---|
| C1 | a program with a number above 9 | not run, the next question says why |
| C2 | the program of another line | not run, the next question says why |
| C3 | the first generation, one program gives 64 | the two cheapest of the other three, with the kernel's costs: 40 and 48 |
| C4 | the second generation | the model was shown each line's program and cost; 28 and 32 |
| C5 | the third generation is refused | the result is 28 and not 20 |
| C6 | runs in the kernel's list | eight, and none for C1 and C2 |

| Mutant | Change | Red on |
|---|---|---|
| CT1 | numbers above 9 are allowed | C1 |
| CT2 | a copy is run | C2 |
| CT3 | the cost is the length alone, without the steps | C3 |
| CT4 | the value is not compared | C3 |
| CT5 | the decision of the human is not looked at | C5 |
| CT6 | a child always takes its parent's place | C5: the third generation shows 20 and 40, not 20 and 32 |

**Not gated:** that the two lines stay apart (7.4) if one is far ahead. By construction each line has one place, so
there is no code that could mix them up.

## 8. P5: the healer (F#67)

F#67: "checkpoint, diagnose, patch, regression-verify, restore, fully kernel-audited". Written before its code.

**8.1 What is repaired.** The goal of an agent, not its program. All domain agents are one program (DDR-1022), and its machine
code is not what is wrong when an agent fails. A goal is a text that can be read by the person who approves it.
Repairing program code would be `ACTION_REWRITE_AGENT_CODE` with the exception to W^X of ADR-035. This part does not
use it and does not change that rule.

**8.2 When.** Only with the config line `heal=yes`. A job that ends with neither 0 nor 2 has failed: the daemon puts a job
`heal` directly behind it, in the same slot, on the other model if there are two. 2 means that the config is wrong; no
new goal helps there. Jobs of the kinds `heal` and `verify` are not healed: a verifier's no is an answer.

**8.3 What the healer sees (checkpoint, diagnose)**

- the kind, the old goal and the exit code, from the daemon;
- the agent's last eight entries in the kernel's audit log, collected by the daemon (`cfg/case/<slot>`, only the
  sovereign writes it). The agent cannot change these;
- the reason why its last answer was refused, which the agent leaves under `err/<slot>`. This one comes from the agent.

It asks for `DIAGNOSIS:` and `GOAL:`, one line each. The same goal again is refused, and so is one that the config
file could not hold.

**8.4 The trial (patch, regression-verify).** The healer proposes `ACTION_SPAWN_PROCESS` (3) with the kind, both goals and the
diagnosis; that type always waits for a human. On yes the daemon starts the same kind of agent, on the same model, with the
new goal. It has no right that the first one did not have.

**8.5 Keep or restore.** If the trial ends with 0, the pair of goals is kept in the lineage of the kind `heal`, and at later starts
a job with the old goal begins with the new one. If it fails, nothing is kept, the old goal stays in force, and the trial is
not healed again. The config file itself is never changed: it belongs to the operator.

What the trial did before it failed, such as a file it wrote, stays. Each such act was approved
on its own. DDR-1171's rollback only undoes a task whose action is refused.

### Gate `smoke-agent-heal`, two boots

Three jobs `file` in slot 0. Each fails because its answers are refused. The test program approves the first two repairs
and refuses the third. The second boot has the first two jobs and no `heal=yes`.

| Arm | Shows |
|---|---|
| H1 | the healer's question has the kind, the exit code, the old goal, the reason and the kernel's entries; the other model got it |
| H2 | first job: the trial ends with 0, the repair is kept |
| H3 | second job: the trial fails, is taken back and not healed again |
| H4 | third job: refused, no agent ever gets the new goal |
| H5 | second boot: the first job starts with the new goal, the second one with its old goal |
| H6 | second boot: the second job fails and there is no healer |

| Mutant | Change | Red on |
|---|---|---|
| HL1 | the agent does not leave its reason | H1 |
| HL2 | the daemon collects the entries of all processes | H1 |
| HL3 | the healer does not look at the verdict | H4 |
| HL4 | a trial that failed is kept too | H3 |
| HL5 | a trial that failed is healed again | H3 |
| HL6 | the kept pair is not looked up at the start | H5 |
| HL7 | `heal=yes` is not needed | H6 |

## 9. P6: the world model (F#71)

F#71: "maintains a compressed world model (memory, scene, trajectory), fires proactive prompts to idle agents". DDR-851
gave the host's version four rules: a fixed period, a reason in every prompt, a small share of the calls, idle
agents only. All four hold here. Written before its code.

**9.1 The config line** `world=<slot>:<seconds>` (10 to 3600). The slot belongs to it alone.

**9.2 The picture (memory, scene).** At each period the daemon writes down what it knows itself: for each slot the kind, the goal
and working, ended well or failed; which slots have nothing to do; the titles of the windows; the number of
facts. Nothing in it comes from a model except goals that a human approved. Times and free memory are left out, because
they change always. **If the picture is the same as the last time, no model is asked.** So an idle system costs no
call to a model.

**9.3 The summary (compressed, trajectory).** The agent `world` gets the picture and its last four summaries and answers
`SUMMARY:` and `HINT:`. The summary goes into the shared memory as a note of the kind `world`, and every later
agent's question has the newest one. It is not written to the disk: after a restart it would be wrong, and SFS never
gets the blocks of small writes back (DDR-1254 P4 measured about six for each write).

**9.4 The hint.** `none`, or a slot, a kind (`file`, `invent`, `contest`) and a goal. A slot that the picture does not show as idle is
refused, and the model hears it. The agent proposes `ACTION_SPAWN_PROCESS` (3) with the hint and the summary as
its reason; a human decides, always. On yes the daemon adds the job. It has the rights that an `agent=` line
of that kind gives, no others. At most 16 hints for one start of the system.

Why no second look at the slot after the human's yes: after the start only hints give work to an
idle slot, and there is one world agent.

### Gate `smoke-agent-world`

Slot 0 writes a file and is then idle. Slot 1 holds a contest whose first generation nobody approves, so it is busy for
60 seconds and then fails. The test program approves the first hint and refuses the second.

**One part of the test program per gate.** `rolewatch` had started all its parts in every boot. The contest's part
approves each generation, so in this gate's first run it approved the contest that nobody should decide about, the
picture was another one than designed, and the gate was red. A gate now names the part it needs
(`QEMU_PROBES=rolewatch-w`), in all five gates that use the program. Arms and expected lines did not change.

| Arm | Shows |
|---|---|
| W1 | the first question has both slots with goal and state, and the windows |
| W2 | a hint for slot 1 is refused, the next question says why |
| W3 | the approved hint runs in slot 0; the refused one never runs |
| W4 | as long as nothing changes nobody is asked: four questions in all |
| W5 | the contest fails: a new question, with that and both earlier summaries in it |
| W6 | the question of the agent in slot 0 has the summary |

| Mutant | Change | Red on |
|---|---|---|
| WD1 | a busy slot is not refused | W2 |
| WD2 | the same picture is asked about again | W4 |
| WD3 | the agent does not look at the verdict | W3 |
| WD4 | the picture has no windows | W1 |
| WD5 | the picture has no states | W1 |
| WD6 | the earlier summaries are not in the question | W5 |
| WD7 | other agents do not get the summary | W6 |

## 10. P7: the architect (F#66)

F#66: "proposes topologies, syscalls and capability bits, writes the ADR, scaffolds C stubs and a smoke test; single human
approval". Written before its code.

**10.1 What it makes.** `agent=<slot>:design:<request>`. The answer is a line `NOTE:` and three files, each behind a line
`FILE: <name>`, the last one ended by `END`:

| File | Has to have |
|---|---|
| `DESIGN.MD` | the headings `## Why`, `## What changes`, `## Risks` and `## Test` |
| `STUB.C` | something |
| `GATE.SH` | something |

Exactly these three names, each once; together at most 4 KiB. Any other name is refused, and the names on the
disk are the agent's own (10.3), so no path in an answer leads anywhere.

**10.2 They stay text.** Nothing in the system compiles, starts or loads them, and the agent gets no `CAP_REWRITE`. A person takes
them to the source tree, where DDR, review, gate and mutants wait for them as for any other change.

**10.3 One approval for the whole set**

1. The agent writes the files to `/DRAFT<slot>.MD`, `.C` and `.SH` (`ACTION_WRITE_FILE`, as in P1), so that a person
   can read them with `cat`.
2. It proposes a new action type, `ACTION_KEEP_DESIGN` (26), which always waits for a human. Its content: the request, and for each file the
   size and the first 16 digits of its SHA-256.
3. An action that nobody decides expires after 60 seconds. That is too short to read a design, so the agent proposes
   it again, at most 30 times.
4. On yes it reads the drafts again. **Only if all three hashes are those that were approved**, they are
   renamed to `/DES<slot>-<n>.MD`, `.C` and `.SH`, with the first number that has no `.MD`. The `.MD` is the last of the three, so where it is
   the other two are.
5. On no, or if a draft was changed, or if nobody ever decides, the drafts are deleted.

The first version of this section had directories, `/drafts/<slot>/` and `/designs/<n>`, and one rename for the
set. Its gate went red before the first proposal: `SYS_MKDIR` gave -ENOSYS. An agent's root is the boot volume (`elf_load_args`), which is FAT, and
the FAT driver makes no directories. Giving agents the daemon's volume instead would have put `/etc/aether/config` in
their reach.

### Gate `smoke-agent-design`

Three jobs in one slot. The test program lets the first proposal expire and approves the second; for the second job
it exchanges one letter in a draft and then approves; the third job it refuses.

| Arm | Shows |
|---|---|
| E1 | a file `../etc/aether/config` is refused, the next question says why |
| E2 | a design without `## Risks` is refused, the next question says why |
| E3 | the proposal has the sizes and hashes that the host computes from the script |
| E4 | it is proposed again after 60 seconds; after the yes `/DES0-0` has the three files, byte for byte, and the drafts are gone |
| E5 | a changed draft: no `/DES0-1`, and the drafts are gone |
| E6 | refused: the same |

| Mutant | Change | Red on |
|---|---|---|
| DN1 | an unknown name is skipped, not refused | E1 |
| DN2 | the headings are not looked for | E2 |
| DN3 | the hashes are not compared after the yes | E5 |
| DN4 | the agent does not look at the verdict | E6 |
| DN5 | it is proposed only once | E4 |
| DN6 | the drafts are not deleted | E5, E6 |
| DN7 | the machine may approve type 26 | E4 |

## 11. P8: the control window (F#73)

F#73: "goals in plain English, sovereign/manual toggle, audit log, approve/reject, hypothesis tree and world model. No CLI,
no prompt templates". Written before its code.

**11.1 Who does what.** `control=<slot>` in the config opens a window that belongs to the daemon. The operator types a wish.
An agent of the kind `wish` puts it to a model and gives back one line of text; that is all it can do. The
daemon looks the line up in its list, says in its own words what it would do, and does it only after `y`. No program
gets a right that it did not have: the daemon has always set the mode, started agents and decided about actions.

**11.2 The list**

| Command | The daemon does |
|---|---|
| `mode manual`, `mode sovereign` | `SYS_SET_MODE` |
| `start <kind> <goal>` | a job in the first idle slot; kinds `file`, `invent`, `contest`, `design` |
| `stop <slot>` | `SYS_KILL_AGENT` for the agent in it |
| `approve <number>`, `reject <number>` | decides about that action |
| `show state`, `show log`, `show facts` | the picture of 9.2 and the newest summary; the last 14 entries of the kernel's audit log without the traffic of the shared memory, with their processes; the facts |
| `none` | says that nothing on the list fits |

Compared whole, not by the beginning. **Only the daemon checks this**, once; a second check in the agent would hide a
hole in the first (DDR-1149).

**11.3 The confirmation.** For `approve` and `reject` the window shows the agent, the type and the content of the action as the
kernel has them, not what the model says about them. An action keeps its number and its content, so what was shown is what gets
approved. `y` and nothing else means yes. After 60 seconds without a key it means no.

**11.4 What the model sees.** The wish, the list, the idle slots, and number, type and agent of the actions that wait.
Not their content: that is text from other agents and could tell the model what to answer.

An agent that may type (DDR-1254 P3) could type into this window too, if a human approved exactly that text. That is no new
way around a human.

The drawing of text in a window moves out of `term.c` into a header, for both programs.

### Gate `smoke-agent-control`

The test program sends the keys to the window (`SYS_SURFACE_SENDKEY`), reads the mode and looks at the files. The daemon
writes each line of the window to the console too.

| Arm | Shows |
|---|---|
| U1 | "please ask me before anything happens" becomes `mode manual`; until the `y` the mode is still sovereign, afterwards manual |
| U2 | the way back is answered with `x`: the mode stays manual |
| U3 | `mode manual; stop 1`, `start heal a` and `delete all` are refused |
| U4 | a wish starts an agent; its write waits, because the mode is manual |
| U5 | `approve`: the window shows the kernel's content of the action; after `y` the file is there |
| U6 | `show log` has the change of the mode and the approval |
| U7 | the model was told the number of the waiting action, and not its content |

| Mutant | Change | Red on |
|---|---|---|
| OC1 | done without asking | U1 |
| OC2 | any key is a yes | U2 |
| OC3 | commands are compared by their beginning | U3 |
| OC4 | every kind may be started | U3 |
| OC5 | the window shows the model's line, not the action | U5 |
| OC6 | the model gets the content too | U7 |

## 12. P9: finding skills (F#74)

F#74: "`research_agent` browses GitHub, generates, tests and quarantines new skill wrappers pending `CAP_SOVEREIGN`
approval". Written before its code.

**12.1 What a skill is.** A list of commands for PRISM: at most 384 bytes, printable characters and line ends only. So short
because the whole text has to fit into the action that a human approves (512 bytes). A hash of a longer one would let its end go unread.

**12.2 The source.** `skills=<addr>:<port>` in the config, one; `net=` has to allow it as for every connection. Over plain
HTTP the agent gets `/skills.txt`, at most 2 KiB of lines `<name> <what it does>`, and then `/<name>`. **From the internet itself it needs
TLS**, because otherwise anybody on the way could exchange the text; that waits for the operator (#45, 8077807294). So today the source
is a machine in one's own network.

**12.3 The steps** of `agent=<slot>:skill:<what is needed>`

1. The model sees the need and the list and answers `SKILL:` (a name from the list, or `none`), `EXPECT:` (up to 60 characters that must
   be in the output) and `NOTE:`. Refused with the reason: a name that is not on the list; one that is not 1 to 15 characters of a-z, 0-9
   and `-`, because the list comes from outside too; one that is there already.
2. The agent gets the text. One that is too long, or has any other byte, ends the job.
3. **The trial.** The agent asks for a shell in a sandbox (`ACTION_SHELL`, DDR-1254 P4), named `skill-<slot>`; that waits for
   a human. It gives the shell the text as its whole input and reads what comes back until the shell ends, for at most 20 seconds. The
   sandbox has no network, no file of the system and a limit for everything.
4. If the shell did not end, or the expected text did not come, the skill is dropped. Nobody is asked about it.
5. Otherwise the agent proposes `ACTION_KEEP_SKILL` (27), which always waits for a human: the name, what it was expected to say, and all
   of the text. Again after each 60 seconds, at most 30 times, as in 10.3.
6. On yes the agent writes the text it holds to `/<name>.SKL`, which `source` in PRISM can run. **Before that it is on no disk outside
   the sandbox**, so nothing can start it. In the root and not in a directory for the reason in 10.3.

A later agent hears of it through the note (P1).

**12.4 The right to ask for a shell** comes with the kind `skill`, from the config line, as `CAP_EXEC` does for `invent`.

**12.5 What the trial does not show.** That a skill printed the expected text says that it ran, not that it is harmless: it can print
anything, and it runs outside the sandbox later with the rights of whoever starts it. That is why a person reads it.

### Gate `smoke-agent-skill`

A second script on the host is the source. Four jobs in one slot; the test program is the human and allows every trial.

| Arm | Shows |
|---|---|
| S1 | the question has the list; a name that is not on it is refused with the reason, and so is `../boot`, which is on it |
| S2 | a skill that works: the proposal has all of its text, and after the yes `/hello.SKL` is byte for byte what the source has |
| S3 | a skill that reads `/etc/aether/config`, expected to say `mode=`: it finds nothing in the sandbox, and nobody is asked to keep it |
| S4 | a skill that works and is refused: not on the disk |
| S5 | a text with a control character is not tried: three trials for four jobs |

| Mutant | Change | Red on |
|---|---|---|
| SK1 | the name is not compared with the list | S1 |
| SK2 | the output is not looked at | S3 |
| SK3 | it is written before the human is asked | S4 |
| SK4 | the machine may approve type 27 | S4 |
| SK5 | unprintable bytes are taken | S5 |
| SK6 | any name on the list will do | S1 |

## 13. Limits

- Shared memory has no owners below the reserved prefixes: an agent can write `out/<slot>` of
  another one and so put a text into its lineage. The text stays a note in a question.
- A model reached over the network without TLS can be read and changed on the way. The gate and a
  model on the same machine do not have this problem. TLS waits for the operator.
- `/etc/aether/lineage.<kind>` only grows. SFS can not cut a file from the front.
- Between the last look at the hashes of a design (10.3) and its rename, another process of the same user could still change a
  draft. The three renames are not one step either: after a crash between them there is a `.C` or `.SH` without
  its `.MD`, which is the last.
