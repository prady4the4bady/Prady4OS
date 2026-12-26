# DDR-1224: boot never writes to a disk PRADYOS does not own

Status: design, before code. Ref: DDR-931 and DDR-938 (accepted August, never implemented; this replaces their switch), DDR-971/972 (RAM disks for the ISO), DDR-1143 (install), DDR-1223, #45 7983079366. No failing artefact: found by reading the mount code.

## 1. The defect

[Certain] from the code at `71fa370`. On every boot, whatever the disks hold:

| Write | Where | Runs when |
|---|---|---|
| A pattern to sector 4095 of disk 0 | `blk_test_thread` | there is any disk |
| `sfs_format` of disk 2, then destructive tests, then a second format | `fs_test_thread` | there are three disks or more |
| Patterns to LBAs 100 to 139 of the NVMe disk | `nvme_selftest`, in the PCI scan | there is an NVMe disk with 512-byte LBAs |
| `/KOUT.TXT`, `/TMP.TXT` on the first disk that mounts | `fs_write_test` | any disk mounts |

SATA and NVMe disks register like the virtio test disks, so a real machine is affected.

`init`, PRISM and the AETHER daemon are started **inside** the block that formats disk 2. DDR-931's plan (skip the block unless a test asks) would leave a machine with no user space. The self-tests need a scratch volume; it must not be somebody's disk.

## 2. Change

**The marker.** `boot_test.sh` and the other runners that attach test disks pass one more fw_cfg file, `opt/org.pradyos/testdisks`, holding `1`. The kernel reads it with the probe list; `testdisks()` is true only when the file is exactly the one byte `1`. Any other content, `0` included, counts as no marker: the first version looked at the file's name only, so `string=0` would have allowed the writes (found by CodeRabbit on #242). fw_cfg exists only under QEMU, so on real hardware it is false. The marker says: every attached disk is a test fixture and may be overwritten.

**With the marker:** same disks, same order, same lines, with one exception: a single disk whose first sector is zero is no longer mounted, because the blank row below limits the root scan to the RAM disk whether or not the marker is there (found by CodeRabbit on #242). No checked-in runner attaches such a disk alone with the marker.

**Without it**, the disk shapes become:

| Disks found | Root | Scratch (`/sfs`) |
|---|---|---|
| none | RAM disk (as today) | RAM disk (as today) |
| one, blank | RAM disk (as today) | RAM disk (as today) |
| one, a PRADYOS installation | its P2 (as today) | RAM disk (as today) |
| **anything else** | **a new RAM disk, SFS** | **a new RAM disk** |

- In the last row no attached disk is mounted: `/fat`, `/ext4` and `/persist` stay unbound. The disks stay registered, so `SYS_DISK_LIST` and the installer still see them. Mounting alone can write (an ext4 journal replay).
- The two RAM disks register after the real disks, so "root" and "scratch" become variables; the literal disk numbers 2 and 3 are used only with the marker.
- `blk_test_thread` keeps both reads (sector 0 and the scratch sector 4095) and skips its write. The bytes read back are not compared, because nothing wrote them; the line says whether the read worked. On a disk smaller than 2 MiB it reports a failed read, as today.
- **The NVMe driver writes too** (found by CodeRabbit on #242; missing from the first version of this record). `nvme_init` ends in a self-test that writes LBAs 100 to 139 of namespace 1, during the PCI scan, before any root is chosen. Without the marker it now does one read of the same sectors instead; its flush and interrupt checks stay. The marker is read before the scan.
- Every other boot-time writer was checked by reading each caller of `write`, `blk_write` and the drivers' own submit paths: the virtio late test and the AHCI driver only read or flush; the partition test uses its own RAM disk; the slot test and the installer run only on request.
- **"Blank" is weaker than it sounds.** `disk_root_select` calls a single disk blank when its first sector is zero. An ext4 filesystem made on a whole disk has a zero first sector. Today the root scan then reaches that disk first and mounts it as `/`. In the blank row the scan is therefore limited to the RAM disk too, so a disk wrongly called blank is still neither mounted nor written.
- If the page for reading sector 0 cannot be allocated, the disk is treated as not ours.
- **`smoke-install`'s negative arm changes meaning, not strength.** It boots a foreign disk and waited for `[fs] no mountable filesystem found`, which such a boot no longer prints: it now has a RAM root. It waits for `PRISM_READY` instead, keeps its three forbidden lines, and also requires the RAM root line. The new line must not start with `[root] disk`, which that arm forbids.
- `fs_write_test` needs no switch: in the last row its root is the RAM disk. On an installed volume, which is PRADYOS's own, it stays as it is.

This also makes the live ISO usable on a machine with one non-blank disk: today it finds no mountable filesystem and stops before `init`.

## 3. Gate: `smoke-ownerdisk` (new)

Boot the ISO without the marker, with four disks: 0 a 4 MiB disk with a partition table and a known pattern in every other sector, 1 a FAT32 image, 2 an `mkfs_sfs` image, and an NVMe disk full of a known pattern. Hash all of them before and after.

| Arm | Check |
|---|---|
| U1 | the sha256 of each of the four images is unchanged |
| U2 | `[root] RAM root, disks not ours: blk=4 scratch blk=5 .`, `[blk] scratch read OK, write skipped: no test disks`, and `[nvme] read OK, write test skipped: no test disks` |
| U3 | user space comes up on the RAM root: the lines `smoke-iso-userspace` already requires |
| U4 | second boot, one disk: a whole-disk ext4 image with a zero first sector. Its sha256 is unchanged, the root is the RAM disk, and user space comes up |
| U5 | third boot, one disk with a partition table and a known pattern, and the marker passed as `0`. Its sha256 is unchanged, the root is the RAM disk, and user space comes up |

**Vacuity.** On the tree before this change disk 0's sector 4095 is overwritten, disk 1 gains `KOUT.TXT`, disk 2 is reformatted and the NVMe disk's LBAs 100 to 139 are overwritten, so U1 fails four times. U1 passes for free if the kernel never reached the disk code, so U3 must pass in the same boot; U4 carries its own user-space check. U4 also needs an image the kernel would mount and write: the one `smoke-fs-ext4w` writes to, whose first sector the gate checks is zero. U5 fails on a kernel that checks the name only: it overwrites that disk's sector 4095. The disks must be large enough to hold sector 4095, and disk 1 must be one the kernel would mount: the same image mounts in `smoke-fs`.

## 4. Mutants

| Mutant | Change | Target |
|---|---|---|
| UD1 | the sector-4095 write ignores the marker | U1, disk 0 |
| UD2 | the root scan runs without the marker | U1, disk 1 |
| UD3 | scratch is disk 2 without the marker | U1, disk 2 |
| UD4 | the blank row does not limit the root scan | U4 |
| UD5 | the NVMe write self-test ignores the marker | U1, the NVMe disk |
| UD6 | the marker's content is not checked | U5 |

## 5. Not gated, and open

- Checked by hand on the merged code (local QEMU, no gate): six attached disks boot to PRISM; seven and eight stop before user space; no disk changed in any of the three.
- With seven or more attached disks the registry (8 entries) has no room for both RAM disks: boot writes to no attached disk, but stops before user space.
- A machine whose installed PRADYOS disk is not the only disk boots to the RAM root, not to the installation. Today it does not find its root either (`disk_root_select` needs exactly one disk). Recorded, not fixed here.
- Real hardware, and AHCI disks: the gate uses virtio and NVMe. The AHCI driver has no write of its own; an AHCI disk is mounted or formatted only through the paths the gate covers.
- Swap is written only on an explicit request, to a type 0x82 partition; the installer writes only after its confirmation string. Neither changes.
- `vfs_mount` refusing a disk that is already mounted (DDR-1223 §2).

## 6. Stop-list check

No key, trust root, boot loader, KASLR, workflow, branch-protection or merge-setting change. No gate is loosened: existing gates get the marker, which keeps their boots as they are, and one gate is added. No on-disk format change, no system call.

QEMU (TCG) only, not verified on real hardware.
