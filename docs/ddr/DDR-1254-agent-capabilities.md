# DDR-1254: what an agent may do on the desktop, in a shell and to the kernel (C7.1)

Status: design, before code. Ref: DDR-1168 (scope, items 5 to 7), `docs/VISION.md` section 1, DDR-1149 (domain capabilities, the pattern used here), DDR-1222 and DDR-1225 (accounts, access profiles), DDR-1253 (the action queue). Owner: #45 comments 6201467383 item 2, 6199872798 item 3 and 6201619419.

| Part | Content | Branch |
|---|---|---|
| P1 | an agent is never root | `c71-agent-root` |
| P2 | reading the state of the windows | `c71-ui-read` |
| P3 | typing into a window | `c71-ui-input` |
| P4 | a shell in a sandbox | amendment, with its design |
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

## 5. Limits and stop list

- P1 takes rights away from agents. A task that needed them must be done by the operator, or get a capability of its own later.
- No key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened.
- The permission model changes: see "Who merges".

QEMU (TCG) only, not verified on real hardware.
