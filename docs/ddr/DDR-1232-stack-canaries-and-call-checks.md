# DDR-1232: stack canaries and control-flow checks (C3.3, third item)

Status: P1 and P2 built, P3 design before code. Ref: DDR-757 (read-only kernel text and constants), DDR-1040 (tests that survive one deliberate fault), DDR-1189 L2 (random addresses), DDR-1215 (test programs outside the kernel).

## 1. What is missing

An error that writes past the end of an array on a kernel stack can overwrite the address the function returns to. An error that overwrites a function pointer can send the kernel to any address. The kernel notices neither: `KCFLAGS` says `-fno-stack-protector`, lwIP is built the same way, and no indirect call is checked.

Read-only code (DDR-757) and random addresses (DDR-1179) make both harder to use. They do not stop them.

This is the third item of C3.3. The first two, disk encryption with a TPM and secure boot with signed code, need keys and a trust root. They wait for the operator and get their own design record.

## 2. The three steps

| Step | What | Gate |
|---|---|---|
| P1 | A canary in every kernel function with an array or a local whose address is taken | `smoke-harden`, arms A, B and S |
| P2 | A type check before every indirect call in the kernel | the same gate, arms C to E and T |
| P3 | Canaries in the programs PRADYOS ships | the same gate, arms F and G |

Each step is a PR of its own. P1 and P2 cover the kernel and lwIP.

## 3. Measured cost

`c32-mac` (`c89a6f19`), local builds that were not booted. The limit is 1,900,544 B.

| Kernel | Default | `LOCKDEP=1` | Left with `LOCKDEP=1` |
|---|---|---|---|
| as it is | 1,802,896 B | 1,823,376 B | 77,168 B |
| canaries (P1) | 1,843,856 B | 1,864,336 B | 36,208 B |
| canaries and call checks (P1, P2) | 1,864,864 B | 1,885,344 B | 15,200 B |

These builds have lwIP without either, so the real numbers are a little higher: P1 as built is 1,847,952 B, and 1,872,528 B with `LOCKDEP=1`, 28,016 B left. P2 would have left about 7,000 B of that, so six more test programs moved out first (DDR-1215 Amendment 4). If P2 leaves less than 16 KiB, more test programs move out of the kernel first (DDR-1215, the next batch). It still holds 994,720 B of programs, of which the seven that ship take 277,112 B.

481 of the kernel's 2,581 functions get a canary. 131 of the 152 indirect calls get a check; the other 21 are all in lwIP.

At run time a canary costs a load and a store when a function starts and a load and a compare before it returns. A checked call costs a load of the expected type, an add and a branch. Under TCG I give no timings (non-negotiable 15).

## 4. P1: canaries in the kernel

**The flag.** `-fstack-protector-strong -mstack-protector-guard=global`, in `KCFLAGS` and in `tools/build_lwip.sh`. The compiler puts the value between a function's arrays and its return address, and compares it before returning.

**One value for the whole kernel.** The other choice is a value for each thread, read through the CPU's own memory area (`%gs`). It limits what one leaked value is good for. But an NMI or a machine check can arrive while `%gs` still belongs to the user program, and every C function on that path would then read its canary from an address the user chose. DDR-1010 had to avoid `%gs` there for the same reason. One value has no such path.

**Where it comes from.** A new `early_random()` in `kernel/crypto/aslr.c`: `RDRAND`, else readings of the time stamp counter, mixed. It is not `aslr_random()`, which reports its first source once, and that report must stay about the first random address.

**When.** First thing in `kmain`, which has no canary itself: it is running while the value changes, and it never returns. All later functions and all other CPUs see the final value. It cannot be set again later, because functions that are running would then fail their check. The entropy device is found only after the other CPUs have started, so it cannot be the source. On a machine without `RDRAND`, and that includes QEMU's default CPU, the value comes from the time stamp counter only, which is weak. The boot log names the source.

**Its second byte is zero**, as in musl. An overflow through a string copy stops at a zero byte and so cannot write the right value. The lowest byte stays random, so that a single zero byte written one past the end is still noticed.

**It is read-only.** The variable is in `.rodata`. `kmain` sets it before `vmm_protect_kernel()` makes those pages read-only, through both of the kernel's mappings.

**When a check fails**, `__stack_chk_fail` puts its return address into a register and executes `ud2`. The ordinary panic follows and says in one more line which function it was: `[ssp] stack overwritten in RIP=...`. It prints nothing itself: the function that failed may hold the console's lock, and the panic is what releases it.

## 5. P2: a type check before every indirect call

**The flag.** `-fsanitize=kcfi`, in the same two places. The compiler writes a number made from the function's type in front of each function. Before an indirect call it compares the number at the target with the one that the call expects, and executes `ud2` if they differ. A pointer into the middle of a function, or to data, fails as well.

**The table.** The compiler lists the address of every such `ud2` in `.kcfi_traps`. The linker script puts it into `.rodata`. When `ud2` faults in ring 0, the panic looks the address up and says `[cfi] indirect call refused, target=...`. It reads the target from the register that the compare names. The compare is 6 bytes in front of the `ud2` in lwIP and 10 in the kernel, which is not optimised and has the long form of the jump between them.

**Wrong types that exist today.** A scan with `-Wcast-function-type-strict` over the kernel's 102 C files found no cast to another function type. It does not see casts through `void *`. A comparison on the built file covers those: the compiler puts the type number in front of each function, and every check contains the number it expects. Of the 339 C functions whose address is taken, in the kernel and in lwIP, 338 have at least one call site that expects their type. The other one is `smp_ap_entry`, which assembly jumps to. This cannot show that a pointer reaches only call sites of its own type. A boot shows that for the paths it takes, and a wrong type found later is corrected in the code, not exempted.

**What stays unchecked,** and is listed by name in the gate:

- `smep_probe_jmp`, which jumps to a user address on purpose (DDR-1040);
- `ap_boot.asm`, where a new CPU jumps to its entry through a page that only the starting CPU writes;
- jumps through the compiler's own tables for `switch`, which are read-only.

**Returns are not checked.** That needs shadow stacks (CET), and the QEMU in CI (8.2) does not have them. A canary covers the usual way to reach a return address, not every way.

## 6. P3: the programs PRADYOS ships

musl already has what canaries need. It takes the value from 16 random bytes that the kernel is expected to pass to each program (`AT_RANDOM`), and PRADYOS passes none. Without them musl uses a value anyone can compute.

**The kernel passes them.** Every program, whether the kernel or `execve` starts it, gets 16 bytes: two draws of `aslr_random()`, on its first stack page. There is room for them: the longest first frame has 1,471 bytes with them (1,024 of strings, 15 of alignment, 16 random, 52 slots), and the page 4,096. musl makes its canary from the first eight, and uses the other eight as the secret with which its heap checks its own headers. That secret has been a computable value until now as well.

**musl** is built with the flag, except the files that run before the canary is set. That list is musl's own (`NOSSP_OBJS` in its Makefile): `__libc_start_main`, `__init_tls`, `__stack_chk_fail`, `memset`, `memcpy`, `crt1` and `__set_thread_area`. The shared musl, which only test programs use, stays as it is.

**The programs that ship:** `init`, the compositor, the PRISM shell, the terminal window, the AETHER daemon, the agent program, `cmusl`. The eighth, `hello`, is written in assembly and has no canary.

**A failed check** makes musl execute `hlt`, which a program may not do. The kernel reports a `#GP` with the program's name and ends it, as it does for every crash.

Measured on a local build of P2 with these changes, not booted:

| Part | Checks |
|---|---|
| musl | 11, in `printf`, `malloc`, `free` and the output functions |
| compositor | 14 |
| PRISM shell | 7 |
| AETHER daemon, agent program | 2 each |
| `init`, terminal window, `cmusl` | none of their own functions has an array on its stack |

The seven programs inside the kernel image grow by 9,240 B together, and the kernel by 8,192 B, to 1,737,360 B.

## 7. The gate

`smoke-harden`, one boot. The arms run on every boot next to `smep_selftest`, on one CPU with interrupts off, which is what the fault latch requires. A small assembly function calls the test, and the latch returns to it. The latch covers exactly one instruction for P1 and one function for P2.

| Arm | Line | What it shows |
|---|---|---|
| A | `PRADYOS_SSP_A fresh=1 nul=1 ro=1 src=tsc .` | the value is not the one in the image, not counting the byte that is always zero, its second byte is zero, its page is read-only |
| B | `PRADYOS_SSP_B found=1 hit=1 vec=6 who=1 .` | without an overflow the function finds its canary above its array, and returns; then a loop writes past the array up to and including the canary, the function does not return, and the report names it |
| S | host, on `kernel.elf` | the kernel's own code and lwIP both contain canary checks, at least as many as measured when the step merges, less 10% |
| C | `PRADYOS_CFI_C ok=1 .` | a call through a pointer of the right type works |
| D | `PRADYOS_CFI_D hit=1 vec=6 table=1 who=1 ran=0 .` | a call to a function of another type is refused before it runs, at an address in the table, and the code that the panic uses names that function |
| E | `PRADYOS_CFI_E hit=1 ran=0 .` | a call four bytes into a function of the right type is refused. Made only if D was refused, because without the check it would crash |
| F | `PRADYOS_SSP_F rnd=1 set=1 new=1 .` | a program gets 16 random bytes, its canary is made from them, and the program that it starts with `execve` gets others in both halves |
| G | `PRADYOS_SSP_G ok=1 stop=1 ran=0 .` | a function returns normally; in a child, the same function writes over its array, the canary and its own return address. The child is ended before the function returns, so the function that the address points at does not run. The gate also wants the kernel's `#GP` line, so that another kind of crash does not count |
| U | host, on `libc.a` and the programs' object files | musl and the four programs with arrays contain the checks, at least as many as measured above, less 10% |
| T | host, on `kernel.elf` | every indirect call or jump follows a check of the same register, except those named in §5; each check has one of the two forms that the panic can read; and there are at least as many as when the step merges, less 10% |

`src=` is `tsc` because the gate runs QEMU's default CPU. F and G are lines of `user/ssptest.c`, a program of the probe pack that is built like the ones that ship.

### Mutants

| Mutant | Change | Must go red |
|---|---|---|
| SP1 | the kernel without the canary flag | B `found=0 hit=0`, S |
| SP2 | the value is not drawn | A `fresh=0` |
| SP3 | no zero byte | A `nul=0` |
| SP4 | the value is in `.data` | A `ro=0` |
| SP5 | lwIP without the canary flag | S only |
| SP6 | the failed check does not pass on its return address | B `who=0` |
| CF1 | the kernel without the check flag | D `hit=0 ran=1`, E, T |
| CF2 | lwIP without the check flag | T; and the kernel stops when it calls into lwIP, whose functions then have no type number |
| CF3 | the table is not read | D `table=0` |
| CF4 | the panic reads the wrong register | D `who=0` |
| PR1 | the kernel does not pass the bytes | F `rnd=0 set=0 new=0` |
| PR2 | the kernel passes the same bytes each time | F `new=0` |
| PR3 | the programs without the flag | G `stop=0 ran=1`, U |
| PR4 | musl without the flag | U only |

Not gated: that the value differs from one boot to the next, because one boot cannot show it; the text of the panic lines, because the arms resume instead of panicking; the target of a check in the short form or with a register other than RAX, which only lwIP has; and that no wrong type is left on a path that no gate runs.

## 8. Limits

- One value for the whole kernel and the whole boot: a program that can read a kernel stack can learn it.
- Weak on a CPU without `RDRAND`, as §4 says.
- A write that jumps over the canary is not noticed.
- Two functions of the same type are the same to the check, so a pointer can still be changed from one to the other.
- Assembly code has neither.
- A program's canary is in memory that the program can write, and a forked child has the value of its parent.
- Programs have canaries but no call checks. Test programs have neither, except the one that tests this.
- QEMU (TCG) only, not verified on real hardware.

## 9. Stop-list check

The stop list names keys, secrets and trust roots. The canary is a random number that is made at each boot, never stored and never shown, like the random addresses since DDR-1189. It protects no data and signs nothing. I read it as not a key, and say so on #45 when P1 opens. The 16 bytes of P3 are the same kind of value, one draw for each program. No change to the boot loaders, to where the kernel runs, to what a process may do, or to a workflow. One gate is added, none is loosened, and `GLOBAL_FORBIDDEN` stays as it is: both failures end in a panic, which it already forbids.
