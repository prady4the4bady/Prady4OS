# DDR-1225: isolation (C3.2)

Status: design, before code. P1 is complete below. P2 to P6 are scoped; each gets its own amendment before its code. Ref: DDR-1222 (credentials), DDR-1170 (task budgets), DDR-731/734 (CAP_NET, egress allowlist), DDR-1213 P4 (mount points). QEMU (TCG) only, not verified on real hardware.

## 0. Scope and order

The checklist gives C3.2 four items: namespaces, resource groups, operation-level system call filtering, mandatory access control hooks. Phases:

| Phase | What | Why in this place |
|---|---|---|
| **P1** | system call filter, `io_uring` included | smallest; needs only C3.1's `struct cred`; every later phase can use it in its escape tests |
| P2 | process, hostname and IPC namespaces | plain tables of names, no driver involved |
| P3 | mount namespace | a per-process view of DDR-1213 P4's mount-point table |
| P4 | network and user namespaces | the two with open design questions (§4) |
| P5 | resource groups: CPU quota, memory limit, I/O | builds on the scheduler classes, the working-set soft limit and the I/O scheduler |
| P6 | mandatory access control hooks | last, because it must see every object the phases before it add |

## 1. What exists (on `8a8b0723`, C3.1 with the C2.3 stack)

[Certain] from the code:

- `syscall_dispatch` (`kernel/syscall/syscall.c`) is the only way in from ring 3. It checks the number, the agent rate limit, the time budget and a checkpoint, then calls `table[num]`. Nothing limits which numbers a process may use.
- `io_uring` runs a read or a write per queue entry in `run_sqe`, without `syscall_dispatch`. A check in the dispatcher alone is bypassed by `SYS_IO_URING_ENTER`. DDR-1170 met the same problem for the byte budget and charges it in `run_sqe`.
- Processes come from `fork`, `clone` and the two agent spawn calls. With DDR-1222 Amendment 3 all three carry `struct cred`: copied, shared, copied. `execve` keeps it.
- There is no set-user-id on `execve` (DDR-1222 §6), so a filter cannot be used to mislead a program that gains rights by being run.

## 2. P1: the system call filter

### 2.1 State

`struct cred` gains `uint64_t sc_deny[3]`, one bit per number up to `MAX_SYSCALLS` (192). A set bit is a refused call. All zero is no filter, which is what every process has until it asks. Living in `struct cred`, the filter covers all threads of a process at once and follows `fork` and agent spawns with no extra code.

Bits are only ever set, with an atomic OR. A reader needs no lock: it loads one word, and a call that races with the filter being set may go either way.

### 2.2 The call

`SYS_SCFILTER(const uint64_t allow[3], flags)`, number allocated at code time. It refuses every number not in `allow`, on top of what was refused before: `sc_deny |= ~allow`. `flags` must be 0 (`-EINVAL`). No privilege is needed, because it can only take away.

- **An allow list, not a deny list.** A system call added later, or one the caller did not think of, is refused by default. `SYS_WRITEV` next to `SYS_WRITE` is the example.
- **Three numbers are always allowed:** `SYS_EXIT`, `SYS_THREAD_EXIT`, `SYS_SIGRETURN`. A process that could not call them could not end, or could not leave a signal handler.
- **A refused call returns `-EPERM`** and has no effect. It still counts against an agent's rate limit. Killing the caller instead is not built; it can be a flag later.

### 2.3 Where it is checked

1. `syscall_dispatch`, after the rate, budget and checkpoint checks, right before the handler.
2. `run_sqe`, first thing: a write entry needs `SYS_WRITE`, a read entry `SYS_READ`. A refused entry completes with `-EPERM`; the rest of the batch runs.

A new `io_uring` operation must name its system call. The mapping is one function with no default: an unknown opcode is refused with `-EINVAL`, as today.

### 2.4 Limits

- It filters numbers, not arguments. Which files or hosts a process may reach stays with capabilities, mode bits and the egress allowlist.
- It does not take back what is already open or mapped. A writable shared mapping still changes its file with `SYS_WRITE` refused.
- A filter covers what the process starts afterwards. If one thread sets it while another is inside `fork`, the child may have been copied before the change. A program that filters itself does it before it starts threads.
- `SYS_SIGRETURN`'s exemption has no arm; F7 shows the shared rule with `SYS_EXIT`.
- No program ships with a filter in P1. Giving the agent template one is P1b, with its own arm, so that a wrong list shows up alone.

### 2.5 Gate `smoke-scfilter` (a pack program; no new embedded bytes)

| Arm | Shows | On the unfixed tree |
|---|---|---|
| F0 | the call returns 0, and an allowed call still works | `-ENOSYS` |
| F1 | a number left out returns `-1`, and its effect did not happen (`SYS_UNLINK`, then the parent opens the file) | the file is gone |
| F2 | a second call allowing everything does not bring it back | the call works |
| F3 | with `SYS_WRITE` left out and `SYS_IO_URING_ENTER` allowed: a write entry completes `-1` and the pipe stays empty; a read entry in the same batch works | the write lands |
| F4 | a forked child is refused the same number | works |
| F5 | a filter set by one thread holds for a thread that was already running | works |
| F6 | after `execve` the new program is refused the same number: `/EXECTEST.ELF` with its output on a pipe and `SYS_WRITE` left out leaves the pipe empty and exits 0; the same run without a filter, first, fills it | the pipe is filled |
| F7 | with an empty allow list a child still exits, and the parent reads its status | the call does not exist |

| Mutant | Change | Red on |
|---|---|---|
| S1 | the dispatcher does not check | F1, F2, F4, F5, F6 |
| S2 | the filter is assigned, not ORed | F2 |
| S3 | `run_sqe` does not check | F3 |
| S4 | `cred_dup` clears the filter | F4 |
| S5 | the three numbers are not exempt | F7 |

S1 lands on five arms because they share the check; S2 to S5 each land on one. F5 has no mutant of its own: DDR-1222's A9 (a thread gets a copy instead of a reference) breaks it, and D11 already covers that. F6 has none because no code in `execve` touches the credential.

An agent spawned by a filtered process gets the filter through DDR-1222 Amendment 3's copy, whose mutant A14 is red on D17. It is not repeated here.

### 2.6 Cost

In the source: one load, one bit test and one branch per system call. In the built kernel, which is compiled without optimisation, an allowed call executes **46 more instructions**: 10 in `syscall_dispatch`, 9 in each of two calls to `this_cpu`, and 18 in `cred_sc_denied` (counted from the disassembly of `build/kernel.elf`, default build). That is a count, not a time (CLAUDE.md, non-negotiable 15). An `io_uring` entry executes a similar check of its own.

## 3. P2, P3, P5, P6: scope only

- **P2.** A process namespace gives its members their own numbers and hides everyone else's; every call that takes or returns a process number goes through one translation. There is no hostname in the kernel today, so the hostname namespace also adds the calls that read and set it. The IPC namespace holds the shared-memory keys and names. Escape arms: signal, wait for, list and attach to something outside.
- **P3.** The four mount-point entries (`g_mp`) become a table per namespace; a new one starts as a copy, and entries can be removed. Escape arms: `..` past the root, and a descriptor opened before the change.
- **P5.** A group holds processes and three limits. A new process joins its parent's group. Escape arms: fork out of a limit, and work done on the process's behalf by a kernel thread.
- **P6.** One hook per object class at the place the capability check already is, with a default policy that refuses nothing, so existing gates see no change until a policy is set.

## 4. P4: questions to settle in its amendment

- **Network.** lwIP runs one stack with one interface. A separate stack per namespace is a large change. The smaller choice: a namespace owns its egress allowlist and its sockets, and a new one starts with no egress at all. That isolates agents from each other and from the network, but it is not a second network. P4's amendment picks one and says plainly which.
- **User.** A user namespace maps ids, so that uid 0 inside is not uid 0 outside. Every `euid == 0` check from C3.1 must then name which namespace it means. P4 lists them all first.

## 5. Stop-list check

No key, secret, credential or trust root: P1 adds a bit mask to `struct cred` and authenticates nobody. No boot loader, KASLR, workflow or merge setting. No gate, mutant or `gate_shards` entry is loosened; one gate is added. Checklist scope and order do not change; §0 orders phases inside C3.2.

## 6. Amendment 1: P2a, process namespaces (before the code)

P2 is split, one feature per PR: **P2a** process namespaces (this section), **P2b** the hostname (§6.8). Code starts after DDR-1222 Amendment 4 and DDR-1215 batch 2 are in: the first makes another process's `cred` safe to read under the scheduler lock, the second makes room.

### 6.1 State

```c
struct pidns {
    uint32_t refs;      /* credentials that point here */
    uint32_t next;      /* the next number to give out, from 1; never reused */
    uint32_t init_tgid; /* global number of number 1; 0 before it exists */
    uint32_t ended;     /* number 1 has exited: nobody can join */
};
```

- `struct cred` gains `ns` (the namespace this process is in, NULL for the root one) and `ns_kids` (the one its next children go into, normally the same). Both hold a reference. All threads of a process share them.
- `struct tcb` gains `nsnum` (this thread's own number) and `nstgid` (its process's), both 0 in the root namespace and set explicitly in `sched_create_state`.
- The kernel keeps using global numbers for itself: audit records, agent slots, locks, surfaces, log lines. Only values that cross to or from ring 3 are translated.

### 6.2 The call

`SYS_UNSHARE(flags)`, `flags = NS_PID` (1); anything else is `-EINVAL`. It creates a namespace for the caller's **future children**. The caller stays where it is, because a process whose own number changes under it would break every program that remembers it. The first child is number 1.

- **euid 0 only** (`-EPERM`). An unprivileged use can be allowed later; it would need a limit on how many there are.
- **One level.** A process that is already in a namespace, or has already asked for one, gets `-EPERM`. Nesting needs one number per level for each process and has no user in V1.

### 6.3 The one translation

Two functions in `sched.c`, both called with the scheduler lock held:

- `ns_num(viewer, t)`: the number of `t` as `viewer` sees it. Root viewer: the global number. Same namespace: `nsnum`. Otherwise 0, "not visible".
- `find_user_num_locked(viewer, num)`: the live user thread that `viewer` knows by `num`, or NULL.

| Direction | Where |
|---|---|
| number out | `SYS_GETPID`, `SYS_FORK`, `SYS_THREAD_CREATE`, the return value of `SYS_WAIT4`, `SYS_GETPROCS` (number and parent), a signal's sender and a dead child's number in the signal information, `F_GETLK`'s `l_pid`, `SYS_SPAWN_AGENT`, `SYS_SPAWN_TASK`, `SYS_AGENT_METRICS` |
| number in | `SYS_KILL`, `SYS_KILL_AGENT`, `SYS_WAIT4`, `SYS_CHECKPOINT_AGENT`, `SYS_RESUME_AGENT`, `SYS_SCHED_GRANT` |

- **Not visible reads as absent:** `-ESRCH`, or `-ECHILD` from `SYS_WAIT4`, exactly as for a number that was never used, so the answer does not reveal that the process exists. `SYS_GETPROCS` skips such rows, and its index counts visible rows only.
- **A parent outside** reads as 0, for number 1 and in signal information.
- `SYS_READ_AUDIT`, `SYS_VERIFY_AUDIT` and `SYS_DMESG` carry global numbers in their contents. They describe the whole machine, so inside a namespace they are refused with `-EPERM`.
- The functions have no default that lets a number through. A new call that takes a process number must use them.

### 6.4 Life and death

1. **Joining.** A new process gets its number under the scheduler lock, in the same step that checks `ended`. If the namespace has ended, the creation is refused (`-ENOMEM`), so nobody can slip in behind the sweep below.
2. **Number 1 exits.** Under the same lock `ended` is set and every other member gets `SIGKILL`. Members may outlive number 1 briefly; they cannot create anything.
3. **Orphans** inside go to number 1, not to the machine's `init`. When number 1 itself is the one exiting, its children go to `init`, which reaps them.
4. **Agents** follow the same rule: one spawned by a member is a member.

### 6.5 What it does not do

- The kernel can still be reached: this hides and protects processes from each other by number. The system call filter (P1) limits what a member may ask for.
- Descriptors, shared mappings and capabilities inherited across the `fork` keep working. Whoever builds a sandbox closes them first.
- Number 1 has no special protection from its own members: with matching ids they can kill it, which ends the namespace.
- `SYS_SYSINFO`, `SYS_MEMINFO`, `SYS_PSI` and `SYS_SURFACE_POLL` still show machine-wide totals and window titles.

### 6.6 Gate `smoke-pidns` (a pack program)

The probe (root namespace, uid 0) starts a helper H that stays outside and holds a file lock, then unshares and forks. All results are printed by the probe or by number 1, with values.

| Arm | Shows | Expected | Without the code under test |
|---|---|---|---|
| N0 | control: outside, the probe can signal-check, list and lock-query H | all succeed | same |
| N1 | number 1 reads 1 from `SYS_GETPID`, its child reads 2, a thread of the child also reads 2; the outer `fork` returned a global number | `1 2 2`, outer above 2 | global numbers |
| N2 | `SYS_GETPROCS` inside lists the members only; outside it lists them too | exact counts | H and `init` are listed |
| N3 | `SYS_KILL` and `SYS_KILL_AGENT` inside on H's global number; H still answers after | `-ESRCH` twice, H alive | H is killed |
| N4 | `SYS_WAIT4`, `SYS_CHECKPOINT_AGENT`, `SYS_RESUME_AGENT` inside on H's number | `-ECHILD`, `-ESRCH`, `-ESRCH` | H is frozen |
| N5 | `F_GETLK` inside: on H's lock, then on a member's | 0, then the member's inside number | two global numbers |
| N6 | an orphaned grandchild's parent, read inside | 1 | 0 or a global number |
| N7 | number 1 exits with two members alive; the probe polls until both are gone; H is untouched | gone, H alive | both stay |
| N8 | `SYS_UNSHARE` from inside; as uid 1000; with an unknown flag | `-EPERM`, `-EPERM`, `-EINVAL` | 0 |
| N9 | `SYS_READ_AUDIT` and `SYS_DMESG` inside, as uid 0 | `-EPERM` twice | data |

H's global number is always above the number of members, and N3 and N4 print it, so a number that happens to exist inside cannot make an arm pass.

**Mutants**, one per decision: X1 `find_num_locked` falls back to the global lookup (N3, N4); X2 `SYS_GETPROCS` does not skip (N2); X3 `SYS_GETPID` returns the global number (N1); X4 `F_GETLK` returns the global number (N5); X5 orphans go to `init` (N6); X6 no sweep when number 1 exits (N7); X7 no check in `SYS_UNSHARE` (N8); X8 the logs are not refused (N9).

**Not gated:** the join against `ended` (6.4 item 1). It needs a `fork` on one CPU at the moment number 1 exits on another.

### 6.7 IPC

The checklist also names an IPC namespace. [Certain] from the code: there is nothing for one to separate. SysV `shmget` accepts `IPC_PRIVATE` only, `shm_open` accepts `SHM_ANON` only, both return capability handles, and there are no message queues, named semaphores or named sockets. A process reaches a shared segment only by inheriting it. So P2 builds nothing for it, and the checklist item is not ticked on the strength of this paragraph: the operator is asked on #45 whether it counts as met, or stays open until an object with a name exists. Any such object added later must hang off the namespace from its first version.

### 6.8 P2b, the hostname

One string per hostname namespace (at most 64 bytes, default `pradyos`), held by `struct cred` with a reference; `NS_HOST` (2) gives the caller its own copy at once, since a changed name breaks nothing. `SYS_HOSTNAME(buf, len, set)` reads it (anyone) or sets it (euid 0). Arms: a name set inside is not seen outside, and the reverse; uid 1000 cannot set; a child inherits. Its own amendment gives the arms and mutants in full.

QEMU (TCG) only, not verified on real hardware.

## 7. Amendment 2: P2a corrected against the code (before the code)

Found by reading every place §6.3 names, before writing any code. No failing artefact: there is no code yet to fail. Where this section and §6 differ, this one holds.

### 7.1 What §6 missed or got wrong

1. **[Certain] One number leaves through a call §6.3 does not list.** `SYS_EXP_RESULT` copies out a record whose `pid` is the process that ran the experiment. It is translated like the others (0 when not visible).
2. **[Certain] Two calls take a number that needs no translation.** `SYS_SET_MEM_LIMIT` ignores its first argument, and `SYS_MEM_SOFTLIMIT` refuses anything but 0. Both act on the caller only and stay as they are.
3. **[Certain] Arm N4 could not fail.** `SYS_WAIT4` on H already answers `-ECHILD` today, because H is not the caller's child. `SYS_CHECKPOINT_AGENT`, `SYS_RESUME_AGENT` and `SYS_SCHED_GRANT` need an authority that `fork` does not pass on, so a member gets `-EPERM` with or without the code. N4 is replaced below; those three calls are translated but not gated.
4. **[Certain] `SYS_KILL_AGENT` uses the same function as `SYS_KILL`** and also needs an authority a forked member does not have. N3 tests `SYS_KILL` only.
5. **Signal numbers.** `SYS_KILL` accepts 1 to 31, not 0, so N0 checks reachability with `SIGCHLD`, which a process ignores by default.

### 7.2 Decisions the code needs

- **A new process joins through `cred_dup`.** It is called exactly where a new process gets its own credential (`fork` and the agent spawn), so the copy's `ns` and `ns_kids` are both the parent's `ns_kids`. A thread shares the credential and so the namespace. `cred_put` drops both references.
- **The number is assigned in `ns_join`, under the scheduler lock.** Until then `nsnum` is 0, which reads as "not visible", so a half-built process cannot be found from inside. The first process to join while there is no number 1 becomes number 1; everyone else, threads included, takes the next number from 2. If the creation fails after joining and before it could run, a number 1 gives the place back.
- **The creator's view of the new number is stored in the creator** (`ns_child`), under the same lock, before the child can run. `SYS_FORK`, `SYS_SPAWN_AGENT` and `SYS_SPAWN_TASK` return it, so they never read a child that may already have been reaped.
- **Orphans given to number 1 wake it** if it sleeps in `SYS_WAIT4`, because one of them may already have ended. [Certain] The machine's `init` is not woken in the same case today; that is existing behaviour, is recorded here, and is not changed by this PR.
- **`SYS_AGENT_METRICS`** gives an all-zero row for an agent the caller cannot see. `SYS_AGENT_ROSTER` returns one activity bit per slot and no number; it stays machine-wide, as do the roster slots that agent messages are addressed by (§6.5).
- **`SYS_READ_AUDIT` and `SYS_DMESG`** use one check, `cred_logs_ok()`: euid 0 and not in a namespace. `SYS_VERIFY_AUDIT` also gets the namespace check; it needs an authority a member does not have, so that one is not gated.

### 7.3 Gate `smoke-pidns`, replacing the table in §6.6

| Arm | Shows | Expected line | Without the code under test |
|---|---|---|---|
| N0 | control, outside: the probe signals H with `SIGCHLD`, finds it in the list, and sees its lock with its number | `sig=0 list=1 lock=1` | same |
| N1 | number 1 and its child read their own numbers, a thread of the child reads the child's; what `fork` and thread creation returned inside | `one=1 two=2 thr=2 fork=2 tid=3` | global numbers |
| N2 | the list inside has exactly three rows, numbers 1, 2 and 3; outside, number 1 is listed under its global number | `n=3 sum=6 out=1` | every process |
| N3 | `SIGKILL` from inside to H's global number; H still counts afterwards | `r=-3 alive=1` | `r=0 alive=0` |
| N4 | number 1 waits for its child by the child's global number, then by the inside one | `glob=-10 num=2` | the global number works |
| N5 | `F_GETLK` inside, on H's lock and then on a member's: type and holder | `t=1 pid=0 t2=1 pid2=2` | two global numbers |
| N6 | the parent of an orphaned grandchild, read inside | `ppid=1` | 0 or a global number |
| N7 | number 1 exits with two members alive; both stop counting; H does not | `gone=1 alive=1` | `gone=0` |
| N8 | `SYS_UNSHARE` from inside; as uid 1000; with an unknown flag | `in=-1 uid=-1 flag=-22` | 0 |
| N9 | `SYS_READ_AUDIT` and `SYS_DMESG` inside, as uid 0; the same two outside | `aud=-1 log=-1 ctl=1` | data |
| N10 | the sender in the signal information: from outside, then from a member | `out=0 in=2` | two global numbers |

The probe fails outright if H's global number is not above 20, so a number that exists inside cannot make N3 pass.

| Mutant | Change | Red on |
|---|---|---|
| X1 | `find_num_locked` looks up the global number | N3 |
| X2 | `SYS_GETPROCS` does not skip | N2 |
| X3 | `SYS_GETPID` returns the global number | N1 |
| X4 | `F_GETLK` returns the global number | N5 |
| X5 | orphans go to `init` | N6 |
| X6 | no sweep when number 1 exits | N7 |
| X7 | no check in `SYS_UNSHARE` | N8 |
| X8 | the logs are not refused | N9 |
| X9 | `SYS_WAIT4` compares the global number | N4 |
| X10 | the sender in the signal information is the global number | N10 |

**Not gated:** the join against `ended`; giving the place of number 1 back; the wake of a sleeping number 1; `SYS_EXP_RESULT`, `SYS_AGENT_METRICS`, `SYS_CHECKPOINT_AGENT`, `SYS_RESUME_AGENT`, `SYS_SCHED_GRANT`, `SYS_KILL_AGENT`, `SYS_VERIFY_AUDIT` and the two agent spawns inside a namespace, because no program that is a member can have the authority to call them unless it is a spawned agent.

QEMU (TCG) only, not verified on real hardware.

## 8. Amendment 3: P2b, the hostname (before the code)

Completes §6.8. [Certain] The kernel has no hostname today: no call reads or sets one, and the shell's `uname` prints the processor.

### 8.1 State

`struct hostns { refs; len; name[64]; }`. One static instance is the machine's name, `pradyos` at boot. `struct cred` gains `struct hostns *host`; 0 means the machine's, so a boot credential needs no reference. A copy is freed with the last credential that points to it.

**One leaf lock (`g_host_lk`) guards every name, every count and every `host` pointer.** [Certain] `ns` and `ns_kids` need no such lock, because once set they never change while the credential lives; `host` can be replaced by one thread while another reads it or forks, so a pointer taken from `cred_snap` could be freed before it is used. `cred_snap` therefore gives 0 for it, and `cred_dup` takes the pointer and its reference in one step under the lock. The lock is held for a copy of at most 64 bytes; nothing is taken inside it and no user memory is touched under it.

### 8.2 Calls

- **`SYS_HOSTNAME(buf, len, set)`** (148). `set` 0: copies the name and a final NUL out, returns the length without the NUL; `-EINVAL` if it does not fit. Anyone may read. `set` 1: takes `len` bytes, 1 to 63, letters, digits, `-` and `.` only, otherwise `-EINVAL`; needs euid 0, otherwise `-EPERM`. Any other `set` is `-EINVAL`. The arguments are checked before the authority, as in `SYS_UNSHARE`.
- **`SYS_UNSHARE`** also accepts `NS_HOST` (2), alone or with `NS_PID`. The caller gets its own copy of the current name at once; children inherit it and share it. It needs euid 0 and can be repeated, from inside a namespace too, because a copy gives no reach over anything. With both flags the call does both or nothing.

**Limits.** The name is not stored: every boot starts with `pradyos`. musl's `uname()` and `gethostname()` are not connected to it by this PR, and the shell has no command for it. A process namespace alone does not separate the name; a caller that wants both passes both flags.

### 8.3 Gate `smoke-hostname` (a pack program)

P is the probe (euid 0); C is its child.

| Arm | Shows | Expected line |
|---|---|---|
| H0 | the name at boot | `len=7 def=1` |
| H1 | C takes its own copy (which still reads the default), sets it, and reads it back; P still reads the default | `copy=1 in=1 out=1` |
| H2 | P sets the machine's name; P reads it, C still reads its own | `out=1 in=1` |
| H3 | C's child reads C's name, then sets it; C sees the change | `inh=1 shared=1` |
| H4 | as uid 1000: set, unshare, read | `set=-1 uns=-1 get=1` |
| H5 | refused: length 0, length 64, a `/`, `set` 2, a buffer one byte short; the name is unchanged; 63 characters are accepted | `n=5 same=1 max=63` |
| H6 | both flags at once: the caller sets its copy, its child is number 1 and reads it, P does not see it | `r=0 one=1 out=1` |

| Mutant | Change | Red on |
|---|---|---|
| Y1 | `NS_HOST` keeps the shared name | H1 `out=0` |
| Y2 | a read always returns the machine's name | H1 `in=0` |
| Y3 | a new process gets the machine's name | H3 `inh=0` |
| Y4 | no authority check on setting | H4 `set=0` |
| Y5 | no authority check on `NS_HOST` | H4 `uns=0` |
| Y6 | no check of the characters | H5 `n=4` |
| Y7 | with both flags only the process namespace is made | H6 `out=0` |

**Not gated:** freeing the last copy; a read that races `NS_HOST` in another thread; and a `fork` in another thread between the two steps of a call with both flags, whose child is in the new process namespace with the old name.

QEMU (TCG) only, not verified on real hardware.


## 9. Amendment 4: P3, the mount namespace (before the code)

Completes §3's P3. [Certain] Removing mount-point entries alone would isolate little: only a sovereign process can use the four names at all (DDR-1213 P4.5), and everyone still sees the whole root volume. So a namespace here is a **view**: a root directory plus the set of mount points that are visible. Both can only shrink.

### 9.1 State

```c
struct mntns {                /* never changed once made */
    uint32_t refs;
    int      mnt;             /* the mount the root is on, when `mp` is -1 */
    int8_t   mp;              /* or the g_mp entry it is on */
    uint8_t  hide;            /* bit e: entry e does not exist in this view */
    uint8_t  moved;           /* the root is not the caller's old "/" */
    uint16_t len;
    char     root[256];       /* the root directory's text on that mount */
};
```

`struct cred` gains `struct mntns *mnt`; 0 means no view of its own, which is every process today. The pointer and the counts are guarded by the hostname's leaf lock, for the same reason (§8.1): one thread may replace the view while another resolves a path. A view that another process shares is never edited; a call makes a new one.

A root under a mount point is stored as the **entry**, not as the mount's number. [Certain] Numbers are reused after an unmount, so a stored number could later name a different volume. The entry follows its disk and reads as absent while nothing is mounted.

### 9.2 The call

`SYS_MOUNTNS(path, hide, flags)` (149), `flags` 0.

- `path` becomes the caller's `/`. It is resolved in the caller's present view, so the new root is always at or below the old one.
- `hide` is a set of names to remove: `fat` 1, `sfs` 2, `ext4` 4, `persist` 8. It is added to what is already removed.
- When the root moves, all four mount points go, because they live in the old `/`.
- Errors, in this order: an unknown bit or flag `-EINVAL`; a bad pointer `-EFAULT`; not euid 0, or a task with an undo log (§9.3), `-EPERM`, before anything is looked up, so the call cannot be used to test which names exist; then `-ENOENT`, `-ENOTDIR`, or `-ENOSYS` for a directory below the root of a filesystem without a one-component lookup (ext4). The root of an ext4 volume itself is allowed.
- It takes effect at once for every thread of the process. New processes inherit it.

### 9.3 The one translation

`vfs_route` is the only place. Every path call of a process already goes through it with the process's own root mount: open, create, mkdir, unlink, rename, link, the directory list, trim, snapshots, `execve`, the program interpreter, and a rollback task's undo, which runs in the task itself. The undo removes files by name, and in another view the same name can be another file, so such a task may not change its view. (This read "Such a task is an agent, not uid 0" at first. That was wrong: an agent has the ids of whoever started it, DDR-1222 §11.) Kernel code that names another mount directly (the installer, the audit log at boot) is not translated.

For a process with a view:

1. The text is rebuilt after the view's root text: `.` is dropped and `..` stops at the view's root. [Certain] No filesystem here has symbolic links, so working on the text is exact.
2. If the root has not moved and the caller is sovereign, a first component that names a mount point goes to that mount, or is `-ENOENT` when removed. It does not fall through to the root volume: SFS creates missing directories, so a create under a removed name would otherwise land there.
3. The whole path, root included, must fit in 256 bytes (`-ENAMETOOLONG`), so a deep root shortens the names usable inside.

`unlink` and `rename` refuse the view's own `/` with `-EBUSY`. It is an entry of a directory outside the view, and removing it would act there.

### 9.4 What it does not do

- **Descriptors opened before the call keep working**, as POSIX has it. No call here opens a path relative to a descriptor, so one gives its own file and nothing else. A launcher closes what it does not want to pass on.
- **The root is a name, not a directory object.** If someone outside renames that directory and puts another in its place, the view shows the new one. Nobody inside can do that.
- **uid 0 inside is still uid 0.** It can trim the volume or kill a process outside, unless other namespaces stop it. P4 is where that changes.
- **Permissions are still checked from the volume's own root** (DDR-1222 §9.2). A process that is not uid 0 needs search permission on every directory above the view's root too, so whoever builds a view must allow it. This refuses too much, never too little.
- **The vault is a file on the caller's root.** Only a sovereign process may use it, and only the kernel makes one. One that moved its own root would find no vault there. No vault code changes.
- No mount call, and no way to add an entry.
- The sovereign rule for the four names is unchanged.

### 9.5 Gate `smoke-mountns` (a pack program)

P is the probe: euid 0 and sovereign, so that `/sfs` and `/fat` resolve. It builds `/sfs/mns/out.txt`, and `/sfs/mns/box` holding `in.txt`, `sub/s.txt` and the empty directory `void`. It keeps a descriptor on `out.txt` and forks K before the first call.

| Arm | Shows | Expected line |
|---|---|---|
| V0 | control: `/fat/HELLO.TXT`, `/sfs/mns/out.txt`, `/sfs/../fat/HELLO.TXT` and `/ARGTEST.ELF` open | `n=4` |
| V1 | refused, in a child: an unknown name bit, an unknown flag, a missing directory, a file, a bad pointer | `n=5` |
| V2 | the call as uid 1000, in the same child | `r=-1` |
| V3 | `/fat` removed: four spellings of `/fat/HELLO.TXT` fail; `/sfs/mns/out.txt` and `/HELLO.TXT` still open | `r=0 gone=4 left=2` |
| V4 | a second call that removes nothing does not bring it back | `r=0 gone=1` |
| V5 | the root moved to `/sfs`: `/mns/out.txt` has its own text; `/sfs/mns/out.txt` and `/HELLO.TXT` fail | `r=0 out=1 gone=2` |
| V6 | the root moved again, to `/mns/box`: `/in.txt` has its own text, `/` lists three names; `/mns/out.txt` and `execve` of `/ARGTEST.ELF` fail | `r=0 in=1 list=3 gone=2` |
| V7 | four `..` spellings of `out.txt` fail; one is then created, truncated and written, and the old descriptor still reads the outside text | `gone=4 keep=1` |
| V8 | P's child opens `/in.txt` and not `/HELLO.TXT` | `in=1 out=0` |
| V9 | a child starts a thread, then moves its root to `/sub`: the thread opens `/s.txt` and not `/../in.txt`; P still opens `/in.txt` | `r=0 s=1 up=0 keep=1` |
| V10 | a child moves its root to the empty `/void`, removes `/` and renames `/`; P still lists `void` | `rm=-2 mv=-16 there=1` |
| V11 | K, forked before all this, still opens the system root's `/HELLO.TXT` | `other=1` |

On a tree without the call, V0 and V11 pass (they are controls) and every other arm fails. `rm` is -2 because `SYS_UNLINK` reports every refusal except two as `-ENOENT` (DDR-1222 §9.2 item 16).

One more field in `smoke-rollback`'s line for the undo task: `view=-1`, its call for `/DOCS` after it has created its file.

V5 uses `/sfs` itself on purpose. [Certain] Only a root that is a mount's own root could still reach the mount points by name; below that, the root's text comes first.

| Mutant | Change | Red on |
|---|---|---|
| Z1 | a removed name is not checked | V3 `gone=0` |
| Z2 | a new view forgets what the old one had removed | V4 `gone=0` |
| Z3 | `..` is not stopped at the view's root | V7 |
| Z4 | a new process does not get the view | V8 `in=0` |
| Z5 | a moved root keeps the mount points | V5 `out=0 gone=0` |
| Z6 | no authority check | V2 `r=0` |
| Z7 | the directory is not checked | V1 `n=3` |
| Z8 | `unlink` may take the view's root | V10 `rm=0` |
| Z9 | `rename` may take the view's root | V10 `mv` |
| Z10 | a further call edits the shared view | V9 `keep=0` |
| Z11 | the moved root is looked for on the caller's root mount | V5 `out=0` |
| Z12 | a task with an undo log may change its view | `smoke-rollback`: `view=0`, and the undo fails, `R=0/1 rnew=kept` |

An arm after the named one can also fail, because the arms build on each other's root.

**Not gated:** a path that races the call in another thread; freeing the last view; a volume unmounted under a view; `-ENAMETOOLONG`; the program interpreter inside a view (it is opened by the same call as V6's `execve`); a non-root process inside a view (§9.4).

### 9.6 Stop-list check

No key, credential, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened; `smoke-probepack`'s exact count rises by the one new pack program. Checklist scope does not change: C3.2 names the mount namespace.

QEMU (TCG) only, not verified on real hardware.


## 10. Amendment 5: P4a, the network namespace (before the code)

Settles §4's network question with the smaller choice. **This is a private egress list, not a second network.** [Certain] from the code: ring 3 has only outgoing TCP connections and name lookups (`SYS_SOCK_CONNECT`, `SYS_DNS_RESOLVE`), no listening socket and no address of its own, so what a process can reach is exactly what its egress list allows. C4.2 adds listening sockets; it has to extend this section when it does.

P4 is split, one feature per PR: P4a here, P4b user ids (§11).

### 10.1 State

```c
struct netlist { uint32_t n; struct { uint32_t host_be; uint16_t port; } a[8]; };
struct netns   { uint32_t refs; struct netlist list; };
```

The machine's own list becomes a `struct netlist` too (`kernel/netlist.h`), so there is one lookup and one way to add. `struct cred` gains `struct netns *net`; 0 means only the machine's list, which is every process today. The pointer is set once, under the credential's lock, and never changes after that (§10.2: one level). The reference count and the rules are guarded by the same leaf lock as the hostname and the view (§8.1).

### 10.2 The calls

- `SYS_UNSHARE` also takes `NS_NET` (4), alone or with the others. The caller moves at once, with an **empty** list: no egress at all. Its children and the agents it starts share the list. euid 0 only. One level: a process that already has one gets `-EPERM`, because a fresh list could otherwise be filled past the old one.
- `SYS_NET_ALLOW` in a namespace adds to the namespace's list and needs euid 0 there, not the sovereign flag. Outside one it is unchanged: sovereign only, on the machine's list.

### 10.3 The check

A destination must be on the namespace's list **and** pass everything it has to pass today: the capability and the machine's list. A namespace can therefore only take away.

It sits right after the privacy check, ahead of the sovereign bypass, for the reason DDR-802 gives for privacy mode: whoever put the process there said what it may reach, and a flag must not override that. A refusal is audited as `AR_CAP_DENIED`, like the machine list's. Name lookups go through the same function with (resolver, 53), because a query leaves the machine too.

### 10.4 What it does not do

- A connection opened before the call keeps working. It belongs to the one process that opened it.
- The eight connection slots are still shared by the whole machine, so one namespace can use them all up. Limits are P5.
- uid 0 inside can add rules, up to the machine's list. A launcher that does not want that starts the program as another user, or with `SYS_NET_ALLOW` filtered out (P1). After P4b, uid 0 of a user namespace cannot.
- No bandwidth limit, no address or interface of its own.

### 10.5 Gate `smoke-netns` (one pack program, started twice, both with the network capability)

The first instance is an ordinary one; the second, started when the first has ended, is sovereign and runs only W6. They tell themselves apart by asking for a port that is not on the machine's list, which only a sovereign process gets.

The machine's list holds `127.0.0.1:8007`, the kernel's own echo server, and `127.0.0.1:53`, where nothing answers. Both stay inside the machine, so no arm depends on an outside network. A refused lookup returns -1 at once and an allowed one never does, so `dns=1` means "allowed" (it then runs into its 5 s limit).

| Arm | Shows | Expected line |
|---|---|---|
| W0 | control: the echo server is reached, a lookup is allowed, an unlisted host is refused | `echo=1 dns=1 other=-1` |
| W1 | after the call both the echo server and the lookup are refused | `r=0 echo=-1 dns=-1` |
| W2 | a child adds the echo server; the parent then reaches it | `add=0 echo=1` |
| W3 | an address only the namespace's list has is still refused | `add=0 other=-1` |
| W4 | a second call; a rule added by uid 1000 | `again=-1 user=-1` |
| W5 | a process outside, uid 0 but not sovereign, cannot add rules, as today | `out=-1` |
| W6 | a sovereign process reaches the echo server, then calls, then does not | `before=1 r=0 after=-1` |

| Mutant | Change | Red on |
|---|---|---|
| Q1 | connect does not look at the namespace | W1 `echo` |
| Q2 | the lookup does not | W1 `dns` |
| Q3 | a namespace rule is enough by itself | W3 |
| Q4 | no euid check on adding | W4 `user=0` |
| Q5 | a new process does not get the namespace | W2 `add=-1` |
| Q6 | a second call is allowed | W4 `again=0` |
| Q7 | outside a namespace uid 0 is enough to add a machine rule | W5 `out=0` |
| Q8 | the check skips sovereign processes | W6 `after=1` |

**Not gated:** agents started from a namespace (they get it through the credential copy that Q5 covers); freeing the last one; a rule added while another thread connects.

### 10.6 Stop-list check

No key, credential, trust root, boot loader, KASLR, workflow or merge setting. The egress policy gets stricter only: no destination becomes reachable that is not today. One gate is added; `smoke-probepack`'s exact count rises by one.

## 11. Amendment 6: P4b, user ids (before the code)

Settles §4's user question. After this, a process can be uid 0 for its own files and processes and an ordinary user for everything else.

### 11.1 State

`struct cred` gains two words, `ubase` and `ucount`, both 0 for every process today. Ids 0 to `ucount - 1` inside stand for `ubase` to `ubase + ucount - 1` outside. There is no separate object: two processes with the same range are the same users, which is what sharing a range means.

**The kernel keeps outside ids everywhere**, in `struct cred` and on disk. Only values that cross to or from ring 3 are translated. So every `euid == 0` check written before this section refuses uid 0 of a range with no change: its euid is `ubase`, never 0. That is the safe direction for a check somebody forgets.

### 11.2 The call

`SYS_USERMAP(base, count)` (150). In one step, under the credential's lock, the caller gets the range, all six ids become `base` (0 inside), and its supplementary groups are cleared. Threads share the credential, so it covers the whole process; children and agents inherit it.

- `-EINVAL`: `base` 0, `count` 0 or above 65534, or a range that includes 4294967295 (the "keep" value).
- `-EPERM`: not euid 0, which also refuses a second call, because inside a range the euid is never 0 (one level); or the calling thread is sovereign, because that flag grants things no range can limit. A launcher forks first: a child is never sovereign. Or the task has an undo log: the undo removes files with the ids the task has at the end, and they must stay the ones it created the files with (DDR-1222 §15, §9.3 here).
- The launcher takes its other namespaces **before** this call. Afterwards it is not allowed to.

### 11.3 The one translation

| Direction | Where |
|---|---|
| in: `id < count` becomes `base + id`, anything else is `-EINVAL`; "-1 keeps" stays as it is | `SYS_SETRESUID`, `SYS_SETRESGID`, `SYS_SETGROUPS`, `SYS_FCHOWN` |
| out: an id in the range becomes `id - base`, any other id 65534 ("somebody outside") | `SYS_GETRESID`, `SYS_GETGROUPS`, `SYS_FSTAT` |

[Certain] That is every place an id crosses today: a search of the kernel's system calls for user and group ids finds these seven and no other. `count` stops at 65534 so that 65534 can never be somebody inside.

The first three translate under the same lock that then stores the ids. Otherwise one thread's untranslated 0 could be stored after another thread's `SYS_USERMAP`, and the process would be the real uid 0 again. `SYS_FCHOWN` translates before the mount lock; `vfs_setown` therefore checks the new owner against the range again.

### 11.4 What uid 0 inside may do

One function, `cred_root_over(cred, a, b)`: true for the real uid 0, and for uid 0 of a range when both ids are in that range. It replaces the plain check in three places:

1. the mode-bit check, on a file or directory whose owner and group are both in the range;
2. `SYS_FCHMOD` and `SYS_FCHOWN` on such a file, for the second to an owner and group in the range;
3. signals, to a process whose real and saved user ids are both in the range.

Changing its own ids needs no such test: after the translation every id is in the range, so uid 0 inside may take any of them.

Every other uid 0 check stays with the real one: the kernel log, the audit log, the framebuffer, input, screen surfaces, trim, snapshots, `SYS_UNSHARE`, `SYS_MOUNTNS`, setting the hostname, adding network rules, the sticky-directory rule, and files on filesystems that store no owner.

### 11.5 What it does not do

- Two launchers that hand out overlapping ranges give each other's programs access. PRADYOS keeps no list of ranges.
- Capabilities do not change. They stay the authority (DDR-1222 §2.3), and an id still never grants what a capability does not.
- Files made inside belong to high-numbered ids outside, and stay that way after the last process in the range is gone.
- No nesting and no way out.
- The sovereign refusal stops a launcher's mistake, not a process that wants the range: a second thread of a sovereign process is not sovereign itself. It gains nothing by it.

### 11.6 Gate `smoke-userns` (a pack program on the SFS disk, which stores owners)

The program starts as uid 0 and sovereign. It prepares the files and two outside processes, and a child C (not sovereign) makes the call with (100000, 1000) and does the rest.

| Arm | Shows | Expected line |
|---|---|---|
| U0 | refused: four bad ranges (`base` 0, `count` 0, `count` 65535, a range with the "keep" value); the sovereign program itself; uid 1000. Allowed: a range that ends one below the "keep" value | `val=4 uid=-1 top=0 sov=-1` |
| U1 | C calls: its six ids and its number of supplementary groups (one before) as it sees them; a second call | `r=0 ids=0 grp=0 again=-1` |
| U2 | a root file with mode 0600; one with mode 0644, and its owner as seen inside | `priv=-13 pub=1 uid=65534` |
| U3 | a new file's owner and group, inside and outside | `in=0 gin=0 out=100000 gout=100000` |
| U4 | a 0600 file of inside uid 7: opened, its mode changed, given to 9, given to 1000 (outside the range) | `rd=1 mode=0 own=9 far=-22` |
| U5 | the 0644 root file: its mode changed, given to 5 | `mode=-1 own=-1` |
| U6 | C's child: its uid, then uid 5, then back to 0; before that, uid 1000 | `inh=0 far=-22 set=5 back=-1` |
| U7 | how many of six calls that need the real uid 0 are refused, inside and before the call | `n=6 was=0` |
| U8 | a signal to inside uid 5; to a process with real uid 5 inside and saved uid 0; to a uid 0 process outside | `in=0 half=-1 out=-1` |

One more field in `smoke-rollback`'s line for the undo task: `range=-1`, its call with (100000, 1000) after it has created its file.

U7's six are `SYS_DMESG`, `SYS_INPUT_POLL`, `SYS_FB_FLUSH`, `SYS_UNSHARE`, `SYS_MOUNTNS` and setting the hostname.

| Mutant | Change | Red on |
|---|---|---|
| T1 | ids going in are not translated | U4 `own`, U6 `set` |
| T2 | ids coming out are not | U1 `ids=100000` |
| T3 | the caller keeps its real uid 0 | U1 `ids=65534`, U2 `priv` |
| T4 | uid 0 inside counts as uid 0 for every file and process | U2 `priv=1` |
| T5 | uid 0 inside counts for none | U4 `rd=-13` |
| T6 | uid 0 inside may signal anyone | U8 `out=0` |
| T7 | an id outside the range is accepted | U6 `far=0` |
| T8 | a second call is allowed | U1 `again=0` |
| T9 | a new process loses the range | U6 `inh=100000` |
| T10 | the six calls' shared check accepts uid 0 inside | U7 `n=2` |
| T11 | a sovereign process may call | U0 `sov=0` |
| T12 | one id in the range is enough | U8 `half=0` |
| T13 | the old supplementary groups stay | U1 `grp=1` |
| T14 | a task with an undo log may take a range | `smoke-rollback`: `range=0`, and the undo fails, `R=0/1 rnew=kept` |

**Not gated:** the two-thread race in §11.3 (another CPU inside a few instructions); each bad range by itself (one that is accepted shows as `val=3`); group ids going in (the same function as T1); an agent started inside (it gets the range through the copy T9 covers).

### 11.7 Stop-list check

It stores two numbers and authenticates nobody. No key, trust root, boot loader, KASLR, workflow or merge setting. No check becomes weaker for a process that has no range. One gate is added; `smoke-probepack`'s exact count rises by one.

## 12. Amendment 7: P5a, resource groups: CPU and disk rates (before the code)

A group holds processes and limits on what they use together. P5a adds the group and its two rates, CPU time and disk bytes, because one mechanism serves both. The memory limit is P5b, with its own amendment; it uses the same object and the same call.

### 12.1 State

`struct rgroup`: a reference count, the two limits, and for each limit one time, `due`: the moment by which the group has paid for everything it has used. Being in debt means `due` is in the future.

`struct mm` gains a pointer to it, NULL for every process today. Threads share the `mm`, so they share the group. `mm_create` copies the creator's pointer, and it is the only place a process's `mm` is made: fork, program start and agent start all go through it, in the creator's context. Exec keeps the `mm`. Kernel threads have none and are never limited.

### 12.2 The call

`SYS_RGROUP(cpu, mem, io)` (151) makes a group and puts the calling process in it.

- `cpu`: thousandths of one CPU, 1 to 64000 (so 1500 is one and a half CPUs, and 64000 is 64). `io`: disk bytes a second, 4096 to 2^40. 0 means no limit.
- `-EINVAL`: a value outside its range, all three 0, or `mem` not 0 (until P5b).
- `-EPERM`: the caller's effective uid is not the machine's 0 (a uid 0 inside a user namespace is not), or it is already in a group. One level, for good, and nobody inside can loosen it.
- `-EBUSY`: another thread of the process is alive. With one thread, no fork can run beside the call and leave a child outside.
- `-ENOMEM`: no memory for the object.

A launcher forks, and the child calls this before `SYS_USERMAP`, after which it may not.

### 12.3 Charging

Using `n` units of a limit of `r` units a second moves `due` forward by `n / r`. An idle group saves up at most 100 ms: `due` counts as no earlier than 100 ms ago. That is one word per limit, changed by compare-and-swap, so a charge needs no lock and may happen anywhere, the scheduler included.

| What | Where it is charged |
|---|---|
| CPU time, to the nanosecond | whenever a CPU stops running a member (`schedule_locked`), and at every tick |
| Disk reads | the read functions of the three disk drivers (virtio-blk, AHCI, NVMe), in the reader's context: file data, a filesystem's own records and swapped-out pages alike. The filesystems call the driver directly, not `blk_read`. A partition forwards to its disk, so nothing is counted twice. A read from the page cache costs nothing |
| Writes | `vfs_write`, by the bytes it accepted, and `vfs_write_prepay`, where a shared writable mapping pays for its pages: the two places ADR-032 already counts |

Writes are charged when they are made and not when the disk gets them. Most reach the disk later, from the kernel's write-back thread, which belongs to no group.

A tick-only charge would miss a process that sleeps just before each tick. That is why the switch charges too.

### 12.4 Paying

A thread whose group is in debt sleeps until `due`, as it stood when the thread went to sleep. What others in the group use meanwhile does not move its waking time, so no member can keep another asleep for good. It sleeps in two places only:

1. at the start of a system call;
2. in `signal_deliver`: on every timer tick's return to ring 3, and on the exit of a call when a signal waits.

In both it holds no kernel lock. **So a group in debt never holds up anybody else inside the kernel**, and the scheduler's choice of the next thread does not change: a thread that may not run is simply asleep. Stopping it in the scheduler instead could stop it inside the kernel, with a lock everyone else needs.

Only a signal that ends the process (`SIGKILL`, or `SIGTERM` or `SIGPIPE` with no handler) ends the sleep early. A signal with a handler waits for the debt. Such an ending must really follow: today `SIGKILL` is not acted on while a handler of the same thread runs, an older bug that is to be fixed on its own before this phase merges.

Both places are needed. A program that never makes a call is only seen at the tick, and one that is asleep at every tick is only seen at its calls.

Over time a group gets exactly its rate. Within a short window it can be ahead by the 100 ms it saved, plus one tick for each thread that can run, plus the work of one system call: a single large read is not cut up, its price is paid afterwards.

**Cost for a process in no group**, as instructions run, counted by hand in the machine code of the default build (which is compiled without optimisation):

| Event | Added |
|---|---|
| a system call | 42 |
| a switch between two threads | 71 |
| a timer tick that returns to ring 3 | 88 |
| a disk read | 48 |

### 12.5 What it does not do

- CPU time that the kernel's own threads spend for a group (write-back, freeing memory) is not counted. Interrupts that arrive while a member runs are counted to it.
- Of writes, only file bytes are counted, not what a filesystem writes for its own records. Sockets and pipes are not counted.
- A RAM disk is not a disk: reading it is not counted.
- The page cache belongs to the machine. Whoever reads a page first pays for it.
- A member that sleeps while holding something in ring 3 (a file lock, a futex) makes others who want it wait.
- No nesting, no leaving, no changing a limit later, and no call that reports what a group has used.

### 12.6 Gate `smoke-rgroup` (a pack program on the FAT disk, two CPUs)

The program starts as uid 0 and sovereign (it empties the page cache for G6). It is in no group. Each arm is a new child that makes the call and does the work. Shares are measured in ring 3, from gaps in the time stamp counter, not from the kernel's own numbers: for 2 s, after 300 ms in which the group uses up what it had saved. Times are read with a system call, which pays the last debt first.

**Corrected while building the gate, before the code commit.** The first text put the files on the SFS disk and used 512 KiB. It is now the FAT disk with files of 64 KiB and 16 KiB:

- SFS can neither overwrite in place nor map a file shared, so G5 and G7 cannot be written there.
- Both filesystems read far more than a page from the disk to fill one page of the cache: G6's 16 KiB cost about 80 KiB. All of it is charged, as 12.3 says. Small files keep the gate short.

| Arm | Shows | Expected line |
|---|---|---|
| G0 | refused: six bad values (all 0; `cpu` -1 and 64001; `mem` 1; `io` 4095 and 2^40 + 1); uid 1000; a second thread alive; a second call, after one with both limits at their highest | `val=6 uid=-1 thr=-16 again=-1` |
| G1 | a program that never makes a call, in a group with 200: it gets 50 to 300 thousandths of a CPU. The same program in no group gets more than 300, in the best of up to five tries of 1 s | `lim=1 free=1` |
| G2 | a process in a group with 200 and its two children, all three spinning on two CPUs: together 50 to 300. A child calls `SYS_RGROUP` | `sum=1 kid=-1` |
| G3 | a program that runs 3 ms and sleeps 1 ms, over and over, in a group with 100: 25 to 200 | `nap=1` |
| G4 | two processes with 4096 bytes a second each write 64 KiB, and so owe about 16 s. One then only spins: 1 s after both began, its counter stands still for 200 ms (it pays on the way back to ring 3). The other makes a call, which has not returned by then. The first gets `SIGKILL`, the second `SIGTERM`: each is gone within 5 s | `owed=1 kill=1 term=1` |
| G5 | 16 writes of 512 bytes at 8192 bytes a second, with a sleep of 5 ms after each, so that hardly any tick finds the program in ring 3: at least 700 ms. 64 KiB at 32 KiB a second: at least 1.5 s. The same 64 KiB in no group: under 750 ms. All overwrite a cached file of that length, so the kernel's thread does the disk's part later | `each=1 bulk=1 free=1` |
| G6 | 16 KiB read from the disk at 16 KiB a second: at least 750 ms. Read again, from the page cache: under 500 ms | `disk=1 again=1` |
| G7 | a shared writable mapping of 64 KiB at 32 KiB a second: at least 1.5 s. The file is in the page cache already, so only the mapping can cost this | `map=1` |
| G8 | a member with 4096 bytes a second writes 16 KiB. Meanwhile a process outside writes 512 bytes to another file of the same filesystem in under 500 ms, and the member's next call has not returned when it is done | `out=1` |

G6 runs last, because it empties the page cache. The measured shares and times are printed on lines of their own, which the gate does not check. In the first passing boot (QEMU, local): `lim` 194, `free` 552, `sum` 190, `nap` 91; `each` 912 ms, `bulk` 1955, `map` 1958, `out` 10, `disk` 5088, `again` 1.

Three notes on the test itself:

- In G4 each process sets its flag before the write, not after. A tick that waited for the write to return comes before the program's next instruction and puts it to sleep there, so a flag set after the write would wait for the debt too.
- In G6 the child writes to each page of its buffer before it reads into it. A page it still shares with its parent after `fork` is refused with `-EFAULT`: an older bug, recorded as DDR-1228.
- `free` in G1 only shows that the machine can give more than the limit allows. It is not a measure of the limit.

| Mutant | Change | Red on |
|---|---|---|
| J1 | CPU time is never charged | G1 `lim`, G2 `sum`, G3 |
| J2 | CPU time is charged at the tick only | G3 (it gets 300, or up to 750 where the one-shot timer ends the 1 ms sleeps) |
| J3 | a new process gets a group of its own with the same limits | G2 `sum` |
| J4 | a new process is in no group | G2 `sum`, `kid` |
| J5 | nobody pays on the way back to ring 3 | G1 `lim`, G2 `sum`, G4 `owed` |
| J6 | nobody pays at the start of a call | G5 `each` and `bulk`, G4 `owed`, G6 `disk`, G7 |
| J7 | `SIGKILL` does not end the sleep | G4 `kill` |
| J8 | the other ending signals do not | G4 `term` |
| J9 | writes are charged when the disk gets them | G5 `each`, `bulk` |
| J10 | disk reads are not charged | G6 `disk` |
| J11 | reads are charged in `vfs_read`, cached or not | G6 `again` |
| J12 | a shared mapping is not charged | G7 |
| J13 | a writer pays before it lets go of the mount lock | G8 |
| J14 | a second call is allowed | G0 `again`, G2 `kid` |
| J15 | any uid may call | G0 `uid` |
| J16 | a second thread is not looked for | G0 `thr` |

**Not gated:** each bad value by itself (one that is accepted shows as `val=5`); two CPUs charging the same group in the same instant; an agent started inside a group (it gets the group in `mm_create`, as in J4); the 100 ms an idle group saves up; the AHCI and NVMe reads (the gate's disk is virtio-blk); that one member cannot keep another asleep.

### 12.7 Stop-list check

It stores a few numbers per group. No key, trust root, boot loader, KASLR, workflow or merge setting. A process in no group behaves as before. One gate is added; `smoke-probepack`'s exact count rises by one.

## 13. Amendment 8: P5b, the memory limit (before the code)

The third limit of a group: how many pages its processes may hold together. Whoever needs more gets `-ENOMEM` from the call that asked. Nobody is killed for it, with one exception (13.4).

It builds on DDR-1230, which makes `execve` replace the address space under its lock.

### 13.1 The count

Each group has one count of pages. **A page is charged before it is taken and given back after it is freed, so the count is never below what the group holds.** It can be above: page tables and shared pages are counted at their worst case.

| Where | What is new |
|---|---|
| `struct rgroup` | the limit and the count, in pages. A charge is a compare-and-swap loop, with no lock |
| `struct mm` | `pages`: what this address space is charged for. Kept for every process, because it brings them along when it joins a group. Changed only under the mm lock |
| a thread, a shared memory object, a pipe, an epoll set, a window | the group that paid for it, with a reference, because each can outlive the process that made it |

### 13.2 The call

`mem` in `SYS_RGROUP(cpu, mem, io)`: bytes, 4096 to 2^40, rounded down to whole pages. 0 means no limit. The call is refused with `-EINVAL` when all three are 0.

Joining charges what the caller already has: its `pages` and its one thread. If that is over the limit, the call is `-ENOMEM` and the caller stays outside. Pipes, shared objects and windows made before are not counted, so a launcher's child joins first.

### 13.3 What costs how much

| What | Pages | Given back |
|---|---|---|
| a mapping of n pages, anonymous or of a file, private | n + n/256 + 4 | `munmap`, the program's end or `execve` |
| a mapping of a shared object | n/256 + 4 | the same |
| the shared object itself (SysV, `shm_open`, a file mapped shared) | n, once, to whoever sizes it or maps the file first | when nothing uses it any more |
| each segment of a program and of its interpreter | n + n/256 + 4 | the program's end or `execve` |
| a process | 13, and 8 for the start of its stack | its end |
| a further stack page | 1 | the program's end or `execve` |
| a thread | 10 | when its memory is freed |
| a pipe, an epoll set | 1 each | when it is freed |
| a window of n pages (a power of two) | n + 3 | when it is closed or resized |
| a call of `io_uring_setup` | 5 | the program's end or `execve`; the kernel has no call that removes a ring |
| the program file `execve` reads | up to 64 | before the new program starts |

`n/256 + 4` is more than the page tables that n neighbouring pages can need. The 13 of a process: its top table and the next one (2), the tables of its stack (6), those of the two pages the kernel shows every program (3), and the kernel's own records (2). The 10 of a thread: its record (4), its kernel stack (4) and the records of 64 open files (2).

Three consequences:

- **`fork` charges the child for everything its parent has**, although the pages are shared until one of them writes. The kernel cannot know which will be written. So a process that holds more than half of the limit cannot fork.
- **`execve` charges the new program while the old one is still there.** It must be able to fail and let the old one go on.
- A page counts for every process that maps it, shared program text included. Pages moved to swap stay counted.

### 13.4 At the limit

`mmap`, `shmat`, `ftruncate` of a shared object, `fork`, thread and program start, `execve`, `pipe`, `epoll_create`, `io_uring_setup` and making or resizing a window return `-ENOMEM` and change nothing. After a refused `execve` the old program goes on. Today `execve` answers `-ENOEXEC` for every failure to build the image; for lack of memory that becomes `-ENOMEM`, group or not.

**The exception is a new stack page.** No call is running that could fail. The thread ends, as it does today when the machine has no page left.

### 13.5 What it does not do

- Not counted, because it belongs to the machine: the page cache and the cache of program text, network buffers (fixed pools), and fixed tables such as those for file locks and mounts.
- Not counted, because it is small: one page that some calls use while they run, and the page tables with which uid 0 looks at the screen or at other programs' windows (about 50 pages a process).
- No swapping within a group, no killing of its largest process, no call that reports the count. `SYS_MEMINFO` still shows the machine.
- The 128 MiB limit of an agent stays as it is. One defect goes with it: an `mmap` that failed after the agent was charged never gave the charge back, so an agent whose mappings failed often enough was killed.

### 13.6 Gate `smoke-memlimit` (a pack program on the FAT disk)

Almost every number is exact. The program finds out how much room its group has left by looking for the largest mapping that is still accepted; its cost is the room. It measures before and after each step, in a group of 300 pages.

| Arm | Shows | Expected line |
|---|---|---|
| M0 | refused: four bad values (1, 4095, 2^40 + 1, -1); one page, which the caller itself is above. It stays outside: a good value is accepted afterwards | `val=4 low=-12 then=0` |
| M1 | the group is full: a mapping of one page is refused, while a process outside maps 1 MiB. After `munmap` the room is the same as before. A private mapping of a file of 16 pages costs 20, a huge page 518 | `over=-12 out=1 back=1 file=20 huge=518` |
| M2 | the machine's free memory falls by no more than the count rises: for 27 mappings of one page, 1 GiB apart (each needs two tables of its own), from the second GiB of the mapping area on; for 20 threads; for a child | `area=1 thr=1 kid=1` |
| M3 | what one of each costs: a thread, a pipe, an epoll set, a shared object of 64 pages, mapping it, a file of 16 pages mapped shared, a ring, a window of 100 x 100, the same resized to 200 x 200. All but the ring come back | `thr=10 pipe=1 ep=1 shm=64 map=4 fshr=20 ring=5 win=19 size=67 back=1` |
| M4 | a child costs what its parent has. With more than half of the group in use, `fork` is refused. After a child has ended the room is as before | `same=1 big=-12 back=1` |
| M5 | `execve` with one page too little: refused, and the program goes on. With just enough: it works, and the old program's pages are back | `miss=-12 fit=1 back=1` |
| M6 | 20 further stack pages cost 20. With no page left, a process that needs one ends, and its parent goes on | `grow=20 dead=1` |

| Mutant | Change | Red on |
|---|---|---|
| B1 | a private mapping is not charged | M1 has no line. What was never charged is still given back, so a process that unmapped something counts below 0, and its next child cannot join (`rgroup -12`) |
| B2 | page tables are not counted | M1 has no line. The room is what the largest mapping costs, and that no longer adds up (`fill -12`) |
| B3 | `munmap` gives nothing back | M1 has no line. Looking for the room uses it up (`fill -12`) |
| B4 | a huge page counts as one page | M1 `huge` |
| B5 | a thread is not charged | M2 has no line. It waits for the threads' pages, and there is nothing to wait for, so the next twenty start before the last ones are gone (`thread -11`) |
| B6 | a thread's pages do not come back | M3 `back` |
| B7 | a pipe is not charged | M3 `pipe` |
| B8 | an epoll set is not charged | M3 `ep` |
| B9 | a shared object is not charged | M3 `shm`, `fshr` |
| B10 | mapping a shared object charges its pages again | M3 `map`, `fshr` |
| B11 | a ring is not charged | M3 `ring` |
| B12 | a window is not charged | M3 `win`, `size` |
| B13 | `fork` charges nothing | M1 has no line. The child counts as holding nothing, so its room is over 256 pages, and from there on the program's sums miss one page table (`fill -12`) |
| B14 | the pages of an ended process do not come back | M4 `back` |
| B15 | `execve` charges nothing for the new program | M1 has no line, as with B13: the program, and so its children, count as holding less than they do (`fill -12`) |
| B16 | the program file is not charged | M5 `miss` |
| B17 | the old program's pages do not come back | M5 `back` |
| B18 | a refused `execve` is `-ENOEXEC`, as today | M5 `miss` |
| B19 | a stack page is not charged | M6 `grow`, `dead` |
| B20 | joining charges nothing | M0 `low` |

**Why the second GiB (B10's first run).** The program asks for its 1 GiB steps by address. Its first version began in the first GiB, where the kernel also puts the start of the mapping area, at random (DDR-1189 L3). In that run the two met: a mapping that the kernel placed ran into one of the 28, the answer was `map -22`, and the gate was red for a reason that has nothing to do with the mutant. It would have been red now and then without one, too. All mutants are built again on the corrected program.

**Not gated:** two CPUs charging the last page in the same instant (the compare-and-swap loop); giving back after a failure that is not the limit's (no page left in the machine, a read error), the agent's charge among them; SysV segments (the same function as `shm_open`'s); a program started by an agent call rather than by `fork` and `execve`.

### 13.7 Stop-list check

It stores a few numbers. No key, trust root, boot loader, KASLR, workflow or merge setting. A process in no group behaves as before, but for `-ENOMEM` instead of `-ENOEXEC` when `execve` finds no memory. One gate is added; `smoke-probepack`'s exact count rises by one.

## 14. Amendment 9: P6a, mandatory access control hooks (before the code)

Settles §3's P6 line. After this, uid 0 can load one policy for the machine, and a process can be put into a **profile** of it. From then on every use of a file, another process, the network, shared memory, agent messages, a window or uid 0's own powers must also be allowed by the profile. Capabilities, mode bits and the namespaces before it still decide first. A profile only ever takes away.

With no policy loaded, and for every process in no profile, nothing changes: a hook is then one load and one branch.

### 14.1 State

- **The policy** (`kernel/mac.c`): one per boot, loaded once, never changed and never freed. So a hook needs no lock, and nobody can load a softer one later. It holds 15 profiles (1 to 15) and up to 64 file rules.
- **The profile** a process is in: one byte in `struct cred`, 0 for none. Threads share it, children and agents get it by the copy, `execve` keeps it. It is set once.

### 14.2 The call

`SYS_MAC(op, arg, len)`, number 152.

**Load (op 0)**, for uid 0 of the machine: not in a process namespace, as for the logs (§6.3), and with no view of its own (§9). `arg` points to `len` bytes: a header `{u32 version = 1, u16 rules, u16 zero, {u16 may, u16 sig} profile[16]}`, then the rules, `{u8 profile, u8 rights, u8 zero[6], char path[120]}` each.

- `-EPERM`: anybody else. `-EBUSY`: a policy is loaded.
- `-EINVAL`: a wrong length or version, more than 64 rules, an unknown bit, a zero field that is not zero, something set for profile 0 or for a profile without its "exists" bit, a rule for such a profile, no rights, a path that does not start with `/` or has no end. `-ENOENT`: a rule names a mount point with nothing mounted.
- Each path is resolved **once, at load**, by the code that resolves every other path (§9.3's walk): `.`, `..` and mount points are gone, and the rule holds a mount, its generation (DDR-1213 P2b) and a name on it. The file need not exist. After an unmount the rule fits nothing. As for every path, the names of the mount points (`/persist`, `/fat`, ...) count only when a sovereign process loads the policy; for another loader they are ordinary names on the root disk.

**Enter (op 1)**: `arg` is the profile, `len` is 0. No privilege is needed, because it only takes away.

- `-ENOENT`: no policy. `-EINVAL`: no such profile. `-EPERM`: already in one; sovereign; or a task with an undo log (DDR-1171), whose undo the profile could refuse. `-EBUSY`: more than one thread.
- The last rule makes the sovereign one complete. A thread never inherits that flag, so no process in a profile has a sovereign thread. A launcher forks, the child takes its namespaces, enters, and runs the program.
- A process in a profile can start a task with an undo log. The task has both from its first instruction, so each create it can undo passed the check for W, and the undo asks for W again on the same name.

### 14.3 The hooks

Bit 0 of `may` says that the profile exists. A class marked "bit" below has the bit of its own number. `sig` has one bit per profile, bit 0 for processes in none.

| Class | Allowed when | Where |
|---|---|---|
| 1 files | the rules give the right (§14.4) | `vfs_route`, the one place every path of a process goes through, but for the new root of `SYS_MOUNTNS`, which asks for R itself |
| 2 running | right X on the program and on its interpreter; an executable mapping needs X on the file too (§14.5) | `execve`, the ELF loader, `mmap` |
| 3 signals | the target is in the same profile, or its profile's bit is in `sig` | `sched_signal_user_pid`, after the uid check |
| 4 network | bit | connect and DNS, where the network namespace is checked |
| 5 shared memory | the object was made in the same profile | attaching: `mmap` of a `shm_open` descriptor, `shmat` |
| 6 agent messages and the shared agent memory | bit | `SYS_IPC_SEND`, `SYS_IPC_RECV`, `SYS_MEMORY_READ`, `SYS_MEMORY_WRITE` |
| 7 windows | bit | `SYS_SURFACE_CREATE`; the other calls need a window of one's own |
| 8 uid 0's powers | bit; without it uid 0 counts as an ordinary user for calls that reach beyond its own files and processes | the shared checks behind the logs, screen, input, trim, snapshots, `SYS_UNSHARE`, `SYS_MOUNTNS`, `SYS_USERMAP`, `SYS_RGROUP`, hostname and network rules |

A refusal is `-EACCES` for files, running and shared memory, `-EPERM` for the rest, as the calls answer today. A refused interpreter makes `execve` return `-ENOEXEC`, like every interpreter that cannot be used.

**No hook, on purpose:** `io_uring` (it reads and writes descriptors, and opens nothing); pipes and inherited descriptors (the launcher chose them); futexes (they need shared memory first); real-time scheduling, the console and the agent domains (granted by the kernel per process, never by asking); the experiment interpreter (it runs no machine code).

### 14.4 File rules

- **Rights:** R to open for reading, to list a directory or the snapshots, to open a file of a snapshot, and for a new root; W to open for writing, create, truncate, make a directory, remove, rename, link, trim and make a snapshot; X to run.
- **Rules only allow, and add up.** The rights on a name are those of every rule whose path is the name itself or a directory above it. There is no order and no "except". A name spelled another way, or FAT32's short name, can therefore only lose rights, never gain them.
- `/data` does not cover `/database`: a rule ends at a `/`.
- **Rename and link** need W on both names. The new name must not give a right the old one did not have, and no rule of the profile may lie below the new name. Otherwise a file the process may write but not read could be moved to where it may be read.
- `SYS_FCHMOD` and `SYS_FCHOWN` need a descriptor open for writing, because a descriptor for reading only shows R.
- A process with a view (§9) is judged by the outside name, which is the one the rule was written with.
- `SYS_GETDENTS` returns the refusal instead of "no more entries", as for mode bits (DDR-1222 §14).

### 14.5 Running

[Certain] Apart from the program and its interpreter, a page can be executable only if it comes from a private mapping of a file opened for reading only (DDR-1189 A3). Nothing else puts machine code into a process. So whoever decides what may be opened for running decides all code the process runs.

The open file remembers the profile that had X on it when it was opened, 0 if none did. A process in a profile gets an executable mapping, now or later through `mprotect`, only from a file opened in that profile with X. So a descriptor from the launcher can be read and never run.

Entering a profile also takes the mark "may become executable" from every mapping the process has. Pages that are executable already stay so, because the program is running on them.

### 14.6 The record

The first refusal of each class in each profile writes one audit entry, `AR_MAC_DENIED` = 31, with `(profile << 32) | class`. Later ones are not recorded: a program that is refused in a loop, or that starts children to be refused, must not push older entries out of the log. That is at most 120 entries per boot. A refused `mprotect` writes none: by then only the missing mark is left, not the reason for it.

### 14.7 What it does not do

- No policy ships with PRADYOS, and nothing enters a profile by itself. Choosing one for agents, and for a program by its path, is P6b (§15).
- Rules name paths, not files. A second name made by a process outside the profile reaches the same file.
- What the process had before it entered stays: open descriptors for reading and writing, mapped memory, windows, connections.
- On FAT32 the rule against gaining rights by renaming holds for names spelled as in the rules.
- Reading about others (the process list, window titles, counters) is not hooked. A process namespace hides processes.
- `execve` still checks no mode bits (DDR-1222 §9.1 item 13).

### 14.8 Gate `smoke-mac` (a pack program on the SFS disk)

The program is started three times. The first is sovereign uid 0: it prepares the files, loads the policy, and forks a child for each arm. The other two have the network, agent message and agent memory grants, which a child never gets; one enters profile 1, which allows nothing, the other profile 2, which has every bit.

| Arm | Shows | Expected line |
|---|---|---|
| P0 | the call: enter before a load; load as uid 1000; how many of 19 bad policies are refused; the load; a second one; enter while sovereign; an unknown profile; twice | `early=-2 user=-1 bad=19 load=0 again=-16 sov=-1 unk=-22 twice=-1` |
| P1 | files: read where R; write there; no rule; the same through `..`; a name that only begins like a rule; list a directory with R and one without | `rd=1 wr=-13 no=-13 up=-13 pre=-13 ls=1 lsno=-13` |
| P2 | names: make a directory where W and where only R; remove where only R; rename out of and into R; rename inside W | `mk=0 mkro=-13 rm=-13 out=-13 in=-13 mv=0` |
| P2B | link and rename from W without R to R and W; a directory renamed above a rule | `ln=-13 rn=-13 above=-13` |
| P3 | a program with X runs; one without; one whose interpreter has no X | `run=7 no=-13 interp=-8` |
| P3B | executable mappings: a file with X; one with only R, at once and through `mprotect`; the launcher's descriptor; a mapping made before entering, through `mprotect` | `x=1 r=-13 late=-13 given=-13 kept=-13` |
| P4 | mode and owner through a descriptor for reading, mode through one for writing | `mode=-13 own=-13 wmode=0` |
| P5 | a signal to its own profile, to one in `sig`, to a process in no profile | `own=0 listed=0 out=-1` |
| P6 | connect and DNS, profile 1 and 2 | `prof=1 net=-1 dns=-1` and `prof=2 net=1 dns=1` |
| P7 | the launcher's segment and `shm_open` object; its own | `seg=-13 obj=-13 own=1` |
| P8 | how many of send, receive, shared agent memory write and read are refused, profile 1 and 2 | `prof=1 n=4` and `prof=2 n=0` |
| P9 | a window, profile 1 and 2 | `prof=1 win=-1` and `prof=2 win=1` |
| P10 | how many of userns' six uid 0 calls are refused (the new root is the R directory), profile 1 and 2 | `prof=1 n=6` and `prof=2 n=0` |
| P10B | profile 2, which has uid 0's powers but no right on the disk's root: trim, make a snapshot, take it as the new root | `trim=-13 snap=-13 view=-13` |
| P11 | a child, and a program it runs, open a file without a rule | `kid=-13 exec=13` |
| P12 | uid 0 with its root moved into the R directory, then in the profile: a file there | `in=1` |
| P13 | audit entries for the file class of the profile above, after its many refusals; for a class nobody was refused | `file=1 none=0` |

| Mutant | Change | Red on |
|---|---|---|
| K1 | no file check | P1 `no=1` |
| K2 | a rule fits every name that begins like it | P1 `pre=1` |
| K3 | the name is compared as the caller wrote it, before `..` and the view are resolved | P1 `up=1`, P12 `in=-13` |
| K4 | any right is enough | P1 `wr=1` |
| K5 | a rename or link may gain rights | P2B `ln=0 rn=0` |
| K6 | a rule below the new name is ignored | P2B `above=0` |
| K7 | `execve` asks for R | P3 `no` |
| K8 | so does the interpreter | P3 `interp` |
| K9 | an executable mapping is not checked | P3B `r=1` |
| K10 | nor one that becomes executable later | P3B `late=0` |
| K11 | the file remembers X without the profile | P3B `given` |
| K12 | `fchmod` takes any descriptor | P4 `mode=0` |
| K13 | so does `fchown` | P4 `own=0` |
| K14 | no signal check | P5 `out=0` |
| K15 | `sig` is ignored | P5 `listed=-1` |
| K16 | connect is not checked | P6 `net=1` |
| K17 | nor DNS | P6 `dns=1` |
| K18 | nor `shmat` | P7 `seg=1` |
| K19 | nor a `shm_open` descriptor | P7 `obj=1` |
| K20 | nor agent messages and memory | P8 `n=0` |
| K21 | nor windows | P9 `win=1` |
| K22 | nor uid 0's powers | P10 `n=0` |
| K23 | a new process is in no profile | P11 `kid=1` |
| K24 | a second enter is allowed | P0 `twice=0` |
| K25 | a second load is allowed | P0 `again=0` |
| K26 | anybody may load | P0 `user=0` |
| K27 | a sovereign process may enter | P0 `sov=0` |
| K28 | every refusal is recorded | P13 `file` above 1 |
| K29 | entering leaves the marks | P3B `kept=0` |
| K30 | trim and snapshots ask for no right | P10B `trim`, `snap` |
| K31 | nor a new root | P10B `view=0` |

**Not gated:** the mount generation (it needs an unmount under a running policy); the refusals of enter for a task with an undo log and for a second thread; each bad policy by itself (one that is accepted shows as `bad=18`); a rule for a mount point with nothing mounted; trim, snapshots and `SYS_RGROUP` under class 8 (the same function as P10's calls); listing snapshots and opening a file of one (the same check as P10B's, with R); an agent started inside a profile (it gets the profile through the copy K23 covers).

### 14.9 Stop-list check

It adds refusals and grants nothing. No key, trust root, boot loader, KASLR, workflow or merge setting. No check becomes weaker, and without a loaded policy no process can do less than before. One gate is added; `smoke-probepack`'s exact count rises by one. QEMU (TCG) only, not verified on real hardware.

## 15. Amendment 10: P6b, who is in a profile without asking (before the code)

In P6a a process is in a profile only if it, or whoever started it, asked for that. So a policy holds for the launchers that know of it. After P6b the policy itself decides: every agent gets one profile, and a program started from a named place gets the profile of that place. This is what makes the hooks mandatory. Without a policy, or with one that uses neither, nothing changes.

### 15.1 Two more things a policy can say

- **`agent`**, the header's u16 at offset 6 (zero until now): the profile of every agent, 0 for none. It must exist.
- **S = 8**, a fourth right in a rule ("start"): a program that a process in no profile starts from the rule's path, or from below it, runs in the rule's profile. S needs X in the same rule, because that profile has to be able to run the program.
- Where several S rules fit, the longest path counts. So `S|X /` takes every program, and longer rules name the exceptions.
- `-EINVAL` when it is loaded: S without X, two S rules for the same name (after both are resolved), an `agent` that does not exist.

S gives the profile itself nothing: it is ignored where §14.4 compares rights.

### 15.2 Starting a program

`execve` acts as if the process had entered the profile right before the call:

- The interpreter needs X in the new profile as well.
- A sovereign process and a task with an undo log get `-EPERM`, because neither may be in a profile (§14.2). Running the program without its profile instead would be a silent hole.
- The profile is set at the moment the new program replaces the old one. An `execve` that fails leaves the process in no profile, as it leaves everything else.
- A process that is in a profile stays in it, whatever it starts. A profile is set once.
- The name is the outside one, as for every rule (§14.4). It is a function of the path, the view and the root, and all three stand still during the call, because only one thread is left. So judging the name and opening the file cannot be split by a change of name in between.

By then the old program's mappings are gone, so there is no mark to take away (§14.5). Descriptors 0 to 2 stay, as in every `execve`.

[Certain] `execve` is the only way a process starts a program by its name. The kernel loads the rest from its own image, or at boot, before there can be a policy.

### 15.3 Agents

`SYS_SPAWN_AGENT` and `SYS_SPAWN_TASK` put the new agent into the `agent` profile before its first instruction. If its starter is in a profile, the agent has that one instead, through the copy. The agent's own program is part of the kernel image and is not judged.

### 15.4 What it does not do

- Programs and agents that are already running when the policy is loaded stay as they are.
- **S is about names.** A process in no profile can start the same file by another name, and is then not covered: a hard link, a copy, or on FAT32 another spelling. It gains nothing by that, because it could do by itself whatever the program does. `S|X /` leaves no other name.
- No policy ships with PRADYOS, and nothing loads one at boot. A policy file raises the question who may change it, which belongs to signing (C3.3).

### 15.5 Gate: `smoke-mac` grows

The policy of the arms says `agent` = 4, and has four more rules: `S|R|X /MACS` for profile 3; `S|X /MACS/SUB`, `X /MACS` and `R /MACN` for profile 4. P0 refuses 23 bad policies instead of 19. Two old ones now read differently: the header's zero field is an `agent` that does not exist, and right 8 is S without X. New are an `agent` out of range, a right without a meaning (16), S with R but no X, and two S rules for one name, the second spelled with `..`.

| Arm | Shows | Expected line |
|---|---|---|
| P14 | an agent started after the load: a process in profile 3, which may signal profile 4 but nobody in no profile, kills it | `agent=0` |
| P15 | started by a process in no profile: a program below `/MACS`, which then opens a file that 3 has no rule for; one there whose interpreter has no X in 3; what the caller can still open after that; a program below `/MACS/SUB`, which opens the same file. The first program again, by a process that is already in 4; and by the sovereign one | `start=13 interp=-8 after=1 long=0 stay=0 sov=-1` |

| Mutant | Change | Red on |
|---|---|---|
| K32 | an agent starts in no profile | P14 `agent=-1` |
| K33 | S is ignored | P15 `start=0` |
| K34 | the interpreter is judged as before, by the caller's profile | P15 `interp=-99 after=-99`: the program starts and answers nothing |
| K35 | the sovereign process is not refused | P15 has no line: the program replaces the test |
| K36 | the profile is set before the program is loaded | P15 `after=-13` |
| K37 | the first rule that fits counts | P15 `long=13` |
| K38 | S moves a process that is in a profile | P15 `stay=13` |
| K40 | two S rules for one name are accepted | P0 `bad` below 23 |

**Not gated:** the refusal for a task with an undo log (the same condition as K35's); an agent whose starter is in a profile (the copy K23 covers, but not that `agent` leaves it alone: only an agent or a sovereign process may start one, and the test's agents cannot).

### 15.6 Stop-list check

It adds refusals and grants nothing, and only after uid 0 loads a policy that says so. No key, trust root, boot loader, KASLR, workflow or merge setting. No gate is weakened: the two changed values in P0 count more refusals. QEMU (TCG) only, not verified on real hardware.
