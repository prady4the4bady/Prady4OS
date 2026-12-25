# DDR-1226: SFS refuses to move a directory into itself

Status: design, before code. Ref: DDR-956 (rename), DDR-1213 P5.1 (links). DDR-1213 P3.3 item 4 recorded that no layer refuses this rename, called the result a directory cycle and left it as a follow-up; it did not say that the directory's owner loses everything in it. This is that follow-up, now reproduced (§1).

## 1. The defect

On an SFS volume, `rename("/D5D", "/D5D/X")` returns 0, and the directory is gone with everything in it. Reproduced in a boot of `5e465f0` with only the new gate arm added (QEMU, local):

```
PRADYOS_VFS_D5S self=0 deep=-2 keep=0 mv=0 .
```

`self` is the result of that rename. After it, `/D5D/F` no longer opens (`keep=0`), and the two later renames find no `/D5D` (`deep=-2`, `mv=0`).

**Mechanism.** `sfs_rename` checks that the destination's parent directory exists. It does not check where that directory is. Here it is the directory being moved. One commit then writes the new name inside it and removes the old name, so no path from the root leads to it any more. The journal does not help: the commit is complete and correct as a set of writes. The blocks stay in use and nothing finds them again.

**Who is affected.** [Certain] PRISM's `mv` passes both paths to `SYS_RENAME` as typed, so `mv docs docs/old` does this on any machine whose root is SFS, which includes an installed one. FAT32 and ext4 are not affected: both refuse to rename a directory at all.

## 2. Change

`sfs_rename` returns `-EINVAL`, as POSIX has it, when the new path goes through the old one. It decides before it writes anything, by comparing the two paths one component at a time (`sfs_inside`).

[Certain] The text is enough here. A directory has exactly one name on SFS: links to directories are refused (DDR-1213 P5.1), names match byte for byte, and SFS gives `.` and `..` no meaning. If any of these changes, the check has to compare inode numbers along the path instead.

Unchanged: renaming a file; renaming a directory onto itself (returns 0); moving a directory to a name that only begins like its own (`/d` to `/dx`).

## 3. Gate

One arm in `smoke-vfs`, on the SFS volume. It makes `/D5D/F` and `/D5D/E/G`, then:

| Field | Shows | Expected |
|---|---|---|
| `self` | `/D5D` to `/D5D/X` | `-22` |
| `deep` | `/D5D` to `/D5D/E/X` | `-22` |
| `keep` | `/D5D/F` still has its own text | `1` |
| `mv` | `/D5D` to `/D5DX` works, and `/D5DX/E/G` opens | `1` |

| Mutant | Change | Red on |
|---|---|---|
| R1 | no check | `self=0` |
| R2 | compares bytes, not whole components | `mv=0` |
| R3 | catches only the directory's direct children | `deep=0` |

**Not gated:** nothing known.

## 4. Limits and stop list

- A volume already damaged this way is not repaired. PRADYOS has no SFS check tool, so the lost blocks stay in use.
- The shell prints only `mv: cannot rename docs`, as for every refusal.
- No format change, key, trust root, boot loader, KASLR, workflow or merge setting. No gate or mutant is loosened: `smoke-vfs` gains one expected line.

QEMU (TCG) only, not verified on real hardware.
