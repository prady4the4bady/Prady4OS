# DDR-1189: Dynamic linking, shared libraries and user-space ASLR (checklist C1.6)

Status: designed ahead (#45 comment 6436706603, item 2). C1.3 has merged. P1 is
built under Amendment 1 (#154), and P2 under Amendment 2 (#156). P3 is designed
under Amendment 3, as P3a and P3b; P3a is built (#158). Amendment 4 designs
the P3a follow-up (per-page write history, `x_ok` from a whole-area
replacement). Amendment 5 designs P3b (musl `ld.so`/`libc.so`), which is built
on #166 (open; it merges only after #164). P4 is not built.

## 1. Where the tree is (read from `dev/phase1` = `7981cd4`)

- **Loader.** `kernel/exec/elf.c` accepts only `ET_EXEC` for x86-64 and maps
  only `PT_LOAD` segments. `PT_INTERP` and `PT_DYNAMIC` are ignored, and an
  `ET_DYN` file is refused. The auxiliary vector is minimal (`AT_PAGESZ` and a
  few more).
- **Layout is fixed.** The anonymous mmap arena is
  `VMM_MMAP_BASE`-`VMM_MMAP_TOP` (`0x88_0000_0000`-`0x8F_0000_0000`), and the
  stack top is `USER_STACK_TOP` (`0x90_0000_0000`), 8 MiB deep
  (`kernel/mm/vmm.h`). Every process gets the same addresses.
- **W^X.** `mmap` refuses `PROT_EXEC` outright (`kernel/syscall/sys_mmap.c`).
  Executable code arrives only through the ELF loader.
- **libc.** A static musl subset (`build/musl/lib/libc.a`, PROC-D) built from
  the pinned submodule plus an overlay. There is no `libc.so` and no
  `ld-musl-x86_64.so.1`.
- **Entropy.** `kernel/drivers/rng/virtio_rng.c` exists; nothing reads
  `RDRAND`.

## 2. Scope split

| Part | Content | Needs |
|---|---|---|
| P1 | User ASLR for what exists now: random stack top, random mmap base, from one kernel entropy pool | C1.3 |
| P2 | Static PIE: the loader accepts `ET_DYN` without `PT_INTERP`, picks a random base, and applies `R_X86_64_RELATIVE` relocations | P1 |
| P3 | `PT_INTERP`: the kernel maps the interpreter as well; musl's `ld.so` loads `libc.so` and other libraries through executable file mappings | P2 |
| P4 | Shared text pages: two processes mapping the same library share its read-only frames | P3 and C2.1 (page cache) |

P4 needs the page cache (C2.1). Until then each process gets private copies of
library text, which is correct but uses more memory. That is recorded, not
hidden.

## 3. Decisions (delegated; my recommendations, taken)

- **L1. W^X stays absolute.** An executable mapping comes only from a file:
  `mmap(PROT_EXEC)` is allowed only with a file descriptor opened read-only,
  `MAP_PRIVATE`, and never together with `PROT_WRITE`. `mprotect` never adds
  `PROT_EXEC` to anonymous memory, nor to a mapping that was ever writable.
  Libraries with text relocations (`DT_TEXTREL`) are refused, so the loader
  never has to write to text.
- **L2. Entropy.** ASLR uses its own function, `aslr_random(nbytes)`, and
  does not change `rng_bytes()` (`kernel/crypto/rng.h`), which stays
  fail-closed for key material. `aslr_random` first calls `rng_bytes()`
  (virtio-rng or `RDSEED`); if that fails and CPUID reports `RDRAND`, it
  tries `RDRAND`, checking CF on every call and retrying at most 10 times per
  64-bit word (Intel's recommended bound); if the retries run out or `RDRAND`
  is absent, it mixes TSC jitter into a per-boot state
  and sets a flag. The first time the flag is set, the kernel prints
  `aslr: weak entropy` once on the console. ASLR still runs in that case, and
  that case is not called secure.
- **L3. Entropy bits.** The mmap arena is 28 GiB (`0x88_0000_0000` to
  `0x8F_0000_0000`), so a page-aligned base anywhere in it would give about 22.8
  bits. The design **caps** the mmap-base offset at 1 GiB, which gives 18 bits,
  so that a process always keeps at least 27 GiB of arena. The stack top moves
  within 256 MiB (16 bits) and a PIE base within 1 GiB (18 bits). All three are
  fewer than Linux's 28+ bits, and the record says so. Widening the mmap cap
  trades arena space for entropy; that trade is left for after P1 is measured.
- **L4. Where `ld.so` and `libc.so` come from.** They are built from the same
  pinned musl submodule (`ldso/dynlink.c` and the full `src/`), not from the
  static subset. They install under `/lib` on the SFS image. They are built
  without text relocations (L1).
- **L5. Agents.** An agent process may run dynamically linked binaries. Its
  executable mappings count against its memory cap like any other mapping.

## 4. Gate `smoke-dynlink` (probes `user/dyntest*.c`, arms by part)

| Arm | Part | Assertion | Mutant | What the mutant breaks |
|---|---|---|---|---|
| A | P1 | over 4 execs of the same probe, at least 2 distinct stack tops | D1 | stack top not randomised |
| B | P1 | over 4 execs, at least 2 distinct mmap bases | D2 | mmap base not randomised |
| C | P2 | a static-PIE probe runs, reads a relocated pointer correctly, and over 4 execs shows at least 2 distinct load bases | D3 | relocations skipped (the pointer is wrong) |
| D | P3 | a dynamically linked probe calls `lib_answer()` from `libtest.so` and prints its value | D4 | the interpreter is not mapped (exec fails) |
| E | P3 | GOT and PLT relocations in `libtest.so` resolve (a global variable and a function pointer both hold the expected value) | D5 | `R_X86_64_GLOB_DAT` ignored |
| F | P3 | W^X: `PROT_WRITE` + `PROT_EXEC` together returns `-EACCES`; `PROT_EXEC` on an anonymous mapping or an `O_RDWR` fd returns `-EACCES`; `MAP_SHARED` + `PROT_EXEC` on a read-only fd returns `-EACCES`; `mprotect(PROT_EXEC)` on anonymous memory, and on a file mapping that was mapped writable earlier, returns `-EACCES` | D6, D7, D7b, D7c | the fd-mode check skipped; the `mprotect` check skipped; the `MAP_PRIVATE` requirement skipped; the ever-writable record not kept |
| G | P3 | a library with `DT_TEXTREL` is refused | D8 | the `DT_TEXTREL` check skipped |
| H | P4 | a second process mapping `libc.so` uses fewer than 8 new frames for its text | D9 | text pages copied per process |

Arms A-C go falsely red only if all four draws are equal: (2^-16)^3 = 2^-48 for
the stack top, less for the other two. Each arm
is checked for vacuity before it is written: A, B and C fail on today's fixed
layout and `ET_EXEC`-only loader.

## 5. Risks

- **The loader is a security boundary.** It parses untrusted headers. Every
  offset and size from `PT_DYNAMIC` is bounds-checked against the file before
  use, as `PT_LOAD` already is.
- **Relocation of a PIE runs in the kernel (P2)**, on user memory, through the
  uaccess helpers (DDR-1181 §3.7), never through raw pointers.
- **Musl's dynamic linker** brings a large body of code into the TCB of every
  dynamically linked process. It is pinned to the submodule version, and
  upgrades follow the dependency triage rule (DDR-1172).

## 6. Honesty labels

- Nothing here is built. Each part is **not verified** until its arms are
  green and its mutants are shown red in CI.
- Emulated (QEMU TCG) only, and **not verified on real hardware**.
- ASLR strength is bounded by L3's bit counts, and by L2 when no hardware
  entropy is present.
- This record does not close OPEN-1/2/12/13 or U1-U3.

## Amendment 1 (2026-11-20): Part P1, user ASLR for what exists now

Authorised by #45 6993979920 (C1.6 follows C1.4's lock-order checking). This
amendment fixes P1's implementation; §3 L2 and L3 stand as written.

### A1.1 Where the tree is (`dev/phase1` = `01d0704`)

- **One loader core.** `elf_build_image` (`kernel/exec/elf.c`) builds every
  user image: the boot-time probe spawns through `elf_load`/`elf_load_args`,
  and `execve` (`kernel/syscall/sys_exec.c`). It maps the top stack pages at
  the fixed `USER_STACK_TOP` and writes the SysV initial frame there.
- **The mmap bump pointer** lives in `struct mm` (`mmap_next`). `mm_create` and
  `execve`'s commit set it to the fixed `VMM_MMAP_BASE`; fork copies it.
- **Stack growth** (`vmm_stack_fault`, ADR-038) maps not-present pages in the
  fixed `[USER_STACK_BOT, USER_STACK_TOP)`. The `[stkdepth]` diagnostic in
  `vmm_user_range_ok` measures from `USER_STACK_TOP`. No gate reads it.
- **Entropy.** `rng_bytes()` uses virtio-rng or `RDSEED` and fails closed.
  Gates attach virtio-rng only under `QEMU_RNG`, and the default TCG CPU has
  neither `RDSEED` nor `RDRAND`, so most boots have no hardware source
  (`[rng] source=NONE`). Nothing reads `RDRAND`.
- **No user probe hard-codes the stack** (`stackdemand` recurses relative to
  its own frame). `shmtest` and `sigsemtest` use the fixed address
  `0x8E00000000`, 24 GiB above any P1 mmap base.

### A1.2 Decisions

- **P1-1. The layout belongs to the address space.** `struct mm` gains
  `stack_top` (the stack is `[stack_top - USER_STACK_SIZE, stack_top)`, the
  guard page below it) and `mmap_base` (where `mmap_next` starts). `mm_create`
  sets the fixed values. Fork copies the parent's, because the child's stack
  contents are copies at the same addresses. `CLONE_VM` threads share the mm,
  and with it the layout.
- **P1-2. `elf_build_image` draws the layout and returns it.**
  - `stack_top = USER_STACK_TOP - r16 * 4 KiB`, with `r16 < 2^16`: 16 bits
    within 256 MiB (L3).
  - `mmap_base = VMM_MMAP_BASE + r18 * 4 KiB`, with `r18 < 2^18`: 18 bits
    within 1 GiB (L3).
  - It builds the stack and the initial frame at `stack_top`.
  - Every `PT_LOAD` must end below the lowest stack bottom any draw can give, and its guard page (`USER_STACK_LOWEST_BOT`), not only below the fixed one. An image therefore loads, or is refused, the same way whatever the draw (Codex on #154).
  - `elf_load_args` stores the layout in the new mm. `execve` stores it at its
    point of no return, where it used to reset `mmap_next` to the fixed base.
  - Nothing else moves in P1: the ELF image (`ET_EXEC`, link addresses, until
    P2), the vDSO, and the framebuffer window (`FB_USER_VA`).
- **P1-3. Every reader of the stack range uses the mm's.**
  `vmm_stack_fault` takes the stack top; the `#PF` path passes the faulting
  thread's. The `[stkdepth]` diagnostic measures from the current thread's.
- **P1-4. `aslr_random()` (`kernel/crypto/aslr.c`) implements L2 as written.**
  1. `rng_bytes()`.
  2. Failing that, `RDRAND` when CPUID.1:ECX[30] is set, checking CF on every
     call, at most 10 tries per 64-bit word.
  3. Failing that, TSC readings mixed into a per-boot state, with a flag set
     and `aslr: weak entropy` printed once.
  - The source of the first draw is printed once, `[aslr] source=rng`,
    `rdrand` or `tsc`.
  - `rng_bytes()` stays fail-closed for key material. Its virtio path now holds a lock across the draw: the queue, its descriptor and the bounce page are shared, and exec now draws from every CPU (Codex on #154).
  - The draw happens before `execve`'s point of no return, so a failure there
    costs nothing; the TSC path cannot fail.
- **P1-5. Gate `smoke-dynlink`, arms A and B (§4).**
  - Probe `user/dyntest.c`, raw syscalls, no libc. It is embedded for
    `QEMU_PROBES=dynlink` and copied to the FAT image as `/DYNTEST.ELF`.
  - The boot instance forks four children. Each `execve`s `/DYNTEST.ELF` with
    `argv[1] = "child"`, and the parent waits for each in turn.
  - Each child prints `PRADYOS_DYN_L stack=0x... mmap=0x...`:
    - the address of a local in its entry function;
    - the address returned by a fresh one-page anonymous `mmap`.
  - The parent prints `PRADYOS_DYN_DONE n=4`.
  - All four samples come from `execve`, so the commit-side store is tested,
    not only the boot path.
  - The gate runs with `QEMU_RNG=1` and requires `[aslr] source=rng`, so it
    tests the primary source. Every other gate boots without virtio-rng and
    exercises the TSC path, which is not asserted (stated).
  - **Arm A:** the four `stack=` values are within
    `[USER_STACK_TOP - 256 MiB - 8 MiB, USER_STACK_TOP)`, and at least 2 of
    them are distinct.
  - **Arm B:** the four `mmap=` values are within
    `[VMM_MMAP_BASE, VMM_MMAP_BASE + 1 GiB + 1 MiB)`, and at least 2 of them
    are distinct.
  - A false red needs four equal draws: 2^-48 for the stack, 2^-54 for mmap.
- **P1-6. Mutants (each red on its own arm).**
  - **D1:** `elf_build_image` keeps `stack_top = USER_STACK_TOP`. Expected: A
    red (`distinct=1`), B green.
  - **D2:** it keeps `mmap_base = VMM_MMAP_BASE`. Expected: B red, A green.
  - **D2b:** `execve`'s commit resets `mmap_next` to `VMM_MMAP_BASE`, the
    fixed value, instead of storing the drawn base. Expected: B red, A green;
    this is what makes every sample come from `execve`.
  - **Vacuity, read before writing:** today's tree has the fixed layout, so A
    and B are both red on it.

### A1.3 Not covered by P1 (stated)

- The program image, the vDSO and the framebuffer window stay at fixed
  addresses until P2 and later.
- Strength is bounded by L3's bit counts. On the TSC path ASLR runs, but it is
  weak and not called secure.
- Fork shares the parent's layout by design. Only `execve` re-randomises.
- QEMU (TCG) only, not verified on real hardware.

## Amendment 2 (2026-11-20): Part P2, static PIE

Authorised by #45 6993979920 (C1.6, part by part, after P1). §3 L1 and L3
stand; this amendment fixes how P2 meets them.

### A2.1 Where the tree is (`c16-p1-aslr` = `da6ce27`, P1)

- **Only `ET_EXEC` loads.** `elf_build_image` refuses any other `e_type`
  (`ELF_E_MACHINE`). It maps each `PT_LOAD` at its link address, which must lie
  in `[USER_MIN, USER_STACK_LOWEST_BOT - 4 KiB)`.
- **That bound is too loose (CodeRabbit on #154, carried here).** A `PT_LOAD`
  may reach into:
  - the surface window, `SURFACE_VA_BASE` = `0x86_0000_0000`;
  - the framebuffer window, `FB_USER_VA` = `0x87_0000_0000`;
  - the mmap arena, `0x88_0000_0000`.
  A later `mmap`, surface or framebuffer mapping would then collide with the
  image.
- **Every user ELF in the tree is `ET_EXEC`**, linked at `0x80_0000_0000`
  (`user/user.ld`, `user/user_c.ld`). Measured over the 91 built images: the
  highest `PT_LOAD` end is `0x80_0001_60a8` (`compositor.elf`).
- **The auxiliary vector** in the initial frame is `AT_PAGESZ` and `AT_NULL`
  only.
- **musl's static start-up uses `AT_PHDR`.** `src/env/__init_tls.c` line 90
  walks the program headers at `AT_PHDR` whenever `AT_PHNUM` is non-zero.
  Today it finds none.
- **The toolchain.** binutils 2.42 is both the local and the CI `ld`
  (`ubuntu-24.04`, DDR-1191). On a trial freestanding object, `ld -pie
  --no-dynamic-linker` gives an `ET_DYN` with no `PT_INTERP`, a `PT_DYNAMIC`,
  and only `R_X86_64_RELATIVE` entries in `.rela.dyn`. Linking it with
  `--dynamic-linker=` adds a `PT_INTERP`. Linking with `-z notext` and a
  pointer in `.text` puts a relocation in the read-execute segment and sets
  `DT_TEXTREL`.

### A2.2 Decisions

- **P2-1. Where images go.**
  - **One bound for every image:** `USER_IMAGE_TOP` = `0x86_0000_0000`, the
    surface window's base. Every `PT_LOAD`, `ET_EXEC` or `ET_DYN` after its
    bias, must lie in `[USER_MIN, USER_IMAGE_TOP)`, with no overflow in
    `p_vaddr + p_memsz`.
    - It replaces P1's stack-window bound and implies it; a static assertion
      holds that.
    - It closes the arena case above. Today's images end 24 GiB below it.
  - **`ET_DYN` base:** `USER_PIE_BASE + r18 * 4 KiB`, with
    `USER_PIE_BASE` = `0x81_0000_0000` and `r18 < 2^18`: 18 bits within 1 GiB
    (L3). The bias is that base minus the lowest page of any `PT_LOAD`.
  - **`PT_LOAD`s ascend and share no page** (`ELF_E_SEGMENT`; CodeRabbit on
    #156), `ET_EXEC` and `ET_DYN` alike.
    - Each `PT_LOAD`'s page-rounded range must start at or above the previous
      one's page-rounded end. The gABI already requires ascending `p_vaddr`.
    - `map_core` replaces a present leaf without a check. A shared page would
      leak the earlier frame, drop its bytes, and take the later segment's
      permissions, after the relocation-target and entry checks had read the
      earlier segment's flags. That predates P2 for `ET_EXEC`.
    - Every image built in the tree meets it (checked locally over all 94).
  - **`ET_DYN` extent:** the whole image, after its bias, must end at or below
    `USER_PIE_TOP` = `0x84_0000_0000`. An image can therefore span up to
    11 GiB.
  - `[0x84_0000_0000, 0x86_0000_0000)` is left for P3's interpreter.
    `ET_EXEC` images stay at their link addresses.
- **P2-2. What `ET_DYN` P2 accepts.**
  - **No `PT_INTERP`** (`ELF_E_INTERP`). P3 adds the interpreter.
  - **At most one `PT_DYNAMIC`**, inside the file. Its 16-byte entries are read
    up to `DT_NULL` or the segment's end.
  - **The relocation table is `DT_RELA` with `DT_RELASZ`.**
    - `DT_RELAENT`, if present, must be 24, and `DT_RELASZ` a multiple of 24.
    - The table must lie inside the file part of one `PT_LOAD`. It is read
      from the file, through that segment's offset.
  - **Refused (`ELF_E_DYN`):**
    - `DT_NEEDED`: libraries are P3's.
    - `DT_REL` and `DT_RELR`: x86-64 uses `RELA`, and a table the loader does
      not read must not be left unapplied.
    - A non-zero `DT_JMPREL` or `DT_PLTRELSZ`: PLT relocations need symbols. An empty one (0) is accepted (CodeRabbit on #156).
  - **Relocation types:** `R_X86_64_RELATIVE` with symbol 0 is applied, and
    `R_X86_64_NONE` is skipped. Anything else is `ELF_E_RELOC`.
  - **The entry must lie in an executable `PT_LOAD`** (`ELF_E_ENTRY`; Codex on
    #156). A shared object, or a PIE whose `e_entry` points elsewhere, is
    refused with `ENOEXEC` before `execve` commits, instead of faulting after
    it. `ET_EXEC` images are not checked, as before.
- **P2-3. Every target is checked before any is written.**
  - A target must be 8-byte aligned. It must lie inside a writable (`PF_W`)
    `PT_LOAD`, in `[p_vaddr, p_vaddr + p_memsz - 8]` before the bias.
    Anything else is `ELF_E_RELOC`, and nothing has been written.
  - This is L1 in the kernel: the loader never writes to text. A text
    relocation is refused because it lands in a non-writable segment, whether
    or not the image sets `DT_TEXTREL`.
  - **The write.** The value is `bias + r_addend`. The kernel resolves the
    target's page in the new address space (`vmm_resolve`) and writes through
    the frame's identity view, the way `load_page` copies file bytes.
    - §5 said "through the uaccess helpers". Those act on the current address
      space, and the new one is not current while it is built.
    - The frames are new and private, and nothing else maps them yet.
  - **Applying `RELATIVE` twice gives the same value**: it reads `r_addend`,
    not the word in memory. A start-up that relocates itself again, such as
    musl's `rcrt1`, is harmless.
- **P2-4. The auxiliary vector, `ET_DYN` only.**
  - `AT_PHDR`, `AT_PHENT`, `AT_PHNUM` and `AT_ENTRY`, all with the bias
    applied, ahead of `AT_PAGESZ`.
  - `AT_PHDR` is the program headers' address when the file part of a
    `PT_LOAD` holds them. Otherwise `AT_PHDR` and `AT_PHNUM` are 0.
  - **`ET_EXEC` frames are unchanged, byte for byte.** Otherwise musl's static
    start-up would begin walking `AT_PHDR` in every existing binary. That
    change is not P2's to make.
  - The 8 extra slots keep the parity that the 16-byte alignment rule reads.
- **P2-5. Gate `smoke-dynlink`, arm C as five sub-arms.**
  - **`user/dynpie.c`**, a static PIE: clang `-fPIE`, `ld -pie
    --no-dynamic-linker -z text`, raw syscalls.
    - It holds a data pointer and a function pointer, each needing a
      `RELATIVE` relocation.
    - It prints `PRADYOS_DYN_P base=0x... rel=R aux=X`.
    - `base` is the run-time address of its own ELF header (`__ehdr_start`).
    - `rel=1` when both pointers equal the addresses the code computes
      PC-relative.
    - `aux=1` when four things hold:
      - `AT_ENTRY` equals `_start`;
      - `AT_PHNUM` and `AT_PHENT` match its ELF header;
      - `AT_PHDR` equals `base + e_phoff`;
      - the base musl's rule computes from `AT_PHDR` (the address of
        `_DYNAMIC` minus `PT_DYNAMIC`'s `p_vaddr`) equals `base`.
  - **`user/dynpbad.c`**, built twice into two images that must be refused:
    - `/DYNPINT.ELF`, linked with a `PT_INTERP`;
    - `/DYNPTXT.ELF`, with an aligned 8-byte relocation in its text
      (`-z notext`).
    - Either one prints `PRADYOS_DYN_X` if it runs.
  - **The parent is `dyntest`'s boot instance.** After arms A and B, it forks
    four children that `execve` `/DYNPIE.ELF`.
    - It then forks two more, which `execve` the refused images and print
      `PRADYOS_DYN_R interp rc=` or `textrel rc=` when `execve` returns.
    - Last, it prints `PRADYOS_DYN_PIE_DONE n=4`.
  - The three new images go on the FAT image only, not into `kernel.bin`.
  - **C1:** four `P` lines, all `rel=1`.
  - **C2:** the four bases lie in `[USER_PIE_BASE, USER_PIE_BASE + 1 GiB)`,
    and at least 2 are distinct. A false red needs four equal draws: 2^-54.
  - **C3:** all `aux=1`.
  - **C4:** `interp rc=-8` (`-ENOEXEC`).
  - **C5:** `textrel rc=-8`.
  - `FORBIDDEN_SENTINEL` adds `PRADYOS_DYN_X`.
- **P2-6. Mutants, each red on its own sub-arm.**
  - **D3:** the relocations are validated but not written. Expected: C1 red
    (`rel=0`), the rest green.
  - **D3b:** `r18 = 0`, a fixed base. Expected: C2 red (`distinct=1`).
  - **D3c:** `AT_PHDR` and `AT_ENTRY` without the bias. Expected: C3 red
    (`aux=0`).
  - **D3d:** the `PT_INTERP` refusal skipped. Expected: C4 red. The image runs
    and prints `PRADYOS_DYN_X`.
  - **D3e:** the target check skipped. Expected: C5 red. The text relocation
    is written and the image runs.
  - **Vacuity, read before writing:**
    - P1's tree refuses every `ET_DYN`, so C1, C2 and C3 are red there: no
      `P` line is printed.
    - C4 and C5 are refusals, and they pass on P1's tree for the same reason.
      They mean something only beside C1, which shows that `ET_DYN` is
      accepted.
    - D3d and D3e show that each refusal comes from its own check. Stated.

### A2.3 Not covered by P2 (stated)

- **`PT_GNU_RELRO` is not enforced.** The RELRO pages stay writable. P3's
  `ld.so` or a later part may make them read-only.
- **A musl-linked static PIE** (`rcrt1.o`, `-static-pie`) is neither built nor
  tested. Only freestanding probes are, and `PT_TLS` in a PIE is untested.
- **Not gated:** the refusals in P2-2 other than `PT_INTERP` (the entry check
  among them), the `USER_IMAGE_TOP` bound, and the ascending, no-shared-page
  rule for `PT_LOAD`s. They are code paths with no probe. The entry check and
  the shared-page rule were checked locally on patched copies of `DYNPIE.ELF`.
- **Strength** is bounded by L3's 18 bits and, without hardware entropy, by
  L2's TSC path.
- QEMU (TCG) only, not verified on real hardware.

## Amendment 3 (2026-11-21): Part P3 designed, and split into P3a and P3b

Authorised by #45 6993979920 (C1.6, part by part). Design only: no code is
built under this amendment yet.

### A3.1 Where the tree is (`dev/phase1` = `d397412`, after P2)

- **The loader refuses `PT_INTERP`** for `ET_DYN` (P2-2). It relocates `ET_DYN`
  images itself, `R_X86_64_RELATIVE` only.
- **`execve` reads the whole image into one kernel buffer.** `EXEC_MAX` is 256 KiB
  (`kernel/syscall/sys_exec.c`). A full musl `libc.so` is expected to exceed it;
  its size is not measured yet (P3b measures it).
- **`mmap`** (`kernel/syscall/sys_mmap.c`):
  - `PROT_EXEC` is refused outright (`-EINVAL`).
  - `MAP_FIXED` is not supported.
  - File-backed `MAP_PRIVATE` is eager: frames are filled before they are mapped (DDR-1112).
- **`mprotect` refuses W+X together (`-EACCES`)**, but it adds `PROT_EXEC` alone
  to any mapping, including anonymous memory written earlier.
  - W^X therefore holds at every instant, but "write, then execute" works today.
  - L1 (§3) forbids that, and P3a enforces it. Recorded, not hidden.
- **`struct vm_area`** (`kernel/proc/sched.h`) records base, length, a shm
  object, `shm_ro`, a page offset and a write capability. It has no
  executable or ever-writable state.
- **No VFS implements symbolic links**; FAT32 has long names (`/LongFileName.txt`).
- **The musl build** (`tools/build_musl.sh`) is a static subset.
  - It maps `read`, `write`, `writev`, `mmap`, `munmap` and `exit` to NSI numbers.
  - Every other Linux number is offset by 4096 and so returns `-ENOSYS`.
  - NSI has `open`, `close`, `fstat`, `lseek`, `mprotect` and `SET_TLS`. It has no
    `pread`, and its `struct stat` is not checked against Linux's layout.
- **musl's `ld.so` does not refuse `DT_TEXTREL` itself.**
  - It calls `mprotect(map, len, PROT_READ|PROT_WRITE|PROT_EXEC)` and fails the
    load on any error but `ENOSYS` (`ldso/dynlink.c`, line 853 in the pinned tree).
  - L1's kernel refusal is therefore what refuses a text-relocation library. The
    refusal must be `-EACCES`, never `-ENOSYS`.
- **musl's `ld.so` maps a library** by mapping its whole span, then mapping each
  segment over it with `MAP_FIXED`, and `MAP_FIXED|MAP_ANONYMOUS` for `.bss`.
  It needs `MAP_FIXED` over the caller's own earlier mapping.

### A3.2 The split

P3 is two parts, each with its own PR, gate arms and mutants:

- **P3a, kernel only.** No musl is involved, so every arm is decided by kernel
  code and freestanding probes.
- **P3b, musl.** It builds `ld.so`/`libc.so` and extends the syscall shim, on
  top of P3a.

### A3.3 P3a decisions

- **P3a-1. L1 in `mmap` and `mprotect`.**
  - `mmap(PROT_EXEC)` is allowed only for a file-backed `MAP_PRIVATE` mapping of
    an fd opened read-only, and never together with `PROT_WRITE`. Everything
    else is `-EACCES` (today `-EINVAL`).
  - A `vm_area` gains two bits:
    - `x_ok`: the mapping came from a read-only file and was never writable;
    - `ever_w`: it has been writable at some time.
  - `mprotect` may add `PROT_EXEC` only when `x_ok` is set and `ever_w` is clear;
    anything else is `-EACCES`.
  - `mprotect` adding `PROT_WRITE` sets `ever_w`, so the mapping can never
    become executable again.
  - **`mprotect` covers pages that no `vm_area` describes.**
    - It walks page tables (`vmm_protect_range`), so ELF image pages, the
      stack and the heap are reachable too. Today any of them can be made
      R+X after being written.
    - The rule is therefore per page: `PROT_EXEC` is allowed on a page only
      if the page is already executable (its NX bit clear), or if it lies in
      a `vm_area` with `x_ok` set and `ever_w` clear.
    - An image text page that was made writable once is NX from then on, so
      it can never be made executable again.
  - **This changes behaviour today's tree allows**: adding `PROT_EXEC` to
    anonymous memory, the stack, the heap or an image data page.
    - In-tree callers of `PROT_EXEC` (read 2026-11-21):
      - `mprotecttest` arm D (W+X together, `-EACCES`, unchanged);
      - `shmtest` arm D (`MAP_SHARED|MAP_ANONYMOUS` with `PROT_RWX`, expects
        `-EINVAL`);
      - `systest` (anonymous `PROT_READ|PROT_EXEC` must be refused).
      No probe adds `PROT_EXEC` with `mprotect`.
    - **errno precedence:** `mmap` keeps `-EINVAL` for an executable mapping
      that is anonymous or `MAP_SHARED`, as today and as `shmtest` D and
      `systest` pin. `-EACCES` is new, and only for a file-backed
      `MAP_PRIVATE` request that L1 refuses (a writable fd, or `PROT_WRITE`
      with `PROT_EXEC`).
    - §4 arm F's "`-EACCES`" for anonymous `PROT_EXEC` and for
      `MAP_SHARED`+`PROT_EXEC` is restated to match: the existing gates
      keep their codes, and arm F checks `-EINVAL` there.
- **P3a-2. `MAP_FIXED` over the caller's own mapping.**
  - The fixed range must lie inside `MAP_PRIVATE` areas this address space
    mapped with `mmap`, all in the mmap arena.
  - The pages it covers are replaced and their frames freed. The areas keep
    their extent, so `munmap` still takes each one whole.
  - A range that touches anything else is `-EINVAL`, so `MAP_FIXED` never
    clobbers what it did not map:
    - an image `PT_LOAD`, the stack or the interpreter (all outside the arena);
    - a shm or file `MAP_SHARED` area, or an anonymous `MAP_SHARED` page;
    - a range that is partly mapped and partly free.
  - **L1 holds through a replacement.** Every area the range touches loses
    `x_ok` unless the new mapping is itself a non-writable mapping of a
    read-only fd. A page written through a replacement can therefore never be
    made executable.
  - **Two known conservative limits (Codex on #158).** Both refuse a request
    that would have been safe; neither ever permits write-then-execute.
    - A replacement only ever clears `x_ok`. A read-only file mapping that
      replaces a whole anonymous area therefore cannot later gain X through
      `mprotect`. musl's `ld.so` maps each text segment with `PROT_EXEC` in the
      `MAP_FIXED` call itself, so it never needs that path.
    - `x_ok` and `ever_w` are per `vm_area`, not per page.
      `mprotect(PROT_WRITE)` on one page refuses a later `PROT_EXEC` on every
      page of that area. musl's RELRO `mprotect` only removes write, and its
      `DT_TEXTREL` path is refused by design.
    - Lifting either needs its own state (whole-area coverage, or a per-page
      bitmap), its own arm and its own mutant.
    - **Operator decision on #158 (comment 7086434729):** both stay out of
      #158, whose 15-mutant evidence covers its code. A follow-up PR from
      `dev/phase1` after #158 merges does both:
      - per-page `ever_w`, either a bitmap per `vm_area` or the area split at
        the `mprotect` range edges, whichever the area code supports. New
        arm F7: `mprotect(PROT_WRITE)` on page 0 of a two-page read-only file
        mapping, then `mprotect(PROT_EXEC)` succeeds on page 1 and stays
        `-EACCES` on page 0. Mutant D7f ignores the per-page record.
      - `x_ok` set by a replacement only when it covers the whole area and
        meets the L1 conditions (read-only fd, `MAP_PRIVATE`, no
        `PROT_WRITE`). New arm M8, mutant D9g.
      - Every new arm has a mutant that turns only that arm red, and its
        setup calls die on failure (the vacuity rule used for F4, M2, M5).
  - On `-ENOMEM` or `-EIO` part-way, the pages not yet mapped stay absent inside
    their area. POSIX leaves the range's contents unspecified after a failed
    `MAP_FIXED`; `munmap` still frees the area.
  - **Two changes from the first text of this amendment, made when it was built
    (2026-11-21):**
    - **The interpreter window is excluded.** The kernel maps the interpreter as
      image pages with no `vm_area` (P3a-3), so nothing there is the caller's own
      `mmap`. musl's `ld.so` maps libraries in the arena and never maps over its
      own image (it reuses the gaps in it for `malloc`).
    - **Wholly unmapped arena space is not `-EINVAL`.** Before P3a-2 the flag was
      ignored and the address taken as a hint, which maps exactly there when the
      space is free. That clobbers nothing, so it stays (arm M5). Only a range
      that is partly mapped and partly free is refused.
- **P3a-3. `PT_INTERP`.**
  - The kernel reads the path from the file: absolute, NUL-terminated inside
    `PT_INTERP`'s file range, at most `PATH_MAX`. It opens the path through the
    VFS with the caller's capabilities.
  - The interpreter must be an x86-64 `ET_DYN` with no `PT_INTERP` of its own.
    The P2-1 and P2-2 header rules apply to it too.
  - **It is mapped page by page from the file** (`vfs_read` per page into a
    fresh frame), not through the 256 KiB buffer. Its size is bounded only by
    its window.
  - **Its window** is `[USER_PIE_TOP, USER_IMAGE_TOP)` = `[0x84_0000_0000,
    0x86_0000_0000)`, which A2 left for it. Its base is drawn in the window's
    first 1 GiB: 18 bits (L3).
  - **The kernel applies no relocations** to the interpreter or to a main
    program that has a `PT_INTERP`. The interpreter relocates itself
    (`_dlstart_c`) and then the program. Applying `RELATIVE` twice would be
    harmless, but a half-relocated program is not.
  - **auxv:**
    - `AT_BASE` = the interpreter's bias;
    - `AT_PHDR`, `AT_PHENT`, `AT_PHNUM` and `AT_ENTRY` describe the main
      program, for an `ET_EXEC` with `PT_INTERP` too;
    - the entry is the interpreter's.
    - An `ET_EXEC` without `PT_INTERP` keeps its frame byte for byte (P2-4).
  - **As built (2026-11-21):**
    - `execve` passes the caller's filesystem capability and root mount
      (`struct elf_fs`). A kernel spawn (`elf_load`) passes none, so an image
      with `PT_INTERP` is refused there. No image the kernel spawns has one:
      `readelf -l` over `build/*.elf` finds `PT_INTERP` only in `dynpint.elf`
      and, after P3a, the arm D0 images, all reached through `execve`.
    - The interpreter's ELF header and program headers must lie in its first
      page (every linker puts them at offset 64). Its `PT_LOAD` file ranges are
      checked against its size, with the same rules as an image (one helper,
      `elf_scan`, serves both).
    - A program with an interpreter must end at or below `USER_PIE_TOP`. An
      `ET_DYN` already does; an `ET_EXEC` may otherwise reach into the
      interpreter window, and `map_core` replaces a present leaf without a
      check.
    - Before A3, an `ET_EXEC` with `PT_INTERP` was loaded with the interpreter
      ignored. It now gets its interpreter. No in-tree `ET_EXEC` has one.
    - Arm C4's image names `/lib/ld-musl-x86_64.so.1`. That file does not exist
      in P3a, so C4 is still refused with `-ENOEXEC`, now because the
      interpreter cannot be opened. P3b installs that path and must re-point C4.
- **P3a-4. Gate `smoke-dynlink`, arms D0 and F.**
  - **Arm D0, a freestanding interpreter.**
    - The probe `user/ldtest.c` is a static PIE installed as `/LIB/LDTEST.SO`.
    - It checks that `AT_BASE` is its own base, applies the main program's
      `RELATIVE` relocations, and jumps to `AT_ENTRY`.
    - The main probe, linked with `--dynamic-linker=/LIB/LDTEST.SO`, prints its
      relocated pointer and both bases.
    - This tests the kernel's half of `PT_INTERP` without musl.
    - As built, the main program is `dynpie.c` built `-DDYN_D0` (`/DYND0.ELF`).
      Its `rel=1` now means the interpreter relocated it, because the kernel
      relocates nothing when an interpreter is present. The gate checks:
      - D0a: `ldtest` saw `AT_BASE` equal to its own base and applied at least
        two `RELATIVE` relocations;
      - D0b: the program's relocated pointers and its auxv (`rel=1 aux=1`);
      - D0c: the interpreter base, page-aligned in the first 1 GiB of
        `[USER_PIE_TOP, USER_IMAGE_TOP)`, and the program base in the PIE window.
  - **Arm D0r.** `/DYNPII.ELF` names `/DYNPINT.ELF` as its interpreter, which
    has a `PT_INTERP` of its own, so `execve` returns `-ENOEXEC`. Were it
    accepted, `dynpint` would run and print the forbidden `PRADYOS_DYN_X` line.
  - **Arm F, the W^X rules of §4.** Each refusal and its code (the anonymous and
    `MAP_SHARED` cases keep `-EINVAL`, as P3a-1's errno precedence says):
    - F1: `PROT_WRITE|PROT_EXEC` together, `-EACCES`;
    - F2: `PROT_EXEC` on anonymous memory, and `MAP_SHARED` with `PROT_EXEC`,
      `-EINVAL`;
    - F3: `PROT_EXEC` from an `O_RDWR` fd, `-EACCES`;
    - F4: `mprotect(PROT_EXEC)` on anonymous memory, `-EACCES`;
    - F5: `mprotect(PROT_EXEC)` on a file mapping that was ever writable,
      `-EACCES`;
    - F6 (CodeRabbit on #158): L1 names `MAP_PRIVATE`, so `PROT_EXEC` with
      neither `MAP_PRIVATE` nor `MAP_SHARED` is `-EINVAL`, and such a mapping
      never becomes eligible for X (`mprotect` is `-EACCES`).
  - **Arm M, `MAP_FIXED` (P3a-2).** `dyntest` maps a two-page span of its own
    file read-only, as `ld.so` maps a library first, and prints one line:
    - M0: an anonymous writable page replaces the first page and reads 0, where
      the file (read before the replacement) has `0x7f`; then the file replaces
      it again, executable from the read-only fd, and reads `0x7f`;
    - M1: a range half in the span and half in unmapped space is `-EINVAL`;
    - M2: an anonymous `MAP_SHARED` page and a file `MAP_SHARED` area are each
      `-EINVAL`;
    - M3: the stack and the image are `-EINVAL`;
    - M4: after a writable replacement is written, `mprotect(PROT_EXEC)` on it is
      `-EACCES`;
    - M5: wholly unmapped arena space is mapped at the address asked;
    - M6: one page replaced in place 256 times leaves the free page count
      (`SYS_MEMINFO`) within 64 of where it was. Measured 0 locally;
    - M7 (CodeRabbit on #158): `MAP_SHARED|MAP_FIXED` at address 0 is
      `-EINVAL`. The `MAP_FIXED` address is checked before the shared-fd
      dispatch, which would otherwise read 0 as a hint.
    - M1, M2, M3 and M5 also pass on the tree before P3a-2, which refused every
      overlap and ignored the flag. They pin refusals and behaviour the old tree
      already had, so their teeth are the mutants below, not the before/after.
      M0 and M4 are red on the old tree.
  - **Mutants:**
    - D4': the kernel ignores `PT_INTERP`, so the program runs without its
      interpreter; D0 is red;
    - D4'': a wrong `AT_BASE`; D0 is red;
    - D4c: an interpreter with a `PT_INTERP` of its own is accepted; D0r is red;
    - D6, D7, D7b and D7c of §4, each red on its own F assertion;
    - D7b, as built: an executable request no longer needs `MAP_PRIVATE`.
      `MAP_SHARED|MAP_PRIVATE` is refused first, so the one test covers both
      `MAP_SHARED` and neither flag; F2 and F6 are red;
    - D7e: `x_ok` no longer needs `MAP_PRIVATE`; F6 is red;
    - D9f: the `MAP_FIXED` address check before the shared dispatch is dropped;
      M7 is red;
    - D6b: the `PROT_WRITE|PROT_EXEC` refusal in `mmap` is dropped; F1 is red
      (§4 names no mutant for that assertion);
    - D9: a gap inside the range is allowed; M1 is red;
    - D9b: the shared-page check is dropped; M2 is red (both halves). Every
      shared page, anonymous, SysV, `shm_open` or file, is mapped
      `PTE_SW_SHMEM`, so this one per-page test refuses them all; there is no
      second, per-area test that a mutant could not reach.
    - D9d: a replacement leaves `x_ok` as it was; M4 is red;
    - D9e: the old pages are not unmapped before the new ones are mapped (no
      shootdown, old frames leaked). It was planned against M0's stale
      translation, but M0 stayed green under TCG, so arm M6 was added to measure
      the leaked frames instead; D9e is red on M6.
    - **Not gated (P3a-3), recorded rather than hidden:** a relative or
      unterminated interpreter path, an interpreter that is not `ET_DYN`, a
      second `PT_INTERP`, and an `ET_EXEC` with an interpreter ending above
      `USER_PIE_TOP`. Each is a refusal with no probe that builds the image.
      The kernel relocating the program as well as the interpreter has no
      mutant either: `RELATIVE` stores `bias + addend`, so applying it twice
      leaves the same word.
    - M3 has no mutant: `mmap_fixed_range` and `mmap_pick_base` apply the same
      arena bound, so removing either one alone leaves M3 green. That is
      recorded, not hidden.

### A3.4 P3b decisions

- **P3b-1. Build.**
  - musl's full `src/` and `ldso/` from the pinned submodule, `-fPIC`, linked
    as one `libc.so`.
  - It installs as `/LIB/LD-MUSL-X86_64.SO.1` (long name `ld-musl-x86_64.so.1`).
  - With no symbolic links, musl resolves a `DT_NEEDED` of `libc.so` to itself,
    so one file serves both.
  - The test library `libtest.so` installs beside it.
- **P3b-2. The syscall shim** grows to what `ld.so` and the arms call:
  - `open` with `O_RDONLY|O_CLOEXEC`, and `close`;
  - `read`, and `pread`: a new NSI call, or a documented `lseek`+`read`
    emulation;
  - `fstat` with Linux's `struct stat` layout, checked field by field;
  - `mmap` with `MAP_FIXED`, `mprotect`, `munmap`, `writev`, `exit`;
  - `arch_prctl(ARCH_SET_FS)` to `SET_TLS`.
  - Each mapping is listed in the DDR with its NSI call, and the rest stay
    `-ENOSYS`.
- **P3b-3. Gate arms D, E and G of §4.**
  - G becomes: a library with `DT_TEXTREL` fails to load because the kernel
    refuses musl's W+X `mprotect` with `-EACCES`.
  - Its mutant D8 becomes "the kernel allows W+X in `mprotect`", and the library
    then loads.

### A3.5 Not decided here (stated)

- Whether P3b's `pread` is a new NSI number (124 is free) or an emulation.
- How `PT_GNU_RELRO` is enforced; musl's `ld.so` will `mprotect` it read-only
  once P3a's `mprotect` rules land.
- P4 (shared text) still needs C2.1.
- QEMU (TCG) only, not verified on real hardware.

## Amendment 4 (2026-11-23): P3a follow-up, per-page write history and `x_ok` from a whole-area replacement

The operator decided on #158 (comment 7086434729) that the two conservative
limits A3 recorded are lifted in one follow-up PR from `dev/phase1`:

- (a) per-page `ever_w`, with a new arm F7 and mutant D7f;
- (b) `x_ok` set by a replacement that covers a whole area and meets L1, with a
  new arm M8 and mutant D9g;
- every new arm has a mutant that turns only that arm red, and setup calls die
  on failure.

This amendment is the design. Code follows it.

### A4.1 Where the tree is (`dev/phase1` = `8442c87`, after P3a)

- `struct vm_area` (`kernel/proc/sched.h`) is a fixed 40-byte slot; `struct mm`
  holds `VM_AREA_MAX` = 64 of them. It carries `x_ok` and `ever_w`, one each per
  area.
- `mprot_exec_ok` (`kernel/syscall/sys_mmap.c`) allows X on a page that is
  already executable, or that lies in an area with `x_ok && !ever_w`.
- `sys_mprotect_locked` sets `ever_w` on every area the range touches after a
  write grant. So a write grant on one page refuses X on every other page of
  the area: limit (a).
- `fixed_replace` clears `x_ok` on every area the range touches unless the
  replacement could have set it (`xok`), and never sets it: limit (b).
- `munmap` finds the area by its exact base and frees it whole
  (`sys_munmap_locked`, "whole-region unmap").

### A4.2 Where the per-page record lives

The operator named two options: a bitmap per `vm_area`, or split the area at
the `mprotect` range edges, "whichever the existing area code supports".
Neither is supported by the area code as it stands.

- **A bitmap per `vm_area`.** An area has no size bound below the arena, and the
  slot is fixed. A fixed bitmap caps the area's length. A `kmalloc`'d bitmap
  needs its own lifetime on every path that creates, copies or frees an area:
  mmap, `MAP_FIXED`, munmap, fork, exit, and each failure path.
- **Splitting at the `mprotect` edges.** `munmap` frees one area found by its
  exact base. After a split, `munmap(base, len)` of the original mapping frees
  only the first piece and leaves the rest mapped. Every split also takes a
  slot from the 64.

**Decision: the record lives in the page table entry.** A software bit,
`PTE_SW_EVERW` = bit 53, is set on a leaf when write is granted on it. Bits 52
to 58 are ignored by the MMU in a leaf; bit 52 is `PTE_SW_SHMEM`, and bits 9 to
11 are taken. The bit is per page by construction, costs no storage, and goes
away with the PTE: a page replaced from a file starts with no write history,
which is correct, because its bytes are fresh from the file.

`vm_area.ever_w` is removed; `x_ok` stays per area.

### A4.3 The invariant and the code that keeps it

**I1.** In an area with `x_ok` = 1, every page that has been writable since its
bytes were last read from the file carries `PTE_SW_EVERW`.

Why I1 holds:

- `x_ok` becomes 1 only in two places, and in both every page of the area is
  freshly read from a read-only file and mapped without write:
  - mmap of a read-only fd, `MAP_PRIVATE`, no `PROT_WRITE` (unchanged);
  - a whole-area replacement (A4.4).
- After that, write reaches a page of the area in three ways:
  - `mprotect` with `PROT_WRITE`. `vmm_protect_range` PASS 2 **sets** the bit
    on each page it grants write.
  - `MAP_FIXED` with `PROT_WRITE`. That replacement is not `xok`, so it clears
    `x_ok` for every area it touches (A3, unchanged).
  - The COW fault, which re-grants write on a page that fork made read-only.
    It **sets** the bit too. (The page was writable in the parent, so by I1 it
    already carries the bit; setting rather than carrying keeps the fault's
    own arm, F8c, apart from fork's, F8b.)

Every path that rebuilds a user leaf must carry the bit:

| Path | Today | Change |
|---|---|---|
| `map_core` | masks flags with `0xFFF \| PTE_SW_SHMEM` | the mask also passes `PTE_SW_EVERW` (fork maps the child through it) |
| `vmm_protect_range` PASS 2 | carries COW, SHARED, SHMEM, PWT, PCD | also carries `PTE_SW_EVERW`, and sets it when `flags & VMM_RW` |
| `vmm_protect_range` PASS 1b (copy before write) | keeps every non-address bit | none |
| fork, parent rewrite | `(e1 & ~VMM_RW) \| PTE_SW_COW`, keeps every bit | none |
| fork, child, writable branch | `(e1 & 0xFFF & ~VMM_RW) \| PTE_SW_COW \| NX` | also `e1 & PTE_SW_EVERW` |
| fork, child, read-only branch | `(e1 & 0xFFF) \| NX` | also `e1 & PTE_SW_EVERW` (a page written, then made read-only, then forked) |
| fork, child, `PTE_SW_SHMEM` branch | unchanged | none: a shared page is never in an `x_ok` area (an executable shared mapping is refused, F2) |
| `vmm_cow_fault` | `PRESENT \| RW \| (e & (USER \| NX))` | also sets `PTE_SW_EVERW` (it grants write) |

The fork carry is new work that the per-area flag did not need: fork copied
the `vm_area`, `ever_w` included. With the bit in the PTE, fork and the COW
fault are three new places that could drop it, so each gets an arm (F8).

`mprot_exec_ok` becomes: already executable (present and not NX), or in an area
with `x_ok` and this page's PTE without `PTE_SW_EVERW`. An absent page in an
`x_ok` area passes this test and is then refused by `vmm_protect_range` with
`-ENOMEM`, as today.

### A4.4 `x_ok` from a whole-area replacement

`fixed_replace` already computes `xok` = `MAP_PRIVATE`, a file, a read-only fd
and no `PROT_WRITE` (the L1 conditions). New: after every page of the range is
refilled and mapped, each area that the range covers whole gets `x_ok` = 1,
when `xok`.

- An area covered only in part keeps `x_ok` as it was when `xok`, and loses it
  when not (the A3 rule, unchanged).
- On `-ENOMEM` or `-EIO` part-way, nothing is set.
- This is safe because every page of a wholly covered area now holds bytes read
  from a read-only file, mapped without write, so no page has
  `PTE_SW_EVERW`: I1 holds from the start.

### A4.5 Arms (`smoke-dynlink`)

Each arm's setup calls die on failure.

| Arm | Probe | Want | On `8442c87` |
|---|---|---|---|
| F7 | two-page private mapping of a read-only fd; `mprotect(page 0, R\|W)` and a store; then `mprotect(page 1, R\|X)`, then `mprotect(page 0, R\|X)` | 0, then -13 | -13, -13: **red** |
| F8a | a page of a read-only file mapping made writable, stored to, made read-only again; fork; the child asks `mprotect(R\|X)` | -13 | -13 (green; a guard) |
| F8b | as F8a, still writable at fork (so COW in the child); the child asks X without writing | -13 | -13 (guard) |
| F8c | as F8b, and the child writes first (the COW fault) | -13 | -13 (guard) |
| M8 | a two-page anonymous writable area, stored to; `MAP_FIXED` of both pages from a read-only fd, `PROT_READ`, `MAP_PRIVATE`; then `mprotect(both, R\|X)`; and the first byte | 0, and 127 | -13: **red** |
| M8p | the same, but the replacement covers page 0 only | -13 | -13 (guard) |
| M8r | whole cover, from a read-write fd | -13 | -13 (guard) |
| M8w | whole cover, read-only fd, `PROT_READ\|PROT_WRITE` | -13 | -13 (guard) |
| M8n | whole cover, read-only fd, `PROT_READ`, neither `MAP_PRIVATE` nor `MAP_SHARED` | -13 | -13 (guard) |

The child in F8 reports one bit per sub-arm in its exit status (bit 0 F8a,
bit 1 F8b, bit 2 F8c). Any status outside 0 to 7 (the child died) fails F8 as a
whole.

**Vacuity.** F7 and M8 are red on the unfixed tree, as the vacuity rule asks.
The guards pass on it by design: they stop the new code from allowing too much.
A guard that passes on every tree proves nothing, so each guard's own mutant
must turn it red (A4.6).

### A4.6 Mutants (each red in CI on its named arm)

| Mutant | Change | Red on |
|---|---|---|
| D7f | `mprot_exec_ok` refuses when any page of the area carries the bit (the per-area record back) | F7 |
| D7g | PASS 2 does not set the bit on a write grant | F5, F7, F8a, F8b (the `mprotect` set point that these write-then-X arms use; F8c stays green because the COW fault sets the bit itself. Measured in CI run #2546; the first draft of this table also named F8c) |
| D7h | fork's read-only branch drops the bit | F8a |
| D7i | fork's writable branch drops the bit in the child | F8b |
| D7j | `vmm_cow_fault` does not set the bit | F8c |
| D7l | PASS 2 does not carry the bit on a rebuild | F8a |
| D9g | `fixed_replace` never sets `x_ok` (the A3 behaviour) | M8 |
| D9h | sets `x_ok` on any area the range touches, whole or not | M8p |
| D9i | the set ignores the fd's access mode | M8r |
| D9j | the set ignores `PROT_WRITE` | M8w |
| D9k | the set ignores `MAP_PRIVATE` | M8n |

D9h to D9k change only the set condition; the clear step keeps `xok`.

### A4.7 Cost and limits (stated)

- `dyntest.elf` is embedded in `kernel.bin`. The binding `RCU_TORTURE=1` and
  `LOCKDEP=1` builds had 7,790 B of headroom on `4f6220d` (run 45075944820).
  Measured locally on this change (not verified in CI yet): the default
  build grows one 4 KiB page, 1,712,530 B to 1,716,626 B; the `RCU_TORTURE=1`
  and `LOCKDEP=1` builds are 1,733,010 B, which leaves **3,694 B** under the
  1,736,704 B gate. The next page crossing in those builds breaches it, so a
  window raise (DDR-1183) comes before the next kernel or embedded-binary
  growth.
- `x_ok` stays per area. A partial read-only replacement of an area with
  `x_ok` = 0 still leaves it 0; only a whole-area cover sets it.
- QEMU (TCG) only, not verified on real hardware.

## Amendment 5 (2026-11-24): Part P3b designed, musl `ld.so` and `libc.so`

Ordered by #45 7111929379 item 6 (C1.6 P3b after the size-gate PR). A3.4
decided P3b's outline; this amendment checks that outline against the code it
runs, and records what was measured while building it. The design and the
code are separate commits on #166. #166 does not merge before #164
(DDR-1183 A2), which comes before any kernel growth.

### A5.1 Measured, and read from the code (`dev/phase1` = `8843b8a`)

- **A full `libc.so` is 848,080 B** (text 712,236 B, data 2,498 B, bss
  10,936 B). Measured by building musl 1.2.5 (the pinned submodule, `0784374`)
  out of tree with its own `configure` and clang 18, Linux syscall numbers.
  The NSI build may differ by a few hundred bytes.
  - That is more than `EXEC_MAX` (256 KiB). It does not matter: since P3a the
    kernel maps the interpreter page by page from the file, never through the
    exec buffer.
  - The FAT image is 64 MiB, so space is not a limit.
  - The interpreter window `[USER_PIE_TOP, USER_IMAGE_TOP)` is 8 GiB.
- **musl's `ld.so` can take one library for another.**
  - `load_library` (`ldso/dynlink.c:1173`) treats a library as already
    loaded when its `st_dev` and `st_ino` match an entry in the list.
  - The kernel's `fstat` (`kernel/syscall/sys_file.c:142`) leaves both 0.
  - `ldso` (the libc entry) never sets its own `dev`/`ino`, so they are 0 too.
    It joins the list only when a `DT_NEEDED` names `libc.so` (line 1100).
  - So any library looked up after a 0/0 entry is in the list resolves to that
    entry:
    - after `libc.so`, it resolves to libc;
    - after another library, it resolves to that library.
  - **Measured** (mutant D10, which leaves both fields 0, locally under QEMU):
    - with `libc.so` needed first, `dynmain` exits 127 with
      `lib_answer: symbol not found`;
    - with `libtest.so` needed first, it passed, because the list held only
      the program when `libtest.so` was looked up.
    - An earlier draft of this amendment said the first order also fails. It
      does not.
  - P3b must fill both fields. This is P3b's only kernel change. The gate's
    programs need `libc.so` first, and the build checks that order (P3b-4).
- **`pread` is not reached by any library this gate builds.**
  - `map_library` reads the first 896 bytes with `read`. It calls `pread`
    (lines 713 and 718) only if the program headers do not fit in that.
  - lld puts them at offset 64, and nine headers are 504 B, so they fit.
  - A new NSI `pread` would be code that no gate reaches. A3.5 left the
    choice open; this amendment takes neither option (P3b-5).
- **The other calls `ld.so` makes:** `open` (4), `read` (3), `close` (5),
  `fstat` (2), `mmap` (4), `munmap` (2), `mprotect` (1, `DT_TEXTREL`; plus
  one raw `__syscall` for RELRO, line 1426) and `readlink` (`$ORIGIN` only).
  - **NSI already has each one** with Linux's numbers for flags and errno:
    `PROT_*` 1/2/4, `MAP_PRIVATE` 2, `MAP_FIXED` 0x10, `MAP_ANONYMOUS` 0x20,
    `EACCES` 13, `ENOSYS` 38.
  - **The calling convention matches** (fourth argument in `r10`), and `mmap`
    takes six arguments (DDR-877).
  - **`struct stat` already has Linux's layout** (`kernel/include/stat.h`,
    `st_size` at offset 48).
  - **`mprotect` is per page**, so RELRO over part of a segment works.
    `PROT_NONE` is `-EINVAL`, and `ld.so` never asks for it.
  - **The mapping pattern P3a was built for** is the one `map_library` uses
    (lines 830–870): one private read-only span from the file, then
    `MAP_FIXED` per segment, then `MAP_FIXED|MAP_ANONYMOUS` for `.bss`.
  - **A `DT_TEXTREL` library makes `ld.so` call `mprotect(RWX)`.** The load
    fails on any error but `ENOSYS` (line 853). The kernel answers
    `-EACCES` (`sys_mprotect_locked`, the W^X check), so the library is
    refused.
  - **RELRO's failure test also passes `-ENOSYS`** (line 1428).
- **`munmap` here unmaps a whole area** (`sys_munmap_locked`). `ld.so` calls
  it only on a failed load and for `dlclose`, both on a whole mapping. That is
  recorded, not changed.
- **Secure mode.** `libc.secure` is set (line 1819) because the kernel passes
  no `AT_UID`/`AT_EUID`/`AT_GID`/`AT_EGID`. That only makes `ld.so` ignore
  `LD_LIBRARY_PATH` and `LD_PRELOAD`, which the gate does not use. Recorded.
- **There is no `AT_RANDOM`.** The program's stack canary then comes from
  musl's address-derived fallback (`__init_ssp`). Recorded; it is not a
  security claim.
- **The library search path.**
  - With no `/etc/ld-musl-x86_64.path`, the path is `/lib:/usr/local/lib:/usr/lib`.
  - FAT32 matches long names case-insensitively (`fat32.c`, `ci_eq`), so
    `/lib/libtest.so` finds `/LIB/LIBTEST.SO`.
  - `DT_NEEDED` `libc.so` is matched by name to `ld.so` itself (line 1195),
    with no file lookup.
- **`VM_AREA_MAX` is 64.** Three objects at about four areas each, plus the
  stack, TLS and the malloc areas, stay well under it. The count is not
  measured.

### A5.2 Decisions

- **P3b-1. Build (`tools/build_musl_so.sh`).**
  - It uses the same generated headers as `tools/build_musl.sh`:
    - `bits/syscall.h` with every Linux number offset by 4096, so it returns
      `-ENOSYS`;
    - then `syscall_overrides.h`.
  - It runs musl's own `configure` (`--target=x86_64 --disable-static`, clang)
    and `make lib/libc.so lib/Scrt1.o`, out of tree in `build/musl-so/`.
    That is musl's own source selection, flags and link line (`-shared`,
    `-Wl,-e,_dlstart`, `--dynamic-list`), so no hand-written list can drift.
  - It installs the file as `/LIB/LD-MUSL-X86_64.SO.1` (the long name
    `ld-musl-x86_64.so.1`) on the FAT image. It is not embedded in `kernel.bin`.
  - musl is third-party code, built with musl's own warning posture (ADR-023,
    as `build_musl.sh` is). Our probes stay at `-Werror`.
- **P3b-2. The shim (`syscall_overrides.h`)** gains:

  | Linux call | NSI | Note |
  |---|---|---|
  | `open` (2) | 7 `SYS_OPEN` | `O_CLOEXEC` is accepted and has no effect yet (recorded) |
  | `close` (3) | 8 `SYS_CLOSE` | |
  | `fstat` (5) | 9 `SYS_FSTAT` | layout already Linux's; P3b-3 fills `st_dev`/`st_ino` |
  | `lseek` (8) | 10 `SYS_LSEEK` | |
  | `mprotect` (10) | 97 `SYS_MPROTECT` | |

  - It already has `read`, `write`, `writev`, `mmap`, `munmap`, `exit` and
    `exit_group`. `arch_prctl` stays the overlay's direct `SYS_SET_TLS`.
  - Everything else stays `-ENOSYS`: `pread`, `readlink`, `set_tid_address`,
    `rt_sigprocmask` and the rest.
  - The five lines go in a new overlay file, `syscall_overrides_so.h`, read
    only by the `libc.so` build. The static `libc.a`, and every program
    linked with it, is byte-for-byte unchanged.
  - **How the numbers reach musl's own build:**
    - `build_musl_so.sh` builds from a symlink copy of the submodule (`cp -rs`).
      In that copy it replaces `arch/x86_64/bits/syscall.h.in` with one
      generated file:
      - each `__NR_` takes its NSI number from the two override files, or else
        its Linux number plus 4096;
      - there are no `#undef` lines, because musl's `Makefile` derives the
        `SYS_` names from the `__NR_` lines with `sed`.
    - The copy's `src/thread/x86_64/__set_thread_area.s` is the overlay's.
    - The submodule itself is never written.
- **P3b-3. The kernel: `fstat` reports the identity the kernel already has.**
  - `vfs_ident` (DDR-1178 A4.2) gives a per-volume file identity on all four
    filesystems, and `MAP_SHARED` already relies on it.
    - On FAT32 it is the directory-entry location,
      `((uint64_t)dirent_clus << 16) | dirent_off`. That is unique even for an
      empty file, which has no first cluster.
    - ext4 and SFS use the inode number; pdrive uses its slot.
  - For an `FD_VFS` fd, `fstat` sets `st_dev` = the mount id plus 1, and
    `st_ino` = `vfs_ident` plus 1.
    - Both are never 0, so they never match `ld.so`'s zeroed entry.
    - A mount with no `ident` op keeps 0/0 (none exists today; recorded).
  - This is the only kernel change. It is a few lines in
    `kernel/syscall/sys_file.c`, so `kernel.bin` grows slightly. The size is
    measured in the code PR.
- **P3b-4. Probes, all on the FAT image** (none embedded; only `dyntest.c`
  grows by a few calls):
  - `user/libtest.c` → `/LIB/LIBTEST.SO`. It contains:
    - `int lib_answer(void)` returning 42;
    - a global `int lib_var = 7`, read from the main program through the GOT
      (`R_X86_64_GLOB_DAT`);
    - a function pointer `lib_fp = lib_answer` in its data
      (`R_X86_64_64` against a symbol).
  - `user/dynmain.c` → `/DYNMAIN.ELF`:
    - built with musl's headers and `Scrt1.o`, `--dynamic-linker=/lib/ld-musl-x86_64.so.1`;
    - `DT_NEEDED` on `libc.so` first, then `libtest.so`. The build fails if
      `libc.so` is not first, because the other order cannot catch a zero
      `st_ino` (A5.1);
    - it prints with `printf` from `libc.so`.
  - `user/libtrel.c` → `/LIB/LIBTREL.SO`, linked `-z notext` so it carries
    `DT_TEXTREL`. `user/dyntrel.c` → `/DYNTREL.ELF` needs it.
- **P3b-5. `pread` stays `-ENOSYS`.**
  - A library whose program headers do not fit in its first 896 bytes fails
    to load. `ld.so` prints its own error, so it does not fail silently.
  - When a real library needs `pread`, it gets NSI 124 and its own arm.
- **P3b-6. Arm C4 is re-pointed.**
  - Its image names `/lib/ld-musl-x86_64.so.1`, which P3b installs.
  - It is re-linked to name `/LIB/ABSENT.SO`, so it keeps its meaning: an
    interpreter that cannot be opened gives `-ENOEXEC`.

### A5.3 Arms (`smoke-dynlink`, shard 8)

| Arm | Assertion | Vacuity on today's tree |
|---|---|---|
| D | `dynmain` exits 0 (`PRADYOS_DYN_DR rc=0`) and prints `PRADYOS_DYN_D answer=42 libc=1` | the interpreter file does not exist: exec fails `-ENOEXEC`; with everything but P3b-3 it exits 127 (D10, measured) |
| E | the same run prints `PRADYOS_DYN_E var=7 fp=42`: the GOT entry and the symbolic `R_X86_64_64` both resolve | the same |
| G | `dyntrel` exits 127, does not print its success line, and `ld.so` prints `Error loading shared library libtrel.so` | there is no `ld.so` to refuse the library: exec fails |
| C4 | unchanged result, `-ENOEXEC` | — |

The driver (`dyntest.c`) runs each probe with `execve` plus `wait4` and reads
its exit status. The child's output goes to the serial console, and the gate
greps it.

### A5.4 Mutants (each red in CI on its named arm)

| Mutant | Change | Red on |
|---|---|---|
| D10 | `fstat` leaves `st_dev`/`st_ino` 0 (P3b-3 reverted) | D, E, G (measured locally: `libtrel.so` resolves to libc too, so there is no `Permission denied`) |
| D5 | musl's `ld.so` skips `R_X86_64_GLOB_DAT` (in `do_relocs`) | E |
| D5b | musl's `ld.so` skips the symbolic `R_X86_64_64` | E |
| D8 | the kernel's `mprotect` allows W+X (the W^X test removed) | **F9** (measured: G stays green, see below) |
| D8b | the kernel's `mprotect` returns `-ENOSYS` instead of `-EACCES` for W+X | G (`ld.so` ignores `ENOSYS` and loads it); F too |
| D11 | the shim maps `open` to `-ENOSYS` | the build (measured: `build_musl_so.sh`'s own check that `SYS_open` is NSI 7 fails first, so D, E and G never run) |

**D8 was green on arm G (run 45364502395), and that is right, not vacuous.**
- musl's `mprotect(RWX)` covers the library's whole span, including its writable data segment.
- L1's per-page test (`mprot_exec_ok`) refuses execute on those pages, so the kernel still answers `-EACCES` without the explicit W+X test.
- `smoke-mprotect`'s W+X arm is refused the same way.

So no arm asked `mprotect` for W+X on a page L1 would allow. **Arm F9 does:**
- `dyntest` maps a fresh private page from a read-only fd. That page was never writable and has `x_ok` set.
- It then calls `mprotect(PROT_READ|PROT_WRITE|PROT_EXEC)` and requires `-EACCES`.
- Only the explicit test can refuse that, so D8 is re-run against F9.

D5 and D5b change third-party code in the mutant branch only. They show that
arm E reads the relocated values; they test nothing in our code.

Not a mutant: taking FAT32's `st_ino` from the first cluster. It is the
obvious shortcut, and no arm here can catch it, because both library files are
non-empty and have different first clusters. An empty file has no first
cluster, so two empty files would collide. That is why P3b-3 uses the
directory-entry location instead.

### A5.5 Limits (stated)

- There is still no shared text (P4, which needs C2.1). Each process reads the
  whole `libc.so` eagerly (DDR-1112).
- `dlopen` after start-up, `pread`, `$ORIGIN`, `LD_LIBRARY_PATH` and TLS in a
  library loaded later are not gated.
- `O_CLOEXEC` is ignored, so a later `execve` inherits `ld.so`'s closed fds
  (none are left open).
- QEMU (TCG) only, not verified on real hardware.

## Amendment 6 (2026-12-17): Part P4 designed, shared text pages

P4 needs only C2.1, which is done. This amendment is the design; the code
follows in its own commit.

### A6.1 Where the tree is (read from `dev/phase1` = `2932613`)

- **Library pages are copied per process.** The kernel maps the interpreter
  page by page (`elf_map_loads` with `vf`, `kernel/exec/elf.c`): one fresh
  frame per page, filled by `vfs_read`. `mmap(MAP_PRIVATE)` of a file does the
  same (`sys_mmap.c`, DDR-1112). In musl the interpreter *is* `libc.so`
  (848,080 B, 208 pages, measured on the build), so every dynamic process
  holds its own copy of libc's text and read-only data.
- **What can be shared in libc.so** (`readelf -l` on the build): three
  non-writable PT_LOADs at file offsets equal to their addresses (R at 0,
  `0x13be8` bytes; R E at `0x14000`, `0x64b12`; R at `0x79000`, `0x35974`)
  and one RW. Their whole pages are 19 + 100 + 53 = **172 pages per dynamic
  process**; each segment's partial last page and the RW segment stay copied.
- **The page cache cannot be mapped as it is.** DDR-1190 A3 caches file pages
  keyed `(mount, ident, page)`, but a `write(2)` updates a cached page in place
  (`pc_update`, `kernel/fs/vfs/vfs.c`). A frame mapped executable in one
  process would then change under it when another process writes the file.
  That breaks W^X across processes, and it breaks `MAP_PRIVATE`'s "your copy".
- **`MAP_SHARED` file objects cannot be reused either** (`shm_file_attach`,
  DDR-1178 A4). Their frames are writable through any `O_RDWR` shared mapping
  of the file, which is the same W^X problem.
- **Sharing a read-only private frame is already safe** in every path that
  touches a page, because fork already does it. Fork maps a read-only private
  page into the child as the same frame with one more reference ("share
  as-is", `vmm_cow.c`). The paths that follow handle a frame with more than one
  reference:
  - `mprotect` adding write copies the page first when the frame's reference
    count is above 1 (DDR-1202, `vmm_protect_range` pass 1b);
  - `munmap`, `MAP_FIXED` replacement and address-space teardown drop one
    reference (`ptnode_free`, DDR-1065);
  - swap never evicts a frame whose reference count is not 1 (`evict_one`,
    `swap.c`);
  - fork shares it again.
  The pass-1b copy skips `PTE_SW_SHMEM` and `PTE_SW_SHARED` pages, so a shared
  text page must carry neither.
- `pmm_incref` saturates at 0xFFFF and a saturated frame is never freed: a leak,
  never an early free. With `VM_AREA_MAX` 64 areas per process, the count
  cannot reach that on a gate VM.

### A6.2 Decision: a text cache of immutable frames

- **What it is.** A small kernel table, `kernel/fs/vfs/textcache.c`: at most
  4 entries, each the frames of one whole file of at most 256 pages (1 MiB),
  keyed `(mount, ident)`. An entry holds one reference to each frame. It is
  filled eagerly, as DDR-1112 fills a private mapping, and **never written
  afterwards by anyone**: no mapping of its frames is ever writable.
- **Who maps from it.** Only mappings that could become executable, which is
  exactly the DDR-1189 A3 `x_ok` condition: `MAP_PRIVATE`, no `PROT_WRITE`, a
  read-only fd. musl's `ld.so` opens libraries `O_RDONLY` and maps text that
  way. Three call sites:
  1. **the kernel's interpreter mapping** (`elf_map_loads` with `vf`): a page of
     a PT_LOAD without `PF_W`, whose whole page lies inside the segment's
     file-backed part, with `p_offset` and `p_vaddr` congruent modulo 4096,
     maps the entry's frame for that file page. Other pages (a segment's
     partial first or last page, any writable segment) are copied as today;
  2. **`mmap`** of a file under the `x_ok` condition: each page whose file page
     exists (index below the file's page count) maps the entry's frame; a page
     wholly past the end of the file stays a fresh zero page, as today;
  3. **`MAP_FIXED` replacement** (`fixed_replace`) under the same condition,
     which is how musl's `map_library` maps each segment after its first
     reservation.
- **How a page is mapped.** The entry's frame, `pmm_incref`'d, with
  `VMM_USER`, `VMM_NX` unless `PROT_EXEC`, never `VMM_RW`, and neither
  `PTE_SW_SHMEM` nor `PTE_SW_SHARED`. The area is an ordinary private file
  area (`v->shm == 0`), and `x_ok` is set exactly as today. Nothing else in
  the area's life changes (A6.1).
- **The EOF tail is the same.** An entry's last frame is filled up to the
  file's size and the rest is zero (`ptnode_alloc` zeroes), which is the bytes
  DDR-1112's copy gives today.
- **The read right on a cache hit.** The entry was filled with the first
  mapper's capability. A later mapper's mmap first reads the file's first byte
  through `vfs_read` with its own capability, the same check every read takes;
  a refusal fails the mmap with `-EIO`, as today's fill would. The kernel's
  interpreter mapping reads with the exec caller's filesystem capability, as
  today.
- **When the cache is skipped.** A file over 256 pages, a full table with no
  entry free to replace, an allocation failure, or a read error while filling:
  the mapping falls back to today's per-process copy. Sharing is an
  optimisation, never a new way to fail.

### A6.3 Invalidation: an entry never outlives its file's bytes

An entry is dropped, so that the next mapper reads the file again, at every
point where the file's bytes or the meaning of its key can change. Frames
already mapped stay with their mappers, which keep the bytes they mapped; that
is what today's private copy gives them too.

| Event | Where | Drops |
|---|---|---|
| `write(2)`, `pwrite`, io_uring writes, `MAP_SHARED` write-back | `vfs_write`, `vfs_write_prepaid` | that file's entry |
| `truncate` | `vfs_truncate` | that file's entry |
| unlink, rename (either name), link | `unlink_r`, `rename_r` after the driver's call returns, whatever its result, except `unlink_r`'s result 1 (a name remains; the inode keeps its identity and bytes; A6.8 item 4), and `vfs_link` once C2.2 P5 adds it | every entry of the mount |
| a key moves (an orphan, a rename) | `pc_rekey`'s only callers are `unlink_r` and `rename_r` (through `ino_orphan` and the rename's rekey), so the row above covers it | every entry of the mount |
| unmount, mount, transaction begin, commit and abort, `VFS_PC_DISCARD` | `vfs_unmount`, `vfs_mount`, `vfs_txn_*`, `vfs_pcache_probe`: the sites that call `pc_drop(mi, 0, 0)`, each called whether or not the page cache is on. A boot-time `sfs_format` runs before its volume is mounted, and a later reformat follows an unmount (DDR-967) | every entry of the mount |

- Name changes drop the whole mount's entries because a filesystem may reuse
  an identity for a new file (FAT32's directory slot, SFS's inode number).
  These operations are rare; a wrong entry would serve the old file's bytes as
  a new file's code.
- **The drops sit after the change, under the mount lock.** A drop before a
  write would let a mapper refill the entry from the old bytes before the
  write lands.
- **Which drop is the only one.** A file created in a freed identity gets its
  bytes through `write(2)`, whose drop already removes any entry at that
  identity, so the unlink drop is a second line, not the only one. A rename
  onto an existing name is different: FAT32 removes the destination first and
  hands its directory slot straight back to the renamed file
  (`fat32_rename`, DDR-958 §6), so the file under the old name's identity now
  has other bytes and no write happened. Only the rename drop covers that.
- **A fill racing an invalidation.** A drop marks every pending fill of its
  key (or mount) stale, and a stale fill is never published; a global sequence
  number raised by every drop covers the window before the fill is registered
  (A6.8 item 1). Otherwise the fill's frames are freed, the entry is
  never published, and the mapping falls back to today's per-process copy
  (A6.2). A mapper also takes its pages from one entry only: each entry carries
  a generation, and a page whose entry was dropped mid-mapping is copied from
  the file, as today. Today's page-by-page fill can read a file mid-write in
  the same way.
- **Size.** An entry records the file size it was filled at. A mapper whose
  open file reports another size does not use the entry and copies, as today.
- **Memory pressure.** `swap_frame_alloc` already calls `vfs_pcache_shrink`
  below the low watermark (DDR-1190 A3.6). It then drops the least recently
  used text-cache entry as well. That frees only frames no process maps.

### A6.4 Probe op and arms (`smoke-dynlink`, shard 8)

- **`SWAP_PROBE_SAMEFRAME` (op 14 of `SYS_SWAP_PROBE`, NSI 125)**: `(va1, va2)`
  returns 1 when both pages of the caller's address space are present and map
  the same frame, 0 when they map different frames, `-EFAULT` when either is
  absent. It never returns an address. It returns `-EPERM` unless the boot
  selected the `dynlink` probe (`probe_enabled`), so an installed system does
  not have it.
- **The probe:** `DYNSHARE.ELF`, a dynamic musl program on the FAT volume like
  `DYNMAIN.ELF`, run by `DYNTEST` through `execve`. It prints
  `PRADYOS_DYN_H<n> ...` lines.

| Arm | What it checks | Line |
|---|---|---|
| H1 | two `mmap`s of `/LIB/ld-musl-x86_64.so.1` (read-only fd, `PROT_READ \| PROT_EXEC`, `MAP_PRIVATE`) map the same frame on every page of the file | `PRADYOS_DYN_H1 shared=208 of=208` |
| H2 | the interpreter page the kernel mapped at `AT_BASE` (the first PT_LOAD, file offset 0) is the frame of the first `mmap`'s page 0 | `PRADYOS_DYN_H2 same=1` |
| H3 | a page shared before (`before=1`) gets its own frame when `mprotect` adds write (`after=0`); a byte written there is not seen by the other mapping (`other=ok`) | `PRADYOS_DYN_H3 before=1 after=0 other=ok` |
| H4 | a 2-page file `/H4.BIN` on FAT: two mappings share a frame (`before=1`); after `write(2)` changes it, a new mapping reads the new bytes (`new=ok`), the old mapping still reads the old ones (`old=ok`), and the two no longer share (`after=0`) | `PRADYOS_DYN_H4 before=1 new=ok old=ok after=0` |
| H5 | `/H5.BIN` (one page of `C`) is mapped twice (`before=1`) and unmapped; `/H5N.BIN` (one page of `D`, the same size) is renamed onto it; the renamed file has the old one's identity (`id=same`, from `fstat`'s `st_ino`), and a new mapping reads `D` (`new=ok`) | `PRADYOS_DYN_H5 before=1 id=same new=ok` |

- **Vacuity, read from the code:** on the unfixed tree op 14 returns `-EINVAL`
  (the switch has no case 14), so every arm prints a failing value. Each arm
  also asserts the sharing it depends on (`before=1`), so none can pass on a
  tree that copies.
- H1 names the page count, so the arm checks every page, not one.
- H5 relies on FAT32 giving the renamed file the destination's directory
  slot, that is, the same identity, and the two files have the same size, so
  the A6.3 size check cannot mask D9e either. The arm asserts `id=same`.
- Amended before code (the first H5 unlinked and re-created the file): the
  re-created file's bytes arrive by `write(2)`, whose drop removes the entry at
  that identity, so that H5 stayed green with the unlink drop removed.

### A6.5 Mutants (each must be red in CI on its own arm)

| Mutant | Change | Red on |
|---|---|---|
| D9 | `mmap` never uses the text cache | H1 (`shared=0`) |
| D9b | the interpreter mapping never uses the text cache | H2 (`same=0`) |
| D9c | shared text PTEs carry `PTE_SW_SHMEM`, so pass 1b skips the copy | H3 (`after=1`, `other` wrong) |
| D9d | `vfs_write` does not drop the entry | H4 (`new` wrong) |
| D9e | `rename_r` does not drop the mount's entries | H5 (`new` wrong) |

### A6.6 What changes from §4's arm H

§4 planned "a second process uses fewer than 8 new frames for its text". A
free-frame count is noisy on a gate VM: other threads allocate during the
window. H1 and H2 check frame identity instead, which is exact.

### A6.7 Limits (stated)

- The main program's own PT_LOAD pages come from the exec image buffer, not a
  file, and are still copied. Only the interpreter's and `mmap`'d pages are
  shared.
- AETHER memory accounting still charges each process for every page it maps,
  shared or not.
- **Not gated:**
  - the read-right check on a cache hit: no syscall drops a capability, so no
    arm can map without the read right;
  - the fill race (A6.3): it needs a write landing inside a fill;
  - the pressure drop (A6.3);
  - the drops at truncate, unlink, link, mount, unmount, transactions and
    `VFS_PC_DISCARD`: H4 and H5 show the write and rename drops only (the
    unlink drop is also shadowed by the write drop, A6.3);
  - the fallbacks in A6.2;
  - the four review fixes in A6.8 (the reasons are there).
- QEMU (TCG) only, not verified on real hardware.

### A6.8 Review fixes (CodeRabbit on `1631a79`, 2026-12-19)

CodeRabbit's review of #216 found three ways the code on `1631a79` departs
from A6.2 and A6.3, and one gap in A6.3 itself. Each was checked against the
code; all four are real. None needs a version bump, a trust root or a scope
change.

1. **The identity was read before any invalidation could reach the fill.**
   `tc_open` reads the file's key (`vfs_ident`) and only then registers its
   pending record. A rename that moves the open file to another key and
   finishes its mount drop between those two steps leaves no trace the fill
   checks: the fill then reads the renamed file through the moved handle and
   publishes its bytes under the old key, where a same-size file created in
   the freed slot would be served them. The same window lets a cache hit take
   an entry that another opener published for that new file. A6.3 asked for a
   sequence number recorded before the first read; the code used per-key
   pending records instead, registered too late.
   **Fix.** Every drop raises a global sequence number under the cache lock.
   `tc_open` records it, under the lock, **before** it reads the key, and
   checks it under the lock where it looks the key up. If any drop ran in
   between, the mapping does not use the cache and copies, as today (A6.2).
   The pending records stay: they cover the fill itself, after registration,
   and they are per key, so a write to an unrelated file during a 256-page
   fill does not cancel it. The sequence covers only the short window from
   the key read to the lookup, so an unrelated drop costs at most one copied
   mapping.
2. **A short read was published.** The fill accepted any non-negative
   `vfs_read` result. `ext4_read` returns the bytes copied so far when it
   reaches an unmapped block, so a page could be published with zeros where
   file bytes belong, and the interpreter mapping, whose copy path
   (`load_page`, `kernel/exec/elf.c`) rejects a short read, would map it.
   **Fix.** Each fill read must return exactly the bytes it asked for (the
   page, or the file's last partial page). Anything else discards the fill and
   the mapping copies, as today. The zero EOF tail is unchanged: the last read
   asks only for the bytes before EOF.
3. **A fill read error failed the mapping.** The fill returned `-EIO`, which
   both `mmap` callers and the interpreter mapping treat as a refusal. A
   cache miss reads the whole file, so an unreadable page the mapping never
   asked for could fail it. A6.2 already says a read error while filling
   falls back. **Fix.** A failed or short fill read returns `-EAGAIN`, a
   fallback, and frees the fill. `-EIO` stays only for the cache-hit read
   check (A6.2, the read right).
4. **A failed name operation can still change a name.** `unlink_r`,
   `rename_r` and `link_r` dropped the mount's entries only when the driver
   returned 0. FAT32's rename can write the destination's directory slot and
   then fail, and `rename_r`'s removal of a held destination can succeed
   before the rename itself fails. Either leaves an identity whose bytes
   changed with no drop. **Fix.** Once a driver's name operation has been
   called, the mount's entries are dropped whatever it returned, including
   on `rename_r`'s early return after removing a held destination. A drop is
   always safe: it costs the next mapper one fill. One result is left
   alone: `unlink_r`'s result 1 (SFS removed one of several names) returns
   before the drop, because the inode keeps its identity and its bytes, so
   no entry can serve wrong bytes (CodeRabbit review 6421709510 on #216).
   The A6.3 table row
   "after the driver's call succeeds" now reads "after the driver's call
   returns, whatever its result".

**Gating.** None of the four is gated, and each is added to A6.7's list:
1 needs a rename landing inside a few instructions of an mmap; 2 needs an
ext4 file with an unmapped block inside its size, which the test images do not
hold; 3 needs a device read error; 4 needs a driver failure part-way through
a name change. The existing arms H1 to H5 and mutants D9 to D9e still apply:
the fixes change no line those mutants change.

QEMU (TCG) only, not verified on real hardware.
