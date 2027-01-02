# What this system takes from others

`make smoke-supply` checks this list against the tree (DDR-1274): a changed pin, a new library, a new package list or a new CI action without an entry here turns it red. The second table says what is known about holes in them. It is only as good as the day in the last column.

## Components

| Component | Pin | Where | In the product | Licence | Holes looked up |
|---|---|---|---|---|---|
| lwIP, main line after 2.2.1 | `af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75` | `third_party/lwip` | yes, in the kernel | BSD 3-clause | 2027-01-02 |
| musl, main line after 1.2.6 | `35ae119d772ca38e23cb04d03c978b89aa8334f1` | `third_party/musl` | yes, in the programs and as a shared library | MIT, parts BSD | 2027-01-02 |
| stb_truetype 1.26 | `sha256:ecd30b05e0dd4fea3a13c26810dd9e1992dc379049482c393d5a19e6b5090aab` | `tools/fontgen/stb_truetype.h` | no, it drew `user/inter_font.h` once | public domain or MIT | 2027-01-02 |
| Inter, as drawn pixels | in the tree | `user/inter_font.h` | yes, as pictures of letters | SIL OFL 1.1 | not code |
| npm packages of the code-graph tool | lock file | `tools/graph_mcp/package.json`, `tools/graph_mcp/package-lock.json` | no | MIT, ISC, BSD | by Dependabot |
| Rust toolchain check, no packages | none | `tests/toolchain/hello_rs/Cargo.toml` | no | ours | none to look up |
| Ubuntu packages for building and testing (clang, nasm, QEMU and others) | `ubuntu:24.04` | `Dockerfile` | no | various | by Ubuntu |
| CI actions | `actions/checkout@v5`, `actions/checkout@v7`, `actions/download-artifact@v8`, `actions/setup-python@v7`, `actions/upload-artifact@v7` | `.github/workflows` | no | MIT | by Dependabot |

## Known holes

Sources: OSV and NVD, and each library's own list of changes. "Repaired" means that the pin contains the repair.

| Hole | Component | Here | Why |
|---|---|---|---|
| CVE-2026-147166 | lwIP | repaired | window of a connection, DDR-1272 H1, H2 |
| CVE-2026-133944 | lwIP | repaired by our patch | answer to another question, DDR-1272 H4 |
| CVE-2026-147165 | lwIP | not built | address conflict detection is off |
| CVE-2026-113783, CVE-2026-45160 | lwIP | not ours | Espressif's changes |
| CVE-2026-74222 | lwIP | not ours | U-Boot's wget |
| CVE-2026-125413 | lwIP | not ours | Mynewt's socket layer |
| CVE-2024-7490 | lwIP | not ours | Microchip's DHCP server |
| CVE-2026-112062 | lwIP | not built | mDNS |
| CVE-2026-119053, CVE-2026-8836 | lwIP | not built | SNMP |
| CVE-2026-148995, CVE-2026-87121 | lwIP | not built | MQTT |
| CVE-2026-15340 | lwIP | not built | SMTP |
| CVE-2026-91018, CVE-2020-22284 | lwIP | not built | 6LoWPAN |
| CVE-2020-22283 | lwIP | repaired | older than the pin; IPv6 is not built on this branch |
| CVE-2014-4883 | lwIP | repaired | older than the pin; the numbers of questions come from a secret of each start, DDR-1275 |
| CVE-2025-26519 | musl | repaired | `iconv` EUC-KR, DDR-1273 V1 |
| CVE-2026-6042 | musl | repaired | `iconv` GB18030, DDR-1273 V4 |
| CVE-2026-40200 | musl | repaired | `qsort` of very large arrays |
| CVE-2026-107891, CVE-2026-162324 | musl | repaired | `regcomp` |
| CVE-2026-162325 | musl | repaired | netlink, which this kernel does not have |
| CVE-2020-28928, CVE-2019-14697, CVE-2017-15650, CVE-2016-8859, CVE-2015-1817, CVE-2014-3484, CVE-2012-2114 | musl | repaired | older than the pin |
| CVE-2022-25514, CVE-2022-25515, CVE-2022-25516, CVE-2026-5314, CVE-2026-5315, CVE-2026-18497 | stb_truetype | open | needs a hostile font file; it read one known file by hand and is never run in a build |
| CVE-2020-6617 to CVE-2020-6623 | stb_truetype | repaired | older than the pin |
