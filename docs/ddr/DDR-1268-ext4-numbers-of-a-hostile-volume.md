# DDR-1268: ext4 and the numbers of a hostile volume

Status: built (branch `fix-ext4-hostile`). Ref: DDR-1218 (ext4), DDR-1237 (directory records), DDR-1246 (the same for SFS), DDR-1264 (the fuzzer).

## 1. The defects

A volume may come from a stranger, on a USB stick for instance. The host fuzzer (DDR-1264 part 2) gave the ext4 driver damaged volumes, compiled with the address and undefined-behaviour checks of the host compiler. 25,380 inputs gave three defects:

| Where | What the volume says | What happened |
|---|---|---|
| `ext4_mount` | block size `1024 << n` with n = 34 | The shift is undefined. x86 computes `1024 << 2`, so a volume that says something impossible was mounted. |
| `ext4_mount` | size of a group descriptor, any 16-bit number | Not checked. `e4_inode_loc` then reads up to 44 bytes behind its 4 KiB page: memory of somebody else is taken for the place of the inode table. |
| `ext4_readdir`, `e4_dir_lookup` | length of a directory, a 64-bit number | The loop goes over every block the length claims and skips the ones that do not exist. 2^63 bytes keep the processor for years, with interrupts off and without reading the disk once. |

## 2. Change

- Mount refuses n > 2 (more than 4096 B, which was refused before, but after the shift).
- Mount refuses a descriptor size on a 64-bit volume that is not a power of two between 64 and 1024. This is the rule of Linux. A descriptor then never crosses the end of a block.
- A directory that claims more blocks than the disk has is damaged: `-EIO`. All four loops over directories get their number of blocks from one function that checks it.
- A block that a directory claims and does not have is damage too: `-EIO` from listing and lookup. Creating and removing names refused it before. Names found before the hole are still found.

**Limit:** a directory may still map the same block many times, up to the number of blocks of the disk. Listing it takes as long as reading the whole disk. Other programs run meanwhile, because every read sleeps.

## 3. Gate

`smoke-fs-ext4` runs a self-test on its disk, `ext4_selftest_hostile`, only when the boot asks for it (`ext4h`). A device between the driver and the disk changes single bytes on the way, so the disk itself stays good.

| Arm | Changed | Wanted |
|---|---|---|
| X0 | nothing | The volume mounts, a name that is not there is `-1`, the listing ends with `-1`. |
| X1 | block size, n + 32 | refused |
| X2 | descriptor size 0, 32, 72, 2048 | each refused |
| X3 | the root directory claims 8 blocks and has 1 | listing behind the last name is `-EIO` |
| X4 | the same | looking up a name that is not there is `-EIO` |
| X5 | the root directory claims twice the blocks of the disk, and maps them | `-EIO` after at most 4 reads |

| Mutant | Change | Expected red on |
|---|---|---|
| EH1 | n is not checked | X1 |
| EH2 | the descriptor size is not checked | X2 |
| EH3 | listing skips a hole | X3 |
| EH4 | lookup skips a hole | X4 |
| EH5 | the number of blocks is not checked | X5 |
