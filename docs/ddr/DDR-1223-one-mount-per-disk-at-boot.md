# DDR-1223: one filesystem context per disk at boot

Status: design, before code. Ref: DDR-1219 §3.8 (the defect), DDR-739 (`ext4_mnt`), DDR-768 and DDR-1213 P4.1 (`/persist`), #45 7982810388. Found by CodeRabbit on #240 (thread 5028903782); there is no failing artefact.

## 1. The defect

[Certain] from the code at `0abfac1`:

- `vfs_mount` never checks whether the device already has a live mount. Each call builds a new driver context.
- Boot (`fs_test_thread`, `kernel/main.c`) mounts by disk number at three places: the default root (the first disk that mounts), `ext4_mnt` (disk 3, whatever filesystem it holds) and `/persist` (the last disk, if it starts with the SFS magic).
- When one disk matches more than one of them, it gets one context per place. Each SFS context has its own cached tree root and its own free list, and the last one to commit overwrites the superblock of the others.
- **Reachable and writable:** the last disk holds SFS and is also the first disk that mounts. User programs write through `/`; a sovereign caller writes or trims through `/persist`. One can allocate over the other's data, and a trim can discard it.
- **Double mount with one writer:** `/persist` on disk 3 also has the `ext4_mnt` context. Every gate that sets `QEMU_SFS2` with `QEMU_NO_EXT4` boots this layout today. Nothing writes through `ext4_mnt`.

## 2. Change

A new call, `int vfs_mount_shared(unsigned blk_index)`: if the device has a live mount, return that mount's id; otherwise behave as `vfs_mount`. Boot uses it for `ext4_mnt` and for `/persist`.

- `vfs_mount_point("persist", …)` already binds the name to a live SFS mount of the device, so `/persist` resolves when the mount is shared. No change there.
- The caller does not own a shared mount and must not unmount it. Neither boot site does.
- `/persist` prints how many live mounts its device has: `[fs] persist blk=N mounts=M .` (one `kline`).

**Why not inside `vfs_mount`.** `install.c` and the partition self-test unmount what they mounted. If `vfs_mount` handed them an existing mount, they could unmount the running root. Making `vfs_mount` refuse a device that is already mounted is the stronger rule, but boot reformats disk 2 and mounts it again while an earlier mount of it can be live (a second boot of a two-boot gate, where disk 2 is last and already holds SFS). That can only change after the boot self-tests stop writing to disks they do not own, which is the next record (DDR-931, #45 7983079366). The refusal is decided there.

**Not fixed here:** disk 2 is still reformatted under a live mount in that case, as today.

## 3. Gate: `smoke-dmount` (new)

Disks: 0 the boot image, 1 blank, 2 blank, 3 a fresh `mkfs_sfs` image. Disk 3 is then the first that mounts, disk 3, and the last: all three places.

- `boot_test.sh` gets one opt-in variable, `QEMU_FAT_IMG`, which names another image for the FAT slot, as `QEMU_EXT4_IMG` does for ext4. Unset, nothing changes. The gate passes a blank image.
- Probe `dmnttest` (probe pack, sovereign so that `/persist` routes), on the default root.

| Arm | Line | What it shows |
|---|---|---|
| B0 | `[fs] persist blk=3 mounts=1 .` | the device has one context |
| B1 | `PRADYOS_DMNT_B1 r=8 same=1 .` | a file written through `/` and synced reads back through `/persist` |
| B2 | `PRADYOS_DMNT_B2 r=8 same=1 .` | a file written through `/persist` and synced reads back through `/` |
| B3 | `PRADYOS_DMNT_B3 r=-2 .` | a file unlinked through `/` is gone through `/persist` |

`DMNTTEST FAIL` is forbidden.

**Vacuity, written before the code.** On the tree before this change the line of B0 does not exist, and the count would be 3. `/persist` has its own tree root, read when it was mounted, so B1's open fails with `-2`; B2's fails the same way through `/`. B3 alone prints `-2` and **passes** when `/persist` never saw the file, so B3 counts only after B1 (the same file) has passed.

## 4. Mutants

| Mutant | Change | Target arm |
|---|---|---|
| DM1 | `/persist` uses `vfs_mount` | B1 (B0 prints `mounts=2`) |
| DM2 | `ext4_mnt` uses `vfs_mount` | B0 (`mounts=2`) |

## 5. Size and not gated

- Size: [Guessing] under 512 B of `kernel.bin`. The probe is in the pack.
- Not gated: the data loss itself (the arms show that the two paths share one context, which is what removes it); a disk where only two of the three places meet, except by DM2; a concurrent mount from `SYS_INSTALL` between the search and the mount (DDR-1220's open item).

## 6. Stop-list check

No key, secret, trust root, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened: one gate, one shard line and one opt-in runner variable are added, and `smoke-probepack`'s exact count goes from 15 to 16 because the pack gains a probe. No on-disk format change, no system call, no V1 scope or checklist-order change.

## 7. Amendment 1: the scratch disk is never `/persist`

Status: design, before code.

**The defect.** Section 2 left one case open: "disk 2 is still reformatted under a live
mount". [Certain] from the code and from a red boot. Boot takes the last disk as
`/persist` when it starts with the SFS magic. The comment there says that the scratch
disk is still blank at that point. That holds only for the first boot with an image. On
a second boot with the same image and no fourth disk, the last disk is the scratch disk
and holds the SFS of the first boot. So it becomes `/persist`, and then the self-tests
format it, several times, while that mount is live.

**Why now.** On `dev/phase1` little is written through that mount: at least one changed file
page, which goes out in the background while the self-tests run (seen at tick 704 of a boot
with added print-outs). No gate had gone red from it. The audit log (DDR-1221, not merged
yet) writes to `/persist` every few seconds.
Seen in the third boot of `smoke-battery` (DDR-1244, not merged yet): `[fs] persist blk=2`,
then `[sfs] lz4+tags FAIL`, `[sfs] churn FAIL op=write iter=0 rc=-5`, `BIGWRITE FAIL`.

**Change.** The last disk is not looked at when it is the scratch disk
(`g_scratch_blk`). Boot says so in one line: `[fs] no /persist: blk=2 is the scratch disk .`
On an installed system and on the ISO the scratch disk is a RAM disk or not there, so
nothing changes for them.

**Gate.** A second boot in `smoke-dmount`, whose disk 2 is a fresh `mkfs.sfs` image and
the last disk:

| Arm | Line | What it shows |
|---|---|---|
| B4 | `[fs] no /persist: blk=2 is the scratch disk .`, and `[fs] persist blk=` is forbidden | an SFS on the scratch disk is not used as `/persist` |

Without the change the forbidden line is printed (`blk=2 mounts=1`). Mutant DM3 takes the
change away; target arm B4.

**DM3 in CI.** Run 51958760267 was red in this boot, but by a kernel panic instead of the
line: a page fault in `bt_insert_rec`, called from the background write of file pages. That
is the write described above, through a mount whose disk has been formatted since. SFS did
not check what it read there; DDR-1246 changes that.

**Limits.** `sfs_format` itself does not look for live mounts.

QEMU (TCG) only, not verified on real hardware.

## 8. Amendment 2: the scratch disk is never the root either

Status: design, before code. Found by arm B4's own boot, on the pull request's head
`48a17767`: `[sfs] churn FAIL op=unlink iter=6 rc=-1`, `[sfs] btree churn FAIL`.

**The defect.** Section 7 closes one of two doors. The root is the first disk that can be
mounted, and that search does not leave out the scratch disk. In B4's boot the FAT disk is
blank and the scratch disk holds an SFS, so the log says `[fs] mounted sfs on blk2 (mnt 0)`:
the root is the disk that the self-tests then format. The boot was green once and red
once, so it depends on what is written through the root mount meanwhile.

It needs a test machine whose FAT disk cannot be mounted. An installed system and the ISO
have a RAM disk or no scratch disk. A machine with test disks and a good FAT disk has its
root there.

**What this changes in section 7.** B4's boot had the scratch disk mounted as root as well.
So in DM3's red runs there were two old mounts, and the panic in CI can have come through
either of them. The boots with print-outs that showed a write through the old `/persist`
mount had the same disks.

**Change.** Without a chosen root (`g_root_blk < 0`) the search leaves out `g_scratch_blk`.
If nothing else can be mounted, there is no root, as with blank disks:
`[fs] no mountable filesystem found`.

**Gate.**

| Arm | Boot | Line |
|---|---|---|
| B4 | changed: the normal FAT disk, as in a real second boot | as in section 7 |
| B5 | new, a third boot: blank FAT disk, an SFS on the scratch disk | `[fs] no mountable filesystem found` |

Mutant DM4 takes this change away; target arm B5 (the root is mounted, the line is missing).
DM3 is built again and runs against the changed B4.
