# DDR-1231: the credential vault handles one request at a time

Status: design only. The vault stores secrets, so this waits for the operator (#45 6993979920) and no code is written yet. Ref: DDR-834 (the vault). Found while checking DDR-1229.

## 1. The defect

`SYS_VAULT_PUT` reads the vault file into a table, changes one record and writes the whole table back. `SYS_VAULT_GET` reads the file into a second table and searches that. There is one table of each kind for the whole machine, and no lock (`vault_put` and `vault_get` in `kernel/aether/vault.c`).

Reading and writing the file can sleep on the disk. A second caller can then run on the same table, even with one CPU.

| Two calls at the same moment | What can happen |
|---|---|
| store, store | One credential is lost. Both calls report success. |
| store, store | Both secrets are encrypted with the same nonce. SFS does not overwrite in place, so both versions of the file can be on the disk. Whoever has the disk then learns the XOR of the two secrets. |
| read, read | A credential that exists is reported missing (`-ENOENT`), or tampered with (`-EACCES`, with a false entry in the audit log). |
| read, first store | The read fails with `-EIO`: the file exists but is still empty. |

This comes from reading the code. I have not reproduced it.

**Nobody is affected today.** Only a process with the sovereign right may call the vault, children and new threads do not inherit that right, and no program of an installed system uses the vault. Its test does. It starts to matter with the first real user, such as the keyring of C3.3 or the cloud bridge.

## 2. Change

1. One sleeping lock around each whole operation: load, change and store in `vault_put`; load, search and decrypt in `vault_get`.
2. One table instead of two, which saves 9,728 bytes of memory.

The key, the nonce generator, the file format and who may call stay as they are. The vault lock is taken before the mount lock that the file calls take, and nothing calls the vault while it holds a mount lock.

A table of its own for each call would not be enough: two stores would still each write back a table without the other's credential.

## 3. Gate

One more line in `smoke-vault`. The kernel starts the test program twice more with the sovereign right. Both store eight credentials under names of their own, at the same moment, and read back their earlier ones in between. Afterwards one of them reads all 16.

| Field | Shows | Expected |
|---|---|---|
| `kept` | credentials that are there afterwards, with the right contents | `16` |
| `odd` | reads in between that returned anything but the right secret | `0` |

| Mutant | Change | Red on |
|---|---|---|
| VL1 | `vault_put` does not take the lock | `kept` |
| VL2 | `vault_get` does not take the lock | `odd` |

The line must be red on the unfixed kernel first. If the gap is too short to hit, the test has to widen it, as DDR-1229's did.

**Not gated:** the repeated nonce. It would only show in old versions of the file. The same lock prevents it.

## 4. What this does not change

The vault's key is derived from 32 fixed bytes in the kernel image (`docs/BUILD_TRACKER.md`, "THE BLOCKER IS KEY CUSTODY"). Whoever has the image can decrypt the vault. That belongs to C3.3.

## 5. Question for the operator

May I build this? It changes no key, format or trust root. It is on the stop list only because it touches the code that stores secrets.
