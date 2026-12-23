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

One load, one bit test and one branch per system call, reported as an instruction count from the built kernel, not as a time (CLAUDE.md, non-negotiable 15).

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
