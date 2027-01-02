= DDR-890 — PRADYOS Drive, the agent workspace mount (Group 7 item 40)

**Status:** Accepted
**Date:** 2026-08-10
**Scope:** `kernel/fs/pdrive/`, `kernel/fs/vfs/vfs.{c,h}`, `kernel/main.c`,
`smoke-fs`, `smoke-fs-sfs-rw`.

## 1. It is a mount, not a special case

PRADYOS Drive implements `struct vfs_fs_ops` exactly as fat32, SFS and ext4 do.
An agent rooted there uses `open`/`create`/`read`/`write`/`unlink`/`readdir`/
`truncate` unchanged.

The alternative — a workspace threaded through the syscall layer as its own set
of calls — would have been a second file API to keep in step with the first, and
would have proven nothing about the VFS contract. Being a mount means every
existing capability check, every `vfs_*` entry point, and every gate that
exercises the VFS covers it for free.

## 2. `vfs_mount_virtual()` selects BY NAME, and that is deliberate

`vfs_mount()` probes each registered driver against a block device and takes the
first that accepts. A filesystem with no device cannot be probed that way.

The naive fix — "mount the driver that accepts a NULL device" — breaks the moment
there are two virtual filesystems: both accept NULL, and the caller silently gets
whichever registered first. `vfs_mount_virtual(name)` matches on the driver's own
`name` and **does not fall back** if that driver refuses.

Symmetrically, `pd_mount()` **refuses a non-NULL `bd`**. Without that, the probe
loop in `vfs_mount()` would offer pdrive the first disk, pdrive would accept it,
and whatever real filesystem was on that disk would never be tried — a disk that
silently mounts as an empty RAM volume.

## 3. Bounded, because an agent controls the size

This is memory the least trusted code in the system decides how much of to
consume. An unbounded RAM filesystem is a denial-of-service primitive: an agent
writing in a loop takes every free frame, and the PMM starves the *kernel*, not
the agent.

`PDRIVE_MAX_FILES` (32) and `PDRIVE_MAX_BYTES` (1 MiB) are both enforced by
**refusal**. Clipping the write or dropping it silently would report success for
data that is not there, and the agent would proceed believing its workspace holds
something it does not. A full file table is refused rather than evicting an
existing file, for the same reason: eviction loses another agent's data without
telling anyone.

The growth path charges the **delta** against the budget before allocating, so
the cap governs what the workspace *will* hold rather than what it held a moment
ago.

## 4. The gate, and the mutations it kills

The self-test mounts the drive and runs create → write → read-back → compare →
readdir → over-capacity write → unlink → confirm-gone, then prints one line:

```
[pdrive] mounted id=3 rw OK readdir OK overflow REFUSED unlink OK
[pdrive] workspace OK
```

| Mutation | Applied? | Result |
|---|---|---|
| clip an over-capacity write instead of refusing | verified yes | **killed** |
| let the virtual FS claim a real disk (`(void)bd`) | verified yes | **killed** |

Both were confirmed present in the source before the verdict was read — the
standing rule after three separate occasions where an unapplied edit read exactly
like a surviving mutant.

M2 is worth noting: it is killed not by a pdrive assertion but by the **disk**
filesystems failing, because pdrive swallowed their device. That is the correct
blast radius for that bug, and it is why `pd_mount` refuses a device rather than
merely ignoring one.

## 5. Scope

**Not implemented:** subdirectories (the namespace is flat — one workspace, not a
tree), persistence across reboot (it is RAM by design; durable agent state
belongs on SFS), per-agent isolation into separate volumes, and grow-by-truncate.

Per-agent isolation is the one worth naming: today the drive is a single shared
workspace, and separating agents needs one mount per agent plus a mount-table
larger than `VFS_MAX_MOUNTS` (6). That is a VFS capacity change, not a pdrive
change, and inventing a private namespace inside pdrive would duplicate what
mounts already express.

**Group 7 item 40 complete.**

## Amendment 1 (2027-01-02): the limit counts the memory that is really taken

Found by the file-system target of the host fuzzer (DDR-1264 part 2) in under a minute: two calls
after creating two files, and the drive held more than 1 MiB.

**A1.1 Defects.**

1. A file's memory comes from the page allocator in powers of two: 129 KiB take 256 KiB. `pd_write`
   charged the bytes that were asked for. Seven files of 129 KiB were accepted: 1.75 MiB.
2. `pd_unlink` gave back the full capacity, more than was charged, and stopped at zero. After that
   the files that are still there are not counted, so writing and unlinking in turn raises what the
   drive can hold step by step. Only the 32 files times 1 MiB limit it.
3. `pd_defer_reserve` also counted bytes. It has to promise what the later write will charge. If it
   does not, a buffered append that `write` accepted is refused at write-back.
4. A write past the end of a file did not clear the gap. The memory there can still hold an older,
   longer version of the same file. The VFS fills gaps of up to 64 KiB itself (DDR-1190 A3.22), so
   this needs a longer one.

Section 3 promises that the limit holds. Today only the kernel's self-test mounts the drive. No
program can reach it yet, so none of this could be used against a running system.

**A1.2 Repair.** `pd_pages(len)` gives the bytes the allocator takes for `len`. The charge is
`pd_pages(end) - cap`, the refund is `cap`, and the reservation is the difference between
`pd_pages(new_end)` and what the file already has or has been promised. `pd_write` clears the gap
between the end and the offset. It compares the offset with the limit before it adds the length.

What follows from it: a file of 513 KiB fills the drive, because it takes 1 MiB of memory. While a
file grows, the old and the new memory exist side by side for the length of the copy, at most
512 KiB more than the limit. That is not counted.

**A1.3 Gate.** `[pdrive] limit` in `smoke-fs`, one line:

| Field | Test | Right | Before |
|---|---|---|---|
| `held` | files of 129 KiB until one is refused | 4 | 7 |
| `again` | unlink one, three more tries | 1 | 2 |
| `late` | 12 KiB are free; append to 8,000 bytes up to 9,000 | 0: refused at once, `fsync` is right | 1 |
| `hole` | 129 KiB, emptied, one byte at 100 KiB, read at 50,000 | 0 | 165 |

| Mutant | Change | Red on |
|---|---|---|
| PD1 | charge the bytes asked for | `held`: 7, `again`: 2, `late`: 1 |
| PD2 | give back the size instead of the capacity | `held`: 3. What earlier tests of the same boot removed stays charged, so one file fewer fits. `again` stays 1 |
| PD3 | reserve bytes | `late` |
| PD4 | do not clear the gap | `hole` |

The comparison of the offset is not gated: the VFS does not pass on such an offset.
