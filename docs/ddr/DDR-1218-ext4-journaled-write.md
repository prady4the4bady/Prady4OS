# DDR-1218: ext4 write, journaled (C2.3 item 2)

- **Status:** Proposed 2026-12-18. P1 is specified in full; P2 and P3 are outlines, and each gets an amendment before its code.
- **Checklist:** C2.3 item 2, "ext4 write (journaled)". Needs C2.2 (done).
- **Supersedes:** the "Read-only. No ext4 writes (by design)" line of ADR-019. Everything else in ADR-019 stands.
- **Honesty:** QEMU (TCG) only, not verified on real hardware. Linux compatibility is checked with e2fsprogs on the host (`e2fsck`, `debugfs`, `dumpe2fs`), never with a Linux kernel.

## 1. Problem

`kernel/fs/ext4/ext4.c` is read-only: `create`, `write`, `unlink`, `truncate` and `rename` are NULL, and `setmode` is `-EROFS` (DDR-1216 P2). The checklist asks for journaled ext4 write.

[Certain] The gate's image (`make ext4-image`: `mkfs.ext4 -q -F -b 4096 -d`, 16 MiB, e2fsprogs 1.47.0 locally) has these features:

`has_journal ext_attr resize_inode dir_index filetype extent 64bit flex_bg sparse_super large_file huge_file dir_nlink extra_isize metadata_csum`

So, with `dumpe2fs -h` showing the journal on inode 8, 1024 blocks and "Journal features: (none)":
- every metadata block a writer touches carries a crc32c checksum (`metadata_csum`): the superblock, the group descriptors, the block and inode bitmaps (their checksums live in the descriptor), every inode, and every directory block (a 12-byte tail);
- a writer that skips the journal leaves the volume inconsistent after any crash between its writes.

The kernel has no crc32c today (`git grep -i crc32c` on `kernel/` finds nothing).

## 2. Decisions

### 2.1 Which volumes are written (the write-mount policy)

A mount is **writable** only if all of these hold; otherwise it stays read-only exactly as today, and every write op returns `-EROFS`:

| Check | Required |
|---|---|
| block size | 4096 |
| inode size | 256 (128 has no room for `i_checksum_hi`, and the follow-up recorded on #212 already refuses `< 128`) |
| `feature_incompat` | a subset of `filetype, extent, 64bit, flex_bg, recover` (plus `journal_dev` refused outright) |
| `feature_ro_compat` | a subset of `sparse_super, large_file, huge_file, dir_nlink, extra_isize, metadata_csum` (`gdt_csum` without `metadata_csum` is refused: a second checksum scheme for one feature) |
| `feature_compat` | may hold anything: compat features are by definition safe to ignore when writing |
| `has_journal` | set, internal journal (inode 8), JBD2 superblock v2, block size 4096 |
| journal features | `incompat` a subset of `revoke, 64bit, csum_v3`; `csum_v2` and `async_commit` refused |
| `s_state` | `EXT4_VALID_FS` set, `EXT4_ERROR_FS` clear (a volume Linux flagged as damaged is not written) |
| `metadata_csum` | set (P1 writes checksums only one way) |

[Likely] the safest reading of "unknown feature": refuse to write, keep reading. The read path does not change and does not start verifying checksums in P1 (a read-side check is P3).

### 2.2 The checksum (crc32c)

- `crc32c(seed, buf, len)`, the Castagnoli polynomial (reflected 0x82F63B78), one 1 KiB table built at first use (not in `.rodata`).
- ext4 calls it with the raw running value, no final inversion (`ext4_chksum`): the gate's host `e2fsck` is the oracle for every field below.
- Seed: `s_checksum_seed` if `INCOMPAT_CSUM_SEED` is set (not in the allowed set above, so in P1 always) `crc32c(~0, s_uuid, 16)`.
- Fields written (offsets in the ext4 on-disk layout):
  - superblock `s_checksum` (0x3FC): `crc32c(~0, sb, 0x3FC)`;
  - group descriptor `bg_checksum` (0x1E, 16 bits): low 16 bits of `crc32c(seed, le32 group) -> desc with the field zeroed`;
  - `bg_block_bitmap_csum_lo/hi` (0x18, 0x38) and `bg_inode_bitmap_csum_lo/hi` (0x1A, 0x3A): `crc32c(seed, bitmap)` over the bitmap's bytes (blocks per group / 8, inodes per group / 8);
  - inode `i_checksum_lo` (0x7C) and `i_checksum_hi` (0x82): `crc32c(crc32c(crc32c(seed, le32 ino), le32 i_generation), inode with both fields zeroed, inode_size bytes)`;
  - directory block tail (`ext4_dir_entry_tail`, the last 12 bytes: inode 0, rec_len 12, name_len 0, file_type 0xDE, checksum): `crc32c(crc32c(crc32c(seed, le32 dir ino), le32 dir generation), block, 4084)`.

### 2.3 The journal: JBD2, checksum v3, one transaction per operation

- **Format.** Standard JBD2 so that `e2fsck` (and a Linux kernel) can replay it: descriptor blocks (`journal_block_tag3_t`, 16 bytes: blocknr, flags, blocknr_high, checksum), a commit block, and revoke blocks only when P2 frees a metadata block. All JBD2 fields are big-endian.
- **Checksum v3**, the Linux default on a `metadata_csum` volume: at the first writable mount the kernel sets `JBD2_FEATURE_INCOMPAT_CSUM_V3` (and `64BIT` when the fs is 64-bit) and `s_checksum_type = 4` in the journal superblock, as the Linux ext4 driver does. Then:
  - journal seed `j_seed = crc32c(~0, journal s_uuid, 16)`;
  - tag checksum: `crc32c(crc32c(j_seed, be32 sequence), data block, 4096)`, all 32 bits;
  - descriptor and revoke tail (`jbd2_journal_block_tail`, last 4 bytes): `crc32c(j_seed, block with the tail zeroed)`;
  - commit block `h_chksum[0]`: `crc32c(j_seed, commit block with h_chksum zeroed)`, `h_chksum_type`/`h_chksum_size` 0 (v3 puts the checksum in `h_chksum[0]` only);
  - journal superblock `s_checksum`: `crc32c(~0, journal superblock with s_checksum zeroed, 1024)` (Linux's `jbd2_superblock_csum`).
  [Guessing] the exact field coverage of the v3 commit checksum is the part most likely to be wrong; arm J1 below fails if it is.
- **One running transaction per VFS operation, committed and checkpointed before the operation returns.** The VFS already serialises a mount's operations under its mount lock (`mnt_lock_live`), so there is never more than one transaction. No background commit thread, no transaction batching (a performance item for later, recorded).
- **Ordered data**, like Linux's default `data=ordered`: file data is never journaled; data blocks are written and flushed before the metadata that points at them commits.
- **The sequence for one operation** (each "flush" is `blk_flush` on the ext4 device, which the virtio driver implements, DDR-1143 §10.2):
  1. build the new contents of every metadata block in memory (at most `E4J_MAX = 16` blocks per transaction; P1 logs one inode-table block per operation, P2 adds bitmaps, descriptors, the superblock and directory blocks); compute every checksum in §2.2;
  2. write the data blocks; flush;
  3. write the journal superblock with `s_start` = the transaction's first block and `s_sequence` = T, and the fs superblock with `INCOMPAT_RECOVER` set (direct writes, as Linux does); flush;
  4. write the descriptor block and the metadata copies into the journal; flush; write the commit block; flush. **The transaction is durable here.**
  5. checkpoint: write every logged block to its home location; flush;
  6. write the journal superblock with `s_start = 0`, `s_sequence = T + 1`, and the fs superblock with `RECOVER` clear (direct writes); flush.
  The fs superblock's `RECOVER` bit is never part of a logged copy: P2, which logs the superblock for its free counts, logs it with `RECOVER` clear, so a replay leaves it clear.
- **Crash at each step** (the reasoning the gate's J arms test):
  - before 4's commit block: replay finds a descriptor without a commit and stops; the old state stands (newly allocated data blocks are unreferenced, which e2fsck accepts);
  - after 4, before or during 5: replay writes every logged block to its home; idempotent;
  - after 5, before 6: replay again, harmless.
- **The journal space** is a ring of `s_maxlen - s_first` blocks. Because every transaction is checkpointed before the next starts, each one starts at `s_first` and the ring never wraps. A transaction larger than the journal is refused with `-ENOSPC` before step 2 (cannot happen with `E4J_MAX = 16` and a 1024-block journal).

### 2.4 Replay at mount

- On a writable mount, if the fs superblock has `INCOMPAT_RECOVER` set and the journal superblock has `s_start != 0`, the kernel replays before the mount returns:
  - pass 1 (scan): from `s_start` and `s_sequence`, follow descriptor, revoke and commit blocks while the sequence matches and every checksum verifies; the last complete transaction is the end;
  - pass 2 (revoke): collect revoked block numbers with their sequence;
  - pass 3 (replay): copy each logged block to its home unless a later or equal sequence revoked it.
  Then flush, `s_start = 0`, `s_sequence` = last + 1, clear `RECOVER`, flush. Prints `[ext4] replay txns=<n> blocks=<n> revoked=<n>`.
- Replay reads journals written by other tools (the gate's J3 uses `debugfs`), so it parses tag v3 and the v2/v3 `64BIT` variant; any feature outside §2.1's journal set makes the mount read-only and prints `[ext4] journal: unsupported features, read-only`.
- A read-only mount never replays: it reads the volume as it is, as today. The checklist's "durable" promise is for writable mounts.

### 2.5 P1 operations

- **`setmode`**: change `i_mode & 07777`, set `i_ctime` (low 32 bits and `i_ctime_extra`) to the RTC time; one journaled block (the inode-table block). Replaces DDR-1216 P2's `-EROFS`.
- **`write` within the file's current size** (overwrite in place): data blocks found through `e4_bmap` are rewritten (read-modify-write for a partial block); the inode's `i_mtime`/`i_ctime` change in one journaled block. A write that would extend the file returns `-EFBIG` in P1 (honest: allocation is P2). `shared_write` stays 0 until P2.
- Writable mount state: one journal context (`struct e4j`) in `struct ext4_ctx`, initialised in `ext4_mount` (every field, kmalloc does not zero).

### 2.6 P2 outline (amended before code; split into P2a and P2b by Amendment 7, §14)

Allocation: `create`, extending `write`, `truncate`, `unlink`, with block and inode bitmaps, group descriptor and superblock free counts, depth-0 extents (at most 4; a fifth extent is `-EFBIG`, depth-1 trees are P3), linear directory insert and delete with the tail checksum (a directory with `EXT4_INDEX_FL` is refused with `-EROFS`), and revoke records for freed metadata blocks. The open-but-unlinked rule (DDR-1213 P2b) uses ext4's own orphan list (`s_last_orphan` chained through `i_dtime`), so a crash leaves what e2fsck expects. The amendment names the arms and mutants.

### 2.7 P3 outline

`rename`, `link`, `mkdir`/`rmdir`, depth-1 extent trees, read-side checksum verification, batching several operations per transaction.

Amendment 9 (§16) splits P3: P3a is `link` and `rename` of regular files; `mkdir`/`rmdir` and directory renames, depth-1 extent trees, read-side checksum verification and batching follow, each amended before its code.

## 3. Gate: `smoke-fs-ext4w` (new, P1)

A user probe `E4WTEST` in the probe pack (DDR-1215: no bytes in `kernel.bin`), selected with `QEMU_PROBES=ext4w`. It works on the ext4 mount point (`/ext4`, #203) through ordinary syscalls (`open`, `write`, `pread`, `fchmod`). A test-only crash hook, op `PCACHE_E4_CRASH` of `SYS_PCACHE_PROBE` (`-EPERM` unless the boot selected `ext4w`), makes the next ext4 transaction stop after step 4 (commit written and flushed), print `[ext4] crash-after-commit seq=<T>` and spin; the gate kills QEMU on that line.

The image gets two extra files at mkfs time: `/W1.TXT` (8,192 B of `A`) and `/W2.TXT` (4,096 B of `B`).

**Boot 1** (`QEMU_PROBES=ext4w`):

| Arm | Line or check | What it proves |
|---|---|---|
| E1 | `PRADYOS_E4W_E1 mode=0600 r=0` | `fchmod` on ext4 succeeds and `stat` reads it back |
| E2 | `PRADYOS_E4W_E2 wr=4096 rd=ok` | an in-place overwrite at offset 4096 of `/W1.TXT` with `C` reads back |
| E2x | `PRADYOS_E4W_E2X r=-27` | a write past the end is `-EFBIG` in P1 |
| C1 | `[ext4] crash-after-commit seq=` | the probe ran `fchmod(/W2.TXT, 0604)` after arming the hook |

**Host checks after boot 1** (the Makefile, on a copy `build/ext4-crash.img`):

| Arm | Check | What it proves |
|---|---|---|
| J1 | `e2fsck -fy` on the copy reports a journal recovery, then `debugfs -R 'stat /W2.TXT'` shows mode `0604` | Linux's own tools accept and replay a PRADYOS transaction (format and v3 checksums) |
| E3 | J1's `e2fsck -fy` exits 0 (it replayed the journal and found nothing else to fix), and `e2fsck -fn` on the copy afterwards exits 0 | everything PRADYOS wrote, checkpointed (E1, E2) or replayed (C1), is consistent, checksums included (A2) |
| E4 | `debugfs -R 'stat /W1.TXT'` shows mode `0600`; `cat` shows 4,096 `C` at 4096 | E1 and E2 reached the disk |

**Boot 2** (the crashed image itself, not the copy; `QEMU_PROBES=ext4w2`). After the replay check the probe does one more `fchmod`, which runs all six steps of §2.3 to completion:

| Arm | Line or check | What it proves |
|---|---|---|
| J2 | `[ext4] replay txns=1 blocks=1 revoked=0 ok` and `PRADYOS_E4W_J2 mode=0604` | PRADYOS replays its own committed transaction at mount |
| E6 | `PRADYOS_E4W_E6 mode=0640 r=0` | a writable mount works after a replay |
| E5 | host, on the boot-2 image: `e2fsck -fn` exits 0 and `dumpe2fs -h` lists no `needs_recovery` | replay and a complete operation both leave the volume closed (`RECOVER` clear, `s_start = 0`) |

**Boot 3** (a fresh image whose journal the host's `debugfs` wrote with `jo -c`: transaction 1 logs `/W1.TXT`'s first data block as all `E`, transaction 2 logs `/W2.TXT`'s data block as all `F`, transaction 3 revokes `/W2.TXT`'s block; `jc` without a checkpoint; A1 corrects the transaction count), `QEMU_PROBES=ext4w2`:

| Arm | Line | What it proves |
|---|---|---|
| J3 | `[ext4] replay txns=3 blocks=1 revoked=1 ok` and `PRADYOS_E4W_J3 w1=E w2=B` | PRADYOS replays a journal another tool wrote, and honours a revoke |
| J4 (A4, §11) | after boot 3, `dumpe2fs -h` shows the label `PRADYJ4` and `e2fsck -fn` exits 0; boot 3's replay line is then `txns=4 blocks=2 revoked=1` | a replayed block 0 is not overwritten by the copy read at mount |
| E7 (A5, §12.3) | after boot 1, `debugfs stat /W1.TXT` shows ctime and mtime before 2100, though the gate set both epoch bits to 1 first | each written time also writes its extra field's epoch |
| E8 (A6, §13) | boot 4 mounts a fresh image whose journal superblock has `s_first = 0xFFFFFFF0` (v3 checksum recomputed) and prints `[ext4] read-only: journal geometry` | a journal whose offsets lie outside its own length is refused before anything is written |

[Certain] the host tools can build J3's journal: locally (e2fsprogs 1.47.0, the image above with `/W1.TXT` at block 1291 and `/W2.TXT` at 1293), `debugfs -w` with `jo -c; jw -b 1291 e.bin; jw -b 1293 f.bin; jc; jo; jw -r 1293; jc` left `dumpe2fs -h` showing `needs_recovery`, journal features `journal_incompat_revoke journal_64bit journal_checksum_v3`, start 1, sequence 1; `e2fsck -fy` on a copy printed `recovering journal`, and `debugfs cat` then read `/W1.TXT` as `E` and `/W2.TXT` as `B` (the revoke honoured). The same tool is the reference for PRADYOS's own writer: its journal blocks have the format J1 must match. CI's e2fsprogs version is whatever the runner's package manager installs; the gate prints `e2fsck -V` so a version change is visible.

**Why the crashed operation is a `fchmod`, not a write (amendment before code).** The first draft crashed an overwrite of `/W2.TXT` and checked its bytes. That arm was vacuous: under ordered data (§2.3 step 2) the new bytes reach their home block before the commit, so `/W2.TXT` reads the new bytes whether or not anything replays, and W2 and W4 would have passed it. A `fchmod` changes only the inode-table block, which is logged and, under the hook, never checkpointed: mode `0604` exists on disk only after a replay. (J3's journal logs data blocks itself, through `debugfs`, so its bytes are visible only after a replay.)

Every arm is checked for vacuity on the unfixed tree: today `fchmod` on ext4 is `-EROFS` (E1 fails), `write` has no driver op (E2 fails), there is no crash hook (C1 never prints, so the gate fails on its sentinel), and there is no replay (J2, J3 fail).

Shard: a new line in `tools/ci/gate_shards.txt` (an addition, nothing loosened).

### 3.1 Two images, so no existing gate changes meaning

[Certain] `smoke-vfs` arm W5 (DDR-1216 §3.4) asserts that `fchmod` on `/ext4/EXT4.TXT` is `-EROFS` (`W5 r=-30`, `Makefile` `VFS_SENT`), and four gates attach `build/ext4.img` (`smoke-fs-ext4`, `smoke-rootmount`, `smoke-aether-sfsroot`, `smoke-vfs`). With the default image writable, W5 would go red and those boots could write to a volume their assertions treat as read-only.

So:
- `make ext4-image` adds `-O ^metadata_csum` to its `mkfs.ext4`. §2.1 refuses a volume without `metadata_csum`, so that image mounts read-only exactly as today. W5's assertion is unchanged, and it now tests the policy's refusal path (one of §6's not-gated items becomes gated). The other three gates only read `/EXT4.TXT`, which a non-checksummed ext4 serves identically.
- `smoke-fs-ext4w` builds its own `build/ext4w.img` with the default feature set (§1) and attaches it in the ext4 slot through a new runner variable, `QEMU_EXT4_IMG` (default `build/ext4.img`, so every other gate boots as before).
- A local leftover `build/ext4w.img` cannot leak into another gate: the runner attaches it only when a gate names it.

## 4. Mutants (P1), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| W1 | the inode checksum is not recomputed after `setmode` | E3 (`e2fsck -fn`: inode checksum) |
| W2 | step 4 never writes the commit block | J1 (`/W2.TXT` keeps mode `0644` after `e2fsck -fy`); also J2 |
| W3 | the tag checksum seeds with sequence + 1 | J1 (e2fsck rejects the transaction) and J2 |
| W4 | mount skips replay | J2 only |
| W5 | replay ignores revoke records | J3 only |
| W6 | step 5 (checkpoint) is skipped | E4 (`/W1.TXT` keeps its old mode and bytes on disk); also E1, which re-reads the inode from disk |
| W7 | step 6 is skipped (journal superblock still points at the transaction; `RECOVER` stays set) | E5 |

W2 and W3 share J1 (each also lands on J2: the kernel's replay needs the commit block and verifies the tags); W2's target is a missing commit block, W3's a wrong tag checksum. A mutant of replay's own closing step is not listed: replay closes with the same helper as step 6, so W7 covers both. Every mutant is screened locally before its CI run.

## 5. Size

[Guessing] 9 to 12 KiB of `.text` for P1 (crc32c, checksum helpers, journal writer, replay, two ops). Headroom is 97,728 B in the binding `LOCKDEP=1` build (CI on `ae04eca`, run 50134686777).

## 6. Not gated (P1)

- Ordered-data timing: that a crash between step 2 and step 4 never exposes unflushed data. Nothing in QEMU's raw-file backend reorders writes, so no test can tell the orders apart.
- The read-only fallback for each refused feature in §2.1 except `metadata_csum`, which W5 covers (§3.1).
- The journal-full refusal (`-ENOSPC`), unreachable with `E4J_MAX = 16`.
- Timestamps' exact values (only that the operation succeeds and e2fsck is clean).
- The journal abort after a failed commit (Amendment 3, §10): QEMU cannot fail a block write on request.
- A second ext4 mount of a device already held writable (Amendment 5, §12.2): no CI boot has ext4 as the first claimable disk.
- A nonzero `s_start` outside `[s_first, s_maxlen)` (Amendment 6, §13): gating it needs a fifth boot, and without the check such a journal is dropped (its first read finds no JBD2 block), not written outside the journal.

## 8. Amendment 1 (before the code commit): the journal is mapped through its extent list

**Failing artefact.** [Certain] The first local boot of `smoke-fs-ext4w` on the P1 code printed `PRADYOS_E4W_E1 mode=0644 r=-30`: the mount stayed read-only. With a refusal reason added (below), the same boot printed `[ext4] read-only: journal inode`. On the gate image (`make ext4w-image`, 16 MiB, mkfs defaults, e2fsprogs 1.47.0), `debugfs -R 'stat <8>'` shows the journal as **three** extents: `(0-9):9-18, (10-24):20-34, (25-1023):292-1290`. mkfs places a small volume's journal in the gaps around the flex_bg metadata.

**Mechanism.** §2.1's policy and the code assumed "the journal is one extent (mkfs makes it so)" and refused anything else. That assumption is false for this image and for any volume whose journal mkfs (or `tune2fs -j`) had to fragment.

**Decision.** The journal is mapped through the extent list held in inode 8 itself:
- the extent header has depth 0 and 1 to 4 entries (the most an inode holds in line);
- the entries are in order, start at logical block 0 and leave no gap; none is uninitialised (`ee_len` ≤ 32768);
- together they cover at least `s_maxlen` blocks;
- journal block `n` maps to the entry that holds it. Anything else (a depth-1 tree, a gap, too few blocks) keeps the volume read-only, as before.

Enlarging the gate image until mkfs made one extent was rejected: it would fit the test to the code, and the volumes PRADYOS meets are not chosen by its test.

**Refusal reason.** A refused volume now prints one line at mount, `[ext4] read-only: <reason>`, where the reason is one of `geometry`, `features`, `journal or state`, `checksum type`, `journal inode`, `journal superblock`, `journal superblock checksum`, `replay` or `journal upgrade`. [Certain] None of those lines matches a `GLOBAL_FORBIDDEN` entry (checked against all 79). The default `build/ext4.img` (no `metadata_csum`, §3.1) prints `[ext4] read-only: features` in every boot that attaches it; no gate's assertion reads that line. `smoke-fs-ext4w` adds `[ext4] read-only` to the forbidden list of all three boots.

**`smoke-probepack` arm P.** The two new probe programs (`e4wtest1`, `e4wtest2`) are pack entries, so arm P's exact line becomes `[probe] pack ok n=10` (was `n=8`). The count stays exact; the arm is not loosened.

**J3's transaction count.** [Certain] `debugfs` commits each `jw` as its own transaction: `logdump` on the J3 image shows sequence 1 (descriptor at journal block 1, commit at 3, block 1291), sequence 2 (4 and 6, block 1293) and sequence 3 (revoke table at 7, commit at 8). The first local run of the gate printed `[ext4] replay txns=3 blocks=1 revoked=1 ok`, with `w1=E w2=B`. §3 expected `txns=2` because the earlier local check of the `debugfs` journal (§3) read only the final bytes, not the transaction count. J3's line is corrected to `txns=3`; the arm keeps all its strength, and it now tests the cross-transaction revoke rule directly (a block logged in sequence 2 is revoked by sequence 3, since 2 ≤ 3).

**Not gated (added to §6).**
- Mapping beyond the journal's first extent. Every P1 transaction is three journal blocks starting at `s_first` (1), inside the first extent (journal blocks 0-9) on the gate image, and so are the two transactions `debugfs` writes for J3.
- The refusal of a depth-1 journal tree.

## 9. Amendment 2 (after the code commit, before the PR): E3 was vacuous against W1

**Failing artefact.** [Certain] Locally, the W2 screen's `j1-fsck.txt` shows `e2fsck -fy` on correct code exiting `rc=0` after `recovering journal`. J1 accepted `rc` 0 or 1, and E3 ran `e2fsck -fn` only **after** J1's `-fy`. `-fy` repairs a bad inode checksum and exits 1, so a W1 image (inode checksum not recomputed) would be repaired by J1 before E3 looked at it. E3 could not go red on W1, its own target: the vacuity check §3 says every arm gets, and I missed it. [Likely] W1's first local screen failed inside the J1 host block without naming an arm, because the blocks ran under `set -e`; its files were overwritten by the next screen before they were read.

**Decision.**
- E3 now also requires J1's `e2fsck -fy` to exit 0. On correct code it does (measured above); any repair, an inode checksum included, makes it 1. The `e2fsck -fn` afterwards stays.
- J1 keeps only what it proves: the journal was recovered, and `/W2.TXT` reads `0604` afterwards.
- The host blocks drop `set -e`. Every check already has its own `|| { echo "[ext4w] FAIL <arm>: ..."; exit 1; }`, so an unexpected failure now reaches that line instead of exiting without naming an arm.
- W1's target stays E3. The mutant branches are rebuilt on the head that carries this amendment, and W1 is screened again locally.

## 10. Amendment 3 (review of #218, before the fix): a failed commit aborts the journal

**Finding.** Codex on #218 (thread 4986834573, P1): if a home-block write in step 5 fails after the commit block is durable, `e4j_commit` returns `-EIO` but the mount stays writable. The next transaction starts again at `s_first` and overwrites the only copy of the committed one. If the failed checkpoint left a home block unwritten, that change is lost when the later transaction closes the journal.

**Mechanism.** [Certain] From the code at `350b6d3`, `kernel/fs/ext4/ext4.c` `e4j_commit`:
- every transaction is written from `c->j.first`;
- every `goto out` returns `-EIO` and leaves `c->j.on` set;
- `ext4_setmode` and `ext4_write` test only `c->j.on`.

So a failure after `c->j.seq = T + 1` leaves transaction T in the journal, with `INCOMPAT_RECOVER` set, while the mount goes on accepting transactions that overwrite it. The same holds when the commit block's write or its flush reports failure: the block may be on disk or not, and the code cannot tell which.

**Decision.** Any I/O failure inside `e4j_commit` aborts the journal, as Linux does on a journal I/O error:
- a new field `c->j.abort` (zeroed with the rest of `struct ext4_ctx` by `ext4_mount`'s `memset`) is set to 1;
- one line is printed, `[ext4] journal aborted: read-only until remount`;
- from then on `ext4_setmode` and `ext4_write` return `-EROFS`, the same answer as a read-only mount;
- nothing on disk is touched after the failure. The journal superblock still points at the transaction and `INCOMPAT_RECOVER` is still set, so the next mount's replay (§2.4) recovers T if its commit block reached the disk, and finds nothing to replay if it did not.

`-ENOMEM` for the descriptor page, returned before anything is written, does not abort. A failure in an operation's own data writes (step 2, before `e4j_commit`) does not abort either: no transaction has started, and the journal holds nothing of it.

`smoke-fs-ext4w` adds `[ext4] journal aborted` to the forbidden list of its three boots, so an abort on correct code fails the gate. [Certain] The line matches none of the 79 `GLOBAL_FORBIDDEN` entries.

**Not gated (added to §6).** The abort itself. Reaching it needs a block write or flush to fail, and QEMU's raw-file backend does not fail writes on request. Adding a test-only fault hook to the block layer would be new kernel surface beyond this fix; the gate's forbidden line only shows that correct code never aborts.

## 11. Amendment 4 (my own review of #218, before the fix): replay re-reads block 0

**Mechanism.** [Certain] From the code at `1d16773`, `kernel/fs/ext4/ext4.c`:
- `ext4_mount` reads block 0 once into a page, and a writable mount keeps it as `c->j.sbpg`.
- `e4j_replay` writes every logged block to its home location, and that can include block 0.
- It then calls `e4j_close`, whose `e4_sb_recover(c, 0)` rewrites block 0 from `c->j.sbpg`.

So when a journal has logged block 0, the replayed superblock is overwritten by the copy read at mount, before the replay. Linux logs the superblock buffer whenever it changes a journaled superblock field (the orphan list head, for one). So a volume Linux left needing recovery can have block 0 in its journal, and PRADYOS's replay would silently undo that part of it. No gate saw this, because no gate's journal logs block 0: PRADYOS's own transactions never do, and J3's `debugfs` journal logs only `/W1.TXT` and `/W2.TXT`.

**Decision.**
- After every replayed block is written and flushed, `e4j_replay` reads block 0 back into `c->j.sbpg`, before `e4j_close`.
- If that read fails, the replay fails and the mount stays read-only (`[ext4] read-only: replay`), as any other replay I/O error does.
- Nothing else in `struct ext4_ctx` is taken from the superblock after mount, so no other cached field goes stale.

**Gate.** J3's `debugfs` script gains a fourth transaction. It logs block 0 taken from a copy of the gate image whose label `tune2fs -L PRADYJ4` set, so that copy's checksum is right.
- Boot 3's replay line becomes `[ext4] replay txns=4 blocks=2 revoked=1 ok`, from `txns=3 blocks=1`. The count stays exact; block 0 is the one added block.
- A new host arm **J4**, after boot 3, requires `dumpe2fs -h` to show `Filesystem volume name: PRADYJ4` and `e2fsck -fn` to exit 0.
- [Certain] The host tools can build this journal. Locally (e2fsprogs 1.47.0), `debugfs -w` with `jo -c; jw -b <W1 block> e.bin; jc; jo; jw -b 0 <labelled block 0>; jc` leaves `needs_recovery` set. `e2fsck -fy` on a copy replays it with rc 0, the label reads `PRADYJ4`, and `e2fsck -fn` then exits 0.

**Mutant.** W19: the re-read is removed. Target: J4, where the label reads `<none>`. Vacuity: on the tree before this fix, J4 fails the same way, so the arm is not vacuous. J3's line still holds under W19, because the count of replayed blocks does not depend on the re-read.

## 12. Amendment 5 (CodeRabbit on #218 at `1d16773`, before the fixes)

CodeRabbit raised five findings. The block-0 replay finding is A4 (§11). The other four were traced against the code at `06f4c0f`.

### 12.1 Revoke order across the sequence wrap (Major, thread 4986938247): fixed, gated

**Mechanism.** [Certain] `e4j_pass` decides a revoke with `seq <= rv[k].seq`. JBD2 sequence numbers are 32-bit and wrap, and the scanner already follows them across the wrap (`seq++` on `uint32_t`). A block logged in sequence `0xFFFFFFFF` and revoked in sequence `0` therefore fails the test, so the revoked block is replayed.

**Decision.** The test becomes JBD2's own `tid_geq`: `(int32_t)(rv[k].seq - seq) >= 0`. Ordinary pairs (logged 2, revoked 3) are unchanged.

**Gate.** J3's setup first sets the gate image's empty journal to sequence `0xFFFFFFFE` with a new host helper, `tools/ci/jsb_setseq.py`, which recomputes the v3 checksum. `debugfs` then writes J3's four transactions as sequences `0xFFFFFFFE` (`/W1.TXT`), `0xFFFFFFFF` (`/W2.TXT`), `0` (the revoke of `/W2.TXT`'s block) and `1` (block 0, A4). J3's lines are unchanged (`txns=4 blocks=2 revoked=1`, `w1=E w2=B`); they now hold only if the revoke is honoured across the wrap. [Certain] Locally (e2fsprogs 1.47.0), `debugfs logdump` shows the transactions starting at 4294967294 with the revoke table in sequence 0, and `e2fsck -fy` on a copy keeps `/W2.TXT` as `B` and `/W1.TXT` as `E`.

**Mutant.** W20: the plain `seq <= rv[k].seq` is restored. Target: J3 (`blocks=3`, `w2=F`). On the tree before this fix J3 fails the same way, so the arm is not vacuous.

### 12.2 A second writable mount of one device (Major, review 6422458487): fixed, not gated

**Mechanism.** [Certain] `vfs_mount` (`kernel/fs/vfs/vfs.c`) does not check whether the device is already mounted. `kernel/main.c` mounts the first disk any driver claims as the process root, then mounts disk 3 again as the ext4 mount. When disk 3 is the first claimable disk (no FAT or SFS volume before it), `ext4_mount` runs twice on one device and makes two writable contexts. Each has its own journal position, sequence and abort flag, so transactions through one can overwrite the other's recovery copy. SFS avoids this inside its own driver. ext4 did not need to before P1, because it never wrote.

**Decision.** The ext4 driver keeps the set of devices it holds writable (four slots, under one spinlock). `ext4_mount` claims the device before `e4j_init`. If another live context already holds it, the new mount stays read-only and prints `[ext4] read-only: already writable`, a new reason added to A1's list. `ext4_umount` gives the claim back. If the four slots are full, the mount stays read-only (`[ext4] read-only: too many writable`). The first mount keeps the journal, and nothing changes for a device mounted once. `smoke-fs-ext4w` already forbids `[ext4] read-only` in all three boots, so a second mount in the gate would fail it. [Certain] Neither new line matches a `GLOBAL_FORBIDDEN` entry.

**Not gated.** No CI boot has ext4 as the first claimable disk: every gate attaches the FAT image first. Adding such a boot is a new gate configuration, not this fix.

### 12.3 Timestamp epoch bits (Minor, thread 4986938253): fixed, gated

**Mechanism.** [Certain] `ext4_setmode` and `ext4_write` write the 32-bit seconds of `i_ctime` (and `i_mtime`) and leave `i_ctime_extra` (byte 0x84) and `i_mtime_extra` (0x88). The low two bits of an extra field are the epoch, bits 32 and 33 of the time. An inode with epoch bits set keeps them, so its new time is displaced by 2^32 seconds. §2.5 already requires `i_ctime_extra` to be set.

**Decision.** Each time written also writes its extra field when the inode has one: `128 + i_extra_isize` must cover it. The value is the epoch of the current time (1 when the 32-bit seconds are at or above 2^31, as the kernel's `ext4_encode_extra_time` gives for an unsigned RTC value, else 0), with nanoseconds 0. The RTC has no sub-second field.

**Gate.** The gate sets `/W1.TXT`'s `ctime_extra` and `mtime_extra` to 1 (epoch 1) with `debugfs sif` before boot 1. A new host arm **E7**, on the replayed copy after boot 1, requires `debugfs stat /W1.TXT` to show both ctime and mtime in a year before 2100. E1's `fchmod` and E2's write must each have rewritten the field. [Certain] `debugfs sif /W1.TXT ctime_extra 1` is accepted locally, and `stat` then shows the year 2163.

**Mutant.** W21: the extra-field writes are removed. Target: E7 (year 2163). On the tree before this fix E7 fails the same way.

### 12.4 Cached bytes after a failed write (Minor, thread 4986938256): not changed

**What is true.** [Certain] `vfs_write_part` updates the page cache only when the driver returns a positive count. `ext4_write` writes data blocks in place before its transaction (ordered data, §2.3). A failure after some data blocks were written can therefore leave the device holding new bytes while the cache holds old ones for the same range, until the page is evicted.

**Why no change.** The caller got an error for that range, so POSIX leaves its contents unspecified. Old bytes and new bytes are both values the failed write may have left. Fixing it means a range invalidation in the VFS write path for every filesystem (FAT32's and SFS's cache paths included), which is wider than this PR. The decision is put to the operator in the status line. It is recorded here, not fixed.

## 13. Amendment 6 (CodeRabbit thread 4986938251 on #218, before the fix): journal offsets are bounded first

**Mechanism.** [Certain] `e4j_init` accepts the journal when `j->first + E4J_MAX + 2 <= j->maxlen`, computed in 32 bits. With `s_maxlen = 1024` and `s_first = 0xFFFFFFF0` the sum wraps to 2, so the check passes. The journal superblock checksum (when present) only detects random damage; a written image can carry a valid one. The mount then becomes writable, `e4j_commit` starts at `s_first`, and `e4j_phys` returns 0 for a logical block outside the journal's extents, so the descriptor and data blocks are written to physical block 0. [Certain] Nothing checks a nonzero `s_start` against the ring either; replay then starts outside it.

**Decision.** Two refusals, both before the checksum test and before any replay, with the refusal line `journal geometry`:

1. `s_first == 0`, `s_first >= s_maxlen`, or `s_maxlen - s_first < E4J_MAX + 2`: the subtraction cannot wrap once `s_first < s_maxlen` holds.
2. `s_start != 0` and (`s_start < s_first` or `s_start >= s_maxlen`).

The existing `s_maxlen > jlen` refusal is unchanged. Both outcomes are read-only mounts, which the driver already supports.

**Gate.** New arm E8 in `smoke-fs-ext4w`: after boot 3, a fresh gate image gets `s_first = 0xFFFFFFF0` from `tools/ci/jsb_setseq.py` (new optional third argument; it recomputes the v3 checksum), and boot 4 must print `[ext4] read-only: journal geometry` with none of `replay`, `crash-after-commit` or `journal aborted`. [Certain] On the tree before this amendment the wrapped sum passes, the checksum passes, and the mount is writable, so E8 fails there (not vacuous). Mutant W22 restores the wrapping comparison alone and is aimed at E8.

**Not gated.** Refusal 2, recorded in §6.

QEMU (TCG) only, not verified on real hardware.

## 14. Amendment 7 (before P2 code): P2 is split; P2a is block allocation

§2.6 lists P2 as one step: create, extending write, truncate, unlink, both bitmaps, directory insert and delete, and the orphan list. That is two separable features:
- **blocks:** extending write and truncate, which touch only the file's own inode, the block bitmap, the group descriptor and the superblock;
- **names and inodes:** create and unlink, which add the inode bitmap, directory blocks and the orphan list.

One feature per PR, so P2 becomes **P2a (blocks, this amendment)** and **P2b (names and inodes)**. P2b is amended, with its own arms and mutants, before its code. Nothing in P1 changes.

### 14.1 What P2a writes

The write-mount policy (§2.1) is unchanged. Every P2a operation is still one JBD2 transaction (§2.3) with the same step order. Step 2 (data, then flush) now also covers newly allocated blocks, so a crash before the commit leaves blocks written but not allocated. e2fsck treats such blocks as free, so they are harmless.

- **Extending `write`** (`off + len` > `i_size`):
  - Allocates the blocks from the old last block to the new last block.
  - Bytes between the old `i_size` and `off` are written as zeros. P2a creates no holes, because `ext4_read` stops at an unmapped block.
  - Updates `i_size` (lo and hi), `i_blocks` and the extents in the same transaction as the bitmap.
  - A start past `i_size` is allowed; the gap is zero-filled.
- **`truncate`** (new `.truncate`):
  - Shrinking frees every block past the new last block, trims or removes the extents, and updates `i_size` and `i_blocks`.
  - Growing allocates zeroed blocks, as an extending write does.
  - Length 0 leaves an empty extent header (`eh_entries = 0`).
- **`free_units`** (new `.free_units`, DDR-1213 P2b's optional op, for the gate): the free block count of the in-memory superblock (`c->j.sbpg`). The allocator writes the new count into the transaction's copy of block 0 (a copy of the in-memory page) and holds it as pending. The in-memory page takes it only once the commit block is durable: §2.3 step 3 writes the in-memory page straight to block 0 before the commit, so applying the count earlier would leave a crash before the commit with a block 0 that claims blocks the bitmap never took. So the guest's `dfree` follows the in-memory count after each commit, and the on-disk counts (group descriptor, block 0) are checked only by the host (H2, H3).
- **`shared_write`** stays 0. It is about writing back shared mappings, not about allocation, so it is not P2a's concern.

### 14.2 The allocator

- **Goal block:** one past the physical end of the file's last extent; for an empty file, the first block after the inode's group's inode table.
- **Scan:** from the goal to the end of the group's block range, then from the group's first data block back to the goal, then each later group in turn and wrapping round. The first free bit wins, so the result is deterministic for a given image and order of operations.
- **Group selection:** only groups whose `bg_flags` lack `BLOCK_UNINIT` are used. Initialising an uninitialised bitmap is P3. When no initialised group has room, the result is `-ENOSPC`.
- **Extents:** an allocated run that continues the last extent physically (and keeps it ≤ 32768 blocks) extends that extent. Otherwise it becomes a new extent. A fifth extent, or a write into a file whose header has depth > 0, is `-EFBIG`. The check runs before any block is allocated or any data byte moves.
- **Uninitialised extents:**
  - `ext4_write` into an uninitialised extent stays `-EFBIG`, as in P1.
  - An extending write or truncate on a file with any uninitialised extent is also `-EFBIG`, so P2a never has to split one or free through one. (Review fix, Codex on #220: the first code checked only the last extent. A shrink across an uninitialised extent earlier in the file then read its raw `ee_len`, which ext4 stores as 32768 plus the length, and would have cleared bitmap bits for up to 32768 blocks the file does not own.)
- **Per-group updates, in the transaction:**
  - the bitmap block: bits set or cleared, and its checksum recomputed as `bg_block_bitmap_csum_lo`/`_hi` = crc32c(`fsseed`, bitmap, `blocks_per_group / 8`);
  - the group descriptor block: `bg_free_blocks_count_lo`/`_hi` updated, `bg_checksum` recomputed (the low 16 bits of crc32c(`fsseed`, le32 group, the descriptor with the checksum field zeroed));
  - block 0: `s_free_blocks_count_lo`/`_hi` updated, superblock checksum recomputed;
  - the inode-table block: extents, size, `i_blocks`, `i_mtime`/`i_ctime`, inode checksum.
- **Transaction size:** one group costs at most 4 journaled blocks. A transaction that would exceed `E4J_MAX` (16) is refused with `-EFBIG` before anything is allocated. On the gate image there is one group.
- **Freed blocks:** in P2a these are only data blocks, which are never journaled (ordered data, §2.3). So no revoke record is needed: a later replay can never write a stale journal copy over a freed data block. Revoke records are needed once a journaled metadata block (a directory or extent-tree block) can be freed, which first happens in P3 (rmdir, depth-1 trees).

### 14.3 Gate: `smoke-fs-ext4w` grows; one arm changes target

The gate stays one gate on shard 5. Boot 1 gains guest arms, the host gains checks after boot 1, and a new boot pair (5 and 6; A6 took boot 4) crashes an extending write.

**E2X is retargeted (not loosened).** P1's E2X asserted that a write past the end is `-EFBIG`. That is P1's refusal of allocation, which P2a removes by design. The arm keeps its name and its errno and now asserts P2a's remaining refusal: a one-block append to `/W4.TXT` after G2, which needs a fifth extent because its goal block is `/W5.TXT`'s last, is `-EFBIG`, and the free-unit count is unchanged afterwards. The line becomes `PRADYOS_E4W_E2X r=-27 free=same`. This is the same kind of check as before (one exact errno, nothing written), aimed at the refusal that still exists.

**New guest arms (boot 1, before the crash hook):**

| Arm | Line | Proves |
|---|---|---|
| G1 | `PRADYOS_E4W_G1 wr=10000 size=10000 rd=ok dfree=3` | an extending write into the empty `/W3.TXT` (host-created) allocates exactly 3 blocks and reads back byte-exact |
| G2 | `PRADYOS_E4W_G2 ext=4 dfree=8` | four rounds of one-block appends, `/W4.TXT` then `/W5.TXT`, use 8 blocks and leave `W4` with exactly 4 extents (its goal block was taken each time) |
| G3 | `PRADYOS_E4W_G3 size=4096 dfree=-2` | `truncate(/W3.TXT, 4096)` frees exactly 2 blocks |
| G4 | `PRADYOS_E4W_G4 size=6000 rd=zeros` | `truncate(/W3.TXT, 6000)` grows it, and bytes 4096..5999 read as zero |
| G5 | `PRADYOS_E4W_G5 off=12288 size=12289 gap=zeros` | after pattern bytes are written over 4096..5999 and `/W3.TXT` is truncated to 5000, a one-byte write at 12288 leaves bytes 5000..12287 zero |

G4 and G5 check two different zero-fills, and neither is vacuous:
- **G4, new blocks.** G3 frees `W3`'s second and third blocks, which still hold G1's pattern bytes, and the goal rule (§14.2) gives the second back to G4. A grow that does not write the new block leaves the pattern on the device.
- **G5, the old last block's tail.** The shrink to 5000 does not zero bytes 5000..8191 of the second block, which hold the pattern G5's setup wrote. Growing must zero them. A grow that skips the tail shows the pattern in the gap.

A missing `memset` alone would not do as a mutant: the code builds each block in a scratch page, so dropping it writes stale memory, not the device's old bytes. The two mutants (W17, W18) therefore remove the writing of a new block the write does not cover and the zeroing of the old block's tail.

`dfree` is the change in `free_units` across the operation. The extent count in G2 comes from a new test-only probe op, `VFS_PC_E4EXT` (op 10 of `SYS_PCACHE_PROBE`). Like op 9, it returns `-EPERM` unless the boot selected `ext4w`.

**New host checks after boot 1**, on J1's `e2fsck -fy` output and the replayed copy that E3 checks. They run before E3's `rc=0` test, so a mutant reaches the arm that names its fault. H4 runs first: [Certain] measured on a copy of the gate image (e2fsprogs 1.47.0), a stale bitmap checksum prints `Block bitmap differences: Group 0 block bitmap does not match checksum.`, which also contains H1's string. The order is H4, H1, H2, H3, H5, then H6:

| Arm | Fails when the e2fsck -fn output (or debugfs) shows |
|---|---|
| H1 | `Block bitmap differences` |
| H2 | `Free blocks count wrong for group` |
| H3 | `Free blocks count wrong (` (the superblock's count) |
| H4 | `does not match checksum` (a bitmap checksum) or `descriptor checksums are invalid` (a descriptor checksum), both measured |
| H5 | `i_blocks is` |
| H6 | debugfs `stat /W3.TXT` shows size 12289, and `cat` hashes to 5000 pattern bytes (`'a' + i % 26`), 7288 zeros, then `Z` |

E3's own `e2fsck -fy rc=0` and `-fn rc=0` stay as they are, after H1-H6. `dfree` is free units before minus after, so allocation is positive and freeing negative.

**New boots 5 and 6** (after E8, on a fresh copy of the gate image):
- Boot 5 runs a third build of the probe, phase 3 (`QEMU_PROBES=ext4w3`, pack name `e4wtest3`). It arms the crash hook and writes 4096 pattern bytes at offset 4096 of the empty `/W6.TXT` (`[ext4] crash-after-commit seq=`). `sys_write` passes at most 4096 bytes to the filesystem per call, so an 8192-byte write would be two transactions and the hook would stop the first. This one write is a single transaction that allocates two blocks, the zero-filled gap block and the data block, so R1 expects size 8192, 4096 zeros, then the pattern. `VFS_PC_E4CRASH` and `VFS_PC_E4EXT` accept `ext4w3` as well as `ext4w`.
- Boot 6 mounts the crashed image (replay: `[ext4] replay txns=1 blocks=4 revoked=0 ok`) and runs phase 2, which now also prints `PRADYOS_E4W_R1 size=<n> rd=ok|bad` for `/W6.TXT`. Every phase-2 boot prints the line; only boot 6's sentinel requires `size=8192 rd=ok`.
- The host then requires `e2fsck -fn rc=0` with no `needs_recovery`, and none of H1-H4's strings in that output, as arm R2.
- `blocks=4` is the bitmap, the descriptor, block 0 and the inode block. It is exact, so a transaction that leaves one out fails R1's replay line.

**Gate image and probe pack.** `ext4w-image` gains empty `/W3.TXT` to `/W6.TXT` (the earlier arms find their blocks with `debugfs bmap`, so moved block numbers change nothing). Truncate is `SYS_FTRUNCATE` (94). The probe pack grows from 10 to 11 programs (`e4wtest3`), so smoke-probepack's exact count becomes `n=11`.

### 14.4 Mutants (P2a), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| W8 | allocation does not set the bitmap bit | G2 (measured; see below) |
| W8b | truncate frees a block but leaves its bitmap bit set | H1 |
| W9 | the group descriptor's free count is not changed | H2 |
| W10 | the free count is changed in the in-memory superblock but not in the journaled block 0 | R2 (`Free blocks count wrong (`) |
| W11 | the bitmap checksum is not recomputed | H4 |
| W12 | the fifth-extent check is removed | E2X |
| W13 | an extending write does not update `i_size` | G1 |
| W14 | `i_blocks` is not updated | H5 |
| W15 | truncate-shrink clears the bits but changes neither free count | G3 (`dfree=0`) |
| W16 | the superblock block is not added to the transaction (it is written in place outside the journal) | R1 (`blocks=3`) |
| W17 | a new block the write does not cover is not written (a grow's zero-fill) | G4 |
| W18 | the old last block's tail past the old size is not zeroed | G5 |

[Certain] W8 was aimed at H1 and lands on G2, measured on the P2a code commit `ba24a42` (local screen, QEMU TCG): G2 printed `ext=1 dfree=8` against `ext=4`. With the bit never set, the goal scan hands the next file the block it just gave the previous one, so the interleaved writes of `/W4.TXT` and `/W5.TXT` extend one contiguous run each and every file ends in a single extent; the boot-1 sentinel fails before the host checks run. H1 therefore had no mutant, and W8b (added after the screen) gives it one: the counts still move, so G3 passes and H4 sees a consistent checksum, and e2fsck reports the stale bits as `Block bitmap differences:  -(1295--1296)`. The other ten landed where the table says. H3 and H6 have no mutant of their own: H3 for the reason below, and H6 checks the same bytes G5 reads in the guest, which W18 reaches first.

W10 targets R2, not H3. After a normal commit the journal close writes the in-memory page to block 0, which repairs the stale journaled copy, and boot 1's crashed transaction (C1) does not touch block 0. Only a replay of an allocating transaction (boot 6) exposes the stale copy.

Vacuity check, written before the code (NON-NEGOTIABLE 3). On the P1 tree:
- G1 to G5 fail, because extending writes and truncate do not exist;
- E2X in its new form fails (P1 returns `-EFBIG` for any extending write, but `free=same` needs `free_units`, which P1 lacks);
- R1 fails, because P1's extending write is refused before the crash hook.

H1 to H5 pass on P1, as they must: P1 allocates nothing. Their strength comes from the mutants, not from the P1 tree.

### 14.5 Size and not gated

- Size: the allocator and truncate are about 4 to 6 KiB of `kernel.bin`; the probe grows inside the probe pack (DDR-1215), so it adds nothing to `kernel.bin`. Measured in CI on the code commit.
- Not gated, added to §6:
  - more than one block group: the gate image has one group, and building a multi-group writable image under 16 MiB needs non-default mkfs geometry;
  - the `BLOCK_UNINIT` skip;
  - the `E4J_MAX` refusal for a transaction spanning many groups;
  - `-ENOSPC`, because the gate image never fills;
  - ordered-data timing for newly allocated blocks (as in §6);
  - extending or truncating a file with any uninitialised extent (`-EFBIG`), because mkfs and debugfs `write` do not create uninitialised extents on the gate image.

### 14.5a Measured before code: block 0 stays in the transaction

[Certain] Measured on a copy of the gate image (e2fsprogs 1.47.0): with only the superblock's `s_free_blocks_count` stale (debugfs `ssv free_blocks_count`, 100 below the true count), `e2fsck -fn` prints `Free blocks count wrong (2702, counted=2802).` and exits 0, but `e2fsck -fy` fixes it and exits 1. E3 requires `-fy` rc 0 on the crashed copy, whose superblock is whatever the replay left. So the superblock's free count is journaled with the bitmap, the descriptor and the inode block (§14.2), and R1's exact `blocks=4` stands. Leaving block 0 out of the transaction, as Linux does at run time, would turn E3 red after every crashed allocation; W16 is that mutant.

### 14.6 P2b outline (amended before its code; the amendment is §15)

`create` and `unlink`, the inode bitmap (with `INODE_UNINIT` groups skipped, as `BLOCK_UNINIT` ones are), linear directory insert and delete with the directory block's tail checksum (a directory with `EXT4_INDEX_FL` is `-EROFS`), and the open-but-unlinked rule through ext4's own orphan list (`s_last_orphan` chained through `i_dtime`). Its arms and mutants come in its own amendment.

## 15. Amendment 8 (before P2b code): names and inodes

P2b gives ext4 `create`, `unlink` and the open-but-unlinked rule (§14.6). It stacks on P2a's allocator and transaction. As before, every claim marked [Certain] was measured, here with e2fsprogs 1.47.0 on copies of the gate image (debugfs `freei`, `set_bg`, `ssv`, `sif`, `unlink`, `write`, and a raw write into a directory block's tail).

### 15.1 What P2b writes

- **`create(path)`** makes an empty regular file in an existing directory:
  - The parent directory must exist and lack `EXT4_INDEX_FL` (0x1000); an indexed directory is `-EROFS`. Every one of its blocks must end in a checksum tail (a 12-byte entry with inode 0, `rec_len` 12, file type 0xDE); a block without one is `-EROFS`. PRADYOS never converts a directory's format.
  - The name is 1 to 255 bytes. A name that already exists is `-EEXIST`.
  - **Inode:** the first free bit at or after `s_first_ino` in the inode bitmap of the parent's group, then the other groups in order. Groups with `INODE_UNINIT` (0x1 in `bg_flags`) are skipped, as P2a skips `BLOCK_UNINIT`. No free inode is `-ENOSPC`.
  - **Group descriptor:** `bg_free_inodes_count` (0x0E, hi 0x2E) drops by one. If the inode's index is at or past `inodes_per_group - bg_itable_unused`, `bg_itable_unused` (0x1C, hi 0x32) becomes `inodes_per_group - index - 1`. Then the inode bitmap checksum goes into 0x1A and 0x3A, `crc32c(fs seed, bitmap, inodes_per_group / 8)`, and the descriptor checksum as in P2a.
  - **Superblock:** `s_free_inodes_count` (0x10) drops by one, in block 0's journaled copy, and in the in-memory page only after a durable commit (the P2a rule of §14.1, which now carries three pending values: free blocks, free inodes, and the orphan head of §15.3).
  - **The new inode** is written whole (256 bytes, zeroed first). Mode 0100644, uid 0, gid 0, links 1, size 0, `i_blocks` 0, flags `EXT4_EXTENTS_FL` with an empty depth-0 extent header (magic 0xF30A, 0 entries, max 4). `i_extra_isize` is the superblock's `s_want_extra_isize`. atime, ctime, mtime and crtime are the current time, each with its `_extra` field as in A5 §12.3. `i_generation` is the slot's old generation plus one, so a reused inode number gets a new checksum seed. Then the inode checksum.
  - **Directory entry:** `ext4_dir_entry_2` with file type 1, its record length the name length plus 8 rounded up to 4. It goes into the first block with room: either an entry with inode 0 whose `rec_len` fits it, or the slack after an entry's own length. That block's tail checksum is recomputed: `crc32c` over the block up to the tail, seeded with the directory inode's seed (`crc32c(crc32c(fs seed, le32 ino), le32 generation)`, the seed the inode checksum already uses).
  - **Growth:** when no block has room, the directory gets one more block from P2a's allocator (goal: the end of its last extent). The block holds the new entry with `rec_len` `block_size - 12`, then the tail. The directory's extents follow P2a's rules; a fifth extent makes the create fail with `-ENOSPC`. Its `i_size` grows by one block and its `i_blocks` with it. Directory blocks are metadata, so they are journaled; P2b never frees one (directories do not shrink, and `rmdir` is P3).
  - The parent's mtime and ctime are updated, and its inode checksum.
  - **One transaction:** the inode bitmap, the descriptor block, block 0, the new inode's table block, the parent's table block when it differs, and the directory block; on growth also the block bitmap. That is at most 7 blocks, inside `E4J_MAX` (16).
- **`unlink(path, name_only)`** on a regular file (a directory is `-EISDIR`):
  - The entry is removed. If it is not the first in its block, its `rec_len` is added to the previous entry's. If it is the first, its inode field becomes 0 and its `rec_len` stays. The block's tail checksum is recomputed. Then the parent's mtime, ctime and checksum.
  - The file's `i_links_count` drops by one. P2b adds no `link`, so on volumes PRADYOS wrote this is the last name; a count still above 0 (a name another system made) leaves the inode and returns 1, as DDR-1213 P5.1's contract says.
  - **At zero, `name_only` 0 (no open description):** the inode is freed in the same transaction. P2a's truncate path frees its data blocks (to size 0), the inode bit is cleared, `bg_free_inodes_count` and `s_free_inodes_count` rise by one, `i_dtime` becomes the current time, and the inode checksum is recomputed. Mode and the zeroed extent header stay, as Linux leaves them.
  - **At zero, `name_only` 1 (an open description holds it):** the inode goes on ext4's orphan list instead (§15.3). The inode and its blocks stay allocated until `release`.
  - **One transaction:** the directory block, the parent's and the file's table blocks, block 0, and on a free the block bitmap, the inode bitmap and the descriptor block. Freed data blocks are never journaled (ordered data, §2.3), so no revoke record is needed (§14.2's rule still holds: P2b frees no metadata block).
- **`release(f)`** (DDR-1213 P2b's op, called at the last close of an orphan): the inode leaves the orphan list (§15.3), then is freed exactly as an unlink with no description frees it. One transaction.
- **`links(f)`** returns `i_links_count`, so `fstat` reports the count the disk holds.

### 15.2 The open-but-unlinked rule needs `ident`

The VFS orphans a held file only on a driver with `ident` and `open` (DDR-1213 P2b), and ext4 already has both: `ident` is the inode number. P2b adds `release`, so `vfs_unlink` passes `name_only` 1 for a held file and calls `release` at the last close.

### 15.3 The orphan list

- **On disk** it is ext4's own: `s_last_orphan` (superblock 0xE8) names the first orphan, and each orphan's `i_dtime` names the next (0 ends the chain). A held unlink puts the inode at the head: its `i_dtime` takes the old head, and the head becomes this inode. The head is block 0's third pending value: it reaches the in-memory page only after the commit is durable.
- **`release`** walks the chain from the head, at most `s_inodes_count` steps, to find the predecessor. If the inode is the head, the head becomes its `i_dtime`; otherwise the predecessor's `i_dtime` takes it (that table block joins the transaction). An inode not on the chain is freed anyway and the walk's result is printed once (`[ext4] orphan not listed ino=`): its blocks must not leak. Not gated (§15.6).
- **At mount**, after the journal replay and before the volume is writable, every inode on the chain is freed, one transaction each, the head moving to the next. The kernel prints `[ext4] orphans freed=<n>`, and nothing when `n` is 0. The walk stops, and the mount stays read-only with `[ext4] read-only: orphan list`, on a chain longer than `s_inodes_count`, an inode number out of range, an inode whose bit is clear, or an inode with links above 0. Linux truncates a linked orphan (an interrupted truncate); PRADYOS never lists one, and does not guess. This is the step a crash with a held, unlinked file needs: e2fsck `-fy` does the same ([Certain] measured: `Clearing orphaned inode 17 (uid=0, gid=0, mode=0100644, size=8192)`, rc 0), and `-fn` reports the listed inode as faults (`Deleted inode 17 has zero dtime`, `Block bitmap differences:  -(1294--1295)`, `Inode bitmap differences:  -17`).
- **`orphan_file`** (COMPAT 0x1000), the newer orphan scheme: a volume with it stays read-only (`[ext4] read-only: features`). Mixing two orphan schemes on one volume is not a step PRADYOS takes without a design. The gate image does not have it ([Certain] `dumpe2fs -h`: `has_journal ext_attr resize_inode dir_index filetype extent 64bit flex_bg sparse_super large_file huge_file dir_nlink extra_isize metadata_csum`). Not gated.

### 15.4 Gate: `smoke-fs-ext4w` grows again

**Image.** `ext4w-image` gains:
- `/W7.TXT`, 8192 pattern bytes (two blocks), for the plain unlink;
- `/D/`, a directory whose only block is full. Its 16 files have names of 248 bytes (15 of them) and 212 bytes (one), so their entries take exactly the 4060 bytes between `..` and the tail. [Certain] measured: `mkfs.ext4 -d` makes `/D` 4096 bytes with flags 0x80000 (no index), and a debugfs `write` into it grows it to 8192 with `e2fsck -fn` rc 0. If `mkfs` ever left room, N3's host check (`/D` 8192) fails on correct code, so the precondition checks itself.

**Boot 1, guest** (phase 1, before C1):

| Arm | Line | What it shows |
|---|---|---|
| N1 | `PRADYOS_E4W_N1 cr=0 wr=5000 rd=ok dfree=2 .` | `open(/ext4/N1.TXT, O_CREAT\|O_RDWR)`, 5000 pattern bytes, closed, reopened and read back |
| N2 | `PRADYOS_E4W_N2 r=0 open=-2 dfree=-2 .` | `unlink(/ext4/W7.TXT)` with no description open: the name is gone and both blocks are free |
| N3 | `PRADYOS_E4W_N3 cr=0 dfree=1 .` | `open(/ext4/D/NEW.TXT, O_CREAT)` in the full directory: one new directory block |
| N4 | `PRADYOS_E4W_N4 r=0 rd=ok held=0 closed=-1 .` | `/ext4/N4.TXT` created with 4096 bytes and kept open, then unlinked: the unlink frees nothing (`held=0`), the open descriptor still reads the bytes, and the close frees the block (`closed=-1`) |

**Host, after boot 1.** New checks join P2a's, on the same J1 `e2fsck -fy` output, in this order (each string [Certain] measured):

| Arm | String | Fault it names |
|---|---|---|
| H9 | `inode bitmap does not match checksum` | the inode bitmap checksum |
| H4 | (P2a) | block bitmap or descriptor checksum |
| H12 | `invalid unused inodes count` | `bg_itable_unused` |
| H1 | (P2a) | block bitmap |
| H7 | `Inode bitmap differences:  ` followed by `+`, `-` or `(` | the inode bitmap |
| H2, H3 | (P2a) | block counts |
| H8 | `Free inodes count wrong for group` | the group's free inodes |
| H11 | `Free inodes count wrong (` | the superblock's free inodes |
| H5 | (P2a) | `i_blocks` |
| H10 | `passes checks but fails checksum` | a directory block's tail checksum |
| H13 | `Unattached inode` | an inode with no name and links above 0 |

H9 runs before H4 because the inode bitmap checksum message (`Inode bitmap differences: Group 0 inode bitmap does not match checksum.`) also contains H4's `does not match checksum`. H12 runs before H7 and H8 because a stale `bg_itable_unused` also produces inode bitmap and directory-entry messages ([Certain] measured: `Group descriptor 0 has invalid unused inodes count 4079.`, then `Entry 'N1' in / (2) references inode 18 found in group 0's unused inodes area.`).

Two more host arms:
- **N5**, on the raw image after boot 1 (before J1's `e2fsck -fy`, which would clear an orphan list): `dumpe2fs -h` prints no `First orphan inode` line, because N4's close released its orphan.
- **N6**, on J1's replayed copy, with debugfs: `/N1.TXT` has links 1, mode 0100644, size 5000 and the pattern's SHA-256; `/W7.TXT` and `/N4.TXT` are not found; `/D` is 8192 bytes and `ls /D` lists `NEW.TXT`.

**Boots 7 and 8, the orphan list after a crash** (on a fresh image):
- **Boot 7** (`QEMU_PROBES=ext4w4`, new phase 4 and probe program `e4wtest4`; the probe pack goes from 11 to 12): `/ext4/O1.TXT` is created with 4096 bytes and kept open, the crash hook is armed, and the file is unlinked. The kernel stops after the unlink's commit block (`[ext4] crash-after-commit seq=`).
- **O1, host**, on a copy: debugfs `jr` replays the journal and nothing else, then `dumpe2fs -h` must print `First orphan inode: <n>`, and debugfs `stat <n>` must show `Links: 0`. (Corrected before the code commit: the first draft used `e2fsck -fy -E journal_only`, which was not measured. [Certain] measured on boot 7's image: e2fsck with `-fy`, `-y` or `-p` and `-E journal_only` clears the orphan list straight after the replay (`Clearing orphaned inode 36 (uid=0, gid=0, mode=0100644, size=4096)`), and `-n` skips the replay. debugfs `jr` leaves `First orphan inode: 36` and `Links: 0`.)
- **Boot 8** (no probe, mount only, as boot 4): the kernel replays, then frees the orphan. **O2** is the required line `[ext4] orphans freed=1`.
- **O3, host**: `e2fsck -fn` rc 0, no `First orphan inode` line, none of the H strings, and no `needs_recovery`.

R2's forbidden list (P2a) gains H7, H8, H9, H11 and H12's strings.

### 15.5 Mutants (P2b), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| W23 | a free leaves the inode's bitmap bit set (the counts still move) | H7 |
| W24 | create does not lower `bg_free_inodes_count` | H8 |
| W25 | the inode bitmap checksum is not recomputed | H9 |
| W26 | an inserted entry's block keeps its old tail checksum | H10 |
| W27 | unlink removes the name but neither lowers the link count nor frees | N2 (`dfree=0`) |
| W28 | create returns `-ENOSPC` instead of growing a full directory | N3 |
| W29 | `release` frees the inode but leaves it on the orphan list | N5 |
| W30 | mount skips the orphan list | O2 |
| W31 | a held unlink does not put the inode on the orphan list (it stays allocated with links 0) | O1 |
| W32 | create does not update `bg_itable_unused` | H12 |

The mutant arms follow from P2a's lesson (§14.4, W8): a mutant that breaks allocation itself (a bit never set) is caught by a guest arm before any host string, so the bitmap mutant W23 breaks the free path instead, where the counts stay right and only the bit is wrong.

H11 and H13 have no mutant. H11 for H3's reason (§14.4): the close writes the in-memory superblock, which repairs a stale journaled count; R2 and O3 carry its string after a replay. H13 is a backstop: the unlink mutant that would leave an unattached inode (W27) is caught by N2 first.

**Vacuity, written before the code.** On the P2a tree:
- N1 to N4 fail: ext4 has no `create`, so `open(O_CREAT)` returns `-ENOENT`, and `unlink` fails (ext4 has no `unlink`);
- N6, O1 and O2 fail: the files are never made, and no orphan line is printed.

N5, H7 to H13 and O3 pass on P2a, as they must: P2a creates, frees and lists nothing. Their strength comes from the mutants.

### 15.6 Size and not gated

- **Size:** about 4 to 6 KiB of `kernel.bin`, measured in CI on the code commit. `e4wtest4` lives in the probe pack.
- **Not gated**, added to §6:
  - inode allocation past group 0, and the `INODE_UNINIT` skip (the gate image has one group);
  - the `-EROFS` refusals (an indexed directory, a block without a tail) and the directory's fifth-extent `-ENOSPC`;
  - `-EEXIST` (sys_open tries `open` first, so only a race reaches it);
  - the mount-time read-only refusals of a damaged orphan list other than a cycle (an out-of-range or unreadable entry, a linked orphan; a cycle is gated by O4 and O5, §15.8), and `release` of an inode not on the chain;
  - a failed directory-block read during path lookup returning `-EIO` (§15.8; no block-device fault injection);
  - the §15.9 fixes: the unreclaimable-inode refusal on unlink (an uninitialised extent or an `i_file_acl` block), the `-EIO` stop on a failed unlink preflight, an inode read error in lookup, a failed predecessor read in release (no fault injection, no such file in the gate image), the write-mount refusal without `filetype` (one image only), and `fstat`'s 0 links (no arm reads it);
  - an unlink returning 1 (a name another system made; P2b has no `link`);
  - `orphan_file` volumes staying read-only;
  - `i_generation`'s increment (no reader of it in PRADYOS).
- QEMU (TCG) only, not verified on real hardware.

### 15.7 Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened: arms and two boots are added, and the probe pack's exact count moves from 11 to 12 with the new program. The on-disk structures are ext4's own (the orphan list included), so no PRADYOS format changes.

### 15.8 Review findings on #222 (Codex, `a05aedb`)

Two P2 findings, both checked against the code and both real.

1. **A failed directory read in path lookup is scanned as if it succeeded.** `e4_dir_lookup` ignores `e4_read_block`'s result and searches `c->blkbuf`, which still holds whatever block was read last. A stale dirent with the wanted name can then name the wrong parent, and a create or unlink commits there.
   - **Fix.** A failed read sets `c->lkerr` and the lookup returns 0. `e4_resolve` clears `lkerr` first. `e4_parent` returns `-EIO` (not `-ENOENT`) when the lookup failed on a read, so a create, unlink, link, rename or mkdir stops before its transaction opens.
   - **Not gated.** It needs a block-device read error at a chosen block, and there is no fault injection for the virtio-blk path (the same gap as DDR-1213 P3.3). Recorded in §15.6's list.
   - **Left alone, recorded.** `ext4_read` and `ext4_readdir` also ignore a failed block read. They are read paths (no mutation follows) and predate P2b; P3d's checksum checks catch most stale blocks there but not all. Not changed here.

2. **A cyclic orphan list is half-freed before the mount refuses.** `e4_orphans` frees the head and moves `s_last_orphan` to its `i_dtime` link in one transaction. If the head links to itself, the next iteration finds the same, now-free inode, `e4_orphan_free` fails (`-EIO`, a clear bit) and the mount stays read-only, but the first free has committed and the superblock still names a freed inode.
   - **Fix.** Before freeing anything, `e4_orphans` walks the whole list once with two cursors (one step and two steps; Floyd). Every entry must be in range and readable. If the cursors meet, it prints `[ext4] orphan list cycle ino=<n>`, frees nothing and returns `-EIO`, so the mount stays read-only with `why = "orphan list"`. The walk costs at most about three inode reads per list entry, once per mount, and the list is empty on a clean volume.
   - **Gate, new arms in `smoke-fs-ext4w`, boot 8b** (after O3, so the image is clean): the host makes `/CY.TXT`, sets its links to 0 and its `i_dtime` to its own inode number, unlinks the name, and sets `s_last_orphan` to it (`debugfs`).
     - **O4 (guest):** the mount prints `[ext4] orphan list cycle ino=` and `[ext4] read-only: orphan list`; `[ext4] orphans freed` is forbidden.
     - **O5 (host):** after the boot, `debugfs testi` still says the inode is marked in use, and `dumpe2fs` still names it as the first orphan. Nothing was written.
   - **Vacuity check, before writing.** On the unfixed tree the mount frees the inode, then refuses: no cycle line, so O4 is red, and the inode is no longer in use, so O5 is red. On a correct tree both pass.
   - **Mutant W32b:** skip the walk. Expected red on O4 (no cycle line) and O5 (inode freed). (Named W33 when written and run as branch `mut/e4p3b3-W33`; renamed because W33 is §16.3's link-count mutant; the source marker at the `e4_orphan_walk` call is renamed with it.)

### 15.9 Review findings on #222 (CodeRabbit, `2754d56`)

Ten findings: four Major, six Minor. Each was checked against the code. Seven are fixed here; three are answered and left.

**Fixed (Major).**

1. **A held last-link unlink commits an inode that can never be freed.** The `name_only` branch of `ext4_unlink` puts a last-link file on the orphan list without checking that `e4_inode_free` can reclaim it. If the inode has an uninitialised extent, or a layout P2b cannot trim, `e4_eh_ok` refuses it at the last close: `ext4_release` only logs, the inode stays on the list, and every later mount refuses the list and stays read-only.
   - **Fix.** A new `e4_reclaim_ok(in)` is the one test for "this driver can free this inode". `e4_inode_free` uses it. `ext4_unlink` calls it before touching the directory whenever the unlink removes the last link, held or not, and returns `-EFBIG` (the value `e4_inode_free` already returned) with nothing written. Unlinks that leave a name are unchanged: they free nothing.
2. **A failed unlink preflight is read as "not open".** `vfs_unlink` opens the path first to find the inode it may be holding. `ext4_open` returned -1 for every failure, so a read error looked like a missing file: `held` stayed 0 and the driver freed an inode that an open description still names.
   - **Fix.** `ext4_open` returns `-EIO` when the lookup failed on a read (`c->lkerr`, below), and `-ENOMEM` when it cannot allocate its inode page. `vfs_unlink` stops with that error when the preflight returns `-EIO` or `-ENOMEM`, before the driver is called. SFS and FAT32 return -1 from `open`, so their path is unchanged. (The `-ENOMEM` case was added after CodeRabbit's follow-up on `c50302c`.)
   - **Carried to P3a.** `rename_r` has the same two preflights (source and destination). P3a, which gives ext4 a `.rename`, applies the same `-EIO` stop to both when it is merged up.
3. **The file-type byte is written on a volume without `filetype`.** `e4_dir_put` writes 1 into byte 7. Without the `filetype` incompat feature, byte 7 is the high byte of a 16-bit `name_len`, so the new entry's name length reads as 256 + n to any other reader. The write-mount check allowed such a volume.
   - **Fix.** A writable mount now needs `filetype` (incompat 0x2), alongside the other required features; without it the mount stays read-only with `why = "features"`. Every `mkfs.ext4` default sets it. One check covers P2b's create and P3b's `mkdir` (which writes types 2), so neither writer needs a second layout.
4. **A failed predecessor read lets release free an inode still on the list.** In `e4_orphan_free`, a read error while walking the list ended the walk with no predecessor. The function printed `orphan not listed`, then freed the inode and committed, leaving the predecessor's link naming a free inode.
   - **Fix.** A failed read returns `-EIO` and drops the transaction, and so does a walk that stops at the inode-count bound without reaching the end (a cycle that does not pass through this inode; added after CodeRabbit's follow-up on `c50302c`). "Not listed" is concluded only when the walk reaches the end of the list (a 0 link).

**Fixed (Minor, plainly correct, carried into this push).**

5. **Inode read failures in path lookup did not set `lkerr`.** `e4_resolve` now sets `c->lkerr` when the root or a child inode cannot be read, so `e4_parent` returns `-EIO` there as well, and fix 2's `-EIO` covers them.
6. **An extended-attribute block was leaked on free.** `e4_inode_free` cleared the inode but left its `i_file_acl` block (inode offsets 0x68 and 0x76) set in the block bitmap. `e4_reclaim_ok` now refuses an inode with a nonzero `i_file_acl`, so such a file is not freed by P2b at all (its unlink returns `-EFBIG`, and an orphan carrying one keeps the mount read-only). Freeing the block, with its reference count, is left until a phase needs it. Small extended attributes live in the 256-byte inode and are not affected.
7. **`fstat` reported 1 link for an unlinked ext4 file.** `vfs_links` turned a 0 from the driver into 1. It now keeps any count of 0 or more and uses 1 only when the driver has no `.links` or returns an error. `sfs_links` never returns 0, so SFS is unchanged; no gate opens a file by path after its last name is gone, so no arm reads the new 0.
8. **Two gate checks accepted a failed `dumpe2fs`.** N5 and O3 searched `dumpe2fs -h` output for `First orphan inode` without checking the command ran. Both now capture the header first and fail with `inspection failed` when `dumpe2fs` returns nonzero. O3 reads `needs_recovery` from the same capture.

**Answered and left.**

9. **Names longer than 15 bytes are missing from `getdents`.** True, and not new: `ext4_readdir` has skipped them since the read-only driver, because `fs_list` in `kernel/main.c` passes a 16-byte buffer through the VFS. Widening it changes the VFS readdir contract for every driver. Recorded as a limit; not changed in P2b. (Repaired by DDR-1237.)
10. **`sys_open` and `sys_unlink` turn backend errors into `ENOENT`.** True for every driver, and older than P2b. Changing the syscall boundary changes what existing gates see. Recorded as a limit; not changed here.

**Not gated.** Fixes 1, 2, 4, 5 and 6 need an uninitialised extent or an xattr block on a file the guest holds open, or a read error at a chosen block, and there is no fault injection on the virtio-blk path (the same gap as §15.8 item 1). Fix 3 needs a second image without `filetype`. Fix 7 changes a value no arm reads. These join §15.6's not-gated list. Fix 8 makes two existing checks stricter; it adds no arm, so it needs no mutant.

### 15.10 Review finding on #222 (CodeRabbit, `1f0ea09`)

One Major finding, checked against the code and real.

1. **A held last-link unlink can commit an orphan whose release never fits one transaction.** A transaction holds at most `E4J_MAX` (16) blocks. An unheld last-link unlink frees the inode inside its own transaction, so a reclaim that is too big fails there with `-EFBIG` and nothing is written. A held one (`name_only`) commits only the orphan step. The reclaim waits for the last close, in a transaction of its own that touches:
   - the inode's table block;
   - block 0;
   - the predecessor's table block, when the inode is not the list head;
   - the inode bitmap;
   - one block bitmap per block group the extents cover;
   - each group-descriptor block that covers one of those groups or the inode's group.

   Four extents of up to 32768 blocks each can cover more groups than that leaves room for (a writable mount needs 4 KiB blocks, `e4j_init`; with the default 32768 blocks per group four extents cover at most 8 groups, and the count passes 16 when their descriptors sit in several descriptor blocks (64 groups each with 64-byte descriptors, 128 with 32-byte ones); with fewer blocks per group, `mke2fs -g`, many more groups). Release then fails with `-EFBIG` at every close and every mount. The inode stays on the orphan list and the volume stays read-only.
   - **Fix.** `e4_reclaim_ok` becomes `e4_reclaim_ok(c, ino, in)`. Besides its two existing refusals (an extent layout `e4_trim` cannot handle, an `i_file_acl` block), it counts that release transaction's blocks from the inode alone, without opening any of them:
     - 4 fixed blocks: the inode's table block, block 0, the inode bitmap, and the predecessor's table block, always counted;
     - one block bitmap per distinct group the extents cover;
     - one per distinct group-descriptor block among those groups and the inode's group.

     It returns `-EFBIG` when the count passes `E4J_MAX`. `ext4_unlink` already calls it before writing anything whenever the unlink removes the last link, held or not, so a held unlink whose release could not fit returns `-EFBIG` with nothing written.
   - **Unheld unlinks keep their behaviour.** An unheld last-link unlink's transaction holds every block of that count except the predecessor's, plus the directory block, and often the parent's table block. So it is never smaller than the count, and the earlier refusal fires only where the old code would have failed with `-EFBIG` anyway.
   - **Carried up.** P3a's rename onto a held destination and P3c/P3d's versions of `e4_reclaim_ok` take the same count when this is merged up.
   - **Not gated.** With the default group size it needs a volume of several GiB with scattered extents. A small-group image (`mke2fs -b 4096 -g 1024`, 4 MiB groups, about 64 MiB with a file of about 50 MiB) could reach it, and is a recorded follow-up arm, not built in P2b. Joins §15.6's not-gated list. (Corrected after merge: the first text gave a 1 KiB-block image, which mounts read-only.)

### 15.11 Review follow-up on #222 (CodeRabbit, `a146848`)

CodeRabbit confirmed §15.10 and raised one more case. It is real.

1. **An open orphan can grow past the release limit after the unlink check.** §15.10 checks the reclaim count when the last name goes. The file is still open, though, and `e4_grow_write` can add extents in new block groups. Once the count passes `E4J_MAX`, release and mount recovery both refuse the inode, and the volume stays read-only.
   - **Fix.** `e4_grow_write` plans the new extents in the running transaction before writing any data (step 1). Right after the plan, if the inode's link count is 0 (an open orphan), it calls `e4_reclaim_ok(c, ino, in)` on the planned copy. If the count would pass the limit, the write returns `-EFBIG` and drops the transaction before step 2, so no data block, bitmap or size changes. Files that still have a name are not checked: their own unlink checks later, and refuses atomically.
   - **Other paths.** An in-place overwrite adds no extent, and truncate only removes extents, so neither can raise the count. P3c's depth-1 growth path goes through the same `e4_grow_write` and inherits the check when this is merged up.
   - **Not gated**, for §15.10's reason (a multi-GiB volume at the default group size; the small-group follow-up arm would cover it). Joins §15.6's not-gated list.

## 16. Amendment 9 (before P3a code): P3 is split; P3a is `link` and `rename`

§2.7 lists P3 as one step, but it holds four separable features:
- second names: `link`, and `rename` of regular files;
- directories: `mkdir`, `rmdir` and directory renames, which change `..`, the parents' link counts and need new system calls (the VFS has no `mkdir` op today);
- depth-1 extent trees;
- read-side checksum verification and batching several operations per transaction.

One feature per PR, so P3 becomes **P3a (this amendment)**, then P3b (directories), P3c (depth-1 extents) and P3d (read-side checksums and batching). Each is amended, with its own arms and mutants, before its code. Nothing in P1, P2a or P2b changes.

**Recorded side effect of P2b.** DDR-1213 P5.1's `link_r` returns `-EPERM` on a filesystem that can create files and `-EROFS` on one that cannot. P2b gave ext4 `create`, so since P2b a link on ext4 is `-EPERM`, not `-EROFS`. No gate asserted the old value ([Certain] `grep` of the gates: only `vfstest` W5 touches ext4, with `fchmod`). P3a gives ext4 `link`, which replaces both answers.

### 16.1 What P3a writes

Every P3a operation is one JBD2 transaction with P2b's rules: the in-memory superblock takes block 0's pending values only after a durable commit, and freed data blocks are never journaled.

- **`link(old, new)`** adds a name for a regular file:
  - `old` must name a regular file; a directory is `-EPERM` (POSIX), anything else `-EPERM`.
  - `new`'s parent must pass P2b's directory checks (no `EXT4_INDEX_FL`, every block with a tail); otherwise `-EROFS`. A `new` that exists is `-EEXIST`. Both are on the one mount: the VFS routes a path to one mount, so a cross-mount link never reaches the driver.
  - `i_links_count` at 65000 (`EXT4_LINK_MAX`) is `-EMLINK`.
  - The entry is inserted exactly as P2b's create inserts one (file type 1, first block with room, growth by one block, the tail checksum). The file's `i_links_count` rises by one and its ctime is set (`_extra` included), then its inode checksum. The parent's mtime, ctime and checksum, as in P2b.
  - **One transaction:** the directory block, the parent's and the file's table blocks, and on growth the block bitmap, the descriptor block and block 0. At most 6 blocks.
- **`rename(old, new, dst_held)`** of a regular file, within the mount, in one directory or across two:
  - `old` must name a regular file; a directory is `-EISDIR` until P3b. A `new` that names a directory is `-EISDIR`. Both parents pass P2b's directory checks.
  - **Same inode:** when `new` already names `old`'s inode (two links to one file), nothing changes and the result is 0, as POSIX requires.
  - **No `new`:** the entry is inserted in `new`'s parent (P2b's insert, growth included), then `old`'s entry is removed (P2b's removal). Insert first, so a full directory fails with nothing removed.
  - **`new` names another regular file:** `new`'s entry keeps its place and takes `old`'s inode number (Linux's `ext4_setent`), so `new` names a file at every moment; then `old`'s entry is removed. The replaced inode loses one link:
    - links still above 0: it keeps its other names, and the result is 1 (DDR-1213 P5.1's contract);
    - links 0 and `dst_held` 0: it is freed in the same transaction, as P2b's unlink frees one;
    - links 0 and `dst_held` 1: it goes on the orphan list in the same transaction (§15.3), and `release` frees it at the last close. ext4 therefore sets `rename_keeps_dst` 1 (DDR-1213 P2b.3): the VFS orphans the held destination after the rename instead of unlinking it first.
  - The renamed inode's ctime is set and its checksum recomputed. Each parent's mtime, ctime and checksum, once when both are the same directory.
  - **One transaction:** up to two directory blocks, two parents' table blocks, the renamed and the replaced inode's table blocks, block 0, and, on growth or on a free, the block bitmap, the inode bitmap and the descriptor block. At most 10 blocks, inside `E4J_MAX` (16).
- **`unlink`** is unchanged: since P2b it returns 1 when the file keeps a name, and P3a makes that reachable from PRADYOS itself.

### 16.2 Gate: `smoke-fs-ext4w` grows

**Boot 1, guest** (phase 1, after N4 and before C1). `dfree` is `free_units` before minus after, as in §15.4.

| Arm | Line | What it shows |
|---|---|---|
| K1 | `PRADYOS_E4W_K1 cr=0 ln=0 rd=ok .` | `/ext4/K1.TXT` created with 100 pattern bytes, `link` to `/ext4/K1B.TXT`, and the new name reads the same bytes |
| K2 | `PRADYOS_E4W_K2 r=0 rd=ok dfree=0 .` | `unlink(/ext4/K1.TXT)`: the other name still reads the bytes and nothing is freed |
| K3 | `PRADYOS_E4W_K3 ln=-17 .` | a link onto an existing name (`/ext4/N1.TXT`) is `-EEXIST` |
| Q1 | `PRADYOS_E4W_Q1 r=0 old=-2 rd=ok dfree=0 .` | `/ext4/Q1.TXT` (100 bytes) renamed to `/ext4/Q1B.TXT`: the old name is gone, the new one reads the bytes, nothing is freed |
| Q2 | `PRADYOS_E4W_Q2 r=0 rd=ok dfree=-1 .` | `/ext4/Q2.TXT` (100 bytes) renamed over `/ext4/Q2T.TXT` (4096 bytes, no open description): the new name reads Q2's bytes and the replaced file's block is freed |
| Q3 | `PRADYOS_E4W_Q3 r=0 old=-2 rd=ok .` | `/ext4/Q3.TXT` renamed into another directory, `/ext4/D/Q3.TXT` |
| Q4 | `PRADYOS_E4W_Q4 r=0 dfree=0 rd=ok closed=-1 .` | `/ext4/Q4T.TXT` (4096 bytes) held open, then `/ext4/Q4.TXT` renamed over it: nothing is freed, the open description still reads Q4T's bytes, and its close frees the block |

**Host, after boot 1.** One new string joins the J1 `e2fsck -fy` checks, after H13:

| Arm | String | Fault it names |
|---|---|---|
| H14 | `ref count is` | a link count that does not match the names ([Certain] measured: a debugfs `ln` with no count change gives `Inode 29 ref count is 1, should be 2.`) |

**K4, host**, on J1's replayed copy, with debugfs (as N6): `/K1B.TXT` has links 1 and 100 bytes; `/K1.TXT`, `/Q1.TXT`, `/Q2.TXT`, `/Q3.TXT` and `/Q4.TXT` are not found; `/Q1B.TXT`, `/D/Q3.TXT` and `/Q2T.TXT` (the name Q2 was renamed onto) each have 100 bytes and the pattern's SHA-256; `/Q4T.TXT` has 100 bytes (Q4's).

R2's forbidden list gains H14's string. N5 still requires an empty orphan list after boot 1: Q4's close releases its orphan.

### 16.3 Mutants (P3a), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| W33 | `link` does not raise `i_links_count` | K2 (the unlink frees the file: `dfree=-1`, and `K1B.TXT` reads freed blocks or fails) |
| W34 | `link` skips the existing-name check | K3 |
| W35 | `rename` leaves `old`'s entry in place | Q1 (`old=0`) |
| W36 | `rename` over an unheld file does not free the replaced inode (links 0, still allocated) | Q2 (`dfree=0`) |
| W37 | `rename` inserts the new entry into `old`'s parent instead of `new`'s | Q3 |
| W38 | `rename` ignores `dst_held` and frees the replaced inode at once | Q4 (`dfree=-1` at the rename) |

H14 has no mutant of its own: the link-count mutant W33 is caught by K2 first, as P2b's H13 is behind N2. It is the backstop for any count error a guest arm does not see.

**Vacuity, written before the code.** On the P2b tree, ext4 has no `link` and no `rename`:
- K1 to K3 fail: `link` returns `-EPERM` (§16, the recorded side effect), so K1 prints `ln=-1` and K3 `ln=-1`, and K2's unlink frees the only name's file;
- Q1 to Q4 fail: `rename` returns `-ENOSYS`;
- K4 fails: the names are never made.

H14 passes on P2b, as it must: P2b makes no second name.

### 16.4 Size and not gated

- **Size:** about 2 to 4 KiB of `kernel.bin`, measured in CI on the code commit. The new arms live in `e4wtest`, which is in the probe pack.
- **Not gated**, added to §6:
  - `-EMLINK` (65000 links would need 65000 entries);
  - the same-inode rename returning 0 with no change;
  - a rename replacing a file that keeps another name (result 1);
  - a rename that fails on directory growth after the insert step finds no room (`-ENOSPC`, the image never fills);
  - `-EISDIR` for directories, and the `-EROFS` refusals inherited from P2b.
  - §16.6: the reclaim check on a last-link rename destination and the `-EIO`/`-ENOMEM` stop on a failed rename preflight.
- QEMU (TCG) only, not verified on real hardware.

### 16.5 Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened: guest arms, one host string and one host arm are added. The on-disk structures are ext4's own. No change to V1 scope or checklist order: P3a is the next step of C2.3's ext4-write item.

### 16.6 Carried from §15.9 (CodeRabbit on #222)

Two of §15.9's fixes apply to `rename` as well, which P3a adds.

1. **A rename over a last-link destination checks that it can be freed.** `ext4_rename` replaces the destination's name, then either frees it or, when it is held open (`dst_held`), puts it on the orphan list. Both need `e4_reclaim_ok` to pass, exactly as a last-link unlink does (§15.9 items 1 and 6). The check runs before the first write, and a failure returns `-EFBIG` with nothing written.
2. **A failed rename preflight is not "not open".** `rename_r` opens the source and the destination first. A preflight that returns `-EIO` or `-ENOMEM` now stops the rename with that error before the driver is called (§15.9 item 2). A -1 (no such file) behaves as before.

**Not gated**, for §15.9's reasons (no such file in the gate image, no block-device fault injection). Added to §16.4's list.

### 16.7 Review findings on #224 (CodeRabbit, `76243db`), fixed in P3b's tree

Both are Minor, so they did not start a push on #224 (the review rule). They are fixed in the next push of this code, P3b's branch, which carries P3a's ext4.c and vfs.c.

1. **`link` reports a source read failure as a missing file.** `e4_resolve` sets `c->lkerr` when a read fails during the walk (§15.9 item 5). `ext4_link` returned `-ENOENT` for every failed source lookup. It now returns `-EIO` when `c->lkerr` is set and `-ENOENT` otherwise, as `ext4_open` does (§15.9 item 2).
2. **A held rename destination closed during the rename keeps its storage until the next mount.** `rename_r` sees the destination held and passes `dst_held` 1, so ext4 puts the replaced inode on its orphan list in the rename's commit. If the last close lands between that check and the post-rename `ino_find`, the VFS inode is gone with its orphan flag clear, so no `release` runs. The inode stays on ext4's orphan list until mount recovery frees it. `unlink_r` covers the same race. The fix: after a successful rename with `dorph` set, `rename_r` calls `m->fs->release(m->ctx, &dv)` when `ino_find` finds no inode. When a name remains (result 1), `dorph` is cleared first, so that path is unchanged. The old comment ("A destination closed meanwhile keeps its storage") becomes the fix's comment.

**Not gated**: item 1 needs a read error at a chosen block (no fault injection on the virtio-blk path, §15.8 item 1). Item 2 needs a close landing inside the rename, which no arm can schedule. Added to §16.4's list.

## 17. Amendment 10 (before P3b code): directories

P3b gives ext4 `mkdir` and the removal of an empty directory (§16's split). Directory rename stays `-EISDIR`; it needs `..` rewritten and a loop check, and gets its own amendment. Every claim marked [Certain] was measured with e2fsprogs 1.47.0 on copies of the gate image.

### 17.1 The interface: one new system call, and the existing unlink contract

- **`SYS_MKDIR` (136)**, `(path, mode)`: 0 or a negative errno, passed through (as `SYS_LINK`). A rollback task gets `-EPERM`, as for `SYS_LINK` (DDR-1171). `mode & 07777` is stored; PRADYOS has no umask. 136 is free ([Certain] `kernel/syscall/syscall.h`: the highest defined number is 135, `SYS_FCHMOD`).
- **The VFS** gains an optional `mkdir(ctx, path, mode)` op and `vfs_mkdir`, routed like `vfs_unlink` (mount prefixes, `CAP_FS_WRITE`, the mount lock, `nc_drop` of the new name, `tc_drop_mount`). A filesystem without the op answers `-ENOSYS`: FAT32, SFS and pdrive in P3b. SFS already makes directories implicitly (DDR-744), so its behaviour does not change.
- **No `SYS_RMDIR`.** The existing `SYS_UNLINK` contract is "remove a file or an empty directory" (DDR-744, `kernel/syscall/sys_file.c`), and SFS already removes empty directories through it. ext4 follows that contract: `unlink` of an empty directory removes it, and of a non-empty one is `-ENOTEMPTY` (new errno 39, the Linux value). `sys_unlink` collapses every backend error to `-ENOENT`, so a guest sees `-2` either way and checks the directory itself. This is the safest choice of the two the design allows: it adds one system call instead of two and keeps one removal contract across filesystems.

### 17.2 What P3b writes

- **`mkdir(path, mode)`**:
  - The parent passes P2b's directory checks; an existing name is `-EEXIST`; the name is 1 to 255 bytes.
  - **Inode:** allocated as P2b's create allocates one. Mode `EXT4_S_IFDIR | (mode & 07777)`, links 2, `EXT4_EXTENTS_FL` with one extent, size one block, `i_blocks` one block, the four times and `i_extra_isize` as in P2b. [Certain] measured: a debugfs `mkdir` gives `Mode: 0755`, flags 0x80000, size 4096, links 2.
  - **Block:** one from P2a's allocator (goal: the parent's last extent). It holds `.` (the new inode, `rec_len` 12, file type 2), `..` (the parent, `rec_len` `block_size - 12 - 12`, file type 2), then the tail, and the tail checksum with the new inode's seed. It is metadata, so it is journaled.
  - **Group descriptor:** `bg_used_dirs_count` (0x10, hi 0x30) rises by one, with P2b's free-inode changes, then the descriptor checksum.
  - **Parent:** a directory entry with file type 2 (P2b's insert, growth included), and its `i_links_count` rises by one (the new `..`). [Certain] measured: the gate image's root has links 4, and 5 after a debugfs `mkdir /MD`. At 65000 the parent is refused with `-EMLINK`, as Linux refuses a non-indexed parent (§17.7 items 4 and 5 correct an earlier text here); not gated.
  - **One transaction:** the inode bitmap, the descriptor block, block 0, the new inode's and the parent's table blocks, the block bitmap, the new directory block, and the parent's directory block (and on growth its new block). At most 9 blocks. This is single-group accounting: an allocation that visits other groups journals each such group's bitmap and descriptor block too, so more pages are possible; `E4J_MAX` still bounds what is staged (§17.8 item 2).
- **`unlink` of a directory** (P2b answered `-EISDIR`):
  - Root and any directory whose blocks hold an entry other than `.`, `..` and empty entries are refused (`-ENOTEMPTY` for content; root is never reachable as a last component).
  - The entry is removed from the parent (P2b's removal); the parent's `i_links_count` falls by one; `bg_used_dirs_count` falls by one; the directory's blocks are freed and its inode freed (P2b's `e4_inode_free`, links 0, `i_dtime`).
  - A directory held open is freed at once: directories are never orphaned (the VFS orphans only files it opened with `open`, which refuses a directory with `-EISDIR`).
  - **No revoke record**, although a metadata block is freed. §2.3 checkpoints every transaction and sets `s_start = 0` before the next begins, so no earlier transaction that logged the freed block is ever replayed, and the freed block is not logged in this one. §14.2's rule "revoke only when a metadata block is freed" assumed a journal that holds more than one transaction; this one never does. Recorded here so P3d's batching revisits it.
  - **One transaction:** the parent's directory and table blocks, the directory's table block, block 0, the block bitmap, the inode bitmap and the descriptor block. At most 7 blocks. This is single-group accounting: `e4_trim` journals the bitmap and descriptor of every group that holds one of the directory's extents, so an imported directory with extents in several groups can need more; `E4J_MAX` still bounds what is staged (§17.8 item 2).

### 17.3 Gate: `smoke-fs-ext4w` grows

**Boot 1, guest** (phase 1, after Q4 and before C1):

| Arm | Line | What it shows |
|---|---|---|
| M1 | `PRADYOS_E4W_M1 r=0 dfree=1 cr=0 .` | `mkdir(/ext4/MD, 0755)` takes one block, and a file can be created in it (`/ext4/MD/F.TXT`) |
| M2 | `PRADYOS_E4W_M2 r=-17 .` | `mkdir` of an existing name is `-EEXIST` |
| M3 | `PRADYOS_E4W_M3 full=-2 kept=0 .` | `unlink(/ext4/MD)` while `F.TXT` is in it fails, and `F.TXT` still opens (`kept=0`) |
| M3B | `PRADYOS_E4W_M3B r=0 dfree=-1 gone=-2 .` | after `F.TXT` is removed, the directory is removed, its block freed, and the name gone |
| M5 | `PRADYOS_E4W_M5 dot=-2 kept=-17 .` | `unlink(/ext4/MD/.)` is refused before routing and `MD` is still there (§17.9 item 1) |
| M4 | `PRADYOS_E4W_M4 r=0 sub=0 .` | `/ext4/MK` and `/ext4/MK/SUB` made and kept, for the host |

**Host, after boot 1.** Two new strings on J1's `e2fsck -fy` output:

| Arm | String | Fault it names |
|---|---|---|
| H15 | `Directories count wrong for group` | `bg_used_dirs_count` ([Certain] measured with debugfs `set_bg 0 used_dirs_count 9`: `Directories count wrong for group #0 (9, counted=3).`) |
| H16 | `'..' in ` | a directory's `..` entry ([Certain] measured after debugfs `unlink /MD/..`: `'..' in /MD (36) is <The NULL inode> (0), should be / (2).`) |

H15 runs after H8. A wrong parent link count is H14's string ([Certain] measured: `Inode 2 ref count is 4, should be 5.`).

**H16 runs before H14** (corrected after the code commit, before the PR). The first draft put H16 after H14. [Certain] Measured on the local mutant screen of `00b1bc3`: with W41 (`..` written with inode 0), J1's `e2fsck -fy` prints `'..' in /MK (42) is <The NULL inode> (0), should be / (2).` and then, as consequences, `Inode 2 ref count is 4, should be 5.` and two more `ref count is` lines, so H14 caught W41 before H16 could. A broken `..` entry always changes link counts, as an inode bitmap checksum message also matches H4's string (§15.4, H9 before H4). With H16 first, W39 (a link count alone, no `..` message) still lands on H14. No check is removed or loosened: both strings are still forbidden on the same output.

**K5, host**, on J1's replayed copy: `/MK` is a directory with mode 0755 and links 3, `/MK/SUB` a directory with links 2, `/` has links 5 (4, plus `/MK`; `/MD` was removed), `ls /MK` lists `SUB`, and `/MD` is not found.

R2's and O3's forbidden lists gain H15's and H16's strings.

### 17.4 Mutants (P3b), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| W39 | `mkdir` does not raise the parent's link count | H14 |
| W40 | `mkdir` does not raise `bg_used_dirs_count` | H15 |
| W41 | `mkdir` writes `..` with inode 0 | H16 |
| W42 | directory removal skips the emptiness check | M3 (`full=0`) |
| W43 | directory removal does not free the directory's block | M3B (`dfree=0`) |
| W44 | `mkdir` skips the existing-name check | M2 |
| W44b | `vfs_unlink` skips the last-component check (§17.9) | M5 (`dot=0 kept=0`) |

H14 finally gets a mutant of its own (W39).

Not aimed at by any mutant: the removal's parent link count (it would land on H14 too, W39's arm) and `bg_used_dirs_count` on removal (H15, W40's arm). Both strings catch them.

**Vacuity, written before the code.** On the P3a tree, `SYS_MKDIR` is not registered, so the syscall returns `-ENOSYS`: M1, M2, M4 and K5 fail, and M3's setup fails (`fail`), which ends phase 1 with `E4WTEST FAIL`, a forbidden line. H15 and H16 pass on P3a, as they must: P3a makes no directory.

### 17.5 Size and not gated

- **Size:** about 3 to 4 KiB of `kernel.bin`, measured in CI on the code commit.
- **Not gated**, added to §6: `dir_nlink`'s 65000 rule; a directory removed while open; `-ENOSYS` on FAT32, SFS and pdrive; the mode argument other than 0755; the no-revoke reasoning (no gate replays an older transaction after a free); §17.7 items 1 to 6; §17.8 item 1 (a directory block with a short trailing span); §17.9 item 1's `..` case and item 2.
- QEMU (TCG) only, not verified on real hardware.

### 17.6 Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened. One system call is added (136), which is not a stop-list item. The on-disk structures are ext4's own.

### 17.7 Review findings on #228 (CodeRabbit, `c48d0a8`), fixed before merge

Each was checked against the code before any change; all six are real. They change no gate arm and no mutant's target.

1. **`unlink("/MD/.")` frees a live directory (Major).** `e4_parent` takes `.` as the last component of `/MD/.`, so the parent is `MD` itself and the scan finds `MD`'s own `.` entry. The new directory branch then accepts `MD` as an empty child: it clears `MD`'s `.` entry, frees `MD`'s block and inode, and leaves the root's `MD` entry pointing at a freed inode. P2b refused this only because it refused every directory (`-EISDIR`). Reachable by a task whose root mount is the ext4 volume (`kernel/main.c` ext4 root); the `/ext4/...` route normalises dots first.
   **Fix:** `ext4_unlink` refuses a last component of `.` (`-EINVAL`) or `..` (`-ENOTEMPTY`, as Linux's `rmdir`) before it reads any entry, so the image is untouched. Root cannot be a last component (`e4_parent` returns `-ENOENT` for an empty one).
2. **`mkdir_r` reads `m->fs` before the live lock (Major).** `vfs_unmount` sets `m->fs = 0` under the mount lock; `mkdir_r` read `m->fs->mkdir` after `mnt_get` but before `mnt_lock_live`, so an unmount in between is a NULL dereference.
   **Fix:** the `mkdir` op is read after `mnt_lock_live` succeeds; `-ENOSYS` unlocks first.
   **Not fixed here, recorded:** the same order exists in six functions already merged (`create_r`, `vfs_write_prepaid`, `unlink_r`, `rename_r`, `link_r`, `vfs_links`). Fixing them is outside P3b; it is a follow-up with its own record. The window is between two loads on one CPU and an unmount on another; it is not reproduced.
3. **A directory with an external xattr block leaks it (Minor).** `e4_reclaim_ok` refuses a file whose `i_file_acl` (0x68, hi 0x76) is set, because P2b does not free that block; the directory branch skipped that check.
   **Fix:** the directory branch refuses the same case with the same answer (`-EFBIG`), before any change. A directory without one is removed as before.
4. **and 5. The parent's link count at the limits (Minor, two findings, one mechanism).** `mkdir` raised a parent at 1 to 2, and wrote 1 at 64999 and above. [Certain] from Linux's `fs/ext4/namei.c`: `ext4_inc_count` writes the `dir_nlink` value 1 only for an indexed (`dx`) directory, and `ext4_mkdir` refuses a non-indexed parent at `EXT4_LINK_MAX` (65000) with `-EMLINK`. P3b refuses indexed parents (`E4_INDEX_FL`, `-EROFS`), so every parent it changes is non-indexed and 1 must never be written. §17.2's "at 65000 the parent keeps 1" was wrong for that reason.
   **Fix:** before any allocation, a parent at 65000 or above is `-EMLINK`. A parent already at 1 (an image written elsewhere) stays 1. Otherwise the count rises by one. Removal is unchanged: it lowers a count above 2 and leaves 1 alone.
6. **`mkdir("/ext4/MD/")` fails (Minor).** Routing passes the trailing `/` through, `e4_parent` sees an empty last component and returns `-ENOENT`.
   **Fix:** `ext4_mkdir` drops trailing `/` from a copy of the path (never the leading one) before `e4_parent`, so `-EEXIST` and a missing parent's `-ENOENT` are unchanged.

**Not gated** (added to §17.5): all six. Item 1 needs an ext4-rooted task, which the probe is not; item 2 is a cross-CPU race; item 3 needs an image with an external xattr block on a directory; items 4 and 5 need a directory with 65000 links; item 6 has no arm (the probe uses no trailing slash). Each is checked by reading the code.

**Mutants.** W39–W44 are rebuilt on the new head under new branch names; their targets (§17.4) are unchanged. W39 now drops the `pl + 1` write in the restructured branch.

QEMU (TCG) only, not verified on real hardware.

### 17.8 Review findings on #228 (CodeRabbit, `ab5c23c`), fixed before merge

Both were checked against the code before any change; both are real.

1. **A directory-entry walk reads past the block (Major).** `e4_dir_empty` (P3b) reads an entry's `inode`, `rec_len` and `name_len` before it checks `rec_len`. Each accepted `rec_len` is at least 12 and a multiple of 4, but nothing keeps the span left after it at 12 or more: a first record with `rec_len` 4092 in a 4096-byte block with no tail is accepted, and the next pass reads `rec_len` at byte 4096 and `name_len` at byte 4098, past the scratch block. [Certain] from the code: P2b's `e4_dir_at` (merged, `5374132`) has the same order with `end = bs - 12` (a record of `bs - 16` leaves 4 bytes). Only a malformed image produces such a record; `mkfs.ext4` and P3b never write one.
   **Fix:** both walks refuse a span shorter than the 12-byte entry header before reading it, with the answer they already give a malformed block (`-EIO` in `e4_dir_empty`, `-2` in `e4_dir_at`). A complete empty record (inode 0, `rec_len` 12 or more) is still accepted. Fixing `e4_dir_at` here is one line and the same mechanism; it is not a separate feature.
2. **The transaction bounds assume one group (Minor).** `e4_trim` and the allocator journal each group they touch, so §17.2's "at most 9" (`mkdir`) and "at most 7" (directory removal) hold only for a single group. Staging is still bounded by `E4J_MAX`, which refuses an oversize transaction before any write.
   **Fix:** §17.2 states both bounds as single-group accounting and names `E4J_MAX` as the real limit. Text only.

**Not gated** (added to §17.5): item 1 needs an image with a malformed directory block, which the gate image is not and which no host tool here writes; it is checked by reading the code. Item 2 is text.

**Mutants.** W39–W44 are rebuilt again on the new head under new branch names (`mut/e4p3b6-*`); their targets (§17.4) are unchanged.

QEMU (TCG) only, not verified on real hardware.

### 17.9 Review findings on #228 (CodeRabbit, `9d1bcd3`), fixed before merge

Both were checked against the code before any change; both are real.

1. **`unlink("/ext4/MD/.")` removes `MD` (Major).** §17.7 item 1 put the `.` and `..` refusal in `ext4_unlink` and said the `/ext4/...` route "normalises dots first". That was the hole, not the safeguard: `vfs_route` normalises `/ext4/MD/.` to `/MD` before the driver sees it, so `ext4_unlink` gets `/MD` and removes the empty directory. A trailing `/` (`/ext4/MD/./`) does the same. [Certain] from `vfs_route` and `has_dot`.
   **Fix:** `vfs_unlink` looks at the last component of the caller's path before routing, skipping trailing `/`: `.` is `-EINVAL`, `..` is `-ENOTEMPTY`, on every mount. The checks in `ext4_unlink` stay for a path that reaches the driver directly (a task whose root mount is ext4).
   **Seen through `SYS_UNLINK`:** [Certain] `sys_unlink` returns `-ENOENT` for every non-zero answer of `vfs_unlink` (`kernel/syscall/sys_file.c`, "backend rc collapses to -ENOENT"), which is also why M3 reads `full=-2`, not `-39`. This record does not change that system call's errors (an ABI change, outside P3b); recorded as a difference from Linux.
   **Gate, new arm M5** (guest, boot 1, after `F.TXT` is removed from `MD` and before M3B): `dot = unlink("/ext4/MD/.")`, then `kept = mkdir("/ext4/MD")`. Expected `PRADYOS_E4W_M5 dot=-2 kept=-17 .`: refused, and `MD` still there.
   **Vacuity, checked before writing:** on the unfixed tree `dot` is `0` (the route sends `/MD` and the empty directory is removed) and `kept` is `0` (`mkdir` makes it again), so M5 is red. The `..` case is **not** asserted: on the unfixed tree `/ext4/MD/..` routes to `/`, which `ext4_unlink` already refuses (no last component), so through `SYS_UNLINK` both trees answer `-2`, and an arm on it would be vacuous.
   **Mutant W44b:** `vfs_unlink` skips the new check. Expected red on M5 (`dot=0 kept=0`).
2. **`mkdir` of an existing name under a full parent answers `-EMLINK` (Minor).** The 65000 check ran before the duplicate-name scan, so §17.2's `-EEXIST` for an existing name was not returned when the parent was at the limit.
   **Fix:** the limit is checked after the duplicate scan and before any allocation. Not gated (a parent with 65000 links).

**Not gated** (added to §17.5): item 1's `..` case; item 2.

**Mutants.** W39–W44 and W44b are built on the new head under new branch names (`mut/e4p3b7-*`); W39–W44's targets (§17.4) are unchanged. W44b's target is M5.

QEMU (TCG) only, not verified on real hardware.

## 18. Amendment 11 (before P3c code): depth-1 extent trees

P3c lets ext4 read and write files whose extent tree has depth 1: the inode holds up to four index entries, each pointing at a leaf block of extents. Until now a fifth extent was `-EFBIG` (§14.2) and a depth-1 file read as empty. Every claim marked [Certain] was measured with e2fsprogs 1.47.0 on copies of the gate image.

### 18.1 What P3c reads and writes

- **Index entry** (12 bytes, in the inode's `i_block` after the header): `ei_block` (first logical block it covers), `ei_leaf_lo`, `ei_leaf_hi`, 2 unused bytes. **Leaf block**: an extent header (magic `0xF30A`, `eh_entries`, `eh_max`, depth 0), `eh_max` extents, then a 4-byte tail at offset `12 + 12 * eh_max`, the crc32c of the block up to the tail, seeded with the inode's checksum seed (the seed the directory-block tails already use, §15.1). New leaves get `eh_max = (block_size - 12) / 12` (340 at 4 KiB), as Linux and libext2fs write them.
- **Read** (`bmap`): depth 0 as before. Depth 1: the last index entry whose `ei_block` is at or below the block is followed into its leaf; the leaf header is checked (magic, depth 0, `eh_entries <= eh_max <= (block_size - 12) / 12`), and a leaf that fails reads as unmapped, as a deeper tree does. Up to four index entries are read. Depth 2 or more still reads as unmapped, and writes to it stay `-EFBIG`. The leaf's checksum is not verified on read: that is P3d's read-side checksum work.
- **Conversion** (a write or grow needs a fifth extent in a depth-0 inode): the new data block is allocated first (goal rule, §14.2), then one leaf block with goal one past it. The four in-line extents and the new one go into the leaf; the inode header becomes depth 1, one entry, `eh_max` 4, with one index entry (`ei_block` = the first extent's logical block). `i_blocks` counts the leaf.
- **Append into a leaf** (depth 1): as §14.2's `e4_ext_add`, on the last leaf. The leaf joins the transaction and its tail checksum is recomputed. P3c never adds a second leaf. A full last leaf still takes a contiguous extension of its last extent while that extent is under 32768 blocks; an append that needs a new entry is `-EFBIG`, after the data block was allocated in the transaction, which the drop frees (corrected in §18.12).
- **Truncate and unlink** (depth 1): the extents past the new end are freed from the last leaf (§14.1's trim). Then, if the leaf holds four extents or fewer, they move back into the inode, the leaf block is freed, and the inode returns to depth 0. [Certain] measured: a depth-1 tree with two leaf extents makes `e2fsck -fn` print `Inode 38 extent tree (at level 1) could be shorter.  Optimize? no` (exit 0), and `e2fsck -fy` collapses it (exit 0). Collapsing in the kernel keeps e2fsck silent and leaves no tree for e2fsck to rewrite. Every write, truncate and unlink of a file with more than one index entry is `-EFBIG`: P3c changes only files with one leaf (a leaf that fails its header check is `-EIO`). Directories keep depth 0: P2b's directory checks refuse a deeper one.
- **Freeing a leaf** is freeing a journaled metadata block. As §17.2 records, every transaction is checkpointed and `s_start` is 0 before the next begins, so no revoke record is needed.
- **Transaction size:** conversion, append into a leaf and truncate each journal at most the block bitmap, the descriptor block, block 0, the inode-table block and the leaf: 5 blocks when the data and the leaf are in one group, 6 when a collapse frees blocks in two groups (corrected in §18.12). `E4J_MAX` (16) is the general limit, checked by the code.
- **`VFS_PC_E4EXT`** (test-only, §14.3) now returns `(depth << 16) | extents`, where `extents` counts leaf-level extents (in-line at depth 0, in the leaf at depth 1). G2's `ext=4` is unchanged, because its file is depth 0.

### 18.2 E2X is retargeted again (not loosened)

E2X asserts the refusal that remains after the feature that removed the last one (§14.3). P3c removes the fifth-extent refusal, which E2X's append to `/W4.TXT` hit, so that append now converts `W4` and becomes arm X1. E2X keeps its line, `PRADYOS_E4W_E2X r=-27 free=same`, and now aims at P3c's remaining refusal: a one-block append to `/XB.TXT`, whose single leaf is full (340 extents) and whose goal block is in use, is `-EFBIG`, and nothing is allocated.

**`/XB.TXT` is built by the host.** [Certain] measured on a copy of the gate image: debugfs writes 683 one-block files `f0` to `f682` (non-zero bytes; an all-zero file is written sparse and takes no block) into `/FR`, then a filler file over every free block but two, then removes `f1`, `f3`, ... `f681`, writes a 340-block `/XB.TXT` and removes the filler. libext2fs then has only the 341 holes to use, so `/XB.TXT` gets a depth-1 tree with one leaf of 340 one-block extents (`ex /XB.TXT`: `0/ 1   1/  1     0 -   339  1309  340`, then 340 level-1 lines), its last extent sits in `f681`'s hole, and the next block is `f682`'s (`testb` 1982: in use). `f682` is then kept as `/XN.TXT` (debugfs `ln` and `unlink`, which leave its link count at 1), and the other files and `/FR` are removed, so the root's link count stays 4 and K5's `/` links 5 is unchanged; block 1982 stays in use. `cat /XB.TXT` matches the pattern and `e2fsck -fn` exits 0. Byte `o` of `/XB.TXT` is `o % 251`, so a wrong block mapping reads wrong bytes. `ext4w-image` gains these steps; the earlier arms find their blocks with debugfs `bmap`, so moved block numbers change nothing (§14.3).

### 18.3 Gate: `smoke-fs-ext4w` grows

**Boot 1, guest** (phase 1; X2 after G1; X1 and X1B where E2X was, after G2; then E2X, X3 and X4, before G3; X2's place is corrected below):

| Arm | Line | What it shows |
|---|---|---|
| X1 | `PRADYOS_E4W_X1 r=4096 ext=5 depth=1 dfree=2 .` | the append that needed a fifth extent converts `W4` to depth 1, taking one data block and one leaf |
| X1B | `PRADYOS_E4W_X1B ext=6 depth=1 dfree=1 .` | a second append goes into the leaf (its goal is the leaf block, so it is a new extent) |
| X2 | `PRADYOS_E4W_X2 rd=ok ext=340 depth=1 .` | all 1,392,640 bytes of the host-made `/XB.TXT` read back byte-exact |
| E2X | `PRADYOS_E4W_E2X r=-27 free=same .` | §18.2 |
| X3 | `PRADYOS_E4W_X3 size=409600 ext=100 depth=1 dfree=-240 .` | `truncate(/XB.TXT, 409600)` frees 240 blocks from the leaf and keeps the tree |
| X4 | `PRADYOS_E4W_X4 size=4096 ext=1 depth=0 dfree=-6 .` | `truncate(/W4.TXT, 4096)` frees five data blocks, collapses the tree and frees the leaf |

**X2 runs before X1** (corrected after the code commit, before the PR). The first draft put X2 after X1B. [Certain] Measured on the local mutant screen of `1112429`: W50 (no descent into the leaf) landed on X1B, not X2. The append's mapped-past-the-size check (§14.2) calls `bmap`, which under W50 reads `W4`'s index entry as an extent covering logical blocks 0 to 1308, so X1B's write is `-EFBIG`, and X1B is W46's arm. With X2 first, W50 meets the host-made `/XB.TXT` (whose blocks then map into the first 1309 blocks of the volume) before any write. X2 only reads, so no other arm's count changes. No check is removed or loosened.

**Host, after boot 1.** One new string on J1's `e2fsck -fy` output:

| Arm | String | Fault it names |
|---|---|---|
| H17 | `checksum does not match extent` | a leaf's tail checksum ([Certain] measured after flipping one byte of `/XB.TXT`'s leaf tail: `Inode 38 extent block passes checks, but checksum does not match extent`; `-fn` exits 4, `-fy` exits 1) |

H17 runs first among the H checks. Its string does not contain H4's (`does not match checksum`), and the measured output had no other message.

**K6, host**, on J1's replayed copy: `ex /XB.TXT` shows one level-0 line (`0/ 1`) and exactly 100 level-1 lines; `cat /XB.TXT` hashes to bytes `o % 251` for `o` below 409600; `stat /W4.TXT` shows size 4096, and `ex /W4.TXT` one level-0 extent line (`0/ 0`). `e2fsck -fy` cannot collapse `/XB.TXT` (100 extents do not fit in the inode), so the check sees the tree the guest left.

R2's and O3's forbidden lists gain H17's string.

### 18.4 Mutants (P3c), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| W45 | conversion leaves the inode header at depth 0 | X1 |
| W46 | an append into an existing leaf leaves the leaf out of the transaction | X1B (`ext=5`; observed in CI run 50667638862: X1B's write fails `-5` before the line prints, the same arm) |
| W47 | the leaf's tail checksum is not recomputed | H17 |
| W48 | conversion does not add the leaf to `i_blocks` | H5 |
| W49 | the full-leaf check is removed | E2X |
| W50 | a depth-1 read treats the inode's index entries as extents | X2 |
| W51 | a truncate inside the leaf frees the blocks but leaves `eh_entries` | X3 (`ext=340`) |
| W52 | the collapse does not free the leaf block | X4 (`dfree=-5`) |

W49 removes the leaf's limit, so in that build the 341st extent is written over the leaf's tail and 8 bytes past the end of its page. The gate fails at E2X (`r=4096`) before anything reads that page.

**Vacuity, written before the code.** On the P3b tree:
- X1 fails: the append is `-EFBIG` (`r=-27`).
- X2 fails: a depth-1 file reads as empty (`rd=bad`).
- X3 and X4 fail: `truncate` of a depth-1 file is `-EFBIG`, and `W4` never became depth 1.
- K6 fails, because X3 never trimmed `/XB.TXT`.
- E2X passes on P3b, as it must: P3b refuses every write to a depth-1 file. Its strength comes from W49, as P2a's E2X came from W12.
- H17 passes on P3b, as it must: P3b writes no leaf.

### 18.5 Size and not gated

- **Size:** about 3 to 4 KiB of `kernel.bin`, measured in CI on the code commit. The probe grows inside the probe pack.
- **Not gated**, added to §6:
  - a crash between commit and checkpoint of a transaction that changes a leaf (no boot pair replays one; R1's replay is a depth-0 allocation). A leaf written outside the journal would pass every arm;
  - reading a file with more than one index entry, and the `-EFBIG` for changing one (the gate image has one leaf per file);
  - the `-EFBIG` refusal for depth 2 or more;
  - unlink of a depth-1 file (it uses X4's trim and collapse, but no arm removes one);
  - `ei_leaf_hi` (zero on a 16 MiB image) and a leaf `eh_max` other than 340;
  - the leaf header checks (unmapped on read, `-EIO` on write).
- QEMU (TCG) only, not verified on real hardware.

### 18.6 Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened: E2X keeps its line and its errno and aims at the refusal that remains (§18.2). No system call is added. The on-disk structures are ext4's own.

### 18.7 With §15.9 merged up: one reclaim test, P3c's extents

§15.9 (P2b) adds `e4_reclaim_ok`, the one test for "this driver can free this inode", built on P2b's depth-0 `e4_eh_ok`. In P3c, `e4_inode_free` trims through `e4_ftrim`, which accepts what `e4_feh` accepts: depth 0, or depth 1 with one leaf, and an initialised last extent. If `e4_reclaim_ok` kept `e4_eh_ok`, every last-link unlink of a depth-1 file would be refused with `-EFBIG`.

- **Decision.** In P3c, `e4_reclaim_ok(c, in)` asks `e4_feh` (returning its error) and then checks `i_file_acl` as before. `e4_inode_free`, `ext4_unlink` and `ext4_rename` pass the context. The test and the trim now accept exactly the same inodes.
- **Not gated.** No arm removes a depth-1 file (§18.5 already lists "unlink of a depth-1 file"), so neither the old depth-0 test nor this one is exercised at depth 1. A depth-1 unlink arm would need a second depth-1 file in the image, because K6 checks that `/XB.TXT` is still depth 1 after the boots. Depth-0 unlinks (N2, N4, O1) run through the new test.

### 18.8 With §15.10 and §15.11 merged up: the release count at depth 1

§15.10 has `e4_reclaim_ok(c, ino, in)` count the release transaction's blocks from the inode's extents. In P3c the extents may sit in a depth-1 leaf, and freeing the file also frees that leaf block (`e4_ftrim`'s collapse), which the transaction holds while it is trimmed.

- **Decision.** In P3c, `e4_reclaim_ok(c, ino, in)` takes its extents from `e4_feh`, at depth 0 or from the leaf, and keeps §18.7's refusals. At depth 1 the count adds:
  - one for the leaf block itself;
  - the leaf block's group and that group's descriptor block, in the same distinct sets as the data groups.

  It still refuses with `-EFBIG` past `E4J_MAX`. `e4_feh` already puts the leaf into the running transaction, so counting it costs no extra read. §15.11's growth guard is unchanged: at depth 1, `e4_grow_write` plans through `e4_ext_append`, and the guard reads the planned leaf the same way.
- **Effect.** A depth-1 file can hold up to `e4_leaf_max` extents. Its release fits only if they cover few enough groups that the count stays at or below 16, which in practice means about 9 data groups when one descriptor block covers them. A held unlink, or an orphan's growth, past that is refused with `-EFBIG` and nothing written. An unheld unlink of such a file already failed with `-EFBIG` inside its own transaction.
- **Not gated**, as §18.7: no arm removes a depth-1 file, and reaching the limit needs a file that covers many groups.

### 18.9 `e4_feh` refuses every uninitialised extent, not only the last (found while merging §15.10 up)

§14.2 (P2a, the Codex fix on #220) made extending writes and truncates refuse a file with *any* uninitialised extent. `e4_trim` reads `ee_len` as a length, and an uninitialised extent's `ee_len` is 32768 plus its length, so trimming through one frees blocks the file does not own. P3c's `e4_feh` replaced P2a's `e4_eh_ok` on the write, truncate and free paths, but it checks only the *last* extent. That repeats the bug Codex found on #220: a file made elsewhere (Linux `fallocate`) with an uninitialised extent before the last would let `e4_ftrim` free 32768 more blocks than that extent holds.

- **Fix.** `e4_feh` checks every extent's `ee_len`, at depth 0 and in the leaf, and returns 0 with `-EFBIG` when any exceeds 32768, as `e4_eh_ok` does. Reads are unchanged: `e4_bmap_x` decodes uninitialised extents itself and does not use `e4_feh`.
- **Not gated**, as §14.2's case: mkfs and `debugfs write` do not create uninitialised extents on the gate image.

### 18.10 Two path fixes carried from #228's review (CodeRabbit on `ec19e75`, threads 4992677284 and the review body)

Both are Minor, so neither started a push on #228 (P3b). They are carried here, as #224's fixes went into P3b (§16.7). [Certain] from the code. `vfs_route` hands ext4 `"/"` for `/ext4` and `/ext4/` (its `rest` is empty or `"/"`), and ext4 has no name cache (no `lookup` op), so neither fix touches the VFS.

1. **`mkdir` of the mount root answers `-ENOENT`.** `ext4_mkdir` drops trailing slashes down to `"/"`, and `e4_parent` rejects the empty final name with `-ENOENT`. `sys_mkdir` returns that unchanged, though the root exists and `SYS_MKDIR`'s contract lists `-EEXIST`. **Fix:** after the trailing-slash strip, a path that is exactly `"/"` is `-EEXIST`, before `e4_parent`.
2. **`unlink` of a directory named with a trailing slash answers `-ENOENT`.** `unlink("/ext4/MD/")` reaches `ext4_unlink` with `"/MD/"`, and `e4_parent` rejects the empty final name, so an empty directory named that way is not removed. **Fix:** `ext4_unlink` copies the path and drops trailing slashes (never below `"/"`, which keeps `e4_parent`'s `-ENOENT` for the root, as today). It then remembers that a slash was dropped and refuses a target that is not a directory with `-ENOTDIR`, so `unlink("/file/")` cannot remove a file. The `.` and `..` refusals run on the stripped name, as before. `SYS_UNLINK` still reports every failure as `-ENOENT` (DDR-744), so ring 3 sees `-ENOTDIR` as `-2`.

**Gate.** Two guest lines at the end of arm M (phase 1), after M4:

| Arm | Line | What it shows |
|---|---|---|
| M6 | `PRADYOS_E4W_M6 root=-17 sl=0 gn=-2 .` | `mkdir("/ext4")` is `-EEXIST`; `mkdir("/ext4/MS")` then `unlink("/ext4/MS/")` removes it (`sl=0`), and creating `/ext4/MS/G.TXT` then fails (`gn=-2`), so it is gone |
| M6B | `PRADYOS_E4W_M6B fsl=-2 kept=0 .` | `unlink("/ext4/W1.TXT/")` fails (`-ENOTDIR`, reported as `-2`), and `/ext4/W1.TXT` still opens |

**Mutants:**

| Mutant | Change | Target arm |
|---|---|---|
| W58 | the root `-EEXIST` check is dropped | M6 (`root=-2`) |
| W59 | `ext4_unlink` does not drop trailing slashes | M6 (`sl=-2 gn=0`) |
| W60 | a trailing slash does not require a directory | M6B (`fsl=0 kept=-2`) |

**Vacuity, written before the code.** On the unfixed tree M6 fails (`root=-2`, `sl=-2`, `gn=0`). M6B passes on the unfixed tree, as it must: the unfixed tree removes nothing through a trailing slash. Its strength comes from W60, as E2X's came from W12 and W49.

**Not gated:** a trailing-slash unlink of a non-empty directory (it is the existing `-ENOTEMPTY` path, M3's, reached through the strip); `mkdir("/ext4/.")` (`vfs_route` normalises it to `"/"`, so it is M6's case).

QEMU (TCG) only, not verified on real hardware.

### 18.11 Three review fixes on #233 (CodeRabbit on `ff02ebc`, review comments 4993798846, 4993798859, 4993798871)

[Certain] from the code at `ff02ebc`. Each finding was checked against the code before this text was written.

1. **A leaf at block 0 reuses a stale leaf (Major).** `e4_leaf_get` caches one leaf in `leafbuf`, keyed by `leafpb`, and `leafpb == 0` means "none". `e4j_drop` and every commit set it to 0. A depth-1 inode whose index entry names block 0 (a corrupt image; no valid image names block 0 as a tree block) then matches the "none" key, skips the read, and is checked against whatever `leafbuf` still holds. If that was a valid leaf, the file maps through another file's extents. **Fix:** `e4_leaf_get` returns 0 (unmapped) for `pb == 0` before the transaction scan or the cache.
2. **An append ignores a leaf's own `eh_max` (Major).** `e4_feh` accepts a leaf whose `eh_max` is at most `e4_leaf_max` (340 at 4 KiB). `e4_ext_append` then passes 340 as the capacity, not the leaf's `eh_max`. A leaf declaring 339 with 339 entries takes a 340th: the header then has `eh_entries > eh_max`, which every later mapping refuses, and the leaf checksum is written at the declared tail offset, over the new entry. **Fix:** the leaf capacity is the leaf's `eh_max` (`rd16(eh, 4)`); a leaf made by P3c's conversion has `eh_max = e4_leaf_max`, so valid 340-entry leaves are unchanged. The inode's four-extent limit is unchanged. W49 is rebuilt on the new line and still removes the limit. The directory callers of `e4_ext_add` still pass 4 for the inode's own header: an inode declaring `eh_max` below 4 could take a fourth entry past its declared maximum, though not past the 60-byte `i_block`. That needs a corrupt inode `e2fsck` already rejects, so it is left as is (CodeRabbit suggested clamping inside `e4_ext_add`; the caller fix keeps W49 a one-line mutant).
3. **An unwritten extent reads its disk blocks (Major, security, CWE-908).** `ext4_read` maps with `e4_bmap`, which drops `e4_bmap_x`'s `uninit` output, then reads the physical block. A file with an unwritten (preallocated) extent therefore returns whatever those blocks held before, possibly another file's freed data. This predates P3c: `dev/phase1` does the same for depth-0 extents, and P3c's depth-1 mapping extends it to leaves. **Fix:** `ext4_read` maps with `e4_bmap_x` and, for a block of an unwritten extent, zero-fills its buffer instead of reading the disk. P3c writes no unwritten extent (§18.9 refuses writes to a file that has one), so only images made elsewhere reach this.

**Gate (fix 3).** The image gains `/UN.TXT`. The host writes 32 KiB of `S` to `/UO`, removes it, creates `/UN.TXT`, runs `debugfs fallocate /UN.TXT 0 7` (eight unwritten blocks) and sets its size to 32768. The build then checks with `debugfs bmap` that each of `/UN.TXT`'s eight blocks is unwritten (`(uninit)`) and still holds only `S`; otherwise the build fails. Whether the eight blocks form one extent or a depth-1 leaf depends on where `debugfs` finds them; either way the read goes through `ext4_read`. So the arm cannot pass by reading blocks that happen to be zero. One guest line in phase 1, after X2:

| Arm | Line | What it shows |
|---|---|---|
| U1 | `PRADYOS_E4W_U1 size=32768 nz=0 .` | `/ext4/UN.TXT` read in full from the device (page cache discarded first) has no non-zero byte |

**Mutant:**

| Mutant | Change | Target arm |
|---|---|---|
| W61 | `ext4_read` reads the disk block of an unwritten extent | U1 (`nz=32768`) |

**Vacuity, written before the code.** On the unfixed tree U1 fails (`nz=32768`): the unfixed `ext4_read` returns the `S` bytes. The host check makes the arm fail closed if `debugfs` ever stops reusing the freed blocks.

**Not gated:** fix 1 (needs an index entry rewritten to 0 with the inode checksum recomputed, which `debugfs` does not do); fix 2 (needs a leaf header rewritten to `eh_max = 339` with the leaf checksum recomputed, likewise). CodeRabbit's fourth finding (4993798864, Minor: with a full leaf and no free block, the append answers `-ENOSPC` before `-EFBIG`) is answered on its thread and not changed: both refuse without writing, and the order is not part of the contract.

**Rebuilt mutants.** Fixes 2 and 3 change the code under test, so every P3c mutant is rebuilt on this section's head as `mut/e4p3c5-*`. The `mut/e4p3c4-*` branches are not evidence.
### 18.12 Two more review fixes on #233 (CodeRabbit review 6431458117 on `20ab320`, and the architecture finding it repeats from 6431133266)

[Certain] from the code at `20ab320`; both predate P3c in part, as noted.

1. **A write into a hole at the old last block goes to block 0 (Major).** `e4_grow_write` refuses a hole only inside the overwrite range `[off, min(off + len, osize))`. The data stage also touches the old last block when the old size ends inside it (`otail != 0`) and the file grows: the write may start in that block past the old size, and the tail past the old size is zeroed. If that block is a hole (a sparse tail: `i_size` reaches into a block no extent maps), `e4_bmap` returns 0 and the data stage reads and writes block 0 before the commit. The write then reports success, and the data is not in the file. This predates P3c: P2a's (§14) tail rule has done it at depth 0 since #220. A leaf that fails its header check (P3c) also maps to 0. **Fix:** (a) the plan refuses with `-EFBIG` when `otail != 0`, the file grows, and the old last block is unmapped or uninitialised, as it already does for a hole in the overwrite range; (b) the data stage refuses with `-EIO` any block that maps to 0, before reading or writing it, so no path can reach block 0 (a backstop; (a) covers every case known).
2. **A read-only second mount keeps a stale leaf (Major).** `vfs_mount` does not share a device's mount: the root scan (`main.c`, the first mountable disk) and the early `vfs_mount(3)` both mount disk 3 when no disk before it is mountable. The first mount owns the journal; the second is read-only (`c->j.on == 0`, A5 §12.2), and its leaf cache (`leafpb`) is invalidated only by its own commits, which it never makes. After the writer appends to or shrinks a file that keeps its leaf, the reader keeps using the old leaf. **Fix:** `e4_leaf_get` keeps a leaf across calls only on the mount that owns the journal (`c->j.on`); a read-only mount reads the leaf block each time. A journal that aborts (`j.on` set to 0) stops caching too.

**Gate (fix 1a).** The image gains `/HT.TXT`: 4096 bytes of `Q` written by `debugfs`, then `sif /HT.TXT size 6144`, so block 1 is a hole that `i_size` reaches into. The build checks with `debugfs bmap` that block 0 is mapped and block 1 is not; otherwise it fails. One guest line in phase 1, after U1:

| Arm | Line | What it shows |
|---|---|---|
| U2 | `PRADYOS_E4W_U2 r=-27 size=6144 .` | a 100-byte write at offset 6144 is refused with `-EFBIG` and the size is unchanged |

**Mutant:**

| Mutant | Change | Target arm |
|---|---|---|
| W62 | the plan's check of the old last block removed | U2 (`r=-5`: fix 1b's backstop refuses instead) |

**Vacuity, written before the code.** On the unfixed tree U2 fails with `r=100 size=6244`: the write reports success and lands in block 0's unused bytes past the superblock (bytes 2048 to 2147 of a 4 KiB block 0, so this case does not damage the superblock; a write at a different offset in the hole could). W62 shows that 1a, not only 1b, refuses.

**Not gated:** fix 1b alone (every case known reaches 1a first); fix 2 (no gate mounts disk 3 twice: every gate has a mountable disk before it). Rebuilt mutants: every P3c mutant is rebuilt on this section's head as `mut/e4p3c6-*`; `mut/e4p3c5-*` is not evidence.

**Wording fixes carried from the same review (Minor, threads 4994084883 and 4994084885).** §18.1's "A full last leaf is `-EFBIG`, checked before any block is allocated" is wrong twice: a full leaf still takes a contiguous extension of its last extent while that extent is under 32768 blocks, and the data block is allocated in the transaction before `e4_ext_add` refuses (the drop frees it). §18.1's "5 blocks" is the single-group bound: when the data blocks and the leaf are in different groups, collapse journals both bitmaps, six blocks. `E4J_MAX` (16) is the general limit, checked by the code, as §17.2 says for directory operations. §18.1 is corrected in place.

### 18.13 Leaf read failures reach the callers (CodeRabbit review 6432019481 on `a891ab4`, comments 4994591692 and 4994591696)

[Certain] from the code at `a891ab4`.

1. **A failed leaf read looks like an unmapped block (Major).** `e4_leaf_get` returns 0 both when the leaf is not a valid leaf and when `e4_read_block` fails, and `e4_bmap_x` returns 0 for both. Two callers then act on a read error as if the block were a hole:
   - `e4_dir_lookup` skips the block, so a name in a depth-1 directory reads as absent. `e4_resolve` returns 0 with `lkerr` clear, and `ext4_open` returns -1 instead of `-EIO`. `unlink_r` stops only on `-EIO` or `-ENOMEM` (§15.9 item 2), so it retries with `keep=0` and the backend can free an inode a descriptor still holds. Rename's preflight uses the same channel (§16.7 item 1).
   - `ext4_read` stops at the block (`if (!pb) break`) and returns a short count as success, which reads as end of file.

   **Fix:** `e4_leaf_get` sets `c->lkerr` when `e4_read_block` fails (not when the block is read but is not a valid leaf, which stays unmapped). `e4_dir_lookup` returns 0 at once when `e4_bmap` returns 0 and `lkerr` is set, so `e4_resolve` reports the read failure as it already does for a failed directory-block read (§15.8). `ext4_read` clears `lkerr` before its loop and returns `-EIO` when a block maps to 0 with `lkerr` set. A genuinely unmapped block keeps its old behaviour in both.
2. **`ext4_read` ignores a failed data-block read (Major).** The result of `e4_read_block` is not checked, and the copy loop copies whatever the scratch page holds. This predates P3c (P1's read path). **Fix:** `ext4_read` returns `-EIO` when the read fails, after freeing both pages, and copies nothing more. A read that has already copied part of the buffer also returns `-EIO`: the caller cannot tell which bytes are good.

The write-path callers of `e4_bmap_x` (`e4_grow_write`, `e4_dir_scan`, `e4_dir_empty`) already refuse a 0 mapping (`-EFBIG`, `-EROFS`, `-EIO`) before touching a block, so a read error there is a refusal with a different code, not a wrong result. They are not changed. `ext4_readdir` also ignores its `e4_read_block` result; it predates P3c, is not part of this review, and is recorded here as a known gap for P3d's read-side work.

**Not gated:** both fixes. They need a device read to fail on one chosen block, and no gate injects block-device errors. No mutant is added.

## 19. Amendment 12 (before P3d code): P3d is read-side checksum verification; batching moves to P3e

§16 named P3d as "read-side checksums and batching". Those are two features: one changes what a read trusts, the other how many operations a transaction holds. One feature per PR, so **P3d is read-side checksum verification (this amendment)** and **P3e is batching**, amended before its code. Directory rename still gets its own amendment, as §17 says. Every claim marked [Certain] was measured with e2fsprogs 1.47.0 on copies of the gate image.

### 19.1 What P3d verifies

On a volume with `metadata_csum` (RO_COMPAT 0x400) and `s_checksum_type` 1, the kernel checks these checksums each time it reads the object from the device, on a read-only mount as on a writable one:

| Object | Where it is read | Checksum (as written since P1) |
|---|---|---|
| inode | every inode read, and the first time a transaction takes the inode (`e4_itxn`; the extending write, truncate and `fchmod` now take theirs through it too) | §2.2: crc32c over the inode with both checksum halves zeroed, seeded with the inode's seed |
| directory block | lookup, readdir, and the scans for insert, removal and emptiness | §15.1: the tail's crc32c, seeded with the directory inode's seed |
| extent leaf | `bmap` and the write paths of §18.1 | §18.1: the tail's crc32c, seeded with the file inode's seed |
| block bitmap, inode bitmap | the first copy into a transaction (allocation and free); a group with `BLOCK_UNINIT` or `INODE_UNINIT` has no bitmap to check | §14.2 and §15.1: the descriptor's `bg_*_bitmap_csum_lo`/`_hi` |

- **The seed** is computed at mount for every such volume: `s_checksum_seed` (0x270) when `INCOMPAT_CSUM_SEED` (0x2000) is set, else crc32c(~0, `s_uuid`), as now. A read-only mount computes it too; until P3d only the writable path did.
- **A mismatch** makes the operation that met it return `-EIO`, prints one line, `[ext4] checksum mismatch <object> <number>` (the inode number, or the block number for the others), and, on a writable mount, aborts the journal (A3's abort: every later write is `-EROFS` until remount). This is the safer of the two choices the design allows: a volume known to hold one bad checksum is not written again until it is checked, while reads of good objects go on.
- **A transaction's own inodes.** The first take of an inode in a transaction sees the device's bytes, so it is checked; a later take may see this transaction's own unfinished changes (rename takes one directory twice when both names share it), so the transaction keeps the numbers it has taken (at most 16) and checks each once. An inode the transaction just allocated is its own and is not checked: its slot may never have held a checksum.
- **A directory block without a tail** (an htree node, which carries a `dx_tail` instead) is not checked: it has no dirent checksum. Write paths still refuse such blocks with `-EROFS` (§15.1).
- **The line names** `inode`, `dir`, `leaf`, `bitmap` (a block bitmap) or `ibitmap` (an inode bitmap).
- **Not verified in P3d:** the superblock and the group descriptors (a write mount already requires a clean state, §2.1; descriptors are rewritten with their checksum by every allocation), the journal (§2.3's replay verifies its own checksums), and data blocks (ext4 has no data checksums).

### 19.2 Gate: `smoke-fs-ext4w` gains boot 9

Boot 9 mounts a fresh copy of the gate image into which the host has put four faults, each in a different object, and runs phase 5 of the probe (`QEMU_PROBES=ext4w5`, pack name `e4wtest5`; the probe pack grows from 12 to 13 programs, so smoke-probepack's exact count becomes `n=13`). The host adds, before the faults: `/V1.TXT` (one line), and the directory `/VD` holding `F.TXT`.

**Faults** ([Certain] measured; e2fsck -fn names each):

| Fault | Host command | e2fsck -fn |
|---|---|---|
| inode `/V1.TXT` | debugfs `sif /V1.TXT checksum 0xBAD` | `passes checks, but checksum does not match inode` |
| directory block of `/VD` | one byte of its tail checksum flipped (block from debugfs `blocks /VD`) | `Directory inode 36, block #0: directory passes checks but fails checksum.` |
| leaf of `/XB.TXT` | one byte of its tail checksum flipped (block from debugfs `ex`) | `checksum does not match extent` |
| block bitmap of group 0 | debugfs `set_bg 0 block_bitmap_csum 0`, then `set_bg 0 checksum calc` (so the descriptor stays valid) | `Group 0 block bitmap does not match checksum` |

**Guest arms, boot 9 (phase 5), in this order:**

| Arm | Line | What it shows |
|---|---|---|
| V0 | `PRADYOS_E4W_V0 rd=ok .` | the intact `/W2.TXT` reads back: verification passes good metadata |
| V4 | `PRADYOS_E4W_V4 r=-5 .` | a one-block append to `/W2.TXT` needs the block bitmap, whose checksum is bad: `-EIO`, and the journal aborts |
| V1 | `PRADYOS_E4W_V1 r=-2 .` | opening `/V1.TXT` reads its bad inode: the driver's open returns `-EIO` |
| V2 | `PRADYOS_E4W_V2 r=-2 .` | opening `/VD/F.TXT` scans `/VD`'s bad block: the driver's open returns `-EIO` |
| V3 | `PRADYOS_E4W_V3 r=-5 .` | reading `/XB.TXT` meets its bad leaf: `-EIO` |
| V5 | `PRADYOS_E4W_V5 r=-30 .` | `fchmod` of the intact `/W1.TXT` after V4: `-EROFS`, the journal stayed aborted |

**Correction (before the code):** V1 and V2 print `-2`, not `-5`. `sys_open` reports every failed open as `-ENOENT` (`kernel/syscall/sys_file.c`, DDR-744's create-if-absent: the plain open is tried first and any failure reads as absent). Passing the driver's error through is a system-call change outside P3d, so the arms keep `-2` and the boot's `[ext4] checksum mismatch inode` and `dir` lines name the cause. They stay discriminating: on the P3c tree and under W53 and W54 the open succeeds and prints a descriptor (`r>=0`). The faults are made by debugfs and by `tools/ci/flip_byte.py` (one byte XORed with 0xFF at the tail checksum's offset); the setup requires e2fsck -fn to name all four before the boot.

V4 comes first among the faults because it is the only arm that writes: once the journal is aborted every write is `-EROFS`, so a later write arm could not reach its bitmap. V1 to V3 are reads and are verified whether or not the journal is aborted. The boot's sentinel also requires `[ext4] checksum mismatch` once for each of `bitmap`, `inode`, `dir`, `leaf`.

### 19.3 Mutants (P3d), each on its own arm

| Mutant | Change | Target arm |
|---|---|---|
| W53 | the inode checksum is not checked on read | V1 (the open returns a descriptor) |
| W54 | the directory block checksum is not checked | V2 |
| W55 | the leaf checksum is not checked | V3 (the read returns bytes) |
| W56 | the block bitmap checksum is not checked | V4 (`r=4096`) |
| W57 | a mismatch does not abort the journal | V5 (`r=0`) |

V0 has no mutant: it is the control (below), and a mutant that broke the seed would turn every arm red at once, V0 first, and name no single check.

**Vacuity, written before the code.** On the P3c tree:
- V1, V2 and V3 fail: P3c reads without checking, so the opens succeed (V1 and V2 print a descriptor) and the read returns bytes.
- V4 fails: P3c allocates through a bitmap without checking its checksum (`r=4096`).
- V5 fails: nothing aborted the journal (`r=0`).
- V0 passes on P3c, as it must: it is the control that verification does not refuse good metadata. Its strength comes from every other arm passing only on the fixed tree.

### 19.4 Size and not gated

- **Size:** about 1 to 2 KiB of `kernel.bin`, measured in CI on the code commit.
- **Not gated**, added to §6: the check of an inode a transaction takes (`e4_itxn`; every operation reads the inode through the checked path first, so no arm reaches a bad inode only there); the inode bitmap check (V4 aborts the journal, so no later write arm reaches an inode bitmap); the seed on a read-only mount and with `INCOMPAT_CSUM_SEED` (no gate mounts a `metadata_csum` volume read-only, and the gate image has no `csum_seed`); readdir and the emptiness scan (V2 reaches the directory check through lookup).
- QEMU (TCG) only, not verified on real hardware.

### 19.6 `ext4_readdir` checks its block read (the gap §18.13 handed to P3d)

[Certain] from the code after merging §18.13. `ext4_readdir` does not check `e4_read_block`, and a failed leaf read maps to 0 like a hole. On a failed directory-block read the scratch page keeps the previous block. If that block was an earlier block of the same directory, it passes A12's checksum check (the checksum covers the block, the inode number and the generation, all unchanged), and its entries are listed twice. **Fix:** `ext4_readdir` returns `-EIO` when `e4_read_block` fails, and when a block maps to 0 with `lkerr` set (after clearing `lkerr` before its loop), as `ext4_read` does (§18.13). **Not gated:** no gate injects a device read error.

### 19.7 `e4_dir_scan` reports a leaf read failure as `-EIO` (CodeRabbit review 6432622038 on #233, outside the diff)

[Certain] from the code. `e4_dir_scan` (unlink's scan of a parent directory, the only mutation caller that reaches a depth-1 parent) returns `-EROFS` when a block maps to 0. A failed leaf read also maps to 0, with `lkerr` set, so an I/O failure is reported as a read-only file system. **Fix:** clear `lkerr` on entry, and return `-EIO` for a zero mapping with `lkerr` set, as it already does with `vbad` set. Nothing has changed on disk before this scan, so only the returned value changes. **Not gated:** no gate injects a device read error.

### 19.8 Three fixes from Codex review 6433369352 on #235 (P2, before any code)

All three are confirmed against the code on `fa18e89`.

1. **A plain directory block with no tail is accepted (thread 4995766052).** `e4_dblk_ok` returns 1 for any block whose last 12 bytes are not a dirent tail, so corrupting the tail marker (`b[bs-5]`, the 0xDE file type) skips the checksum and lookup and readdir accept the block. On a `metadata_csum` volume every block of a directory without `EXT4_INDEX_FL` carries a tail, and this driver writes one on every block it makes (`ext4_mkdir`, `ext4_create`'s new block). Fix: with checksums on, a block without a tail is accepted only in a directory with `EXT4_INDEX_FL` (its htree nodes carry no dirent tail); otherwise it is a mismatch. **Gated:** boot 9 makes `/VE` with `/VE/F.TXT` and inverts byte `bs-5` of `/VE`'s block. New arm **V6**, after V2: `PRADYOS_E4W_V6 r=-2 .` (the open fails; `sys_open` reports `-ENOENT`, as V2 does). On the unfixed code the open succeeds and V6 prints `r=0`, so the arm is not vacuous. Mutant **W63**: a block without a tail is accepted in every directory again; target V6 (`r=0`).
2. **The inode checksum covers only the first 256 bytes (thread 4995766045).** `e4_inode_ok` copies at most 256 bytes, but the ext4 inode checksum covers the whole on-disk inode (`s_inode_size`). `ext4_mount` accepts larger inodes on a read-only mount, where every inode would then fail. Fix: compute the checksum over the whole inode without a copy, feeding zeros in place of the two checksum fields. The writable mount still requires 256-byte inodes (§12), so only read-only volumes change. **Not gated:** the gate images use 256-byte inodes; a second image is out of proportion for this.
3. **`ext4_link` reports a bad directory checksum on the source path as `-ENOENT` (thread 4995766057).** `e4_resolve` sets `vbad` (and aborts the journal) but not `lkerr`, and `ext4_link` reads only `lkerr`. Fix: `-EIO` when either is set. **Not gated:** `ext4_link` refuses an aborted journal first, so only the first mismatch of a boot reaches this line, and boot 9's earlier arms abort the journal before any link could run.

### 19.9 CodeRabbit on #235 (review 6433385025)

Two of its inline findings repeat §19.8 items 2 and 3 (threads 4995779140, 4995779143). The rest, checked against the code on `89b42bc`:

1. **`e4_orphan_free` keeps a transaction page after an inode checksum failure (thread 4995779145).** [Certain] from the code. `e4_itxn` takes the inode-table block with `e4j_get_r` before it checks the checksum, and on a mismatch returns 0 with the page still held. Every other caller of `e4_itxn` goes to its `fail` label, which calls `e4j_drop`; `e4_orphan_free` returns `r` directly. `e4_vbad` has aborted the journal, so no later commit or drop runs, and the page stays allocated until reboot. Fix: `goto fail`. **Not gated:** it needs an orphan whose inode turns bad between its unlink and its last close, and nothing in the gate measures the page count.
2. **`ext4_readdir` reports a read failure during path resolution as -1 (thread 4995779151).** [Certain] from the code. The resolve-failure return tests only `vbad`; `e4_resolve` records a device read failure in `lkerr`. Fix: `-EIO` when `vbad` is set, or when nothing was found and `lkerr` is set, as `ext4_open` does (§15.9 item 2). **Not gated:** it needs a device read error.
3. **`SYS_GETDENTS` reports a refused directory as its end (review body, Minor).** [Certain] from the code, and older than this PR. `sys_getdents` (`kernel/syscall/sys_file.c`) returns 0, "end of directory", for any nonzero `vfs_readdir` result, from every backend. This PR makes `-EIO` reachable on ext4, so a checksum-bad directory now lists as empty or short. **Not fixed here:** the fix changes a system call's results and every caller's loop, which is a separate change from read-side checksums. Recorded as a limit.
4. **`sys_unlink` reports a refusal as absence (review body, Trivial).** Unchanged: `sys_unlink` collapses backend errors to `-ENOENT` on purpose, and smoke-fs-ext4w M3 and M5 depend on it.

### 19.10 CodeRabbit on #235, second pass (review 6434517934, head `272da0f`)

All three confirmed against the code on `272da0f`.

1. **An undersized inode makes the §19.8 checksum read past the record (thread 4996705317).** [Certain] from the code. `ext4_mount` bounds `inode_size` only from above (`<= block_size`) and takes 128 when the field is 0. A volume that claims 64-byte inodes mounts read-only, and `e4_inode_ok` then computes `n - 0x7E`, which wraps, so `crc32c` reads far past the inode page. The copy-based code before §19.8 hashed only `n` bytes and did not do this; the defect is §19.8's. Fix: `ext4_mount` refuses an `inode_size` below 128 or not a power of two, as Linux does. Every admitted size is then 128 or at least 256, so `n - 0x7E` and, on the `i_checksum_hi` path (which needs `n > 128`), `n - 0x84` cannot wrap. **Not gated:** it needs an image with an invalid inode size.
2. **`e4_dir_scan` refuses a damaged tail before checking the checksum (thread 4996705319).** [Certain] from the code. It calls `e4_dtail_ok` first and returns `-EROFS`, so a plain directory whose tail marker is damaged is refused without a mismatch line and without aborting the journal, unlike lookup and readdir. Fix: call `e4_dblk_ok` first; a checksum-enabled plain directory then gets `-EIO` and the abort, and the `-EROFS` refusal stays for volumes without checksums and for htree index nodes. **Not gated:** every mutation refuses an aborted journal before it scans, and boot 9's earlier arms abort it.
3. **The htree exemption covers leaf blocks too (review body).** [Certain] from the ext4 layout. In an `EXT4_INDEX_FL` directory only the index nodes carry no dirent tail; its leaf blocks carry one. §19.8 item 1 exempted every block of such a directory, so a damaged leaf tail still skipped the checksum. Fix: a tailless block is accepted only when it has the shape of an index node: the root (`.` with `rec_len` 12, then `..` spanning the rest of the block) or an interior node (one entry with inode 0 spanning the whole block). Anything else is a mismatch. The index nodes' own `dx_tail` checksums stay unchecked, as before. **Not gated:** the gate images have no htree directory. Mutant W63 now restores acceptance of every tailless block; its target stays V6.

### 19.11 CodeRabbit on #235, third pass (review 6434855695, head `c8debd9`)

1. **A leaf that fails its header check reads as a hole (thread 4996980705, Major).** [Certain] from the code. `e4_leaf_get` returns 0 when `e4_leaf_hdr` rejects a freshly read leaf, without setting `lkerr` or `vbad`. `e4_bmap_x` then reports the block as unmapped, so `ext4_read` returns a short count with no error, and `e4_dir_lookup` skips the block, so a name in it reads as missing. The header check runs before the §19.1 checksum check, so damage to a leaf's first 12 bytes never reaches the checksum. Fix: set `lkerr` on both rejections in `e4_leaf_get` (the fresh read and the final check of a cached or transaction leaf), as §18.13 fix 1 does for a failed device read. Read and lookup then return `-EIO`, through the paths §18.13 and §19.6 already use. A header failure does not call `e4_vbad`: it is a structural failure, not a checksum mismatch, so the journal is not aborted. The write paths already fail closed on it: every write that touches a depth-1 file first calls `e4_feh`, which reads the leaf itself, checks the same header fields and returns `-EIO`. **Not gated:** boot 9's one leaf fault (V3) is aimed at the checksum. A second crafted depth-1 file with a damaged header, plus an arm and a mutant, costs more than this one flag on an error path.
2. **`ext4_getattr` failures are hidden by `vfs_getattr` (review body, outside the diff, Minor).** [Certain] from the code. `vfs_getattr` (`kernel/fs/vfs/vfs.c:2287`) is `void`: it presets 0644, uid 0, gid 0 and ignores the driver's result, so an inode that fails its checksum reports those defaults to `fstat` (`kernel/syscall/sys_file.c:165`, its only caller) instead of an error. This predates P3d: a device read error had the same result. The preset is deliberate for drivers that store no owner or mode, which return -1, so the fix is a VFS interface change (propagate a negative errno other than -1, and have `fstat` return it), together with an ext4 change: `ext4_getattr` returns -1 on every failure today, so it must return `-EIO` when `e4_read_inode` fails (§19.12 item 2). **Recorded limit, not fixed here:** it is outside this PR's scope; both changes go to the next VFS change.

### 19.12 CodeRabbit on #235, fourth pass (review 6435285505, head `d4a66ff`)

1. **A volume's group geometry can make the bitmap checksums read past their page (thread 4997316849, Major).** [Certain] from the code. `ext4_mount` bounds the block and inode sizes but never `s_blocks_per_group`, `s_clusters_per_group` or `s_inodes_per_group`. The §19.1 block bitmap check in `e4_bitmap` hashes `s_clusters_per_group / 8` bytes and the inode bitmap check in `e4_ibitmap` hashes `inodes_per_group / 8` bytes, each from one 4096-byte transaction page, so a volume claiming 65536 per group makes `crc32c` read 4096 bytes past the page. The two checksum updaters from P2 (`e4_gd_csums`, `e4_ibm_csum`) have the same reach, but only after a bitmap scan has found a free bit; the §19.1 checks reach it on any first touch. Fix: `ext4_mount` refuses a volume whose blocks, clusters or inodes per group is 0 or more than 8 × the block size, as Linux does (one bitmap block per group). Every hash length is then at most one block. Valid volumes are unaffected: `mkfs.ext4` never exceeds that bound (wrong for BIGALLOC volumes; corrected in §19.13 item 2). **Not gated:** it needs an image with invalid group geometry.
2. **The §19.11 item 2 follow-up omitted the ext4 half (thread 4997316843, Minor).** [Certain] from the code. `ext4_getattr` returns -1 on every failure, which is the value the planned VFS change keeps for "no metadata, use the defaults", so the VFS change alone would still hide a checksum failure. §19.11 item 2 now records that `ext4_getattr` must also return `-EIO` when `e4_read_inode` fails. Still a recorded limit.

### 19.13 CodeRabbit on #235, fifth pass (review 6435857707, head `2eaf0e4`)

1. **Journal replay can install a superblock whose geometry mount never checked (thread 4997761343, Major).** [Certain] from the code. The §19.12 bounds run on the superblock `ext4_mount` reads. Replay pass 2 then writes every logged block to its home location, block 0 included, without looking at it (`e4j_pass`), and `e4j_replay` re-reads block 0 into the page that the block bitmap check and the block allocator read blocks and clusters per group from (`e4_sb(c)`: `e4_bitmap`, `e4_alloc`, `e4_free`, `e4_reclaim_ok`; inodes per group is cached in `c->inodes_per_group` at mount). A crafted journal can therefore bring back the out-of-page reads and writes §19.12 closed. Replay without the JBD2 v3 flag checks neither tag nor commit checksums, so a forged transaction needs no valid checksum; orphan cleanup can reach the bitmap path during mount. Fix: before pass 2 writes a logged copy of block 0 home, it must carry the same geometry as the superblock mount checked: the 24 bytes at 0x14 (`s_first_data_block`, `s_log_block_size`, `s_log_cluster_size`, blocks, clusters and inodes per group), `s_magic` at 0x38 and `s_inode_size` at 0x58. A copy that differs fails replay with `-EIO`, nothing of it is written, and the mount stays read-only (`[ext4] read-only: replay`). Equality, not a re-run of the bounds, because the checked copy already passed them and no legitimate transaction changes per-group geometry; Linux's online resize changes the block and inode counts, which are not compared. Blocks written home earlier in the same pass stay written, as after a device error mid-replay; the journal still needs recovery and the next mount replays it again. **Recorded limit:** feature words are not compared, because Linux legitimately journals feature changes (for example `RO_COMPAT_LARGE_FILE`); the write decision stands on the copy read at mount. **Not gated:** it needs a crafted journal.
2. **§19.12 refused valid BIGALLOC volumes (thread 4997761346, Major).** [Certain] from the code and Linux v6.12 `fs/ext4/super.c`. On a BIGALLOC volume each bitmap bit is a cluster, so blocks per group is clusters per group times the cluster ratio and legitimately exceeds 8 × the block size (4 KiB blocks, 16 KiB clusters: 131072 blocks and 32768 clusters per group). §19.12 refused those volumes outright; before it they mounted read-only (`RO_COMPAT_BIGALLOC`, 0x200, is outside `E4_RO_OK`, so the write path never runs on them). Fix: the blocks-per-group upper bound applies only without BIGALLOC; its zero check and the cluster and inode bounds stay. Blocks per group is read only by the allocators, which never run on a BIGALLOC volume. **Not gated:** the gate images do not use BIGALLOC.

### 19.5 Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened: boot 9 is added and smoke-probepack's count rises by one program. No system call is added. The on-disk structures are ext4's own, unchanged.

## 7. Stop-list check

No trust root, key, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened (one gate and one shard line are added). No change to V1 scope or checklist order: this is the checklist's next unblocked item after C2.3 item 1's P2, which waits on #45 7824376760. No on-disk format of PRADYOS's own (SFS) changes.

QEMU (TCG) only, not verified on real hardware.
