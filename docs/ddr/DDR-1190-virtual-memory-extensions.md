# DDR-1190: Swap, page replacement, page cache, working sets, `mlock`, huge pages (checklist C2.1)

Status: design ahead (#45 comment 6436706603, item 2). C1.3 is DONE (#103
`8d69135`), so `Needs: C1.3` is met. Amendment 1 (below) rechecks this record
against `dev/phase1` = `3890e4c` and is the design P1 is built from; where they
differ, Amendment 1 wins. Amendment 2 rechecks P1b against the P1a tree
(`a546285`); for P1b it wins over both.

## 1. Where the tree is (read from `dev/phase1` = `7981cd4`)

- **PMM.** A buddy allocator over `[16 MiB, 1 GiB)` (`kernel/mm/pmm.h`,
  ADR-003, ADR-005), orders 0-10, with a per-frame reference count
  (`pmm_incref`, `pmm_refcount_get`). CI's QEMU has 28 630 managed frames
  (`pmmtot` in the heartbeat), about 112 MiB.
- **No reclaim.** When frames run out, a COW or stack fault returns -1 and the
  thread is killed (`kernel/mm/vmm_cow.c`, "OOM -> real fault"). Nothing is
  ever written out.
- **No page cache.** FAT and SFS read and write through `blk_read`/`blk_write`
  (`kernel/drivers/blk/blk.h`) on every access.
- **4 KiB user pages only.** `kernel/mm/vmm.h` maps user memory at 4 KiB; a
  huge (PS) entry is only ever on a kernel path.
- **Memory caps exist for agents only** (`aether_mem_charge`).

## 2. Scope split

| Part | Content |
|---|---|
| P1 | Swap: an encrypted swap partition; clock (second-chance) reclaim of private anonymous pages by scanning each address space's page tables; swap entries in non-present PTEs |
| P2 | Page cache for file data, with a write-back thread for dirty pages; `fsync` and `sync` |
| P3 | Working-set control: a per-process soft limit (`memory.high`-like); reclaim takes from processes over their limit first |
| P4 | `mlock` (locked pages are never reclaimed; a limit for unprivileged processes) and 2 MiB huge pages for anonymous `MAP_HUGETLB` mappings. Today every user page-table walker refuses or skips PS entries (`vmm_user_range_ok` fails closed on them; the fork and unmap walkers skip them; P1's reclaim walker, when built, also skips them, per the candidate rule in section 2), so P4 first makes each of those walkers handle a PS entry. Until all of them do, `MAP_HUGETLB` falls back to 4 KiB pages and returns that in `mincore`-style reporting, rather than half-working |

**Why page-table scanning, not a reverse map.** A reverse map (frame to every
PTE that maps it) is the Linux way, but it adds a per-frame list to every COW
fork and every shm attach, on code that DDR-1178 has only just made correct.
Scanning each address space's page tables in clock order needs no new
per-frame state.

**The page-table walk is authoritative, not the VMA list.** `tcb.vma[]` records
only anonymous `mmap` regions; the user stack is tracked separately
(`user_stack`, `USER_STACK_TOP`) and ELF segments by the loader. So reclaim
walks every present user PTE below the kernel half, and a PTE is a candidate
only if all of these hold:

- it is user, present, writable-private anonymous memory, and its address is
  in the mmap arena (`[VMM_MMAP_BASE, VMM_MMAP_TOP)`) or the user stack
  (`[USER_STACK_BOT, USER_STACK_TOP)`). ELF image pages are excluded by
  address: today `kernel/exec/elf.c` accepts a `PT_LOAD` anywhere in
  `[USER_MIN, USER_STACK_BOT - PAGE_SIZE)`, which includes the arena, so P1
  first makes the loader refuse (`-ENOEXEC`) any `PT_LOAD` that overlaps the
  arena. With that, the range check is exact and needs no per-process segment
  list. Arm L checks the refusal;
- it carries none of `PTE_SW_SHARED` (vDSO and other frames shared across
  address spaces, never refcounted and never freed), `PTE_SW_SHMEM` (shm), or
  `PTE_SW_COW`;
- it is not a PS (huge) entry;
- its frame's reference count is exactly 1.

Anything else stays resident. That is recorded as a limit: shared and COW pages
are never swapped in P1. Arm K below checks the vDSO case.

The `PTE_SW_SHARED` exclusion is defence in depth today: every
`PTE_SW_SHARED` mapping on the tree is either read-only (the vDSO) or outside
the arena and stack (the framebuffer view at `FB_USER_VA` =
`0x87_0000_0000`, `kernel/syscall/sys_fb.c`). A mutant that removes only that
check is therefore equivalent and cannot be killed, so it is not used. Arm K's
mutant M11 removes the region, writable and marker conditions together, which
makes the vDSO page a candidate.

**Unmapping in another address space.** `vmm_unmap_range_flush(pml4, ...)`
takes a pml4, but its second pass calls `vmm_unmap(p)`, which walks
`read_cr3()`. It is correct only for the active address space, which is how
every current caller uses it. Reclaim unmaps pages of address spaces that are
not active, so P1 adds a pml4-aware `vmm_unmap_in(pml4, va)`, makes the
helper's second pass use it, and does not switch CR3 to reclaim.

## 3. Decisions (delegated; my recommendations, taken)

- **V1. Swap is authenticated encryption.** Each page is sealed with the
  kernel's AEAD (`aead_seal`/`aead_open`, `kernel/crypto/aead.h`) under a
  per-boot random key that never leaves memory.
  - **Nonce:** a 64-bit write counter, global per boot and never reused, is
    stored in the slot's metadata. The 12-byte nonce (`AEAD_NONCE_LEN`) is
    four zero bytes followed by the counter in little-endian order (bytes 4
    to 11), built by one helper that swap-out and swap-in share. No two writes
    under the key share a nonce (RFC 8439 requires that; a per-slot nonce
    would repeat when a slot is reused).
  - **Tag:** the 16-byte tag is stored with the slot's metadata (a metadata
    area at the start of the partition, 24 bytes per slot: counter and tag).
  - **AAD:** the slot index and the counter.
  - **Trusted counter:** the counter written to disk is not trusted on the way
    back. The non-present PTE holds only the slot index (15 bits for 128 MiB of
    4 KiB slots). The trusted counter lives in kernel memory, in a per-boot
    table `swap_ctr[slot]` (8 bytes per slot, 256 KiB for 128 MiB of swap),
    written when the slot is filled and cleared when it is freed: on swap-in,
    on unmapping the swapped page, and on address-space teardown. Swap-in
    builds the nonce and AAD from `swap_ctr[slot]`, never from the on-disk
    metadata. Restoring an
    older sealed page together with its older metadata therefore fails the tag
    check, as does moving a sealed page to another slot.
  - **No wrap:** at the next write after the counter reaches 2^64 - 1, swap-out
    is refused (the page stays resident), so a nonce is never reused under the
    key.
  - **Failure:** `aead_open` checks the tag before it writes plaintext. A
    failed check kills the faulting process (`SIGBUS`); the kernel does not
    map unauthenticated data and does not panic.

  After power-off the per-boot key is gone, so swap content at rest is
  unreadable to anyone. Tampering is detected only within the boot that wrote
  the slot; a later boot never reads old swap (it starts with an empty slot
  table), so it has nothing to verify. No key management is needed. Swap is not hibernation (hibernation would need a
  stored key, and is out of scope).
- **V2. What is never swapped:** kernel memory, page tables, shm, surface and
  `PTE_SW_SHARED` frames, COW pages, huge pages, `mlock`ed pages, and pages with
  a reference count above 1 (the candidate rule in section 2).
- **V3. Swap device.** A partition of type `0x82` on any block device, found at
  boot (`blk_mbr_parse`). With none present, P1 is inactive and OOM behaves as
  today.
- **V4. OOM with swap full.** The faulting process is killed, as today. The
  kernel never panics on user memory pressure.
- **V5. `mlock` limit.** 64 KiB per unprivileged process (Linux's default
  `RLIMIT_MEMLOCK`); more needs the same `RES_SCHED`-style capability DDR-1188
  K1 introduces for RT classes. Agents are refused `mlock`.
- **V6. Write-back interval.** Dirty pages older than 5 s are written back; the
  thread runs every second. `fsync` writes the file's pages and calls
  `blk_flush`.

## 4. Gate `smoke-mempressure` (probe `user/memtest.c`; a second virtio-blk disk with a 128 MiB swap partition)

| Arm | Part | Assertion | Mutant | What the mutant breaks |
|---|---|---|---|---|
| A | P1 | a process touches (free frames + 16 MiB) of anonymous memory with a pattern, then reads every page back correctly | M1 | swap-in returns a zero page |
| B | P1 | swap slots in use are above 0 after A and back to 0 after the process exits | M2 | slots not freed on exit |
| C | P1 | the raw swap partition does not contain A's pattern, and flipping one byte of a swapped-out page on disk, or restoring a slot's earlier sealed page and metadata, makes the next touch kill the process with `SIGBUS` (V1) | M3, M3b, M3c | pages written in the clear; tag not checked on swap-in; nonce taken from the on-disk counter |
| D | P1 | a shm segment mapped by two processes keeps its data through the pressure of A (V2) | M4 | shared pages reclaimed |
| E | P2 | a second read of the same file causes no `blk_read` (block-read counter unchanged) | M5 | the cache is bypassed on read |
| F | P2 | after `write` + `fsync`, the data is on the device (read raw through the block layer) | M6 | `fsync` does not write back |
| G | P3 | of two equal processes, the one over its soft limit has more pages swapped out | M23 (was M7; A4.5) | the limit is ignored by reclaim |
| H | P4 | an `mlock`ed region takes no major fault under A's pressure | M8 | locked pages reclaimed |
| I | P4 | a `MAP_HUGETLB` mapping is 2 MiB aligned and backed by one order-9 block, and every user consumer handles it: a `read()` into it succeeds (`vmm_user_range_ok`), a forked child sees its data, `munmap` returns its 512 frames, and reclaim leaves it resident | M9, M9b | the mapping falls back to 4 KiB pages silently; a walker still skips PS entries |
| J | P1 | with swap full, the allocating process is killed and a second probe still runs (V4) | M10 | the fault path panics or hangs |
| K | P1 | under A's pressure, the vDSO clock still advances in a process that has been idle (its `PTE_SW_SHARED` page was not reclaimed) | M11 | the candidate rule is reduced to "user, present, refcount at most 1" (region, writable and marker checks removed), which makes the vDSO page a candidate |

| L | P1 | an ELF probe with a writable `PT_LOAD` inside the mmap arena is refused with `-ENOEXEC` | M12 | the loader's arena-overlap check skipped |
| M | P1 | a thread pinned to CPU 1 (`SYS_SCHED_CPU`) reads a page holding pattern P1 in a loop, while reclaim on CPU 0 swaps that page out and its freed frame is reused by a sibling that writes pattern P2. The page's swap-out count is at least 1 (so the arm fails on a tree without reclaim), and every read on CPU 1 returns P1, never P2 | M13 | the reclaim unmap skips `tlb_shoot` (local `invlpg` only), so CPU 1 keeps reading the reused frame |

`smoke-mempressure` passes only when every arm A-M passes.

Every arm is checked for vacuity before it is written. A, B, C and J fail today
because there is no swap (A's process is killed at the first failed fault). E
and F fail because there is no cache. L fails because the loader accepts the
segment today, and M fails because its swap-out count is 0 without reclaim.

## 5. Risks

- **Reclaim touches every process's page tables.** It must take each address
  space's `mm` lock (DDR-1181 §3.3) and must not run in interrupt context. A
  thread faulting on a page under write-out waits on the page, not on a global
  lock.
- **TLB shootdown.** Unmapping a page another CPU may have cached needs the
  IPI shootdown. It is built (`kernel/mm/tlb.c`, `tlb_shoot`, used by
  `vmm_unmap_range_flush` and `vmm_cow.c`; merged as `5e4ccf5` per DDR-1178),
  although DDR-1177's own header still reads "design only". Reclaim is the
  first caller that unmaps pages of a process running on another CPU. Arm M
  shows that a page reclaimed while its owner runs elsewhere is refetched
  rather than read through a stale TLB entry (mutant M13 drops the
  shootdown).
- **Disk errors on swap-in** kill the process (`SIGBUS`), never the kernel.
- **OPEN-1/2/12/13.** Memory pressure changes timing on paths those defects
  live on. Any new hang or `[apfreeze]` signature is a stop.

## 6. Honesty labels

- Nothing here is built. Each part is **not verified** until its arms are
  green and its mutants are shown red in CI.
- Emulated (QEMU TCG, virtio-blk) only, and **not verified on real hardware**.
  Swap speed under TCG says nothing about real disks; no performance claims.
- This record does not close OPEN-1/2/12/13 or U1-U3.

## Amendment 1: recheck against `3890e4c` (C1.6 and C1.7 merged), before P1 is built

The body above was written at `7981cd4`. Since then, C1.3 P4 (file-backed
`MAP_SHARED`), C1.6 (user ASLR, static PIE, `PT_INTERP`, the L1 write-history
bit) and C1.7 (KASLR) have merged. This amendment rechecks each premise P1
depends on, and records six changes. Nothing here is built yet.

### A1.1 Premises that still hold

- **Shared pages are marked.** Every shared user page (anonymous `MAP_SHARED`,
  SysV, `shm_open`, file `MAP_SHARED`) is mapped `PTE_SW_SHMEM`
  (`kernel/syscall/sys_mmap.c`), so the candidate rule's `PTE_SW_SHMEM`
  exclusion covers all of them.
- **File `MAP_PRIVATE` is eager** (DDR-1112): the frame is filled from the file
  before it is mapped, and is then an ordinary private anonymous page. It is a
  candidate under the section 2 rule, and swapping it out is correct.
- **Windows outside the arena.** The PIE window `[USER_PIE_BASE, USER_PIE_TOP)`,
  the interpreter window `[USER_PIE_TOP, USER_IMAGE_TOP)` and the framebuffer
  view `FB_USER_VA` all lie below `VMM_MMAP_BASE` (`0x88_0000_0000`), so the
  arena range test excludes them.
- **The block layer** registers several devices and MBR partitions
  (`blk_register`, `blk_part_create`, `blk_mbr_parse`), so V3's `0x82` swap
  partition on a second virtio-blk disk needs no driver change.
- **KASLR** (DDR-1179) does not touch user memory. Reclaim's new printers of
  kernel code addresses unslide like every other (`kaslr_unslide`, A4.9).

### A1.2 Arm L is dropped: its premise is already enforced

Section 2 planned to make the loader refuse a `PT_LOAD` that overlaps the
arena. DDR-1189 Amendment 2 already bounds every image to
`[USER_MIN, USER_IMAGE_TOP)` (`kernel/exec/elf.c`, the "one bound for every
image" check), and `_Static_assert(USER_IMAGE_TOP <= VMM_MMAP_BASE)` pins the
layout. Arm L would pass on the unfixed tree, so it is vacuous and is not
written; mutant M12 goes with it.

### A1.3 P1 reclaims the arena only, not the stack

With user ASLR the stack is `[stack_top - USER_STACK_SIZE, stack_top)`, with
`stack_top` drawn per process (`USER_STACK_LOWEST_BOT`, DDR-1189 A1 P1-3). It is
also demand-paged (ADR-038), with an eager window of `USER_STACK_EAGER_PAGES`
because `vmm_user_range_ok` refuses untouched stack pages. **P1 drops the stack
from the candidate rule**, so a candidate must lie in
`[VMM_MMAP_BASE, VMM_MMAP_TOP)`. A stack is at most 8 MiB per process, and
leaving it resident keeps P1 out of the ADR-038 fault and eager-window logic.
This is a limit, recorded here and in the P1 PR.

### A1.4 Syscall buffers in a swapped-out page: a swap-in pre-pass

Section 2 did not consider the user-pointer path. `vmm_user_range_ok` is
ADR-022's "never allocates and never faults" check, and it returns 0 for any
leaf that is not present. After P1, a `read()` into a buffer whose page was
swapped out would therefore fail with `-EFAULT` instead of faulting the page
back in.

- **The fix leaves `vmm_user_range_ok` unchanged** and adds
  `swap_prefault(cr3, va, len)`. It brings every swapped-out page of the range
  back in before the check, under the caller's mm lock.
- **Callers.** There are seven call sites: `copyin`, `copyout` and `copyinstr`
  in `kernel/mm/uaccess.c`; `ring_frame` in `sys_io_uring.c`; and the
  three checks in `sys_thread.c`. Each calls `swap_prefault` first (A1.10
  point 2 makes this a pin taken under the mm lock). A swap-in
  that fails is handled as A1.10 point 4 says (an uncatchable termination, or the out-of-memory kill).
- **io_uring is safe under this design.** `ring_frame` resolves the ring's
  frame under the mm lock on every `io_uring_enter`, and reclaim takes the same
  lock (A1.6), so the frame cannot be reclaimed between the check and its use.
- **New arm N** (P1): a `read()` from a file into an arena buffer whose page was
  swapped out returns the full count, and the data is right. **Mutant M14:**
  `swap_prefault` is a no-op, so the `read()` returns `-EFAULT`.

### A1.5 The swap entry keeps the page's flags, `PTE_SW_EVERW` included

The L1 W^X-across-time rule (DDR-1189 A3, A4) keeps a per-page write history in
`PTE_SW_EVERW` (bit 53). `mprotect(PROT_EXEC)` on a page that was ever writable
is refused. If swap-out dropped bit 53, a written page brought back by swap-in
would look never-written, and could then be made executable. That is a W^X
bypass, so the encoding preserves every flag:

- **The entry.** A swapped-out page's PTE keeps its flag bits, `VMM_USER`,
  `VMM_RW`, `VMM_NX`, `PTE_SW_EVERW`, with `PTE_PRESENT` clear. A new marker,
  `PTE_SW_SWAP` (bit 54, free today; 52 and 53 are taken), is set, and the
  address field holds the slot index instead of a frame. A non-present PTE
  without `PTE_SW_SWAP` stays "never mapped", as today (the stack's demand
  paging relies on that).
- **Swap-in** clears the marker, sets `PTE_PRESENT` and puts the new frame in
  the address field, and changes nothing else.
- **New arm O** (P1): a page that was written, swapped out and swapped in is
  still refused by `mprotect(PROT_READ | PROT_EXEC)`. **Mutant M15:** swap-in
  rebuilds the PTE as `VMM_USER | VMM_RW | VMM_NX` and drops bit 53.

### A1.6 Every user page-table walker handles a swap entry

Each walker that skips non-present leaves would treat a swap entry as "nothing
here". That is right for some walkers and wrong for others:

| Walker | Today | With swap |
|---|---|---|
| fork (`vmm_fork_address_space_cow`) | skips non-present leaves | **would drop the page from the child.** Fork first brings every swapped-out arena page of the parent back in, under the parent's mm lock; if that cannot get frames, fork fails with `-ENOMEM`. Sharing a slot between parent and child is not built in P1 (a limit). |
| unmap (`vmm_unmap_range_flush`, `MAP_FIXED` replacement) | skips | frees the slot and clears `swap_ctr[slot]` |
| teardown (address-space free) | skips | the same: frees every slot (arm B) |
| `mprotect` | skips non-present | updates the flag bits kept in the entry, so the next swap-in maps the new protection. The L1 check reads bit 53 from the entry as it does from a present PTE (arm O covers the refusal). |
| `vmm_user_range_ok` | refuses | refuses; the A1.4 pre-pass runs first |
| `vmm_dirty_op` (`msync`) | -1 for a non-present page | unchanged: shared pages are never candidates |
| reclaim (new) | — | skips everything outside the candidate rule, and every non-present leaf |

- **New arm P** (P1): after a page of the parent is swapped out, a forked child
  reads that page's pattern. **Mutant M16:** the fork pre-pass is removed, so
  the child sees the page as unmapped and is killed.
- **Lock order.** Reclaim runs in the faulting thread, which holds its own mm
  lock, and takes other address spaces' mm locks with a try-lock. An address
  space whose lock is busy is skipped in that pass, so two reclaiming threads
  can never deadlock. The `LOCKDEP=1` build (DDR-1209) is run over arm A to
  show that no inversion is recorded.

### A1.7 Size

`kernel.bin` is 1,728,920 B against the 1,769,472 B gate, which is 40,552 B of
headroom. #72 (DDR-1182), once merged, takes 8,192 B of that (1,737,112 B on its head `1e31557`), and the
binding `RCU_TORTURE=1` build has 24,168 B before #72. P1 adds reclaim, the swap
entry, the walker changes, `swap_prefault` and the AEAD glue. The AEAD itself is
already in the tree. If P1 does not fit, the window is raised in the same PR
under a DDR-1183 amendment, as Amendments 1 and 2 did; the gate is not loosened.
The 256 KiB `swap_ctr[]` table comes from the PMM at swap-on, not from
`kernel.bin`.

### A1.8 The gate after this amendment

Arms A to K and M stand as in section 4 (A to D, J, K and M are P1). Arm L is
dropped (A1.2). P1 adds:

| Arm | Part | Assertion | Mutant | What the mutant breaks |
|---|---|---|---|---|
| N | P1 | a `read()` into a swapped-out arena page returns the full count, with the right data | M14 | `swap_prefault` is a no-op |
| O | P1 | a page written, swapped out and swapped in is still refused `PROT_EXEC` | M15 | swap-in drops `PTE_SW_EVERW` |
| P | P1 | a forked child reads a page the parent had swapped out | M16 | the fork pre-pass is removed |

**Vacuity.** Each of N, O and P needs a swap-out count of at least 1 on the
page it checks, so on a tree without swap each fails at its first step,
exactly as A does.

### A1.10 Review fixes (CodeRabbit and Codex on #172)

These five points are part of the design P1 is built from. Where they differ
from A1.4 to A1.8, A1.10 wins.

**1. Bit 54 is a software bit (Codex 4726669313; AGENTS.md: cite the SDM).**
- **Present leaf.** Intel SDM Vol. 3A, chapter 4 (4-level paging), in the
  table "Format of a Page-Table Entry that Maps a 4-KByte Page": bits 58:52
  are ignored by the processor. Bits 62:59 are protection-key bits when
  CR4.PKE = 1, and ignored otherwise. AMD APM Vol. 2, section 5.4 (long-mode
  page-translation entries), likewise leaves bits 58:52 available to software.
  Bit 54 is inside 58:52 under both manuals and does not touch the
  protection-key field. Table numbers vary between editions, so the citation
  names the table, not its number. Not checked on real hardware.
- **Not-present leaf.** With P = 0, the processor ignores bits 63:1 (the same
  chapter's "not present" entry format). So the slot index in bits 12 and up,
  and the kept flags, are never interpreted by the hardware.
- **Two non-present kinds.** A non-present leaf with `PTE_SW_DYING` (bit 11)
  is a frame awaiting its TLB-shootdown acknowledgement (DDR-1177). A
  non-present leaf with `PTE_SW_SWAP` (bit 54) is a swap entry. The two are
  never set together: reclaim does not choose a leaf that is dying, and a
  swap entry has no frame to shoot down.
- **Carrying the bit.** Like bits 52 and 53, bit 54 and the slot field are
  carried by every rebuild of a user leaf that masks flags. The only rebuild
  of a swap entry is `mprotect` (A1.6).

**2. The buffer stays resident through the copy (CodeRabbit 4726661216).**
`copyin`, `copyout` and `copyinstr` do not hold the mm lock while they copy,
so a page brought back by a bare pre-pass could be reclaimed before the copy.
The pre-pass and the check are therefore one call, made under the lock, with
a pin that reclaim honours:
- **`uaccess_pin(cr3, va, len, writable)`:**
  1. takes the mm lock;
  2. swaps in every swapped-out page of the range;
  3. runs `vmm_user_range_ok`;
  4. on success, raises `mm->uaccess_active`;
  5. releases the lock.

  `uaccess_unpin` lowers the count.
- **Reclaim** holds the target mm's lock (taken by try-lock, A1.6) and skips
  any address space whose `uaccess_active` is above zero.
- **`copyin`, `copyout` and `copyinstr`** become pin, copy, unpin. The three
  `sys_thread.c` checks use `uaccess_pin` followed at once by `uaccess_unpin`.
- **io_uring.** `ring_frame` already holds the mm lock, so it calls
  `swap_prefault_locked` (no lock taken) before its check. Reclaim needs the
  same lock, so the ring frame cannot be reclaimed while it is in use.

**3. Not under a spinlock (CodeRabbit 4726666561).** A swap-in can wait on a
disk read, so it must never run inside a spinlock. `ledger_sign`
(`kernel/syscall/sys_ledger.c`) calls `copyout` while holding
`g_ledger_lock`, which guards its `static` output buffer.
- **The rule, made explicit in the API:** a caller that copies under a
  spinlock pins the user range before it takes the lock, unpins after
  releasing it, and copies with `copyin_pinned` / `copyout_pinned`. Those
  never pre-pass, never take the mm lock, and never sleep. In every build
  they check that the **calling thread** holds a pin and that every page of
  the range is resident, and otherwise refuse with `-EFAULT`. A nonzero
  per-mm count alone could be another thread's pin, which that thread could
  drop in the middle of this copy, so the check reads a per-thread count:
  `uaccess_pin` raises both `t->uaccess_pins` and `mm->uaccess_active`, and
  `uaccess_unpin` lowers both. `t->uaccess_pins` is a new `struct tcb` field,
  with an explicit initialiser in `sched_create_state` (`kmalloc` does not
  zero). No spinlock detection is needed for any of this. The audit's fix at each site is therefore visible in the
  code, as a `_pinned` call with a pin around its lock. `ledger_sign` becomes
  `uaccess_pin(ubuf)`, `spin_lock`, `copyout_pinned`, `spin_unlock`,
  `uaccess_unpin`.
- **What the default build cannot see (a limit).** In the default build,
  `spin_lock` is a bare test-and-set (`kernel/include/spinlock.h`). It keeps
  no held-lock depth and does not mask interrupts, so a plain `copyin` or
  `copyout` cannot tell that it runs under a spinlock. A site the audit
  misses, one still using the plain call under a lock, would sleep there. Detection is in the `LOCKDEP=1` build only, the same posture
  DDR-1209 takes for lock order. Adding a held-lock count to every
  `spin_lock` in every build is rejected: it would put a cost on the hottest
  lock path to catch what the audit and the `LOCKDEP=1` gate already catch.
- **`ledger_sign`** calls `uaccess_pin(ubuf, sizeof out)` before
  `spin_lock(&g_ledger_lock)`.
- **The audit.** The P1 PR reads every `copyin`, `copyout` and `copyinstr` call
  site reached with a spinlock held, not only grep's matches, and lists each
  one here with the same fix.
  - **First pass, on `47b6f67`:** two scans found one site, `ledger_sign`
    (`kernel/syscall/sys_ledger.c`, under `g_ledger_lock`). The first scan
    looks for a copy written between `spin_lock` and `spin_unlock` in one
    function. The second looks for any of the 157 functions that reach a user
    copy through direct calls, called with a spinlock held.
  - **Still to read by hand in P1a:** calls through function pointers (file
    and fd ops, the syscall table) made with a spinlock held, and locks taken
    by macros or by helpers that return holding them.
- **The detector.** In the `LOCKDEP=1` build, a plain `copyin`, `copyout`
  or `copyinstr` reached with a spinlock held (DDR-1209 `ld_held`) records a
  lockdep report and refuses with `-EFAULT`, without swapping in. It fires
  whether or not the range is resident, so a missed site is found on any
  run that reaches it. `smoke-lockdep`
  forbids the report, so a missed site that meets a swapped-out page turns
  that gate red.
- **Mutant M14c:** `ledger_sign` goes back to an unpinned plain `copyout`
  under `g_ledger_lock`, and the `LOCKDEP=1` run of arm N3 must show the
  report.
- **Lock order.** A copy made while holding a `kmutex` now takes the mm lock
  after it. `mmap` of a file holds the mm lock and then reads the file, so
  the `LOCKDEP=1` run (A1.6) is also the check for an inversion between file
  locks and the mm lock. An inversion found there is fixed the same way, by
  pinning before the outer lock.

**4. What a failed swap-in does (CodeRabbit 4726661220).** A1.4's "as an
unmapped page does today" is withdrawn. The pre-pass and a ring-3 fault
behave the same:
- **A failed tag check or a disk error terminates the process, whatever its
  signal disposition** (CodeRabbit 4726935818). This kernel defines no
  `SIGBUS` (`kernel/proc/signal.h` has a minimal set). A catchable signal
  would let a process with a handler carry on with a page the kernel could
  not authenticate, so V1's and section 5's "`SIGBUS`" means this in P1:
  - the kernel logs `[swap] integrity FAIL pid=... slot=...`, or
    `[swap] read FAIL pid=... slot=...` for a disk error;
  - it then terminates the process through the `SIGKILL` path, which cannot
    be caught or blocked (`SIG_UNMASKABLE`, DDR-1090);
  - the syscall that met it returns `-EFAULT`, but the process is killed at
    the next yield point, before ring 3 can use the result.

  Adding `SIGBUS` itself, with an exit status that names it, is outside P1.
- **No frame** is V4's out-of-memory case: the process is killed, as a ring-3
  fault with no frame is today (`vmm_stack_fault`).

**6. `munmap` of a range a pinned copy is using (CodeRabbit 4726935813).**
The pin protects **frames from reclaim only**. It does not protect the
mapping. A sibling thread's `munmap` (or `MAP_FIXED` replacement) takes the mm
lock, which the `_pinned` copies do not hold, and proceeds as it does today:
- `vmm_unmap_range_flush` first clears `PTE_PRESENT` and tags the leaf
  `PTE_SW_DYING`. It then runs one `tlb_shoot`, and frees the frame only after
  every CPU has acknowledged it (DDR-1177).
- So a copy running on another CPU keeps reading the old frame until its TLB
  entry is shot down. Its next access then faults to `uaccess_copy_fault` and
  returns `-EFAULT`. It never reaches a frame that has been freed and reused.
  A copy running with interrupts masked delays the acknowledgement, and the
  frame is freed only after the copy ends.
- This is the same race a sibling `munmap` has with a plain `copyin` today, a
  program's own error, with the same `-EFAULT` result. P1 adds nothing to it,
  and `munmap` neither waits for nor refuses a pinned range.
- **Pin accounting is untouched by `munmap`.** The pin is per thread and per
  address space, not per range, so an unmapped range leaves no pin behind
  (`uaccess_unpin` is still called by the copier).

**7. Gate additions.**

| Arm | Part | Assertion | Mutant | What the mutant breaks |
|---|---|---|---|---|
| N2 | P1 | through probe-only ops of a new syscall (`SYS_SWAP_PROBE`, NSI 125, verified free in `kernel/syscall/syscall.h` when built): pin a resident arena page with `uaccess_pin`, then ask reclaim to evict exactly that page while the pin is held. The page's swap-out count must be unchanged and the op must report `skipped=pinned`. Then unpin and ask again: this time the count must rise by 1, so the arm cannot pass on a tree where reclaim never evicts | M14b | reclaim ignores `uaccess_active`, so the first eviction succeeds while the page is pinned |
| N3 | P1 | under `LOCKDEP=1`, the probe swaps out the page of its own buffer `ubuf`, then calls `ledger_sign(ubuf)`. The call returns `LEDGER_MSG_BYTES`, the data matches, and no copy-under-spinlock report is recorded | M14c | `ledger_sign` uses an unpinned plain `copyout` under `g_ledger_lock`: a report, and `-EFAULT` |
| C2 | P1 | a probe that has installed a handler for every catchable signal calls `read()` into a buffer whose page fails the tag check. It is killed: `[swap] integrity FAIL` is logged and its handlers never run. It does not get `-EFAULT` and continue | M3d | the pre-pass maps a tag failure to a plain `-EFAULT` |

**Vacuity.** N2's second eviction must raise the page's swap-out count, so N2 fails on a tree without reclaim. N3
needs the swap-out count of `ubuf`'s page above 0 before the call. C2 needs a swapped-out page whose sealed copy was corrupted. Each
condition fails on a tree without swap.

### A1.11 P1 is built in two PRs, P1a and P1b

P1 as A1.1 to A1.10 describe it is too large for one reviewable PR: the swap
entry, five walkers, the pin API and its call sites, the AEAD store, a swap
device on a second disk, reclaim, and about sixteen arms. It is split so each
half is gated on its own.

- **P1a, the swap entry and everything that must handle it.** Swap-outs come
  from `SYS_SWAP_PROBE` (NSI 125), not from memory pressure. The probe's ops
  are:
  - swap out one named arena page;
  - pin and unpin;
  - ask reclaim to evict one named page (P1a's "reclaim" is that single
    eviction, with the candidate rule and the pin check);
  - corrupt a slot's sealed copy;
  - read a page's swap-out count.

  The store is a small RAM array of sealed slots, sealed with the AEAD exactly
  as V1 says: nonce from the counter, the trusted `swap_ctr[]`, AAD of slot and
  counter. Only the backend differs from P1b.

  P1a carries:
  - `PTE_SW_SWAP` and its encoding (A1.5, A1.10 point 1);
  - the swap-in fault path;
  - the fork pre-pass, unmap, teardown and `mprotect` handling (A1.6);
  - `uaccess_pin`, `copyin_pinned`/`copyout_pinned`, the `tcb` field, the seven
    call sites, the `ledger_sign` fix, the audit and the `LOCKDEP=1` detector
    (A1.10 points 2, 3, 6);
  - the uncatchable termination (A1.10 point 4).

  Its gate is `smoke-swapent`, arms N, N2, N3, O, P, C2, and the tamper half of
  C (a corrupted slot kills the touching process), with mutants M14, M14b,
  M14c, M15, M16, M3b, M3c and M3d.
  - **Vacuity:** every arm first needs a probe-made swap-out, which a tree
    without P1a cannot make.
- **P1b, the device and reclaim.** It adds:
  - the `0x82` partition on a second virtio-blk disk (V3);
  - the disk backend behind the same store interface;
  - clock reclaim triggered by a failed frame allocation, with try-locks
    (A1.6) and `tlb_shoot` (arm M).

  Its gate is `smoke-mempressure`, arms A, B, C (the at-rest half: no pattern
  in the raw partition), D, J, K and M, with mutants M1, M2, M3, M4, M10, M11
  and M13. The probe store stays in the tree for P1a's arms.

### A1.12 P1a as built: what the code adds beyond A1.4 to A1.11

These points were found while building P1a, from the tree at `5a7a0d0`. They
are design, recorded before the code that implements them.

**1. An eighth swap-in site: `fx_key` (`kernel/proc/futex.c`).** A1.4 counts
seven call sites. `fx_key` also resolves a user PTE under the mm lock, and
refuses a page that is not present with `-EFAULT`. A futex word in a
swapped-out arena page (a `pthread_mutex_t` in `malloc` memory) would then
fail `FUTEX_WAIT` and `FUTEX_WAKE`. `fx_key` calls `swap_prefault_locked` on
the word first. It holds the mm lock already, so no pin is needed: reclaim
takes the same lock. No other caller of `vmm_resolve`, `vmm_resolve_pte` or
`leaf_pte` reads a user page that can be swapped:
- `elf.c` reads a fresh exec image;
- the `munmap` test in `sys_mmap.c` checks `PTE_SW_SHMEM`, which a swap
  entry never carries;
- `mprot_exec_ok` reads bit 53 from the entry, as A1.6 requires;
- the remaining callers are boot probes.

**2. The ordering of a swap-out.** The probe's swap-out holds the mm lock
throughout:
1. Check the candidate rule.
2. Refuse when `mm->uaccess_active` is nonzero (`skipped=pinned`).
3. Allocate a slot and take the next counter value.
4. Replace the PTE with the swap entry. The present bit is now clear.
5. Run one `tlb_shoot`.
6. Seal the frame into the slot.
7. Free the frame.

Sealing after the shootdown means no thread can write the page between the
seal and the PTE change. A sibling thread that touches the page in that
window faults, and waits for the mm lock in the swap-in path.

**3. `munmap` and `MAP_FIXED` replacement.** `vmm_unmap_range_flush` skips a
non-present leaf in pass 1, and pass 2 handles only `PTE_SW_DYING` leaves. A
swap entry would therefore stay in the page table after `munmap`, and a later
mapping at the same address could swap the old page back in. So pass 1 frees
a swap entry's slot and rewrites the leaf as `PTE_SW_DYING` with address 0.
Pass 2 then clears it and reclaims empty tables after the shootdown, as it
does for every other leaf. Nothing is passed to `free_fn`, because the
address is 0.

**4. `mprotect` (`vmm_protect_range`).**
- Pass 1 accepts a swap entry as a user page.
- Pass 1b (copy before adding write) skips it, because the page has no frame
  to share.
- Pass 2 rewrites the kept flags and keeps the entry not present, with
  `PTE_SW_SWAP` and the slot index.

**5. Teardown.** `free_subtree` frees the slot of every swap entry it meets.

**6. Pins and thread exit.** A thread that exits while it holds a pin (a
probe that pinned and never unpinned) leaves `mm->uaccess_active` raised. Its
address space would then never be reclaimed again. So `sched_exit_common`
subtracts the exiting thread's `uaccess_pins` from its mm's
`uaccess_active`.

**7. Termination, per A1.10 point 4.**
- **A failure in the ring-3 fault path** logs `[swap] integrity FAIL`, then
  calls `sched_exit(-1)`, the call `signal_deliver` makes when it honours
  `SIGKILL`. Signals are delivered only at syscall exit and at the timer
  interrupt's return to ring 3. A fault path that only raised `SIGKILL` would
  return to ring 3, re-fault on the same entry, and fail the tag check again
  until the next tick.
- **A failure in a pre-pass** (a syscall) raises `SIGKILL` on the calling
  thread, and the syscall returns `-EFAULT`. `signal_deliver` honours the
  `SIGKILL` at syscall exit, before ring 3 runs, and `sched_exit` ends every
  thread of the group.
- The `FAIL` line is printed once per slot.

**8. Signal delivery may now sleep.** `signal_deliver` builds an
`SA_SIGINFO` frame with `copyout`, so it may now sleep on the mm lock or
swap the frame's page in. One of its two call sites is the timer interrupt's
return to ring 3. That path already switches away, through `sched_tick` after
the EOI and through `sched_exit`. The interrupted frame is a ring-3 frame, so
the thread holds no kernel lock. Sleeping there uses the same switch.

**9. `SYS_SWAP_PROBE` (NSI 125).** `a1` is the op and `a2` a page address in
the caller's own arena. Every op acts on the caller's own mm only.

| Op | Effect | Returns |
|---|---|---|
| 0 `EVICT` | the single eviction of P1a's reclaim: candidate rule, then the pin check, then the swap-out of point 2 | 0 swapped, 1 `skipped=pinned`, `-EINVAL` not a candidate, `-ENOSPC` store full, `-EOVERFLOW` counter exhausted |
| 1 `PIN` | `uaccess_pin(a2, a3, 1)` | 0 or `-EFAULT` |
| 2 `UNPIN` | `uaccess_unpin()` | 0 |
| 3 `CORRUPT` | flips one byte of the sealed copy of `a2`'s slot | 0, or `-EINVAL` if `a2` is not swapped out |
| 4 `COUNT` | the page's swap-out count | the count (0 if never swapped out) |
| 5 `STATE` | whether `a2`'s leaf is a swap entry | 1 or 0 |
| 6 `SNAP` | copies `a2`'s slot (the sealed copy, its tag and its stored counter) aside | 0, or `-EINVAL` if `a2` is not swapped out |
| 7 `RESTORE` | puts the copy from `SNAP` back into `a2`'s current slot: a replay of an earlier sealed page with its earlier metadata | 0, or `-EINVAL` |

`SNAP` and `RESTORE` exist for arm C's replay half and mutant M3c ("nonce taken
from the on-disk counter"). So the RAM store keeps, next to each sealed copy,
the counter value it was written under: the store's copy of V1's on-disk
metadata, which swap-in never reads. Replaying an earlier copy then fails the
tag check, because swap-in uses the trusted `swap_ctr[slot]`. Under M3c it
would succeed.

A1.11's "swap out one named page" and "ask reclaim to evict one named page"
are the same op in P1a, because P1a's reclaim is exactly that single
eviction. The page counts live in a 32-entry table keyed by address space and
page. An entry is freed when its address space is torn down.

**10. The RAM store.**
- 32 slots. Each sealed copy is one PMM frame, taken at swap-out and freed
  when the slot is freed.
- `swap_ctr[]`, the tags and the slot bitmap are static. They come to about
  1 KiB of BSS, which `kernel.bin` does not contain.
- The key comes from `rng_bytes` at the first swap-out. If that fails,
  swap-out is refused with `-EIO`.
- The store's spinlock covers only slot allocation, freeing and the counter.
  Sealing and opening run outside it, under the mm lock.
- P1b puts the disk backend behind the same five store calls: allocate, write
  sealed, read sealed, free, corrupt.

**11. The gate as built.**
- **`smoke-swapent`** boots the shipped kernel once, in a CI shard. The probe
  `user/swaptest.c` runs one process per role:
  - MAIN runs arms N, N2, O, P and U;
  - TAMPER (one flipped byte), REPLAY (the slot's earlier copy and metadata put
    back) and C2 (a handler on every catchable signal, then `read()` into the
    page) are each meant to be killed;
  - LEDGER is sovereign and runs arm N3.
- **The kills are checked per process.** `tools/ci/swapent_check.py` requires
  `[swap] integrity FAIL` lines for three distinct pids after the first
  `armed` line, so a kill for another reason does not pass. `SURVIVED` and
  `HANDLER` lines are forbidden.
- **Arm U** is new: after a swapped-out page is unmapped, a `MAP_FIXED`
  mapping at the same address reads zeros (point 3).
- **Arm O** uses a private mapping of a read-only file. That page may become
  executable, so the refusal depends on bit 53 alone. On an anonymous page,
  `mprot_exec_ok` refuses whatever bit 53 says, and mutant M15 would pass. The
  arm checks the refusal twice: on the swap entry, and after swap-in.
- **N3's `LOCKDEP=1` half runs in `smoke-lockdep`.** CI's shard rule is that
  no shard gate rebuilds the kernel. `smoke-lockdep` already boots the
  `LOCKDEP=1` kernel in a flag-gate job of its own, so it gains the `swap`
  probes, `QEMU_RNG=1` for the swap key, the N3 line, and the forbidden
  `[uaccess] copy under spinlock`. Mutant M14c is run against `smoke-lockdep`.

**12. Found on #174, before merge.**

- **A second copy under a spinlock: the ring-3 trap report (`kernel/idt.c`).**
  - **How it was found.** On `c616f6b`, `smoke-lockdep` (CI run 46318498591) printed `[uaccess] copy under spinlock depth=1` 72 times. Each time it came twice, just before a `[trap] user #PF … killing process` line.
  - **The mechanism.** The report reads 16 bytes at the faulting `rip`, and 16 bytes at the start of its page, with plain `copyin`. Both reads ran after `console_line_trylock` had taken the console line lock (DDR-963, DDR-1210).
  - **The consequence.** Since point 2, a plain copy may take the mm lock, and sleep on it, to swap a page in. So the default build could sleep while holding a spinlock.
  - **Why the A1.10 audit missed it.** It followed callers of `spin_lock`, and this lock is taken through `console_line_trylock`. The `LOCKDEP=1` detector caught it, which is the case it exists for.
  - **The fix.** Both reads move above the trylock, into local buffers; the report is still written by one `kwrite`. A ring-3 fault holds no kernel lock: the COW branch above it already sleeps on `mm_lock` in the same path. So the plain copy, and its pin, are allowed there.
  - **Gate.** No new arm is needed. `smoke-lockdep` already forbids the report line, and every boot that kills a ring-3 process reaches this path, `WXVIOL` among them. Reverting the fix turns it red; mutant M17 does exactly that.
- **An unbounded walk in `swap_prefault_locked` (Codex on #174).**
  - **The defect.** The walk ran before the user-range check. With `va = 0` and `len = SIZE_MAX`, passed through `SYS_SWAP_PROBE`'s `PIN`, `va + len` does not wrap past `va`, so the overflow guard passed. The page loop then ran until its counter wrapped to 0, and never ended.
  - **The fix.** The walk covers only the part of the range inside the mmap arena, the one region a swap entry can be in (A1.3). A range that wraps, or that leaves the user range, is not walked at all; `vmm_user_range_ok` refuses it next.
  - **Arm N4.** `PIN` with `va = 0` and `len = -1` returns `-EFAULT` while a swap entry is live.
  - **Mutant M18.** The old bound is put back, and the probe hangs, so N4's line never prints.

**13. Two more fault-path defects (CodeRabbit on #174).** Both are introduced by P1a's swap-in block in `kernel/idt.c`, which runs before the stack-growth block.

- **CR2 was read twice.** The swap-in block reads CR2, then takes the mm lock, and may sleep. The stack-growth block then read CR2 again. A sleep lets another fault on the same CPU overwrite CR2 (DDR-1181 §3.3 records why it is read before the lock). So the second read could grow the wrong page, or kill the process. The fix reads CR2 once, before both, and passes the saved value to each resolver.
- **A fault another thread had already resolved killed the process.** Two threads touch the same swapped-out page. The first swaps it in under the mm lock. The second then gets 0 from `swap_in_locked`, because the leaf is present. It used to fall through to stack growth, which refuses an arena address, and it was killed. The fix: under the same hold of the mm lock, a not-present fault whose leaf is now present and user is retried. Any other leaf stays fatal. Stack growth already handles its own version of this race.
- **The walk skips empty tables.** `swap_prefault_locked` and `swap_in_all_locked` now share one walker. It steps over an absent PML4, PDPT or PD entry whole, rather than page by page (CodeRabbit's note on the cost of an in-arena range). So a large pin over unmapped arena space costs one step per absent table.

Not gated, stated: the CR2 reuse and the concurrent resolve both need two threads faulting on one CPU or one page at the same instant, which no gate can schedule. They are fixed by construction and reviewed.

### A1.9 Honesty labels

Unchanged from section 6. P1a (A1.11, A1.12) is being built on branch
`c21-p1-swap`; nothing else in this amendment is built. It closes no open
defect (OPEN-1/2/12/13, U1-U3). QEMU (TCG) only, not verified on real hardware.

## Amendment 2: P1b rechecked against the P1a tree (`a546285`, #174), before P1b is built

P1b (A1.11) adds the swap device and reclaim. This amendment checks each P1b
premise against the tree P1a leaves, and records the decisions the tree forces.
Where it differs from section 3 or Amendment 1, it wins. Nothing here is built.

### A2.1 Premises that hold

- **The partition is found by the existing parser.** `blk_mbr_parse` and
  `blk_part_create` exist (`kernel/drivers/blk/blk.h:42-44`,
  `blk_part.c:61,97`, DDR-1143 §4.1). Swap-on takes the first type-`0x82`
  entry on any registered device and registers it as a sub-device. When it
  runs is changed (A2.5).
- **A second virtio-blk disk is supported.** The driver keeps up to
  `VBLK_MAX` = 8 instances (`virtio_blk.c:31`), the same as `BLK_MAX`.
- **A swap write needs no new frame.** Every request slot owns a DMA bounce
  allocated once at probe (`virtio_blk.c:728`, DDR-1208 D1). A caller waits
  for a free slot by sleeping; nothing on the write path allocates. So
  reclaim under memory pressure cannot fail for want of the frame it is
  trying to free.
- **The swap entry has room.** P1a's entry keeps the slot index in the
  address field (`SW_ADDR`, bits 51:12, 40 bits). A 128 MiB partition has
  32,768 slots.

### A2.2 Where reclaim runs: a user-frame allocator, not the PMM

A1.6 says reclaim runs in the faulting thread. The tree narrows where that
thread is.

- **Anonymous `mmap` is eager.** It allocates every page at `mmap` time
  (`sys_mmap.c:490`, and `:333` for a file-backed private mapping), not on
  first touch. So under pressure the first failure is inside the syscall, not
  in a page fault.
- **`ptnode_alloc` cannot reclaim.** It also makes page-table nodes and kernel
  buffers (23 call sites, `vmm.c`, `shm.c`, `sys_io_uring.c`, `elf.c` and
  `main.c` among them). `pmm_alloc_page` has 137 callers, some under
  spinlocks. Reclaim takes mm locks and sleeps on I/O, so neither may call it.

**Decision.** P1b adds `swap_frame_alloc()`. It calls `ptnode_alloc`, and on
failure runs one reclaim pass and retries once. It is used at the five sites
that allocate a user data frame. Each runs in process context and holds only
the caller's own mm lock:

| Site | Path | Lock held |
|---|---|---|
| `sys_mmap.c:490` | anonymous `mmap` | own mm (`sys_mmap`, line 840) |
| `sys_mmap.c:333` | file-backed private `mmap`, `MAP_FIXED` replacement | own mm |
| `vmm_cow.c:135` | COW copy | own mm (fault path, A1.12 point 13) |
| `vmm_cow.c:178` | stack growth | own mm (fault path) |
| `swap.c:264` | swap-in, which fork's pre-pass also uses | own mm |

Every other allocation fails with `-ENOMEM` under pressure, as today:
page-table nodes, shm segments, ELF loading, pipe and `io_uring` buffers. That
is a recorded limit.

**The batch.** Because page-table nodes do not reclaim, one pass frees up to
32 frames (`SWAP_RECLAIM_BATCH`), not one. That way the page-table node the
next mapping may need is also there. The pass ends early once the batch is met,
or after one full turn of the clock.

**Reclaiming the caller's own mm.** Arm A is one process paging against
itself, so reclaim must take pages from the caller's own mm. That is unsafe in
two places: walks that swap many pages in, one after another, under the mm
lock.

- **The syscall pre-pass** (`swap_prefault_locked`, A1.4). Swapping in page 2
  may run reclaim, which may evict page 1 again. `vmm_user_range_ok` then
  refuses a valid buffer, and the syscall returns `-EFAULT`.
- **Fork's pre-pass** (`swap_in_all_locked`, A1.6). A page evicted behind the
  walk is still a swap entry when fork copies, so the child loses it. That is
  mutant M16's defect, live.

**Decision.** A per-mm hold count, `rc_hold`, is raised for the whole walk and
dropped when it ends. Reclaim skips a mm with a hold, as it skips a pinned mm
(`uaccess_active`), and takes from other address spaces instead. A
single-page swap-in (the fault path) holds nothing, so its own mm stays
reclaimable. The pin (A1.10) already keeps the range resident once the
pre-pass is over.

### A2.3 The clock needs a list of address spaces

The tree has no list of address spaces. `struct mm` (`kernel/mm/mm.h:24`)
has none, and the scheduler's ring holds threads, several of which may share
an mm.

**Decision.**
- **A ring of mms.** `mm_create` links each mm into a global ring under a
  spinlock, and the destroying `mm_put` unlinks it. Reclaim takes a mm off the
  ring only with a get-unless-zero on `refs`, so it never revives a mm being
  destroyed.
- **The clock.** The hand is a ring position plus a per-mm cursor (a VA in the
  arena).
- **Second chance.** A candidate leaf with the accessed bit (bit 5) set has it
  cleared and is passed over once; a clear bit is evicted. The bit is cleared
  without a TLB flush. Intel SDM Vol. 3A §4.8 allows a processor that still
  caches the translation not to set the bit again. A hot page can therefore
  look cold and be evicted early. That costs performance, never correctness,
  because eviction itself always shoots the entry down (A1.12 point 2).
- **Locking.** Each target mm is taken with a new `kmutex_trylock`; the
  caller's own mm is already held and is scanned without one. A busy mm is
  skipped for that pass, and a pinned mm (`uaccess_active`) is skipped as in
  P1a.
- **Why two reclaimers cannot deadlock.** A thread blocks on one mm lock
  only, its own; every other mm is a try-lock that never waits (A1.6). The
  lock-order checker (DDR-1209) cannot show this: it gives classes to
  spinlocks only, and sees a kmutex only through its inner `lk`. A try-lock
  takes and drops that `lk` exactly as `kmutex_lock` does
  (`kernel/proc/kmutex.c:9-17`), so it gives the checker nothing new.

### A2.4 The disk layout: counter and tag stay in memory

V1 put the counter and tag in a metadata area on the partition. P1b keeps both
in memory, as P1a's RAM store does.

- **What is in memory.** The trusted counter (8 B per slot) and the tag
  (16 B per slot) come from the PMM at swap-on: 768 KiB for 32,768 slots,
  plus a 4 KiB slot bitmap.
- **What is on disk.** Each slot on the partition is exactly the 4 KiB sealed
  page, eight sectors at `slot * 8`.

Why the change:
- **No shared sectors.** No 512-byte metadata sector is shared between slots,
  so no read-modify-write races between concurrent swap-outs.
- **One I/O per slot.** Every I/O is one aligned 8-sector request.
- **Nothing to tamper with.** The disk holds no metadata an attacker could
  rewrite.

Arm C's checks are unchanged:
- a flipped byte on disk fails the tag;
- an earlier sealed page written back fails, because the nonce and AAD come
  from the current trusted counter;
- the raw partition holds no plaintext.

Seal and open use one order-0 I/O buffer per swap-on. A kmutex guards it, so
swap I/O is serialized; that is a recorded limit.

### A2.5 One store interface, two backends

P1a's five store calls (allocate, write sealed, read sealed, free, corrupt;
A1.12 point 10) stay as they are. Swap-on selects the disk backend when it
finds a `0x82` partition; otherwise the RAM store stays in use.
- `smoke-swapent` attaches no swap disk, so its arms keep testing the RAM
  store.
- `smoke-mempressure` attaches one, so `SYS_SWAP_PROBE`'s ops act on the disk
  there. `CORRUPT` writes a flipped byte to the slot's sectors.

**Swap-on is asked for, not done at boot (amends V3).** V3 found the
partition at boot. Doing so would read sector 0 of every disk on every boot of
every gate. Some gates fill all virtio-blk request slots on purpose (the
DDR-1156 slot-wait selftest), and DDR-768 reads the highest block index. One
gate's feature would change every gate's I/O.

So swap-on is a new probe op, `SWAP_PROBE_SWAPON` (8), as Linux has
`swapon(2)`.
- **Privilege.** It is refused with `-EPERM` unless the caller is sovereign
  (`is_sovereign`), because it changes global state.
- **Once per boot.** A second call returns `-EBUSY`.
- **What it does.** It scans the devices registered at that moment for a
  `0x82` entry, registers that partition as the highest index, allocates the
  tables and switches the backend. `-ENODEV` when no such partition exists.
- **No live RAM slots.** It is refused with `-EBUSY` while any slot is live,
  so a slot index never belongs to both stores (A2.9).

`memtest` calls it first. No other gate calls it, so no other gate's boot or
I/O changes.

### A2.6 Size

The binding `RCU_TORTURE=1` build has 32,360 B of headroom (DDR-1183 A3).
P1a's whole `swap.o` is 6,517 B of text, probe included (measured locally on
`a546285`). P1b adds:
- the disk backend;
- the reclaim pass;
- the mm ring and `kmutex_trylock`.

Estimated at 4 to 8 KiB [not verified]. If it does not fit, the window is
raised under a DDR-1183 amendment, as A1.7 says. The 768 KiB of tables come
from the PMM, not from `kernel.bin`.

### A2.7 The gate: `smoke-mempressure`

- **The machine.** The runner sets no `-m` today, so the guest has QEMU's
  default 128 MiB (only the NUMA gate sets 512M). The gate keeps that, adds
  two CPUs for arm M, and attaches one more virtio-blk disk. That disk is a
  128 MiB raw image whose MBR has one type-`0x82` entry, written by a build
  script with `blk_mbr_set`'s layout. No `mkfs` is needed.
- **The arms** are A, B, C (the at-rest half), D, J, K and M, with mutants
  M1, M2, M3, M4, M10, M11 and M13, as A1.11 lists.
- **Vacuity.** Each arm is checked before it is written. A, B and J need a
  disk swap-out, which a tree without P1b cannot make: A's process is killed
  at its first failed `mmap`. M needs a swap-out count above 0.
- **Lock order.** The `LOCKDEP=1` build is run over arm A. It shows that
  reclaim adds no spinlock inversion and no user copy under a spinlock; the
  mm locks are covered by the argument in A2.3, not by the checker.

### A2.9 P1b as built, step 1 (the store, the ring and reclaim)

Recorded before the code commit that carries them.

1. **SWAPON refuses while a slot is live** (A2.5 corrected). The RAM store
   cannot keep its slots past swap-on: the PTE holds only a slot index, so one
   index would name a slot in both stores.
2. **The tables are about 1 MiB**, not 768 KiB (A2.4). Per slot:
   - the trusted counter, 8 B;
   - the tag, 16 B;
   - the store's counter copy that SNAP and RESTORE use, 8 B;
   - the fail-once flag, 1 B.

   That is 33 B per slot, so 1,081,344 B for 32,768 slots, in four PMM blocks
   taken at swap-on. There is no separate bitmap: a zero counter marks a free
   slot, as in P1a.
3. **Two more probe ops.**
   - `SWAP_PROBE_INUSE` (9) returns the live slot count, for arm B.
   - `SWAP_PROBE_WATCH` (10) starts a zero count for one page, for arm M.

   A reclaim eviction only adds to a count that a probe eviction or WATCH has
   started. Otherwise arm A's thousands of evictions would use up the 32
   entries before arm M's page gets one.
4. **Slot choice.**
   - The RAM store keeps P1a's lowest-free rule. Arm C's replay depends on a
     page that is swapped in and out again reusing its slot. A rotating hint
     broke it locally: REPLAY's RESTORE returned `-EAGAIN`, and
     `smoke-swapent` failed.
   - The disk store starts its search at a rotating hint.
5. **An eviction that races swap-on.** The backend is read before the store
   lock is taken and checked again under it. If swap-on ran in between, the
   eviction returns `-EAGAIN` and changes nothing.
6. **A failed disk write maps the page back.** The page was not present, so
   no CPU could write it, and `frame` is still whole. The original PTE is put
   back, the slot is freed, and the eviction returns `-EIO`.

### A2.10 A low watermark: the kernel must not starve under user pressure

**Found by the first local run of arm A.** Arm A passed: 31,142 pages, every
one read back (`bad=0`), and `inuse_after=0`. The boot still failed on other
probes' lines during arm A:
- `[smp] rqstress FAIL n=6 spawned=6/24`;
- `[sfs] lz4+tags`, `btree churn`, `free-space GC` and `freelist persist`
  FAIL;
- `[pdrive] workspace FAIL`;
- `aetherd: spawn_agent failed rc=-1`.

`GLOBAL_FORBIDDEN` made the gate red.

- **The mechanism.** The heartbeats show `pmmfree` between 0 and 28 frames
  for the whole of arm A (t=3,000 to 17,500). The allocations that do not
  reclaim (A2.2's limit) all failed: kernel stacks, SFS buffers and the agent
  spawn. Each reclaim pass freed 32 frames, and arm A's next allocations took
  them straight back.
- **The fix.** `swap_frame_alloc` and swap-in reclaim *before* they allocate
  whenever free frames are below `SWAP_WMARK_LOW` (2,048 frames, 8 MiB). They
  run passes until free frames reach `SWAP_WMARK_HIGH` (3,072 frames) or a
  pass frees nothing, at most 64 passes. So user memory is held about 8 MiB
  above empty, and the allocations that cannot reclaim always find frames.
  Without the disk store reclaim frees nothing, so nothing changes.
- **Why those values.** 8 MiB is about 7 % of the gate's 128 MiB guest. Linux
  scales `min_free_kbytes` with the square root of memory, and these values
  are larger, on purpose: the boot runs the SFS and scheduler selftests at the
  same time as arm A. [Not verified: the boot's peak kernel demand was not
  measured, so whether a smaller reserve also holds is open.]
- **The gate.** The boot's own selftests now double as the check that the
  kernel does not starve. Their FAIL lines are already in `GLOBAL_FORBIDDEN`.
- **The partition is 48 MiB, not 128 MiB (A2.7 amended).** The reserve
  raises arm A's peak swap use by about 8 MiB, to roughly 24 MiB. Arm J must
  fill the partition, and under TCG each swap-out is the slow step: 128 MiB
  would take several times arm A's 315 s. 48 MiB is 12,032 slots.
- **The window is 600 s.** The gate declares forbidden patterns, so it runs
  its whole window. Arm A took about 315 s of guest time locally.

### A2.11 Swap full: a floor under the reserve, and arms C and J as built

**The floor.** Once the partition is full, reclaim frees nothing. A2.10's
watermark then stops trying, and user allocations would drain the reserve to
zero, which is A2.10's starvation again.

- **The rule.** With the disk store on, a user-frame allocation fails when
  free frames are below `SWAP_WMARK_MIN` (512 frames, 2 MiB) and reclaim
  cannot raise them.
- **Who it applies to.** Only `swap_frame_alloc` and swap-in. Kernel
  allocations still take the last frames, as before.
- **Without the disk store** nothing changes.

**How V4's kill happens in this tree.**
- **`mmap` does not kill.** Anonymous `mmap` is eager (A2.2), so a full swap
  shows first as `mmap` returning `-ENOMEM`, which kills nothing.
- **A fault does.** A fault that needs a frame (swap-in, COW, stack growth)
  and cannot get one ends the process, as V4 says.

**Arm J as built.** A child maps 8 MiB chunks until `mmap` refuses, then
touches every page it mapped. The touches fault: their swap-ins need frames,
and with swap full there are none, so the child is killed.
- **Assertions:**
  - its last chunk returns `-ENOMEM` (it reached swap full);
  - `wait4` reports it killed;
  - slots in use return to 0;
  - a second child (map 1 MiB, write, read, exit 0) then succeeds.
- **Vacuity.** A tree without P1b has no disk swap: SWAPON returns
  `-EINVAL`, and MAIN ends after its first line.
- **Mutant M10** removes the floor, so the boot's own allocations starve.
  **Corrected in A2.19:** measured in CI, M10 stays green. Nothing in the
  kernel allocated while J drained the reserve, so the system lived anyway.

**Arm C, at rest.** `tools/ci/mempressure_check.py` reads the raw image after
the boot.
- **No plaintext.** The marker every probe page starts with
  (`PRADYOS-MEMPAT!`) must not occur anywhere in the image.
- **Not vacuous.** At least 1,000 of the partition's 4 KiB slots must be
  nonzero, which shows the sealed pages were written.
- **Mutant M3** writes the plaintext page instead of the sealed one.

### A2.12 A full store must stop reclaim, not slow it to a halt

**Found by arm J's first local run.**
- **What failed.** The run timed out, and the J child never printed its first
  line. The heartbeat stopped at t=42,000, so the whole guest stopped making
  progress, not only the child.
- **The measurement.** A temporary build, not committed, printed the live slot
  count every 2,000 slots and once when swap first filled.
  - The counts rose steadily: 2,000, 4,000, ... 12,000.
  - The next line was `swap full live=12032`, at t≈4,500.
  - After it, for more than 120 s, nothing more was printed, not a heartbeat
    and not a probe line.

  So the stop begins exactly when the store fills.
- **The mechanism.** It follows from the code; the time spent in each step was
  not measured.
  - Once every slot is live, a reclaim pass still visits every candidate leaf
    of every mm, twice.
  - For each one, `evict_one` scans all 12,032 slots under `g_swap_lk`, with
    interrupts off, before it returns `-ENOSPC`.
  - So a pass costs about pages × slots of interrupts-off work and frees
    nothing.
  - Every user-frame allocation between the low watermark and the floor
    (A2.10, A2.11) pays at least one such pass, and the guest livelocks.
- **The fix.** The store keeps its live count (`g_live`), so "full" is O(1):
  - `swap_reclaim` returns 0 at once when every slot is live;
  - `evict_one` returns `-ENOSPC` before it scans;
  - `reclaim_scan` stops at its first `-ENOSPC`.
- **The gate.** Arm J now has to complete, its kill and the second child
  included, inside the gate's window.

### A2.13 Arm J, corrected: a fault-time allocation while the store is full

**What the first build of arm J showed** (after A2.12's fix, locally). The
guest no longer stopped: J printed `chunks=18 last=-12`, and the boot ran to
t=89,500. But the child survived touching every page it had mapped
(`PRADYOS_MEM_J SURVIVED`, `killed=0`).

**Why that is correct, and the arm was wrong.**
- **The refused chunk gives its pages back.** The `mmap` that refuses an
  8 MiB chunk releases the pages it had already allocated for it.
- **So the rest fits.** Each swap-in then frees a slot, and everything J still
  maps fits in RAM plus swap.
- **So nothing can kill it.** Anonymous `mmap` is eager, so a process that
  only touches memory it already holds never runs out at fault time.

**Arm J as rebuilt.**
1. **Fill.** The child maps 8 MiB chunks until one is refused, then one page
   at a time until one is refused. A refused one-page `mmap` has allocated
   nothing, so it releases nothing.
2. **Show swap is full.** The child reports the slot count in use at that
   moment (`SWAP_PROBE_INUSE`). The gate requires it to equal the partition's
   slot count, so the store really is full.
3. **Force a fault-time allocation.** The child grows its stack by 256 KiB.
   Stack growth (`vmm_stack_fault`) needs fresh frames, and with free frames
   below the floor and the store full, reclaim frees nothing. The fault is
   fatal (V4), so the child is killed.

The kill, `inuse_after=0` and the second child are asserted as before.
Mutant M10 is unchanged: without the floor, the stack growth eats the reserve
and the boot's own allocations starve.

**Correction, measured locally.** The first build of this design printed
`chunks=18 pages=46 last=-12 full=1`, and the child survived the stack growth.

- **Why.** 18 + 46 is 64 regions, `VM_AREA_MAX`. The single-page `mmap` was
  refused because the region table was full, not because memory was. Free
  frames were still above the floor, so the stack growth got its frames.
- **Fill as built.** Chunks of 8 MiB, then 1 MiB, then 64 KiB, then 4 KiB,
  each size until refused. That reaches a 4 KiB refusal in well under 64
  regions.
- **The new check.** The child reports `memref=1` only when it stopped short
  of 64 regions. So a refusal from the region table can no longer pass for
  "memory full", and the gate requires `memref=1`.

### A2.14 Arms D, K and M as built, and the size they meet

**How these arms share time.** D and K need a process that sits idle while
arm A applies pressure. So MAIN forks the D and K children *before* arm A.
- **The flag.** Each child sleeps in a loop of 100 ms `nanosleep` calls,
  polling a flag word in an shm page that MAIN set up first.
- **After A,** MAIN sets the flag and reaps both children.
- **A bound.** A child gives up after 300 s and reports `timeout=1`, so a
  broken flag fails the arm rather than hanging the gate.

**Arm D: shm survives pressure.**
- **Setup.** MAIN creates a 4-page `IPC_PRIVATE` segment (`SYS_SHMGET`),
  attaches it, and writes V1 to each page. The fork shares it (DDR-1178).
- **During A,** the D child stays idle.
- **After A,** the D child checks it still reads V1, writes V2 to each page
  and exits. MAIN must then read V2 in every page.
- **Mutant M4** drops the `PTE_SW_SHMEM` and reference-count exclusions from
  `evict_one`. MAIN's shm pages are then evicted during A. When MAIN touches
  one again it gets a private copy, which still holds V1.

**Arm K: the vDSO is never reclaimed.**
- **The check.** After A, the K child reads `wall_time_ns` (offset 0 of the
  vDSO page at `VDSO_USER_VA`, advanced by the PIT interrupt), sleeps 200 ms
  and reads it again. The second value must be larger.
- **Mutant M11** must widen what reclaim *walks* as well as what it accepts.
  The vDSO is at `0x7FFF_FFF0_0000`, outside the arena
  `[0x88_0000_0000, 0x8F_0000_0000)`, and `reclaim_scan` walks only the
  arena (A1.3). So M11 has two changes:
  - `reclaim_scan` walks the whole user half;
  - `evict_one` drops its region, `PTE_SW_SHARED` and reference-count checks.

  The K child's vDSO leaf is then evicted, and its next touch maps a private,
  frozen copy, so the clock no longer advances.
- **Without the scan change,** M11 would be equivalent and could never go
  red. So the scan change is part of the mutant, not a separate one.

**Arm M: a shootdown on swap-out.** It runs in its own child, on a two-CPU
guest (`QEMU_SMP=2`).
- **Thread R,** pinned to CPU 1 (`SYS_SCHED_CPU`), reads a page holding
  pattern P1 in a loop and counts any read of P2.
- **Thread E,** pinned to CPU 0:
  - starts a count for the page (`SWAP_PROBE_WATCH`) and evicts it with
    `SWAP_PROBE_EVICT`, which runs `evict_one`, the same path reclaim uses;
  - maps 64 fresh pages and fills them with P2, so a freed frame is likely
    reused;
  - repeats 50 times, then stops R.
- **Assertions:** the page's swap-out count is at least 1, and R never read
  P2.
- **Mutant M13** replaces the `tlb_shoot` in `evict_one` with the local
  `invlpg` only. R's CPU then keeps the stale translation and reads the
  reused frame.
- **A residual risk, stated.** M13 goes red only if a freed frame really is
  reused while R still has its stale translation cached. That is likely,
  not certain. If M13 stays green in CI, arm M is recorded as "not gated"
  with that reason; the arm is not weakened.

**Size.** On the merged tree (`afe30de`), measured locally:

| Build | Size | Headroom under 1,802,240 B |
|---|---|---|
| default | 1,782,216 B | 20,024 B |
| `RCU_TORTURE=1` | 1,798,600 B | 3,640 B |
| `LOCKDEP=1` | 1,798,608 B | 3,632 B |

`memtest.elf` is embedded in `kernel.bin`, so arms D, K and M grow the image.
If the binding build exceeds the gate, the window is raised to 56 chunks
under DDR-1183 Amendment 4, in its own commit and before that code. A
boot-loader change waits for the operator to merge, so P1b would too.

### A2.15 Flush once per pass after clearing accessed bits (Codex on #175)

A2.3 clears the accessed bit without a TLB flush, and records that this costs
performance, not correctness. Codex (P2, #175) points out the cost:
- a CPU that still caches the translation may not set the bit again (Intel
  SDM Vol. 3A §4.10.4.3);
- so the next sweep can evict a page that is actively used;
- and that page then swaps in and out again.

- **The fix, in proportion.** A flush per cleared bit would send thousands of
  IPI rounds per scan, far more than the thrashing costs. Instead,
  `reclaim_scan` counts the bits it clears. At the end of a pass that cleared
  any, it flushes that address space once:
  - a CR3 reload on this CPU, if the address space is the current one;
  - `tlb_shoot(cr3, 0, TLB_FULL)` for every other CPU.

  So a bit cleared in this pass is visible to every CPU before the next pass
  reads it.
- **Correctness is unchanged.** Eviction still shoots down each evicted page
  on its own (A1.12 point 2).

### A2.16 Review fixes on #175 (CodeRabbit)

- **The COW and stack-growth sites.** They passed `current_thread->mm` to
  `swap_frame_alloc`. `cow_selftest()` runs from `kmain` before `sched_init`,
  while `current_thread` is NULL, so that expression read at a fixed offset
  from NULL on every boot. It was harmless only because swap is off then.
  - **The fix.** Both sites pass the thread's mm if a thread exists, or NULL.
  - **Why NULL is safe.** With NULL, reclaim treats no address space as the
    caller's own and try-locks every one. The faulting mm's lock is held by
    its own fault path, so its try-lock fails and it is skipped. No deadlock,
    and A1.6's locking rule is kept.
- **Arm M can no longer pass vacuously.** If the reader thread never started,
  `stale=0` held trivially. The line now carries `active=1`, and the gate
  requires it.
  - **First version.** `active=1` meant the reader became ready, made reads,
    and finished.
  - **CodeRabbit's follow-up.** A reader that started only after the last
    eviction could still satisfy that.
  - **What `active` requires now:**
    - the eviction loop runs only if the reader was ready before it began;
    - the reads taken *during* the loop (the count after it minus the count
      before it) must be above 0;
    - the reader must have finished.
- **The D and K wait is 650 s, not 300 s.** Measured locally with A2.15's
  per-pass shootdown in place: MAIN set the flag at about 312 s, so both
  children timed out (`status=2`) although nothing was wrong. In the last
  passing run it set the flag at about 245 s. The bound exists only to catch
  a broken flag, so it now sits just under the gate's 720 s window. [Not
  measured: how much of the slowdown is A2.15 and how much is TCG
  run-to-run variance.]
- **Arm C: corrected, and the gate fixed.** My first answer kept the
  at-rest scan at the end of the run, reasoning that arm J's pages carry the
  same marker as arm A's. **That premise was false.** CodeRabbit pointed out
  that after A2.13's rewrite, `arm_j_child` maps pages but never writes the
  marker into them.
  - **What that broke.** J's swap-outs were sealed zero pages. J fills every
    slot, so it overwrites all of A's marked slots before the scan.
  - **So arm C checked nothing useful.** Mutant M3 (plaintext written to the
    disk) would very likely have passed. The gate had a hole.
  - **The fix.** J writes the marker into each page of a chunk right after
    mapping it. Later chunks then evict marked pages, so the final image
    holds J's sealed marked pages, and the end-of-run scan checks the same
    `evict_one` path A uses.
  - **Under M3,** J's marked pages would reach the disk in clear, so the
    scan would find marker hits. **Corrected in A2.17:** measured, M3 never
    reaches the scan. It goes red at arm B first, and the scan runs only after
    a passing boot. The check of at least 1,000 nonzero slots stays as the
    guard against the scan being vacuous.

### A2.17 Arm C2: a scan between arms A and J (CodeRabbit on #175)

**The gap.** CodeRabbit's second point on arm C holds. The at-rest scan runs
once, after J. J fills the store to `live=12032`, so it rewrites every slot,
and nothing A left on the disk survives to the scan. A2.16 made the scan see
J's pages, but not A's.

- **A bug the gate misses.** Swap-in writes the opened page back to its
  slot, for example the wrong buffer passed to `disk_io`. A's pages come back
  correct, so arms A and B pass. A's plaintext sits on the disk until J
  overwrites it. The end-of-run scan then finds nothing. Writing a page back
  on swap-in is the only path that leaks while A still passes, because
  plaintext written at eviction fails its tag on the way back in (M3).
- **Measured on M3.** M3 is red at arm B
  (`PRADYOS_MEM_B ... inuse_after=0` missing), and the at-rest scan never
  runs. So no mutant has yet shown arm C red. Under the merge rule, arm C is
  then not yet a gate.

**The design.**

1. **A new probe op, `SWAP_PROBE_SCAN` (11).**
   - **Who may call it:** sovereign callers only (as op 8), and only when the
     disk store is on. Otherwise it returns `-EPERM` or `-ENODEV`.
   - **Arguments:** a user pointer to a 16-byte pattern, copied in with
     `copy_from_user`.
   - **What it does:** for each slot it takes `g_io_mx`, reads the slot's
     eight sectors into `g_iobuf` with `disk_io(0, ...)`, and releases the
     mutex, so reclaim I/O is held up for one slot at a time, never the whole
     scan. A slot is **written** if any of its 512 words is nonzero. It is a
     **hit** if its first 16 bytes equal the pattern.
   - **Why offset 0 is enough:** `disk_io` writes whole slot-aligned 4 KiB
     pages, and every page memtest writes starts with the marker. So a page
     written in clear puts the marker at its slot's first byte.
   - **The result:** `(hits << 32) | written`, or a negative errno.
2. **Arm C2 in memtest.** MAIN calls the scan right after the B line, before
   J, and prints `PRADYOS_MEM_C hits=H written_ok=W1 written=W`. `written_ok`
   is 1 when `written` is at least 1,000, the same floor as the host scan.
   The gate requires `PRADYOS_MEM_C hits=0 written_ok=1`.
3. **Both scans stay.** The host scan at rest (arm C) covers J's slots, and
   the read path of the real image. C2 covers A's slots before J overwrites
   them.
4. **The mutant: M3b.** In `swap_in_locked`'s disk branch, after a
   successful open, `disk_io(1, slot, frame)` writes the plaintext back.
   Expected: A, B and J pass, C2 is red (`hits` above 0), and the host scan
   stays green, because J overwrites every slot.

**Vacuity, checked before writing it.** On the tree without M3b, C2 must pass
with `written_ok=1`. A's peak was 6,847 slots in use, and a released slot
keeps its ciphertext, so `written` should be well above 1,000. If it is not,
the arm is vacuous and the floor stays a failure.

**Cost.** About 150 B of kernel text and 12,032 slot reads under TCG, once
per boot of this gate. The probe op does not exist in the other gates'
paths.

**Not gated.** A leak at an offset other than a slot's start (impossible
through `disk_io`), and a leak into another device.

### A2.18 A failed swap write ends the reclaim pass (CodeRabbit on #175)

**The finding.** `reclaim_scan` stops early only on `-ENOSPC`. If the swap
device fails every write, `evict_one` seals each cold page, issues one
synchronous `blk_write` under `g_io_mx`, maps the page back and frees the
slot, and returns `-EIO`. `got` never rises, so the walk runs over every
eligible page of the mm. `swap_wmark` calls reclaim on every user-frame
allocation below the low watermark, so each one can cost a failed write per
resident page, while the faulting thread holds its mm lock.

**The path is real.** A virtio-blk device that times out or reports an error
makes `disk_io` return nonzero (DDR-1208 quarantines a timed-out slot and
fails the request).

**The fix.** `reclaim_scan` breaks on `-EIO` as it does on `-ENOSPC`. The
pass then costs at most one failed write per mm. The page that failed is
already mapped back whole by `evict_one`, and that restore is unchanged. The
pass still ends through the same exit, so A2.15's flush still runs.

**Not done: latching the store off.** CodeRabbit offered it as optional. It
needs a way to switch the store back on when the device recovers, more code
than the bounded cost above justifies.

**Not gated.** No arm makes the device fail; a fault-injecting block device is
out of scope for P1b. The change touches no line any mutant edits, and no arm's
path when writes succeed.

### A2.19 Arm J measures the floor (mutant M10 survived)

**What CI showed.** The P1b mutant set on `97593a1` ran in CI. M10
(`below_floor` returns 0) passed every arm (run 46577622433). A2.11 predicted
that the boot's own allocations would starve. They did not: by the time J
drains the reserve, the boot's selftests and SFS are done, and nothing in the
kernel allocates during the drain. Arm J shows that a full store ends in a
kill and that the system lives. It does not show that the floor holds.

**The design: measure the floor where it acts.**

1. **The low-water mark.** `swap_frame_alloc` and the swap-in allocation
   record the free-frame count left after each successful user-frame
   allocation, as an atomic minimum `g_minfree`. These are the only callers
   the floor governs (A2.11), so the mark is the lowest point user memory
   drove the reserve to.
2. **A new probe op, `SWAP_PROBE_MINFREE` (12).** Sovereign only. It returns
   `g_minfree` and resets it to `UINT64_MAX`, so it reads one window.
3. **Arm J, one more line.** MAIN resets the mark right before J's child and
   reads it right after J's child is reaped, before the second child. It
   prints `PRADYOS_MEM_J floor_ok=F minfree=N`.
   - `F` is 1 when `256 <= N < 2048`.
   - **The lower bound** is half the floor (512). Without the floor, the last
     user allocation leaves about 0 frames. Kernel allocations racing the
     drain can dip below 512, so the bound leaves 256 frames of margin.
   - **The upper bound** is the low watermark. It shows J drove the reserve
     down to the floor, so the arm cannot pass on a run where J never reached
     it.
   - The gate requires `PRADYOS_MEM_J floor_ok=1`.
4. **The mutant: M10 again,** unchanged. Expected: J's other lines pass, and
   `floor_ok=0` with `minfree` near 0.

**Vacuity, checked before writing it.** On the tree with the floor, J must
print `floor_ok=1`, with `minfree` between 256 and 2047. Measured locally
before the push, together with M10 red.

**Cost.** One atomic compare per user-frame allocation, about 100 B of text.

**Not gated.** A kernel allocation that starves while the floor holds is a
separate failure: the floor bounds user memory only.

### A2.20 Arm J's floor bound is the floor less a margin, not half of it (CodeRabbit on #175)

**The finding.** A2.19 accepts any low-water mark from 256. A floor that
regressed from 512 to 384 frames would leave about 383 and still print
`floor_ok=1`. M10 (no floor) is caught; a weakened floor is not.

**The margin, derived.** `swap_frame_alloc` refuses below 512 free frames,
then allocates one frame and records the count. A healthy run therefore
records at least 511, less whatever the *other* CPU allocates between this
CPU's check and its record. During J only J's thread does user work; the
other CPU runs idle and kernel threads. Measured locally: 511.

**The change.** `F` is 1 when `496 <= N < 2048`: the floor, 512, less 16 frames
for concurrent kernel allocations on the second CPU. A floor of 384 (or any
floor below 497) now fails. M10 (`minfree=0`) fails as before, so its red result
needs no rerun.

**Not gated.** A floor raised above 512, and a regression of less than 16
frames.

### A2.8 Honesty labels

Unchanged from section 6. P1b is design only until its arms are green and its
mutants are shown red in CI. QEMU (TCG, virtio-blk) only, not verified on real
hardware. It closes no open defect (OPEN-1/2/12/13, U1 to U3). Memory pressure
changes timing on paths those defects live on, so any new hang or `[apfreeze]`
signature is a stop.

## Amendment 4: P3 (working-set control) rechecked against `212ffa6`, before P3 is built

Written before the code. P3 is section 2's row: a per-process soft limit
(`memory.high`-like); reclaim takes from processes over their limit first.
This amendment is based on `dev/phase1` = `212ffa6`, which has P1b but not
P2 (#177, still open). P3 uses only P1b's reclaim, so it does not depend on
the page cache. It merges after #177 (the work order), and the only overlap
is this file, where both PRs append sections.

### A4.1 What the tree gives P3

- **One reclaim entry point.** `swap_reclaim(own)` walks the address-space
  ring (A2.3). It try-locks each mm, and `reclaim_scan` takes at most
  `SWAP_RECLAIM_BATCH` (32) frames per call. The scan is a second-chance clock
  over the arena, two turns at most.
- **Every caller of reclaim** goes through `swap_frame_alloc` (the
  user-data-frame sites) and `swap_wmark` (A2.10). P3 changes only the order
  in which `swap_reclaim` visits mms, so every caller gets the preference.
- **No per-process resident count exists.** Resident arena pages enter at:
  - the eager anonymous `mmap` fill (`sys_mmap.c`);
  - the file `mmap` fill;
  - COW copies and demand growth (`vmm_cow.c`);
  - swap-in.

  They leave through eviction, `munmap`, teardown and `exec`.

### A4.2 The resident count: a walk, not a counter

A counter would have to be exact at every site in A4.1, on code that is
correct today, and a missed site skews it silently. P3 instead counts by
walking the page tables:

- `wset_resident(mm)` counts present user leaf PTEs in
  `[VMM_MMAP_BASE, VMM_MMAP_TOP)`. That is the range reclaim scans (A1.3),
  and it skips non-present upper levels as `reclaim_scan` does.
- It runs only for an mm that has a limit, under that mm's lock, once per
  `swap_reclaim` call.
- A global count of mms with a limit (`g_wset_n`, atomic) skips the whole
  phase when it is 0. With no limits set, reclaim costs what it costs today.
- The cost is O(mapped arena pages) per limited mm per reclaim call. That is
  recorded, not hidden. Section 6 still applies: under TCG, report
  instruction counts, not speedups.

### A4.3 The order: over-limit mms first

`swap_reclaim` gains a first phase:

1. If `g_wset_n > 0`, for each mm on the ring (try-lock, with the same skips
   as today: `rc_hold`, `uaccess_active`) whose limit is nonzero:
   - `rss = wset_resident(mm)`;
   - if `rss > high`, `reclaim_scan(mm, min(rss - high, budget))`, where
     `budget` is what is left of `SWAP_RECLAIM_BATCH`.
2. The existing round-robin loop, for whatever budget remains.

Two consequences:

- An over-limit mm loses pages before any other, down to its limit, whether
  or not its pages were recently used. Its first turn clears accessed bits;
  the second evicts. That is `memory.high`'s meaning: above the limit, the
  process is the preferred victim.
- At or below its limit, it is treated like everyone else. The limit is
  soft: nothing fails because of it, and no allocation is refused because a
  process is over its limit.

### A4.4 The interface: `SYS_MEM_SOFTLIMIT` (NSI 129)

- **Signature:** `(pid, bytes) -> 0 | -EPERM | -EINVAL`.
  - `pid` must be 0, the caller's own process. Any other value is `-EPERM`
    in P3: a soft limit only makes its own process the preferred victim, so
    setting your own needs no authority. Setting another process's limit is
    left to C2.2 (cgroups-like groups) and recorded as a limit.
  - `bytes` is rounded down to pages; 0 removes the limit.
  - The value is stored in the mm (`wset_high`, pages) under `mm->lock`, and
    `g_wset_n` is adjusted when the limit goes from 0 to nonzero or back.
- **Number:** 124 and 125 are taken on `dev/phase1` (`SYS_PSI`,
  `SYS_SWAP_PROBE`), and #177 takes 126 to 128. P3 takes 129, to be checked
  against `syscall.h` again when #177 merges.
- **Fork** copies the limit to the child, because the child is a copy of the
  parent's memory. **`exec`** keeps the limit: `sys_execve` builds the new
  image inside the same `t->mm` (`kernel/syscall/sys_exec.c`), and nothing
  there clears `wset_high`. This is the POSIX rule for resource limits,
  which survive `execve`. A process that wants the new image unlimited
  clears the limit first, with `mem_softlimit(0, 0)`. A failed `exec`
  changes nothing.
- **Teardown:** the destroying `mm_put` lowers `g_wset_n` if the mm had a
  limit.
- `mm_create` zeroes the mm, so the new field needs no other initialiser
  (rule 11 is for `struct tcb`; the mm is `memset`).

### A4.5 Gate: arms G and G0 in `smoke-mempressure`

**Arm G** (section 4's row):

1. After arm A's process has exited and its slots are freed, two children
   start. Each maps `N` pages and touches them, sets its "ready" word in a
   one-page SysV shm segment the parent made, then idles until the parent's
   "go" word is set.
   - G1 first sets a soft limit of `L` pages.
   - G2 sets none.
2. A third child, P, then allocates and touches `free - SWAP_WMARK_LOW + X`
   pages. That is one `swap_wmark` episode, from just under the low mark up to
   the high mark: about 1,024 frames (A4.7 has the measurements that changed
   this from `free + X`).
3. Each of G1 and G2 then counts its own swapped-out pages, one
   `SWAP_PROBE_STATE` (op 5) call per page, which returns 1 when that page's
   PTE is not present and carries `PTE_SW_SWAP`. No new probe op is needed;
   the op 13 this list first named is dropped.
4. The parent prints `PRADYOS_MEM_G over=<s1> under=<s2> ok=<0|1>`. It
   passes when `s1 >= (N - L) * 3/4` and `s2 * 2 < s1`.

`N`, `L` and `X` were set from measurement before the arm was written:
`N = 1024`, `L = 128`, `X = 256` (A4.7). The bounds must hold on the fixed
tree and fail on the unfixed one.

**Vacuity check.** Before the arm is final, it is booted on `212ffa6` (no
P3) with the limit call returning 0 and doing nothing:

- G1 and G2 are equal and idle there, so the clock should take about the
  same from each. The arm must read `ok=0`.
- If it reads `ok=1`, the bounds are wrong and are changed before any code
  is merged. The measured counts go in A4.7.

**Arm G0:** a child calls `SYS_MEM_SOFTLIMIT(getppid(), 4096)` and must get
`-EPERM`. It prints `PRADYOS_MEM_G0 eperm=1`.

**Mutants:**

| Mutant | What it breaks | Must turn red |
|---|---|---|
| M23 | `swap_reclaim`'s first phase skipped, so the limit is stored but reclaim ignores it | G |
| M23b | the `pid != 0` refusal removed | G0 |

The names were M7/M7b (section 4). #177's A3 already uses M7 for a page-cache
mutant, so P3's are renamed M23/M23b: they follow A3.22-A3.23's M21, M21b and M22 and collide
with nothing on either branch.

Each mutant lands on a different arm.

**Time.** G adds two 4 MiB children and one pressure pass to a gate with a
720 s timeout. Arm A already takes free + 16 MiB, so G is about a quarter of
A's swap traffic. The run time is measured; the timeout does not change
unless the measurement says so.

### A4.6 Size

There is one new syscall, one walk and a loop phase (no probe op: A4.5). The
kernel's growth is measured on the build. The boot window is DDR-1183's 56
chunks. The flag builds are already 472 B over it on #177 (blocker
7337959595 on #45), so P3's own size is reported against both builds, and
no code is squeezed to fit (operator, DDR-1183).

### A4.7 Measured

**Vacuity, on `212ffa6` (no P3; `SYS_MEM_SOFTLIMIT` returns `-ENOSYS`,
`lim=-38`).** Local QEMU (TCG) only, not verified on real hardware. CI
evidence comes with the PR.

| Run | `X` | `want` | over | under | ok |
|---|---|---|---|---|---|
| 1 | 1024 | `free + X` | 1024 | 1024 | 0 |
| 2 | 512 | `free + X` | 1024 | 1024 | 0 |
| 3 | 256 | `free + X` | 1024 | 1024 | 0 |
| 4 | 256 | `free - 2048 + X` | 448 | 448 | 0 |
| 5 | 768 | `free - 2048 + X` | 800 | 800 | 0 |

Runs 1-3 read `ok=0`, but no `X` could make the arm pass on a fixed tree.
The mechanism is in `kernel/mm/swap.c`:

- `swap_wmark` starts reclaim when free frames drop below
  `SWAP_WMARK_LOW` (2048).
- It reclaims until they reach `SWAP_WMARK_HIGH` (3072).
- A pressure child that maps `free + X` therefore causes about
  `X + 2048..3072` frames of reclaim, more than the 2,048 pages G1 and G2
  hold together.
- So both children lose all their pages, with or without a limit.

Fix to the arm, made before any P3 code: P maps
`free - SWAP_WMARK_LOW + X` pages, so reclaim runs one episode of about
1,024 frames. Runs 4 and 5 show the round-robin clock taking equally from
G1 and G2 (s1 = s2), which is the expected `ok=0` on the unfixed tree.

`X = 256` is chosen:

- On a fixed tree, G1 is 896 pages over its limit.
- The first phase takes those 896 before the ring loop runs.
- So `s1` should be about 896 (the bound is 672) and `s2` small.

This is the prediction the fixed run must confirm. If it does not, the
arm's bounds are revisited here before merging, not loosened in code.

**Fixed runs, on the P3 tree with the owed repayment (A4.10).** Built on
`212ffa6` plus P3, zero warnings at `-Werror`. Local QEMU (TCG) only, not
verified on real hardware. Four consecutive runs of `smoke-mempressure`, every
one passing, every one identical on arm G:

| Run | G over | G under | G ok | G0 eperm | J floor_ok | J minfree |
|---|---|---|---|---|---|---|
| 1 | 901 | 256 | 1 | 1 | 1 | 511 |
| 2 | 901 | 256 | 1 | 1 | 1 | 511 |
| 3 | 901 | 256 | 1 | 1 | 1 | 511 |
| 4 | 901 | 256 | 1 | 1 | 1 | 511 |

- s1 = 901 against the bound 672: a 229-page margin. s2 = 256 against the
  bound `s2 * 2 < s1` (up to 450): 194 pages short of it, so the bound stands
  (A4.10's 25% rule).
- The prediction was 896. The five extra pages are, as far as I can tell, the
  arena's other mappings (the shared page and the arena's own small regions):
  the repayment brings G1's whole resident set to its limit, not only region
  N, so five more pages of N are taken. That reading is **not verified**; it
  changes no bound.
- Arm J passes on all four (`floor_ok=1 minfree=511`) with A4.9's pre-touch.
- `smoke-mempressure` declares a forbidden sentinel, so it is not eligible
  for early exit (`boot_test.sh`) and every run uses its full 720 s window.
  The run time therefore says nothing about margin; the time to
  `PRADYOS_MEM_MAIN_DONE` is not measured.

**Baseline: arms A–M with the feature unused.** Arm G runs after arm M, so
arms A–M run before any limit is set. One run on P1b's head (`94c59e5`, the
code merged as `23eea36`) against fixed run 3:

| Line | P1b `94c59e5` | P3 fixed run 3 |
|---|---|---|
| A | `free=27363 want=31459 mapfail=0 bad=0` | `free=27361 want=31457 mapfail=0 bad=0` |
| B | `reaped=1 status=0 inuse_after=0` | same |
| C | `hits=0 written_ok=1 written=12032` | same |
| J | `regions=37 pages=38518 full=1 memref=1`, `killed=1 inuse_after=0 second=1`, `floor_ok=1 minfree=511` | `regions=31 pages=38512 full=1 memref=1`, same, same |
| D | `reaped=1 status=0 seen=1` | same |
| K | `reaped=1 status=0` | same |
| M | `stale=0 counted=1 active=1 evicts=45 count=45` | `stale=0 counted=1 active=1 evicts=48 count=48` |

Every pass/fail field matches. The counts that differ (`free`, J's `regions`,
M's `evicts`) differ by the amounts that vary from run to run on either tree;
that is a reading from one run each, not a measured distribution.

**Mutants, each on the fixed tree with one change, run locally:**

| Mutant | Runs | Result | Arm G | Arm G0 | Arms A–M |
|---|---|---|---|---|---|
| M23 (first phase skipped) | 1 | rc 2, **red on G only** | `over=352 under=352 ok=0` | `eperm=1` | all pass |
| M23b (`pid != 0` refusal removed) | 1 | rc 2, **red on G0 only** | `over=901 under=256 ok=1` | `eperm=0` | all pass |
| M23c (`swap_wset_repay` returns at once) | 3 | 1 of 3 red | 672/192 ok, 672/192 ok, **640/224 red** | `eperm=1` | all pass |

- M23 is the G mutant 7444784660 item 4 asks for: it turns G red and nothing
  else. With no first phase there is no mark and no repayment, and the clock
  takes equally from G1 and G2 (s1 = s2 = 352).
- M23c reproduces the pre-fix pattern of A4.10's seven runs (672 or less,
  flipping). It is **not gated: timing-dependent** (A4.10). Its 1-of-3 red
  rate is recorded, not relied on.
- M23b and M23c first failed to build at `-Werror` (an unused parameter; an
  always-true test). The mutant script was corrected so each compiles
  cleanly; the kernel code under test did not change.

**Size.** `kernel.bin` on the P3 tree: default 1,794,520 B; `LOCKDEP=1` and
`RCU_TORTURE=1` 1,810,904 B each (the same size; checked by rebuilding after
touching a source). Against DDR-1183 A4's 56-chunk gate (1,835,008 B, this
PR's base): 40,488 B and 24,104 B of headroom. Against A5's 57-chunk gate
(1,867,776 B, #178): 73,256 B and 56,872 B. P3 is 8,192 B over P1b's default
build. CI evidence comes with the PR.

### A4.8 Honesty labels

- P3 is built and passes locally (A4.7). It is labelled verified only when
  arms G and G0 are green in CI on the PR head and M23 and M23b are shown red
  in CI.
- QEMU (TCG) only, not verified on real hardware.
- It closes no open defect (OPEN-1/2/12/13, U1 to U3).

### A4.9 Arm J on the P3 layout: a COW-shared stack page touched first at the floor

**What failed.** With arms G and G0 added to `user/memtest.c`, arm J died in
two local runs before it printed `PRADYOS_MEM_J regions=... full=1 memref=1`
(and later `floor_ok=0 minfree=0`). The kill was in `nsi6`, not in J's
growth loop. That is a layout effect, so the operator ruled (#45 7444784660
item 2): root-cause it in memtest, and do not resize frames.

**Mechanism.**

1. After the store fills, J calls the INUSE probe (`sp` → `nsi6`). That call
   runs one frame deeper than the fill loop.
2. With the new layout, its red-zone spill crossed into a stack page that was
   still COW-shared with the parent since `fork`.
3. That page's first write is a COW copy, and it came at the floor. The
   copy's allocation found no frame, and the child was killed outside the
   growth loop, before its report.

So J's result depended on where the compiler put its stack frames, and not
on the floor.

**Fix (in memtest only).** At its start, `arm_j_child` writes 8 × 512 B below
its own frame, while frames are still free. Every page those calls reach is
copied then, not at the floor. The only allocation at the floor is then the
growth the arm exists to measure.

**Measured (local QEMU (TCG) only, not verified on real hardware).** After
the fix, every run's kill lands in the growth loop, the J line prints and
`floor_ok=1 minfree=511`. That held over five or more runs. CI evidence
comes with the PR.

The baseline with the feature unused (arms A–M against P1b) is recorded in
A4.7 with the code.

### A4.10 Arm G flips: the kmutex hand-off convoy, and the owed repayment

**What failed.** Seven local runs of the first P3 build with arm G:

| Run | over | under | ok |
|---|---|---|---|
| 1 | 672 | 192 | 1 |
| 2 | 704 | 192 | 1 |
| 3 | 672 | 192 | 1 |
| 4 | 544 | 256 | 0 |
| 5 | 576 | 256 | 0 |
| 6 | 672 | 192 | 1 |
| 7 | 608 | 224 | 0 |

The predicted 896 (A4.7) never appeared, and the result flips between runs.
Per #45 7444784660, a flipping arm is a failure, and the 672 bound is not
lowered.

**Instrumentation (a debug build, not committed).** It counted, in
`reclaim_over_limit` and `swap_reclaim`:

- the first phase's yield;
- the ring loop's yield;
- `rc_take` failures by cause;
- for a failed trylock, the lock owner's pid, state and waiters;
- a counter of hand-offs at reclaim's unlocks.

Run 7's trace:

```
PRADYOS_MEM_G over=608 under=224 ok=0
[wsetown] owner_pid=0x62 owner_same_mm=0x1 self_pid=0x64 ostate=0x0 waiters=0x0 handoffs=0x3..0xE
[wsetdbg] calls=0x21 p1=0x260 ring=0x1C0 notok=0xE tl=0xE
```

- Every "not ok" was a failed trylock (`tl == notok`): never `rc_hold`,
  never `uaccess_active`.
- The owner was G1 itself (pid 0x62, same mm), in state 0, which is
  `THREAD_READY`: owning the lock, not running.
- Nobody waited behind it.
- The hand-off counter rose by exactly one per failure.
- The first phase got 0x260 (608) pages, and the ring loop took 0x1C0 (448)
  from everyone else, G2 included.

**Mechanism.** `kmutex_unlock` (`kernel/proc/kmutex.c`) hands the lock to the
first waiter: it sets `m->owner = next` before `sched_unblock(next)`. The new
owner owns the lock while it is READY, until it runs and releases it.

1. P's reclaim (the first phase or the ring) holds G1's mm lock while it
   scans G1.
2. G1 wakes from its 100 ms `nanosleep`. Its syscall's `uaccess_pin` calls
   `kmutex_lock(&mm->lock)` and blocks.
3. P's unlock hands the lock to G1, which is now READY and owns it.
4. P's next `swap_reclaim` tries G1, and `kmutex_trylock` fails, because
   `owner` is set. A1.6 forbids reclaim to wait, so it skips G1, and the ring
   loop takes the batch from others, G2 included.

Whether step 2 falls inside P's episode depends on when G1's timer expires.
So s1 flips between 896 (the first phase gets G1's whole excess) and less.

The limit itself is not lost, only the moment of its enforcement: G1 stays
over its limit after the episode, and nothing ever comes back to it.

**Rejected fixes:**

- **Lower the bound, or more `X`.** Forbidden (7444784660). It would also
  leave the result timing-dependent.
- **Make reclaim wait for the lock.** That breaks A1.6: reclaim runs from the
  fault and allocation paths, which may hold another mm's lock. Waiting there
  is a lock-order deadlock.
- **Stop G1 from sleeping in the test.** That hides the mechanism, and any
  real process with a limit that makes syscalls hits it.
- **Change kmutex hand-off.** Hand-off is the kmutex's ownership protocol
  (DDR-1181 §3.3): `kmutex_lock`'s wait loop relies on it, because
  ownership passes before the wake. It is a kernel-wide lock property and
  outside P3.

**Design: owed repayment (the `memory.high` pattern).** Linux handles the
same case for `memory.high` by charging the reclaim to the task that is over
its limit, on its way back to user mode, rather than to whoever is
allocating. Here:

1. **Mark.** `struct mm` gains `uint32_t wset_owed` (atomic; `mm_create`
   zeroes it with the rest of the struct). In `reclaim_over_limit`, when an
   mm has a limit but `rc_take` refuses it (trylock failed, `rc_hold`, or
   `uaccess_active`), the first phase sets `wset_owed = 1` and moves on. It
   still never waits (A1.6).
2. **Repay.** `syscall_dispatch` (`kernel/syscall/syscall.c`) calls
   `swap_wset_repay()` after the checkpoint loop and before the handler.
   - It does nothing unless `current_thread->mm` has `wset_owed` set. The
     cost for every other syscall is one load.
   - It runs only for a valid syscall number. An out-of-range number
     returns `-ENOSYS` before it, as it does before the rate limit, the
     budget and the checkpoint. A thread that makes only invalid syscalls
     is the case of the limit in point 3 (it never makes a syscall).
   - If the swap store is a disk and not full (the same test as
     `swap_reclaim`), it takes its own mm's lock with `kmutex_lock`. It may
     wait there, because it holds nothing: this is the top of a syscall, the
     same point where the checkpoint blocks.
   - Correction (DDR-1212, CodeRabbit on #181): it held one thing, the
     CPU's syscall-entry snapshot that `fork` reads. A sleep here let
     another thread's entry rewrite it, so a forked child could start
     at that thread's return point. DDR-1212 copies the snapshot into
     the thread before anything in `syscall_dispatch` can wait; the
     same defect was already reachable through `sys_fork`'s own
     sleeps (mm lock, swap-in).
   - It skips the repayment, leaving the flag set, if `rc_hold` or
     `uaccess_active` is set on its mm (another thread of the process is in
     a swap-in walk or a user copy).
   - Otherwise it computes the excess once, `rss - wset_high`, and calls
     `reclaim_scan` in batches of `SWAP_RECLAIM_BATCH` until the excess is
     repaid or a batch frees nothing.
   - It then clears `wset_owed` and unlocks.
   - Exception (CodeRabbit on #181, review 6209896552): if the walk stopped
     with excess left **because the store was full** (`-ENOSPC`), the flag
     stays set. That is the same rule as the entry test above: later
     syscalls stop at `store_full` for one load each and repay once slots
     free.
   - The decision uses the reason the walk stopped, not the store's state
     afterwards (CodeRabbit 4816807413). The repayment holds only its own
     mm lock, so another CPU's swap-in can free a slot between the stop and
     a re-check, and a re-check would then clear a debt that is still owed.
     `reclaim_scan` reports its stop reason through an out-parameter
     (`NULL` from the two reclaim callers, which do not need it), and the
     repayment loop ends at the first batch that stops on an error, so a
     failing device costs it one failed write, as in A2.18.
   - A device error (`-EIO`, A2.18) still clears the flag. Keeping it would
     cost one failed write on every syscall of that process for as long as
     the device fails; A2.18 bounded that cost per reclaim pass and refused
     to latch the store off. The next first-phase pass re-marks the mm, or
     takes its excess.
   - Not gated: no arm fills the store during a repayment, and no arm makes
     the device fail (A2.18). Recorded, not hidden.
   - **The bound:** the total is at most the excess measured at entry, which
     is at most the process's own mapped arena pages. The process pays only
     for its own excess, and only once per mark.
3. **Why the top of a syscall, not the IRQ return.** The timer's ring-3
   return (`kernel/idt.c`, `signal_deliver`) runs in interrupt context, where
   taking a kmutex is not allowed.
   - **Limit:** a thread that never makes a syscall is not made to repay. Its
     excess is still taken by any later first-phase pass that can lock its
     mm, as before. This is recorded, not hidden.

**Prediction.** G1 makes syscalls between P's episode and its count (the
`nanosleep` loop, then the probes). Whether or not the convoy happened, G1
ends at its limit before it counts:

- s1 = N − L = 896 on every run;
- s2 is what the ring loop took from G2. That was 192–256 in the seven runs.
  The bound `s2 * 2 < s1` allows up to 447.

**Gate bounds, set from the diagnostics.**

- `s1 >= 672` stays (A4.5; operator: not lowered). Against the predicted
  896, that is a 224-page (25%) margin. The only thing that can reduce s1 is
  a page of G1 swapped back in before the count, and G1 touches nothing
  after it reports ready.
- `s2 * 2 < s1` stays. The fixed runs' s2 values are recorded in A4.7. If any
  run's s2 comes within 25% of that bound, the bound is revisited here before
  merging.

**Runs required (7444784660 items 1 and 3).** At least three runs of G and J
on the final tree, every one passing. A flip is a failure. They come with the
baseline (arms A–M as on P1b, the feature unused) in A4.7.

**Mutants (additions to A4.5's table):**

| Mutant | What it breaks | Expected |
|---|---|---|
| M23 | first phase skipped (unchanged) | G red on every run: no mark is set, so no repayment, s1 ≈ s2 |
| M23b | `pid != 0` refusal removed (unchanged) | G0 red |
| M23c | `swap_wset_repay` returns at once | G red only on runs where the convoy happens |

M23c is not a deterministic gate. Its red depends on the same timer timing
the fix removes, and nothing in user space can force a hand-off. Its runs
are recorded with their count of red runs, and it is labelled **not gated:
timing-dependent**, as merge condition 3 allows (#45 7302991087). M23 is the
G mutant that must turn red on G alone (7444784660 item 4).

**Size.** One field, one function of about 40 lines, and a 2-line hook. It
is measured on the build against DDR-1183 A5's 57-chunk window.

**Honesty.**

- QEMU (TCG) only, not verified on real hardware.
- The convoy mechanism is shown by a debug trace on one failing run, plus
  the pattern across seven runs. The fix's effect is shown only by the runs
  recorded in A4.7.
- It closes no open defect.
