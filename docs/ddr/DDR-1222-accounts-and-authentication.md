# DDR-1222 — Accounts and authentication (C3.1)

Status: design (before code). P1 may be built; P2 waits for the operator (§5).
QEMU (TCG) only, not verified on real hardware.

## 0. Scope and what stops

C3.1's checklist line is "users, groups, login, password hashing", and C2.2 carried two items into it (7724035606): permission enforcement on the owner and mode fields DDR-1216 §3 stores, and the ACL storage question (DDR-1216 §6).

Owner comment 6993979920 says to stop on "any step that creates, stores or changes a key, secret or credential". A password hash is a stored credential. So C3.1 splits:

| Phase | What | May be built now |
|---|---|---|
| P1a | per-process user and group ids, the calls that read and set them, `fchown` | yes |
| P1b | discretionary access checks (owner, group, other mode bits) on open, create, unlink, rename, `fchmod`, `fchown` | yes |
| P2 | the account database, password hashing, `login` | no: this record, a PR, then stop for §5 |

P1 creates no secret: ids are numbers, and nothing in P1 authenticates anyone.

## 1. What exists (on `d81b54b`)

[Certain] from the code:

- No thread carries a user or group id. Authority is capabilities (`current_thread->caps`, `cap_authorize`) plus `is_sovereign` (CAP_SOVEREIGN, the operator and daemon flag, `kernel/proc/sched.h`).
- SFS stores mode, uid and gid per inode (DDR-1216 §3). Every inode reads uid 0 and gid 0; a directory is created 0755 and a file 0644. `SYS_FCHMOD` (135) changes the permission bits and checks only the descriptor's file capability.
- ext4 reports its own `i_mode`, `i_uid` and `i_gid`. FAT32 reports uid 0, gid 0 and fixed modes.
- No call reads a mode bit to allow or refuse anything.

## 2. P1a: credentials

### 2.1 State

One `struct cred` per process, shared by its threads the way the capability table is (DDR-1181 §3.6):

```c
struct cred {
    spinlock_t lock;
    uint32_t   refs;
    uint32_t   ruid, euid, suid, rgid, egid, sgid;
    uint32_t   umask;
    uint32_t   ngroups;
    uint32_t   groups[16];
};
```

- `struct tcb` gains `struct cred *cred`, initialised explicitly in `sched_create_state` (`kmalloc` does not zero) to a static root credential (all ids 0, umask 022, no groups) that is never freed. Kernel threads keep it.
- `fork` gives the child a new `cred`, a copy of the parent's, made in the same step that copies the capability and descriptor tables. `clone` of a thread takes a reference to the parent's (`refs++`), so a change by any thread holds for the whole process at once: no broadcast, and no window in which two threads of one process carry different ids. The last thread to exit drops the last reference.
- Readers take the lock only for multi-field reads (`SYS_GETRESID`, the group walk in §3.1); a check reads euid, egid and the groups under the lock once per call.
- `execve` keeps the `cred`. No set-user-id on exec in P1 (the `S_ISUID` bit is stored but has no effect); see §6.
- Boot, PRISM and every existing probe run with the root credential, so every current gate sees no change.

### 2.2 Calls (NSI numbers allocated at code time, after the last used on `dev/phase1`, checked against `kernel/syscall/syscall.h`)

| Call | Arguments | Rule |
|---|---|---|
| `SYS_GETRESID` | `(uint32_t out[6])` | ruid, euid, suid, rgid, egid, sgid; always allowed |
| `SYS_SETRESUID` | `(ruid, euid, suid)`, each -1 for "unchanged" | euid 0: any values. Otherwise each new value must equal one of the current ruid, euid or suid (the POSIX rule). `-EPERM` otherwise |
| `SYS_SETRESGID` | `(rgid, egid, sgid)` | the same rule on the group ids; euid 0 may set any |
| `SYS_GETGROUPS` | `(n, uint32_t *out)` | the count when `n` is 0, else up to `n` ids |
| `SYS_SETGROUPS` | `(n, const uint32_t *in)` | euid 0 only; `n` at most 16, `-EINVAL` above |
| `SYS_FCHOWN` | `(fd, uid, gid)`, -1 for "unchanged" | euid 0 only in P1 (no owner-to-group change for non-root); on SFS it writes the uid and gid fields DDR-1216 §3.1 reserved; FAT32 `-EPERM`, ext4 `-EROFS` |

`setuid`, `setgid`, `getuid` and the rest are libc wrappers over these.

### 2.3 Relation to capabilities

Capabilities stay the authority. An id never grants a right a capability does not: every check in §3 runs after the existing capability check and can only refuse more. `is_sovereign` is unchanged and independent of uid 0. Root (euid 0) bypasses the mode-bit checks of §3, as POSIX does, and nothing else.

## 3. P1b: discretionary access checks

### 3.1 The check

`dac_ok(cred, mode, uid, gid, want)` with `want` a subset of read, write and execute (search for a directory):

1. euid 0: allowed, except execute on a regular file with no execute bit in any class (POSIX).
2. euid equals the file's uid: the owner bits decide.
3. egid or any supplementary group equals the file's gid: the group bits decide.
4. Otherwise the other bits decide.

A refusal is `-EACCES`.

### 3.2 Where it runs

| Operation | Check |
|---|---|
| `open` | read for `O_RDONLY` or `O_RDWR`, write for `O_WRONLY`, `O_RDWR` or `O_TRUNC` on the file; search on every directory of the path the filesystem resolves |
| create (`O_CREAT` of a new name), `mkdir`, `link` | write and search on the parent directory |
| `unlink`, `rename` | write and search on each parent; with the sticky bit on a parent, the caller must also own the file or the directory, or be euid 0 |
| `fchmod` | the caller must own the file or be euid 0 (`-EPERM`) |
| `fchown` | euid 0 (§2.2) |

- A new file takes the caller's euid and egid as its owner, and `mode & ~umask` as its permission bits. The umask is a per-process value (default 022, `SYS_UMASK`), copied on fork.
- The VFS runs the checks with the attributes `getattr` returns (DDR-1216 §3.3), so SFS, ext4 and FAT32 need no change beyond what §2.2 says. For path walks, a filesystem whose lookup does not expose each directory's attributes (FAT32) is checked on the final component only; that is recorded as a limit.
- The checks are off for euid 0, so every current gate, which runs as uid 0, behaves as before. The gate in §4 runs as a non-root id.

## 4. P1 gates and mutants

New gate `smoke-dac`, one boot, a probe that starts as uid 0, prepares files, then drops to uid 1000 and gid 1000 with `SYS_SETRESUID` and `SYS_SETRESGID` and tries each case:

| Arm | Shows | Expected line |
|---|---|---|
| D1 | the credentials read back after the drop | `PRADYOS_DAC_D1 r=1000,1000,1000 g=1000,1000,1000 .` |
| D2 | a root-owned 0600 file refuses read | `PRADYOS_DAC_D2 r=-13 .` |
| D3 | a 0644 root file allows read, refuses write | `PRADYOS_DAC_D3 rd=0 wr=-13 .` |
| D4 | a file `fchown`ed to 1000 before the drop allows write | `PRADYOS_DAC_D4 wr=0 .` |
| D5 | a new file in a 1777 directory gets uid 1000 and mode 0644 (umask 022) | `PRADYOS_DAC_D5 uid=1000 mode=0100644 .` |
| D6 | the sticky bit: unlinking another owner's file in that directory is refused | `PRADYOS_DAC_D6 r=-13 .` |
| D7 | the dropped process cannot raise its uid again | `PRADYOS_DAC_D7 r=-1 .` (`-EPERM`) |
| D8 | `fchmod` on a file it does not own is refused | `PRADYOS_DAC_D8 r=-1 .` |
| D9 | a 0700 directory refuses search of a path through it | `PRADYOS_DAC_D9 r=-13 .` |

Vacuity, before the code: on the unfixed tree D1 fails (the call does not exist), and D2, D3's write, D6, D8 and D9 succeed with 0, since nothing checks a mode.

| Mutant | Change | Arm |
|---|---|---|
| A1 | `dac_ok` always allows | D2 |
| A2 | the group class is skipped (owner, then other) | a D3 variant on a 0640 file owned by group 1000: `rd=-13` |
| A3 | `SYS_SETRESUID` allows any value | D7 (`r=0`) |
| A4 | a new file's owner is 0, not the caller's euid | D5 (`uid=0`) |
| A5 | the sticky-bit rule is dropped | D6 (`r=0`) |
| A6 | `fchmod` skips the owner check | D8 (`r=0`) |
| A7 | the path walk does not check search on directories | D9 (`r=0`) |
| A8 | `fork` does not copy credentials (the child is uid 0) | a D1 variant read in a forked child: `r=0,0,0` |

The arms D2 to D9 and the mutants are refined against the code before it is written, in an amendment, as earlier DDRs did.

## 5. P2: account database, password hashing and login — waits for the operator

Not built until the operator answers. Proposed design, for review:

- **Database.** `/etc/passwd` and `/etc/group` in the usual text format, mode 0644, on the SFS root. `/etc/shadow`, mode 0600 owner 0, holds the hashes. Parsing is in ring 3 (a small library linked into `login` and the shell's `id`); the kernel knows only numbers.
- **Hash.** [Likely] the right choice is Argon2id (memory-hard; RFC 9106). The tree has SHA-256, SHA-512, HKDF and Keccak, but no memory-hard function, so P2 adds an Argon2id implementation with RFC 9106 test vectors as a known-answer gate. The fallback is PBKDF2-HMAC-SHA-512 with a high iteration count, which is weaker against GPU attack. Parameters are the operator's call: Argon2id with 64 MiB and 3 passes is the RFC's second recommended set and is slow under TCG.
- **`login`.** A ring-3 program: reads a name and a password from the console without echo, checks the hash in constant time, then sets the credentials of §2 (`SYS_SETGROUPS`, `SYS_SETRESGID`, `SYS_SETRESUID`) and starts the user's shell.
- **Gate `smoke-login`** (the checklist's "login gate"): a correct password reaches a shell as uid 1000; a wrong one does not and leaves a failure in the audit log (DDR-1221); `/etc/shadow` cannot be read as uid 1000.

### 5.1 Questions for the operator

1. **Hash and parameters:** Argon2id (recommended, new code with RFC 9106 vectors) or PBKDF2-HMAC-SHA-512? Which cost parameters?
2. **First credential:** recommended: no built-in password. Root is locked until the console sets one at first boot (or the installer, C9.x, does). Alternatively a build-time hash for test images only, never in a release image.
3. **Boot path:** today the system boots to a root PRISM shell and every gate depends on that. Recommended: `login` runs only when `/etc/shadow` holds at least one entry, so existing gate images keep booting to the root shell and `smoke-login` provisions one. Or login always, with gates provisioning an account.
4. **ACL storage** (carried from DDR-1216 §6): a new on-disk structure (and whether that is the version bump to take), or V1 ships with owner, group and mode bits only? Recommended: mode bits only in V1, ACLs after V1, since no current consumer needs them.

## 6. Not built, and limits

- No set-user-id or set-group-id on `execve` (P1). Making it work is a privilege-raising path; it waits until there is a program that needs it, with its own record.
- No user namespaces (C3.2).
- FAT32 checks the final component only (§3.2).
- AETHER agents keep running as uid 0 with their capabilities. Whether each agent gets its own id is a C3.2 question (isolation).
- Root bypasses mode bits but never capabilities (§2.3).

## 7. Order and size

- P1a, then P1b, as separate PRs, each after the C2.3 stack merges (checklist order). Each runs hygiene, `smoke-shell`, `smoke-vfs` and the new gate locally, then CI, then its mutants in CI, at most 3 runs at a time.
- Size: [Guessing] P1a under 1 KiB of `.text`, P1b 1 to 2 KiB. The CI size line is recorded in each PR.

## 8. Stop-list check

- P1 creates, stores or changes no key, secret or credential: ids are not secrets, and nothing authenticates. P2 does store credentials, so it stops after this record and its PR (6993979920).
- No trust root, boot loader, KASLR, workflow, branch-protection or merge-setting change.
- No gate is loosened. P1 adds one gate; every current gate runs as uid 0, which the checks do not restrict.
- On-disk format: none in P1 (`fchown` writes the fields DDR-1216 §3.1 already reserved). P2 adds ordinary files.
- No V1 scope or checklist-order change.

QEMU (TCG) only, not verified on real hardware.
