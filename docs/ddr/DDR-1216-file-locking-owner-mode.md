# DDR-1216: file locking, and owner and mode stored on disk (C2.2 item 3)

Status: PROPOSED, design only. Nothing here is built.

Scope: C2.2 item 3 ("permissions, ACLs, file locking"), as the operator
pre-decided it on #45 (7724035606, Dec 15):

1. **File locking** (`flock`, `fcntl`) is built in C2.2. It needs no accounts.
2. **Owner and mode fields are stored on disk now**, in DDR-1213's
   compatible-extension style, in one on-disk change. Every file is owned by
   uid 0 for now.
3. **Enforcement of permissions and ACLs waits for C3.1** (accounts). Accounts
   are not pulled forward; checklist order and V1 scope are unchanged.

So this DDR builds locking and the stored fields. It enforces nothing: no
access check reads the new mode, uid or gid. ACLs are not stored here
(§5.3). If anything below needs a version bump, a trust root or a scope
change, it stops and goes to the operator first; as written, nothing does.

The DDR builds on DDR-1213 (VFS layer): the inode table (P2b, merged as
`4ad7f43`, #197), the open file description (`struct vfs_ofd`, P1, #191) and
the SFS link count in `sfs_inode.reserved0` (P5, not yet merged).

## 1. What exists (on `4ad7f43`)

- **No locks.** There is no `flock`, no `fcntl` and no lock state anywhere
  in the kernel (`git grep -n "fcntl\|F_SETLK\|flock" kernel` finds none).
- **No owner or mode.** `sys_fstat` (`kernel/syscall/sys_file.c:150-173`)
  reports `S_IFREG | 0644` for every VFS file, `st_uid = st_gid = 0`, and
  never asks the filesystem. There is no `chmod`, `fchmod` or `chown`.
- **The SFS inode** (`kernel/fs/sfs/sfs.h:141-152`) is one 4 KiB block:
  `size` 8, `flags` 4, `reserved0` 4 (P5's link count), `ctime` 8, `mtime` 8,
  `extent_count` 2, `reserved1` 2, `reserved2` 4, `inline_extents` 96, then
  `tag[3960]`. `reserved1` and `reserved2` are read and written by nothing.
- **The tag region** has one writer, `sfs_set_tag` (`sfs.c:1860`). It
  `memset`s the whole tag to zero and copies at most `len` bytes; its only
  caller passes 24 (`sfs.c:1933`, the agent-provenance tag). `sfs_mknode`
  (`sfs.c:829`) zeroes the whole block before the first write. So on every
  inode this kernel has ever written, tag bytes 24..3959 are zero.
- **The fd table** releases a description through `fd_free`
  (`kernel/proc/fd.c:48`), which calls `vfs_ofd_put`; the last put frees it
  (`vfs.c:1837`).
- **errno:** `EINTR` 4, `EAGAIN` 11, `EINVAL` 22 exist. `EDEADLK` (35) and
  `ENOLCK` (37) do not.

## 2. P1: file locking

### 2.1 Two lock kinds, kept apart (as Linux does)

| | `flock` (BSD) | `fcntl` record locks (POSIX) |
|---|---|---|
| Range | whole file | byte range `[start, end)`, `end = ∞` allowed |
| Owner | the open file description (`struct vfs_ofd`) | the process (its pid as `getpid` returns it) |
| Shared by | `fork` and `dup` (same description) | every fd of that process on that file |
| Released | `LOCK_UN`, or the description's last close | `F_UNLCK`, **any** close by the owner of any fd on that file (POSIX), or exit |

The two never conflict with each other. Open-file-description record locks
(`F_OFD_SETLK`) are not built (§5.2).

### 2.2 Where the state lives

Locks hang off the DDR-1213 P2b inode (`struct vfs_inode`), which exists
exactly while some description has the file open. New fields:

```c
struct vfs_lock {
    uint64_t start, end;        /* end = UINT64_MAX: to end of file  */
    uint8_t  type;              /* VFS_LK_SH or VFS_LK_EX            */
    uint8_t  kind;              /* VFS_LK_FLOCK or VFS_LK_POSIX      */
    int      pid;               /* POSIX owner (0 for flock)         */
    struct vfs_ofd *ofd;        /* flock owner (0 for POSIX)         */
    struct vfs_lock *next;
};
/* in struct vfs_inode: */
    struct vfs_lock *locks;     /* under lk_lock                      */
    spinlock_t       lk_lock;
    struct wq        lk_wait;   /* sleepers on this inode's locks     */
```

- `kmalloc` does not zero: the insert path that creates a `vfs_inode` sets
  `locks = 0`, initialises `lk_lock` and `lk_wait` explicitly.
- `lk_lock` is a leaf lock: nothing else is taken while it is held, and it is
  never taken under `g_ino_lk` or `g_pc_lk`.
- A file with no inode (a private handle, keyed 0) cannot be locked:
  `-EINVAL`. Every fd opened through `sys_open` has one since P2b.
- Only `FD_VFS` fds lock. Pipes, sockets, shared memory and the console
  return `-EINVAL` (Linux allows `flock` on some of these; recorded in §5.2).

### 2.3 Calls

Two new syscalls. NSI numbers follow P5's `SYS_LINK` 132; they are checked
against `kernel/syscall/syscall.h` when the code is written.

- `SYS_FLOCK` 133: `(fd, op)`. `op` is `LOCK_SH` 1, `LOCK_EX` 2 or `LOCK_UN`
  8, optionally `| LOCK_NB` 4. Converting a held lock (SH to EX or back) is
  done by removing the old one and asking again, as Linux does, so a
  conversion can lose the lock to a waiter.
- `SYS_FCNTL` 134: `(fd, cmd, arg)`. This DDR builds only `F_GETLK` 5,
  `F_SETLK` 6 and `F_SETLKW` 7, with `struct flock` in the x86_64 Linux
  layout (`l_type`, `l_whence`, `l_start`, `l_len`, `l_pid`), so musl's
  structure is used unchanged. Any other `cmd` returns `-EINVAL`; later
  `fcntl` commands extend this syscall rather than taking a new number.
  `l_whence` is `SEEK_SET`, `SEEK_CUR` (the description's offset) or
  `SEEK_END` (the file's size); a negative `l_len` locks backwards, as POSIX
  says. A range that ends before 0 or overflows returns `-EINVAL`.
- A read lock needs the fd open for reading and a write lock needs it open
  for writing (`-EBADF` otherwise), from the fd's access mode (DDR-1182).

Whether musl's `flock()` and `fcntl()` reach these numbers is checked when the
code is written; if they do not, the probe calls the syscalls directly and
the libc mapping is recorded as a follow-up.

### 2.4 Rules

- **Conflict:** two locks conflict when they are of the same kind, belong to
  different owners, overlap, and at least one is exclusive.
- **POSIX set:** a new range from the same owner replaces what it overlaps:
  same-type neighbours merge, a lock inside a larger one of another type
  splits it into up to three pieces. Unlocking a middle part splits too.
- **Non-blocking:** `LOCK_NB` and `F_SETLK` return `-EAGAIN` on conflict
  (`EWOULDBLOCK` is the same value).
- **Blocking:** `flock` without `LOCK_NB` and `F_SETLKW` sleep on `lk_wait`
  and recheck when woken. Every removal wakes all sleepers on that inode
  (simple; the waiter count per inode is small).
- **Signals:** a blocked waiter woken by a signal with a handler returns
  `-EINTR`, under DDR-1174's rules (no restart).
- **Deadlock (`F_SETLKW` only):** before sleeping, the caller walks the chain
  "the owner I would wait for is itself waiting for a lock held by …" across
  all inodes. If it reaches the caller's own pid, it returns `-EDEADLK`. The
  walk is bounded at 16 steps; at the bound it sleeps (no false `-EDEADLK`).
  (Superseded by P1.9.2: the walk visits every owner and every waiter, with
  no step bound.)
  A global "pid P waits for lock L" table of 64 entries holds the edges.
  `flock` gets no deadlock detection (Linux has none either).
- **Release:**
  - `vfs_ofd_put`'s last drop removes every flock lock owned by that
    description before freeing it.
  - `sys_close`, `dup2` replacing an fd, and exit (each through `fd_free`)
    remove every POSIX lock the closing process holds on that file, for any
    fd: this is the POSIX close rule, unpopular but standard. The exit of
    a thread made by `SYS_THREAD_CREATE` does not: those locks belong to the
    process, which is still running (P1.1 item 3; Codex on #201, 4928868916).
  - The inode's last put finds no locks left by construction; an
    `assert`-style kernel message (`[vfs] locks left on free`) reports any.
    Unmount does not retire records on a detached inode: they end at that
    inode's last put (§5.1, P1.10.4).
- **Limits:** at most 256 lock records system-wide and 32 POSIX records per
  process. Above that, `-ENOLCK`. This bounds the kernel memory a process can
  pin. (P1.10.3: flock records are one per open description. `FD_MAX` (64)
  bounds each thread's descriptor table, not the process: `SYS_THREAD_CREATE`
  copies the table, so a process can hold more than 64 flock records, and only
  the 256-record pool bounds the total.)
- **`F_GETLK`:** returns the first conflicting lock, with `l_pid` the owner,
  or `l_type = F_UNLCK` if none.

Locks are advisory: `read` and `write` do not check them. Mandatory locking
is not built (Linux removed it in 5.15).

### 2.5 P1 gate: `smoke-vfs` arms FL1 to FL12

Arms go into `user/vfstest.c`, on SFS (and FL1 also on FAT32, to show locks
are filesystem-independent). Each arm prints one `PRADYOS_VFS_FL<n>` line;
the Makefile's `VFS_SENT` list requires the exact expected line.

| Arm | What it shows | Expected line |
|---|---|---|
| FL1 | parent `LOCK_EX`; a child's own open gets `-EAGAIN` for `LOCK_EX\|LOCK_NB` and `LOCK_SH\|LOCK_NB`; after the parent's `LOCK_UN` the child gets it | `FL1 ex=-11 sh=-11 after=0` |
| FL2 | two descriptions both take `LOCK_SH`; a third's `LOCK_EX\|LOCK_NB` fails | `FL2 sh1=0 sh2=0 ex=-11` |
| FL3 | `dup` shares the lock: `LOCK_UN` through the dup releases what the original took | `FL3 un=0 other=0` |
| FL4 | the description's last close releases its flock lock | `FL4 other=0` |
| FL5 | a blocked `LOCK_EX` wakes when the holder unlocks, within 2 s | `FL5 woke=1` |
| FL6 | `F_SETLK` write `[0,100)`; a child's `[50,60)` gets `-EAGAIN`, `[100,200)` succeeds; `F_GETLK` on `[50,60)` reports the parent's pid, start 0, length 100 | `FL6 mid=-11 tail=0 gl=1` |
| FL7 | POSIX close rule: the parent opens the file a second time and closes that fd; its lock taken through the first fd is gone | `FL7 child=0` |
| FL8 | unlock `[40,60)` inside `[0,100)`: the child gets `[45,55)` but not `[10,20)` or `[70,80)` | `FL8 hole=0 left=-11 right=-11` |
| FL9 | A holds r1 and waits for r2; B holds r2 and asks `F_SETLKW` for r1: B gets `-EDEADLK` | `FL9 dl=-35` |
| FL10 | a child takes a POSIX lock and exits without unlocking; the parent then gets it | `FL10 after=0` |
| FL11 | a blocked `F_SETLKW` returns `-EINTR` when a handled signal arrives | `FL11 r=-4` |
| FL12 | flock and fcntl locks do not conflict: `LOCK_EX` and a POSIX write lock on the whole file both succeed from different processes | `FL12 fl=0 px=0` |

Vacuity check, on the unfixed tree: every arm calls a syscall that does not
exist, so each prints a negative `-ENOSYS`-style value and fails its line. No
arm can pass without the code.

### 2.6 P1 mutants (each must be red in CI on its own arm)

| Mutant | Change | Arm that must go red |
|---|---|---|
| V18 | the conflict test ignores the type: shared locks conflict too | FL2 (`sh2=-11`) |
| V19 | `vfs_ofd_put` does not drop flock locks | FL4 |
| V20 | close does not apply the POSIX close rule | FL7 |
| V21 | unlocking a middle part removes the whole lock (no split) | FL8 (`left=0`) |
| V22 | no deadlock walk | FL9 (the 3 s `cwait` bound fires: `dl=-99`) |
| V23 | exit does not release POSIX locks | FL10 (`after=-11`); also FL9 (`b=-99`): the child that gets `-EDEADLK` exits holding its first range, and the other child waits for that exit to release it |
| V24 | the waiter does not recheck on a signal | FL11 (the 3 s `cwait` bound fires: `r=-99`) |

Every arm that could hang (FL5, FL9, FL11, FL13) waits for its children with a
bounded `cwait` (2 to 4 s): on timeout it sends `SIGKILL`, reaps the child and
returns -99, so a mutant turns the arm red instead of stalling the gate. There
is no `alarm`; an earlier draft of this table said there was (corrected
2026-12-15, before any P1 code was pushed).

## 3. P2: owner and mode on disk

### 3.1 SFS layout (compatible extension, no version bump)

| Field | Where | Old image reads | Written |
|---|---|---|---|
| mode | `reserved1` (16 bits): bits 0..11 the permission bits (`rwxrwxrwx`, setuid, setgid, sticky); bit 15 `SFS_MODE_SET` | 0: no `SFS_MODE_SET`, so the default (0644 file, 0755 directory) | on create, with `SFS_MODE_SET`; by `fchmod` |
| uid | the last 4 bytes of the old tag region (block offset 4092) | 0 (§1: those bytes are zero on every inode written) | 0 on create; nothing else writes it in C2.2 |
| gid | `reserved2` (32 bits) | 0 | 0 on create |

- The struct becomes `... uint16_t mode; uint32_t gid; ... uint8_t
  tag[3956]; uint32_t uid;`, still exactly one block, with
  `_Static_assert`s on `sizeof` (4096) and on `offsetof(uid)` (4092). The tag
  shrinks from 3960 to 3956 bytes.
- The tag API's maximum length drops from 3960 to 3956. Its one caller writes
  24 bytes, so nothing changes for it; a request over the maximum returns -1,
  as it does today.
- Why the tag's tail and not a version bump: uid and gid each need 32 bits
  (C3.2 plans user namespaces, which map 32-bit ids), and only 48 spare bits
  exist outside the tag. §1 proves the tail is zero on every inode this
  kernel wrote, so an old image reads uid 0, which is the operator's rule. The
  host tool `tools/mkfs_sfs/mkfs_sfs.c` also zeroes every block before it
  fills an inode (`memset(blk, 0, sizeof blk)` at lines 94, 118, 277), so
  images it builds read uid 0 too. An image written by a tool outside this
  tree could differ.
- P5's link count stays in `reserved0`. This is the one on-disk change for
  owner and mode: enforcement in C3.1 reads these fields as they are.

### 3.2 Other filesystems

- **FAT32** has no owner or mode. It reports uid 0, gid 0 and 0755 for a
  directory, 0644 for a file, 0444 if the read-only attribute is set.
  `fchmod` returns `-EPERM`.
- **ext4** is read-only (DDR-1213). It reports the inode's own `i_mode`,
  `i_uid` and `i_gid` (low and high halves). `fchmod` returns `-EROFS`.

### 3.3 Calls

- A new filesystem op `getattr(ctx, file, *mode, *uid, *gid)` and
  `setmode(ctx, file, mode)`, at the end of `vfs_fs_ops`; a filesystem
  without them reports the defaults and refuses `setmode` with `-EPERM`.
- `sys_fstat` fills `st_mode` (type bits plus the stored permission bits),
  `st_uid` and `st_gid` from `getattr`.
- `SYS_FCHMOD` 135: `(fd, mode)`, permission bits only (`mode & 07777`).
  It needs the fd's file capability for writing; it does not check an owner,
  since there are no accounts yet (C3.1 adds that check). `chown` is not
  built: with only uid 0 there is nothing to change to.

### 3.4 P2 gate: `smoke-vfs` arms W1 to W5

| Arm | What it shows | Expected line |
|---|---|---|
| W1 | a new SFS file reports `S_IFREG\|0644`, uid 0, gid 0 | `W1 mode=0100644 uid=0 gid=0` |
| W2 | `fchmod(fd, 0600)`, close every fd (the inode leaves the table), open again: 0600, read from disk | `W2 r=0 mode=0100600` |
| W3 | a file from the prebuilt SFS image (written with `reserved1 = 0`) reports 0644 | `W3 mode=0100644` |
| W4 | FAT32: `fchmod` is `-EPERM` and the mode is unchanged | `W4 r=-1 mode=0100644` |
| W5 | ext4: `fchmod` is `-EROFS` | `W5 r=-30` |

Vacuity check: W1 and W3 would pass with a hard-coded 0644, so neither proves
storage alone. W2 is the storage arm: on the unfixed tree `fchmod` does not
exist and the reopened mode is 0644. W3 proves the old-image default only
together with mutant V26.

### 3.5 P2 mutants

| Mutant | Change | Arm that must go red |
|---|---|---|
| V25 | `setmode` updates the in-memory inode only, never the disk block | W2 (`mode=0100644`) |
| V26 | the reader ignores `SFS_MODE_SET` and returns the raw field | W3 (`mode=0100000`) |
| V27 | FAT32 `setmode` reports success | W4 (`r=0`) |

**Not gated:** the stored uid and gid. Both are 0 on every path in C2.2 and
nothing can set another value, so no arm can tell a correct store from a
hard-coded 0. The `_Static_assert`s pin the layout; C3.1's `chown` gate will
be the first to exercise them.

## 4. Order and size

- P1 (locking) and P2 (owner and mode) are separate PRs, P1 first, after
  DDR-1213 P5 merges (P2 needs P5's `reserved0` to be settled, and both add
  syscalls after 132).
- Each PR runs the hygiene checks, `smoke-shell`, `smoke-vfs`, `smoke-fs`
  and `smoke-pagecache` locally, then CI, then its mutants in CI, at most 3
  runs at a time.
- Size: the kernel has about 167 KB of headroom in the binding `LOCKDEP=1`
  build since DDR-1215 P1. P1 is estimated at 3 to 5 KB of `.text`, P2 at
  under 1 KB. The CI size line is recorded in each PR.

## 5. Limits and follow-ups

### 5.1 Recorded limits

- No permission check of any kind reads the new fields until C3.1.
- Locks are advisory. A process that ignores them can still read and write.
- Lock waiters are woken all at once; a busy file with many waiters causes a
  thundering herd. Acceptable at this scale; not measured.
- Unmount does not retire lock records on a detached inode; they end at that
  inode's last put. Until then, holders of that detached inode can still take
  new locks on it and waiters on it can still be granted, because the lock
  table keys on the in-memory inode, not on mount liveness (P1.10.4).
- Flock records are not counted per process: `FD_MAX` (64) bounds one
  thread's descriptor table, threads copy it, and only the 256-record pool
  bounds the total. Only POSIX records count against the 32 (P1.10.3).

### 5.2 Not built

- `F_OFD_SETLK` and friends, lock leases (`F_SETLEASE`) and `F_GETLK64`
  variants beyond the one 64-bit layout.
- `flock` on pipes, sockets and shared memory (`-EINVAL` here; Linux allows
  some of these).
- `chown`, `fchown`, `chmod` by path (libc's `chmod` can open and `fchmod`
  once the mapping is checked).

### 5.3 ACLs

The checklist names ACLs. The operator's answer puts enforcement after C3.1
and asks for one on-disk change for owner and mode only. An ACL needs
variable-length storage per inode (a list of entries), which the spare
fields cannot hold. Storing ACLs would therefore need either the tag region
or a new on-disk structure. That is a format decision beyond 7724035606, so
it goes to the operator with C3.1 rather than being decided here.

## 6. Question for the operator (does not block P1)

- **ACL storage (§5.3):** decide with C3.1 whether ACLs get a new on-disk
  structure (and whether that is the version bump to take), or whether V1
  ships with owner, group and mode bits only.

QEMU (TCG) only; not verified on real hardware.

## P1.1 How P1 is built (design before code, Dec 15)

Reading the code for P1 changed four details of §2.2 to §2.4.

1. **One global table, not a list per inode.** Lock records live in a static
   pool of 256 `struct vfs_lock` entries in `vfs.c`, each naming its inode,
   under one spinlock `g_lk_lk`. The deadlock walk (§2.4) crosses inodes
   anyway, and a static pool needs no `kmalloc` (no `-ENOMEM` path, and no
   field initialiser in `struct vfs_inode`). Waiters are a second static
   table of 64 entries. The pool is the system-wide limit of §2.4
   (`-ENOLCK` when full); the per-process limit of 32 stays.
2. **Waking.** A waiter fills a waiter slot and sleeps with
   `sched_block_timeout(&g_lk_lk, &slot.done, 10)`, as `sys_nanosleep` does
   (`sys_proc.c:311`), with `fx_lock` set to `g_lk_lk` so `sig_raise` wakes
   it for a signal. Every removal or change sets `done` and calls
   `sched_unblock` for every waiter. The 10-tick timeout is a backstop: the
   waiter rechecks its signal state and its conflict at least every 100 ms.
   `g_lk_lk` is static, which `sched_block_timeout` requires
   (`sched_check_static_lock`). It is a leaf lock.
3. **Threads.** The POSIX owner is the thread group id (`tgid`, what
   `getpid` returns). Threads get a copy of the fd table at creation
   (`sched.c:2024`). So:
   - an explicit `close`, a `dup2` that replaces an fd, an exec close and the
     exit of a process's main thread apply the POSIX close rule for that
     `tgid`;
   - the exit of a thread made by `SYS_THREAD_CREATE` (`is_thread`) drops its
     copied fds **without** releasing the process's POSIX locks: those
     belong to the process, which is still running.
4. **A safety net at the inode's last put.** When `vfs_inode_put` drops the
   last reference, every lock record still naming that inode is removed and
   the waiters are woken. By the rules above none should remain (a lock is
   taken through an open fd, and closing the process's last fd on the file
   removes its POSIX locks), but a thread that locked through its own fd and
   then exited could leave one. Removing it there keeps a lock record from
   naming freed memory.

**P1.2 (Dec 15): an arm for the thread rule.** P1.1 item 3's thread rule had
no arm: V20 targets FL7 (an explicit close) and V23 targets FL10 (a process
exit). A thread's exit is a third path through `fd_free`, so it gets its own.
- **FL13:** the process takes a POSIX write lock on `[0,100)`, then creates a
  thread with `SYS_THREAD_CREATE` (as `memtest.c` does). The thread's copy
  of the fd table holds the locked fd (`sched.c:2024`); it exits at once
  with `SYS_THREAD_EXIT`, and its exit drops that copy.
  - The parent waits for the thread's `clear_tid` word to become 0
    (`thr=0`), then forks a child.
  - The child asks `F_SETLK` on `[0,10)` every 50 ms for 2 s; every try
    must get `-EAGAIN`. [Certain, from the code] a thread's fds are dropped
    in `sched_free_tcb`, when it is reaped, which is after `clear_tid` is
    written (`sched.c:3803`), so one try right after `clear_tid` could pass
    under V24b. The 2 s of tries cover the reap.
  - Expected line `PRADYOS_VFS_FL13 child=-11 thr=0`.
- **Mutant V24b:** the exit loop releases POSIX locks for every thread
  (`fd_free_ex(t, i, 1)`). Target FL13 (`child=0`); FL10 stays green.
- Vacuity: on the unfixed tree the lock call does not exist, so FL13 fails.
  On the P1 code with V24b, the thread's exit drops its copied fd under the
  close rule and removes the process's lock, so the child gets it.

Everything else in §2 stands: the calls and numbers of §2.3, the conflict,
split and merge rules, `-EAGAIN`, `-EINTR`, `-EDEADLK`, the arms FL1 to FL12
and the mutants V18 to V24.

## P1.3 Locks end at exit, not at reap (CodeRabbit on #201, Dec 15)

CodeRabbit's review of `5a7f4bb` found four faults in P1.1 and P1.2. All
four are real; each is traced here against the code on `c22-lock`.

1. **A zombie keeps its locks** (4929787801). Every fd is dropped in
   `sched_free_tcb` (`sched.c:2275`), which runs when the thread is reaped.
   The reaper frees only a zombie whose parent is dead (`sched.c:4087`), so
   a child that exits while its parent lives keeps its POSIX locks, and the
   descriptions behind its flock locks, until the parent calls `wait4`.
   Another process blocks on them meanwhile. FL10 cannot see this: its
   parent reaps the child before it tries the lock.
2. **A worker's exit can drop the process's lock** (4929787845). A thread
   made by `SYS_THREAD_CREATE` has its own fd table (a copy made at
   creation). If it opens a file, locks it and exits, its fd drop is the
   description's last put and then the inode's last put, and the safety net
   of P1.1 item 4 removes the lock while the process still runs.
3. **A worker's lock outlives the process** (4929787819). The close rule
   applies only to the fds of the thread that exits. A lock taken through a
   worker's own fd on a file the leader never opened is found by no close
   at process exit; it ends only when the inode does.
4. **FL13 depends on reap timing** (4929787861). A thread has
   `parent_pid = 0` (`sched.c:2012`), so it is freed by the reaper on a
   later pass after a grace period (`sched_reap_deferred`), with no bound in
   the code. "The 2 s of tries cover the reap" has nothing behind it: if the
   reap comes later, V24b passes FL13.

**The change.** Fds are dropped at exit, by the exiting thread, and POSIX
locks are released when the process ends, whichever thread ends it.
- **Fds close at exit.** `sched_exit_common` drops every fd of the exiting
  thread's table, in its own context, after `vfs_ofd_exit_release` and
  before the `clear_tid` write and the zombie state. It is the same call
  `close` makes, with no POSIX close rule (`fd_free_ex(t, i, 0)`).
  `sched_free_tcb` keeps its loop, which then finds empty slots. The exit
  path can do filesystem work: the rollback replay already does
  (`aether_rb_replay`). No mount lock is held there: SIGKILL is honoured in
  `mnt_lock`'s acquire loop only, and a description lock is released just
  before (DDR-1213 P1.3).
- **Process locks end with the process.** When the last thread of the
  process exits (`last` in `sched_exit_common`), every POSIX record owned by
  its `tgid` is removed and the waiters are woken (`vfs_lock_exit(tgid)`).
  This is the only POSIX release at exit; the leader's exit no longer applies
  the close rule, because the process may still run (a leader can end with
  `SYS_THREAD_EXIT`).
- **A POSIX record holds an inode reference.** Each record takes one
  reference on its inode and gives it back when it is removed, so no fd drop
  can make the inode's last put while the process holds a lock on it. The
  references are taken and dropped outside `g_lk_lk` (which stays a leaf):
  the caller of `F_SETLK`/`F_SETLKW` holds the description, so it holds the
  inode, and the count of the process's records on that inode before and
  after the call fixes how many references to take or drop. The close rule
  drops its references after the lock is released, before the description's
  own put. The exit release gathers up to `VFS_LK_PER_PROC` (32) inodes and
  puts them after the lock is released; that put may be the last one.
- The safety net of P1.1 item 4 can no longer find a POSIX record (each
  holds the inode) nor a flock record (removed at the description's last
  put, before the inode put). It stays, as a net.

**Pipes change too.** Every fd kind now closes at exit: a pipe's reader sees
EOF when the writer exits, not when the writer is reaped. That is what
POSIX requires; nothing in the gates depends on the old timing (to be
confirmed by the full local and CI runs).

**Arms.**
- **FL13 (changed claim):** the thread's fds are dropped before `clear_tid`
  is written, so when the parent sees `thr=0` the drop has happened. The
  child's tries stay as they are; they no longer carry the claim.
- **FL14 (new), item 1:** a child takes a POSIX write lock on `[0,100)` and
  exits. The parent does not call `wait4`: it tries `F_SETLK` on `[0,10)`
  every 50 ms for 2 s and must get 0 (`got=0`), then reaps the child.
  Expected `PRADYOS_VFS_FL14 got=0`. On the P1 code the zombie holds the
  lock (the reaper skips it) and every try gets `-EAGAIN`.
- **FL15 (new), items 2 and 3:** a child process C creates a thread W. W
  opens a separate file `FL15.LCK`, takes a POSIX write lock on `[0,10)` and
  exits; C waits for `thr=0`, writes a byte on a pipe to the parent and
  waits on a second pipe. The parent opens the file and tries `F_SETLK` on
  `[0,10)`: `held` must be `-EAGAIN` (C's lock survives W's exit). The
  parent then lets C exit, reaps it, and tries again: `after` must be 0 (the
  lock ended with C). Expected `PRADYOS_VFS_FL15 held=-11 after=0`.

**Mutants** (FL13's target stays V24b).
- **V23 (changed):** `vfs_lock_exit` is not called. Target FL10
  (`after=-11`); also FL15 (`after=-11`), FL14 (`got=-11`) and FL9 as in §2.6.
- **V24b (changed):** the exit drop applies the close rule for every thread
  (`fd_free_ex(t, i, 1)`). Target FL13 (`child=0`).
- **V24c (new):** `vfs_lock_exit` runs from `sched_free_tcb`, at reap,
  instead of at exit. Target FL14 (`got=-11`); FL10 and FL15 stay green
  (both reap before they try).
- **V24d (new):** a POSIX record takes no inode reference. Target FL15
  (`held=0`): W's exit is the inode's last put, and the safety net removes
  C's lock.

**Vacuity**, each arm on the tree its mutant makes: under V24c the zombie
keeps the lock, so FL14's tries all fail; under V24d W's fd drop precedes
`thr=0` and is the last put, so C's lock is gone before the parent tries;
under V24b the drop precedes `thr=0`, so the child's first try succeeds; under
V23 nothing releases the dead process's records. None of these depends on
the reaper's timing.

**Not gated:** the 32-inode bound of the exit release (a process cannot hold
more than `VFS_LK_PER_PROC` records); a waiter in `F_SETLKW` killed while it
sleeps (it sleeps in `sched_block_timeout`, which calls `schedule`, not
`yield`, so SIGKILL does not end it there: `lk_wait` returns `-EINTR`,
frees its slot, and the thread exits on its way out; unchanged).

## P1.4 The SFS probe outlives DDR-967's wait (local smoke-vfs, Dec 15)

**Failing artefact.** Two local `smoke-vfs` boots, one on the P1.3 code and
one on the P2 code, failed the same way: `PRADYOS_VFS_FL13 child=-11 thr=0`,
then `VFSTEST FAIL: FL open -2` at the next create (FL14 on the P1.3 tree, W1
on the P2 tree). Both serial logs show, between FL12 and FL13:

    [sfs] DDR-967 wait expired; umounting with a probe still live

followed by the destructive SFS self-tests (`txnfree`, `cowlist crash`,
`cowlist replay`, `cowlist commit`), each mounting and unmounting the same
volume. A third boot of the same P2 code with only diagnostic prints added
passed: the boot thread's self-tests started after the probe had finished.

**Mechanism.** `fs_test_thread` (`kernel/main.c`, the DDR-967 block) waits for
the SFS-rooted probes in `smnt_pid[]` with a fixed bound of `g_ticks + 400`
(4 s at 100 Hz), then falls through, unmounts the volume and reformats it.
The vfs probe's SFS run is one of those probes. Each P1 arm adds time to it:
FL13's child makes 40 tries 50 ms apart and expects all of them to fail, so it
always spends 2 s; FL5, FL9, FL14 and FL15 wait on purpose too. With FL1–FL12
the run fit inside 4 s; with FL13 and later it does not, so whether a create
after FL13 finds the volume depends on scheduling. `sys_open` reports any
create failure as `-ENOENT`, which is the `-2`.

**Change.** Raise the bound to `g_ticks + 2000` (20 s). Nothing else in the
wait changes: it still waits by pid, and still falls through on expiry, so a
hung probe still cannot wedge the boot (DDR-967 §3); it only delays the
self-tests by at most 16 s more. No arm, sentinel or mutant changes, and no
arm is shortened: shortening FL13's tries would make it blind to a lock
released late by the reaper, which is what it exists to catch.

**Why 20 s.** The P1 and P2 arms add about 3 s of deliberate waiting on top
of a run that already came within the 4 s bound locally; CI's TCG runners are
slower than local ones. 20 s leaves several times that margin, and every
smoke boot has a 180 s timeout.

**Evidence plan.** The expiry line must be absent from `smoke-vfs` on the
lock PR's head in CI, and the gate must pass there. Not gated: no gate fails
if the wait expires again; a later arm that pushes the run past 20 s would
show up as this same `FL open -2` signature, and this section names it.

## P1.5 Exit runs once; a record's reference comes first (CodeRabbit on #201, Dec 17)

Two findings on P1.3 (review 6383823395 on `047a9c0`). Both hold against
the code on `de3e30b`.

**1. The exit drop can run twice (4956190277).** `yield()` honours a
pending SIGKILL for a user thread by calling `sched_exit(-1)`
(`kernel/proc/sched.c`, the DDR-1090 block). Nothing marks a thread as
already exiting, so a yield inside `sched_exit_common` starts a second
exit on top of the first. P1.3's fd drop reaches `mnt_lock`, which spins
on `yield()`; a sibling's group exit raises SIGKILL on every thread
(`sig_raise(t, SIGKILL, ...)` in `sched_exit_common`), so an exiting
thread can have it pending. The nested exit then walks the fd table
again. `fd_free` clears the slot only after `vfs_ofd_put`, so the
description being put is put a second time: one extra put on a
description shared through `fd_clone` can free it under another
process. The outer frame never resumes, so its put is also lost.
P1.3 claimed "no mount lock is held there"; that is true and beside the
point: the hazard is the wait, not a held lock. The same re-entry exists
today for any yield on the exit path (`aether_rb_replay` does vfs work);
P1.3 would add many more.

**Change.** A thread enters exit once.
- New `struct tcb` field `exiting` (`uint8_t`), set to 1 at the start of
  `sched_exit_common`, right after the PID 1 check, before any work that
  can yield. `kmalloc` does not zero: `sched_create_state` sets it to 0.
- `yield()` honours SIGKILL only when `!current_thread->exiting`. An
  exiting thread already does what SIGKILL asks; every wait on the exit
  path now finishes, and the exit runs to its end in one frame.
- As a second guard, the exit drop clears each fd slot before it puts
  the description (take the pointer, store NULL, then put), so even a
  path not covered above can never see a slot twice.
- A wait on `mnt_lock` during exit is now not cut short by a kill. It is
  bounded by the holder, exactly as `close` is; the DDR-994 stall report
  still names it if it is not.

**2. A record must hold its reference before anyone can see it
(4956190283).** P1.3 has `F_SETLK`/`F_SETLKW` take the inode references
for new records after `g_lk_lk` is released. Between the insert and that
take, another thread of the same process can close a different
description of the same inode: the close rule removes the new record
and drops one reference for it, then that description's put drops its
own. With two references to start with (the two descriptions), the
count reaches 0 while the setter's description still names the inode.

**Change.** Take first, give back after.
- Before taking `g_lk_lk`, the setter takes 2 references on the inode.
  It may: it holds the description, so it holds the inode. 2 is the most
  one call can add: a lock of a different type in the middle of one
  record leaves three records where there was one.
- Under `g_lk_lk`, in the same critical section as the insert, it counts
  the process's records on that inode before and after (`d = after -
  before`, from -32 to 2).
- After releasing `g_lk_lk` it puts `2 - d` references. Every record it
  published was covered before it was visible, and every record it
  removed had its own reference; a concurrent close can only remove
  records whose references already exist. `g_lk_lk` stays a leaf; no
  reference is taken or put under it.
- The close rule and the exit release are unchanged: they count what
  they remove under the lock and put that many after.

**Gates.** Neither change is gated, and both are recorded so here.
- Finding 1 needs a SIGKILL to arrive while the exiting thread waits on
  `mnt_lock` with another holder in place. No smoke arm can place that
  wait. A mutant that ignores `exiting` in `yield()` would pass every
  arm; it is not run, because a mutant no gate can see proves nothing.
- Finding 2 needs a close on one CPU between two instructions of an
  `F_SETLK` on another. Same reason, same label.
- The existing arms must stay green on the changed code (FL1 to FL15,
  and every gate on the full CI run), which shows the changes break
  nothing; it does not show they fix anything. Both are labelled
  "not verified" until a gate can reach them.

## P1.6 The rebuild (design before code, Dec 17)

The P1 code written Dec 15 (FL1 to FL15 with P1.3 and P1.4) was never
pushed and was lost in a container change (SESSION_HANDOFF, Dec 17). It is
rebuilt from §2 and P1.1 to P1.5, on `c22-p5` (DDR-1213 P5's `SYS_LINK` 132
is the number before ours). Details the earlier sections leave open:

- **Numbers.** `SYS_FLOCK` 133 and `SYS_FCNTL` 134 are free on `c22-p5`
  (`kernel/syscall/syscall.h`); `EDEADLK` 35 and `ENOLCK` 37 are free in
  `errno.h`.
- **FL1 on FAT32 prints its own label**, `PRADYOS_VFS_FL1F`, with the same
  values. With one label the `VFS_SENT` pattern is met by either run, so the
  FAT32 run could fail unseen.
- **Where the code is.** The pool, the waiters, the deadlock walk and the
  release paths are in `vfs.c` (P1.1 item 1); `fd_free_ex(t, fd, posix)` in
  `fd.c` carries the close rule and clears the slot before it releases
  anything (P1.5); `fd_free` is `fd_free_ex(.., 1)` (close, `dup2`, exec);
  the exit drop and `sched_free_tcb` pass 0 (P1.3).
- **Copy-on-write.** A page present at a fork is copy-on-write, and the
  kernel's copyout into one can fail (DDR-1213 P2b.1). Every buffer the arms
  hand to a syscall that writes it (pipe reads, `F_GETLK`, `wait4` status,
  `clear_tid`) is written by the probe first.
- **libc.** musl's `flock()` and `fcntl()` are not checked to reach 133 and
  134; the probe calls the syscalls directly. Follow-up, as §2.3 allows.
- **The probe has no writable statics.** `vfstest.elf` is one `R E` load
  segment that also holds `.lbss` (`-mcmodel=large`), so a store to a static
  faults (first rebuild boot: user #PF `err=7` at the store to FL13's
  `clear_tid` word). FL13 and FL15 put the thread's `clear_tid` word in the
  first word of its own anonymous mapping, below the stack it grows down from.

Arms, sentinels and mutants are those of §2.5, §2.6, P1.2 and P1.3 (FL1 to
FL15; V18 to V24, V24b to V24d), plus FL1F, which has no mutant of its own:
V18 to V24 act on both runs alike.

## P1.7 The safety net hid V19 (local mutant screen, Dec 17)

The local screen of V19 (`vfs_ofd_put` drops no flock lock) passed
`smoke-vfs`: FL4 printed `other=0` as on the fixed tree. Mechanism, from the
code: FL4 closes its only descriptor, so the description's last put is also
the inode's last put, and `lk_inode_gone` (P1.1 item 4) removes the record
V19 left. The re-open makes a fresh inode with no records. The serial log
of that boot was overwritten, so the `[vfs] locks left on free` line it
should have printed is inferred, not seen.

Two changes, both tightening:

1. **FL4 holds the inode.** Before the locked descriptor is closed, the arm
   opens `/FL4.TXT` a second time (its own description, no lock) and keeps
   that open until the end. The locked description's last put is then not
   the inode's, so only `vfs_ofd_put` can remove the record. Expected line
   unchanged: `PRADYOS_VFS_FL4 other=0`. Under V19 the record stays:
   `other=-11`.
2. **`smoke-vfs` forbids `[vfs] locks left on free`.** P1.3 says nothing
   remains on an inode at its last put on a correct tree; the safety net is
   for a bug. With the line forbidden, any mutant whose leaked record the net
   would clean up (V19, V20, V23, V24c, V24d) fails the gate even where its
   own arm would not see it. V24d's target (FL15) already depends on the net
   firing, so V24d now also fails on the line.

The other mutants are screened after this change.

**Correction (same day, V19 screened again on `ed12f37`).** With change 1,
V19 failed the gate on the forbidden line, but FL4 itself still printed
`other=0`. A flock record's owner is its description's address, and the
re-open made after the close got a description at the freed one's address
(`kmalloc` reuses it), so the leaked record looked like the opener's own.
FL4 now opens its second description *before* it closes the locked one: the
two addresses differ while both are live, and that second description holds
the inode, so the separate `keep` open goes. Expected line unchanged.

## P1.8 Local mutant screen: V24b's second arm, V24c replaced (Dec 17)

Screened locally on the rebuilt P1 code (QEMU only; CI runs follow on the
final head). Two results differ from P1.3's list:

1. **V24b also turns FL15 red** (`held=0`), besides its target FL13
   (`child=0`). Mechanism, from the code: under V24b thread W's exit applies
   the close rule to W's copy of the descriptor, and the close rule drops
   every POSIX record the process holds on that inode, so C's lock is gone
   before the parent's first try. P1.3 predicted FL15 green under V24b. The
   extra red is a second arm for the same bug, not a vacuity: FL13 still goes
   red on its own.
2. **V24c was not the mutant P1.3 describes.** As built, it released locks
   from `sched_free_tcb` at the reap of *any* user thread, so a thread's reap
   dropped its live process's records and FL13 and FL15 went red with FL14.
   It is replaced by **V24c2**: the release runs at the reap of the process's
   main thread only (`t->is_user && !t->is_thread`), and not at the last
   thread's exit. Screened red on FL14 only (`got=-11`), as P1.3 predicts.
   The CI copy is named V24c2; V24c is not run.

The other mutants were red on the arms §2.6, P1.3 and P1.7 name: V18 on FL2,
V19 on FL4 (and the forbidden line), V20 on FL7, V21 on FL8, V22 on FL9, V23
on FL10 (with FL14 and FL15), V24 on FL11, V24d on FL15.

## P1.9 Two Codex findings on #209: the offset base and the full deadlock walk (Dec 17)

Codex reviewed `13c48ca` and raised two P2 findings. Both trace to real paths
in the code; both are fixed here, before the P1 merge.

### P1.9.1 The `SEEK_CUR` and `SEEK_END` base is read under the description lock

- **Path.** `sys_fcntl` (`kernel/syscall/sys_file.c`) computes the base of an
  `l_whence == SEEK_CUR` range from `e->ofd->off` without `vfs_ofd_lock`.
  `read`, `write` and `lseek` update that offset under the lock (DDR-1213
  P1). A second thread sharing the description can move the offset while the
  lock call reads it: a C data race on the shared field.
- **Fix.** Snapshot the base under `vfs_ofd_lock`, exactly as `sys_lseek`
  does (`kernel/syscall/sys_proc.c`), for both `SEEK_CUR` (`off`) and
  `SEEK_END` (`file->size`), and drop the lock before any blocking lock wait.
  The lock is a sleeping `kmutex`; `g_lk_lk` is not held at that point, so
  the order rule of P1.1 is unchanged.
- **Not gated.** On x86-64 the aligned 8-byte load returns either the old or
  the new offset, which a racing `lseek` makes equally valid; no QEMU run can
  tell a locked snapshot from an unlocked one. Recorded as not gated, with
  this reason.

### P1.9.2 The deadlock walk visits every owner, not the first conflict

- **Path (three processes, one file).** H holds `[0,10)`, B holds `[10,20)`,
  A holds `[20,30)`. A asks `F_SETLKW` for `[0,20)` and sleeps (neither H nor
  B waits). B asks `F_SETLKW` for `[20,30)`. The walk in `lk_deadlock`
  (`kernel/fs/vfs/vfs.c`) starts at A, finds A waiting, and follows only the
  *first* record in table order that blocks A's request. When that is H's
  record, H is not waiting, the walk ends with "no cycle", and B sleeps,
  although A waits for B and B waits for A. The cycle stays unreported for as
  long as H holds its range. The first-waiter-only lookup has the same gap for
  a process with two waiting threads.
- **Fix.** §2.4's walk becomes a breadth-first visit of the wait graph under
  `g_lk_lk`:
  - The queue starts with the owner of **every** record that blocks the
    request (not the first).
  - For each owner taken from the queue: if it is the caller, `-EDEADLK`.
    Otherwise every POSIX waiter of that owner not visited yet is marked
    visited, and the owner of every record that blocks that waiter's request
    joins the queue, unless already queued.
  - The queue and the visited marks are static arrays used only under
    `g_lk_lk` (`VFS_LK_MAX` owners, `VFS_LK_WAITERS` marks), not stack.
  - The walk ends when the queue is empty. Each waiter is visited once and each
    owner is queued once, so the work is bounded by 64 waiters times 256
    records. `VFS_LK_DLSTEPS` and §2.4's "16 steps; at the bound it sleeps"
    are retired: nothing is cut short, so there is no bound to fall back on.
  - A cycle found is a real one at that instant (every edge is a live
    record and a live waiter), so there is still no false `-EDEADLK`.
- **Gate: new arm FL16** in `smoke-vfs`, run twice with the lock order
  swapped. Records go in the first free slot (`lk_posix_apply`), so the run
  where H locks before B puts H's record first in table order, and the run
  where B locks first puts B's first. Each run: H, B, A lock as above (the
  parent waits for each child's "locked" byte before the next fork), A asks
  and sleeps (500 ms), then B asks. B's exit status is the result; then H is
  told to exit, A gets its range and exits 0.
  - Sentinel: `PRADYOS_VFS_FL16 dl1=-35 dl2=-35 .`
  - Vacuity check, before writing it: on `13c48ca` the H-first run reports
    `-99` (B sleeps until `cwait` kills it at 3 s), so the arm is red on the
    unfixed tree. The B-first run is `-35` on both trees; it is kept so that
    the arm does not depend on which order the slots happen to give.
- **Mutant V24e:** each step takes only the first blocking record (the old
  walk's choice). Red on FL16 (`dl1=-99`). V22 (no walk at all) also turns
  FL16 red besides FL9.
- **Mutant set rebuilt.** The code under every earlier mutant moved, so
  V18 to V24d are rebuilt on the new head under new branch names
  (`mut/lk8-*`), hunks unchanged, plus V24e. The `mut/lk7-*` runs on
  `1cf9ad8` do not count for the merge.

## P1.10 CodeRabbit on #209: the reference count across a sleep (Dec 17)

CodeRabbit reviewed `b495443` (review 6398144502): one major finding, three
minor, one trivial. Each was checked against the code.

**P1.10.1 (major, fixed): `d` counted another thread's changes.** `lk_set`
counted the process's POSIX records on the inode on entry and again on
return, and `vfs_posix_lock` gave back `2 - d` references. `F_SETLKW` drops
`g_lk_lk` while it sleeps. If another thread of the same process closes a
descriptor of the same file meanwhile, the close rule removes the process's
records on that inode and puts their references itself. On return the
difference then counts those removals as this call's. Path: P holds `[0,10)`
through fd 1; thread A sleeps in `F_SETLKW` on `[20,30)` behind a child's
lock; thread B closes fd 2 of the same file (the record and its reference
go); the child unlocks; A's grant adds one record, `d = 1 - 1 = 0`, and A
puts both references. The new record has none, and P's close of fd 1 later
makes the inode's last put while P's own description still points at it.
The other direction (another thread adds records during the sleep) leaks.

Fix: count immediately before `lk_posix_apply` and immediately after it,
under the same hold of `g_lk_lk`, and set `d` only from that pair. Every path
that applies nothing (`-EAGAIN`, `-EDEADLK`, `-EINTR`, waiter `-ENOLCK`)
leaves `d = 0`.

**Not gated.** The wrong count frees the inode one put early. This kernel
cannot observe that deterministically: KASAN here poisons freed pages, not
`kmalloc` objects, and the freed inode's memory is handed straight back to the
next allocation of that size, so a fresh open can even get the same address.
The fix is correct by construction: both counts sit in one critical section
with the apply between them.

**P1.10.2 (minor, fixed): a flock conversion could leave two modes.** A
flock request removes its description's old record before it may sleep.
Another sharer of the same description (a forked child, another thread) can
install a record during the sleep; the conflict check skips the description's
own records, so the resumed request granted and left both. Fix: the grant
removes any flock record of the same description on that inode first, so a
successful call leaves exactly one. Not gated (a race between sharers of one
description; no arm forces the order).

**P1.10.3 (minor, scope narrowed): flock and the per-process limit.** The
32-record limit is counted on POSIX records, which have an owning process.
A flock record belongs to a description, which can be shared across
processes, so it has no single owner to count against. The limit is narrowed
in §2 to POSIX records. There is at most one flock record per open
description; `FD_MAX` (64) bounds each thread's descriptor table, not the
process (threads copy the table), so only the 256-record pool bounds the total.
(Wording corrected after CodeRabbit 4968406683 on #209.)

**P1.10.4 (minor, recorded): unmount does not retire lock records.** A record
is keyed by the in-memory inode. After an unmount, records on a detached
inode conflict only with other holders of that same detached inode, never
with a file reopened after a remount (a new inode). They end at that inode's
last put. Until then, new grants and waiter wake-ups on the detached inode
still proceed among its holders. Retiring locks at unmount is a follow-up,
recorded in §5.

**P1.10.5 (trivial, unchanged): a pending signal and a granted lock.** If the
conflict clears before a woken waiter rechecks, the lock is granted and the
call returns 0; the signal is delivered on return. POSIX allows a blocked
`F_SETLKW` that acquires the lock to succeed; `-EINTR` is promised only when
the wait is abandoned. Behaviour unchanged.

**Mutants.** P1.10.1 changes the lines V24d targets, so the whole set is
rebuilt on the new head under new branch names (`mut/lk9-*`); the hunks stay
the same. No new mutant: neither fix is gated.

## P2.1 How P2 is built (design before code, Dec 15)

Reading the gates before writing P2 showed two arms of §3.4 that cannot run
as written, and settled the open details.

1. **W3 cannot run in `smoke-vfs`.** That gate's SFS disk is blank
   (`sfs-image` is `dd if=/dev/zero`) and the kernel formats it at boot, so
   after P2 every SFS inode the probe can reach was written with
   `SFS_MODE_SET`. No file "from an old image" exists there. W3 moves into
   the kernel's SFS self-test as arm **W3k**, run by `sfs_selftest_journal`
   (result bit 2048) in the gates that already assert `[sfs] orphan rename
   ok=1` (`smoke-fs`, `smoke-fs-sfs-rw`, `smoke-fs-liveness`):
   - format, write a file, then rewrite its inode block copy-on-write with
     `mode = 0` and `uid` bytes 0, which is what every inode written before
     P2 holds (§1);
   - `getattr` must report 0644, uid 0, gid 0; then `setmode(0600)` and a
     remount must report 0600 with `SFS_MODE_SET` set on disk.
   - Line: `[sfs] oldmode ok=1`. V26 now targets W3k (`ok=0`). Vacuity: on
     the unfixed tree the line does not exist, so each gate's sentinel fails.
2. **W5 needs the ext4 disk.** `boot_test.sh` attaches ext4 only when
   `build/ext4.img` exists, and `smoke-vfs` does not build it, so in a fresh
   CI job W5 would see no `/ext4` mount. `smoke-vfs` gains the `ext4-image`
   prerequisite (as `smoke-fs-ext4` and `smoke-rootmount` have). W5 runs on
   the SFS run through `/ext4/EXT4.TXT`. Nothing else in `smoke-vfs` reads
   `/ext4`, and M1 to M3 use `/sfs` and `/fat` only.
3. **Ops.** `getattr(ctx, f, *mode, *uid, *gid)` (0 or -1; `mode` is the
   permission bits only, `& 07777`) and `setmode(ctx, f, mode)` (0 or a
   negative errno), after `nlink` in `vfs_fs_ops`. `vfs_getattr` and
   `vfs_setmode` take the mount lock as `vfs_nlink` does and use the same
   generation check; a stale handle reports the defaults and `setmode`
   returns `-EIO`.
4. **SFS.**
   - `sfs_inode` becomes `... uint16_t mode; uint32_t gid; ... uint8_t
     tag[3956]; uint32_t uid;` with `_Static_assert`s on the size (4096) and
     `offsetof(uid)` (4092). The host `mkfs_sfs` includes the same header
     and writes neither field, so its images read 0644/0755, uid 0.
   - The one inode writer for new files and directories (`sfs.c` line 857)
     and the format's root inode set `SFS_MODE_SET | 0644` (file) or
     `SFS_MODE_SET | 0755` (directory), uid 0, gid 0.
   - `getattr` reads the inode block through the live root; without
     `SFS_MODE_SET` it reports 0644 (0755 for `SFS_INO_DIR`).
     A snapshot handle (`dirent_clus != 0`) reports the defaults, as
     `sfs_nlink` returns 1 for it; reading the snapshot's own inode is
     not built.
   - `setmode` rewrites the inode block copy-on-write (as `sfs_relink`),
     queues the old block to the free list only after the insert succeeds,
     and commits (one commit). A snapshot handle gets `-EROFS`.
5. **FAT32** reads the entry's attribute byte at `(dirent_clus,
   dirent_off)` for read-only (0444) and directory (0755); `setmode` is
   `-EPERM`. **ext4** reads `i_mode` (offset 0), `i_uid` (2) and `i_gid`
   (24) plus the high halves at offsets 120 and 122 of the inode; `setmode`
   is `-EROFS`.
6. **`SYS_FCHMOD` 135** (`fd, mode`): `-EBADF` for a bad fd or one that is
   not a VFS file; `-EPERM` without `CAP_FS_WRITE` in the fd's capability,
   and while the caller is under a rollback log (DDR-1171; a mode change is
   not recorded there, as `ftruncate` refuses); otherwise
   `vfs_setmode(mode & 07777)`. `sys_fstat` fills `st_mode` as `S_IFREG`
   plus the reported bits, and `st_uid`, `st_gid`.
7. **Arms** W1, W2 and W5 on the SFS run (after FL13); W4 on the FAT32 run
   (after FL1F). Expected lines as §3.4, with W3 replaced by W3k above.
8. **Mutants**: V25 (`sfs_setmode` returns 0 without writing) on W2, and
   also on W3k, whose second half reads the 0600 back after a remount; V26
   (`getattr` returns the raw field, ignoring `SFS_MODE_SET`) on W3k only:
   W1 and W2 read inodes written with `SFS_MODE_SET`; V27 (FAT32 `setmode`
   returns 0) on W4 (`r=0`).

Not gated, as §3.5 says: the stored uid and gid. Also not gated: FAT32's
0444 for a read-only file and 0755 for a directory (no arm opens either),
ext4's reported mode, and the snapshot defaults.

## P2.2 The rebuild (design before code, Dec 17)

The P2 code written Dec 15 was never pushed and was lost in the same
container change as P1 (P1.6). It is rebuilt from §3 and P2.1 on `c22-lock`.
Details P2.1 leaves open or states differently from the tree:

- **Op names.** P5 named its link-count op `links`, not `nlink`; `getattr`
  and `setmode` follow it at the end of `vfs_fs_ops`. `vfs_getattr` and
  `vfs_setmode` take the mount the way `vfs_links` does (`mnt_lock_live`);
  `vfs_links` has no generation check, so neither does this. A mount that
  is gone reports the defaults (`getattr`) or `-EIO` (`setmode`).
- **Number.** `SYS_FCHMOD` 135 is free on `c22-lock` (133 and 134 are P1).
- **FAT32** reads the attribute byte through `ident_entry` (DDR-1213 P3.1)
  at the handle's `(dirent_clus, dirent_off)`. An orphan handle (`gone`) or a
  slot that is free, deleted or no longer this file's reports the defaults
  (0644). `setmode` is `-EPERM` for every handle.
- **SFS `setmode`** writes the inode block copy-on-write as `sfs_set_extra`
  does, then commits once (`sfs_commit`; inside an open transaction the
  commit is the transaction's). `sfs_do_create`'s `memset` is the only
  place a fresh inode is made; every other writer reads the current block
  first, so the mode survives writes, truncates and link-count changes.
- **Arms.** W1 and W2 on the SFS run after FL15 (P1.6 ended there), W4 on
  the FAT32 run after FL1F. W3k is bit 2048 of `sfs_selftest_journal`.
- **W5 runs in VFSTEST3, not the SFS run** (P2.1 item 2 said the SFS run).
  `/ext4` is routed only for paths on the system root (DDR-1213 P4.1), and
  the SFS run is rooted on SFS, so its open of `/ext4/EXT4.TXT` was
  `-ENOENT` (first local boot: `PRADYOS_VFS_W5 r=-1002`, the probe's
  open-failure code). VFSTEST3 is the system-rooted run that already does
  M1 to M3 through `/sfs` and `/fat`; W5 follows `arm_m`.
- **`smoke-vfs` gains `ext4-image`** (P2.1 item 2). Its ext4 disk is attached
  by `boot_test.sh` whenever `build/ext4.img` exists, so a local tree that
  already has the image boots the same disks as CI.

## P2.3 Codex on #212: checked inode reads and the mode write (Dec 18)

Three findings on `03becdc`, all confirmed against the tree:

1. **`sfs_put_mode` read** (P1). `inode_block_of` reads with `rd_block`,
   which discards the device result, and returns the block number either
   way. On a failed read the scratch page is taken as the inode; only `mode`
   is overwritten, so the copy published by the commit loses the file's size
   and extent map. Fix: read with `sfs_inode_chk` (DDR-1213 P5.4). A failed
   read returns `-EIO` (or `-ENOMEM`), no record returns `-EIO`, and nothing
   is allocated or inserted.
2. **`sfs_put_mode` write** (P1). The new block's `wr_block` result was
   dropped, so `bt_insert` and the commit could publish a root naming a block
   that was never written, and queue the old block for reuse. Fix: a failed
   write returns `-EIO` before `bt_insert`. `sfs_setmode` takes
   `root_btree` and `next_free` before the call and restores both on any
   failure, as `sfs_link` does, so no later commit publishes the half-made
   change; the block `alloc_block` took from the free list is leaked
   (bounded: one block per failed `fchmod`).
3. **`sfs_attr` read** (P2). The same unchecked read made `fstat` report
   whatever the scratch page held. Fix: `sfs_inode_chk`; any result other
   than a block returns -1, so `vfs_getattr` falls back to its defaults.

Not gated: nothing in the boot tests makes one SFS block read or write fail
on demand (the same reason as DDR-1213 P5.4). `sfs_set_extra` (P5.1) has the
same unchecked write; it predates this PR and is recorded as a follow-up for
its own change rather than widened into this one.

## P2.4 CodeRabbit on #212: the mount lock, ext4 reads, B+ tree writes (Dec 18)

Review 6402987272 on `d1aaf51`, checked against the tree:

1. **`vfs_getattr` and `vfs_setmode` read `m->fs` before the mount lock**
   (major, confirmed). `vfs_unmount` sets `m->fs = 0` under `mnt_lock`, so an
   unmount between `mnt_get` and the callback check makes the check
   dereference NULL. Fix: take `mnt_lock_live` first, then test the
   callback, unlocking on the unsupported path. Error results are unchanged
   (`getattr` keeps the defaults; `setmode` is `-EPERM` without the op,
   `-EIO` on a dead mount). The same order in `link_r`, `vfs_links`,
   `readdir_r` and `vfs_txn_begin` predates this PR and is a recorded
   follow-up for its own change. Not gated: the window is a few instructions
   wide and no boot test races an unmount against `fstat`.
2. **ext4 `getattr` after a failed read** (minor, confirmed). `e4_read_block`
   discarded the device result and `e4_read_inode` returned 0 for every
   nonzero inode number, so a failed read reported the bytes left in
   `c->inobuf` from another inode. Fix: `e4_read_block` returns the device
   result and `e4_read_inode` returns -1 if either read fails. Its three
   existing callers already test for nonzero and now fail the lookup or read
   instead of using stale bytes. Not gated (no on-demand read fault).
3. **SFS B+ tree node writes are unchecked** (architecture, major). True,
   and older than this PR: DDR-1213 P2a made the publication path (free list,
   journal, superblock) act on the device result and recorded that data and
   B+ tree node writes still do not. `fchmod` is one more caller of
   `bt_insert`, as `link`, `rename` and every create already are. Checking
   every node write means changing `bt_insert` and its CoW helpers for all
   callers, which is its own design, not part of the owner and mode fields.
   Recorded as a follow-up and put to the operator; P2.3's inode-block write
   check stands.
