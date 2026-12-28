# DDR-1254: what an agent may do on the desktop, in a shell and to the kernel (C7.1)

Status: design, before code. Ref: DDR-1168 (scope, items 5 to 7), `docs/VISION.md` section 1, DDR-1149 (domain capabilities, the pattern used here), DDR-1222 and DDR-1225 (accounts, access profiles), DDR-1253 (the action queue). Owner: #45 comments 6201467383 item 2, 6199872798 item 3 and 6201619419.

| Part | Content | Branch |
|---|---|---|
| P1 | an agent is never root | `c71-agent-root` |
| P2 | reading the state of the windows | `c71-ui-read` |
| P3 | typing into a window | `c71-ui-input` |
| P4 | a shell in a sandbox | section 5 |
| P5 | proposals for kernel settings | amendment, with its design |

The sandboxed browser waits for TLS and its trust anchor (question 8077807294 on #45). DDR-1168 refuses one that speaks plain HTTP only.

**Who merges.** These parts change what an agent may do. The features are the operator's (comments above), but the stop list names the permission model, so each PR says so and waits for the operator.

## 1. What is wrong today

`docs/VISION.md` says that an agent has "no ambient authority". It has. The daemon runs as user 0, an agent gets its spawner's user (DDR-1222 A3), and many system calls ask only for user 0. So without any capability an agent can today

- read every key that is typed, also a password (`SYS_KEY_POLL`, `SYS_INPUT_POLL`);
- type keys itself, as if from the keyboard (`SYS_INPUT_HELP`, operation 2). In Sovereign mode that includes Super+Q and the Enter that confirms it;
- map the pixels of every window and the whole screen, to read and to write (`SYS_SURFACE_CMAP`, `SYS_FB_MAP`);
- read the audit log and the kernel log (`SYS_READ_AUDIT`, `SYS_DMESG`);
- mount, load the access policy if none is loaded, start virtual machines, make snapshots.

Besides, `SYS_SURFACE_POLL` asks for nothing at all: every process of every user gets the titles, places and sizes of all windows.

An operator who loads an access policy (DDR-1225 P6) can take the first list away from agents. Without a policy nothing does. This is from the source. P1's gate shows it in a boot.

## 2. P1: an agent is never root

**2.1** `cred_is_root()`, the one test behind all of these calls, is false for an agent and for every process that descends from one (`is_agent`, or `agent_depth` above 0, which `fork` hands on and `execve` keeps). The same holds for `SYS_UNSHARE` and `SYS_USERMAP`, which ask the same question under a lock. A refusal goes into the audit log as `AR_CAP_DENIED`, as every other refusal of an agent does.

**2.2** `SYS_SURFACE_POLL` lists all windows for root and only the caller's own for everybody else. The desktop runs as root.

**2.3 What stays, and is not closed by this part.** Two powers of user 0 do not go through `cred_is_root()`:

- the file permissions let user 0 through everywhere, so an agent of user 0 can still open every file;
- user 0 may signal every process, so such an agent can end the desktop.

An access profile (DDR-1225 P6) limits both, and P4 gives a shell a file tree of its own. The full answer is a user of its own for every agent. That changes DDR-1222 A3 ("the spawner's ids") and what agents can do on the FAT volume, where only user 0 may create or remove a file, so it needs its own design. `SYS_SETRESUID` stays as it is: from user 0 it leads only to fewer rights. Calls that ask for `is_sovereign` were never open to an agent.

### Gate `smoke-agent-root`

One test program, `user/agentroot.c`, started three times as user 0: as a normal process, as an agent, and as an agent whose forked child does the test.

| Arm | Shows | Expected |
|---|---|---|
| A | the normal process: none of the eleven calls is refused for lack of rights | `who=root n=11 refused=0` |
| B | the agent: all of them are | `who=agent n=11 refused=11` |
| C | the agent's child: all of them are | `who=child n=11 refused=11` |
| D | the list of windows, with the test desktop's windows and one of its own: root sees the others too, the agent only its own | `all=1`, `own=1 others=0` |

The calls: `INPUT_POLL`, `KEY_POLL`, `MOUSE_POLL`, `INPUT_HELP`, `SURFACE_CMAP`, `FB_MAP`, `FB_FLUSH`, `DISPLAY`, `READ_AUDIT`, `DMESG`, `MOUNTNS`. Arm A matters: without it, a call that refuses everybody would pass.

| Mutant | Change | Red on |
|---|---|---|
| AR1 | `cred_is_root` does not ask whether the caller is an agent | B |
| AR2 | it asks for `is_agent` only | C |
| AR3 | `SYS_SURFACE_POLL` lists every window for everybody | D |
| AR4 | it lists only the caller's own for root too | D, `all` |

**Not gated:** the audit record, and `SYS_UNSHARE` and `SYS_USERMAP`.

## 3. P2: reading the state of the windows

**3.1 The capability.** New right `CAP_UI_READ` (bit 28), resource type `RES_DOMAIN`, resource `DOMAIN_RES_UI`, minted by the kernel only, in the shape of DDR-1149: a flag in the thread (`is_uiread`, the door) and a handle that `cap_authorize` checks. Both are needed. `fork` hands on neither.

**3.2 Who grants it.** The operator, in `/etc/aether/config`: `ui=read`. The daemon then starts its agent with `SYS_SPAWN_TASK` and the new flag `TASK_FLAG_UI_READ` in the task's budget, and the kernel sets the capability before the agent runs. Only a sovereign process may make that call. An agent that starts an agent cannot pass it on. Any other value of `ui=` grants nothing.

**3.3 The call.** `SYS_UI` (162), operation `UI_LIST` `(buffer, length)`: one record per window that is shown, back to front: number, generation, place, size, order, whether it has the focus, title. The result is how many windows there are; at most as many records as fit are written. No pixels, no keys, no content, and not whose window it is: P3 names a window by number and generation. A window has no more structure than that in V1: programs draw their own pixels, so an agent learns that a window is there and what it is called, not what stands in it.

**3.4** Each list goes into the audit log (`AR_UI_READ`, 34, with the number of windows). A refusal is recorded as `AR_CAP_DENIED` with the number of the call, 162.

**3.5** Access profiles apply on top: a profile without the class WINDOW is refused.

**3.6 A use.** The agent of the base image gets the task `windows`: it waits until a window is there and prints the titles. C7.2's agents build on it.

### Gate `smoke-agent-ui`

One boot with the desktop, its test windows ALPHA (100,100) and BETA (140,140, with the focus), and an SFS root whose config says `task=windows` and `ui=read`. `user/agentui.c` runs in five roles, all user 0.

| Arm | Shows | Expected |
|---|---|---|
| L | the agent with flag and handle: both windows, with place, size, generation and focus | `alpha=1 beta=1 focus=1` |
| S | a buffer for one record: the full number comes back, the second record is untouched; operation 9; a bad pointer | `all=1 kept=1 op=-22 ptr=-14` |
| R | refused: flag without handle, handle without flag, a normal root process, the child of the agent of L | four times `r=-1` |
| E | from the config file to the agent: the base agent prints its list | `PRADYOS_AGENT_WINDOWS ok n=` |
| A | the audit log has a list with at least two windows, and at least four refusals of call 162 | `read=1 refused=1` |

| Mutant | Change | Red on |
|---|---|---|
| UR1 | the flag is not asked for | R, handle without flag |
| UR2 | the handle is not asked for | R, flag without handle |
| UR3 | neither is | R, root |
| UR4 | `fork` hands on both | R, child |
| UR5 | the kernel does not grant at spawn | E |
| UR6 | the focus is not filled in | L |
| UR7 | nothing is recorded | A |

**Not gated:** the access profile, the order of the records (the same code as `SYS_SURFACE_POLL`, which the desktop uses), and that a title can contain something private.

## 4. P3: typing into a window

This part needs DDR-1253 (the queue's lock), which is merged into its branch.

**4.1** New right `CAP_UI_INPUT` (bit 29) in the same shape; `ui=read,input` in the config file and `TASK_FLAG_UI_INPUT`. It is asked for when the action is submitted (`domain_cap_ok`). Only the owner of an approved action can go on from there, so asking again later would only hide one check behind the other (DDR-1149).

**4.2 What is approved is what is typed.** An agent submits the action `ACTION_UI_INPUT` (22) with a window's number, its generation and up to 31 characters. It then calls `SYS_UI`, operation `UI_TYPE`, with the action's number and nothing else. The kernel takes the characters **from the queue's entry** and gives the entry back, whatever comes of it. So an agent cannot show one text and type another, cannot type one approval twice, and cannot keep an approval for a later moment.

**4.3 A human always decides.** `ACTION_UI_INPUT` joins the actions that wait in Sovereign mode too, like starting a program and deleting a file. A root terminal is a window like any other: with automatic approval an agent would type its way around P1.

**4.4 The operator sees it.** Until now no call showed what an action contains, so every approval was blind. New operation `UI_ACTION`, for sovereign processes only: number, type, agent, state and content of the first action from a given number on. So the operator can also find out what is waiting, which no call told either. PRISM gets `action list` and `action show <number>`. This serves all action types.

**4.5 Where it may type.** All of these must hold at the moment of typing, under the lock of the window table:

- the window still exists, with the same generation (a number can be reused, DDR-998): else -ENOENT;
- it has the focus, so the operator sees it happen: else -EBUSY;
- its owner is a process that the agent may signal (`cred_may_signal`, and the access profile's rule). Who may not even stop a program must not steer it: else -EPERM;
- its owner is not sovereign. Otherwise an agent could approve its own actions through the operator's tools: else -EPERM.

The owner's rights are looked up before the lock and the generation is compared under it. An owner that ends takes its windows along, so the same generation means the same owner.

**4.6** Allowed are the printable ASCII characters, Enter, Tab and Backspace, ended by a zero: else -EINVAL. They go into that window's own queue, as the desktop's `SYS_SURFACE_SENDKEY` does, never into the keyboard's. So no shortcut of the desktop can be reached, and nothing that asks the operator to confirm. All characters fit or none is typed (-ENOSPC).

**4.7** Audit: `AR_UI_INPUT` (35) with window and count, and a refusal for lack of rights as in 3.4. Not the text: it can be secret, and the operator has seen it.

**4.8 Not in V1:** pointer events. Windows receive none today, only the wheel. Moving, raising and closing windows stay with the operator.

### Gate `smoke-agent-type`

One boot with the desktop, in Sovereign mode. `user/agenttype.c` is four processes of user 0: a program with a window NOTE, a sovereign operator with a window SOV, an agent with the right to read only, and the agent under test. The operator reads each action with `UI_ACTION` and approves it, except the text `no`. A text that starts with `R` makes it give the window the focus first.

| Arm | Shows | Expected |
|---|---|---|
| T1 | it waits although the mode is Sovereign, then types: 10 characters with Enter; the operator saw the same text; NOTE got them | `early=-11 r=10`, `saw=Rhi there mode=1`, `got=Rhi there` |
| T2 | the same number again; a rejected one | `again=-3 no=-13` |
| T3 | wrong generation; a window without the focus; a control character; no character | `gen=-2 focus=-16 ctl=-22 empty=-22` |
| T4 | a second text does not fit: nothing of it is typed | `first=20 second=-28 kept=20` |
| T5 | the operator's own window, with the focus | `sov=-1` |
| T6 | the agent as user 1000, on the window of user 0 | `other=-1` |
| T7 | the agent asks for `UI_ACTION`; the agent without the right submits | `show=-1`, `submit=-1` |
| T8 | the last text arrives directly after the first: nothing of what was refused came to NOTE | `got=Rend` |
| T9 | the audit log has the typing and the refusals | `typed=1 refused=1` |

| Mutant | Change | Red on |
|---|---|---|
| UT1 | the action is approved automatically | T1, `early` |
| UT2 | the entry is not given back | T2, `again` |
| UT3 | a rejected one counts as approved | T2, `no` |
| UT4 | the generation is not compared | T3, `gen` |
| UT5 | the focus is not asked for | T3, `focus` |
| UT6 | the characters are not checked | T3, `ctl` |
| UT7 | as many as fit are typed | T4 |
| UT8 | a sovereign owner is not refused | T5 |
| UT9 | the right to signal is not asked for | T6 |
| UT10 | `UI_ACTION` is open to everybody | T7, `show` |
| UT11 | the right is not asked for on submission | T7, `submit` |
| UT12 | nothing is recorded | T9 |

**Not gated:** the access profile, and that an operator who approves knows what a text will do in a program.

## 5. P4: a shell in a sandbox

**5.1 What is open today.** [Certain] An agent may fork (up to three levels deep, DDR-838) and then replace itself with any program through `SYS_EXECVE`, the shell included, with nobody asked. The new program has the agent's user and the whole file tree. So a sandbox is worth something only if it is also the only place where an agent's process may start a program.

**5.2 The rule.** `SYS_EXECVE` gives -EPERM, with an audit record, to an agent and to everything that descends from one, unless the process is in a sandbox. Forking stays as it is.

**5.3 Starting the shell.** New right `CAP_SHELL` (bit 30, same shape), `shell=yes` in the config file, `TASK_FLAG_SHELL`. An agent submits the action `ACTION_SHELL` (23) with the name of a sandbox (1 to 15 characters: a-z, 0-9, `-`). It always waits for a human, as every start of a program does. Then `SYS_SHELL(action, in, out)` (163) uses up the approval as in 4.2, and the kernel starts PRISM from its own image. `in` and `out` must be the agent's own ends of pipes: the shell reads commands from the first and writes everything to the second. It gets no other descriptor and not the console.

One approval is for one shell, not for each command. That is the point of the box: inside it the agent may do what it likes, because what can be reached from there is little.

**5.4 The box.** Everything is set by the kernel before the first instruction, with the parts of DDR-1225:

| Part | Setting |
|---|---|
| files | `/` is `/sandbox/<name>` on the volume of the AETHER daemon. The kernel makes the directory if it is missing, for the box's user only. No mount points |
| user | a range of ids of its own: outside 100000, inside 0. So nothing that belongs to anybody else can be written, signalled or changed |
| processes | a namespace of its own, the shell is number 1. When it ends, all in it end |
| network | an empty list of destinations; and the calls are refused anyway |
| calls | only those a shell and simple programs need (files, memory, processes, signals, time, threads). No windows, sockets, actions, audit log, keys, shared memory, devices |
| rates | half a CPU, 32 MiB of memory, 4 MiB/s of disk traffic |
| total | 8 MiB of the disk, for the life of the shell. After that -ENOSPC. New in the resource group: a rate alone fills any disk in time. Every write counts as whole pages plus 24 KiB; a new or changed name or mode is a write of 4 KiB, cutting a file to a length one of that length |
| profile | the agent's |

The 24 KiB: the first version counted bytes, and its gate went red on a full disk. Measured then: a write of 4 KiB takes 6.1 blocks of SFS for good (544 writes, 3346 blocks), because the tree and inode blocks it replaces are not used again (C2.3 P2 waits for the operator, #45 comment 7824376760). A write of one byte takes as many. On a very large tree it can be about twice as much. So 8 MiB are some 290 small writes; a program that writes in large pieces gets nearly all of it.

**5.5 Life.** An agent has at most one shell at a time (-EBUSY). When the agent ends, however it ends, its shell is killed. So the agent's own budget (DDR-1170) bounds the shell too.

**5.6 Who cannot.** An agent that is itself confined (a view, a namespace, an id range, a call filter or a resource group) gets -EPERM. So does one with an undo log (DDR-1171), which could not take back what the shell did. The box is made from nothing, not from the caller, so it could otherwise hand such an agent more than it has.

**5.7** Audit: `AR_SHELL` (36) with the shell's process number. Not the commands.

### Gate `smoke-agent-shell`

The FAT image also holds `BOX.ELF`, a program that tries things from inside. `user/agentshell.c` is the operator (sovereign, approves every shell except `no`, and puts `BOX.ELF` into the sandbox once it exists), an agent without the right, and the agent under test.

| Arm | Shows | Expected |
|---|---|---|
| B1 | it waits in Sovereign mode; a rejected one; a bad name; a descriptor that is no pipe; the shell runs; the same approval again; a second shell while one runs | `early=-11 no=-13 name=-22 fd=-9 start=1 again=-3 two=-16` |
| B2 | commands work: `touch a`, then `ls /` shows it | `ls=1` |
| B3 | `BOX.ELF` starts inside; the agent itself and its child cannot start the same program | `in=1 self=-1 child=-1` |
| B4 | from inside: files outside, by four spellings; what the process list shows; a signal to the agent | `out=0 procs=2 kill=-3` |
| B5 | from inside: seven calls that the box refuses | `calls=7` |
| B6 | from inside: 48 MiB of memory; writes of 100 bytes until one is refused: after 201 to 292, where the disk has room for over 500 | `mem=-12 disk=1` |
| B7 | the agent ends while a program in the box runs on: nothing of it is left | `left=0` |
| B8 | the agent without the right submits; a start is in the audit log | `submit=-1`, `started=1` |

| Mutant | Change | Red on |
|---|---|---|
| BX1 | the action is approved automatically | B1 `early` |
| BX2 | the name is not checked | B1 `name` |
| BX3 | any descriptor will do | B1 `fd` |
| BX4 | a second shell is allowed | B1 `two` |
| BX5 | an agent may start programs anywhere | B3 `self`, `child` |
| BX6 | the box has no view | B2: the shell stands in the root of the whole volume, where it may create nothing |
| BX7 | the box has no process namespace | B4 `procs` |
| BX8 | no calls are refused | B5 |
| BX9 | no memory limit | B6 `mem` |
| BX10 | no limit on the total | B6 `disk` |
| BX14 | the total counts bytes | B6 `disk` |
| BX11 | the shell outlives the agent | B7 |
| BX12 | the right is not asked for | B8 `submit` |
| BX13 | nothing is recorded | B8 `started` |

**Not gated:** the id range (hidden behind the view: from inside no file of another user can be named), the network list (hidden behind the refused calls), the two rates, and 5.6.

**Limit of the total:** SFS writes whole new blocks for a small change and frees the old ones later. While a volume has snapshots they are not reused, so many small writes there can take more room than the total says. `SYS_FSYNC` is not among the allowed calls, so a shell cannot force each small write to the disk by itself.

## 6. P5: proposed tunings

The owner's words (6201619419): agents may propose kernel tunings, "but the kernel validates them against fixed bounds and audits them, agents never directly run the scheduler, memory manager or security decisions".

**6.1 What can be tuned.** Three numbers that are fixed in the code today. The table with the bounds is constant, in the kernel. Nothing can add a knob or move a bound at run time.

| Knob | Today | Lowest | Highest | Used for |
|---|---|---|---|---|
| 0 `slice` | 2 ticks (20 ms) | 1 | 10 | how long an ordinary thread runs before the next one gets its turn |
| 1 `writeback` | 500 ticks (5 s) | 100 | 3000 | how old a changed file page may get before it is written |
| 2 `reclaim` | 2048 pages (8 MiB) | 1024 | 8192 | below how much free memory pages go to the swap disk. It stops at one and a half times that |

A tuning only changes speed. The highest `writeback` means that a crash can lose 30 seconds of work instead of 5; a program that calls `fsync` loses nothing, as before. The real-time slice, the share kept free from real-time threads, the lowest memory reserve and everything about security are not knobs.

**6.2 The way.** New right `CAP_TUNE` (bit 31, same shape), `tune=yes` in the config file, `TASK_FLAG_TUNE`. The agent submits the action `ACTION_TUNE` (24) with the knob and the value. The kernel checks both at once: an unknown knob or a value outside the bounds gives -EINVAL and never reaches the operator. It then waits for a human, in both modes. With the approval the agent calls `SYS_TUNE` (164). The kernel checks the bounds a second time, stores the number and records it.

**6.3 `SYS_TUNE(op, a, b)`:**

| Op | Who | Does |
|---|---|---|
| 0 GET | everybody | the knob's value now |
| 1 APPLY | the agent whose approved action it is | stores the approved value |
| 2 RESET | the sovereign operator only | every knob back to its value of today |

A value stays until the next one, a RESET, or the next start. Nothing is stored on disk.

**6.4** Audit: `AR_TUNE` (37). The record's number holds the knob, the old and the new value (8, 28 and 28 bits). A RESET makes one record for each knob it changes. An agent with an undo log (DDR-1171) gets -EPERM: the undo would not take the number back.

### Gate `smoke-agent-tune`

`user/agenttune.c`: the operator (approves everything except a `slice` of 9), an agent without the right, and the agent under test.

| Arm | Shows | Expected |
|---|---|---|
| Q1 | below, above, no such knob; then the bounds themselves are allowed | `low=-22 high=-22 knob=-22 edge=1` |
| Q2 | it waits; a rejected one; applied; the same approval again | `early=-11 no=-13 set=0 again=-3` |
| Q3 | two programs that only compute share one processor. How long one runs before the other gets its turn, with `slice` 2 and with 10 | `short=1 long=1` |
| Q4 | a file is changed and left alone. After 3 seconds its page is still not written with `writeback` 500, and is with 100 | `kept=1 written=1` |
| Q5 | the agent calls RESET; the operator does, and reads all three | `agent=-1 reset=0 same=1` |
| Q6 | the audit log has every change with the right numbers | `log=1` |
| Q7 | the agent without the right submits | `submit=-1` |

| Mutant | Change | Red on |
|---|---|---|
| TU1 | the submit does not check the bounds | Q1 |
| TU2 | the action is approved automatically | Q2 `early` |
| TU3 | the slice in use is the constant | Q3 `long` |
| TU4 | the write-back age in use is the constant | Q4 `written` |
| TU5 | anybody may reset | Q5 `agent` |
| TU6 | RESET forgets one knob | Q5 `same` |
| TU7 | nothing is recorded | Q6 |
| TU8 | the right is not asked for | Q7 |

**Not gated:** the second check of the bounds (it can only fail if the first one is broken), the effect of `reclaim` (its number is read back in Q5; a gate would need a machine short of memory twice), and the -EPERM of 6.4.

## 7. Limits and stop list

- P1 takes rights away from agents. A task that needed them must be done by the operator, or get a capability of its own later.
- No key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened.
- The permission model changes: see "Who merges".

QEMU (TCG) only, not verified on real hardware.
