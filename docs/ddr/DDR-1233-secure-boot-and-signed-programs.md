# DDR-1233: Secure Boot and signed programs

Status: design only. Every part needs a key, a boot loader change or a change of rights, so it waits for the operator (#45 6993979920, 7600369636). No code is written. Ref: checklist C3.3; DDR-886 and DDR-1143 (UEFI loader, installer); DDR-1144 to DDR-1146 (disk encryption, TPM, recovery key); DDR-1215 (probe pack pins).

## 1. What is checked today

| Step | Checked? |
|---|---|
| The firmware starts our loader | No. The loader is unsigned, so Secure Boot has to be turned off. |
| The loader starts the kernel | No. `KERNEL.BIN` is an ordinary file on the unencrypted boot partition. |
| The kernel starts a program from its own image or from the probe pack | Yes, as far as the kernel itself can be trusted. The pack is pinned by SHA-256. |
| A program starts another one from a disk (`execve`), or loads a library | No |
| Updates | There is no update mechanism yet (C5.1). |

Whoever can write to the disk can replace the kernel or a program, and nothing notices.

In October Secure Boot was decided to be unsupported in V1 (operator plan, Oct 3). The scope addendum of Oct 16 (#45 6201467383, 6201619419) put secure boot and code signing back into V1. Question 2 below asks which of the two holds.

## 2. Measured

Five boots of Ubuntu's firmware for virtual machines with Secure Boot on (`ovmf` 2024.02-2ubuntu0.10, QEMU 8.2.2). The firmware package ships a test certificate, already enrolled, together with its private key, which is public. I signed throwaway copies with it. Nothing of this was committed, and no key was created.

| Boot | Loader's file | Kernel | Result |
|---|---|---|---|
| A | unsigned | `KERNEL.BIN` | refused: `Access Denied` |
| B | signed | `KERNEL.BIN` | boots |
| C | signed | `KERNEL.BIN` with two bytes changed (the letter O of the boot banner) | **boots**, and prints the altered banner |
| D | signed, with the kernel inside it | no `KERNEL.BIN` on the partition | boots |
| E | as D, the same two bytes changed after signing | none | refused: `Access Denied` |

So the test setup really enforces signatures (A, E), and **signing the loader alone protects nothing** (C). The kernel has to be covered as well.

## 3. Design

### 3.1 One signed boot file (P1)

The kernel becomes part of the loader's own file, as in boot D. The firmware then checks both with one signature.

- To start the kernel, our loader needs no signature code and no file. It copies the kernel from its own image to the usual address.
- Loader and kernel cannot get out of step, and an update replaces one file.
- `KERNEL.BIN` disappears from the boot partition. If a file of that name is there, it is ignored.
- The unsigned file stays the same for the same source. The signature is added afterwards.
- It also helps the TPM design (DDR-1145 section 3). The firmware measures the file it starts, so with one file that measurement covers the kernel. This is what the UEFI and TCG specifications describe; I have not measured it.

Two things need care:

1. **The installer.** Today the kernel image contains the loader, and the installer writes that copy. The loader cannot also contain the kernel. So the loader leaves the kernel image, and the installer gets the signed file from memory. The image that the firmware loaded cannot serve for that, because the signature is not part of it. So the UEFI loader also reads its own file from the boot partition, with the code that reads `KERNEL.BIN` today, and keeps it where it now keeps a copy of the kernel. It compares the kernel in the file with the one it is about to start. If the file cannot be read, or differs, it keeps no copy, and the installer refuses, as it does today without a kernel copy. A bad copy could not weaken anything: the firmware checks the installed file at the next start. In the BIOS image the loader's code and the signature, about 9 KB, follow the kernel, so that an install started from a BIOS boot can write the same signed file.
2. **The kernel says what it knows.** The loader passes on whether the firmware had Secure Boot on. The boot log prints `[sb] on`, `[sb] off` or `[sb] none` (BIOS).

I looked at two alternatives. The loader could contain the kernel's hash, or a public key and the code to check a separate signature file. Both put more code into the loader, and both keep two files that have to match.

### 3.2 Keys

| Key | Signs | Checked by | Kind |
|---|---|---|---|
| Boot key | the boot file | the firmware | RSA-2048, the kind UEFI firmware checks |
| Release key | the list of programs, later updates | the kernel | Ed25519 and ML-DSA-44, both have to match; both are in the tree with known-answer tests |

- **No private key is ever in the repository or in CI, and I never see one.** The repository holds the public halves only.
- CI signs with test keys: the firmware package's own for the boot file, a published one for the list. A build with the test key says `[sign] TEST KEY` at boot, and the release gate (C10.1) refuses such a build.
- **Changing the release key** takes one update with three signatures, each checked by someone else:

  | Signed with | What | Checked by |
  |---|---|---|
  | old release key | the whole update | the running kernel, before it installs anything |
  | boot key | the new boot file in it | the firmware, at the next start |
  | new release key | the new list in it | the new kernel, which holds the new public half |

  The boot key alone does not show that the owner of the old release key agreed. So the running kernel has to check the update.
- **If the release key is lost,** installed systems accept no update any more. A new release can still be installed from a medium. **If the boot key is lost,** no new boot file starts with Secure Boot on until the owner enrols a new certificate. That is why question 3 asks for two copies of both.
- Nothing here can call back a stolen key. The owner of a machine has to remove the certificate in the firmware settings.

### 3.3 Signed programs (P2)

- A program is identified by the root of a SHA-256 tree over its 4 KiB pages. The same identifier can name packages in C5.1.
- The release has one list: path, size, identifier and page hashes (32 bytes per page) of every program and library, a version number, and the two signatures. With the page hashes, one page can be checked alone.
- `execve`, and the kernel when it starts a program from the disk at boot, read the whole file and then build the program from that same buffer. The check goes between the two.
- The interpreter and the libraries are read page by page, in four places: the shared-page cache (`tc_page`), and three that copy a page when the cache does not have it, because the page is partial, the file is larger than 1 MiB or a read failed: `load_page` for the interpreter, `mmap`, and `mmap` over an existing area (`fixed_replace`). All four check a page after reading it and before mapping it. The unit is always a whole 4 KiB page of the file, the last one filled up with zeros, even if only a part of it is mapped. Data pages are checked as well, because a changed address table is as bad as changed code.
- A process with the sovereign right, or an agent, can map code only from listed files, and a process that has mapped an unlisted library can become neither. Otherwise a listed program could be made to load an unlisted library, which would then have its rights. This belongs to answer a) of question 4.
- A file that is listed and matches runs as today. A listed file that does not match is treated like an unlisted one, and the audit log names it.
- **What an unlisted program may do is question 4.** I recommend: it runs, but it can never hold the sovereign right or act as an agent, even if the program that starts it does. Refusing every unlisted program would stop people from running their own.

### 3.4 Updates

The format is part of this record: one package, signed with the release key that the running system knows. It holds a new boot file and a new list with a higher version number, each with its own signature (3.2). The mechanism (two slots, switching over, going back) is C5.1. The kernel refuses a list older than the one it was built with.

## 4. Gates

### `smoke-secureboot` (P1)

| Arm | Boot | Expected |
|---|---|---|
| S1 | unsigned file | the firmware refuses it, our loader prints nothing |
| S2 | signed file | boots, `[sb] on` |
| S3 | signed file, one kernel byte changed | refused |
| S4 | signed file, and an altered `KERNEL.BIN` beside it | boots the good kernel |
| S5 | a disk written by our installer | boots with Secure Boot on; its boot file equals the one on the ISO |

S1 and S3 test the firmware, not our code. They show that the setup enforces signatures, without which S2 would mean nothing. `smoke-uefi` also requires `[sb] off`, and the BIOS gate `[sb] none`.

| Mutant | Change | Red on |
|---|---|---|
| SB1 | the loader uses `KERNEL.BIN` if there is one | S4 |
| SB2 | the kernel always reports `on` | `smoke-uefi` |
| SB3 | the installer leaves out the signature | S5 |
| SB4 | the build skips the signature | S2 |

### `smoke-signedbin` (P2)

| Arm | What happens | Expected (with the recommended answer to question 4) |
|---|---|---|
| G1 | a listed program is started by a sovereign one | runs and keeps the right |
| G2 | the same file with one byte changed | runs without the right, audit entry |
| G3 | an unlisted program | runs without the right |
| G4 | a listed library with one changed page: once a page from the shared cache, once one that is copied | the mapping fails when that page is read |
| G5 | a list with a bad signature: each of the two in turn | the list is ignored |
| G6 | a list older than the kernel's | the list is ignored |
| G7 | a sovereign program maps code from an unlisted library | refused |

Mutants: skip the comparison (G2), keep the right for unlisted files (G3), check only the first page (G4), check only pages from the cache (G4), check only one of the two signatures (G5, one mutant each), ignore the version number (G6), let any program load any library (G7).

## 5. What this does not protect

- **BIOS boots.** Nothing checks the first sector, so there is no chain to build on. The boot log says `[sb] none`.
- **Someone who can change the firmware settings.** They can turn Secure Boot off or enrol their own key. The TPM then no longer unlocks the disk by itself, because its measurements changed (DDR-1144, DDR-1145). But a replaced kernel can still show a false passphrase prompt and keep what the user types. DDR-1145 names that gap in its section 6, point 6, and does not close it.
- A bug in the running kernel, or in a signed program.
- Data and settings. Only programs and libraries are listed.
- Going back to an older release that was signed properly. Its own list matches its own kernel. Preventing that needs a counter in the TPM.
- Nothing here is verified on real hardware. How a real machine lets its owner enrol a certificate differs by maker, and I have not checked any.

## 6. Questions for the operator

1. **May I change the boot files as in 3.1?** It changes both boot paths and the installer. `sbsigntool` also has to be added to the package list in `.github/workflows/ci.yml` for the gate. *Recommended: yes.*
2. **Which certificate should the firmware trust?**
   - a) Our own. The owner of the machine enrols it once in the firmware settings, or leaves Secure Boot off. *Recommended for V1: it needs nobody else.*
   - b) Microsoft's, through a signed first-stage loader. Works without enrolling, but it is an application by a legal entity with an outside review. It can follow later without changing 3.1.
   - c) None: Secure Boot stays unsupported in V1, as decided on Oct 3. Then I build 3.3 only. Under a genuine kernel a changed program is then treated as question 4 decides, but only the TPM's measurement (DDR-1145) would notice a changed kernel.
3. **Will you create the two private keys yourself, offline?** I would write the exact commands and the signing script; you run them on your own machine, keep two copies apart from each other, and send me the public halves. *Recommended: yes. Until then everything is built and tested with the test keys.*
4. **What may an unlisted program do?** a) Run without the sovereign right and never as an agent (*recommended*), b) not run at all, c) run as today, with a line in the audit log.
5. **Does your approval of Sept 26 for the disk encryption, the recovery key and the TPM (DDR-1144, DDR-1146, DDR-1145) still stand?** They create keys on the user's machine, and your later rule tells me to stop at that. `swtpm` would also go into the package list of `ci.yml`. *Recommended: yes, in the approved order.*
