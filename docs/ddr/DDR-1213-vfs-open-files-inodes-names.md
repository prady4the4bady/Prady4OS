# DDR-1213: C2.2 VFS: shared open files, an inode table, a name cache, mount points and hard links

Status: proposed (2026-12-10). Design only; no code lands with this record.
Scope: checklist C2.2, items 1 and 2 ("one VFS over FAT32, SFS, ext4; inode
and dentry caches; hard links" and "open-file references in the VFS").
Item 3 (permissions, ACLs, file locking) gets its own DDR once P1 and P2
here have merged, because file locks hang off the open file description that
P1 introduces.

Needs: C2.1. C2.1 P4b (#188) is not merged when this is written, so no
C2.2 code PR opens before #188 merges. Nothing below depends on huge pages.

## 1. What the code does today

These facts are from reading the tree at `902061e`. None of them is from a
run, so each is marked "from the code".

1. **Every fd holds a private copy of the open file.** `struct fd_entry`
   (`kernel/proc/fd.h`) holds the offset `off`, the access mode in `flags`,
   and a `kmalloc`'d `struct vfs_file *file`.
   - `fd_clone` (`kernel/proc/fd.c:75`, run by fork) copies the entry and
     `memcpy`s the `vfs_file` into a fresh allocation ("private copy, not
     shared").
   - `sys_dup2` (`kernel/proc/pipe.c:190`) does the same ("independent
     open-file copy").
   - So after `fork` or `dup2`, the two fds have separate offsets. POSIX says
     they share one open file description and one offset. A shell that runs
     `(cmd1; cmd2) > f` gets the second command writing over the first, not
     after it. From the code; no gate shows it yet (P1 adds one).
   - On FAT32 the copy also carries `size`, and FAT32 reads clamp to the
     handle's size (`size_by_handle`, DDR-1190 A3.17). A file grown through
     one fd reads short through its dup. From the code.
2. **There is no inode in the VFS.** A `struct vfs_file` is a path lookup's
   result: `size`, an FS-private `cookie`, the FAT32 directory-entry place,
   and the mount id. The only file identity is `fs->ident` (DDR-1178 A4.2),
   used by `MAP_SHARED` and the page cache. Nothing counts how many opens
   name a file.
3. **An unlink of an open file frees it at once.** That is the limit
   DDR-1190 A3.16 records: after an unlink, a new file can take the old one's
   identity, and a handle still open on the old file sees the new one
   (the `O_TRUNC` unlink-plus-create case in `sys_file.c:111`).
4. **Every path lookup goes to the driver.** `vfs_open` calls `fs->open`
   with the whole path each time; there is no name cache.
5. **There are no mount points.** Every syscall path resolves against the
   thread's `root_mnt` (`kernel/proc/sched.h:91`). The other mounts
   (`VFS_MAX_MOUNTS` 6) are reachable only from kernel code by mount id.
   `vfs_rename` says `-EXDEV` is unreachable for that reason.
6. **There are no hard links.** No `link` syscall exists. On disk:
   - SFS directory entries name inode numbers, and `sfs_rename` reuses the
     inode number (`sfs.c:1245`), so two names could share an inode. But
     `struct sfs_inode` (`sfs.h:129`) has no link count; `reserved0` (32 bits)
     is unused.
   - FAT32 has no inodes; a directory entry is the file. It cannot have hard
     links.
   - ext4 is read-only here (`create/write/unlink` NULL); its inodes carry
     `i_links_count`, but writing a link needs C2.3's ext4 write.
   - pdrive (the workspace) has no link concept.

## 2. Decision: five phases, each its own PR, in this order

### P1. Open file descriptions (fixes §1.1)

- New `struct vfs_ofd` (kernel/fs/vfs): a reference count, the offset, the
  open flags, the capability, and the `struct vfs_file`.
- `struct fd_entry` keeps its size: `file` becomes `struct vfs_ofd *ofd`, and
  `off`, `cap` and the access bits move into it for FD_VFS entries. (`off`
  stays in the entry for the other kinds; nothing else changes for them.)
- `fd_clone` and `sys_dup2` take a reference instead of copying. `fd_free`
  drops one; the last drop runs today's close path.
- The offset is updated under a per-OFD lock, so two threads reading through
  one description get disjoint ranges, as POSIX requires for regular files.
- Every kernel-internal `struct vfs_file` on the stack (`main.c`, `elf.c`,
  `vault.c`, `install.c`, `shm.c`) stays as it is: they are not fds.
- Gate: new arms in a new `user/vfstest.c`, run by a new `smoke-vfs`
  target (shard to be picked by measured time):
  - **O1**: `dup2`, write 1 byte through each fd; the file holds both bytes
    in order and both fds report offset 2.
  - **O2**: same across `fork` (child writes, parent waits, then writes).
  - **O3**: on FAT32, grow the file through one fd and read the whole file
    through its dup; the read is not short.
  - **O4**: close one of the pair; the other still reads and writes.
- Mutants: **V1** `fd_clone` copies again (O2 red); **V2** `sys_dup2` copies
  again (O1 red); **V3** the last-drop check off by one, so the first close
  frees the description (O4 red). Each must leave the others' arms green.

### P2. The inode table and deferred deletion (removes the A3.16 limit)

- New `struct vfs_inode`, keyed by (mount, `fs->ident`), with a reference
  count held by each OFD and by the page cache's write-back handle.
- `vfs_open` and `vfs_create` find or insert the inode; each OFD points to it.
  The FAT32 `size` moves to the inode, so every description sees one size.
- `vfs_unlink` of a file whose inode has references removes the name only and
  marks the inode orphaned. The driver frees the storage when the last
  reference drops:
  - SFS: the name becomes a tombstone now (as today); the inode and its
    extents are freed at the last drop. An orphan list in the superblock
    survives a crash, so a reboot finishes the free. (The on-disk change is
    §4 question 1.)
  - FAT32 and pdrive: the directory entry goes now; the cluster chain (or
    workspace slot) is freed at the last drop. A crash leaks the chain until
    an `fsck`; that limit is recorded, not hidden.
  - ext4: `-EROFS` (no unlink today).
- **An orphan leaves the (mount, ident) key at unlink** (Codex on #189,
  4872190613). `fs->ident` is not a lasting name on every driver: FAT32's is
  the directory entry's place (`fat32_ident`, `fat32.c:800`), and
  `dir_alloc_slot` hands a freed slot to the next create. If the orphan kept
  its key, a file created in that slot before the last close would find the
  orphan's inode and read the old bytes. So, under the mount lock, unlink of
  a referenced inode:
  - removes the inode from the (mount, ident) hash; only its OFDs still
    reach it;
  - gives it a private key (a per-mount counter with the top bit set, which
    no driver's ident uses), and moves the file's page-cache entries and
    write-back handle to that key, because the page cache is keyed by
    (mount, ident) too (DDR-1190 A3);
  - keeps the driver's own storage handle (FAT32's first cluster in
    `cookie`, SFS's inode number, pdrive's slot) in the inode, for `release`.
  SFS and pdrive free their inode number or slot only at `release`, so their
  ident is not reused while an orphan lives; the rekey costs them nothing and
  is done the same way for every driver.
- New driver op `release(ctx, f)` frees an orphan's storage from the handle
  kept in the inode; NULL means the driver frees at unlink, as today, and the
  VFS keeps no orphan.
- Gate arms:
  - **I1**: open, unlink, read the whole file through the open fd; bytes
    intact.
  - **I2**: open, unlink, create a file of the same name, write it; the old
    fd still reads the old bytes and the new file reads the new ones (the
    A3.16 case). Run on FAT32, where the create reuses the unlinked entry's
    slot and so the same ident, and on SFS.
  - **I3**: the last close frees the storage: the free count before the
    create equals the count after the last close (the same way arm I3 of
    `smoke-mempressure` counts frames).
- Mutants: **V4** unlink frees at once again (I1 and I2 red); **V5** the
  last drop does not call `release` (I3 red); **V4b** unlink leaves the
  orphan under its (mount, ident) key (I2 red on FAT32 only: the new file
  reads the orphan's bytes).

### P3. The name cache (dentries)

- Per mount, a fixed-size hash of (parent ident, name) to child ident, with
  negative entries for names that do not exist.
- Filled on lookup; an entry is dropped under the mount lock on every
  operation that adds, removes or replaces a name: create, unlink, rename,
  truncate-to-replace, and (from P5) link (Codex on #189, 4872190626). So the
  cache never answers for a name that changed.
- Needs a new driver op `fs->lookup(ctx, parent_ident, name, &ident)`; P3
  adds it for SFS and FAT32 first. A driver without it keeps whole-path
  `fs->open` and is not cached.
- Gate: the cache is a cost saving, so the gate checks both correctness and
  the count of driver lookups (static counts, not timings, per the
  performance-claims rule):
  - **D1**: open the same path 100 times; driver lookups for it are 1 per
    component, not 100.
  - **D2**: a negative lookup, then a create of that name, then an open
    succeeds (a stale negative entry would fail it).
  - **D3**: open b first, so the cache holds b's positive entry; rename a
    over b; open b; it is a's bytes. (Without the first open there is no
    entry for a broken rename to leave stale, and V7 could pass; Codex on
    #189, 4872190632.)
- Mutants: **V6** create does not drop the negative entry (D2 red); **V7**
  rename does not drop the target's entry (D3 red); **V8** the cache never
  fills (D1 red).

### P4. Mount points

- A small mount-point table: a path prefix in the root mount names another
  mount. Path walking crosses into the child mount at that prefix.
- `rename` and `link` across mounts return `-EXDEV`.
- The existing mounts (FAT32, SFS, ext4, the persist disk) get fixed prefixes
  at boot; the exact names are §4 question 2.
- Gate arms **M1** (read a file on each mount through its prefix), **M2**
  (`rename` across mounts is `-EXDEV`), **M3** (`..` at a mount's root goes
  back to the parent mount). Mutants: **V9** the walk ignores the table (M1
  red); **V10** rename skips the mount check (M2 red).

### P5. Hard links

- New syscall `SYS_LINK` (next free NSI number when it lands; 132 today,
  verified against `kernel/syscall/syscall.h` then).
- New driver op `link(ctx, old_path, new_path)`:
  - SFS: a new directory entry naming the same inode; the inode's link count
    goes up. Unlink lowers it; the storage is freed when it reaches 0 and no
    OFD holds the inode (P2's rule).
  - FAT32 and pdrive: `-EPERM`, as Linux does for filesystems without links.
  - ext4: `-EROFS` until C2.3's ext4 write.
- `stat` reports `st_nlink` from the inode.
- Gate arms:
  - **L1**: link; `stat` on either name gives `st_nlink` 2; write through
    one name and read it through the other.
  - **L2**: unlink one name; the other still reads, `st_nlink` 1.
  - **L3**: unlink both; the storage is freed, counted as in I3.
  - **L4**: `link` on FAT32 is `-EPERM`.
  - **L5**: open the new name first (`-ENOENT`, which caches a negative
    entry), then link to it, then open it; the open succeeds (Codex on #189,
    4872190626).
- Mutants, each on a different arm:
  - **V11**: unlink frees regardless of the link count (L2 red).
  - **V12**: link does not raise the count (L1 red: `st_nlink` 1).
  - **V13**: FAT32's link returns 0 (L4 red).
  - **V14**: link does not drop the negative entry (L5 red).

## 3. Costs and limits

- Size: P1 to P5 add code to `kernel.bin`. With #186's 1,900,544 B gate
  and #188 merged, the local sizes on #188's head leave 40,488 B in the
  default build (1,860,056 B) and 24,104 B in `LOCKDEP=1` (1,876,440 B),
  the build that binds. Each PR prints its sizes; if `LOCKDEP=1` runs short,
  the S1 proposal (moving test-only probe programs out of `kernel.bin`,
  DDR-1183 A6.3) comes first. What P1 to P5 cost is not measured yet.
- Locks: the OFD lock and the inode-table lock sit under the mount lock and
  above `blk`. The lockdep checker (DDR-1209, `smoke-lockdep`) must see the
  new order with no inversion; each PR runs it.
- `kmalloc` does not zero: every new struct gets an explicit initialiser.
- QEMU (TCG) only, not verified on real hardware.

## 4. Questions for the operator (V1 scope and on-disk format)

1. **SFS on-disk change (P2 orphan list, P5 link count).** The link count
   would use `sfs_inode.reserved0` (an old image reads 0, taken as 1), and
   the orphan list a new superblock field. Is a compatible format extension
   acceptable, or should SFS get a version bump? Until answered, P2 can
   ship with orphans freed at the next mount of the same boot only, recorded
   as a limit.
2. **Mount-point names (P4).** Proposed: `/fat`, `/sfs`, `/ext4`,
   `/persist`, with the root mount as `/`. This changes what user programs
   see, so it is V1 scope.
3. **Hard links on FAT32 and pdrive** stay `-EPERM` in V1. Confirm.

P1 does not wait on these answers; it changes no on-disk format and no user
path.

## 5. Order

P1, P2, P3, P4, P5, each a separate PR off `dev/phase1`, each with its gate
arms and mutants shown red in CI before merge. The permissions/ACL/locking
DDR follows P2.
