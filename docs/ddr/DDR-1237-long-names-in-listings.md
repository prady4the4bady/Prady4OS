# DDR-1237: long names in directory listings

Status: built. Ref: DDR-742 (`SYS_GETDENTS`), DDR-1218 §15.9 item 9 (ext4 leaves long names out), DDR-1236 (FAT32).

## 1. The defects

`vfs_readdir` writes a name into the caller's buffer, and nothing says how large that buffer has to be.

**1. A long file name overwrites the kernel's stack.** `fs_list` in `kernel/main.c` passes 16 bytes. Every boot lists `/` and `/DOCS` of the volume it runs from, up to 32 entries of each. FAT32 returns names of up to 247 characters, SFS up to 255. From 16 characters on, the name runs past the buffer, and from byte 56 on it runs over the return address of `fs_list`.

- Reproduced on `2b46936f` with a name of 200 characters in `/DOCS`: the boot lists it and then panics with a general protection fault at `RIP=0x746361726168632D`. These eight bytes are the text `-charact` from the file name. **So a name on the boot disk decides where the kernel jumps.**
- The test disk has `/LongFileName.txt`, 16 characters. Its closing zero byte lands in a gap between two variables, on every boot of every gate, so nothing showed.
- PRADYOS itself writes only 8.3 names on FAT32. The name has to come from another system that wrote to the disk.

Two more callers have small buffers: 16 bytes for the root of the SFS test disk, where the kernel has just made all the names itself, and 64 bytes for the work drive, whose names end at 63 characters. Neither can overflow today.

**2. ext4 does not list names of more than 15 characters.** `ext4_readdir` leaves them out, because of that same 16-byte buffer. The files can be opened, but no program sees them in a listing.

**3. ext4 believes the name length of a damaged record.** The listing and the lookup do not check that a name ends inside its record. A record of 12 bytes at the end of a block that claims a name of 15 shows 11 bytes from the memory page behind it. Without the limit of 15, that would become 251 bytes, so it has to be repaired together with defect 2. The writing code checks this already (`e4_dir_at`).

SFS is not affected: the length is one byte, and the record always has room for 255.

## 2. The change

- **L1.** `VFS_NAME_MAX` is 255. The parameter becomes `char name[static VFS_NAME_MAX + 1]`. The compiler then refuses a call with a smaller array (`-Warray-bounds`, an error in this build).
- **L2.** All callers in the kernel pass that size.
- **L3.** `ext4_readdir` and `e4_dir_lookup` accept a record only if it ends inside its block and its name inside the record. Otherwise the rest of that block is skipped, as both do today for a record shorter than 8 bytes. The other blocks are still read.
- **L4.** `ext4_readdir` lists names of every length.
- **L5.** The ext4 boot test lists `/` before it reads `/EXT4.TXT`.

## 3. Gate

Both gates use their own copy of the disk, so no other gate sees the names.

| Gate | Shows |
|---|---|
| `smoke-fs` | `/DOCS` has a file whose name has 200 characters. The boot prints the whole name and the size, and everything after it still passes |
| `smoke-fs-ext4`, long name | the same for 255 characters in the root of the ext4 disk, the longest there is |
| `smoke-fs-ext4`, damaged record | `tools/ci/ext4_badrec.py` ends the root directory with the record from defect 3, whose first four letters are `EVIL`. It does not appear in the listing |

| Mutant | Change | Red on |
|---|---|---|
| LN1 | `fs_list` has 16 bytes again, and `static` is gone so that it compiles | both gates |
| LN2 | ext4 leaves names over 15 out again | `smoke-fs-ext4`, long name |
| LN3 | the check of L3 is only `rec >= 8` again | `smoke-fs-ext4`, damaged record |

On the old driver, both `smoke-fs-ext4` checks fail as well.

## 4. Not gated

- The check in `e4_dir_lookup`. It only compares the bytes and never returns them. A test would have to know what lies in the next page.
- The compiler checks arrays, not pointers. All callers today pass arrays.

## 5. Limits and stop list

- A listing still shows at most 32 entries at boot.
- For programs nothing changes except on ext4: `SYS_GETDENTS` has always had 256 bytes.
- No key, trust root, boot loader, KASLR, workflow or merge setting. No assertion is loosened.

QEMU (TCG) only, not verified on real hardware.

## 6. Amendment 1: a listing line is one write

**The failing run.** `smoke-fs-ext4` in shard 3 of [run 52000132007](https://github.com/prady4the4bady/Prady4OS/actions/runs/52000132007). That run is a mutant of DDR-1223, whose change this gate does not use. The log has the long name, then the line `[user] sys_exit(0) pid=81 ... thread terminating`, then `  0 bytes`.

**The cause.** `fs_list` prints an entry with five console writes. Another task can print between two of them. The gate needs the name and the size on one line, so a correct kernel can turn it red. `smoke-fs` has the same line and the same weakness. Both came with this record (#255).

**The change.** `fs_list` builds the line in one buffer, large enough for the longest name, and writes it once. `kwrite` holds the console lock (`irq_save` in `console.c` takes it) for the whole write. On one CPU, as in both gates, nothing gets in between. On several, no other writer that takes the lock does; `SYS_PUTC` and the io_uring console write do not take it and can still cut in. `kline` is no help here: it holds 256 bytes.

**Not gated.** The split needs another task to print within a few instructions, which no gate can force. LN1 to LN3 still show that both gates see the listing. No assertion changes.
