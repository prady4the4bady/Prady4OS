# DDR-1236: the FAT32 driver, failing disks and damaged volumes

Status: P1 built (section 5), P2, the names, built (section 7). Ref: DDR-958 (rename), DDR-973 (reads over many clusters), DDR-1190 A3 (page cache), DDR-1213 P2b and P3 (open files, name cache), DDR-1235 (files on a USB stick need this first).

## 1. The defects

`kernel/fs/fat32/fat32.c` drives the boot volume. It believes every read and every number on the disk. I compiled the unmodified driver (`fc79a7c5`) on the build host, with a disk in memory that counts accesses and can fail one of them:

| Case | What the driver did |
|---|---|
| one device read fails while a file is read (60 cases) | 19 right, **41 wrong data**, no error in any of them |
| one device read fails while a file is written (120 cases) | 4 times other files' cluster lists were overwritten, up to 127 entries; each time the write was reported as good |
| one device write fails while a file replaces another (30 cases) | once a name pointed at free clusters |
| one device write fails while a file is created | once reported as created, but it was not there |
| a file, or a directory, whose cluster list is a circle | never returns, with the volume's lock held |
| a file whose first cluster is outside the volume | the read returned 4096 bytes of something else; deleting it wrote outside the FAT |
| 3 sectors per cluster, or a root directory outside the volume | mounted |
| a write 20,000 bytes past the end of a new file | the gap held 20,000 bytes of a deleted file |
| the last page of a 4 MB file | 9,000 device reads |
| the whole 4 MB file, page by page | 4,504,500 device reads; it has 8,000 sectors |
| `/document-old.txt`, which does not exist | opens; deleting it deletes `DOCUMENT.TXT` |

**Mechanisms.**

1. `rd_data` and `rd_fat` ignore the result of the read and return the buffer, which still holds the sector read before. `fat_set` then changes one entry in that old sector and writes all of it to the new place.
2. No cluster number is compared with the size of the volume, and no walk along a cluster list has an end.
3. Every read starts at the file's first cluster and reads each sector on the way.
4. A write past the end takes clusters and leaves the bytes before the new data as they are.
5. The results of several writes are ignored, among them the one that creates a name.
6. `dir_scan` also compares the wanted name after cutting it to 8 + 3 characters.

**What it means.** One bad sector gives a program wrong bytes, or damages files that nobody touched, without a message. A damaged volume can stop every program that uses it. A program can read what another one deleted. With USB sticks the last two come from outside.

**Who is affected.** Every system that mounts a FAT32 volume.

This record has two parts. P1 is everything but the names. P2 is mechanism 6 and long names, as an amendment before its code. Until P2 the last row of the table stays true.

## 2. P1: reading

- **R1.** Every disk access is checked. After a failed read nothing in the buffer is used, and nothing is written from it. A failed access and a damaged list are both `-EIO`.
- **R2.** A cluster number is good if it is at least 2 and below the number the volume has. `0x0FFFFFF8` and above ends a list. Anything else is damage.
- **R3.** A walk takes at most as many steps as the volume has clusters. A directory has at most 65,536 entries, FAT32's own limit.
- **R4.** A read returns all the bytes asked for, up to the file's size, or `-EIO`. It never returns fewer because of an error: `mmap` and shared memory take a short count for the end of the file and fill the rest with zeros. A list that ends before the file's size is damage.
- **R5.** The driver keeps eight sectors of the FAT and remembers four places in cluster lists. Up to eight sectors that follow each other on the disk are one access. If such a read of the FAT or of a directory fails, the one sector that was needed is tried alone.
- **R6.** `readdir` remembers where the last call stopped, until a name on the volume changes. Today listing a directory reads it from the start for each name.
- **R7.** `SYS_GETDENTS` returns `-EIO` for a directory that cannot be read. Today it returns 0, which means that the directory ends there.
- **R8.** Mounting refuses a cluster size that is not a power of two up to 128 sectors, a root directory outside the volume, the fields of FAT12 and FAT16, and an unknown version. If the volume says that only one of its FATs is in use, that one is used. A free-space sector (FSInfo) outside the reserved area is ignored.
- **R9.** In names from the disk, control characters, `/` and bytes from 0x7F on become `?`. An empty long name, `.` and `..` do not count as long names.

## 3. P1: writing

- **W1.** A write that would end past 4 GiB − 1 is `-EFBIG`. One without room is `-ENOSPC`. Neither changes anything.
- **W2.** The new clusters are taken all or none, linked to each other, and written to the FAT before anything names them.
- **W3.** Then the data. Bytes between the old end and the new data are written as zeros. What a new cluster held before is never read. Every run is read back and compared, as today.
- **W4.** Then the link from the file's last cluster, then the directory entry.
- **W5.** A write never makes the size in the directory entry smaller. What counts as the file's end is the size in that entry, or the handle's for a file without a name. Afterwards the entry and the handle each have the larger of their own size and the end of the write. The page cache writes through handles whose size can be behind (`pc_ab_flush`), and today such a write cuts the file on the disk until the next one (from reading; F12 shows it for the driver alone).
- **W6.** Before a write, the directory entry must still be the handle's: in use, with the handle's first cluster. Otherwise `-EIO`, and nothing is written. The same holds for a write that needs new clusters in a file whose list is shorter than its size.
- **W7.** Freeing sets each entry to 0 as it goes, so a circle ends by itself. It stops at damage.
- **W8.** The driver never counts more free clusters than there are. FSInfo is written once for each operation, with that count.
- **W9.** A name that takes the place of the end-of-directory mark first puts the mark behind it, if something else is there. Old entries behind the end stay dead.

What happens when an access fails in the middle:

| Operation | Order | After a failure |
|---|---|---|
| a write that grows the file | list, data, link, entry | before the link: the new clusters are given back. Link or entry: the old value is written again, and only if that worked are the clusters given back |
| create | room in the directory, entry | the old bytes are written again |
| a directory grows | cluster full of zeros, link | as a write |
| delete, empty | entry, then the list | entry: the old one is written back and nothing is freed. List: the rest stays marked as used |
| move | new entry, then the old one goes | the old entry is written back, and only if that worked does the new one go |
| replace | the source's data into the destination's entry, the source's entry goes, the old list is freed | the source's entry is written back, then the destination's |

The operation reports `-EIO` in all of these. If the second access fails too, clusters can stay marked as used without an owner, and a move can leave two names. Space is lost then, but no file is damaged, and `fsck.fat` finds it.

Replacing a file now needs one sector write for the name. Before, the destination was deleted first (DDR-958 §6), so a failure in between lost it. It also keeps the destination's long name.

## 4. Gate `smoke-fat32`

**On the build host.** `tools/ci/fat32_test.c` compiles the kernel's `fat32.c` itself, with the address and undefined-behaviour sanitizers, against the disk in memory. A checker that shares no code with the driver reads the volume after every operation.

| Arm | Shows |
|---|---|
| F1 | a file is read, and each device access fails once: right bytes or an error |
| F2 | create, first write, append, write past the end, overwrite, a write of 20 clusters, delete, empty, move, replace; in each, every device access fails once: no failure is hidden, no other file changes, no name on a free cluster, no cluster with two owners, the count is right, and the next operation works |
| F3 | the same, but the failed write was done all the same |
| F4 | the same, but nothing works from that access on |
| F5 | circles, numbers outside the volume, a list that is too short |
| F6 | 600 volumes damaged at random (fixed seed): no access outside the disk, no operation without an end |
| F7 | no old bytes in a gap |
| F8 | `-EFBIG` and `-ENOSPC`, and nothing taken |
| F9 | the volumes of R8 |
| F10 | device accesses for the last page of a 4 MB file, all of it, writing it, deleting it, and listing 1,000 files |
| F11 | names of R9, old entries of W9 |
| F12 | handles of W5 and W6 |
| F13 | 4,200 random operations on good volumes with 1, 2 and 8 sectors per cluster: the files are what a model says, and `fsck.fat -n` finds nothing |
| F14 | as F3, and one more access fails after it |
| F15 | data that the disk reports as written but does not have is noticed |
| F16 | a directory is not opened, removed or replaced as a file, and a file is not walked as a directory |

**On the kernel.** The boot volume is a copy of the test image with damaged files in `/BAD`, and QEMU's `blkdebug` fails every read of one sector. The program is `user/fat32mctest.c`, which looks for `/BAD` first.

| Arm | Shows |
|---|---|
| K1 | a name in a circular directory is not found, and listing that directory ends with `-EIO` |
| K2 | a file that starts behind the volume, but still on the disk, cannot be read |
| K3 | a file with one unreadable sector: that page is `-EIO`, the pages before and after it are right |
| K4 | a gap reads as zeros |

Mutants. FT0 is the driver as it was. The host arms are measured; the K arms are what the mutant's boot has to show.

| Mutant | Change | Red on the host | Red in the boot |
|---|---|---|---|
| FT0 | the old `fat32.c` | F1 to F16 | K1 |
| FT1 | a failed read of a file's sectors is not reported | F1 | K3 |
| FT2 | a move whose second step fails removes the new name at once | F3 | |
| FT3 | the new clusters are linked to the file before their own list is written | F2, F3, F4, F14 | |
| FT4 | no upper bound for a cluster number | F2 to F6, F9, F12 to F14 | K2 |
| FT5 | the gap is not zeroed | F2, F3, F4, F7, F13, F14 | K4 |
| FT6 | only the first copy of the FAT is written | F2, F3, F4, F13, F14 | |
| FT7 | `SYS_GETDENTS` returns 0 for every error | | K1 |

A red host arm does not stop the boot, so one run of the gate shows both sides.

The arms on the build host take seconds, so I also remove the other rules there one at a time (section 5).

## 5. Results

QEMU 8.2.2 (TCG) and the build host, not verified on real hardware. `kernel.bin` stays at 1,868,368 B; no warnings.

**Host arms, before and after:**

| Arm | Old driver | New driver |
|---|---|---|
| F1 | wrong data in 118 of 132 cases, no error in any | 21 cases, 19 errors, none wrong |
| F2 | 1,402 cases: 373 failures not reported, other files hurt in 319 | 314 cases, no finding |
| F3, F4, F14 | not reported in 264, 95 and 339 cases | no finding |
| F5 | three walks without an end; 29 accesses outside the volume | `-EIO` for each; deleting them gives back every cluster |
| F6 | 13,496,230 accesses outside, 88 of 600 volumes without an end | none; at most 512 accesses for one operation |
| F7 | 99,810 old bytes in the gaps | 0 |
| F8 | -1 for both | `-EFBIG`, `-ENOSPC`, no cluster taken |
| F9 | 8 bad volumes mounted | 0 |
| F10, 4 MB file: last page / all of it / written / deleted | 16,000 / 8,008,000 / 12,117,996 / 56,003 accesses | 8 / 1,008 / 10,257 / 138 |
| F10, listing 1,000 files | 36,239 | 2,003 |
| F11, F12, F15, F16 | red | no finding |
| F13 | stops at the first operation | 4,200 operations right, `fsck.fat -n` clean on all three volumes |

The two drivers have different numbers of cases, because each case is one access of the operation and the old driver makes more of them.

**Boot:** `PRADYOS_FAT32_K1 open=-2 list=-5`, `K2 read=-5`, `K3 before=4096 at=-5 after=4096`, `K4 old=0 right=13 fsync=0`.

**The other rules, removed one at a time.** Each makes at least one host arm red:

| Rule that was removed | Red on |
|---|---|
| R3: a free cluster in a list is damage | F5, F6 |
| R3: a list is not longer than the volume; a directory has an end | F5 |
| R4: a list that is shorter than its file is damage | F5 |
| R5: the needed sector alone, in the FAT and in a directory | F1 |
| R5: places in lists are remembered; and forgotten when a list is freed | F10; F13 |
| R6: the place in a listing is remembered; and forgotten after a delete | F10; F11 |
| R8: sectors per cluster, the root's first cluster, FAT16's fields, the FAT in use, a failed read of the FAT when mounting | F9 |
| R8: a volume larger than its disk; FSInfo outside the reserved area | F6, F9 |
| R9: characters of long and of short names, a name of no characters, an empty long name, `.` and `..` as long names | F11 |
| W1: 4 GiB; clusters that are promised to buffered writes | F8 |
| W2: new clusters are given back after a failure; linked forward first | F2, F3 |
| W3: the data before the entry | F2, F3, F4, F14 |
| W3: what was written is read back | F15 |
| W3: new clusters given back when the data fails | F2, F3 |
| W4: the old end of the list is written again | F2, F3, F14 |
| W4: the old entry is written again | F3, F14 |
| W4: new clusters are cut off again when the entry fails | F2, F3 |
| W4: nothing is freed when nobody knows what the entry says | F14 |
| W5: the old size comes from the entry | F12 |
| W6: the entry is this file's; it is in use | F12 |
| W8: only what is free on the disk counts | F2, F4, F14 |
| W9: the end mark moves on, in the same sector and into the next | F11 |
| delete, and replace: the entry before the clusters | F2, F3, F4, F14 |
| empty: the entry before the clusters | F2, F3, F4, F12, F14 |
| replace: both files are back after a failure | F2, F3 |
| a directory's new cluster is full of zeros | F2, F3, F4, F13, F14 |
| the upper four bits of a FAT entry stay | F13 |
| one entry under two spellings is one file | F13, F16 |
| a directory is not a file, a file is not a directory, a path through nothing | F16 |
| an open file without a name keeps its clusters | F12, F13 |

## 6. Limits and stop list

- A volume whose FAT has a sector that cannot be read is not mounted. The second copy of the FAT is written but never read.
- `.` and `..` do not work inside a path, as before (section 7, N3).
- Two files that share clusters, and a circle inside a file that is shorter than its size, are not noticed when they are read. That needs a check of the whole volume.
- The order in section 3 is the order in which the driver sends its writes. A disk with a write cache can lose power in between.
- A write far past the end writes the whole gap while the volume is locked.
- `SYS_OPEN` and `SYS_UNLINK` still report `-ENOENT` or the driver's number for a volume that cannot be read; only listing and reading give `-EIO`.
- A destination that a program holds open is still unlinked before the rename (DDR-1213 P2c.3).
- Sectors of 512 bytes only. No directories are created or removed.
- No key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened.

QEMU (TCG) only, not verified on real hardware.

## 7. Amendment 1 (P2): names

### 7.1 What is wrong today

1. **The wrong file.** A lookup cuts the name that it is given to 8 + 3 characters and compares that too. `/document-old.txt` does not exist, but it opens `DOCUMENT.TXT`, and deleting it deletes `DOCUMENT.TXT`. A program that creates `/notes-2026.txt` and `/notes-2025.txt` gets one file, `NOTES-20.TXT`.
2. **New names are 8.3 names.** Everything behind the eighth character, and the case, is lost without a message.
3. **Old fragments.** A long name is stored in entries in front of the file's own entry. Deleting or moving a file leaves them behind. They take room for ever, because only deleted entries are used again.
4. **Fragments are not checked.** Their order and number do not matter, so pieces of two names can show as one. A name of more than 247 characters loses its end.
5. A character that is not ASCII shows as `?`, and such a file cannot be opened by the name that is shown.

### 7.2 Reading names

- **N1.** A long name counts only if its fragments are complete: the first one has the mark for "last" and a number from 1 to 20, each one after it has the next lower number, down to 1, all have the checksum of the file's own entry, and that entry follows directly. Otherwise the file has only its 8.3 name.
- **N2.** Shown is the long name, in UTF-8. If it cannot be a name in a path (a control character, `/`, half of a surrogate pair, no characters, more than 255 bytes, `.` or `..`), the 8.3 name is shown. In an 8.3 name the two flags for lower case count, spaces inside stay, and a byte that is not printable ASCII, or a `.` inside, shows as `?`.
- **N3.** A name in a path must be equal to the whole long name or to the whole 8.3 name, as it is shown. The case of ASCII letters does not matter. Nothing is cut. A `?` that stands for something else matches nothing. `.` and `..` match nothing, as before: they belong to the VFS, which knows the mount points.

### 7.3 Writing names

- **N4.** A new name has 1 to 255 characters of printable ASCII, without `"*/:<>?\|`, and does not end with a dot or a space. Anything else is `-EINVAL`, or `-ENAMETOOLONG`. These are FAT's own rules, except that names beyond ASCII can be read, opened, replaced and deleted, but not created: comparing them without case needs a table that this driver does not have, and without it a volume could get two names that Windows takes for one.
- **N5.** A name that fits 8.3, with the letters before the dot in one case and those behind it in one case, takes one entry with the two flags. Any other name takes fragments and an 8.3 name of its own.
- **N6.** That 8.3 name is the name itself in upper case if only the case differs. Otherwise dots and spaces are dropped, `+,;=[]` become `_`, and the first six characters get `~1` to `~9`. If all nine are taken: two characters, four hexadecimal digits that start at a checksum of the name, and `~1`. After 256 choices the answer is `-ENOSPC`: a directory can be made in which they are all taken, and a search through all of it for each of 65,536 choices would hold the volume's lock for hours. No other file of the directory may have it, neither as its 8.3 name nor as its long name.
- **N7.** The entries of one name stand next to each other. The first place with enough free entries is taken, and fragments that belong to no file count as free. If there is none, the directory grows.
- **N8.** The name appears with one sector write, whatever the number of sectors (at most three):
  - If the entries do not reach the end of the directory: in ascending order, so the file's own entry comes last.
  - If they do: the new end mark and everything behind the sector with the old end mark first, where nobody looks yet, then the rest in ascending order. The sector with the old mark comes last.
  - If a write fails, the sectors that were written get their old bytes back, the failed one first. If that one fails again, the others stay as they are, because they may be in use.
- **N9.** A name goes with the write of the sector that has the file's own entry. Fragments in other sectors go after that. If that fails, they stay as free entries, and the operation has still worked.
- **N10.** Section 3's table for "move" and "replace" holds for whole names. A file that is replaced keeps its own long name, its own 8.3 name and their case, as today. Renaming a file to its own name in another case does nothing, as today.

### 7.4 Tests

**On the build host.** The checker gets a reader for long names of its own. It goes backwards from the file's entry, the driver goes forwards.

| Arm | Shows |
|---|---|
| F2, F3, F4, F14 | create, move, replace and delete with long names too: in the middle of a directory, over its end mark with old entries behind it, and in a full directory. The name is whole or not there, and old entries stay dead |
| F11 | names from the disk: N2; a new name in front of the place that `readdir` remembers (R6) |
| F13 | the random operations use 8.3 names, names in lower case and long names. After each one: no fragments without a file, no two files with one name, and `fsck.fat -n` finds nothing |
| F17 | N3: names that nearly match find nothing, and deleting them deletes nothing |
| F18 | a name of every length from 1 to 255, created, listed, opened, and deleted without a trace |
| F19 | N1: fragments that are out of order, incomplete, interrupted, of another file, or too many; new names use their room, and never the room of a whole name |
| F20 | 1,000 names that begin alike: all different 8.3 names, and a bounded number of disk accesses; also when every first choice is taken, and when all 256 are |
| F21 | names beyond ASCII: shown in UTF-8, and found that way |
| F22 | N4: every character that is not allowed, and nothing changes on the disk |

`mdir` lists the volume of F18 with the names that the test wrote.

**On the kernel**, in `smoke-fat32`:

| Arm | Shows |
|---|---|
| K5 | the program creates two files whose names begin alike, moves one to a long name, lists them, and opens them by their long and their 8.3 names; after the boot `mdir` on the build host shows the same names |
| K6 | a name that is a file's name plus some characters does not open, and deleting it leaves the file |

**Mutants:**

| Mutant | Change | Red on the host | Red in the boot |
|---|---|---|---|
| FN0 | the driver of P1 | F2, F3, F4, F11, F13, F14, F17 to F22 | K5, K6 |
| FN1 | names are cut to eight characters before they are compared (N3) | F17, F18 | K6 |
| FN2 | the 8.3 names of other files are not looked at (N6) | F13, F18, F20 | K5 |
| FN3 | what lies behind the old end mark is written last (N8) | F4, F14 | |

The other rules are removed one at a time on the build host, as in section 5.

### 7.5 Limits

- A path has at most 255 bytes, so a program cannot open a name of 255 characters.
- `SYS_OPEN` still reports `-ENOENT` for a name that cannot be created.
- A file whose 8.3 name has characters beyond ASCII, and that has no long name, can be listed but not opened. Only DOS wrote such files.
- To change only the case of a name, move the file away and back.
- A disk with a write cache can lose power between two of the sectors of N8, as in section 6.

### 7.6 Results

QEMU 8.2.2 (TCG) and the build host, not verified on real hardware. `kernel.bin` 1,880,656 B, 12,288 B more than P1; no warnings.

**Host arms, before and after:**

| Arm | P1's driver | With names |
|---|---|---|
| F2, F3, F4, F14 | red in the cases with long names | 680 cases each, no finding |
| F6 | at most 496 accesses for one operation | at most 391 |
| F11 | 10 of 16 names wrong | 0 |
| F13 | stops at its ninth operation | 4,200 operations right, no fragment without a file, no two files with one name, `fsck.fat -n` clean |
| F17 | 12 of 40 cases wrong; 6 changed the disk | 0 |
| F18 | no name shown as it was written | all 255 lengths; `mdir` lists the same 255 names |
| F19 | red | 26 damaged sets, none wrong |
| F20 | red | 1,000 names without a clash, `REPORT~1` to `~9` first; at most 71 accesses for one, and with all 256 choices taken `-ENOSPC` after at most 300 |
| F21, F22 | red | no finding |

**Boot:** `smoke-fat32` is green, K1 to K6: `K5 listed=2 opened=4 old=-2`, `K6 open=-2 delete=-2 still=1`, and `mdir` shows the two names of K5 after the boot. The first run was red on the build host only: `mdir` refused the volume of F18, because its boot sector gave no number of heads and of sectors per track. The test program writes both now.

**The rules, removed one at a time.** Each makes at least one host arm red, or stops the test program:

| Rule that was removed | Red on |
|---|---|
| N1: the order of the fragments, one checksum for all, the entry's own checksum, a deleted fragment ends the name, the entry follows directly | F19 |
| N1: all fragments are there | F19, F20, F21 |
| N1: at most 20 fragments, no number 0 | the program stops: an access outside an array |
| N2: no control characters, no `/`, no 0xFFFF, `.` and `..` are no long names; a flag for each part, the characters of an 8.3 name, no dot in it | F11 |
| N2: no 0x7F to 0x9F | F11, F21 |
| N2: no half of a character, four bytes for one beyond 0xFFFF | F21 |
| N2: spaces inside an 8.3 name; the flags for lower case | F11, F17; F11, F13, F18 |
| N2: 255 bytes | the program stops: an access outside an array |
| N3: nothing is cut, no name is longer than the other, all characters are compared, `?` matches nothing, `.` and `..` match nothing | F17, two of them also F18 |
| N3: upper and lower case are the same; the 8.3 name counts too | F17, F19, F20 |
| N3: the long name counts | F2, F3, F4, F13, F14, F17 to F22 |
| N4: the characters that are not allowed, control characters, characters beyond ASCII, a dot or a space at the end, 255 characters | F22 |
| N5: two cases in one part need a long name; the flags are written | F13, F18, F22; also F21 |
| N5: no flags beside a long name | F2, F3, F4, F13, F14, F18, F20, F22 |
| N6: a number; its characters; no other file's 8.3 name | F18, F20, two of them also F13 |
| N6: a number when characters were replaced, no other file's long name, more than 32 choices, at most 256, four digits from the name | F20 |
| N6: dots and spaces go; a dot at the start | F2, F3, F4, F13, F14, F18, F22; F22 |
| N7: old fragments are free, a label's place is not | F19 |
| N7: fragments of a file are not free; enough entries in a row | F13, F19; the first also F21 |
| N7: the directory grows as often as it has to | F18 |
| N8: a new end mark, also in the next sector | F2, F3, F4, F11, F14 |
| N8: what is behind the old mark first, the sector of the old mark last, the file's own entry last of all | F4, F14 |
| N8: after a failure the other sectors, and the failed one, get their old bytes | F2, F3; F3, F14 |
| N8: not after a second failure | F14 |
| N8: the checksum, the mark of the last part, the end of the name | F2, F3, F4, F13, F14, F18, F19, F20, F22 |
| N9: the fragments go too; the file's own entry goes first; a failure behind it is none | F2, F3 and up to five more; F2, F3, F4, F14; F2, F3 |
| N10: a replaced file keeps its 8.3 name; and its flags | F2, F3, F4, F13, F14, F22; F13, F22 |
| N10: the new name goes when the old one stays | F2, F3 |
| R6: the place in a listing is forgotten after a new name, and after a delete | F11 |

No key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened: the arms that change (F11, F13) check more.

## 8. Amendment 2 (P2): a listing line is one write (before the code)

**How this was found.** Review of #255 (DDR-1237), which put a file name of 255 characters into two gates.

1. **The line.** The boot listing prints an entry with five separate console writes. Another task can print between them. A split line no longer matches what `smoke-fs` and `smoke-fs-ext4` look for, so a correct kernel can turn them red. `fs_list` now builds the line in one buffer, large enough for the longest name, and writes it once. `kline` holds 256 bytes, which is too short.
2. **The check for EVIL.** `smoke-fs-ext4` looks for a line that must *not* be there. That also succeeds with no log at all. It now first requires, in the same log, the line of the long name and a line that starts with `ext4 read works`. A file name cannot stand at the start of a line, because the listing puts four spaces before it.
3. **Not gated:** the split itself needs another task to print within a few instructions. The mutants of DDR-1237 (LN1 to LN3) show that both gates still see the listing.

No gate is loosened: one check gets two more conditions.
