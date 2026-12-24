# DDR-1234: Argon2id and BLAKE2b

Status: design, committed before the code. Ref: checklist C3.3 (disk encryption). DDR-1144 section 4 and decision D5: the operator approved Argon2id for the disk passphrase if it passes known-answer tests before the encryption code freezes. DDR-1222 asks whether logins should use it too.

## 1. Why now

The disk encryption waits for the operator, because it creates keys (DDR-1233, question 5). The function that turns a passphrase into a key creates and stores none: the same input always gives the same output. So it can be built and tested now.

Nothing calls it yet. `kernel.bin` does not contain it and grows only by the test program's entry in the probe pack table.

## 2. What is built

| File | What |
|---|---|
| `kernel/crypto/blake2b.c`, `.h` | BLAKE2b (RFC 7693): output of 1 to 64 bytes, optional key |
| `kernel/crypto/argon2.c`, `.h` | Argon2id (RFC 9106, version 0x13). Not Argon2i or Argon2d. |
| `user/argon2test.c` | the test program. It is linked with the same two source files the kernel will use. |
| `tools/ci/argon2_ref.py` | a second implementation in Python, written from the RFC. It makes the table of expected results, and the gate has it check that table again on every run. |

How it behaves:

- **The caller supplies the memory, in equal pieces.** The page allocator gives at most 4 MiB in one piece, and the recommended setting needs 64 MiB.
- The working area, about 6 KiB (5,736 bytes), is the caller's too. A kernel stack has 16 KiB.
- It allocates nothing, does no I/O and keeps nothing between calls.
- It computes the lanes one after the other. The RFC allows any order within a slice, and the result is the same.
- **Before it returns, it wipes all of the memory and the working area.** They hold values derived from the passphrase.
- **These two files are compiled with `-O2 -mgeneral-regs-only`.** The rest of the tree is compiled without optimization, and there every 64-bit step of this code would go through the stack. The kernel build for DDR-1144 has to use the same two options, so that the tested code is the code that ships.
- Settings outside the RFC's limits are refused before anything is written: no passes, no lanes, less than 8 KiB per lane, a result shorter than 4 bytes. I also refuse a salt shorter than 8 bytes, a result longer than 64 bytes (nothing here needs one) and too little memory.

The setting for DDR-1144 is the RFC's second recommendation: 3 passes, 4 lanes, 64 MiB, a 32-byte result. That record's gate has to run it at full size. This one does not, but section 5 records how long it takes.

## 3. Gate `smoke-argon2`

Where the expected results come from: the two RFCs for A and B; for C, D and E the reference program (Ubuntu's `argon2` 0~20190702), and the Python version gives the same.

| Arm | What | Expected |
|---|---|---|
| A | BLAKE2b: the RFC's `abc` example, and the self-test from its Appendix E (four output lengths, six input lengths, with and without a key) | `abc=1 self=1` |
| B | the RFC's Argon2id example: 3 passes, 4 lanes, 32 KiB, with a secret and associated data | `tag=1` |
| C | 2 passes, 1 lane, 256 KiB | `tag=1` |
| D | 1 pass, 4 lanes, 4 MiB | `tag=1` |
| E | 1 pass, 4 lanes, 70 KiB, which has to be rounded down to 64 | `tag=1` |
| F | B again, with the memory in eight pieces in reverse order and marked words between them | `tag=1 over=0` |
| G | how many words of the memory and the working area are not zero after F | `left=0` |
| H | seven refused settings; how many words they wrote | `no=7 wrote=0` |

Could an arm pass without showing anything?

- G would pass if the memory had never been used. It looks at the memory of F, whose result was right.
- H would pass if everything were refused. B to F show that valid settings are not.
- `over` counts marked words that changed. F's result shows that the pieces between them were used.

| Mutant | Change | Red on | Stays green |
|---|---|---|---|
| AG1 | one rotation distance in BLAKE2b | A and all results | G, H |
| AG2 | Argon2's mixing step without its multiplication | B to F | A |
| AG3 | later passes overwrite a block instead of combining it with the old one | B, C, F | D, E (one pass) |
| AG4 | the block to mix in always comes from the own lane | B, D, E, F | C (one lane) |
| AG5 | the memory size is not rounded | E | B, C, D, F |
| AG6 | nothing is wiped | G | A to F, H |
| AG7 | the lower limit on memory is not checked | H `no=6` | A to G |
| AG8 | the whole first pass picks its blocks as Argon2i does | B to F | A |
| AG9 | the number of the piece is ignored | F | B to E (one piece) |

## 4. What this does not show

- **Constant time.** Argon2id picks its blocks independently of the passphrase only in the first half of the first pass. After that the choice depends on it, and someone who watches the caches at that moment could learn something. The RFC accepts this. When the disk is unlocked nothing else is running yet.
- **Copies outside the two areas.** The compiler keeps some values for a moment in registers or on the stack. Nothing wipes those, and arm G does not look at them.
- Resistance against guessing. That comes from the algorithm and the setting, not from this gate.
- QEMU (TCG) only, not verified on real hardware.

## 5. Results

QEMU (TCG) only, not verified on real hardware.

- Locally all eight arms are green, and `smoke-shell` and `smoke-probepack` (46 programs) pass.
- `kernel.bin` keeps its 1,737,360 B. The test program has 17,080 B and is in the probe pack.
- Mutants, and the time that the full setting takes: to follow.
