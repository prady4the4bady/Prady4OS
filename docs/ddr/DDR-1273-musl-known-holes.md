# DDR-1273: holes in the C library that are known by name

Status: built. Results in the pull request. Ref: ADR-023 (musl), DDR-1189 A5 (the shared library), DDR-1272 (the same for the network stack).

## 1. What was found

musl 1.2.5 is in this system twice: as 64 files linked into our own programs, and whole, as `/lib/ld-musl-x86_64.so.1` on the boot volume, for programs that somebody brings along.

Both versions, 1.2.5 and upstream's main line of 2026-12-21, were built for the build machine and the published holes tried on them:

| Hole | 1.2.5 | main line |
|---|---|---|
| CVE-2025-26519, `iconv` from EUC-KR to UTF-8 | 396 of 23,940 two-byte inputs move the output pointer out of its range; what is stored next overwrites other memory | none, the input is refused |
| `glob` with a large `gl_offs` (upstream `6127d56`) | the size wraps round, the program crashes | `GLOB_NOSPACE` |
| `printf` with a width of `INT_MIN` (`3594657`) | undefined, prints without the width | refused, as the standard says |
| `printf("%.*1$m", n)` (`3cab177`) | reads a number that was never set | right |
| `iconv` from GB18030 (`67219f0`, CVE-2026-6042) | wrong characters, and a very slow search for some | right |

`printf` is also in the 64 files. Not tried, because they need gigabytes, a kind of socket that this system does not have, or show nothing from outside: CVE-2026-40200 (`qsort`), CVE-2026-107891 and CVE-2026-162324 (`regcomp`), CVE-2026-162325 (`getifaddrs`), and a store in front of a buffer in `strtold` (`dd85609`).

Release 1.2.6 (2026-03-20) has only the first repair of this table.

## 2. Change

1. **`third_party/musl` goes from `0784374d` (1.2.5) to `35ae119d772ca38e23cb04d03c978b89aa8334f1`**, from the same repository: upstream's main line, 203 changes. Read: the list of all changes, and the repairs above in full. Not read line by line: the other architectures.
2. The list of 64 files becomes 65: `vfprintf.c` uses `scalbn` now.
3. Both libraries are built again when any source file of musl changes, not only its Makefile. An update of the submodule could otherwise leave the old library in place.
4. `smoke-dynlink` counts the library's pages (arm H1) from the file's size instead of the fixed 208. It is the same check: every page must be shared.

No change of what the system trusts: the same repository, pinned by commit as before.

## 3. Gate

- `smoke-dynlink`: `/DYNMAIN.ELF`, a program under the shared library, prints `PRADYOS_DYN_V1` (the two-byte inputs: how many moved the pointer, and that a right one is converted), `V2` (the width), `V3` (`%.*1$m`), `V4` (GB18030) and, last because the old library crashes there, `V5` (`glob`).
- `smoke-user`: `/CMUSL.ELF`, linked with the 65 files, prints `PRADYOS_MUSL_P ok=1` for the width and `%.*1$m`.

Mutants: ML1 the old bounds check in the EUC-KR decoder and the check behind it taken out (V1); ML2 the width check out of `vfprintf` (V2); ML3 the flag for `%m` out (V3); ML4 the size check out of `glob` (V5). Each changes the copy of the sources that `tools/build_musl_so.sh` makes, never the submodule. MO puts the pin back to 1.2.5 and must turn `smoke-dynlink` red on V1 to V5 and `smoke-user` on its line.

## 4. Limits

- The main line is not a release.
- `kernel.bin` grows by 8,192 bytes, because programs in it are linked with the library.
- QEMU (TCG) only, not verified on real hardware.
