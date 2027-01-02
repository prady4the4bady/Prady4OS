# DDR-1274: a scan for secrets that runs, and a list of what is borrowed

Status: built. Results in the pull request. Ref: DDR-854 (the scanner), DDR-1272 and DDR-1273 (known holes). Checklist C9.3, first item.

## 1. What was found

- `tools/ci/secret_scan.sh` (DDR-854) works, but nothing runs it: no gate, no check before a commit. It was last mentioned in 2026-08.
- It knows six shapes. GitHub's other tokens (`ghs_`, `ghu_`, `ghr_`), keys with a dash in them (`sk-...-...`), npm, Google and Slack tokens, and key files (`*.pem`, `id_rsa`, `.env`) pass.
- It leaves out two files, itself and a detector in `aether/`. Neither needs it: a pattern does not match its own text. A real key in one of them would pass.
- No secret was found. Looked at on 2027-01-02: 1,394 files of the tree, and every published commit, 4,465 with those of the pull requests, for the shapes and for key files.
- Nobody had looked up published holes until DDR-1272. What the system borrows was written down in four places, none complete.
- The npm packages of the code-graph tool had seven with known holes. They are not in the system. Repaired on its own (`npm-lock`).

## 2. Change

1. `tools/ci/supply.py` takes the place of `secret_scan.sh`. It reads every tracked and every new, not ignored file, with the longer list of shapes, names no exception, and refuses key files by name.
2. `docs/COMPONENTS.md` lists what comes from others: pin, place, licence, whether it is in the product, and for each published hole what it means here.
3. The same program compares the list with the tree: the pins of the submodules, the checksum of a copied file, every directory in `third_party/`, every package list, every CI action and the build image.
4. It runs as `make smoke-supply` in CI, and as the twelfth check of `tools/ci/hygiene_check.sh`, so before each commit. A scan in CI alone reports a secret after it was published.

Looking up holes needs the network and changes from day to day, so no gate does it. The date in the list says when it was done. It is to be done again before a release.

## 3. Gate

`smoke-supply`, on the host, no emulator. First the program is tried on a small repository that it makes itself, then it reads this one.

- **P1** one planted example of every shape is found, and a file without one is not reported.
- **P2** a secret in a new file that was not added yet is found, one in an ignored file is not.
- **P3** a key file is found by its name.
- **P4** a changed pin, an unlisted directory in `third_party/`, a changed copied file, an unlisted package list, an unlisted CI action and another build image are each reported, and a right list is not.
- **P5** this repository has no secret, no key file, and its list is right.

Mutants: SP1 one shape out of the list (P1), SP2 new files not read (P2), SP3 no look at names (P3), SP4 pins not compared (P4), SP5 checksums not compared (P4), SP6 actions not compared (P4), SP7 the copied font reader changed in this repository (P5).

## 4. Limits

- Shapes find tokens that have one. A password in a sentence is not found.
- The history was searched once by hand. The gate reads the tree.
- The list of holes is written by hand from OSV and NVD. An advisory that names neither the library nor its repository is missed.
