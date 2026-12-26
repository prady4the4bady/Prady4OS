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
- **P1.1, as built (recorded before the code commit).**
  - The access mode and the capability stay in each fd entry instead of
    moving into the description. Both are set once by `sys_open` and copied
    unchanged by `fd_clone` and `sys_dup2`; nothing writes them later (there
    is no `F_SETFL`). So every sharer holds the same values, and
    `fd_can_read`/`fd_can_write` keep their one form. Only the offset and the
    `struct vfs_file` move into `struct vfs_ofd`.
  - The lock is a `kmutex` (it sleeps), because the holder does block I/O
    and copies to and from user memory. read, write, the io_uring read and
    write, lseek, ftruncate and fsync take it. The mmap fill, the
    `MAP_SHARED` attach and fstat do not: they read at an explicit offset or
    read one field, and the mmap paths hold the mm lock, so taking the
    description's lock there would order mm before it while read's
    `copyout` orders it before mm.
  - `fd_clone` now allocates nothing for an FD_VFS entry, so its `-ENOMEM`
    rollback (which undid only the VFS copies) is gone; dup2 likewise.
  - O4 builds its pair by fork, so V2 (dup2) cannot reach it. V2 also turns
    O3 red, since O3 builds its pair by dup2; V2's own arm is O1.
  - O2 keeps the child alive until both writes are done: the parent waits
    (at most 3 s) for the shared offset to read 1 before it writes, and the
    child waits for 2 before it exits. So no description is dropped before
    O2 measures, and V3 (the first drop frees) lands on O4 alone. Under V1
    each wait times out and the file holds "p".
  - V3 is written as `== 1` in place of `== 0`: the first drop of a shared
    description frees it, and a later drop finds poisoned memory, not 1, so
    it neither frees twice nor panics before O4 reads.
  - On the tree before P1, O1, O2 and O3 fail and O4 passes (measured
    locally on `f349505` plus the gate: `off1=1 off2=1`, `b`; `p`;
    `got=0`). O4 guards the reference count P1 adds; V3 is what shows it is
    not vacuous.
- **P1.2, `writev` holds the lock across its vectors** (Codex on #191,
  4880991082). `sys_writev` wrote each vector through `fd_write_user`,
  which takes and drops the description's lock per call. Two sharers of
  one description could then interleave: another writer advances the
  shared offset between this call's vectors. An FD_VFS `writev` now takes
  the lock once and writes every vector under it (`vfs_fd_write_locked`),
  with the same stop rules as before (an error ends it, and a short write
  ends it with the count so far). Not gated: showing the interleave needs
  two threads racing inside one `writev`, and no gate controls that
  timing. There is no `readv` syscall to match.
- **P1.3, three regressions found in review (CodeRabbit on #191, 4881325120
  and 4881325135).**
  - P1.2's `writev` path wrote through `vfs_fd_write_locked` and so skipped
    two checks `fd_write_user` makes. The first is the access-mode check: an
    `O_RDONLY` fd with `CAP_FS_WRITE` could write. The second is the
    DDR-1170 byte-budget charge, so a budgeted task could write past its
    limit with `writev`. The VFS `writev` now makes both, in the same order
    as `fd_write_user`: the mode check on the first non-empty vector (so a
    refused write costs no budget), then the charge before each vector's
    bytes move. When the charge fails, the lock is released before
    `sched_exit(137)`.
  - A thread killed while it holds a description's lock leaves it locked.
    `yield()` ends a user thread that has SIGKILL pending (DDR-1090), and a
    read that waits in `mnt_lock` yields with the lock held. Exit releases
    the mm lock in that case (DDR-1181 §4.4 R2) but nothing released this
    one, so a sharer in another process would sleep on it for ever. Every
    description-lock site now goes through `vfs_ofd_lock`/`vfs_ofd_unlock`,
    which record the description in a new thread field, `ofd_held`.
    `sched_exit` releases it when this thread is still its owner, as it
    does for the mm lock. No path holds two description locks at once, so
    one field is enough.
  - Not gated: the access-mode and budget paths have gates for `write`
    (DDR-1182, DDR-1170) but not for `writev` on a VFS fd. The kill case
    needs a SIGKILL to land while `mnt_lock` is contended, and no gate
    controls that timing. All three are recorded as not gated.

### P2. The inode table and deferred deletion (removes the A3.16 limit)

- New `struct vfs_inode`, keyed by (mount, `fs->ident`), with a reference
  count held by each OFD and by the page cache's write-back handle.
- `vfs_open` and `vfs_create` find or insert the inode; each OFD points to it.
  The driver's whole handle moves to the inode: the `struct vfs_file`
  fields `size`, `cookie`, `dirent_clus` and `dirent_off` (`vfs.h:22-28`).
  Every description of the file reads, writes and truncates through that
  one copy, under the mount lock (CodeRabbit on #189, 4879305389).
  This matters for FAT32's `cookie`, the first cluster. It is 0 for an
  empty file, and `fat32_write` sets it on the handle it was given
  (`fat32.c:619`). With a copy per description, two opens of one empty
  file would each allocate a chain on their first write. The second
  `dirent_update` would then orphan the first chain. With one copy, the
  first write's cluster is the one every later read, write and
  `fat32_truncate` uses.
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
  orphan's inode and read the old bytes. So, under the mount lock, the
  unlink that removes a referenced inode's **last** name (from P5 a file can
  have several; before P5 every file has one) does the following. An unlink
  that leaves another name keeps the inode under its key, so an open of the
  remaining name finds the same inode (CodeRabbit on #189, 4872298046):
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
- **Rename rekeys a FAT32 inode** (CodeRabbit on #189, 4880681972).
  `fat32_rename` (`fat32.c:726`) moves the entry to a new slot, so the
  file's ident changes and the old slot is free for the next create. If
  the inode kept the old key, `open a; rename a b; create a` would find
  the moved file's inode and show `b`'s bytes as the new `a`. So, under
  the mount lock, after a successful rename the VFS looks the new name up
  in the driver, moves a referenced inode and its page-cache entries to
  the new (mount, ident), and sets its `dirent_clus` and `dirent_off` to
  the new entry's place. A destination that the rename replaced is
  orphaned exactly as by an unlink of its last name. On SFS and pdrive
  the ident does not change on rename, so the rekey finds the same key and
  does nothing.
- **Every cache operation uses the inode's key** (CodeRabbit on #189,
  4880681995). Today `vfs_read_dev` and `vfs_truncate` recompute the
  page-cache key from `fs->ident` (`vfs.c:964`, `vfs.c:1077`), as do the
  other cache paths. On FAT32 an orphan's recomputed ident differs from
  its private key (its `dirent_clus` is 0), so a read would miss its dirty
  pages and a truncate would miss their write-back. From P2 the inode
  holds its current key, and every page-cache call (read, write, write-back,
  truncate, drop) takes it from there; `fs->ident` is called only when
  the inode is first looked up and when a rename rekeys it.
- **An orphan never writes its old directory entry** (CodeRabbit on #189,
  4872298029). `fat32_write` ends with `dirent_update(f->dirent_clus,
  f->dirent_off, ...)` (`fat32.c:647`), unconditionally. After the slot is
  reused, a write through the orphan would put its first cluster and size
  into the new file's entry. At orphaning, the VFS sets the inode's
  `dirent_clus` to 0, which is never a valid FAT32 directory cluster
  (clusters start at 2), and `fat32_write` skips `dirent_update` when it is
  0. `fat32_truncate` (new in P2, below) has the same guard: an orphan's
  `ftruncate(fd, 0)` frees its chain and sets its size to 0 in the inode,
  and writes no directory entry (CodeRabbit on #189, 4880682008).
  `dirent_update` with cluster 0 would compute a sector from cluster 0 and
  write into filesystem metadata (`fat32.c:473-484`). The orphan's size then lives only in the inode, which is all it needs:
  nothing can open it again. SFS and pdrive keep no directory place in the
  handle, so nothing changes for them.
- **`O_TRUNC` truncates the file, not the name** (CodeRabbit on #189,
  4872298019). Today `sys_open` does unlink plus create
  (`sys_file.c:111`); the comment above it (DDR-782) says no driver can
  shorten a file, which is out of date: SFS and pdrive have `truncate`
  (DDR-866, `sfs.c:1742`, `pdrive.c:296`). From P2, an `O_TRUNC` open
  calls `vfs_truncate(f, 0)` on the file it opened, so every open
  description and (from P5) every name of the file sees it empty, as POSIX
  says. The unlink-plus-create path is removed; the stale DDR-782 comment
  goes with it. Two driver changes make that hold on every writable driver:
  - **FAT32 gains `truncate`, length 0 only** (CodeRabbit on #189,
    4873104953). Without it, a descriptor opened before the `O_TRUNC` would
    stay on the old, orphaned file and keep reading the old bytes, which is
    not what POSIX says and is not acceptable. `fat32_truncate(f, 0)` frees
    the chain from `cookie` with the existing `free_chain` (`fat32.c:452`),
    sets `cookie` and `size` to 0 and writes the directory entry. Any other
    length returns `-ENOSYS`, as `vfs_truncate` does today for a NULL op;
    `ftruncate` to a non-zero length on FAT32 stays unsupported, recorded.
  - **`sfs_truncate` reclaims what it drops** (CodeRabbit on #189,
    4873104943). Today it sets `extent_count` to 0 and copy-on-writes the
    inode without freeing the old extents or the old inode block
    (`sfs.c:1152-1182`), while `sfs_unlink` frees both with `free_run`
    (`sfs.c:1205`). Routing `O_TRUNC` through it would leak those blocks on
    every write-and-truncate cycle. P2 makes `sfs_truncate` free the old
    extents and the old inode block with `free_run`. `free_run` is already
    a no-op when a snapshot may hold the blocks. This fixes the same leak
    for `ftruncate`, which has had it since DDR-866.
    **Order (CodeRabbit on #189, 4873290581):** this reclaim lands only
    with, or after, the copy-on-write free list below and its arms I9,
    I10 and I10b. A new reclaim path must not feed blocks into a list that a crash
    can pair with a root that still uses them. Until then, `sfs_truncate`
    keeps today's behaviour: it leaks what it drops and corrupts nothing.
    `O_TRUNC` on SFS therefore leaks one file's blocks per truncating open
    until then; this is recorded as a limit. I6 and V4e land with the
    reclaim.
  - **A freed block is reusable only once a root without it is published**
    (CodeRabbit on #189, 4873189209). An earlier draft said `sfs_unlink`
    frees after `sfs_commit`; it does not. It calls `free_run` and then
    `bt_insert` before `sfs_commit` (`sfs.c:1205-1234`). Two cases are
    unsafe today:
    - Inside a transaction, `sfs_commit` does not publish
      (`sfs.c:344`), and `sfs_txn_abort` restores `saved_root`
      (`sfs.c:394`). A block freed in the transaction and reused by a
      later allocation in it is overwritten. The abort then restores a
      root that still names that block.
    - Outside a transaction, `bt_insert`'s copy-on-write node can take the
      freed inode block (`alloc_block` is exact-fit on a one-block run)
      before `sfs_commit` writes the superblock. A crash in that window
      leaves the on-disk root naming an overwritten block.
    P2 gives `free_run` a pending list, `pending_runs`, the same size as
    `free_runs`. `free_run` appends there, never to `free_runs`.
    `sfs_freelist_save` writes `free_runs` plus the pending runs to the
    list block, but leaves both in-memory lists as they are. Only after
    the superblock write succeeds does the commit move the pending runs
    into `free_runs` (CodeRabbit on #189, 4880789405), so a failed save
    or a failed later write leaves them pending. The save does this after its one-time
    `alloc_block` for `free_list_blk` (`sfs.c:291`), so that allocation
    cannot take a pending block before the superblock is written. The runs
    become reusable in the same superblock write that publishes the root
    without them. That is the plain
    `sfs_commit` and `sfs_txn_commit` alike. `sfs_txn_abort` clears the
    pending list. A full pending list leaks the run, the same bounded
    policy `free_run` has today.
    **An orphan's storage is queued at `release`, not at unlink**
    (CodeRabbit on #189, 4880682020). When the inode has references, the
    VFS calls the driver's unlink with a name-only flag: `sfs_unlink`
    writes the tombstone and queues no frees, and `release` queues the
    extents and the inode block at the last drop. Without the flag, a
    commit after the unlink would make an open file's blocks reusable.
    `sfs_unlink` without the flag queues its frees only after the
    tombstone `bt_insert` succeeds (CodeRabbit on #189, 4879305396). It reads the inode's
    extents first and frees after the insert. Today it frees first
    (`sfs.c:1205-1229`), so a failed insert leaves the file named with its
    blocks on the free list. That is an older defect, fixed by the same
    reordering. Frees already pending from earlier operations are not
    touched. This is not gated: `bt_insert` fails only on an allocation or
    I/O error, and no harness injects one there. This covers `sfs_unlink` as well as
    `sfs_truncate`, so the crash window in `sfs_unlink` is closed by the
    same change. One known gap stays out of scope: runs an aborted
    transaction took from `free_runs` are not given back (a bounded leak,
    not corruption).
    No user path opens an SFS transaction today: `vfs_txn_begin`'s only
    caller is the boot self-test in `kernel/main.c`. The gate is therefore a
    kernel self-test.
  - **The free list is copy-on-write, like the root** (CodeRabbit on #189,
    4873226990). `sfs_freelist_save` rewrites the one free-list block in
    place (`sfs.c:286-308`), and the superblock is written only after it
    (`sfs.c:243-252`). Today that already breaks on a crash in two ways:
    - **Plain commit:** a crash between the two writes pairs the old root
      with the new list. The new list holds the runs just freed, which the
      old root still uses, so a later allocation overwrites live blocks.
      With the pending list this is still true, since the pending runs
      enter the list in that same write.
    - **Transaction commit:** `sfs_txn_commit` writes the journal before
      `sfs_write_super`, and so before the list. A crash after the journal
      replays the new root (`sfs.c:1339-1352`) with the old list. That
      list can still hold runs the transaction allocated, so live blocks
      are free again.
    P2 keeps two free-list blocks:
    - The superblock names the current one in `free_extent_tree` and the
      other in a new field, `free_list_alt`, taken from the superblock's
      `reserved` bytes. An old image reads 0 there, and the first save
      allocates the alternate block once.
    - `sfs_freelist_save` writes the list to the block the on-disk
      superblock does not name. It then swaps the two names in memory, and
      the superblock write publishes them. A crash before that write
      leaves the old root with the old list, untouched.
    - The journal record gains `free_list_blk`. It goes in a second
      area of the record with its own magic and CRC; the first CRC's
      40-byte span is unchanged, so a record written before P2 still
      validates and replays (P2 amendment A; CodeRabbit on #189,
      4880682041).
    - **The list is saved exactly once per commit** (CodeRabbit on #189,
      4879305408). Today `sfs_write_super` calls `sfs_freelist_save`
      itself (`sfs.c:243`). With two blocks, a second save in the same
      commit would write the block the first save filled and swap the
      names back. The superblock would then name the old list while the
      journal names the new one. So `sfs_write_super` no longer saves the
      list; it publishes the names it is given. Each path saves once, in
      this order:
      - plain commit (`sfs_commit`): save the list, then write the
        superblock;
      - transaction commit (`sfs_txn_commit`): save the list, write the
        journal, then write the superblock;
      - replay at mount: no save. Make `free_list_blk` from the journal
        current and the other block the alternate, load the list from it,
        then write the superblock.
    - **A failed save publishes nothing** (CodeRabbit on #189,
      4880682028). Today `sfs_freelist_save` returns silently when
      `alloc_block` or `pmm_alloc_page` fails (`sfs.c:291-297`), and the
      superblock is written anyway. P2 makes it return an error, and both
      commit paths stop on it: the plain commit writes no superblock and
      returns `-EIO`; the transaction commit writes no journal and no
      superblock and returns `-EIO`. The pending frees stay pending, so no
      run becomes reusable, and the on-disk root, list and superblock stay
      the last published set. Not gated: no harness injects an
      allocation or write failure at that point; recorded as not gated.
    - **A failed journal or superblock write leaves the mount's last
      published state** (CodeRabbit on #189, 4880746059). No later write
      on that mount builds on the failed commit; the next mount may still
      find that commit complete on disk and replay it, as the cases below
      say (CodeRabbit on #189, 4880789405). Today `wr_block` and
      `sfs_barrier` drop the device's result, though `bd->write` and
      `bd->flush` both return one (`blk.h`). P2 returns it through
      `wr_block` and `sfs_barrier`, and the publication path checks each
      step: the free-list write, the barrier, the journal write, the
      superblock write. On any failure the commit returns `-EIO` and the
      mount enters a failed state (`c->failed`, set once, cleared only
      by a new mount): every later write, create, unlink, rename,
      truncate and commit on that mount returns `-EIO`, and reads still
      work. So this mount never publishes the failed commit's root again,
      and its pending frees are never moved to the in-memory free list;
      they are
      dropped at unmount, a leak and never a reuse. Recovery is the next
      mount, which reads what reached the disk:
      - a failed journal write: the superblock was not written, so the
        last published state stands. The journal block holds the old
        record (its `txn_id` is not newer, so it is ignored), a torn new
        one (its CRC fails, so it is ignored) or a complete new one whose
        write was reported as failed; that one replays, and it is safe,
        because the barrier before it made every block it names durable;
      - a failed superblock write: the old superblock (the last published
        state, plus a journal replay if the record is newer) or the new
        one (published in full, since the list and journal were written
        before it) is safe. A torn superblock is not detected:
        `sfs_superblock.checksum` is never set or checked today, and
        there is a single copy. That is an older defect than this record,
        not made worse by P2, and it is recorded as an open defect beside
        DDR-889's in-place free-list write, which P2 closes.
      Not gated: no harness injects a device write or flush error;
      recorded as not gated.
    The new superblock field and the larger journal CRC are an on-disk
    change. They fall under §4 question 1.
  - ext4 refuses writes (and so `O_TRUNC`) as today.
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
  - **I4** (FAT32): open, unlink, create a file of the same name (same
    slot), then grow the old file through its fd; the new file's size and
    bytes are unchanged.
  - **I5** (SFS): open a file twice, write 8 bytes, then `open` it again
    with `O_TRUNC`; both earlier fds see size 0.
  - **I6** (SFS): note the free block count (from the probe I3 reads); 20
    times, write 64 KiB of incompressible data (so LZ4 cannot shrink it) and
    reopen the file with `O_TRUNC`. Without the reclaim the count falls by
    at least 20 x 16 = 320 blocks. The arm's bound is the drift measured on
    the fixed tree plus a margin, both written into P2's DDR amendment; it
    is not guessed here.
  - **I7** (FAT32): open a file, write 8 bytes, open it again with
    `O_TRUNC`; the first fd sees size 0 and its read returns 0 bytes.
  - **I8** (SFS, kernel self-test at boot): it uses the reclaim path that
    exists before P2's truncate reclaim, `sfs_unlink` (`sfs.c:1205`)
    (CodeRabbit on #189, 4873339257). On a scratch SFS with no snapshots
    (so `free_run` does not skip), write file A and commit. A holds 64 KiB
    of pseudo-random bytes from seed 1, so LZ4 cannot shrink it and its
    extent is one run of 16 blocks. Record A's CRC32. Begin a transaction
    and unlink A, which frees A's 16-block run and its inode block. Then
    create file B with 64 KiB of pseudo-random bytes from seed 2. B asks
    `alloc_run` for 16 blocks, and the allocator is exact-fit
    (`sfs.c:165`). So without the pending list, B's write overwrites A's
    run. Abort, then open A and read it in full; its CRC32 must equal the
    recorded one. The step first checks that A's extent really is 16
    blocks and that `snapshot_count` is 0, and fails with its own reason
    if not, so the arm cannot pass vacuously. The arm prints one line,
    `[sfs] txnfree a_ok=1`. It is a new step, with result bit 8, in
    `sfs_selftest_journal` (`sfs.c:1670`). It lands with the pending list
    and is shown red under V4g before that merge.
  - **I9** (SFS, the same self-test, bit 16): write file A and commit, then
    unlink A. Simulate the crash the way step (3) there does
    (`sfs.c:1703`): save the free list, write no superblock, and unmount.
    Remount; A must still read back intact, and the loaded free list must
    hold none of A's blocks.
  - **I10** (SFS, the same self-test, bit 32): in a transaction, write file
    B. Run the commit up to and including the journal write, but write no
    superblock, as in step (3). Remount, so replay runs. B must read back,
    and the loaded free list must hold none of B's blocks.
  - **I10b** (SFS, the same self-test, bit 64): commit a transaction that
    writes file B, with no crash, then remount. The loaded free list must
    hold none of B's blocks, and the superblock and the journal must name
    the same free-list block.
  - **I11** (FAT32): create an empty file and open it twice, two separate
    opens, so two descriptions. Write 4 KiB through the first, then 4 KiB
    at offset 4096 through the second. Read 8 KiB back through either; it
    must be both parts in order. The FAT's free-cluster count must have
    fallen by exactly the clusters for 8 KiB, so no orphaned chain is
    left.
    The crash between `bt_insert` and the superblock write, outside a
    transaction, is not gated: no harness crashes at that point. It is
    recorded as not gated.
  - **I1b** (SFS): open A (64 KiB, seeded) and unlink it; then create B
    with 64 KiB from another seed and commit, so any run freed by the
    unlink is reused; read A through its fd: CRC32 unchanged.
  - **I4b** (FAT32): open A and write 8 bytes; unlink A; create B, which
    takes A's slot; `ftruncate` A's fd to 0. B's directory entry (first
    cluster and size) is unchanged, and B reads back.
  - **I13** (FAT32): open A and write "old"; rename A to B; create A and
    write "new". A's first fd reads "old", an open of B reads "old", an
    open of A reads "new".
  - **I14** (FAT32): open A, write 8 KiB (left dirty in the page cache,
    no `fsync`), unlink A, read 8 KiB through the fd: the bytes written.
    The step checks that the pages are still dirty before the read and
    fails with its own reason if not, so the arm cannot pass on a
    written-back file.
- Mutants, each on its own arm (an arm may also go red under a mutant aimed
  elsewhere; what matters is that no two mutants have the same arm as their
  target, CodeRabbit on #189, 4872298060):
  - **V4**: unlink frees at once again. Target I1 (the read through the open
    fd fails). I2 goes red too.
  - **V4b**: unlink leaves the orphan under its (mount, ident) key. Target I2
    on FAT32 (the new file reads the orphan's bytes); I1 stays green, since
    nothing is created there.
  - **V5**: the last drop does not call `release`. Target I3.
  - **V4c**: orphaning leaves `dirent_clus` as it was, so `fat32_write`
    still updates the old (now reused) entry. Target I4.
  - **V4d**: `O_TRUNC` goes back to unlink plus create on SFS. Target I5.
  - **V4e**: `sfs_truncate` skips the new `free_run` calls. Target I6.
  - **V4f**: `O_TRUNC` goes back to unlink plus create on FAT32. Target I7.
  - **V4g**: `free_run` appends to `free_runs` directly, skipping the
    pending list. Target I8 (A's CRC32 changes, since B overwrote its
    run). I6, once it lands, stays green, since reclaim still happens.
  - **V4h**: `sfs_freelist_save` writes in place, to the block the on-disk
    superblock names. Target I9.
  - **V4i**: `sfs_txn_commit` writes the journal before it saves the list,
    and replay ignores `free_list_blk`. Target I10.
  - **V4k**: `sfs_write_super` saves the list again, as today. Target
    I10b: the superblock names the pre-transaction list.
  - **V4j**: each description keeps its own copy of the handle, as today.
    Target I11: the second write allocates a second chain.
  - **V4n**: rename does not rekey the inode. Target I13 (the new A reads
    "old").
  - **V4o**: `vfs_read_dev` recomputes the key from `fs->ident`. Target
    I14 (the read misses the dirty pages).
  - **V4p**: `fat32_truncate` calls `dirent_update` for an orphan. Target
    I4b (B's entry is overwritten).
  - **V4q**: `sfs_unlink` ignores the name-only flag. Target I1b (B reuses
    A's run).

#### P2 amendment A (Dec 11): the SFS orphan list, in the superblock and in the journal

The operator's answer to §4 question 1 (7600369636) puts the orphan list "in
the journal"; the text above puts it in the superblock. P2 builds both, and
this is why neither one alone is safe.

- **The superblock alone is wrong after a replay.** A transaction commit
  writes the journal, then the superblock (`sfs.c:369`, then
  `sfs_write_super`). If the superblock write is lost, mount replays the
  journal's root (`sfs.c:1339-1352`) but would keep the old superblock's
  list, which does not match that root:
  - if the transaction orphaned a file (unlink with an open fd), the
    replayed root has no name for it and the old list does not name it
    either, so its blocks leak;
  - if the transaction held an orphan's last close, the replayed root has
    its blocks free, but the old list still names it, so the orphan pass
    frees them a second time, after a later allocation may have reused
    them.
- **The journal alone is lost after a clean commit.** Mount reads the
  journal record only when `txn_id > generation` (`sfs.c:1346`), that is,
  only when the superblock write was lost; a plain commit (`sfs_commit`)
  writes no journal at all. A list kept only there would be ignored at
  the next clean mount, and the orphans would leak.

So:

- **Superblock.** Two new fields taken from `reserved` (3,736 B become
  3,464 B): `free_list_alt` (u64, as P2 already states) and the orphan
  list, `orphan_count` (u32), a u32 pad, and `orphans[32]` (u64 inode
  numbers), 264 B. An old image reads zeros there: no orphans, no
  alternate list block. Every commit, plain or transaction, publishes the
  list with the root in the one superblock write. (The superblock has a
  `checksum` field, but SFS never sets or checks it; see the
  publication-failure paragraph above.)
- **Journal record.** The record keeps `SFS_JOURNAL_MAGIC` and its CRC
  over the first 40 bytes unchanged, so a kernel from before P2 still
  replays the root of a record P2 wrote. The new fields go in the
  record's `reserved` bytes with a second CRC of their own:
  `ext_magic` (`"SJX1"`), `ext_crc32`, `free_list_blk`, `orphan_count`
  and `orphans[32]`. Replay uses the new fields only when `ext_magic` and
  `ext_crc32` are both valid; a record from before P2 has zeros there and
  replays as today, root and counters only: the crash case where the
  journal write landed and the superblock write did not, under a pre-P2
  kernel, replays exactly as it does today. Widening the first CRC
  instead would make a pre-P2 kernel drop a P2 record, and a P2 kernel
  drop a pre-P2 one (CodeRabbit on #189, 4880682041).
- **Mount.** After any replay, the orphan pass walks the list. For each
  inode number it frees the extents and the inode block through
  `free_run`, then empties the list and commits once. The list is always
  published by the same write as the root and the free list it matches
  (the superblock, or on replay the journal record), so the published
  list never names an inode that the published root has already freed.
  A pass cut short by a crash runs again from the start against the same
  state, and no block is freed twice. (The `SFS_KEY_INODE | ino` record
  of a freed inode stays in the tree, as `sfs_unlink` leaves it today;
  the orphan pass does not rely on it.)
- **More than 32 open orphans** at once: the 33rd and later are kept in
  memory only and freed at their last close as usual. A crash leaks their
  blocks (a leak, never a double free). The VFS prints
  `[sfs] orphan list full` once per mount. This is a recorded limit, not
  gated.
- **Old kernels.** A pre-P2 kernel that mounts a P2 image ignores the
  new fields, and its first commit zeroes them, since `sfs_write_super`
  starts from a zeroed block (`memset`, `sfs.c`). The orphans' blocks then
  leak, and the old alternate free-list block leaks once when a P2 kernel
  next allocates a new one. Neither case frees a block a file still uses.
  The old kernel writes the free list in place, as it does today.

New gate arms (same self-test, `sfs_selftest_journal`):

- **I12** (bit 128): create file A with 64 KiB of seeded bytes and commit.
  Take an in-kernel reference on A's inode, as an open fd would, and unlink
  A, so it becomes an orphan. Simulate the crash as step (3) does: no last
  drop, no further superblock write. Remount. The orphan pass must have
  run: the loaded free list holds A's 16-block run and its inode block,
  and `orphan_count` reads 0. Before remount, the step checks that
  `orphan_count` is 1 on disk and fails with its own reason if not, so
  the arm cannot pass vacuously.
- **I12b** (bit 256): create A and commit. In a transaction, take a
  reference on A's inode and unlink A, then run the commit up to and
  including the journal write and write no superblock. Remount, so replay
  runs. The orphan pass must free A: the loaded free list holds A's run
  and its inode block, and `orphan_count` reads 0. Before remount, the
  step checks that the on-disk superblock's `orphan_count` is still 0 and
  the journal's is 1, and fails with its own reason if not.

New mutants:

- **V4l**: mount skips the orphan pass. Target I12 (A's blocks are not in
  the free list).
- **V4m**: replay ignores the journal's orphan fields and keeps the
  superblock's list. Target I12b (the superblock's list is empty, so A's
  blocks leak). I12 stays green, since it replays nothing.
- The double free in the second case above is not gated: showing it needs
  the journal to carry the list without its matching root, which no
  single mutant of this design produces. It is recorded as not gated.

Before P2's code commit this amendment is reported on #45, as §4's
operator-answers note requires.

#### P2 amendment B (Dec 11): P2 lands as three PRs, P2a, P2b and P2c

P2 as written has seventeen gate arms and seventeen mutants. One PR that
large cannot be reviewed or bisected well, so P2 lands in three PRs, in the
order its own text already requires (the reclaim lands only with or after
the copy-on-write free list). Nothing in P2's design changes; the split
only decides which PR carries which part. This was decided under the
"take the safest option" rule of 7600369636 and is reported on #45.

- **P2a, SFS free-list safety** (kernel only; no VFS change):
  - the pending list (`pending_runs`), moved into `free_runs` only after the
    superblock write succeeds; `sfs_txn_abort` clears it;
  - the copy-on-write free list (`free_list_alt`), saved exactly once per
    commit, and `sfs_write_super` no longer saves it;
  - the journal record's second area (`"SJX1"`, its own CRC) carrying
    `free_list_blk`; replay installs it;
  - `wr_block` and `sfs_barrier` return the device result; a failed
    save, journal write or superblock write returns `-EIO` and sets
    `c->failed`;
  - `sfs_unlink` queues its frees only after the tombstone `bt_insert`
    succeeds.
  - The superblock fields and the journal's second area are laid out in
    full in P2a, as amendment A gives them: `free_list_alt`,
    `orphan_count`, the pad and `orphans[32]`. P2a always writes
    `orphan_count` 0. So P2c changes no on-disk layout.
  - Arms I8, I9, I10, I10b (bits 8, 16, 32, 64 of `sfs_selftest_journal`);
    mutants V4g, V4h, V4i, V4k. Each new step prints its own line, so
    each mutant's red is visible on its own arm, not only as the journal
    line's `FAIL`.
- **P2b, the inode table and orphans:** `struct vfs_inode`; one handle per
  file; the unlink rekey; the rename rekey; the inode's key used by every
  cache operation; the `dirent_clus` guard; `O_TRUNC` through
  `vfs_truncate`; `fat32_truncate` to 0; the `release` op and the
  name-only unlink flag. Arms I1, I1b, I2, I3, I4, I4b, I5, I7, I11, I13,
  I14; mutants V4, V4b, V5, V4c, V4d, V4f, V4j, V4n, V4o, V4p, V4q.
  Until P2c, a crash with an SFS orphan open leaks its blocks, the same
  recorded limit FAT32 has; it never frees a block a file still uses.
- **P2c, reclaim and the orphan list:** `sfs_truncate` frees what it drops
  (I6, V4e); the orphan list is filled, published and walked at mount
  (amendment A: I12, I12b, V4l, V4m).

Each of the three is its own PR off `dev/phase1`, with its arms and mutants
shown red in CI before merge.

**P2a.1 (Dec 11, Codex on #192): a failed mount answers `-EIO` on create
too.** Once `c->failed` is set, `sfs_do_create` returns `-EIO`, but
`sfs_create` turned every nonzero result into `-ENOSPC`. A create whose
intermediate directory fails mid-walk lost the error too: `sfs_walk`
returns -1, which `sfs_create` maps to `-ENOENT`. Every other SFS entry
point (write, truncate, unlink, rename, set_tag) already checks
`c->failed` first. `sfs_create` now does the same: `-EIO` up front, `-EIO`
when the walk fails with `c->failed` set, and `-EIO` passed through from
`sfs_do_create`. The other failures keep their codes (`-ENOENT` for an
unresolvable path, `-ENOSPC` for no inode or extent or a name clash). Not
gated: no harness fails a device write (the same limit P2a records).

**P2a.2 (Dec 11, CodeRabbit review 6292463573 on #192).** Eight findings;
six change the design or the gate, one is kept as designed with a log line,
one is declined.

1. *Gate names.* The four P2a sentinels are in `smoke-fs`,
   `smoke-fs-sfs-rw` and `smoke-fs-liveness` (`Makefile`), not
   `smoke-fs-rw`; the records are corrected.
2. *A failed mount serves the last published state.* A mutation replaces
   `c->root_btree` before it publishes; when the publish fails, reads went on
   seeing the unpublished root (an unlinked file absent, a created one
   present) though no superblock names it. The context now keeps the last
   published root and counters (`pub_root`, `pub_next_free`,
   `pub_next_inode`), set at mount (after a replay, from the replayed
   record, which is itself published) and after every successful superblock
   write. Every failure in `sfs_publish` restores them and drops the pending
   runs (a leak, never a reuse, as before). The B-tree is copy-on-write, so
   restoring the root is the same three assignments `sfs_txn_abort` makes.
   The next mount still decides whether the failed commit reached the disk
   (the cases above); this mount shows only what it knows is on disk. Not
   gated: no harness fails a device write.
3. *Declined: retrying buffered writes after a failure.* The failed state
   stays fail-stop, cleared only by a new mount, as written above: this
   mount does not write to a device that failed it. The loss is not
   silent: write-back errors reach `fsync`, `sync` and unmount, and unmount
   keeps the mount and its pages while write-back fails (A3.13).
   `vfs_txn_abort` drops buffered pages because the caller asked to discard
   the transaction. Recorded limit: data written to a buffer and not written
   back before the failure does not reach this mount's disk; the caller
   learns it from `fsync`, `sync` or unmount.
4. *A damaged second area is not a pre-P2 record.* Replay treated a record
   whose `SJX1` area failed its CRC like a record from before P2: it
   installed the record's root with the superblock's list, which can name
   runs that root uses. A record is now pre-P2 only when `ext_magic` is not
   `SJX1`. With the magic present and the area's CRC, or its list block,
   invalid, the record is not replayed and the superblock's root and list
   stand, a pair published together. (Both areas lie in the record's first
   512 bytes, so a torn sector write does not separate them; this is media
   damage.) Not gated.
5. *Kept, with a line: a failed replay checkpoint.* When the superblock
   write that checkpoints a replay fails, the mount sets `c->failed` and is
   kept: reads serve the replayed state, which the journal holds on disk,
   and every write returns `-EIO`. Failing the mount would hide readable
   data. The mount now prints `[sfs] replay checkpoint failed: writes
   return -EIO until remount`, so the state is visible. Not gated.
6. *I8 must reach its steps.* The arm now requires `sfs_txn_begin`, the
   unlink of A8, the write of B8 as one 16-block run, and `sfs_txn_abort`
   to succeed before it compares A8's CRC; otherwise it prints `txnfree
   FAIL reason=steps`.
7. *I9 must reach the crash point.* The arm requires the unlink to succeed,
   A9's data run to be among the freed runs in memory (pending or free),
   and `sfs_publish(..., SFS_CRASH_AFTER_SAVE)` to return 0 before the
   remount checks; otherwise `cowlist crash FAIL reason=steps`.
8. *I10 and I10b keep a known free run.* Before the transaction, D (32 KiB,
   one 8-block run) is written and unlinked in a plain commit. The
   allocator is exact-fit and nothing in the step asks for 8 blocks, so D's
   run stays free. After the remount the loaded list must hold D's run and
   must not hold B's. A loader that drops every entry now fails both arms.
   New mutant V4r: `sfs_freelist_load` loads nothing; expected red on I10
   and I10b.

**P2a.3 (Dec 11, CodeRabbit 4882882397 on #192; replaces P2a.2 item 4).**
`ext_magic` lies outside both CRCs. Damage to those four bytes alone made
a P2 record look like a pre-P2 one, and the pre-P2 path replayed the root
with the superblock's list, which can name runs that root uses (in the I10
crash it names C's run, which B now holds). No check on the magic can tell
damage from a genuine pre-P2 record, so the rule no longer depends on it:

- A record whose base CRC is valid and whose second area is valid (magic,
  CRC, and a list block below the record's `next_free`) replays its root
  with the list it names, as before.
- Any other record with a valid base CRC (magic absent or damaged, area
  CRC bad, list block invalid) replays its root and counters with **no**
  free list: the in-memory list is emptied and `free_list_blk` set to 0
  before the checkpoint, so the superblock names no list. Every run free
  at that point leaks (bounded, never a reuse); the next save allocates a
  list block afresh. This also covers genuine pre-P2 records, which before
  P2a carried the same pairing hazard.
- P2a.2 item 4 (do not replay when the magic is present but the area is
  damaged) is withdrawn: the base CRC vouches for the root, and replaying
  without reclamation keeps the committed transaction at no reuse risk.

Gate: new self-test step (8), arm I10c, bit 128: the I10 crash, then the
record's `ext_magic` is overwritten on disk, then a remount. B must read
back intact (the root replayed), neither B's run nor its inode block may be
in the loaded list, and the superblock must name no list. Sentinel
`[sfs] cowlist nomagic ok=1` in `smoke-fs-sfs-rw`, `smoke-fs` and
`smoke-fs-liveness`. Vacuity: on the tree before this note, the damaged
record takes the pre-P2 path and loads the superblock's list, which holds
C's run, the run B now uses, so the arm is red there. New mutant V4s: the
pre-P2 path keeps the superblock's list; expected red on I10c only.

**P2a.4 (Dec 11, CI run 48710334442 on #192, shard 2).** `smoke-part`
failed on `7496cfa` with `[part] trace plain=DDDDFSF txn=LFJFSF`. The
pins are `plain=DDDLFSF txn=FJLFSF` (DDR-1143 §10.2). Two causes, both
from P2a, and both present since its first code commit; I had not run
`smoke-part` locally:

1. The trace device in `kernel/main.c` labels a write `L` only when it
   lands in the one list block it read from the superblock after the
   warm-up commit. P2a alternates between two list blocks, so the next
   save lands in the other one and prints as `D`.
2. P2a saves the list before the journal record, because the record now
   names the list block (P2a, copy-on-write list). The transaction window
   therefore starts with the list save and its barrier: `L F J F S F`,
   not `F J L F S F`.

Decision:

- The classifier labels a write `L` when it lands in the recorded list
  block **or** when the block written starts with the list magic
  (`SFS_FREELIST_MAGIC`, moved from `sfs.c` to `sfs.h` so both use one
  definition). The block layout stays the primary rule; the magic covers
  the alternate block, whose number the superblock never names.
- The pins become `plain=DDDLFSF` (unchanged) and `txn=LFJFSF`. The new
  transaction pin is stricter than the old one for what P2a needs: the
  list block, which the record now names, must be written and flushed
  before the record (`L F J`). The old pin `F J L` would now mean a
  record naming a list block that is not yet durable. Data written before
  the window is still flushed before `J`: the same barrier covers it.
- DDR-1143 §10.2's table gets a note that the transaction pin changed here.

Vacuity: on `7496cfa` the line reads `plain=DDDDFSF txn=LFJFSF`, so the
new `plain` pin is red there (cause 1). On the pre-P2a tree the line
reads `txn=FJLFSF`, so the new `txn` pin is red there.

Mutant V4t: drop the barrier in `sfs_journal_write` before the record is
written. Expected `txn=LJFSF`: red on `smoke-part` only. V4i (journal
before save) also changes the order; it is expected red on `smoke-part`
as well as on its SFS arms.

**P2a.5 (Dec 11, CodeRabbit review 6293026893 on #192).** A failed mount
still admitted buffered appends. `sfs_defer_reserve` is the VFS's question
"may this append wait in the append buffer" (DDR-1190 A3.17), and it did
not check `c->failed`. After an unrelated publish failure, a one-byte
append at EOF was taken into the buffer and `write` returned 1. The later
`fsync` answers `-EIO` and keeps the buffer, so nothing is lost silently,
but the mount accepted data it can no longer persist. That contradicts the
fail-stop latch (P2a.2 item 3). `sfs_defer_reserve` now returns `-EIO`
first when `c->failed` is set. Every VFS caller treats a negative answer
as "do not buffer" (`kernel/fs/vfs/vfs.c`: the new-buffer path returns 0
and the write goes to `sfs_write`, which answers `-EIO`). Healthy mounts
are unchanged. Not gated: no harness fails a device write (the same limit
as P2a.1).

Size: the check alone put the `LOCKDEP=1` build's `.text` 23 B past a
4 KiB boundary (1,901,016 B against the 1,900,544 B gate). The journal
self-test, `sfs_selftest_journal` (3,881 B, run only by the self-test
gates), is now compiled with `__attribute__((minsize))`. That makes it 54 B
smaller and brings `LOCKDEP=1` back to 1,896,920 B, with 25 B of `.text`
slack. Its behaviour is unchanged; the five arms and their sentinels are
the check. The size question for P2b (#45, 7604548717) is now more
pressing: the next kernel change of any size will likely need it answered.

#### P2b.1 (Dec 13): how P2b is built

P2b's behaviour is the P2 text above; this note fixes the choices that text
leaves open, so the code and the gate can be checked against one record.
The size question that held P2b (#45 7604548717) is settled: DDR-1215 P1
moves the crypto probes out of `kernel.bin`, which leaves about 160 KiB under
the `LOCKDEP=1` gate.

**Which handles are inodes.** Only files opened through a description
(`sys_open`, so every user fd) get an inode. Kernel callers of `vfs_open` and
`vfs_create` (the boot self-tests, `exec`, the vault, the installer) keep a
private `struct vfs_file`, as before, and hold no reference: there is no
`vfs_close`, so they cannot drop one. An unlink of a file that only a kernel
caller holds frees it at once, as today. A `MAP_SHARED` file object keeps its
copy too; that is safe because `unlink`, `rename` and an `O_TRUNC` open of a
mapped file already return `-EBUSY` (DDR-1178 A4.2, `path_busy`/`file_busy`).

**The structures.**
- `struct vfs_file` gains `key` (the page-cache key) and `keyed` (1 when
  `key` is valid). A private handle has `keyed` 0. Every page-cache call
  (read, write, deferral, write-back, truncate, drop, the probe) takes the key
  from one helper: `key` when `keyed`, else `fs->ident`, as before. The cache's
  own copies of a handle (`pc_fh`, `pc_ab`) carry the field, so a rekey that
  updates them reaches write-back too.
- `struct vfs_inode` holds the one shared `struct vfs_file`, a reference
  count (one per description), an orphan flag and a list link. Each mount
  keeps a list of its inodes, changed only under the mount lock. A description
  now points at its inode's handle (`struct vfs_ofd.file` becomes a pointer);
  every call site that read `o->file.x` reads `o->file->x`.
- `sys_open` looks the file up into a local handle, then calls
  `vfs_ofd_open`, which, under the mount lock, finds the inode by
  (mount, key) or inserts one with the local handle and `keyed` 1. A second
  open of a file already open therefore shares the first one's size, first
  cluster and key (arm I11).

**The last close.** `vfs_ofd_put` drops the description; its last drop calls
`vfs_inode_put`, which takes the mount lock. The inode's last drop unlinks it
from the list; if it is an orphan it also drops the inode's cached pages (its
data is about to be freed, so they are not written back) and calls the
driver's `release`. Every caller of `fd_free` runs in thread context that may
sleep: the syscalls, `aether_rb_replay`, and `sched_free_tcb`, which the
reaper runs (it already does vmm teardown there). The lock order is the one
reads and writes already use: description lock, then mount lock.

**Unlink.** `vfs_unlink` looks the name up (as A3.11 already does) and
searches the mount's list for a live inode with that key. If one exists, has
references and the driver has `release`, the VFS:
- calls `unlink(ctx, path, 1)`: the new `name_only` argument. FAT32 writes the
  tombstone and frees no cluster; SFS writes the tombstone and queues no free.
  A driver with no `release` (pdrive; ext4 has no unlink) is never asked
  for `name_only` and keeps freeing at unlink (the P2 rule for a NULL
  `release`). The VFS still takes that inode off its key, as below, so a file
  created later in the freed slot never shares it; the old fd then reads
  whatever the slot holds, which is the A3.16 limit, now on pdrive only;
- marks the inode an orphan and gives it the mount's next private key (a
  counter with bit 63 set; no driver's ident sets that bit);
- moves its cached pages, write-back handle and append buffer to that key,
  and sets `gone` in the inode and in those copies (below);
- does not drop the pages (A3.14's discard is for a file nothing holds), so a
  dirty page is still read through the fd (I14).
Without a referenced inode the unlink is the old one, with `name_only` 0 and
the same discard.

**Rename.** After a successful `fs->rename`, the VFS opens the new name and,
if a live inode had the old key, moves it and its cache entries to the new key
and copies `dirent_clus` and `dirent_off` from the new handle. A destination
with a referenced inode is first orphaned exactly as an unlink of it would
(name-only unlink, then the orphan steps), so the rename itself replaces
nothing and frees nothing an open fd still reads. SFS keeps its
ident across a rename (the inode number is reused), so the move finds the
same key and does nothing; pdrive has no rename.

**O_TRUNC.** An existing file opened with `O_TRUNC` is truncated through
`vfs_truncate(o->file, 0)` on its inode; the unlink-plus-create path and the
DDR-782 comment go. The `file_busy` refusal stays. On SFS, `sfs_truncate`
still leaks what it drops until P2c (recorded above). ext4 refuses, as today.

**The orphan marker is a flag, not `dirent_clus` 0.** P2 says the VFS sets
an orphan's `dirent_clus` to 0 and FAT32 skips its entry update on 0. Built
that way, mutant V4p (`fat32_truncate` updates the entry of an orphan) cannot
be shown red on I4b: with the place zeroed, the update would write zeros at
offsets 20 to 31 of the sector "cluster 0" names (`clus_first_sector(0)`,
two clusters below the data area, inside the second FAT), not into B's
entry, and nothing a gate reads changes. So `struct vfs_file` gains `gone`
(1 for an orphan); the orphan keeps its old place, and `fat32_write`,
`fat32_truncate` and `fat32_cur_size` test `gone`. V4c (orphaning leaves
`gone` clear) then overwrites B's entry through a write (I4), and V4p
(`fat32_truncate` ignores `gone`) through a truncate (I4b), each on its own
arm, as P2 intends. The key is private either way, so the kept place never
names the orphan to a lookup.

**FAT32.**
- `fat32_write` skips `dirent_update` when `gone` is set.
- `fat32_truncate(f, 0)` frees the chain from `cookie`, sets `cookie` and
  `size` to 0 and updates the directory entry unless `gone` is set; any
  other length returns `-ENOSYS`.
- `fat32_cur_size` answers -1 (cannot vouch) for an orphan.
- `fat32_release(f)` frees the chain from `cookie`.
- `fat32_unlink(..., 1)` tombstones only.
- `free_units(ctx)`, a new optional op, returns `free_clus`, for arm I3.

**SFS.** `sfs_unlink(..., 1)` writes the tombstone and commits, queuing no
free. `sfs_release(f)` reads the inode named by `cookie` (its inode key
outlives the tombstone, as it does today), queues its extents and its inode
block with `free_run`, and commits. A crash before that commit leaks the
blocks (recorded above: the orphan list is P2c).

**The probe.** `SYS_PCACHE_PROBE` gains two read-only ops on the fd's mount:
`VFS_PC_FSKIND` (1 FAT32, 2 SFS, 0 other, from the driver's name) and
`VFS_PC_FREE` (`free_units`, or `-ENOSYS`). The call stays sovereign-only, so
the vfs probe is now spawned sovereign: it gains no authority beyond reading
these counts and the existing probe ops. The probe is spawned twice, rooted on
FAT32 (`VFSTEST`) and on SFS (`VFSTEST2`); each asks `VFS_PC_FSKIND` and runs
that filesystem's arms. The P1 arms O1 to O4 run in the FAT32 instance only,
unchanged.

**The arms, as built.** Each prints one `PRADYOS_VFS_<arm>` line with its
values; the gate `smoke-vfs` requires them.
- FAT32: I1 (8 KiB of pattern A; unlink; a new file C written with 8 KiB of
  pattern C, which `free_chain`'s lowered `free_hint` puts in A's freed
  clusters; then A's fd reads pattern A), I2, I3 (free count before the
  create equals the count after the last close), I4, I4b, I7, I11, I13, I14.
- SFS: I1b, I2, I5. I1b writes 16 KiB, not P2's 64 KiB: `sys_write`
  hands the VFS 4 KiB chunks, each an SFS extent, and an SFS file holds four
  inline extents, so a 64 KiB write stops at 16,384 bytes. B is written the
  same way, so under V4q its one-block requests take A's freed runs.
- The pins: I3's and I11's cluster counts are 16, the test image's 512-byte
  clusters for 8 KiB. Before each read that must come from the device the
  arm drops the mount's clean pages (`DISCARD`), after an `fsync`, because
  `DISCARD` also drops an unflushed append buffer.
- Seen while building the arms, not fixed here: a `read(2)` into an
  anonymous page that a `fork` had made copy-on-write in the parent returned
  `-EFAULT`. The FAT32 instance maps its buffers after O2's and O4's forks.
  This is a separate defect, recorded for its own item; it is not verified
  beyond this observation.
- Vacuity on the tree before P2b: I1, I1b and I2 read the new file's or
  reused bytes; I3 holds (unlink frees at once), so it guards the `release`
  call that P2b adds, and V5 shows it is not vacuous; I4, I4b and I13 change
  the new file's entry or read the moved file's bytes; I5 and I7 see the old
  size through the earlier fds (O_TRUNC reached a new file); I11 allocates two
  chains; I14 reads freed or reused clusters, or misses the dirty pages.
- The mutants are the P2 list's V4, V4b, V5, V4c, V4d, V4f, V4j, V4n, V4o,
  V4p and V4q, each with its P2 target arm, shown red in CI before merge.

**Recorded limits added by P2b.** An inode exists only for user
descriptions (above). pdrive keeps freeing at unlink, so an fd open on an
unlinked pdrive file keeps the A3.16 limit. `ftruncate` to a
non-zero length on FAT32 stays `-ENOSYS`. QEMU (TCG) only, not verified on
real hardware.

#### P2b.2 (Dec 14): a dropped append buffer leaves the shared size behind

**Failing artefact.** On `afaa935` (#197),
`build-and-boot (shard 7)` failed at `smoke-pagecache` (run 49191172812):
`PRADYOS_PC_R0 deferred=0`, while every other page-cache arm passed. The
same shard is green on the base `57f4efa` (run 49189613986).

**Values, measured locally** (TCG, the arm's terms printed): A's write
16, fsync 0, B's write 8, fsync 0, A's write at 40 returns 4, and the
reopened size is **44**. R0 expects 24 (DDR-1190 A3.23: "A's write was
deferred, and DISCARD dropped it").

**Mechanism.**
- Before P2b, A's handle was private. Its size (44 after the deferred
  hole write) died with it, and the reopen read the device's 24.
- With P2b, A and B share one inode, and B is still open across the
  reopen. `VFS_PC_DISCARD` calls `pc_drop`, which frees the append buffer
  holding `[24, 44)`. Nothing lowers the shared handle's size, so the
  reopen inherits 44 bytes the device does not hold.
- The same holds for any `pc_drop` of a buffer with bytes not yet sent.
  The only callers that can drop such bytes are `VFS_PC_DISCARD` (a test
  probe) and an unlink's drop of a file that is gone. Every other caller
  writes the mount back first, and a transaction disables caching.

**Fix.**
- When `pc_drop` drops an append buffer, the inode with that key (if one
  is open) has its size lowered to the device's size,
  `max(dend, base + sent)`. That is the device end `pc_ab_flush` uses when
  it reserves the rest again.
  - `base + sent` alone is wrong for an A3.18 tail buffer: it starts at
    the last page's start (`base` below `dend`) with `sent` 0, while the
    device already holds bytes up to `dend`. A first draft used it, and
    smoke-pagecache arm T went red locally (`PRADYOS_PC_T deferred=0`: the
    read at FILE_LEN + 3 was clamped to the page start). Fixed before any
    push.
- It never raises a size.
- It needs no device I/O: the values are read under `g_pc_lk`, and the
  inode is changed after that, under `g_ino_lk`.

**Why R0 is not changed.** Expecting 44 would accept a size that names
bytes no device holds.
- R0 still fails if the hole write went straight to the device: the
  device's size would then be 44.
- The unfixed tree is the check that R0 sees this. It went red in CI
  (run 49191172812) and locally. The fixed tree must turn R0 green with no
  other arm changing; arm T is the check on the tail-buffer case above.

#### P2b.3 (Dec 14): three Codex findings on #197

Codex reviewed `c4c1fce` (4908285839, 4908285845, 4908285855). Each was
checked against the code; the facts below are from the code, not a run.

**1. `fat32_truncate` freed the chain before the entry (P1, fixed).**
- It called `free_chain` and then `dirent_update`. A crash or a failed
  directory write between them leaves the entry naming clusters that are
  already free, and the next allocation can hand them to another file.
- `fat32_unlink` already orders it the safe way (entry first, DDR-1190
  A3.16). `fat32_truncate` now does the same: it updates the entry (unless
  the file is an orphan), returns the error untouched if that fails, and
  only then frees the chain and clears the handle. The worst interruption
  now leaks the old chain.
- Not gated: no gate injects a directory-write failure or a crash between
  two sector writes.

**2. An SFS rename over a held destination made two commits (P2, fixed).**
- P2b unlinks a held destination by name first (its own SFS commit), then
  calls `sfs_rename`. If the rename then fails (`-ENOSPC` from `bt_insert`,
  or `-EIO`), or the system stops between the two, the destination's name
  is gone and the source still has its old one. `sfs_rename` alone is one
  commit for both names (`sfs.c`, "ONE commit covers both changes").
- SFS does not need the first step: `sfs_rename` replaces the destination's
  entry and never frees the inode it named. A new driver flag,
  `rename_keeps_dst` (SFS only), makes `vfs_rename` skip the name-only
  unlink and orphan the held inode in memory after the rename succeeds. A
  failed rename now changes nothing.
- FAT32 keeps the first step: `fat32_rename` frees the destination's chain
  (`free_chain`) and removes the destination before it writes the source's
  new entry, by design (DDR-958 §6). A failure there leaves the state it
  always left.
- Limit, recorded: on SFS a destination replaced while held is not put on
  P2c's on-disk orphan list, so a crash before its last close leaks its
  blocks (never reuses them). That is the same as a rename over an SFS
  file nobody holds, which leaks today until P5 adds link counts.
- Gated in part: the success path stays under the existing rename arms
  (I13 on FAT32; D3S, which holds B open across an SFS rename, from P3).
  The failure path is not gated (no gate makes `bt_insert` fail).

**3. `st_ino` changes when an open file is unlinked or renamed (P2, not
changed).**
- True: `vfs_ident` returns the cache key, and an orphan takes a private
  key; a FAT32 rename moves the key with the entry.
- Codex asks for the file's original identity instead. That one is unique
  only while the file has its name: once A is unlinked and held, a new file
  can take A's freed FAT32 slot or SFS inode number, and so A's original
  identity, while A is still open. Two live files would then share
  `st_dev`/`st_ino`.
- musl's `ld.so` treats equal `st_dev`/`st_ino` as one library
  (`sys_file.c:156`), so a shared value is the worse error. The key is
  unique among live files by construction.
- Recorded as a limit: an open file's `st_ino` changes when it is unlinked
  (P2b) or renamed on FAT32 (FAT32's identity follows its entry, as before
  P2b). A stable and unique number needs an identity allocator; it is not
  in P2b.

#### P2b.4 (Dec 14): five CodeRabbit findings on #197

CodeRabbit reviewed `105cec2` (review 6324706139). Each finding was checked
against the code; the facts below are from the code, not a run.

**1. `fat32_truncate` order (4908335803).** The same finding as Codex
4908285839; fixed by P2b.3 item 1.

**2. A failed rename can remove a held destination (4908335832, fixed in
part).**
- On SFS, P2b.3 item 2 already removed the separate name-only unlink.
- The finding's second case is real on every driver: `vfs_rename` wrote the
  mount's deferred writes back *after* the held destination's name-only
  unlink, so a failed write-back returned an error with the destination
  already unnamed. The write-back and the cache drop now run first, before
  the source and destination are opened; a failed write-back returns with
  nothing renamed or unlinked. Nothing writes in between: the mount lock is
  held throughout.
- FAT32 keeps the name-only unlink before `fat32_rename`, because
  `fat32_rename` frees the destination's chain itself (DDR-958 §6) and the
  held file still reads it. A failure inside `fat32_rename` after that
  unlink leaves the destination unnamed and its data readable until the
  last close. Recorded as a limit; an atomic FAT32 replace is not in P2b.
- Not gated: no gate makes the write-back or the driver's rename fail.

**3. `ino_shrink` misses orphans (4908335811, fixed).**
- `ino_find` skips orphans, and an orphan's append buffer carries its
  private key. A drop of that buffer left the orphan's shared size above
  what the device holds, and `SEEK_END` read it.
- `ino_shrink` now matches the key exactly over the whole list, orphans
  included. Keys stay unique: a live key is a driver identity (bit 63
  clear), a private key is `(1<<63) | ++okey`, issued once per mount.
  `ino_find` keeps its orphan exclusion (open, unlink and rename rely on it).
- Not gated: no gate drops an orphan's buffer with unsent bytes.

**4. Transaction abort after a held-file unlink (4908335826, fixed by
refusal).**
- `vfs_txn_abort` restores the driver's saved root, which names the file
  again, but the VFS inode stays an orphan, so its last close calls
  `release` and frees blocks a name still uses. The same holds for a rename
  over a held destination inside a transaction.
- The one transaction caller (`kernel/main.c`, the `/T.TXT` boot check)
  never unlinks. The safest change is to refuse: while the mount has a
  transaction open, `vfs_unlink` of a held file and `vfs_rename` over a held
  destination return `-EBUSY` before anything changes. Restoring orphan
  state on abort needs a per-transaction list and is not in P2b.
- Not gated: no gate unlinks inside a transaction.

**5. SFS `O_TRUNC` leaks the old storage (outside the diff, fixed).**
- P2b made `O_TRUNC` on an existing file call `sfs_truncate` on the shared
  inode, instead of unlink and create. `sfs_truncate` writes a new inode
  and never queues the old extents or the old inode block, so every
  rewrite of a nonempty file leaks them; the old unlink path queued them.
- This was planned for P2c (P2c.1, arm I6, mutant V4e). It moves into P2b
  so P2b does not leak on its own: the same code, unchanged. The old runs
  are captured before the inode is rewritten and passed to `free_run` only
  after the new inode's `bt_insert` succeeds; they stay pending until the
  commit publishes, and `free_run` still queues nothing while a snapshot
  exists. A failed insert or commit queues nothing.
- Gated when P2c lands (arm I6, mutant V4e); not gated by P2b alone.

#### P2b.5 (Dec 14): `sfs_rename` restores the root after a failed insert

CodeRabbit (4908451420, on the thread of 4908335832) checked `1e741dc`. P2b.3
item 2 says a failed SFS rename changes nothing; that was not true of
`sfs_rename` itself. Checked against the code:
- `sfs_rename` makes two `bt_insert` calls: the new name onto the inode,
  then the old name's tombstone. `bt_insert` is pure copy-on-write. It
  writes new blocks and sets `c->root_btree` only on success.
- If the second insert fails (`pmm_alloc_page` returns 0), the function
  returns `-1` with `c->root_btree` already naming the inode under both
  names. Nothing restores it, so the next commit of any other operation on
  the mount publishes the inode with two names and no link count (DDR-956's
  code; older than P2b).
- Fix: `sfs_rename` saves `root_btree` and `next_free` before the first
  insert and restores both if either insert fails. That is safe because
  the old root's blocks are never written in place. A block either insert
  took from the in-memory free-run list is not returned: the restore
  covers `root_btree` and `next_free`, not the list. When the second insert
  fails, the first insert's blocks from the list leak too. The leak is
  permanent once a later commit saves the shorter list; it is bounded by
  what the two inserts of one rename take. (CodeRabbit corrected the first
  text twice: 4908554856, it said the leak ended at the next mount;
  4908578990, it said only the failed insert's blocks leaked.)
- Not gated: no gate makes `pmm_alloc_page` fail inside `bt_insert`.

#### P2c.1 (Dec 14): how P2c is built

P2c is the third P2 PR (amendment B): `sfs_truncate` frees what it drops,
and the SFS orphan list of amendment A is filled, published and walked at
mount. It changes no on-disk layout: P2a laid out the superblock fields and
the journal's second area, and always wrote `orphan_count` 0.

**Truncate reclaim (I6, V4e).** `sfs_truncate` reads the old inode before it
rewrites it. Once the new inode's key is inserted (`bt_insert` succeeded),
it queues the old data extents and the old inode block with `free_run`, and
commits. As in `sfs_unlink` (P2a), nothing is queued before the insert
succeeds, and `free_run` keeps the runs pending until a superblock naming a
root without them is on disk (P2a). Inside a transaction an abort drops them
(`sfs_txn_abort` empties `pending_runs`). `free_run` already skips while a
snapshot exists. This also ends the `ftruncate` leak DDR-866 has had.

**The orphan list in memory.** `struct sfs_ctx` gains three copies of the
list, each a count plus `orphans[SFS_MAX_ORPHANS]`:
- the current list;
- `pub_orphans`, the list the last superblock or replayed record on disk
  names. A failed publication restores it with the root (P2a.2).
- `saved_orphans`, the list at `sfs_txn_begin`. An abort restores it with
  the root.

Who changes the list:
- `sfs_unlink(..., name_only=1)` adds the inode number once the tombstone
  insert succeeds, and before its commit, so the commit that publishes the
  root without the name also publishes the list naming the inode. A full
  list (32) keeps the inode in memory only. That orphan is freed at its last
  close as in P2b, and leaks if a crash comes first. `[sfs] orphan list full`
  prints once per mount (recorded limit, amendment A; not gated).
- `sfs_release` removes the inode number from the list in the same commit
  that queues its runs. The published list therefore never names an inode
  whose runs the published free list holds.

**Publication.** `sfs_write_super` and `sfs_journal_write` copy the current
list into the fields P2a reserved. The journal's second-area CRC
(`ext_crc32`) covers them.

**Mount.**
- With no replay, the list comes from the superblock.
- A replay with a valid second area takes the record's list. A replay
  without a valid second area takes none: it already loads no free list
  (P2a.3), and its orphans leak.
- A count over 32 or an inode number of 0 is dropped (a leak, never a free).

After `pub_*` is set, the orphan pass:
1. Queues each listed inode's runs with `sfs_inode_runs` and `free_run`.
2. Empties the list.
3. Commits once and prints `[sfs] orphan pass n=<count>`.

A pass cut short by a crash runs again from the same published state; no
block is freed twice.

With P2c, unmounting an SFS mount while an orphan is open no longer leaks
for good: the published list names the orphan, and the next mount frees it.
FAT32 keeps the P2b limit.

**Arms.**
- **I6** (SFS, user probe, `PRADYOS_VFS_I6`):
  - `free_units` for SFS is the blocks above `next_free` plus the blocks in
    `free_runs`. These are the blocks the allocator can hand out. Pending
    runs are excluded until published, which the arm's `fsync` forces.
  - The arm notes the count, then 20 times writes 16 KiB of xorshift bytes
    (the SFS file limit the P2b arms use), calls `fsync`, and reopens the
    file with `O_TRUNC`.
  - The DDR's plan of 64 KiB per cycle does not fit an SFS file written
    through the VFS (4 inline extents, one per 4 KiB chunk; P2b.1).
  - Without the reclaim, each cycle leaks at least the 4 data blocks and
    the truncated inode block. The bound is the fixed tree's measured
    drift plus a margin; P2c.2 records both before the code commit.
- **I12 and I12b** (kernel self-test `sfs_selftest_journal`, bits 256 and
  512): bit 128 is already I10c (P2a.3), so these two take the next bits.
  Each is set up as amendment A gives it, with `sfs_unlink(c, A, 1)` for
  the held unlink:
  - **I12** ("[sfs] orphan pass ok="). Before the simulated crash, the
    on-disk superblock must name one orphan, or the arm prints
    `reason=list`.
  - **I12b** ("[sfs] orphan replay ok=") crashes with
    `SFS_CRASH_AFTER_JOURNAL`. Before remount, the superblock must name no
    orphan and the journal one, or it prints `reason=steps`.
  - After the remount, both check the following, then print their line:
    - A's run and its inode block are in the loaded free list;
    - the on-disk superblock names no orphan.

**Mutants.**
- **V4e**: `sfs_truncate` queues nothing. Target I6.
- **V4l**: mount skips the orphan pass. Target I12; I12b goes red too.
- **V4m**: replay ignores the record's list and keeps the superblock's.
  Target I12b; I12 stays green.

#### P2c.2 (Dec 14): the I6 bound, measured

I6 was run locally (`make smoke-vfs`, QEMU TCG) on the P2c code before the
code commit, three times on the fixed tree and once with V4e applied.

| Tree | `drift` (blocks, 20 cycles) |
|---|---|
| fixed, run 1 | 282 |
| fixed, run 2 | 282 |
| fixed, run 3 | 282 |
| V4e (truncate queues nothing) | 377 |

- The drift is the same on every run: the arm's writes are deterministic.
- The V4e excess is 95 = 19 × 5. The first `O_TRUNC` truncates the empty
  file `open_new` made, so it frees nothing. Each of the other 19 frees 4
  data blocks and the old inode block. This matches the mechanism P2c.1
  names.
- **Bound: `I6_BOUND` = 330.** That is 48 above the fixed drift and 47
  below V4e. If a later change moves the fixed drift past 330, I6 goes red;
  re-measure and re-record here. Never raise the bound without that.

**The 282 residual is an open leak.**
- [Certain, from the code] `free_run` is called only from `sfs_truncate`,
  `sfs_unlink`, `sfs_release` and the orphan pass.
- Every `sfs_write` copy-on-writes the inode block and the B-tree nodes on
  its path (`alloc_block`). The old copies are never queued, so each write
  leaks them: about 14 blocks per cycle here.
- P2c does not fix this. It is a separate defect, outside P2c's scope
  (one feature per PR), and I6's bound does not claim the file system leaks
  nothing.
- The fix (queue the replaced inode block and B-tree nodes at commit) is
  listed for the C2.2 work after P5. It needs its own design, because a
  replaced node can still be named by the published root until the next
  superblock is on disk; `free_run`'s pending list already handles that
  case.


#### P2c.3 (Dec 15): three review findings on #200

**1. A held rename destination is not on the orphan list (Codex, 4928853363).**
- [Certain, from the code] `vfs_rename` lets `sfs_rename` replace a held
  destination's name in one commit (P2b.3), then orphans its inode in
  memory. `sfs_rename` does not know the destination is held, so the list
  on disk never names it. A crash before its last close leaks its runs,
  which is the leak P2c.1 exists to end.
- Fix: the `rename` op gains P5.1's `dst_held` argument now, with P5.1's
  meaning (1 when an open description holds the destination). `vfs_rename`
  passes its `dheld`. When `dst_held` is set and the replaced destination
  is a file, `sfs_rename` adds its inode to the orphan list after both
  inserts succeed and before its one commit, through the same helper
  `sfs_unlink` uses (`sfs_orphan_add`, P5's name). A failed insert adds
  nothing. FAT32 ignores the argument: `vfs_rename` unlinks a held FAT32
  destination first (its `rename_keeps_dst` is 0).
- An unheld destination keeps the P2b behaviour (its storage leaks until
  P5.1 frees it in the rename's commit); P2c does not widen to that.
- **Arm I12c** (kernel self-test, bit 1024, `[sfs] orphan rename ok=`):
  format; write A12 and B12 (64 KiB each); `sfs_rename(c, "B12", "A12", 1)`;
  the on-disk superblock must name one orphan, or the arm prints
  `reason=list`. Crash (unmount with no last close), remount. Then A12's
  run and inode block are in the loaded free list, B12's run is not, and
  the on-disk superblock names no orphan.
- **Mutant V4r**: `sfs_rename` ignores `dst_held`. Target I12c
  (`reason=list`); I12 and I12b stay green. Vacuity: on the unfixed tree
  the superblock names no orphan after the rename, so I12c is red there.

**2. A failed run read drops the orphan record (CodeRabbit, 4928910179).**
- [Certain, from the code] `sfs_inode_runs` returns 0 both when its page
  allocation fails and when the inode has no runs to read. The mount's
  orphan pass then empties the list, and `sfs_release` removes the entry,
  so a transient allocation failure turns a recoverable orphan into a
  permanent leak.
- Fix: `sfs_inode_runs` returns -1 when its page allocation fails. The
  orphan pass keeps each entry whose read returned -1 and removes the rest;
  `sfs_release` leaves the entry on the list and frees nothing. The next
  mount's pass retries it. An inode block that cannot be read still gives
  0 runs and the entry is removed (a leak, never a free of the wrong
  blocks; DDR-762-v2's rule). `sfs_unlink` of an unheld file treats -1 as
  no runs, as before.
- Not gated: the gate cannot make `pmm_alloc_page` fail at that call.

**3. I6 ignores a failed `fsync` (CodeRabbit, 4928910189).**
- [Certain, from the code] A failed `SYS_FSYNC` leaves the cycle's runs
  pending, so the drift would be measured on an unpublished free list. The
  arm now counts it in `bad`, which the sentinel requires to be 0.

#### P2c.4 (Dec 15): the second allocation on item 2's path

CodeRabbit's follow-up on item 2 (4929222622) is real. [Certain, from the
code] `sfs_inode_runs` reads the inode through `inode_block_of`, which calls
`bt_search_root`; that function allocates its own page and returns -1 both
when the allocation fails and when the key is absent. `inode_block_of_root`
turns either into 0, so an allocation failure there still reads as "no
runs" and drops the orphan, the same leak item 2 closed one call higher.
- Fix: `bt_search_root` returns `-ENOMEM` when its page allocation fails and
  -1 when the key is absent. Every existing caller tests `!= 0`, so each
  keeps its behaviour. `sfs_inode_runs` does its own lookup through
  `bt_search_root` and returns -1 on `-ENOMEM`, as for its own page.
- Not gated, as item 2: the gate cannot make that allocation fail.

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
- **A cache hit becomes a handle without a walk** (CodeRabbit on #189,
  4879305416). If P2's inode table already holds the ident, the hit takes
  the handle from that inode. Otherwise a new driver op,
  `fs->open_ident(ctx, ident, &vfs_file)`, builds the handle from the ident
  alone:
  - FAT32: the ident is the directory entry's place (`fat32_ident`,
    `fat32.c:800`). `open_ident` reads that one entry for the first cluster
    and the size.
  - SFS: the ident holds the inode number, and the inode block is found
    through `inode_block_of`.
  If the entry is gone, `open_ident` returns `-ENOENT` (on FAT32 the slot
  reads free or deleted). The cache entry is then dropped and the open
  falls back to a walk. That cannot happen while the cache drops entries on
  every name change, but it costs nothing to check. D1 counts directory
  walks, not `open_ident` calls, which are one entry read each.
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

#### P3.1 How P3 is built (design before code, Dec 17)

The first build of P3 was lost with its container before it was pushed; this
section is the design it is rebuilt from.

**Table.** Per mount, 32 direct-mapped slots, each holding (parent ident,
name of at most 40 bytes) to (child ident, is-directory), or a negative entry.
The slot is chosen by a hash of the parent and the name; a new entry replaces
whatever the slot held. The root directory is parent ident 0, which no
driver uses for a file: an SFS ident is an inode number (0 is a tombstone),
and a FAT32 ident is `ent_clus << 16 | ent_off` with `ent_clus >= 2`. The table
is read and written only with the mount lock held, so it needs no lock of its
own. `vfs_mount` and `vfs_unmount` clear the mount's slots.

**Driver ops** (both optional; a driver without them is not cached and keeps
whole-path `fs->open`):
- `lookup(ctx, dir, name, len, &child, &is_dir)`: one component in one
  directory. 0 on a hit, `-ENOENT` when the name does not exist, another
  negative value on any other failure (which is never cached). The child
  ident it returns is the one `fs->ident` gives for the opened file, so a
  hit can find the file's inode in P2's table.
  - SFS: `sfs_do_lookup` in the parent's directory, then `sfs_is_dir`.
  - FAT32: the directory's first cluster comes from its own entry (the root
    for ident 0), then `dir_scan`.
- `open_ident(ctx, ident, &vfs_file)`: the handle from the ident alone.
  `-ENOENT` if the file is gone, `-EISDIR` for a directory.
  - SFS: the inode's block through the B-tree's inode key, as `sfs_open` does.
  - FAT32: the one entry at the ident's place; a free or deleted slot is
    `-ENOENT`.

**Open.** `vfs_open` and `vfs_open_desc` (not create) walk the path one
component at a time through the table, calling `lookup` on a miss and
caching what it answers, `-ENOENT` included. A negative hit, or a file in the
middle of the path, fails the open as the driver's walk would. The final
component must be a file. Then:
- `vfs_open_desc` takes the inode from P2's table if it holds the ident,
  and calls no driver op at all;
- otherwise `open_ident` builds the handle. If it answers `-ENOENT`, the
  mount's table is cleared and the open falls back to `fs->open` (the check
  the design asked for; it cannot fire while every name change drops its
  entry).

A path with a `.` or `..` component, a component longer than 40 bytes, or
an empty component is not cached: it goes to `fs->open` unchanged.

**Dropping entries.** `vfs_create`, `vfs_open_desc` (create), `vfs_unlink`
and `vfs_rename` (both names) drop entries under the mount lock, before the
driver op:
- SFS (`nc_exact` set): the one (parent, name) entry. The parent is resolved
  through the table first. If it cannot be resolved (a missing intermediate
  that `sfs_create` would make), the whole table is cleared, since the new
  directory would turn a cached negative entry stale. Exact drops are safe
  on SFS because a name is its bytes, a file has one name until P5, and an
  inode number is never reused (`next_inode` only grows), so an entry keyed
  by a removed directory can never be reached again.
- FAT32 (`nc_exact` clear): the whole table. A FAT32 file answers to more
  than one spelling (case folding, and the 8.3 alias of a long name), so a
  negative entry for one spelling could survive a create under another.
  FAT32's unlink and rename refuse directories (`fat32.c:710`, `:784`) and
  its create makes none, so a directory's ident never changes under the VFS.
- `vfs_txn_abort` clears the whole table: an abort can undo a create.

**The gate's counters.** A probe op, `VFS_PC_NCWATCH` on an fd, names that
fd's file as the mount's watched ident and zeroes two counters: `looks`
(`lookup` calls that answered the watched ident) and `hits` (table hits that
answered it as the final component). `VFS_PC_NCLOOK` and `VFS_PC_NCHIT`
read them. Counting only the watched ident keeps other probes, which create
and remove files on the same mounts at the same time, out of the count.

**Arms** (run on both mounts; on SFS they print D1S, D2S, D3S):
- **D1**: open the file once, watch it, then 100 open/read/close cycles. The
  gate needs `ok=1 bad=0`, where ok is `hits + looks == 100` and
  `looks <= 5`. On a quiet mount the result is 100 hits and 0 lookups; the
  bound allows for another probe clearing a FAT32 table a few times. Under
  V8 (never fills) it is 0 hits and 100 lookups. A cache that is bypassed
  altogether gives 0 and 0, so the sum is checked too. FAT32 uses the
  image's `/DOCS/NOTE.TXT` (FAT32 create makes no directories); SFS creates
  `/D1D/D1.TXT`.
- **D2**: an open of a missing name fails (`miss=1`), a create of it
  succeeds, and a plain open of it then succeeds (`open=1`).
- **D3**: write "aaaa" to a, "bbbb" to b; open b and keep it open, so the
  cache holds b's entry and b's inode stays alive after the rename; rename a
  over b; open b and read it: "aaaa" (`a=1`). Expected
  `rename=0 held=1 a=1`.

**Mutants:**
- **V6**: create drops nothing (both create paths). Target D2 and D2S
  (`open=0`).
- **V7**: rename drops the old name's entry but not the new name's. Target
  D3S (`a=0`: the open of b returns the held old b). D3 on FAT32 stays
  green, because the old name's drop already clears the whole FAT32 table.
- **V8**: nothing is ever cached. Target D1 and D1S (`ok=0`, 100 lookups).

**Vacuity**, each arm on the tree its mutant makes: under V6 the stale
negative entry fails the third open; under V7 old b is an orphan still on
disk, so `open_ident` succeeds and returns its bytes; under V8 every open
calls `lookup`. On the tree before P3 none of the D lines exist.

**Not gated:** the fallback when `open_ident` answers `-ENOENT` (no tree
with correct dropping reaches it); the `.`/`..` and long-name bypass; the
32-slot replacement.

QEMU (TCG) only, not verified on real hardware.


#### P3.2 Mutant evidence: V6 is caught before D2 (CI and local, Dec 17)

- **V8** (`e->used = 0`): red in CI run 49963451024, only in `smoke-vfs`
  (shard 4), on its arms: `PRADYOS_VFS_D1 ok=0 bad=0 looks=100 hits=0` and
  `PRADYOS_VFS_D1S ok=0 bad=0 looks=100 hits=0`.
- **V7** (rename drops the old name's entry, not the new name's): red in CI run 49966891756, only in
  `smoke-vfs` (shard 4), on its arm: `PRADYOS_VFS_D3S rename=0 held=1 a=0`.
  D3 on FAT32 stays `a=1`: its drop clears the whole FAT32 table (P3.1).
- **V6** (create drops no cache entry): red in CI run 49966889211, but not on
  D2/D2S. Every shard and `smoke-lockdep` stopped at the first gate with
  `BIGWRITE FAIL: reopen`: a file just created is hidden by the negative
  entry its earlier lookup left. Each shard stops at its first failing gate,
  so `smoke-vfs` did not run. Locally (`build/gatelogs/scr-V6.log`) the vfs
  probe itself stopped right after I1B with `VFSTEST FAIL: reopen -2` in both
  runs, before any D arm.
- **What that shows.** The property V6 breaks (a create removes the
  negative entry) is gated, red in CI, by BIGWRITE and by the vfs probe's own
  reopen. D2 and D2S were never the arm that saw it: no boot under V6 reaches
  them. They stay as arms (they name the property and print the cache
  counters), recorded here as not shown red on their own.

#### P3.3 Failed reads are not names (CodeRabbit on #202, Dec 17)

Four findings on `189a5ef`, each checked against the code:

1. **FAT32 `ident_entry` decoded a failed read** (4957249105). `rd_data`
   ignores the device's result and returns the shared scratch buffer, which
   a failed virtio read leaves holding the previous sector. The whole-path
   walk compared names, so stale bytes could not pass as the file; the ident
   path checks only the entry's kind. Fix: `ident_entry` reads its sector
   itself and checks the result; a failed read is `-EIO` from both
   `fat32_lookup` and `fat32_open_ident`. `nc_step` caches only 0 and
   `-ENOENT`, and `nc_open` turns any other `open_ident` result into a
   failed open, so the failure is neither cached nor read as absence.
   `dir_scan` keeps `rd_data`: it compares names, as the old walk did.
2. **SFS cached an allocation failure as a missing name** (4957249113).
   `bt_search` returns `-ENOMEM` without a page (DDR-1213 P2c.4);
   `sfs_do_lookup` turned that into -1 and `sfs_lookup` into `-ENOENT`, a
   negative entry. Fix: `sfs_do_lookup` returns `-ENOMEM` as it gets it
   (its other callers test `!= 0` and are unchanged), and `sfs_lookup`
   passes it on.
3. **SFS cached a directory as a file when the type read had no page**
   (4957249116). `sfs_is_dir` answers 0 for "not a directory", for "no
   page" and for "inode not found". Fix: `sfs_lookup` uses a new
   `sfs_kind`, which returns `-ENOMEM` for no page or a failed tree search
   and 1 or 0 otherwise; `sfs_is_dir` and its other callers are unchanged.
4. **A rename into its own subtree left a stale entry** (4957249126). The
   pre-rename `nc_drop(new_path)` walks the destination's parent through
   the old name and caches it again. Fix: after a successful driver rename,
   `vfs_rename` drops both names again. The pre-rename drops stay (the
   destination-unlink path depends on them).

5. **An SFS rename could displace another name** (CodeRabbit's review
   summary on `189a5ef`, architecture note 2). A directory record's key is
   the parent and the name's 32-bit FNV-1a hash. When the destination's key
   holds a live record with a different spelling, `sfs_do_lookup` of the
   destination fails its name check, the destination counts as absent, and
   `bt_insert` overwrites the other name's record: that file loses its only
   name and its inode is never freed (the bug predates P3). With the cache,
   the displaced name still opens from its entry, because the drops are by
   spelling. And `okey == nkey` with two different spellings returned 0
   without renaming anything. Fix: `sfs_rename` refuses with `-EEXIST`
   whenever the destination key holds a live record whose spelling differs
   (as `sfs_do_create` already refuses on any live record at the key), and
   `okey == nkey` is the no-op only when the spellings match. FNV-1a
   collisions are cheap to find: `HAM0P9` and `HA1C4B` both hash to
   `0xbf6187b4`.
   - **Arm D4S** (`smoke-vfs`, SFS run, after D3S): create `/HAM0P9`
     holding `keep`, create `/D4X.TXT`, open and close `/HAM0P9` (its entry
     is cached), rename `/D4X.TXT` to `/HA1C4B`, then open `/HAM0P9` and read
     it. Expected `PRADYOS_VFS_D4S r=-17 keep=1`. Vacuity: on `5bc5dbc` the
     rename returns 0 (the record is overwritten), so `r=0`.
   - **Mutant V7c:** `sfs_rename` skips the spelling check. Target D4S
     (`r=0`). D1 to D3S do not rename onto a colliding key, so they stay
     green.

**Not gated.** 1 to 3 need a failed device read or an allocation failure
at one exact lookup, which no gate can arrange today. 4 needs a directory
renamed into its own subtree; neither `sys_rename` nor `sfs_rename` refuses
that (POSIX says `-EINVAL`), and doing it on the gate's disk would leave a
directory cycle there. Refusing it is a separate change, recorded as a
follow-up. D1 to D3 and their mutants V6 to V8 are unchanged.

#### P3.4 The lookup's own directory scan reads through the cache (CodeRabbit on #202, Dec 17)

P3.3 item 1 kept `rd_data` in `dir_scan` because `dir_scan` compares names.
That reasoning holds for the whole-path walk and fails for the cache
(CodeRabbit 4957656278, on `8942eb3`). `fat32_lookup` calls `dir_scan`
itself. `rd_data` and `rd_fat` ignore the device's result, and a failed
virtio read leaves the shared buffer holding the previous sector
(`kernel/drivers/blk/virtio_blk.c`). So a failed directory-sector read can
make the scan hit a same-named entry in another directory, or miss, and a
failed FAT read can end or redirect the chain. Before P3 such a result
misled one open. `nc_step` now stores it as a positive or negative entry,
and it keeps answering after the device recovers, until the entry is
evicted or dropped.

Fix:

- `dir_scan` reads its directory sectors and its next-cluster FAT entries
  with checked reads, and returns `-EIO` when either read fails. It still
  returns 0 on a hit and -1 at the end of the directory.
- `fat32_lookup` returns that `-EIO`. `nc_step` caches only 0 and
  `-ENOENT`, so nothing is stored and the next lookup reads again.
- Every other `dir_scan` caller tests `!= 0` or `== 0` and is unchanged:
  `-EIO` reads as "not found" there, as before. A stale buffer could give
  them any answer before; now they get "not found". `rd_data`, `rd_fat` and
  `fat_next` stay unchecked for the other readers (file data, allocation),
  which P3 does not cache. Checking them all is the follow-up this record
  already names.

**Not gated.** It needs a failed device read during one directory scan,
which no gate can arrange today (there is no block-device fault
injection). D1 to D4S and mutants V6 to V8 and V7c are unchanged.

#### P3.5 A failed read is neither a name nor its absence (CodeRabbit on #202, Dec 17)

Two findings on `2bce02f`, both checked against the code.

1. **P3.4 let a failed scan through as "absent" in FAT32's mutations**
   (4957999734). `fat32_create` tests `dir_scan(...) == 0` for "already
   exists" and `fat32_rename` sets `have_dst` the same way. Since P3.4 a
   failed directory read is `-EIO`, which both read as "no such name": create
   then writes a second live entry with that name, and rename skips removing
   the destination and writes another. P3.4 made this path; before it the
   scan went on through stale bytes, which was wrong in other ways. Fix: both
   return `-EIO` on a `dir_scan` result of `-EIO` before changing anything.
   The other callers (`walk_dir`, `resolve_parent`, `fat32_open`, readdir, unlink, the
   rename source) change nothing when a name is missing, so they stay as
   they are.
2. **SFS lookup reads are unchecked too** (4957999741). `rd_block` drops the
   device's result, so a failed B-tree node read or inode read leaves the page
   as `pmm_alloc_page` gave it (KASAN poison has `SFS_INO_DIR` set). The
   lookup chain can then report a wrong hit, a wrong miss or a wrong type, and
   `nc_step` keeps it. Fix:
   - `rd_block_chk` returns the device's result. `bt_search_root` reads its
     nodes with it and returns `-EIO` on a failed read (after freeing its
     page), as it already returns `-ENOMEM`.
   - `sfs_do_lookup` and `sfs_lookup` pass `-EIO` on as they pass `-ENOMEM`.
     `sfs_kind` returns `-EIO` for a failed tree search or a failed inode
     read. `nc_step` caches neither.
   - The two SFS callers that write when a name is absent abort instead:
     `sfs_do_create` returns the error when its probe search gives `-EIO`
     or `-ENOMEM` (before this, `-ENOMEM` also counted as "absent"), and
     `sfs_rename` does the same for its destination-key check and its
     destination lookup.
   - Every other `bt_search` caller already treats nonzero as "not there" and
     writes nothing on it (`sfs_open`, `sfs_open_ident`,
     `inode_block_of_root`, `sfs_open_version`). P3.6 corrects what this
     item said about `sfs_inode_runs`.
   - Unchanged and recorded with the P3.3 follow-up: `bt_insert`, `bt_delete`
     and the data and inode reads outside the lookup chain still use
     unchecked `rd_block`. P3 does not cache their results.

P5's `sfs_link` makes the same "is the destination absent" test; it follows
this rule when P5 is brought up to date.

**Not gated.** Both need a failed device read at one exact place, and there is
no block-device fault injection. D1 to D4S and their mutants are unchanged.

#### P3.6 `sfs_inode_runs` keeps the orphan on a failed read (CodeRabbit on #202, Dec 17)

P3.5 said `sfs_inode_runs` would report no runs on `-EIO`, a leak. That was
wrong (CodeRabbit 4958186361). It treats any search result other than
`-ENOMEM` as "no such inode" and returns 0 runs. Its orphan callers,
`sfs_release` and the mount's orphan pass, then drop the orphan record, so
the blocks are lost for good instead of being retried at the next mount.
Its inode-block read is unchecked too: a failed read leaves the page as the
allocator gave it, and its bytes would be freed as extents, which corrupts
the free list.

Fix: `sfs_inode_runs` returns -1 when the search gives `-EIO`, as for
`-ENOMEM`, and reads the inode block with `rd_block_chk`, returning -1 when
that read fails. Both orphan callers already keep the record on -1
(DDR-1213 P2c.3). `sfs_unlink`'s own reclaim already reads -1 as "no runs":
the name goes and the blocks leak, as on `-ENOMEM` before.

**Not gated** (no block-device fault injection).

#### P3.7 A failed type check is not "a file" (CodeRabbit on #202, Dec 17)

Two findings in CodeRabbit's review of `2bce02f..da0ef09`:

1. **SFS (4958849927), fixed.** `sfs_unlink` and `sfs_rename` ask
   `sfs_is_dir` whether the name they are about to remove or replace is a
   directory. `sfs_is_dir` answers 0 when its inode search or inode read
   fails, and P3.5 made that search return `-EIO`. So a failed read there
   reads as "a file": `sfs_unlink` skips the emptiness check and tombstones
   a non-empty directory, and `sfs_rename` sets `dst_file` and binds the
   source over a non-empty directory. In both, the directory's children lose
   their path.

   Fix: both callers use `sfs_kind` (P3.3), which keeps a failed search or
   read apart from "not a directory". A negative result is returned before
   any tombstone or name change. The emptiness check runs, as before, only
   when the inode is a directory. `sfs_kind` gets a forward declaration.
   `sfs_is_dir`'s other callers (the walk and the readdir paths) change no
   names and stay as they are.

2. **FAT32 (4958849917), not changed.** On a rename onto a held file, the
   VFS unlinks the destination's name before it calls `fat32_rename` (P2b,
   above: "FAT32 keeps the name-only unlink before `fat32_rename`"). If
   `fat32_rename` then fails, the destination stays unnamed and its data
   stays readable through the handle until the last close. P2b records this
   as a limit for every failure inside `fat32_rename`. P3.5's `-EIO` return
   is one more such failure. The alternative, going on as if the
   destination were absent, is the duplicate-name case P3.5 fixed. An
   atomic FAT32 replace stays out of scope, as P2b says.

**Not gated** (no block-device fault injection). D1 to D4S and their mutants
are unchanged.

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

#### P4.1 How P4 is built (design before code, Dec 17)

The names are the operator's (#45 7600369636, Q2): `/fat`, `/sfs`,
`/ext4`, `/persist`, root `/`. This section fixes how they are bound and
walked. It replaces a first P4 build that was lost unpushed in a container
change on Dec 17; the arms and mutants are the same ones, plus M4 and V9c.

**Who sees the prefixes.** Only a path resolved against the system root
mount (`g_default_mnt`, the mount `vfs_set_default_mnt` set at boot). A
process rooted elsewhere (`t->root_mnt` set by DDR-739's rooted probes or
the AETHER root on SFS) keeps today's behaviour: `/fat/...` there is just
a path on its own mount. Routing it would let a confined process reach
every other volume; that is a confinement change, not a naming one, and
is out of scope. Capabilities are unchanged: `cap_ok` checks `FS_RES_ID`,
which does not depend on the mount, so a call allowed on one mount was
already allowed on every mount it could name.

**The table.** Four fixed entries `{name, blk index, mount id}`, the mount
id `-1` while unbound. `vfs_mount_point(name, blk)` sets an entry's blk
index at boot and binds it to a live mount of that device if one exists.
`vfs_mount(blk)` binds every entry with that blk index to the mount it
returns (the newest mount wins: the boot self-tests remount SFS several
times). `vfs_unmount(id)` unbinds every entry naming `id`. Mount ids are
read and written with atomic int loads and stores; a stale id is caught by
the existing liveness check after the mount lock (DDR-954), which returns
`-EIO`, and an unbound entry gives `-ENOENT`.

Boot bindings (`kernel/main.c`): `fat` to the root mount's device (the blk
index the first mount loop found), `sfs` to blk 2, `ext4` to blk 3,
`persist` to the DDR-768 host SFS image (the last blk index, only when its
block 0 carries `SFS_MAGIC`). pdrive is virtual and gets no prefix.

**The walk.** `vfs_route(&mnt, &path, buf)` runs at the top of every
path-taking entry point: `vfs_open`, `vfs_create`, `vfs_open_desc`,
`vfs_unlink`, `vfs_rename` (both paths), `vfs_readdir`. When `mnt` is the
system root and the first component of `path` is exactly one of the four
names (case-sensitive, so FAT32's case folding cannot make `/SFS` a
prefix), the rest of the path is resolved on that entry's mount:
- `/sfs` and `/sfs/` name the child's root (`/`).
- Within the child, `.` components are dropped and `..` removes the
  previous component. A `..` with nothing left to remove leaves the child:
  the walk returns to the system root, and the rest is resolved there
  (M3).
- With no `.` or `..` component, the child's path is a suffix of the
  caller's (`/sfs/a/b` gives `/a/b`), so no copy is made. Otherwise the
  rewritten path is built in a `kmalloc`'d buffer of `VFS_PATH_MAX` (256,
  the syscalls' `PATH_MAX`) and freed before the call returns: no kernel
  stack is added to `sys_rename`, which already spends 512 B on its two
  paths. A failed allocation is `-ENOMEM`; an input of 256 bytes or more
  with a dot component is `-ENAMETOOLONG`.
- Paths on the system root that start with no prefix are passed through
  unchanged, byte for byte: no existing path changes meaning.

**Cross-mount calls.** `vfs_rename` routes both paths; if they land on
different mounts it returns `-EXDEV` (18, new in `errno.h`) before any
driver call or name-cache drop. P5's `link` uses the same check.

**`path_busy` (`sys_file.c`).** It tests `shm_file_any(t->root_mnt)` before
opening, so for a file reached through a prefix it would test the wrong
mount and answer "not busy". The test moves after the open and uses the
opened file's own mount (`tmp.mnt`), as `file_busy` already does.

**Limits recorded.** `readdir("/")` does not list the four prefixes (a
listing of the root shows the root volume only). There is no
`mount`/`umount` system call; the table is fixed at boot. A root-volume
directory named exactly `sfs` (or another prefix) is hidden behind the
prefix; the FAT32 image has none.

**Gate: `smoke-vfs`, four new arms.** M1 to M3 run in the FAT32-rooted run
(the system root); M4 runs in the SFS-rooted run.
| Arm | Claim | Expected |
|---|---|---|
| M1 | `/fat/HELLO.TXT` reads the same bytes as `/HELLO.TXT`; a file created as `/sfs/m1.txt` is listed by `readdir("/sfs")` and absent from `readdir("/")` | `PRADYOS_VFS_M1 ok=1 sfs=1 fat=1` |
| M2 | `rename("/sfs/m1.txt", "/fat/M1.TXT")` is `-EXDEV`, and the source is still there | `PRADYOS_VFS_M2 r=-18 kept=1` |
| M3 | `/sfs/../HELLO.TXT` reads the root's file; `/sfs/d3/../m1.txt` opens the SFS file | `PRADYOS_VFS_M3 ok=1 up=1 over=1` |
| M4 | in the SFS-rooted run, `/fat/HELLO.TXT` does not open | `PRADYOS_VFS_M4 r=-2` |

**Mutants**, each to be shown red in CI on its own arm.
- **V9:** `vfs_route` never matches a prefix. Target M1 (the create
  through `/sfs` lands nowhere: FAT32 has no `/sfs` directory).
- **V10:** `vfs_rename` skips the cross-mount check. Target M2: the
  rename runs on SFS with the stripped new path and returns 0.
- **V9b:** a `..` at the child's root stays in the child. Target M3
  (`up=0`).
- **V9c:** routing applies on every root mount. Target M4 (the SFS-rooted
  run opens the FAT32 file, `r=0`).

**Vacuity,** each arm on the unfixed tree (this branch before the code):
M1's `/fat/HELLO.TXT` and `/sfs/m1.txt` both fail (no such directories),
M2's source is never created, M3's paths fail, and M4 passes trivially
(`r=-2`). M4 is the one arm that passes before the change; it exists for
V9c, which only the changed code can fail, and it is labelled so.

**Not gated:** the `ext4` and `persist` bindings (smoke-vfs attaches no
blk 3 and no host SFS image); `-ENOMEM` and `-ENAMETOOLONG`; the `path_busy` move (no
arm maps a file on `/sfs` and then unlinks it); the newest-mount-wins
rebinding across the boot self-tests' remounts.

#### P4.2 The M arms outlived the SFS volume (local smoke-vfs, Dec 17)

**Failing artefact.** The first local `smoke-vfs` boot of the P4 code
(`build/gatelogs/p4-smoke-vfs.log`) printed `PRADYOS_VFS_M1 ok=1 sfs=1
fat=1` before `PRADYOS_VFS_SFS_START`, then `PRADYOS_VFS_M2 r=-18 kept=0`
and `PRADYOS_VFS_M3 ok=0 up=1 over=0` only after `PRADYOS_VFS_SFS_DONE`.
`r=-18` and `up=1` are right; `kept=0` and `over=0` say `/sfs/m1.txt` was
gone.

**Mechanism.** The FAT32-rooted run's M2 and M3 need the SFS mount lock.
The SFS-rooted run takes that lock for every call of its arms, and
`mnt_lock` is a yield loop with no fairness, so the FAT32 run waited until
the SFS run ended. The SFS run is the last pid the DDR-967 wait knows
about; the wait ended with it and the destructive self-tests unmounted and
reformatted the volume before M2 and M3 read it. P4.1 claimed M1 to M3 ran
"while the SFS volume is surely mounted". That was wrong: being first in
the run is not being first to the lock.

**Change.**
- M1 to M3 move to a third instance, `VFSTEST3`, spawned beside
  `VFSTEST2` and rooted at the system root. It is not sovereign: its first
  `SYS_PCACHE_PROBE` returns `-EPERM`, which is how `vfs_main` knows to run
  only the M arms. Its pid goes in `smnt_pid` (now 9 slots), so the
  destructive self-tests wait for it.
- The DDR-967 bound rises from 400 to 2000 ticks. That is DDR-1216 P1.4's
  change, for the same reason (the SFS run plus the waits it covers no
  longer fit in 4 s), landed here because the M run now waits behind the
  whole SFS run. DDR-1216 P1.4's evidence plan applies here: the expiry
  line must be absent from `smoke-vfs` in CI.
- No arm, sentinel or mutant changes.

**Vacuity unchanged.** On the tree before P4 the third instance's M1 to M3
fail as P4.1 says. The expiry line stays the signature if a later arm
pushes the SFS run past 20 s.

#### P4.3 P4.2 named the wrong mechanism (local smoke-vfs, Dec 17)

**Artefacts.** The second local boot, with P4.2's VFSTEST3 in `smnt_pid`,
failed the same way (`M2 r=-18 kept=0`, `M3 ok=0 up=1 over=0`), and M2 and
M3 printed **before** the first `[sfs] umount` line: the volume was still
mounted. A third boot, with a diagnostic print after M2, passed
(`k=4 sz=4`). In the passing boot the whole M run came after
`PRADYOS_VFS_SFS_DONE`; in both failing boots M1 ran while the SFS-rooted
run was still running its arms.

**Mechanism.** M1 writes 4 bytes to `/sfs/m1.txt`. On SFS an append waits in
the page cache's append buffer (C2.1 P2, A3.17). The SFS-rooted run is
sovereign, and its `rd0()` calls `SYS_PCACHE_PROBE`'s `DISCARD` on its
mount, which is `pc_drop(mnt, 0, 0)`: every cached page **and** every
append buffer of the mount is dropped unwritten. It is the same mount
`/sfs` names, so an M1 that runs between two of those discards loses its
bytes, and M2's and M3's reads find an empty file. P4.2's account (the
volume reformatted under the run) was a guess from the print order; this
one is from the passing and failing boots side by side.

**Change.**
- M1 calls `fsync` on `/sfs/m1.txt` after its write, so the bytes are on
  the device before anything else can discard the mount's cache. That is
  the fix.
- VFSTEST3 stays as P4.2 built it: it reads `/sfs` and the destructive
  self-tests reformat that volume, so it belongs in `smnt_pid` either way.
- P4.2's raise of the DDR-967 bound to 2000 ticks is **withdrawn**: no P4
  boot shows the expiry line, so there is no artefact for it here. It stays
  DDR-1216 P1.4's change, landing with the lock code.
- The harness hazard is recorded: any probe that writes on a mount a
  sovereign probe discards must `fsync` before it relies on the bytes.

#### P4.4 A second `..` past a child's root (Codex on #203, Dec 17)

**Finding.** Codex on #203 (review of `8745452`): `/sfs/../../HELLO.TXT`
leaves the child at the first `..`, and the rest, `/../HELLO.TXT`, goes to
the system root unchanged.

**Trace.** In `vfs_route` the `up` branch copies the remainder from the
`..` onwards and loops. The next hop's first component is `..`, which is no
prefix, so the loop ends and the root's filesystem receives
`/../HELLO.TXT`. Neither FAT32 nor SFS has a `..` record in its root
directory, so the open fails, where POSIX resolves `/..` to `/`. M3 tests
one `..` only, so no arm sees this.

**Change.**
- When the walk leaves a child, `.` and `..` components at the front of
  the remainder are dropped before it is resolved on the system root: the
  root is its own parent. That is the whole fix, in the `up` branch only.
- A path that starts on the system root with no prefix is still passed
  through byte for byte (P4.1): `/../HELLO.TXT` typed directly keeps
  today's result. Only a remainder that the router produced is clamped,
  and no such path existed before P4.
- **Arm M3B:** `/sfs/../../HELLO.TXT` reads the root's `HELLO.TXT`,
  `PRADYOS_VFS_M3B up2=1`.
- **Mutant V9d:** delete the clamp's `..` clause (the `.` clause and the
  slash skip stay), which hands the root `/../HELLO.TXT` as before.
  Target M3B (`up2=0`). Vacuity: M3B is
  red on the tree before this change only if the root's filesystem does
  not resolve `/..`; V9d, which is that tree's router, is screened locally
  before CI and must be red on M3B alone.

#### P4.5 CodeRabbit on #203: who may route, and three path cases (Dec 17)

CodeRabbit's review of `8745452` raised three architecture findings (Major)
and three inline findings. Each was traced against the code.

**A. The boot policy becomes writable by any program (real, security).**
`/etc/aether/config` lives on blk2's SFS volume (DDR-761), or on the host
image `/persist` names (DDR-770). AETHERD, which is sovereign, reads it at
start and applies its mode and egress rules. Before P4, a program on the
system root could not name either volume. With P4, any program holding the
ordinary filesystem grant can rewrite it through `/sfs/etc/aether/config`
or `/persist/etc/aether/config`. On the host image the change outlives the
boot. Nothing checks who wrote the file: owner and mode are stored from
DDR-1216 P2 on, but enforcement waits for C3.1 (operator 7724035606).

**B. Two writable contexts for one image (real, partly older than P4).**
When ext4 is absent the host SFS image sits at blk index 3, so the generic
mount there and the DDR-768 persistence mount are two SFS mounts of one
device, each with its own tree root and journal generation. Both existed
before P4. What P4 adds is a route from the system root to the newer one.

**C. `/sfs` names a volume boot is about to reformat (real).** The prefix
is bound to the scratch mount while the destructive self-tests are still
ahead. Sovereign probes on it are covered by the DDR-967 wait
(`smnt_pid`); any other program, PRISM included, is not, and loses what it
writes there when the volume is reformatted.

**Change, the safest option (operator rule of Dec 14: a decision outside
the stop list takes the safest option and is recorded).**
- `vfs_route` routes only for a **sovereign** caller. Any other caller's
  path is passed to the system root unchanged, as before P4. That closes A
  and C for every program the kernel did not mark sovereign, and leaves B
  reachable only by sovereign code, which could already write blk2 through
  its own SFS root. The restriction is lifted when C3.1 enforces owner and
  mode; until then `/fat`, `/sfs`, `/ext4` and `/persist` are a sovereign
  facility. The question goes to the operator on #45.
- A prefix binds only to a mount of its own filesystem: `fat` to FAT32,
  `sfs` and `persist` to SFS, `ext4` to ext4 (`vfs_fs_name`). With no ext4
  disk, `/ext4` is then `-ENOENT` instead of naming the SFS persistence
  image (part of B, from CodeRabbit's summary). Not gated: no smoke profile
  boots without ext4 and checks `/ext4`; recorded.
- VFSTEST3 becomes sovereign, so it can still run M1 to M3. It used to find
  its role by its refused pcache probe; it now gets `argv[1] = "M"` through
  `elf_load_args` (the DOMCAP pattern, DDR-1085).
- A fourth instance, **VFSTEST4**, not sovereign, `argv[1] = "N"`, runs
  **M5**: `getdents("/sfs", 0)` is `-ENOENT` (`PRADYOS_VFS_M5 r=-2`). It
  touches no file, so it is not in `smnt_pid`. Routed, the same call lists
  the SFS root and returns a length of 0 or more, so M5 does not depend on
  what the volume holds.

**Inline 1: four mount exits stop the walk (real).** `hop < 4` ends the loop
with the system root and a remainder that still names a prefix, so
`/sfs/../sfs/../sfs/../sfs/../sfs/m1.txt` reaches FAT32 as `/sfs/m1.txt`.
Each pass either returns, breaks, or continues on a strictly shorter
remainder (at least `/x/..` is consumed), so the bound is removed.

**Inline 2: a doubled separator hides the prefix (real).** The component is
measured from `w + 1`, so `//sfs/m1.txt` has an empty first component and
is not routed. Leading separators are skipped before each component is
measured. (After a mount exit P4.4 already drops them.)

**Inline 3: M1's write can still be discarded (real, harness only).** P4.3's
`fsync` comes after the write, so a DISCARD from the SFS-rooted run between
the two drops the append. M1 now writes, `fsync`s and reads the file back,
and repeats the three at most eight times until the read returns `m1m1`.
This establishes M1's precondition, durable bytes; it does not weaken M1,
M2 or M3: if routing or the write is broken no repetition succeeds, and a
lost `fsync` still shows in M2 and M3, whose reads follow later DISCARDs.

**Arms.**
- **M3C:** `//sfs/m1.txt` and `/sfs/../sfs/../sfs/../sfs/../sfs/m1.txt` both
  read `m1m1`: `PRADYOS_VFS_M3C dbl=1 hops=1`.
- **M5:** as above.

**Mutants** (each red on its own arm alone; screened locally before CI):
- **V9e:** restore the `hop < 4` bound. Target M3C (`hops=0`).
- **V9f:** drop the per-component separator skip. Target M3C (`dbl=0`).
- **V9g:** drop the sovereign test. Target M5 (`r` of 0 or more).
- V9, V10, V9b and V9c keep their CI evidence from `95d23bc`: their arms'
  assertions are unchanged, and the harness change (who runs M1 to M3) is
  shown working by the green head, not by those mutants.

#### P4.6 M5 as P4.5 wrote it was vacuous (local smoke-vfs, Dec 17)

**Artefact.** The first local smoke-vfs on P4.5 printed `PRADYOS_VFS_M5 r=0`
on the fixed tree and on all three mutants.

**Mechanism.** `sys_getdents` turns every `vfs_readdir` failure into 0, its
end-of-directory value (DDR-742), so a missing `/sfs` on the FAT32 root and
an empty or ended listing look the same. M5 could not tell routing from no
routing.

**Change.**
- M5 opens `/sfs/FILE0` instead. The kernel creates `FILE0` to `FILE9` on
  the SFS root before any probe is spawned. Not routed, the open is looked up
  on FAT32 and fails `-ENOENT` (`PRADYOS_VFS_M5 r=-2`); routed (V9g), it
  opens (`r=0`).
- VFSTEST4 goes into `smnt_pid` (now ten entries): under V9g it reaches
  `/sfs`, and without the wait it could run after the reformat, which would
  make V9g's result depend on timing.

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
- **Rename and links** (CodeRabbit on #189, 4880682054). Today
  `sfs_rename` replaces the destination entry without touching the
  inode it named (`sfs.c:1270-1298`), and it compares directory keys, not
  inodes (`sfs.c:1263-1266`). From P5:
  - a rename that replaces a destination lowers the replaced inode's link
    count and applies the last-name rule: at 0 its storage is freed, or it
    is orphaned if an OFD holds it;
  - a rename whose source and destination resolve to the same inode does
    nothing and returns 0, as POSIX requires; both names stay.
- Gate arms:
  - **L1**: link; `stat` on either name gives `st_nlink` 2; write through
    one name and read it through the other.
  - **L2**: unlink one name; the other still reads, `st_nlink` 1.
  - **L3**: unlink both; the storage is freed, counted as in I3.
  - **L4**: `link` on FAT32 is `-EPERM`.
  - **L5**: open the new name first (`-ENOENT`, which caches a negative
    entry), then link to it, then open it; the open succeeds (Codex on #189,
    4872190626).
  - **L6**: link a to b; write 8 bytes; `open(a, O_TRUNC)`; b reads size 0
    and `st_nlink` stays 2 (P2's `O_TRUNC` rule seen through a second name;
    CodeRabbit on #189, 4872298019).
  - **L7**: link a to b; open b (fd 1); unlink a; open b again (fd 2); a
    write through fd 2 is read back through fd 1 (one inode, not two;
    CodeRabbit on #189, 4872298046).
  - **L8**: link b to c; rename a over b; `stat` c gives `st_nlink` 1;
    unlink c, and the storage is freed, counted as in I3.
  - **L9**: link a to b; rename a to b; both names open the same file and
    `st_nlink` stays 2.
- Mutants, each on a different arm:
  - **V11**: unlink frees regardless of the link count (L2 red).
  - **V12**: link does not raise the count (L1 red: `st_nlink` 1).
  - **V13**: FAT32's link returns 0 (L4 red).
  - **V14**: link does not drop the negative entry (L5 red).
  - **V15**: the first unlink orphans and rekeys the inode even though a name
    remains (L7 red).
  - **V16**: rename leaves the replaced inode's link count as it was (L8
    red: `st_nlink` 2, and the last unlink frees nothing).
  - **V17**: rename compares directory keys, not inodes, as today (L9
    red: a is gone).
  - L6 has no mutant of its own: V4d (P2, target I5) also turns it red, and a
    second mutant of the same `O_TRUNC` line would be the same mutant.

#### P5.1 How P5 is built (design before code, Dec 17)

This fixes P5's encoding, driver contract and arm texts. A first P5 build
was lost unpushed in the Dec 17 container change; this is written fresh
from §2 P5 above and the code on `c22-p4`.

**Link count on SFS.** `struct sfs_inode.reserved0` holds the file's extra
names: links minus one. It is 0 on every inode written so far, so an
existing file reads as one link. That is the operator's Q1 placement
(#45 7600369636) with no format change. A count above 65535 extra names is
refused with `-EMLINK` (31, new in `errno.h`). Every SFS inode rewrite
(`sfs_write`, `sfs_truncate`) reads the whole record and writes it back, so
the count survives them.

**Driver contract.**
- New op `link(ctx, old_path, new_path)`: 0, or a negative errno.
- `unlink` and `rename` may return **1**: the call succeeded and the inode
  it took a name from (unlink's target, rename's replaced destination)
  still has another name. The VFS then does not orphan or rekey that inode,
  does not release it, and drops none of its cached pages; it returns 0 to
  its caller. FAT32, pdrive and ext4 never return 1.
- New op `links(ctx, f)`: the file's link count. `fstat` reports it as
  `st_nlink`; a driver without the op reports 1.

**SFS.**
- `sfs_link`: walk the old path to its inode; a directory is `-EPERM`
  (POSIX allows it, and SFS's emptiness rules assume one parent). Walk the
  new path's parent; a live entry there is `-EEXIST`. Then in one
  transaction: rewrite the inode copy-on-write with the count raised, queue
  the old inode block, insert the new name. One commit. A failed insert
  restores `root_btree` and `next_free`, as `sfs_rename` does (P2b.5).
- `sfs_unlink` of a file with extra names: rewrite the inode with the count
  lowered, tombstone the name, queue nothing, add no orphan; one commit;
  return 1. A file with no extra names behaves as today.
- `sfs_rename`: when old and new resolve to the same inode, return 0 and
  change nothing (POSIX; today it compares directory keys and removes the
  old name). When it replaces a file: with extra names, lower its count in
  the same commit and return 1; with none and `dst_held`, orphan it, as
  today; with none and not held, queue its runs in the same commit (today
  they leak until reformat).

**VFS.** `vfs_link(cap, mnt, old, new)` routes both paths (P4.1) and returns
`-EXDEV` when they land on different mounts. It needs `CAP_FS_WRITE`, takes
the mount lock and drops the new name's cache entry (P3.1) before the
driver call. A driver without `link` gives `-EPERM` when it can create
files (FAT32, pdrive; operator Q3) and `-EROFS` (30, new) when it cannot
(ext4). `unlink_r` and `rename_r` treat 1 as above.

**Syscall.** `SYS_LINK` 132 (`kernel/syscall/syscall.h`: 131 is the highest
defined; `MAX_SYSCALLS` 192). `(old, new) -> 0 | -errno`. A rollback task
(`t->rb_log`) gets `-EPERM`, as for rename. Every result passes through
unchanged: `-EPERM` is -1 in this kernel (`errno.h`), so the usual mapping
of a bare -1 to `-ENOENT` would turn L4's `-EPERM` into `-ENOENT`. Instead
`sfs_link` returns `-ENOENT` itself for a missing source or parent.

**Gate: `smoke-vfs` arms.** L4 runs in the FAT32-rooted run, the rest in the
SFS-rooted run. `n` is `st_nlink` from `fstat`.
| Arm | Expected |
|---|---|
| L1 link a to b; both report 2; bytes written through a read through b | `PRADYOS_VFS_L1 link=0 na=2 nb=2 same=1` |
| L2 unlink a; b reads, reports 1 | `PRADYOS_VFS_L2 unlink=0 rd=1 n=1` |
| L3 unlink b; the free count rises by the file's units, as I3 counts | `PRADYOS_VFS_L3 unlink=0 freed=1` |
| L4 link on FAT32 | `PRADYOS_VFS_L4 r=-1` |
| L5 open of the new name fails, link succeeds, open succeeds | `PRADYOS_VFS_L5 miss=1 link=0 open=1` |
| L6 link a to b; 8 bytes; `open(a, O_TRUNC)`; b's size and count | `PRADYOS_VFS_L6 size=0 n=2` |
| L7 link a to b; open b (fd1); unlink a; open b (fd2); write via fd2, read via fd1 | `PRADYOS_VFS_L7 got=1` |
| L8 link b to c; rename a over b; c reports 1; unlink c frees | `PRADYOS_VFS_L8 n=1 freed=1` |
| L9 link a to b; rename a to b; both open, count 2 | `PRADYOS_VFS_L9 rename=0 a=1 b=1 n=2` |

**Mutants** (§2 P5's list), each to be red in CI on its own arm:
V11 unlink ignores the count (frees, no decrement; L2 `n=2`), V12 link does
not raise the count (L1 `na=1`), V13 FAT32 gets a `link` op returning 0
(L4 `r=0`), V14 `vfs_link` drops no cache entry (L5 `open=0`), V15
`unlink_r` treats 1 as 0 (L7: the second open makes a new inode, `got=0`),
V16 `sfs_rename` leaves the replaced count (L8 `n=2`), V17 `sfs_rename`
compares keys, not inodes (L9 `a=0`). L6 has no mutant (V4d covers its line,
§2 P5).

**Vacuity** on `c22-p4` (no link syscall): every L arm's `link` call gets
`-ENOSYS` from the empty syscall slot, so L1, L5, L6, L7, L8 and L9 print
failure values; L2 and L3 follow from L1's failure; L4 prints `-38`, not
`-1`.

**Not gated:** `-EMLINK`, `-EROFS` (no ext4 in `smoke-vfs`), a directory
link's `-EPERM`, a rename over an unheld last name freeing its runs on its
own (L8 covers it only with a link), a failed link insert's rollback.

#### P5.2 The L arms meet SFS's write limits (local smoke-vfs, Dec 17)

The first local `smoke-vfs` on the P5 code (`build/gatelogs/p5-vfs.log`)
stopped in L1's setup with `VFSTEST FAIL: write -38`, then in L3's with
`write 16384` and `write -27`. Three SFS limits, all older than P5, set the
mechanism (`kernel/fs/sfs/sfs.c`, `sfs_write`):

- SFS appends only: a write at an offset other than the file's size returns
  `-ENOSYS`. L1 wrote "WXYZ" at offset 0 of an 8-byte file, and L7 wrote at
  offset 0 of a 4-byte file.
- One write moves at most 16 KiB, and a file holds at most four extents, so a
  single 64 KiB write returned 16384, and a second 16 KiB write into the same
  file got `-EFBIG` (`-27`).

Changes to the P5.1 arms (arm meanings and sentinels unchanged):

- L1 and L7 seek to the end before writing. L1 then reads 12 bytes through b
  and checks bytes 8 to 11; L2 checks all 12 (`abcdefghWXYZ`). L7 reads
  through fd1 at offset 4.
- L3 and L8 use one 16 KiB file (four data blocks), not 64 KiB.
- `freed` is `delta >= 2` (`L_FREED`), not `>= 8`. Measured on the fixed
  tree: the last unlink of the 16 KiB file raises the free count by 3 in both
  L3 and L8 (four data blocks less the commit's own metadata block). A delete
  that frees no data leaves the delta at 0 or below, so `>= 2` still splits
  the two: V16's stale count leaves L8's file with a name, so its unlink frees
  nothing (`freed=0`) as well as `n=2`.

Two later local runs passed `smoke-vfs` with all nine L sentinels
(`build/gatelogs/p5-vfs1.log`, `p5-vfs2.log`). Under concurrent probes on the
same volume, a 3-block signal has one block of margin; if CI shows `freed=0`
on the fixed tree, the file grows by a second extent (as I6 writes, one
16 KiB write per extent), not the bound loosened.

#### P5.3 P5 follows P3.7 (Dec 17)

P3.7 (on #202) moved `sfs_unlink`'s and `sfs_rename`'s type checks to
`sfs_kind`. P5 adds two more `sfs_is_dir` calls on name-changing paths, and
P3.5 said `sfs_link` would follow the rule when P5 is brought up to date:

- `sfs_unlink`'s extra-names branch tests `!sfs_is_dir(c, ino)` after P3.7
  has already taken the type into `kind`. It uses `!kind`: one checked read,
  and the branch cannot disagree with the emptiness check above it.
- `sfs_link` refuses a directory with `sfs_is_dir`, so a failed inode read
  reads as "a file" and would link a directory. It uses `sfs_kind` and
  returns a negative result before any change.

V11's edit moves with the line it disables (`if (0 && !kind && ...)`), and
its target stays L2. **Not gated** (no block-device fault injection).

#### P5.4 An unreadable link count is neither zero nor a count (Codex and CodeRabbit on #207, Dec 17)

Two findings on `1b1d45a` name one mechanism:

- `sfs_extra` returns -1 when it cannot read the count. `sfs_unlink` tests
  `sfs_extra(c, ino) > 0`, so -1 reads as "no other name": the unlink frees
  the inode's runs while another name still points at them (Codex, P1).
  `sfs_rename` takes `dextra` the same way for a replaced destination.
- Both helpers read the inode through `inode_block_of`, whose `rd_block`
  ignores the device's result. A failed read leaves the page as it was
  allocated (not zeroed), so `sfs_set_extra` can write a stale size, stale
  extents and a stale `reserved0` into the new inode block and then free
  the valid one (CodeRabbit, Major).

Fix, following P3.5 (a failed read is neither a name nor its absence):

- `sfs_extra` searches the inode key and reads the block with
  `rd_block_chk`. It returns `-ENOMEM` or `-EIO` on failure, 0 when the
  inode has no record (no extra names, as `sfs_kind` reads a missing
  record), else `reserved0`.
- `sfs_set_extra` reads the same way and returns `-EIO` on a failed read
  or a missing record, before it allocates or writes anything.
- `sfs_unlink` takes the count once, before any change, and returns its
  negative result. `sfs_rename` returns a negative `dextra` before step 1.
- `sfs_links` (fstat) keeps reporting 1 when the count cannot be read: it
  changes nothing on disk.

Sentinels (CodeRabbit, Minor): the runner matches each extra sentinel as a
fixed substring, so `PRADYOS_VFS_L4 r=-1` also matches `r=-17`. `say` in
`user/vfstest.c` now ends every line with ` .`, and the nine L sentinels
end with it, so each P5 arm matches its whole last value. The other
sentinels in the runner keep the prefix exposure; that is a runner-wide
change outside P5 and is recorded here as a limit.

V11 to V17 are unchanged: each mutant's value fails the shorter sentinel,
so it fails the longer one too. The read-failure paths are **not gated**
(no block-device fault injection), as for P3.5.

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

1. **SFS on-disk change (P2 orphan list and second free-list block, P5
   link count).**
   - The link count would use `sfs_inode.reserved0`. An old image reads 0
     there, which is taken as 1.
   - The orphan list and `free_list_alt` would be new superblock fields,
     taken from `reserved`.
   - The journal record would gain `free_list_blk`, in a second
     CRC-checked area that leaves the existing CRC span unchanged (P2
     amendment A).

   Is a compatible format extension acceptable, or should SFS get a version
   bump? Until this is answered, P2 ships without either piece:
   - orphans are freed at the next mount of the same boot only, recorded as
     a limit;
   - the pending list ships, since it needs no format change. It closes
     the abort case for the existing `sfs_unlink` reclaim; I8 and V4g land
     with it. The free list is still written in place. That crash hole is
     older than this record (DDR-889) and is recorded as an open defect.
   - `sfs_truncate` gains no reclaim. The copy-on-write free list, the
     truncate reclaim and arms I6, I9, I10 and I10b (mutants V4e, V4h,
     V4i and V4k) land together, with the format change.
2. **Mount-point names (P4).** Proposed: `/fat`, `/sfs`, `/ext4`,
   `/persist`, with the root mount as `/`. This changes what user programs
   see, so it is V1 scope.
3. **Hard links on FAT32 and pdrive** stay `-EPERM` in V1. Confirm.

P1 does not wait on these answers; it changes no on-disk format and no user
path.

**Operator answers (#45 comment 7600369636, Dec 11): yes to all three.**

- **Q1:** SFS gets the compatible on-disk extension, with no version bump.
  The operator's words: link count in `reserved0`, plus the orphan list in
  the journal. Fix the `sfs_truncate` block leak as part of it. The
  crash-unsafe in-place free-list write stays recorded as an open defect
  (DDR-889) until the code that closes it merges. So P2 now lands the
  copy-on-write free list, the truncate reclaim and arms I6, I9, I10 and
  I10b with mutants V4e, V4h, V4i and V4k, instead of deferring them.
  This record places the orphan list in superblock fields taken from
  `reserved`, and adds only `free_list_blk` to the journal record. The
  operator's wording names the journal for the orphan list. P2's design
  amendment states which layout it builds and reports it on #45 before the
  P2 code commit.
- **Q2:** the mount-point names proposed in P4 (`/fat`, `/sfs`, `/ext4`,
  `/persist`, root `/`).
- **Q3:** hard links on FAT32 and pdrive return `-EPERM` in V1; ext4 stays
  `-EROFS` until C2.3.

## 5. Order

P1, P2, P3, P4, P5, each a separate PR off `dev/phase1`, each with its gate
arms and mutants shown red in CI before merge. The permissions/ACL/locking
DDR follows P2.
