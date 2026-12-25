# DDR-1236: the FAT32 driver, failing disks and damaged volumes

Status: design, before code. Ref: DDR-958 (rename), DDR-973 (reads over many clusters), DDR-1190 A3 (page cache), DDR-1213 P2b and P3 (open files, name cache), DDR-1235 (files on a USB stick need this first).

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

This record has two parts. P1 is everything but the names. P2 is mechanism 6 and long names, as an amendment before its code. Until then the last row of the table stays true.

## 2. P1: reading

- **R1.** Every disk access is checked. After a failed read nothing in the buffer is used, and nothing is written from it. A failed access and a damaged list are both `-EIO`.
- **R2.** A cluster number is good if it is at least 2 and below the number the volume has. `0x0FFFFFF8` and above ends a list. Anything else is damage.
- **R3.** A walk takes at most as many steps as the volume has clusters. A directory has at most 65,536 entries, FAT32's own limit.
- **R4.** A read returns all the bytes asked for, up to the file's size, or `-EIO`. It never returns fewer because of an error: `mmap` and shared memory take a short count for the end of the file and fill the rest with zeros. A list that ends before the file's size is damage.
- **R5.** The driver keeps eight sectors of the FAT and remembers four places in cluster lists. Up to eight sectors that follow each other on the disk are one access. If a read of eight fails and only one was needed, that one is tried alone.
- **R6.** `readdir` remembers where the last call stopped, until a name on the volume changes. Today listing a directory reads it from the start for each name.
- **R7.** `SYS_GETDENTS` returns `-EIO` for a directory that cannot be read. Today it returns 0, which means that the directory ends there.
- **R8.** Mounting refuses a cluster size that is not a power of two up to 128 sectors, a root directory outside the volume, the fields of FAT12 and FAT16, and an unknown version. If the volume says that only one of its FATs is in use, that one is used. A free-space sector (FSInfo) outside the reserved area is ignored.
- **R9.** In names from the disk, control characters, `/` and bytes from 0x7F on become `?`. An empty long name, `.` and `..` do not count as long names.

## 3. P1: writing

- **W1.** A write that would end past 4 GiB − 1 is `-EFBIG`. One without room is `-ENOSPC`. Neither changes anything.
- **W2.** The new clusters are taken all or none, linked to each other, and written to the FAT before anything names them.
- **W3.** Then the data. Bytes between the old end and the new data are written as zeros. What a new cluster held before is never read. Every run is read back and compared, as today.
- **W4.** Then the link from the file's last cluster, then the directory entry.
- **W5.** A write never makes the size in the directory entry smaller. The page cache writes through handles whose size can be behind (`pc_ab_flush`), and today such a write cuts the file on the disk until the next one (from reading; F12 shows it for the driver alone).
- **W6.** Before a write, the directory entry must still be the handle's: in use, with the handle's first cluster. Otherwise `-EIO`, and nothing is written.
- **W7.** Freeing sets each entry to 0 as it goes, so a circle ends by itself. It stops at damage.
- **W8.** The driver never counts more free clusters than there are. FSInfo is written once for each operation, with that count.
- **W9.** A name that takes the place of the end-of-directory mark first puts the mark behind it, if something else is there. Old entries behind the end stay dead.

What happens when an access fails in the middle:

| Operation | Order | After a failure |
|---|---|---|
| a write that grows the file | list, data, link, entry | before the link: the new clusters are given back. Link or entry: the old value is written again, and only if that worked are the clusters given back |
| create | room in the directory, entry | the old bytes are written again |
| a directory grows | cluster full of zeros, link | as a write |
| delete, empty | entry, then the list | entry: nothing is freed. List: the rest stays marked as used |
| move | new entry, then the old one goes | the old entry is written back, and only if that worked does the new one go |
| replace | the source's data into the destination's entry, the source's entry goes, the old list is freed | the source's entry is written back, then the destination's |

The operation reports `-EIO` in all of these. If the second access fails too, clusters can stay marked as used without an owner, and a move can leave two names. Space is lost then, but no file is damaged, and `fsck.fat` finds it.

Replacing a file now needs one sector write for the name. Before, the destination was deleted first (DDR-958 §6), so a failure in between lost it. It also keeps the destination's long name.

## 4. Gate `smoke-fat32`

**On the build host.** `tools/ci/fat32_test.c` compiles the kernel's `fat32.c` itself, with the address and undefined-behaviour sanitizers, against the disk in memory. A checker that shares no code with the driver reads the volume after every operation.

| Arm | Shows |
|---|---|
| F1 | a file is read, and each device access fails once: right bytes or an error |
| F2 | create, first write, append, write past the end, overwrite, delete, empty, move, replace; in each, every device access fails once: no failure is hidden, no other file changes, no name on a free cluster, no cluster with two owners, the count is right, and the next operation works |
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
| F13 | 4,000 random operations on good volumes: the files are what a model says, and `fsck.fat -n` finds nothing |

**On the kernel.** The boot volume is a copy of the test image with damaged files in `/BAD`, and QEMU's `blkdebug` fails every read of one sector. The program is `user/fat32mctest.c`, which looks for `/BAD` first.

| Arm | Shows |
|---|---|
| K1 | a name in a circular directory is not found, and listing that directory ends with `-EIO` |
| K2 | a file outside the volume cannot be read |
| K3 | a file with one unreadable sector: that page is `-EIO`, the pages before and after it are right |
| K4 | a gap reads as zeros |

Mutants. FT0 is the driver as it was.

| Mutant | Change | Red on |
|---|---|---|
| FT0 | the old `fat32.c` | F1 to F12, K1 |
| FT1 | a failed read of a file's sectors is not reported | F1, K3 |
| FT2 | a move whose second step fails removes the new name at once | F3 |
| FT3 | the new clusters are linked to the file before their own list is written | F4 |
| FT4 | no upper bound for a cluster number | F5, F6, K2 |
| FT5 | the gap is not zeroed | F7, K4 |
| FT6 | only the first copy of the FAT is written | F13 |
| FT7 | `SYS_GETDENTS` returns 0 for every error | K1 |

The arms on the build host take seconds, so I also remove the other rules there one at a time, and record the result in section 5.

**Not gated:** that a stale number in FSInfo is corrected (`fsck.fat` in F13 compares it on good volumes only), and the choice of the FAT in use (R8).

## 5. Results

To be filled in with the code.

## 6. Limits and stop list

- Two files that share clusters, and a circle inside a file that is shorter than its size, are not noticed when they are read. That needs a check of the whole volume.
- The order in section 3 is the order in which the driver sends its writes. A disk with a write cache can lose power in between.
- A write far past the end writes the whole gap while the volume is locked.
- `SYS_OPEN` and `SYS_UNLINK` still report `-ENOENT` or the driver's number for a volume that cannot be read; only listing and reading give `-EIO`.
- A destination that a program holds open is still unlinked before the rename (DDR-1213 P2c.3).
- Sectors of 512 bytes only. No directories are created or removed.
- No key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened.

QEMU (TCG) only, not verified on real hardware.
