# DDR-1277: changing a file's length on ext4

Status: built (branch `fix-file-length`). Ref: DDR-1218 (ext4 writing), DDR-1267 (long system calls), DDR-1264 (the fuzzer).

## 1. The defects

The long host search of the ext4 driver (DDR-1264 part 4, seed 5002) reported `ext4_truncate` as running beyond its time, on a volume without any damage. Reading the code around it gave two more defects. `ftruncate`, `unlink` and the last `close` run with interrupts off and hold the lock of the volume.

| # | Where | What happened | Measured, one processor, QEMU |
|---|---|---|---|
| 1 | `e4_grow_write` | It looked up every new block, to see that none is mapped yet, before it asked whether the disk has room for them. The limit before that is 11 million blocks. | `ftruncate` to 40 GB on a 256 MB disk: refused after 1.1 s and 3.2 s (two boots) |
| 2 | `e4_grow_write`, `e4_trim` | Each block that is allocated or freed computes the checksum of its group's bitmap again, 4 KiB each time. Nothing in these loops reads the disk, so nobody else runs. | 32 MiB: growing 316 ms, shortening 243 to 310 ms, the last close of a deleted file 316 ms |
| 3 | `e4_grow_write` | Only the blocks up to the new size were looked up. A file may have blocks further behind its size. The new block was then put behind them in the list, which must ascend. | `e2fsck`: "Inode 13 has out of order extents" |

Who can do it: on `dev/phase1` a path below `/ext4` resolves only for a sovereign process (DDR-1213 P4.5). With the accounts (DDR-1222) every program that may write there can. Defect 3 needs a volume with such a file, as another system makes it when it reserves space and writes only later parts, or as somebody prepares it.

`read` was measured too, 32 MiB twice: 17 ms. It needs nothing.

## 2. Change

- `e4_grow_write` looks at the extents, at most 340, and not at the blocks. A file with an extent that ends behind its size is not grown: `-EFBIG`, as before for a block up to the new size. This repairs 1 and 3. The question whether the disk has room comes right after it.
- The loop that allocates calls `sched_breathe` (DDR-1267) before each block: after 10 ms the others get their turn. A process that is killed meanwhile stops, and the transaction is dropped. It stops only when nothing is written (`len` is 0), because a write may be the kernel's own copy of data the program wrote earlier, which must not get lost with the program.
- `e4_trim` calls it before each block too and goes on when the process is killed: the last close of a deleted file also runs while a killed process ends, and its blocks must be freed.

The lock of the volume sleeps (`struct kmutex`), and these functions already sleep with it while they read the disk, so giving way adds no new state for others to see. Kernel threads are not affected: `sched_breathe` does nothing for them.

**Limits:**
- The calls are as long as before, only the others run meanwhile. Who needs the same volume still waits.
- The checksum of the bitmap is still computed per block.
- The loop that writes the new blocks sleeps for each of them on a disk that works with interrupts. AHCI is polled (DDR-1241 repairs NVMe).
- A killed process that shortens a file finishes it.

## 3. Gate

`smoke-longcall` gets five arms and a disk of its own, 256 MiB, with the file `PAST.BIN`: one block long, and mapped at block 10 too. The program is sovereign, so that `/ext4` resolves. Before the repair all five were red. With it, on one processor: L13 29 ms, L14 32 ms, L15 30 ms, L16 2 ms, L17 refused, and `e2fsck` finds no extents out of order.

| Arm | What | Wanted |
|---|---|---|
| L13 | grow a file to 32 MiB | the longest time without a turn for the others is below 50 ms |
| L14 | shorten it to 4 KiB | the same |
| L15 | last close after `unlink` | the same |
| L16 | grow a file to 40 GB | refused in less than 300 ms |
| L17 | grow `PAST.BIN` to two blocks | refused |

| Mutant | Change | Expected red on |
|---|---|---|
| FL1 | no `sched_breathe` while allocating | L13 |
| FL2 | none while freeing | L14, L15 |
| FL3 | the lookup of every block is back, before the question for room | L16 |
| FL4 | the extents are not looked at | L17 |

**Not gated:** that a killed process stops growing a file, and that it does not stop while data is written.
