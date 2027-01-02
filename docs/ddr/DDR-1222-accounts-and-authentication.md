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

## 9. Amendment 1: P1 refined against the code (before any P1 code)

§4 asked for this before the code. Read on `d81b54b`; nothing below is built yet.

### 9.1 What the code does that §3 did not account for

| Finding | Where | Consequence for P1 |
|---|---|---|
| Filesystems resolve whole paths: `fs->open(ctx, path)`; SFS walks components inside `sfs_walk` | `kernel/fs/vfs/vfs.c` `open_r`; `kernel/fs/sfs/sfs.c` `sfs_walk` | The VFS never sees the directories of a path, so §3.2's "search on every directory" needs a filesystem op |
| `getattr` takes an open file, and SFS refuses to open a directory | `vfs.h` `getattr`; `sfs_open` (`if (sfs_is_dir(c, ino)) return -1`) | A directory's mode, uid and gid cannot be read today |
| SFS has no `mkdir` op; only ext4 has one | `ext4.c` ops table (`.mkdir = ext4_mkdir`) | §4's 1777 and 0700 directories cannot be made on SFS |
| `sfs_do_create` writes uid 0, gid 0 and mode 0644 or 0755; `create` has no owner or mode argument | `sfs.c` `sfs_do_create` | A new file cannot take the caller's ids, and setting them after the create would leave a window in which the file exists with a wider mode than asked |
| `sfs_create` makes missing intermediate directories | `sfs_walk(..., make_dirs)` | Those directories need an owner and a mode too, and the create must be checked on the deepest directory that exists |
| `sys_open` ignores its `mode` argument | `kernel/syscall/sys_file.c` `sys_open` (`(void)mode`) | `mode & ~umask` (§3.2) needs `sys_open` to pass it on |
| `setmode` keeps `& 07777`, so the sticky bit (01000) is stored on SFS | `sfs_setmode` | §3.2's sticky rule needs no format change |
| `fstat` reports `S_IFREG | mode` | `sys_file.c` | The arm lines below print `0100xxx` |

### 9.2 Design additions

1. **`pathattr(ctx, path, cb, arg)`**, an optional op. It walks `path` without creating anything and calls `cb(arg, mode, uid, gid, last)` for each existing directory from the root down: `last` is 1 for the directory that contains the final component. It returns `-ENOENT` at the first missing directory, or the first non-zero value `cb` returns. SFS builds it on `sfs_walk` and `sfs_attr`; ext4 on its directory lookup and `i_mode`, `i_uid`, `i_gid`. FAT32 has none, so it is checked on the final component only (the limit §3.2 already records).
2. **`create_as(ctx, path, mode, uid, gid, out)`**, an optional op, and **`mkdir` gains `uid, gid`**. The inode is written with its owner and mode before the one commit `sfs_do_create` already makes, so no file is ever visible with a mode wider than asked. A filesystem without `create_as` (FAT32) gets plain `create`. Directories that `sfs_create` makes on the way take the caller's euid and egid and `0777 & ~umask`, and the caller needs write and search on the deepest directory that already exists.
3. **SFS gets `mkdir`** on `sfs_do_create` with `is_dir` 1: `-EEXIST` if the name exists, mode `& 07777`, so 01777 is kept.
4. **`setown(ctx, f, uid, gid)`**, an optional op for `SYS_FCHOWN`. SFS rewrites the inode copy-on-write as `sfs_put_mode` does. ext4 writes the low halves and the `osd2` high halves of `i_uid` and `i_gid` in one journalled inode update. Without it, `-EPERM`.
5. **`sys_open` passes `mode`**: a new file gets `mode & ~umask & 07777`. **`SYS_UMASK(mask)`** sets `cred->umask` to `mask & 0777` and returns the old value.
6. **The sticky-bit refusal is `-EPERM`**, as Linux returns, not `-EACCES` as §4's D6 line said.
7. The checks run in the VFS after the capability check and before the filesystem op (`open_r`, `create_r`, `mkdir_r`, `unlink_r`, `rename_r`, `link_r`, `vfs_setmode`, the new `vfs_setown`), with one `pathattr` walk per path. For euid 0 the walk is skipped, so every current gate takes the same path as today.

8. **Correction to §2.1: no shared static root credential.** Every process that is not forked (every probe and service the kernel starts) would share it, and its first `SYS_SETRESUID` would change the ids of all of them. `sched_create_state` instead gives each new thread its own `struct cred`, a root copy with refs 1, made with `kmalloc` and initialised field by field, exactly as it makes the capability table. A failed allocation fails the create, as a failed capability table does. `fork` replaces it with a copy of the parent's; `clone` replaces it with a reference to the parent's; the last `cred_put` frees it. This costs one 96-byte allocation per thread.

9. **A missing directory on a non-root create is `-ENOENT`**, as POSIX has it. SFS's implicit `mkdir -p` in `sfs_create` stays for euid 0 only. This replaces the last sentence of item 2.
10. **`pathattr` also reports the final component** (`last` = 2) when it exists. Unlink's sticky rule and open's check of the file then use the same walk, under the mount lock, as the directory checks. On a filesystem without `pathattr` (FAT32, and ext4 in P1, item 11), the VFS checks the opened file's `getattr` after the open and drops the description on a refusal.
11. **ext4 is narrowed in P1** to the `mkdir` signature: it takes `uid, gid` and ignores them. ext4 gets no `pathattr`, `create_as` or `setown` in P1, so it behaves as FAT32 does for a non-root caller:
    - the final component is checked;
    - new files and directories are owned by 0:0;
    - `SYS_FCHOWN` is `-EPERM`.
    This replaces the ext4 parts of items 1, 2 and 4 and §9.4's first "not gated" line. It means less code nothing would test. It is recorded as a limit until a later phase builds and gates it.
12. **`sys_open` honours `mode` for every caller**, root included, as POSIX does. 59 probe calls in `user/` pass mode 0 today; their new SFS files become 0000. Only root uses them, and root is not checked, so nothing changes in what they do. One gated value depends on the old fixed 0644: vfstest `arm_w1` (`PRADYOS_VFS_W1 mode=0100644`). Its `open_new` passes 0644 explicitly, so the expected line is unchanged and no assertion is loosened.
13. **§3.1 rule 1's execute exception for root is not built in P1**: exec runs no discretionary check in P1 (§3.2 lists none). It is recorded as a limit.

14. **A non-root change on a filesystem without `pathattr` is refused with `-EACCES`.** This covers create, mkdir, unlink, rename and link on FAT32, and ext4 in P1. Neither has an owner model the VFS can walk, so the safe reading is that their directories are root-owned 0755. A non-root caller can still open and read files there by the `getattr` defaults (0644, 0:0).
15. **The probe works under `/sfs/dac`** (the SFS mount point of DDR-1213 P4). The walk starts at the SFS root, and the system root's own directory is not checked. The probe is sovereign, as vfstest is. `vfs_route` follows mount points only for a sovereign thread (DDR-1213 P4.5, "until C3.1"), and without that `/sfs/dac` lands on the FAT32 root, which has no `mkdir` (the first local run printed `DACTEST FAIL: mkdir -38`). Sovereignty is independent of uid (§2.3), and no check in §3 reads it, so it changes no arm. Lifting P4.5's restriction is left to a later C3.1 phase and recorded as a limit.
16. **Three faults the first full local run of smoke-dac found** (gate log `build/gatelogs/smoke-dac-run2.log`; QEMU only, not verified on real hardware):
    - **D12 printed `c=0`.** The fork path in `sched_create_user_clone` made the child's copy with `cred_dup`, but installed it only on the failure branch. On success the child kept the root credential `sched_create_state` gave it, and the copy leaked. This is exactly mutant A8's change, already present in the P1a code. The copy now replaces the root credential before the success test, on both branches.
    - **D6 printed `r=-2`.** `sys_unlink` turns every non-zero result into `-ENOENT`, so the sticky refusal (`-EPERM`) and a directory refusal (`-EACCES`) read as "absent". `sys_unlink` now passes `-EACCES` and `-EPERM` through, and keeps `-ENOENT` for everything else. Passing every code through instead would change `PRADYOS_E4W_M3 full=-2` and `M5 dot=-2` in smoke-fs-ext4w, which assert the collapse. `sys_rename` already passes codes below -1 through; it now passes `-EPERM` too, for the same sticky rule. A capability refusal is also `-EPERM` (-1) and now shows as `-EPERM` rather than `-ENOENT`. No gate asserts either value for a capability refusal (searched in `user/` and the Makefile).
17. **D13 printed `DACTEST FAIL: D13 create -2`.** With temporary prints, the create never reached the filesystem: `vfs_route` returned `-ENOENT` because the SFS behind `/sfs` had been unmounted. The serial log shows `[sfs] umount ctx=0x0000000007D00000` from `vfs_unmount` (resolved with `tools/ci/sym_at.sh`) between D12 and D13. That is the destructive journal self-test in `kernel/main.c`, which unmounts the boot-time SFS once the probes in `smnt_pid` have exited (DDR-967). The dac probe was not in `smnt_pid`, so its run raced the unmount. `smnt_pid` gains an eleventh slot for it. The wait loop's bound comes from the array size (DDR-1016), so the loop itself does not change.
18. **`dactest` is a pack program, so smoke-probepack's exact count rises by one** (DDR-1215: the gate asserts `[probe] pack ok n=<count>`). Mutant A1's CI run 50692776820 showed it: shard 3 printed `[probe] pack ok n=13 bytes=216576` against the expected `n=12`. On this branch's base the expected line becomes `n=13`. DDR-1218 P3d (#235) adds `e4wtest5` and raises the same count to 13, so whichever of the two merges second takes `n=14` when `dev/phase1` is merged in. This is an exact count that tracks the pack's contents, not a loosened check. Mutants A1 to A10 were built before this fix, so each of them also fails shard 3 on this count; that red is explained here and is not any mutant's arm.

### 9.3 The gate, refined

`smoke-dac`, one boot. The probe `user/dactest.c` works under `dac/` on the root mount (SFS). As uid 0 it sets the umask to 0 and prepares:

| Path | Mode | Owner |
|---|---|---|
| `dac/t` (directory) | 01777 | 0:0 |
| `dac/p` (directory) | 0700 | 0:0 |
| `dac/p/q` (directory) | 0755 | 0:0 |
| `dac/p/q/x` | 0644 | 0:0 |
| `dac/t/root` | 0644 | 0:0 |
| `dac/s600` | 0600 | 0:0 |
| `dac/s644` | 0644 | 0:0 |
| `dac/g640` | 0640 | 0:1000 |
| `dac/o640` | 0640 | 0:2000 |
| `dac/mine` | 0644 | 1000:1000 |

It then sets the umask to 022, starts a thread (clone) that waits on a shared word, and drops with `SYS_SETGROUPS(0)`, `SYS_SETRESGID(1000,1000,1000)` and `SYS_SETRESUID(1000,1000,1000)`, in that order.

| Arm | Shows | Expected line |
|---|---|---|
| D1 | credentials after the drop (two lines: the probe's line writer takes four pairs) | `PRADYOS_DAC_D1 r=1000,1000,1000 .` and `PRADYOS_DAC_D1G g=1000,1000,1000 .` |
| D2 | `dac/s600` refuses read | `PRADYOS_DAC_D2 r=-13 .` |
| D3 | `dac/s644` allows read, refuses write | `PRADYOS_DAC_D3 rd=0 wr=-13 .` |
| D4 | `dac/mine` allows write | `PRADYOS_DAC_D4 wr=0 .` |
| D5 | `open("dac/t/new", O_CREAT, 0666)` makes a file owned by 1000 | `PRADYOS_DAC_D5 uid=1000 gid=1000 .` |
| D6 | unlinking `dac/t/root` in the sticky directory | `PRADYOS_DAC_D6 r=-1 .` |
| D7 | `SYS_SETRESUID(0,0,0)` after the drop | `PRADYOS_DAC_D7 r=-1 .` |
| D8 | `fchmod` on an fd for `dac/s644` | `PRADYOS_DAC_D8 r=-1 .` |
| D9 | opening `dac/p/q/x`, whose path crosses the 0700 directory `dac/p` as an intermediate component | `PRADYOS_DAC_D9 r=-13 .` |
| D10 | the group class: `dac/g640` readable, `dac/o640` not | `PRADYOS_DAC_D10 grp=0 oth=-13 .` |
| D11 | the thread reads its credentials after the main thread's drop | `PRADYOS_DAC_D11 t=1000 .` |
| D12 | a forked child reads its credentials and prints the line itself | `PRADYOS_DAC_D12 c=1000 .` |
| D13 | `SYS_UMASK(077)` returns 022, and a 0666 create under it gets 0600 | `PRADYOS_DAC_D13 old=022 mode=0100600 .` |

Vacuity, before the code (every arm must fail on the unfixed tree):
- D1, D4, D7, D11, D12 and D13 fail because the calls do not exist.
- D2, D3's write, D6, D8 and D9 print 0, since nothing checks a mode.
- D5 prints `uid=0`.
- D10 prints `oth=0`.

No arm passes vacuously.

| Mutant | Change | Arm |
|---|---|---|
| A1 | `dac_ok` always allows | D2 `r=0` |
| A2 | the group class is skipped | D10 `grp=-13` |
| A3 | `SYS_SETRESUID` allows any value | D7 `r=0` |
| A4 | `create_as` is passed uid 0 | D5 `uid=0` |
| A5 | the sticky rule is dropped | D6 `r=0` |
| A6 | `vfs_setmode` skips the owner check | D8 `r=0` |
| A7 | the `pathattr` callback ignores every directory but the last | D9 `r=0` |
| A8 | `fork` gives the child the root credential | D12 `c=0` |
| A9 | `clone` copies the credential instead of sharing it | D11 `t=0` |
| A10 | `sys_open` ignores the umask | D13 `mode=0100666` |

Each mutant lands on a different arm. A1 also turns D3, D9 and D10 red; its own arm is D2, the first line it changes.

### 9.4 Size and limits

- [Guessing] The P1 code is 4 to 7 KiB of text. Against the `LOCKDEP=1` headroom on the current stack, it is measured at code time; if it does not fit, P1 stops and asks, as DDR-1215 did.
- **Not gated:**
  - ext4 is narrowed by item 11 and builds none of those ops in P1.
  - The new-directory case of item 2. No arm creates through a missing directory as non-root.
- Every limit in §6 stands.

## 10. Amendment 2: the DDR-1219 calls and the owner checks (before the code)

DDR-1219 adds three ways into a filesystem that §3.2 does not list. Read on the merge `bb3acc04`:

| Call | What a non-root process can do without a check |
|---|---|
| `SYS_SNAPSHOT` open | Read an old version of any file in the SFS root directory, whatever its mode: `open_snap_r` never calls `dac_walk` |
| `SYS_SNAPSHOT` create | Pin every block of the volume. Nothing in V1 deletes a snapshot, so this is a way to fill the disk, and 16 calls use up every slot |
| `SYS_FSTRIM` | Discard every free run of a volume |

None of this is on `dev/phase1`: C3.1's checks and these calls first meet on this branch.

1. **All three need euid 0**, checked in the VFS after the capability check, and return `-EPERM` otherwise. This matches the rule for `SYS_FCHOWN` in P1. Snapshot list stays open: it returns ids only.
2. **Why snapshot open is refused rather than checked.** The old version carries its own mode and owner, but the live file may since have been made private. Allowing a read by the old mode would undo that. Refusing is the stricter rule and can be relaxed later. It is recorded as a limit.
3. **Arms**, after D13, with a file `/sfs/dacsnap` (0600, 0:0) and a snapshot, both made as uid 0:

| Arm | Shows | Expected line | On the unfixed tree |
|---|---|---|---|
| D14 | snapshot create as uid 1000 | `PRADYOS_DAC_D14 r=-1 .` | an id above 0 |
| D15 | opening `/sfs/dacsnap` from the snapshot as uid 1000 | `PRADYOS_DAC_D15 root=0 r=-1 .` | `r=0` |
| D16 | `SYS_FSTRIM` on `/sfs` as uid 1000 | `PRADYOS_DAC_D16 r=-1 .` | the driver's answer: a count, or `-ENOSYS` (-38) |

   `root=0` in D15 is the same open made as uid 0 before the drop. It shows that the name and the id are good, so `r=-1` can only be the refusal.

4. **Mutants**, each removing one check: A11 (create, D14), A12 (open, D15), A13 (trim, D16).
5. **The durable audit log is not affected.** Its flusher opens through `vfs_open_as`, which makes no owner check, so `SYS_SYNC` from a non-root process still writes the log. `/persist/AUDIT.LOG` is created 0644 root-owned: a non-root process can read it and cannot change it. That is recorded here as a limit, for C3.2 to decide.
6. **Pack count.** With the DDR-1219 and DDR-1221 probes merged in, smoke-probepack's exact count is `n=20` (item 18 of Amendment 1).
7. **Size.** On `bb3acc04` the `LOCKDEP=1` build is 1,897,024 B, 3,520 B under the 1,900,544 B gate. The next DDR-1215 batch (§6 there, approved in its §10 item 1) goes in before any chunk after C3.1 that adds kernel code.

QEMU (TCG) only, not verified on real hardware.

## 11. Amendment 3: a spawned agent keeps its spawner's ids (before the code)

**The hole.** [Certain] from the code at `8a8b0723`. `SYS_SPAWN_AGENT` is open to the daemon and to any agent; `SYS_SPAWN_TASK` to a sovereign. Both create the child through `aether_spawn_agent_hook`, and `sched_create_state` gives every new thread `cred_new_root()`. `fork` then replaces that with a copy of the parent's (§2.1); the hook does not. A process that dropped to uid 1000 therefore gets a child running as uid 0, which passes every check in §3. Found while designing C3.2. Nothing on `dev/phase1` is affected: ids do not exist there yet.

1. **Rule.** The child of either call starts with a copy of the caller's credential, set while it is still blocked. Agents spawned by the daemon stay uid 0, as §6 says, because the daemon is uid 0.
2. **Failure.** The copy is made before the image loads. If it cannot be allocated the spawn is refused (`-1`, as for a failed rollback page); a child never starts with other ids.
3. **Every other creator, checked:** `fork` copies and `clone` shares (§2.1). The boot-time loads in `kernel/main.c` run in a kernel thread, on nobody's behalf. No other system call creates a process.
4. **Arm D17.** As uid 1000, after D16, the probe calls `SYS_SPAWN_AGENT`. The hook prints one line, only when the caller's euid is not 0, with the child's euid read back from the child: `[aether] agent spawned by euid=1000 child euid=1000 .` On the unfixed rule the child's is 0. The probe also requires a pid: `PRADYOS_DAC_D17 ok=1 .`
5. **Mutant A14:** the hook does not install the copy; red on D17 only.
6. **Limit.** The capabilities the hook grants (`is_agent`, `is_net`) do not depend on the caller's id. Whether they should is C3.2's question.

QEMU (TCG) only, not verified on real hardware.

## 12. Amendment 4: signals, shared devices and the logs (before the code)

**How this was found.** While scoping C3.2, `SYS_KILL` turned out to check nothing about its caller. Amendment 3 had already found one path missed in the same way, so this time every registered system call (1 to 145) was read for what it lets a non-root process do to anyone else. [Certain] from the code at `6d47cf87`. Nothing on `dev/phase1` is affected: every process there is uid 0.

| Call | What uid 1000 can do without a check |
|---|---|
| `SYS_KILL`, `SYS_KILL_AGENT` | Kill or signal any process, `init` included (`sched_signal_user_pid` looks at the number only). `SYS_KILL_AGENT` asks for a sovereign or an agent, not for an id |
| `SYS_INPUT_POLL`, `SYS_KEY_POLL`, `SYS_MOUSE_POLL` | Read every keystroke and click meant for other programs, and take them away from the compositor |
| `SYS_FB_MAP`, `SYS_FB_FLUSH`, `SYS_SURFACE_CMAP` | Read and draw over the whole screen, and map another program's window |
| `SYS_DMESG`, `SYS_READ_AUDIT` | Read the kernel log and every audit record |

1. **Signals follow POSIX.** A process may signal another when its euid is 0, or when its real or effective uid equals the target's real or saved uid. Otherwise `-EPERM`. The check is in `sched_signal_user_pid`, after the target is found and under the same lock, so both calls get it. A target that does not exist is still `-ESRCH`. Signals the kernel sends (child exit, group exit, faults, budgets, a rejected action's rollback) do not go through that function and are unchanged.
2. **The eight other calls need euid 0**, checked first in each handler, `-EPERM` otherwise. Everything that uses them today (PRISM, the compositor, the AETHER daemon) is uid 0. A program run by a logged-in user draws through its own surface, which is already checked by owner. Who runs the compositor once people can log in is decided with P2. A mapping made before a process drops its ids stays, like an open descriptor.
3. **Reading another process's ids.** The target's `cred` pointer is read under the scheduler lock. `fork`, `clone` and the agent spawn replace a new process's first credential after it can be found by number, and they free the old one without that lock. They now swap the pointer under it (`sched_swap_cred`) and free the old one afterwards. Lock order: the scheduler lock, then `cred.lk`. Nothing takes them the other way round: no function in `cred.c` calls into the scheduler with its lock held.
4. **Arms**, after D17. Before the drop, the probe forks a child that stays uid 0 and waits on a pipe, and makes the eight calls once.

| Arm | Shows | Expected line | On the unfixed tree |
|---|---|---|---|
| D18 | as uid 1000: `SIGKILL` to the uid 0 child by both calls; `SIGKILL` to its own child; the uid 0 child then exits 7 when told to on the pipe | `PRADYOS_DAC_D18 root=-1 agent=-1 own=0 st=7 .` | `root=0`, and the child is dead |
| D19 | how many of the eight calls return `-EPERM`, as uid 0 and as uid 1000 | `PRADYOS_DAC_D19 root=0 n=8 .` | `n=0` |

5. **Mutants.** A15: `sched_signal_user_pid` skips the check; red on D18. A16: the euid helper the eight calls share always says yes; red on D19. A single call that lost its check shows as `n=7`.
6. **Not gated:** the credential swap race (item 3) needs a signal to a process number that is still being created on another CPU.
7. **Read and left open, as limits.** These show state and change nothing: `SYS_GETPROCS`, `SYS_AGENT_ROSTER`, `SYS_AGENT_METRICS`, `SYS_SURFACE_POLL` (window titles and positions), `SYS_DISK_LIST`, `SYS_SYSINFO`, `SYS_MEMINFO`, `SYS_PSI`. Hiding other processes is C3.2's process namespace. `SYS_SCHED_CPU`, `SYS_SYNC` and `SYS_SET_MEM_LIMIT` affect only the caller or nothing private. Every other call that reaches beyond the caller already asks for a capability, an agent or sovereign flag, a surface's owner, or the console's process.
8. **A sovereign process keeps its flag when it drops its ids** (§2.3): capabilities are given up separately. D18 relies on it to reach the check inside `SYS_KILL_AGENT`.

QEMU (TCG) only, not verified on real hardware.

## 13. Amendment 5: an owner check and its change are one step (before the code)

**How this was found.** While designing C3.2's user ids (DDR-1225 P4b), which extend the same checks. [Certain] from the code at `4e3bb6c5`. Nothing on `dev/phase1` is affected.

1. **The race.** `vfs_setmode` reads the owner through `vfs_getattr`, which takes and releases the mount lock, and then takes it again for the change. In between, uid 0 can give the file to somebody else, and the old owner's `fchmod` still goes through. The check and the change now happen under one hold of the lock.
2. **A lost change.** `SYS_FCHOWN` resolves "-1 keeps" from the same early read and then writes both ids. Of two calls at once, one setting the owner and one the group, one can be undone. `vfs_setown` now gets the -1 itself and resolves it under the lock.
3. **A failed read is not an answer.** `vfs_getattr` reports 0644, 0:0 when the driver cannot read the attributes. For `fstat` that is only a wrong answer. For the check after opening a file on a filesystem without `pathattr` (§9.1) it lets anybody read, and for "-1 keeps" it writes owner 0. `vfs_getattr` now also returns the error; both checks and `vfs_setown` refuse with `-EIO`.
4. **Not gated.** 1 and 2 need another CPU inside a window of a few instructions, 3 needs a disk that fails one read. The arms for the rules themselves are unchanged, and A6 now removes the check in its new place.

QEMU (TCG) only, not verified on real hardware.

## 14. Amendment 6: listing a directory needs read permission on it (before the code)

**How this was found.** While placing C3.2's access control hooks (DDR-1225 P6) in the path calls. [Certain] from the code at `dce98e4c`: `readdir_r` checks only the capability. §3.2's table does not name `SYS_GETDENTS`, and §6 does not record it as a limit. So a user who can neither read nor search a 0700 directory still gets every name in it. Nothing on `dev/phase1` is affected; it has no user ids.

1. **The rule.** For a caller that is not euid 0, `SYS_GETDENTS` needs read on the directory itself and search on every directory above it, as POSIX has it. Search on the directory itself is not needed.
2. **How.** `readdir_r` walks `<directory>/.` with `pathattr`, under the mount lock it already holds. The walk reports the directory as the one that holds the last name, also when it is the filesystem's root, so `pathattr` does not change.
3. **The answer.** `SYS_GETDENTS` returns 0, "no more entries", for every error, so a refusal would read as an empty directory. It now returns `-EACCES`. Every other error still reads as the end, which existing callers rely on for a path that does not exist.
4. **Limit.** A filesystem without `pathattr` is not checked. FAT32 stores no owners. ext4 has them on its directories, and they are not read here, as for the rest of an ext4 path (§9.1 items 10 and 11).

| Arm | Shows | Expected line |
|---|---|---|
| D20 | uid 1000 lists: a root directory with mode 0700; a 0755 directory inside it; a 0711 directory (search only); a 0744 directory (read only), whose one file has a one-letter name | `PRADYOS_DAC_D20 priv=-13 up=-13 x=-13 r=1 .` |

On the unfixed tree each of the four has one entry with a one-letter name, so the line reads `priv=1 up=1 x=1 r=1`.

| Mutant | Change | Arm |
|---|---|---|
| A17 | no check | D20 (`priv=1`) |
| A18 | the directory itself needs search instead of read | D20 (`x=1 r=-13`) |

**Stop-list check.** The check takes something away from users other than root. No capability, key, trust root, boot loader or workflow. No gate is added; `smoke-dac` gets one more line.

QEMU (TCG) only, not verified on real hardware.

## 15. Amendment 7: a task with an undo log keeps its ids (before the code)

**How this was found.** While writing the rules for entering an access profile (DDR-1225 P6), which such a task may not do. [Certain] from the code at `9a3ac656`: the undo of DDR-1171 runs in the dying task, after a rejection, and removes the files it created with the task's own credential. Since §3, removing a name needs write permission on its directory. So a task that creates a file as uid 0 and then becomes uid 1000 can no longer remove it: the undo fails and the rejected file stays. A task that is not root can do the same by giving up the group that let it write there. Nothing on `dev/phase1` is affected; it has no user ids.

1. **The rule.** `SYS_SETRESUID`, `SYS_SETRESGID` and `SYS_SETGROUPS` answer `-EPERM` for a task with an undo log, as `fork`, threads, unlink, rename and link already do.
2. **Not chosen: the undo as uid 0.** It names files by path. With more rights than the task had, it could remove a file that the task could not.
3. `SYS_UMASK` stays allowed: removing a file does not depend on the file's own mode.
4. **Limit, not new.** Another process can still take the task's right to the directory away before the undo runs. The audit entry then counts the file as failed, as before.

**Gate.** `smoke-rollback`, one more field in the undo task's line: `ids=3`, how many of the three calls are refused, made after the file is created. The uid comes last, because the other two need uid 0 to succeed. `PRADYOS_RBTASK task=rb-work create=12 unlink=-1 wexist=-1 ids=3`.

On the unfixed kernel (local boot): red. `ids=0`; the kernel says `AGENT_ROLLED_BACK PID=55 undone=0 failed=1`, and the probe `R=0/1 rnew=kept`: the rejected file is still there.

| Mutant | Change | Red on |
|---|---|---|
| A19 | the three calls do not look for an undo log | `ids=0`, and the undo line: `R=0/1 rnew=kept` |

**Stop-list check.** The rule takes something away from tasks that were started for an undo. No capability, key, trust root, boot loader or workflow. No gate is added; one required line gets one more field.

QEMU (TCG) only, not verified on real hardware.

## 16. Amendment 8: a check that could not read refuses (before the code)

**How this was found.** By reading the branch again before its review. [Certain] from the code at `3b2b1ece`, and shown by the test below. `sfs_pathattr` walks a path for the checks of section 3 and allocates a page and reads the disk for each step. Three of its answers were wrong when such a step failed:

| What failed | What the walk said | What the VFS made of it |
|---|---|---|
| reading the root directory's inode | mode 0755, owner 0:0 | search and listing allowed, also on a root directory set to 0700 |
| looking up the last name | 0, as for a name that does not exist | allowed: the file's own mode is not looked at, and a sticky directory is not either |
| looking up a directory on the way | `-ENOENT` | for an open: "the open itself says so", so allowed |

The open that follows does its own lookup. When that one succeeds, a caller who is not root has the file without any check. The failure need not be a broken disk: a page that cannot be had is enough, and a program can bring the machine close to that by itself. How often the second lookup then succeeds was not measured. Nothing on `dev/phase1` is affected; it has no user ids.

1. **The rule.** The walk returns the error (`-ENOMEM` or `-EIO`) when a step could not read. Only a name that was looked for and is not there counts as absent.
2. **`sfs_attr` says why it failed**: `-ENOMEM`, `-EIO`, or `-ENOENT` when the inode has no record. The 0755 0:0 of section 9 stays for exactly one case: a volume whose root directory has no inode record.
3. **The VFS is not changed.** Every error but the two above already refuses.
4. **Limit, not new.** A directory on the way whose inode cannot be read is reported as `-ENOTDIR`. That refuses too; only the name of the error is wrong.

**Gate.** `smoke-sfs-btree`, which runs the other self-tests with failing disks. `sfs_selftest_access` sets the root directory to 0700, walks `/A` and `/D/X`, and refuses each read of the walk once (15 cases).

| Arm | Line | Checks |
|---|---|---|
| A1 | `[sfs] access A1 ok=1` | without a failure both walks see the root's 0700 and the file |
| A2 | `[sfs] access A2 ok=1` | no walk reports a root mode other than 0700 |
| A3 | `[sfs] access A3 ok=1` | no walk ends with "allowed" without having seen the file |
| A4 | `[sfs] access A4 ok=1` | no walk says that a name is not there |

On the unfixed code (local boot): A1 `ok=1`; A2 `ok=0 a=4`, A3 `ok=0 a=2`, A4 `ok=0 a=1`, each of 15.

| Mutant | Change | Red on |
|---|---|---|
| A20 | the root's 0755 also after a failed read | A2 |
| A21 | a failed lookup of the last name is "absent" | A3 |
| A22 | a failed lookup on the way is `-ENOENT` | A4 |

Not gated: the same walk without memory. The self-test refuses reads, not pages; both end in the same two return paths.

**Stop-list check.** The change only refuses what was let through by mistake. No capability, key, trust root, boot loader or workflow. One gate gets four more required lines.

QEMU (TCG) only, not verified on real hardware.
