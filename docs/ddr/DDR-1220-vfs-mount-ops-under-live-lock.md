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

## 8. Amendment 2 (CodeRabbit on #230, `18f296e`): publish order, and two more probe readers

**Item 1, publish order (Major).** §3 item 4 said no reader holds a slot while `vfs_mount` writes its table, because `mnt_get` refuses a slot whose `used` is clear. That is wrong for a reader that passed `mnt_get` *before* `vfs_unmount` cleared the slot and still holds the pointer. [Certain] from the code: `vfs_unmount` clears `ctx` and `used` before it stores `fs = 0`; `vfs_mount` and `vfs_mount_virtual` then release-store the new `fs` *first* and write `ctx` and `used` after it. A release store orders the stores before it, not the ones after, so an unlocked reader (`vfs_ident`, which reads `m->ctx` without the lock) can acquire the new table and still read the cleared `ctx` (0).

- **Effect today: none.** [Certain] all four `ident` implementations (`pdrive_ident`, `sfs_ident`, `fat32_ident`, `ext4_ident`) ignore `ctx`, and `vfs_shared_write` reads no `ctx`. Locked readers fail closed: `mnt_lock_live` refuses `used == 0` or `ctx == 0`. The order is still wrong, and a future `ident` that used `ctx` would be called with 0.
- **Fix.** Both mount functions write `bd`, `ctx`, the per-mount state and `used = 1` first, and publish `fs` last with the release store. A reader that acquires the new table then sees its `ctx`. A reader that sees `used == 1` and `fs == 0` answers `-ENODEV` or `-EINVAL` as for a missing mount (§3 item 1). In `vfs_mount` the store stays before `mp_bind`, which reads `g_mounts[id].fs->name`.
- **With it, `mnt_lock_live` also refuses `fs == 0`.** Publishing the table last opens a window in which a slot has `used == 1` and `ctx` set but `fs == 0`; `vfs_mount` takes no mount lock, so a locked reader holding that slot's index (a stale handle) would pass the old `used`/`ctx` check and then read `m->fs->X` under the lock: a NULL load. `mnt_lock_live` therefore checks `mnt_fs(m) != 0` with `used` and `ctx`. Once it succeeds the table stays set until the unlock (only `vfs_unmount` clears it, under the lock), so every read of `m->fs` under the lock is non-NULL, as §7 already assumed. A reader in that window gets the dead-mount answer (`-EIO`), as one does today for a slot being unmounted.
- **Not changed:** `vfs_unmount` still clears `ctx` before `fs`, so an unlocked reader can see the old table with a cleared `ctx` until the `fs = 0` store. Reordering does not close that window (a reader that loaded the old table before the store can still read `ctx` after it), and closing it needs the lock in `vfs_ident`, which DDR-1178 A4.2 keeps lock-free on purpose. Harmless today for the reason above; recorded.

**Item 2, two more pre-lock readers (Minor).** §7's re-audit read every `mnt_get` call to its first use of `m->fs`, but `vfs_pcache_probe` has one `mnt_get` and many branches, and two branches read the table before their own lock: **`VFS_PC_E4EXT`** reads `m->fs->name`, and **`VFS_PC_FREE`** reads `m->fs->free_units`. Both are test-only and both are a NULL load if an unmount lands first. §7's "twenty-one readers" claim was therefore wrong.

- **Fix.** Both branches take `mnt_lock_live` first and read the table under the lock, as §7 item 3 did for `NCWATCH`; their answers (`-ENOSYS` when the driver lacks the op or is not ext4, `-EIO` for a dead mount) are unchanged for a live mount.
- **Re-audit, by read site this time.** Every `m->fs` read in `vfs.c` (about 90) was classified by whether a lock is held at that line: the helpers (`nc_on`, `fkey`, `pc_on`, `pc_get`, `pc_ab_*`, `pc_writeback`, `nc_step`, `nc_walk`, `nc_drop`, `nc_open`, `vfs_read_dev`, `vfs_write_part`, `pc_rw`) were traced to their top-level callers, each of which holds the lock; every other read follows a `mnt_lock_live` or `mnt_lock_same` in its own branch, with intervening `mnt_unlock` calls only on early-return paths. The two probe branches above were the only pre-lock reads left. `mp_bind` reads `g_mounts[id].fs` in the thread that just stored it.

**Not gated**, for §4's reason.

## 9. Amendment 3 (CodeRabbit review 6430122814 on #230, `2077992`, Minor): publish under the slot lock

Amendment 2 published `fs` last. That opened a second window, which Amendment 2 did not see: `vfs_unmount` takes `mnt_lock`, not `mnt_lock_live`, so it does not refuse a slot whose table is not yet published. [Certain] from the code at `4d806ae`:

- `vfs_mount` and `vfs_mount_virtual` write the slot (`bd`, `ctx`, the per-mount state, `used = 1`, then `fs`) without taking the slot's lock.
- `vfs_unmount` resolves the slot with `mnt_get` (which needs only `used`), takes `mnt_lock`, and calls the driver's `umount` only when `m->fs` is set; it then clears `ctx` and `used`.
- So an unmount of that index between `used = 1` and the `fs` store skips `umount`, clears `ctx`, and returns 0: the driver context leaks, and the mount that was being published is torn down under its own `vfs_mount`.

**Reachability** (corrected after CodeRabbit on #231, review comments 4993257778 and 4993265658; the first text said "none today" and named only the boot path). [Certain] from the code: each `vfs_unmount` caller unmounts the index its own `vfs_mount` call just returned. The two in `kernel/main.c` run on the boot path. The two in `kernel/install/install.c` run at run time, from `SYS_INSTALL` (`write_p2`). A user install can therefore overlap the boot path's later mounts (`vfs_mount(2)` and `vfs_mount_virtual("pdrive")` in `kernel/main.c`). How wide that overlap is has not been measured; it is not excluded. Before Amendment 2 the window did not exist, because `fs` was stored before `used`. This amendment closes the window Amendment 2 opened.

**Fix.**

1. `vfs_mount` and `vfs_mount_virtual` take `mnt_lock(&g_mounts[id])` after the driver's `mount` has succeeded and before the first slot write, and release it after the `fs` release store. `mp_bind` stays after the release, as now.
2. `vfs_unmount` and every `mnt_lock_live` reader take the same lock, so each sees the slot either before `used = 1` (refused by `mnt_get` or by `mnt_lock_live`) or with the whole table published.
3. Lock order is unchanged. `vfs_unmount` already calls `nc_clear` and `tc_drop_mount` under `mnt_lock`, so calling them under it in the mount functions adds no new order. `mnt_lock` is uncontended on the boot path, so it never reaches its `yield()`.

**Not changed, recorded:**

- Two concurrent `vfs_mount` calls can still pick the same free slot (the scan for `!used` takes no lock). This is reachable when a `SYS_INSTALL` mount overlaps the boot path's later mounts (the overlap above); the first text said no in-tree caller mounts concurrently, which is false. Predates this DDR; it needs its own design, recorded in `SESSION_HANDOFF.md`.
- A stale index unmounted after a remount reaches the new mount through `mnt_get`. Predates this DDR (the review notes the same).

**Not gated**, for §4's reason: no gate can make two CPUs meet in this window.

## 6. Stop-list check

No key, trust root, boot loader, KASLR, gate, mutant, `gate_shards.txt`, workflow, branch protection or checklist change. No new system call, no on-disk change. One feature: the mount driver table read discipline in `vfs.c`.

QEMU (TCG) only, not verified on real hardware.
