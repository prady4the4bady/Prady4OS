# DDR-1220: VFS entry points read a mount's driver table only once, and only while it is live

Status: DESIGN (before any code). Follow-up recorded in DDR-1218 §17.7 item 2, raised again by CodeRabbit on #228 (review 6428879861, `rename_r`).
Date: 2026-12-20. QEMU (TCG) only, not verified on real hardware.

Claims are tagged [Certain] (read in the tree at `f0afb44`), [Likely] or [Guessing].

## 1. What exists

- [Certain] `mnt_get(id)` (`kernel/fs/vfs/vfs.c`) returns `&g_mounts[id]` when `used` is set. It takes no lock and no reference.
- [Certain] `mnt_lock_live(m)` (DDR-954) takes the mount lock, then re-checks `used` and `ctx`, and gives up (lock released, 0) when either is clear. `vfs_unmount` clears `ctx`, then `used`, then `fs` (`m->fs = 0`) while holding the same lock.
- [Certain] Fourteen entry points read `m->fs->X` (to see whether the driver has the op) after `mnt_get` but **before** `mnt_lock_live`: `open_r`, `create_r`, `vfs_read`, `vfs_truncate`, `vfs_write`, `vfs_write_prepaid`, `unlink_r`, `rename_r`, `link_r` (which also reads `m->fs->create`), `vfs_links`, `readdir_r`, `vfs_txn_begin`, `vfs_txn_commit`, `vfs_txn_abort`. Found by a scan of every function in `vfs.c` that calls `mnt_get` and reads `m->fs` before its first `mnt_lock`; `mkdir_r` (#228) already reads its op after the live lock.
- [Certain] Three more read `m->fs` with no mount lock at all: `vfs_fs_name`, `vfs_ident` (and `fkey` inside it), `vfs_shared_write`. `vfs_mount_point` reads `g_mounts[i].fs->name` for each used mount, also unlocked (boot-time and mount-time only).
- [Certain] The helpers `nc_on`, `pc_on`, `pc_ab_on` and the other `fkey` callers run with the mount lock held (each call site follows `mnt_lock_live`/`mnt_lock` in its function, or the helper's comment says "mount lock held"); they are unchanged.
- [Certain] Every value `m->fs` ever holds is `0` or an entry of the static `g_fs[]` table of driver op tables. An op table is never freed, so a stale pointer to one is safe to read; only `0` is not.

## 2. Mechanism

A thread passes `mnt_get` (the mount is used), and before its next load of `m->fs` another CPU runs `vfs_unmount`, which sets `m->fs = 0`. The load then reads `0` and `0->X` is a NULL dereference: a kernel `#PF` in the system call path. [Certain] from the code; not reproduced (two loads on one CPU against an unmount on another).

A second, related defect: the op check runs on the table seen before the lock, and the op call runs on the table seen after it. If the mount is unmounted and the slot mounted again with another driver in between, `mnt_lock_live` succeeds (the slot is used, with a new `ctx`), and the call goes to the new driver's op, which may be absent (a NULL call) or may not match the check that admitted the request. [Certain] from the code; not reproduced.

DDR-1218 §17.7 item 2 counted six such functions. That count was wrong: it listed the ones met while fixing `mkdir_r`. This record covers all seventeen.

## 3. Design

1. **One load.** A helper `mnt_fs(m)` returns `m ? __atomic_load_n(&m->fs, __ATOMIC_ACQUIRE) : 0`. Each of the seventeen readers loads the table once into a local `fs` and uses only `fs` before the lock. `fs == 0` is answered exactly as a missing mount (`!m`) is answered in that function today, so no return code changes for a mount that is already gone.
2. **Same table after the lock.** A helper `mnt_lock_same(m, fs)` is `mnt_lock_live(m)` followed by `m->fs == fs`; if the table changed it releases the lock and returns 0. The fourteen locked entry points call it in place of `mnt_lock_live(m)`, and keep their existing answer for a dead mount (`-EIO`, or `1` in `vfs_links`). After it succeeds, `m->fs` equals `fs` and stays so until the lock is released: `vfs_unmount` changes it only under the lock, and `vfs_mount` only on a slot that is not used (item 4). The code after the lock is unchanged.
3. **The unlocked readers** use the one load and nothing else: `vfs_fs_name` returns `fs ? fs->name : 0`; `vfs_shared_write` tests `fs && fs->shared_write && fs->write`; `vfs_ident` answers `-ENODEV` for `!fs || !fs->ident` and computes the key as `f->keyed ? f->key : fs->ident(m->ctx, f)` (the same expression as `fkey`, with the loaded table). `vfs_mount_point` skips a used slot whose loaded table is `0`.
4. **Writers.** `vfs_unmount`'s `m->fs = 0` and the two `g_mounts[id].fs = g_fs[i]` stores in `vfs_mount` and `vfs_mount_named` become `__atomic_store_n(..., __ATOMIC_RELEASE)`, so the field is written and read only atomically (no mixed plain and atomic access). [Certain] `vfs_mount` does not take the mount lock; it writes `fs` before `used = 1` on a slot whose `used` is clear, and `mnt_get` refuses a slot whose `used` is clear, so no reader holds that slot when `fs` is written. Item 2's equality check is what catches an unmount followed by a mount between a reader's two looks.

What does not change: every return code a caller sees for a live mount, the order of the capability, budget and op checks in each function, and everything after the lock.

## 4. Gate and mutants

**Not gated.** Both defects need an unmount on one CPU inside a window of a few instructions on another, and no probe can place an unmount there; a gate that cannot fail on the unfixed tree would be vacuous (non-negotiable 3), so none is written. The change is checked by reading each of the seventeen functions, and by the existing gates staying green: every file system gate goes through these entry points (`smoke-fs`, `smoke-vfs`, `smoke-fs-ext4w`, `smoke-shell` and the rest), so a wrong return code or a lost unlock would turn them red. No mutants (no new gate).

## 5. Size

[Likely] under 200 bytes of `kernel.bin`: one extra compare per entry point. Measured in CI on the code commit.

## 7. Amendment 1 (Codex on #230, `76b6451`): three readers the first scan missed

Codex found that `open_desc_r`, the path behind every ordinary `open` and `open(O_CREAT)`, still reads `m->fs->create` and `m->fs->open` before the lock and then takes only `mnt_lock_live`. [Certain] from the code. §1's list was therefore not "every function": it was built from the functions named in `vfs_open`, `vfs_create` and the other wrappers, and `vfs_open_desc` was missed.

**Re-audit, by call site this time.** Every `mnt_get` call in `vfs.c` (24) was read from the call to the first use of `m->fs`:

- Seventeen follow §3 already (the fourteen locked entry points, `vfs_ident`, `vfs_shared_write`, `vfs_fs_name`).
- `vfs_getattr`, `vfs_setmode`, `vfs_fsync` and `vfs_unmount` take the lock first and read `m->fs` only under it. After `mnt_lock_live` succeeds, `used` and `ctx` are set; `vfs_unmount` clears them and the table under the same lock, so the table read is live and stays so until the unlock. Unchanged.
- Three read the table before any lock:
  1. **`open_desc_r`**: as above.
  2. **`vfs_pcache_probe(VFS_PC_FSKIND)`** reads `m->fs->name` with no lock.
  3. **`vfs_pcache_probe(VFS_PC_NCWATCH)`** calls `nc_on(m)` and reads `m->fs->ident` before its `mnt_lock_live`.

  Both probe ops are test-only (`SYS_PCACHE_PROBE`), but a NULL load in the kernel is a defect wherever it is.

**Fix, same rules as §3.**
1. `open_desc_r` loads `fs = mnt_fs(m)` once, answers `!fs` as `!m` (`-EINVAL` on the create path, `-1` on the open path, as today), tests `fs->create` or `fs->open`, and takes `mnt_lock_same(m, fs)`.
2. `VFS_PC_FSKIND` reads `fs = mnt_fs(m)` and answers 0 (neither FAT32 nor SFS) for a missing table.
3. `VFS_PC_NCWATCH` takes `mnt_lock_live` first and tests `nc_on(m)` and `m->fs->ident` under the lock; `-ENOSYS` is still the answer when either is missing, now with the lock released first.

The helpers named in §1 (`nc_on`, `pc_on`, `pc_ab_on`, `fkey`) were re-checked at every call site: each runs after its function's `mnt_lock_live` or `mnt_lock_same`, except `NCWATCH`'s, which item 3 moves.

**Not gated**, for §4's reason. Twenty-one readers in all now load the table once or read it only under the lock.

## 6. Stop-list check

No key, trust root, boot loader, KASLR, gate, mutant, `gate_shards.txt`, workflow, branch protection or checklist change. No new system call, no on-disk change. One feature: the mount driver table read discipline in `vfs.c`.

QEMU (TCG) only, not verified on real hardware.
