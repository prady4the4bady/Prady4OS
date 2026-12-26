# DDR-1247: Printing

Status: code written, gate green locally, mutants not run yet. Checklist: C4.5, "printing". Branch `c45-print`, on top of DDR-1245 P3.

## 1. What is needed and what exists

- [Certain] There is no printing of any kind in the tree.
- **IPP Everywhere** (PWG 5100.14, built on IPP, RFC 8010 and 8011) lets a system print without a driver per printer model. The printer says what paper and resolution it has; the system sends finished pages as PWG raster (PWG 5102.4) over HTTP. Printers sold as "AirPrint" or "IPP Everywhere" speak it.
- USB printers would need another class driver. QEMU has no USB printer to test one with, so P1 is network printing only.

## 2. Who may do what

This is the part that decides the shape.

1. [Certain] Opening a connection needs `CAP_NET` plus a line in the allowlist, or sovereignty (`net_connect`, `kernel/syscall/sys_socket.c`). A program started from a shell has neither: `sched_create_state` clears both flags and `fork` does not copy them.
2. Giving every program the network so that it can print would change the permission model. That is on the operator's stop list, and a bad idea anyway.
3. **So one small service prints**, `PRINTD`, with `CAP_NET` and without sovereignty, exactly as an agent has it. All present checks stay in front of it: privacy mode, namespaces, the allowlist, the firewall, the audit record.
4. **The allowlist decides which printer can be reached**, not the printer's own setting. The operator adds `net=<address>:631` to `/etc/aether/config`, as for any other host. A printer that is configured but not allowed is refused, and the service says so.
5. The service is part of the kernel image, as `AETHERD` is. A program that gets the network must not come from a file on a disk that nobody checks.
6. **Jobs come through a folder**, `/SPOOL` on the system volume. That volume is the only one an ordinary program can reach (DDR-1213 P4.5), and on it only root may create or change files (DDR-1222 A1 item 14). So today only root can print. Nothing is widened.

## 3. The parts

| Part | What it does |
|---|---|
| `print <file>` in PRISM | copies the file to `/SPOOL/Pnnnnn.TMP`, then renames it to `Pnnnnn.JOB`, so the service never sees half a file |
| `user/printd.c` | the service: waits for jobs, talks to the printer, removes a job when the printer has finished it |
| `user/ipp.h` | everything that needs no system call: requests, the HTTP and IPP answers, paper names, drawing text as raster. Compiled on the host too, for the test in section 6 |
| `user/print_font.h` | the letters as pictures, one bit per dot, made by `tools/fontgen/gen_print.c` from JetBrains Mono (SIL OFL 1.1) |
| `kernel/main.c` | starts the service, with `CAP_NET`, only if `/PRINTER.CFG` exists. Without it nothing changes on any boot |

`/PRINTER.CFG` has one line, `printer=ipp://<address>[:port]/<path>`. The address is IPv4 or `[IPv6]`; the port is 631 if not given. Names are not looked up: the allowlist is by address.

## 4. One job

1. **Ask the printer** (`Get-Printer-Attributes`): document formats, raster types, resolutions, the default paper, whether it accepts jobs.
2. **Decide what the file is** by its first bytes, never by its name: `RaS2` is PWG raster, `FF D8 FF` JPEG, `%PDF-` PDF. Those are sent as they are, if the printer lists the format. Otherwise the file is text if it has no zero byte in its first 4096. Anything else is refused.
3. **Text becomes pages.** 80 letters per line and 6 lines per inch on the printer's default paper, with half an inch of margin. Long lines wrap, a tab goes to the next multiple of 8, a form feed starts a page. A letter outside ASCII is drawn as an empty box, one per letter, not one per byte. On narrow paper there are fewer letters per line.
   - The letters are drawn for 300 dpi and enlarged by whole numbers for 600 and 1200. A printer with none of the three is refused.
   - Raster type `sgray_8`, which every IPP Everywhere printer must take, or `srgb_8`.
   - The pages are drawn twice: once only to count the bytes, for `Content-Length`, once to send. Nothing is stored, so a long document needs no memory and no disk.
4. **`Create-Job`, then `Send-Document`**, not `Print-Job`: the job has a number before the document is sent. If the connection breaks in the middle, the service cancels that job and starts again. With `Print-Job` it could not know whether the paper will come out twice.
5. **Wait for the end** (`Get-Job-Attributes` every 2 s) and report every change of state, with the printer's reason (`media-empty` and so on).
6. The file goes away when the printer reports the job as completed. A job that can never print is renamed to `.BAD` with the reason on the console; the next one follows. A printer that is off, busy or not reachable is no reason to give a job up: the service tries again every 5 s.
7. Jobs print in the order of their names.

**Nothing from the printer is trusted.** Every length in an answer is checked against what was received. Answers are at most 64 KiB, and a connection without progress for 60 s is closed. The answer can only choose between the cases above.

**The kernel's two "not now" answers:** `SYS_SOCK_WRITE` gives 0 while its buffer is full, and `-EIO` when lwIP has no room for another segment. Both mean wait; a broken connection gives `-EBADF`.

## 5. Console lines

`PRADYOS_PRINT <job> <word> ...` with the words `sent pages=<n> bytes=<n>`, `state=<n> <reason>`, `done`, `bad: <why>`, `wait: <why>`, each only when it changes.

## 6. Gate `smoke-print`

`tools/ci/printcheck.py` is a small IPP printer of its own on the host, behind QEMU's user network. It keeps every request, decodes the raster itself and compares each page dot by dot with a page it draws from the same letters. It can misbehave on request.

| Arm | Checks |
|---|---|
| P1 | a text file with tabs, a long line, a form feed and letters outside ASCII: right number of pages, every dot right, A4 at 300 dpi, `sgray_8` |
| P2 | the same file, a printer with Letter paper, 600 dpi and only `srgb_8` |
| P3 | a JPEG arrives byte for byte as `image/jpeg` |
| P4 | a PDF for a printer that does not list PDF, and a file with zero bytes: `.BAD`, nothing sent, the next job prints |
| P5 | nobody listens at first: the job waits and then prints once |
| P6 | the connection breaks in the middle of the document: that job is cancelled, the next try is complete, exactly one job is printed |
| P7 | answers in one-byte pieces, `100 Continue` first, chunked body: understood |
| P8 | an answer with wrong lengths: the service lives, says `wait`, and prints when the printer is sane again |
| P9 | out of paper: the reason is reported, the file stays until the printer has finished |
| P10 | three jobs print in order, and `/SPOOL` is empty afterwards |
| P11 | second boot, the printer is not on the allowlist: the service says so and no connection reaches the host |
| P12 | host: `ipp.h` under the address and undefined-behaviour sanitizers, with every prefix of good answers and 200,000 damaged ones |

Mutants, each on its own arm:

| Mutant | Change | Red |
|---|---|---|
| PT1 | a tab goes 8 further, not to a multiple of 8 | P1 |
| PT2 | the raster's run counts are one too long | P1 |
| PT3 | always A4 | P2 |
| PT4 | 600 dpi without enlarging the letters | P2 |
| PT5 | the format is always `image/pwg-raster` | P3 |
| PT6 | the printer's list of formats is not asked | P4 |
| PT7 | a refused connection makes a job `.BAD` | P5 |
| PT8 | no `Cancel-Job` after a break | P6 |
| PT9 | a chunked body is read as plain | P7 |
| PT10 | a value's length is not checked against the end | P12 |
| PT11 | the file is removed when the printer accepts the job, not when it is done | P9 |
| PT12 | newest job first | P10 |
| PT13 | the service is started sovereign | P11 |

Not gated: `-EIO` from a write (section 4). Nothing here makes lwIP run out of segments on purpose.

A second printer that is not mine: `ippeveprinter`, the reference printer from CUPS, run once by hand on this machine. The result goes into section 8. CI does not have it, and installing it there would change the workflow.

## 7. Limits

- Network printers only, one printer, over plain HTTP. **The document crosses the network unencrypted.** `ipps` waits for the operator's answer about TLS (#45, 8077807294).
- At boot a job that is already there may first report `wait: the network rules do not allow this printer`: the service can start before `AETHERD` has read the allowlist. It tries again after 5 s.
- The checker takes the letters from the same `print_font.h`. It proves that the right letter is in the right place, not that a letter looks right; those I looked at myself.
- The printer's address is typed in, not found: no DNS-SD.
- Only root can print. When accounts arrive in everyday use, a spool folder with owners is needed; that is a change of who may do what, so it is asked first.
- An agent that may write files as root can put a file into `/SPOOL`, and so send it to the one printer the operator allowed. Its write is approved and recorded like every other.
- ASCII letters, one size, one-sided, one copy. No pictures other than JPEG. Letters of other languages belong to C5.1.
- No dialog on the desktop.
- QEMU (TCG) only, not verified on real hardware or with a real printer.

## 8. Results

All locally, QEMU (TCG), 2026-12-26.

- **`smoke-print` is green**, all arms P1 to P12, 159 s, on its first run (with `printd.c` compiled at `-O2`; it is `-Os` since, 11 KB smaller).
- **CUPS' reference printer** (`ippeveprinter` 2.4, Letter, 300 dpi, `sgray_8`, without the service discovery that this machine cannot run): the text of P1 arrived as a 388,050-byte raster in which the checker finds every dot right, and the JPEG byte for byte. All 34 answers were `successful-ok`. CUPS' own library reads the raster's header and all lines too (tried at 600 dpi in color, on the host).
- `kernel.bin` is 1,818,280 B, 45,056 B more than before; with `LOCKDEP=1` 1,846,952 B, 53,592 B under the limit. No warnings.
- To let the gate type commands, `boot_test.sh` takes a FIFO for the serial console (`QEMU_SERIAL_IN`), and another root image than that of `smoke-aether-sfsroot` (`QEMU_SFSROOT_IMG`). Without them nothing changes.
- PT1 to PT13: not run yet.
