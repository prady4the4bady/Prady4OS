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

## Amendment 3: P2 (the page cache) rechecked against `23eea36` (#175), before P2 is built

Section 2 gives P2 one line: a page cache for file data, a write-back thread,
`fsync` and `sync`. Section 4 gives it two arms, E and F. This amendment reads
the tree after P1 (#174, #175) and records where the cache sits, what it may
defer, and the gate. Nothing here is built.

### A3.1 What the tree gives P2

- **No block-layer funnel.** The filesystems call their device's `bd->read` and
  `bd->write` directly (`sfs.c:134`, `fat32.c:49`, `ext4.c:42`), not
  `blk_read`/`blk_write`. A cache below the filesystems would have to wrap
  every driver.
- **A per-file name exists.** Every filesystem implements `ident`
  (DDR-1178 A4.2: FAT32, SFS, ext4, pdrive), a number naming the file within
  its mount, stable across opens. `(mount, ident, page index)` is a cache key
  with no new per-file state.
- **Three write models.**
  - **FAT32 and pdrive** overwrite in place (`shared_write = 1`).
  - **SFS** is append-only: `sfs_write` refuses `off != size` with `-ENOSYS`.
    It is copy-on-write: a write's blocks land out of place, then a journal
    record names the new root, then the device is flushed (`sfs.c:214`, 389).
  - **ext4** is read-only.
- **A prepaid write path exists.** `vfs_write_prepaid` (DDR-1178 A4) writes
  without charging the ADR-032 bucket, for write-back whose bytes were charged
  earlier, and may run in a thread other than the writer's.
- **No `fsync` or `sync` syscall.** NSI 126, 127 and 128 are free.
- **Reclaim exists** (P1b): `swap_frame_alloc` reclaims user pages below the low
  watermark (A2.10). The cache's frames are kernel frames, so P1b's reclaim does
  not see them.

### A3.2 Where the cache sits: above the filesystems, in the VFS

`vfs_read` and `vfs_write` consult a cache keyed by `(mnt, ident, page)`.
- **A miss** calls the filesystem's `read` for the whole page and keeps it.
- **A hit** copies from the cached page and calls no filesystem op.
- **A mount whose filesystem has no `ident`** is not cached: it passes through,
  as today.

**Why not below the filesystems.** SFS's crash consistency rests on order: its
data blocks reach the disk before the journal record that names them, and the
flush ends the transaction. A cache below SFS that deferred writes could put
the record on disk before the data, which breaks replay. A cache above the
filesystems hands each write to the filesystem whole, so every filesystem keeps
its own ordering.

### A3.3 What may be deferred: dirty pages on in-place filesystems only

- **FAT32 and pdrive (`shared_write = 1`).** `write` copies into the cached page
  and marks it dirty; the filesystem is not called. The ADR-032 bucket is
  charged at `write`, as today. Write-back later calls `vfs_write_prepaid`.
- **SFS.** Writes stay write-through: `write` calls `sfs_write` at once, then
  updates the cached page. Deferring an SFS write would move it out of the
  transaction it was made in (`vfs_txn_begin`/`commit`), and an append whose
  space check fails later could no longer return its error to the writer.
- **ext4.** Read-only; reads are cached.

**This narrows section 3's V6.** V6 reads as if every file's writes were
deferred. After this amendment only in-place filesystems defer; SFS is cached
for reads only. The checklist line ("page cache with dirty-page write-back")
holds for FAT32, which the CI gates mount. The operator may reject this
narrowing; until then it stands.

### A3.4 Write-back, `fsync` and `sync`

- **The thread.** One kernel thread (`sched_create`), woken every second, writes
  back each page dirty for at least 5 s (V6). It takes the mount lock per page,
  as any VFS op does.
- **`fsync(fd)`** (`SYS_FSYNC`, 126) writes back the file's dirty pages, then
  calls `blk_flush` on the mount's device. It returns the first write error,
  and a page whose write-back failed stays dirty.
- **`sync()`** (`SYS_SYNC`, 127) does the same for every mount.
- **Unmount** writes back first. A dirty page is never dropped silently.

### A3.5 Coherence and invalidation

- **A write** updates the cached page (in-place) or the filesystem then the
  page (SFS), so a later `read` sees it.
- **`truncate`, `unlink`, `rename` and unmount** drop the file's pages, after
  writing back dirty ones on a live file.
- **File-backed `MAP_SHARED`** (DDR-1178 A4) keeps its own frame table, as
  today. A `read` of a range dirtied through such a mapping sees it after
  `msync`, as today. P2 changes neither; unifying the two is recorded as a limit.

### A3.6 Memory: a cap, and reclaim drops clean pages first

- **A cap.** The cache holds at most 1/16 of the PMM's frames (about 1,800 in
  CI). At the cap, a miss evicts the least recently used clean page; if every
  page is dirty, the miss writes the oldest back first.
- **Under pressure.** `swap_wmark` (A2.10) drops clean cache pages before it
  evicts user pages. A dirty page is written back before its frame is freed.

### A3.7 The gate: `smoke-pagecache`

A probe op, `SYS_PCACHE_PROBE` (NSI 128, sovereign only), gives the probe two
things:
- **COUNT:** how many times the VFS called a filesystem's `read` on a mount;
- **DISCARD:** drop every cached page of a mount, dirty pages included, without
  writing them. A read after DISCARD shows what is on the device.

The probe (`user/pcachetest.c`) runs on the FAT32 mount.

| Arm | Assertion | Mutant |
|---|---|---|
| E | reading the same 4 KiB of a file twice: the second read adds 0 to COUNT, and both reads return the same bytes | M5: the cache is bypassed on read |
| E2 | after `write`, a `read` of the same range returns the new bytes, before any write-back | M5b: `write` does not update the cached page |
| F0 | after `write` and an immediate DISCARD, a `read` returns the OLD bytes: the write was deferred, not written through | M5c: in-place writes go straight to the filesystem |
| F | after `write`, `fsync` and DISCARD, a `read` returns the NEW bytes | M6: `fsync` writes nothing back |
| F2 | after `write`, 7 s of sleep and DISCARD, a `read` returns the NEW bytes | M6b: the write-back thread never writes |
| G | `fsync` on an SFS file returns 0, and a read after DISCARD returns its data (write-through) | M6c: SFS writes are deferred, so the DISCARD loses them |

**Vacuity, checked before writing.** On a tree without P2, E fails (every read
calls the filesystem), F0 fails (writes go through, so the new bytes survive
DISCARD; DISCARD does not exist, so the op returns `-ENOSYS` and the arm fails
on that), and `fsync` returns `-ENOSYS`.

### A3.8 Size

About 4 to 6 KiB of text: the cache, the thread, three syscalls. The default
build has 48,680 B of headroom (CI on `94c59e5`).

### A3.9 Not gated

- The 1/16 cap and the LRU eviction order (no arm fills the cache).
- Dropping clean pages under memory pressure (A3.6): arm A of
  `smoke-mempressure` creates no cached file pages.
- A write-back failure leaving the page dirty (no arm makes the device fail).
- `MAP_SHARED` coherence (A3.5), unchanged.

### A3.10 Honesty labels

P2 is design only until its arms are green and its mutants are shown red in CI.
QEMU (TCG, virtio-blk) only, not verified on real hardware. It closes no open
defect (OPEN-1/2/12/13, U1 to U3).

### A3.11 Refinements from reading `vfs.c` and `fat32.c`, before code

- **Only overwrites are deferred.** `fat32_write` allocates clusters when a write
  extends the file, and the first write to an empty file sets `f->cookie`, the
  file's first cluster. A write-back that ran later from a copy of the open
  file's `vfs_file` would allocate a second chain, or leave the caller's handle
  with `cookie = 0`. So A3.3 narrows further:
  - a write that ends at or below the file's size on disk is deferred: it only
    overwrites clusters that already exist, and changes neither the size nor the
    chain;
  - a write that extends the file goes through at once (`fs->write`), then the
    cached page is updated, as for SFS.
- **The write-back handle.** Each cached file keeps one copy of its
  `vfs_file`, taken at the first deferred write. Only overwrites use it, and an
  overwrite never changes the first cluster, so the copy stays valid.
- **`unlink` discards; it does not write back.** `vfs_unlink` takes a path. It
  resolves the file under the mount lock (`fs->open`), takes its `ident`, and
  drops the file's pages, dirty pages included, before calling `fs->unlink`.
  Writing back a deleted file would write into freed clusters.
- **`rename` and `truncate` write back first, then drop.** FAT32's `ident` is
  the directory entry's location (`fat32_ident`), so a rename changes it.
  Pages kept under the old `ident` would carry a handle whose directory entry
  has moved, and a page past a truncated end would write into freed clusters.
  Both therefore write the file's dirty pages back, drop all its pages, and only
  then call the filesystem.
- **A file's size in the cache.** Because extending writes go through, the
  size on disk is always the file's true size, and `read` keeps using
  `f->size` as today.

### A3.12 Found by the first boot: the syscall table, and arm G

- **The syscall table.** `MAX_SYSCALLS` was 128, so NSI 128
  (`SYS_PCACHE_PROBE`) panicked at boot in `syscall_register()` (measured:
  `PANIC: syscall_register() past MAX_SYSCALLS`, every local gate). The table
  grows to 192 entries, 512 B of BSS. No other table is sized by the syscall
  count.
- **Arm G is not gated.** An SFS probe needs its own process rooted on the SFS
  mount and an entry in `smnt_pid`, which the destructive SFS self-test waits
  on before it reformats the volume. SFS writes are never deferred by
  construction: `sfs_write` accepts only `off == size`, so the deferral
  condition `off + len <= size` cannot hold for a write of at least one byte,
  and SFS's `shared_write` is 0. Mutant M6c is therefore dropped with the arm.

### A3.13 Review fixes on #177 (Codex P1 and P2)

- **Unmount keeps the mount if write-back fails (P1).** A3.4 said unmount
  writes back first, but `vfs_unmount` ignored the result and dropped the
  pages, so a failed write lost the only copy and the unmount still reported
  success. Now a write-back error leaves the mount, the cache and its dirty
  pages in place, and `vfs_unmount` returns that error. The caller may retry.
  SFS never holds dirty pages (A3.3), so its unmounts (and the destructive SFS
  self-test) cannot meet this path.
- **A cached page records how many bytes are real (P2).** A3.2 bounded reads by
  the descriptor's `f->size`, a snapshot from open. Through another descriptor
  the file can grow (a stale smaller size then reads as EOF) or a fill through a
  stale descriptor can publish a page whose tail is zero-filled, not read.
  - **The fill** asks the filesystem for the whole page and records the bytes it
    returned as the page's valid length `vlen`. The filesystem's own size rule
    decides, as it did before the cache.
  - **A read** copies at most `vlen - at` bytes from a page. When a page it
    found already cached is short, it drops that page (if clean) and fills it
    once more, so a page filled before the file grew is refreshed. A read is no
    longer bounded by `f->size`; it stops at the first page with fewer bytes
    than asked.
  - **A write** into a cached page, deferred or through, raises `vlen` to cover
    the bytes written.
- **Not changed, recorded as a limit.** A deferred overwrite is decided against
  the writer's own `f->size` (A3.11). A stale smaller size only sends the write
  through, which is safe. A stale larger one, after another descriptor
  truncated the file, is the same hazard FAT32 has without the cache: its
  write uses a cluster chain the truncate freed. P2 neither adds nor closes it.

### A3.14 Review fixes on #177 (CodeRabbit); this replaces A3.13's read rule

CodeRabbit's review of `7eed608` showed that A3.13's valid-length rule still
returns different bytes from a direct read. An ext4 hole, or a FAT32 chain that
ends before the file size, gives a short fill with real data after it. A
stale-size descriptor on FAT32 must keep getting what FAT32 itself returns.
The rule below makes the cache serve only bytes a direct read would give.

- **Only whole pages are cached.** A fill that returns fewer than 4,096 bytes is
  not kept; the read falls back to the filesystem. A file's last, partial page
  is therefore never cached (and never deferred: a deferred write needs the
  page cached, so it writes through instead).
- **The cache serves only bytes inside the reader's `f->size`.** A read past
  that goes to the filesystem, which applies its own size rule: FAT32 clamps to
  the descriptor's size, SFS and pdrive to the current size. That is exactly
  the behavior before the cache. A3.13's valid length and refresh are removed.
- **A failed `unlink` keeps the pages.** The file's identity is taken before
  `fs->unlink`, and its pages are dropped only when the unlink succeeded. If it
  fails the file is still there, and so are its accepted writes. (A3.11
  corrected.)
- **The write-back handle keeps the largest size it has seen.** A3.11 kept the
  latest writer's handle, so a stale, smaller size could cut a dirty page short
  and lose bytes another descriptor wrote. Every deferred write was inside its
  own writer's size, so the largest size covers them all. The first cluster is
  the same in every handle of a non-empty file (A3.11).
- **The write-back thread checks the filesystem under the mount lock.** It read
  `m->fs->write` before `mnt_lock_live`, while an unmount could clear `m->fs`.
- **A write that goes through updates the cache whatever the file's `ident`.**
  The guard tested `ident != 0`, and pdrive's first file has `ident` 0, so its
  appends left a stale cached page. A flag now records that the mount is cached.

### A3.15 A deferred write is all or nothing; arm S checks persistence; F2 polls

CodeRabbit's second review of `7eed608` (review 6132414833) found that a
deferred write spanning several pages could change the first page in the cache
and then fail on a later one. The fallback wrote the cache back and then wrote
the range through. If that direct write failed, the caller got an error while
the cache, and possibly the device, held the new bytes of the first page.
Under A3.14 this is not rare: an overwrite reaching the file's last, partial
page always fails at that page, because only whole pages are cached.

- **A deferred write changes no cached byte until every page is held.**
  - First, every page of the range is brought into the cache (`pc_get`). If one
    cannot be (a partial last page, no frame, no slot), the write goes through
    and no cached byte has changed.
  - Then, under one hold of `g_pc_lk`, every page is looked up again. If one
    was evicted in between, nothing is copied and the write goes through.
    Otherwise every page is copied and marked dirty.
  - The fallback write-back of A3.3 is removed: there is no partly deferred
    write left to write back.
  - A write that goes through still updates the pages that are cached, only
    when it succeeds (A3.5).
- **A deferred write is at most 16 pages (64 KiB).** The second step copies
  with interrupts off. A longer overwrite goes through and updates the cache
  (A3.5). This bounds the time spent with interrupts off.
- **Arm S checks persistence.** CodeRabbit's nit on the same review: arm S
  checked only that `sync()` returns 0, which a handler that writes nothing
  passes. Arm S now:
  1. writes 16 bytes of `E` at offset 400 (deferred);
  2. calls `sync()`;
  3. calls DISCARD and reads the 16 bytes back.

  The sentinel becomes `PRADYOS_PC_S sync=0 kept=1`. New mutant **M6c**:
  `vfs_sync_all` writes nothing back. It must turn arm S red.
- **Arm F2 polls instead of sleeping a fixed 7 s.** CodeRabbit's Minor on the
  first review: a fixed sleep leaves about one thread period of slack.
  - A new probe op, `VFS_PC_DIRTY` (2), returns the number of dirty cached
    pages of the descriptor's file.
  - F2 polls it every 250 ms, for at most 20 s, until it is 0, then calls
    DISCARD and reads the bytes back.
  - A stalled thread still fails the arm: it reaches the deadline and the read
    shows the old bytes. The F2 sentinel is unchanged. Mutant M6b (the thread
    never writes) must stay red.
- **Mutant M5b moves.** `pc_rw` no longer writes, so M5b now removes the copy
  in the new all-or-nothing step. Arm E2 must still turn red.
- **Not changed, recorded as limits** (CodeRabbit Minors on the first review):
  - a lookup scans the slot table under `g_pc_lk`;
  - `vfs_pcache_shrink` rescans it for each frame it frees.

  Both are linear in the cache size: 1/16 of PMM frames, 16,384 slots at
  1 GiB. An index and a clean-page LRU list are left to C2.1 P3, which
  rewrites reclaim.

### A3.16 Review fixes on `a22f685` (CodeRabbit review 6133791202)

- **A write through refreshes the write-back handle's size.**
  - The failure: on FAT32, `fat32_write` writes `max(end, f->size)` into the
    directory entry. Take one handle on a 4,096-byte file. It defers an
    overwrite, then appends 4,096 bytes. The append goes through and sets the
    entry to 8,192. The later write-back used the saved handle, size 4,096, and
    set the entry back to 4,096, hiding the append. This needs one handle and
    two writes within 5 s.
  - The fix: after a successful write through on a cached mount, if the file
    has a write-back handle, its size is raised to the writer's size, if
    larger.
  - New arm **X**:
    1. a deferred overwrite at 600;
    2. an append of 16 bytes of `G` at 8,192;
    3. `fsync`;
    4. the file reopened, and 16 bytes read at 8,192.

    Sentinel `PRADYOS_PC_X grown=1`. New mutant **M7** removes the refresh and
    must turn X red.
- **A read past the reader's size writes back the file's dirty pages in that
  range first.**
  - The failure: on pdrive a read uses the file's current size. Take a reader
    whose handle size is stale (0) while another handle has grown the file and
    deferred an overwrite. Under A3.14 that reader went to the filesystem and
    got the old byte.
  - The fix: if any dirty page of the file lies in the part of the read past
    `f->size`, the file is written back before the filesystem is read. A
    write-back error is returned instead of stale bytes.
  - FAT32 clamps to the descriptor's size, so its result is unchanged.
  - Not gated: the probe runs on FAT32, where the case cannot occur, and pdrive
    has no probe.
- **FAT32 unlink tombstones the entry before freeing the chain.**
  - The failure: `fat32_unlink` freed the cluster chain, then wrote the
    tombstone. If the tombstone write failed, the file stayed, A3.14 kept its
    dirty pages, and a later write-back wrote into clusters another file could
    already own.
  - The fix: the tombstone is written first. The chain is freed only if that
    write succeeded. A failure between the two leaks the chain (`fsck`
    reclaims it) instead of sharing it.
  - Not gated: it needs a block-device write error, which no gate injects.
- **Not changed, recorded as a limit: an open handle to an unlinked FAT32
  file.**
  - CodeRabbit's outside-diff Major on `sys_open`'s O_TRUNC pair
    (unlink + create) traces to this.
  - A FAT32 file is named by its directory slot (DDR-1178 A4.2), and FAT32
    keeps no open-file references. After an unlink, a new file can take the
    same slot. A handle to the old file then writes its stale first cluster
    and size into the new file's entry, with or without the cache: a direct
    `fat32_write` does exactly that.
  - The cache neither adds the hazard nor closes it. Closing it needs
    open-file references in the VFS, a change beyond C2.1 P2.

### A3.17 Every filesystem's writes are deferred (operator decision 7324165408)

The operator rejected the A3.3 and A3.11 narrowing on #177 (comment
7324165408). V6 stands as written: every filesystem's writes are deferred, SFS
included. SFS's crash safety must hold: data reaches the disk before the record
that names it, and the write-back path keeps that order. This amendment replaces
A3.3, A3.11's "only an overwrite inside the size" rule, and A3.12's "arm G is not
gated".

**What is deferred after A3.17**

| Write | Where it waits |
|---|---|
| An overwrite of whole cached pages, on FAT32 and pdrive | the page cache (A3.3, A3.15), as before |
| An append, on FAT32, pdrive and SFS | the file's **append buffer** (below) |
| ext4 | none: read-only |

A write still goes through in these cases. Each is a limit, recorded:

- The filesystem refuses it. The refusal is returned at once (see
  "Deciding errors at write time").
- It is larger than the buffer's cap (64 KiB).
- The buffer table is full, or no frame is free.
- On FAT32 or pdrive, it straddles the device end (starts below it, ends past
  it).
- It overwrites a partial last page: such a page is not cached (A3.14).

**The append buffer**

- **Shape.**
  - One per file `(mount, ident)`, at most 16 files at once (`PC_AB`).
  - Each holds up to 16 frames (64 KiB) of bytes `[base, base + len)`.
  - `base` is the file's size on the device when the buffer opened.
  - It is dirty memory: never evicted, counted by the probe's `VFS_PC_DIRTY`.
- **Which writes it takes.**
  - FAT32 and pdrive: a write wholly inside `[base, base + 64 KiB)` that starts
    at or below `base + len`. It may overwrite buffered bytes or extend them.
  - SFS: only a write at exactly `base + len`. SFS is append-only, and any
    other offset gets its own `-ENOSYS`.
  - For SFS, the buffer keeps each write as its own **segment** (at most 4).
- **When it is written back first.** A write the buffer cannot take, on a file
  with a buffer, makes the buffer write back first. The write then proceeds as
  without a buffer. A write-back error is returned to that writer.
- **The writer's size.** The writer's `f->size` becomes `max(f->size, end)`.

**Deciding errors at write time (A3.3's reason 2)**

Two new optional ops:

```c
int  defer_reserve(void *ctx, const struct vfs_file *f, uint64_t base,
                   uint64_t old_end, uint64_t new_end, uint32_t nwrites);
void defer_unreserve(void *ctx, uint64_t base, uint64_t end);
```

`defer_reserve` asks whether the filesystem would accept the buffered bytes
`[base, new_end)` now. It moves the reservation from `old_end` to `new_end`.
It returns 0, or the error the write itself would return. When it refuses, the
write goes to the filesystem and returns that error as before.

| Filesystem | `defer_reserve` decides |
|---|---|
| SFS | `-EPERM` for a versioned handle, `-ENOSYS` if `base` is not the inode's size, `-EFBIG` if extents + `nwrites` reach 4. Each buffered write stays one extent, so `smoke-vfs-bigwrite`'s pinned `rw=-38 ext5=-27` is unchanged. |
| FAT32 | Clusters. The free-cluster count is counted by a FAT scan at mount and kept by `alloc_cluster` and `free_chain`. The extra clusters `new_end` needs are reserved. `alloc_cluster` refuses while free ≤ reserved. |
| pdrive | Bytes against `PDRIVE_MAX_BYTES`, reserved the same way. `pd_write`'s growth check counts the reservation. |

- **SFS has no space check today.** `alloc_run` bumps `next_free` with no bound
  against `total_blocks`. No space error is lost by deferral, because none
  exists. Recorded; not changed here.
- **Errors left for write-back** are device I/O and memory (a frame for SFS
  compression or for pdrive growth). On those the buffer stays dirty, and
  `fsync`, `sync` and unmount return the error, as for FAT32 pages (A3.4).

**Reads**

- Bytes below `base`: as before, from the cache and the filesystem.
- Bytes in `[base, base + len)`: from the buffer.
  - FAT32 clamps to the reader's `f->size`, as its own read does. A new ops
    flag, `size_by_handle`, marks that.
  - SFS and pdrive read to the current size, which the buffer extends.

**Write-back**

- **Order within a file.** The buffer first, then the dirty pages. After the
  buffer lands, the page write-back handle's size is raised to the new end
  (`pc_fh_grow`), so the pages' write-back does not write the old size back
  (A3.16). New mutant **M7** removes that raise and must turn arm X red.
- **How the buffer is written.**
  - FAT32 and pdrive: one `fs->write(base, len)`.
  - SFS: one `fs->write` per segment, in order, each one extent.
  - The reservation is released just before each write, under the mount lock,
    so nothing else can take it. It is taken again if the write fails.
- **Crash order on SFS.** `sfs_write` writes the extent's data blocks, then a
  copy-on-write inode and the B+tree path. `sfs_commit` then calls
  `sfs_write_super`, which issues a barrier before the superblock (DDR-1143
  §10.2): data before the record that names it. The cache writes no SFS block
  itself, so the driver's order holds. Not gated: proving it needs a power cut
  between writes, which no gate can cause. `sfs_selftest_journal` already
  covers the driver's order.
- **When.**
  - The thread: buffers older than 5 s.
  - `fsync` (the file), `sync` (all), unmount.
  - `rename` and `truncate` of the file.
  - `txn_begin` (the mount).
  - A write the buffer cannot take.
- **Dropped unwritten** (the reservation is released): `unlink` after success,
  and the probe's DISCARD.

**Transactions (A3.3's reason 1)**

- **`txn_begin` writes back** the mount's pages and buffers, then starts the
  transaction. It returns the write-back error, if any, and starts none. A3.2
  dropped them unwritten here. That was harmless while only FAT32 deferred and
  only SFS has transactions; it is corrected.
- **Inside a transaction** appends still go to buffers, marked with the
  transaction.
  - `txn_commit` writes them back inside the transaction (SFS holds the
    superblock to commit), then calls `fs->txn_commit`.
  - `txn_abort` drops them, then calls `fs->txn_abort`.
  - So no deferred append crosses into or out of a transaction. Page reads
    still bypass the cache inside a transaction (A3.11).

**Gate arms**

FAT32 arms, on the existing probe, after arm X:

| Arm | Steps | Sentinel |
|---|---|---|
| A | append 16 `H` at the end; DISCARD; reopen; read there | `PRADYOS_PC_A deferred=1` (0 bytes) |
| A2 | append; `fsync`; DISCARD; reopen; read | `PRADYOS_PC_A2 kept=1` |

SFS arms, on a second instance of the probe run with argument `SFS`, rooted on
the SFS mount, sovereign, its pid in `smnt_pid[6]`. The array grows to 7, so
the destructive SFS self-test waits for it (A3.12's condition):

| Arm | Steps | Sentinel |
|---|---|---|
| G | create `/PCG.TXT`; append 16 `G`; DISCARD; reopen; read at 0 | `PRADYOS_PC_G deferred=1` (0 bytes) |
| G2 | append 16 `K`; `fsync`; DISCARD; reopen; read | `PRADYOS_PC_G2 kept=1` |

The SFS instance prints `PRADYOS_PC_GDONE`.

New mutants:

| Mutant | Change | Must turn red |
|---|---|---|
| M8 | SFS `defer_reserve` refuses: SFS appends go through | arm G |
| M9 | the append buffer path is skipped for FAT32 | arm A |
| M9b | `fsync` skips the buffer | arm A2 |
| M7 | (moved) no `pc_fh_grow` after the buffer write-back | arm X |

**Not gated**

- pdrive: it is a RAM volume with no probe.
- The FAT32 cluster reservation under a full disk: no gate fills the FAT
  volume.
- The SFS crash order (above).

### A3.18 Found by the first boots of A3.17

Three gaps in A3.17, each found by a local boot of `smoke-pagecache` and fixed
before any commit of the code:

- **A new handle sees the logical size.**
  - The failure: the kernel's SFS self-test `[sfs] hier dirs` writes 15 bytes,
    opens the file afresh and expects `size == 15`. `vfs_open` took the size
    from the device inode, which is 0 while the bytes wait in the buffer.
    Every gate's boot printed `[sfs] hier dirs FAIL`.
  - The fix: `vfs_open` raises the size it returns to the buffer's end. This
    holds for every filesystem.
  - Not changed, recorded: `vfs_readdir`'s sizes are still the device's,
    because a directory listing names no file identity.
- **A write the buffer cannot take writes it back first, including a write
  wholly below the device end.**
  - A3.17 let a FAT32 write wholly below `base` go past the buffer. That
    handle's size can include buffered bytes (previous fix). `fat32_write`
    writes `max(end, f->size)` into the directory entry, so the entry could
    name bytes the device does not hold yet.
  - Writing the buffer back first means the filesystem's size is always one it
    holds. Page write-back already caps its handle's size at the device end
    while a buffer remains.
- **A full buffer table makes room; it does not refuse.**
  - The failure: arm G read `deferred=0`, while the A arms passed. A debug
    boot (not committed) printed every buffer write-back and drop. The
    kernel's SFS self-tests had filled all 16 slots with appends younger
    than the 5 s age, so G's append found no slot and went through. The
    probe's DISCARD then dropped those 16 buffers.
  - The fix: with no free slot, the oldest buffer of the same mount (the only
    mount whose lock is held) is written back to make room. Only when no
    buffer of that mount exists, or its write-back fails, does the append go
    through.
- **The partial last page is deferred too** (CodeRabbit review 6139400402 on
  `e99cd6e`).
  - The gap: under A3.14 only whole pages are cached, so an overwrite of a
    file's partial last page, such as a one-byte overwrite of a small FAT32
    file, went through. That contradicts "every filesystem's writes are
    deferred".
  - The fix, on FAT32 and pdrive (in-place filesystems), lets the append
    buffer start at the last page's boundary:
    1. A write that starts inside the partial last page opens a buffer with
       `base` = that page's first byte.
    2. The buffer is filled with the device's bytes `[base, size)`. The read
       must return all of them, or the buffer is not opened, so a short fill
       never publishes zeros (A3.14's rule).
    3. Overwrites inside the tail and appends past it then wait in the same
       buffer.
    4. Its write-back is one `fs->write(base, len)`, which rewrites the tail
       in place and extends the file. The cluster reservation counts from
       `base`, so it is generous by the tail's clusters.
  - SFS has no in-place overwrite (`-ENOSYS`), so nothing changes there.
  - Writes that still go through are bounded-resource fallbacks only: larger
    than the cap, no slot after making room, or no frame.
  - New FAT32 arms:

    | Arm | Steps | Sentinel |
    |---|---|---|
    | T | a 1-byte overwrite inside the partial last page; DISCARD; read | `PRADYOS_PC_T deferred=1` (old byte) |
    | T2 | the same overwrite; `fsync`; DISCARD; read | `PRADYOS_PC_T2 kept=1` (new byte) |

    New mutant **M10**: the tail buffer is not opened, so the overwrite goes
    through. It must turn T red. M9b (no buffer write-back) also turns T2
    red.
- **An SFS write-back that fails part way resumes; it never repeats**
  (CodeRabbit on `e99cd6e`).
  - Each segment `sfs_write` accepts leaves the pending part of the buffer
    before the next is written: `sent` and `sseg` advance, and `[base,
    base + sent)` is on the device.
  - A later write-back resumes at the first segment not accepted, at offset
    `base + sent`, which is the inode's size. So a committed segment is
    never sent again, and SFS never sees it at a stale offset (it would
    refuse with `-ENOSYS`).
  - The reservation for the remaining range is taken again, as A3.17 says.
- **The SFS free-space GC self-test fsyncs before each unlink.**
  - The failure: `smoke-fs` failed on `[sfs] freelist persist OK`
    (measured: `freelist ondisk runs=0`).
  - The test writes 64 KiB to `/GC.TMP` and unlinks it, eleven times. It
    expects the extent to reach the disk and its blocks to be reclaimed.
  - Its writes now wait in the buffer, and an unlink drops a buffer before
    write-back, so no block was allocated or freed. Its own
    `free-space GC OK` (`grew=62`) then passed without exercising reclaim
    at all.
  - The fix: `vfs_fsync` after each write puts the extent on the device
    before the unlink, as the test intends. Neither assertion changes.
- **Arms A and A2 append at the file's actual end** (`lseek(fd, 0, SEEK_END)`),
  not a fixed offset.
  - Measured under M9b (no buffer write-back): X's append never reached the
    device, so A2's fixed offset `FILE_LEN + 16` lay past the reopened end.
    A2's write then went through with a gap, and A2 read back `kept=1` on a
    broken kernel.
  - With the actual end, each arm tests its own step whatever an earlier arm
    left behind. M9b's own arm is A2.
- **Measured** (local, QEMU TCG): before the tail fix, `smoke-pagecache`
  printed all 13 sentinels, `G deferred=1` and `G2 kept=1` included. The
  tail fix is measured with the full chain.

### A3.19 Review fixes on `883fe37` (CodeRabbit review 6146292604 and 4766064159)

Written before the code. Each item names the finding, the mechanism, and the
fix.

- **A reservation counts only growth, and is given back exactly**
  (4766064159, 4766019023).
  - The defect: a tail buffer (A3.18) starts at the partial last page, and
    its reservation counted from that page, not from the device's end.
    - FAT32 reserved the clusters the file already holds.
    - pdrive reserved bytes inside the file's existing capacity.
    - On a full volume, a one-byte overwrite of the tail was refused a
      buffer and went through, so it was not deferred.
    - The release was computed from a range too. A release from `base`
      could exceed what was reserved; the clamp at 0 then hid the error by
      taking from other buffers' reservations.
  - The fix changes the op's shape, so release is exact by construction:
    - `defer_reserve(ctx, f, dev_end, old_end, new_end, nwrites)` returns
      the units it reserved (0 or more) for growth from `old_end` to
      `new_end`, or a negative value to refuse. `dev_end` is the device's
      current end; SFS checks it against the inode size as before.
    - `defer_unreserve(ctx, units)` gives back exactly those units.
    - The buffer keeps the sum it holds (`resv`) and the device's end when it
      opened (`dend`). A buffer opens with `old_end = dend = f->size`, so a
      tail write that does not grow the file reserves nothing.
    - Write-back gives back `resv` just before the writes. If a write fails,
      it reserves again from `max(dend, base + sent)`.
    - A drop gives back `resv`.
  - Per filesystem:
    - FAT32: `clus(new_end) - clus(old_end)`, and 0 units is never refused.
      This is still generous when the chain is longer than the size needs.
    - pdrive: the bytes past `max(old_end, cap)`, which is exactly what
      `pd_write` will charge. The file's capacity cannot change while a
      buffer exists, because a write the buffer does not take writes it back
      first (A3.18).
    - SFS: 0 units; it keeps no space account (A3.17).
  - New FAT32 arm **T0**:

    | Arm | Steps | Sentinel |
    |---|---|---|
    | T0 | arm T's one-byte overwrite inside the partial last page, then a probe of that file's buffer reservation, before T's DISCARD | `PRADYOS_PC_T0 noresv=1`: a buffer exists and holds 0 units |

    - The probe is `VFS_PC_RESV` (op 3). It returns the file's buffer's
      `resv`, or `-ENOENT` if the file has no buffer. It is per file, so
      buffers of other files on the mount cannot change it.
    - New mutant **M11**: the buffer opens with `old_end = base` (the bug
      above). It must turn T0 red.
    - Before M11 counts, check that T0 is not vacuous. The file is
      `FILE_LEN + 32` = 8,224 bytes, so its last page holds 32 bytes, and
      FAT32's cluster is at most 4 KiB on the 64 MiB gate image. M11
      therefore reserves at least one cluster. This is to be measured, not
      assumed.
  - Not gated: a literal full volume. Filling the 64 MiB gate image under
    TCG costs too much time, and other probes share that image. T0 gates the
    mechanism instead: a write that does not grow the file reserves nothing,
    and 0 units is never refused.
- **The tail buffer does not read the device under a dirty cached page**
  (4766019029).
  - A3.14 caches only whole pages, so the partial last page is normally
    never cached. A page cached while the file was longer, or under a larger
    handle size, can be.
  - Before a tail buffer fills from the device, if `pc_dirty_in(base, be)`,
    the file is written back first. If that write-back fails, no buffer is
    opened and the write goes through. That path already updates cached
    pages (`pc_update`).
- **Buffer write-back updates cached pages** (4766019029).
  - Once a segment is on the device, `pc_update` copies it into any valid
    cached page over that range. A clean page can then never serve bytes
    older than the device's.
- **Mount-time FAT32 geometry is checked** (4766018991).
  - A mount is refused when any of these holds:
    - `spc == 0`;
    - `total_sec <= data_start`;
    - the FAT is too small to describe the clusters
      (`fatsz * 128 < total_clus`).
  - Without this check, a crafted BPB makes the free-cluster scan read past
    the FAT.
  - Every refusal frees the mount's three pages; before this, it leaked
    them.
- **The free-cluster scan checks its reads** (4766018998).
  - The mount's FAT reads use a checked read. A failed read fails the mount,
    instead of counting clusters from a stale buffer.
  - Not changed, recorded: the runtime FAT reads (`rd_fat` in `fat_next`
    and `alloc_cluster`) and `fat_set`'s writes (4766019014) still ignore
    the device's result. This is pre-existing across FAT32 and out of this
    PR's scope; it is carried to the handoff.
- **`pc_drop` reads a buffer slot under `g_pc_lk`** (4766019039).
  - Another mount's lock holder claims free slots under `g_pc_lk`. Reading
    `used`, `mnt` and `ident` without that lock could race the claim.
  - The match is now decided under the lock. A slot that matches belongs to
    this mount, whose lock is held, so it cannot change before the drop.
- **`vfs_read` re-finds the buffer after the read below it** (4766019059).
  - The read below the buffer goes through `vfs_read_dev`. That function can
    write the file back (A3.16, a dirty page in range), which writes and
    frees the buffer.
  - Copying from the old slot then read zeroed frames, which gave a short
    read. A slot that another mount had reused meant another file's bytes.
  - After that read, the buffer is looked up again. If it is gone, the rest
    `[b0, end)` comes from `vfs_read_dev`.
- **`vfs_read` reads past the buffer's end** (4766019050).
  - A read that ends past `b1` now reads `[b1, end)` from `vfs_read_dev`.
    Before, it returned short.
  - FAT32's own size rule still applies there: it clamps to the reader's
    size.
- **`VFS_PC_DIRTY` counts only the unwritten part of a buffer** (4766019071).
  - It counts the pages over `[sent, len)`, not over `[0, len)`. After a
    partial SFS write-back, the written segments are no longer dirty.
- **Answered as limits, not changed:**
  - 4766019065, an `O_APPEND` race: `sys_write` reads the handle's size
    before the mount lock, so two appenders through different handles can
    pick the same offset. This is pre-existing and independent of the cache.
    It is carried to the handoff.
  - 4766019014, `fat_set`'s ignored write errors: as above.
- The test seed is fsynced before the first DISCARD (4766019077).
  - Under A3.17, the probe's seed writes wait in the buffer. A DISCARD
    before they reach the device would drop them, and the later arms would
    then run on a file that does not exist on disk.
  - The comment that cites A3.11 for the seed is corrected.

### A3.20 Found on `968e949`: a FAT32 long name moves to a new file, and two review fixes

Written before the code. Each item names the evidence, the mechanism, and the
fix.

- **A FAT32 long name moves to the next file created in the freed slot.**
  - Evidence:
    - `build-and-boot (shard 6)` on `968e949` failed `smoke-rename`
      ([run 46857436995](https://github.com/prady4the4bady/Prady4OS/actions/runs/46857436995/job/143378038501)):
      `[rename] FAIL: the OLD long name still resolves after mv (DDR-958)`.
      Shard 6 passed on `883fe37`.
    - Locally on `968e949` the gate failed 2 of 3 runs. In three more runs
      with `ls /` added after the last step, `ls` listed both
      `LongFileName.txt` and `RENLFN.TXT` every time.
    - A local run that created `/NEWSLOT.TXT` after the `mv` printed
      `slot-probe-5q1`, the new file's bytes, for `cat /LongFileName.txt`.
      `ls` then listed `LongFileName.txt`, not `NEWSLOT.TXT`. In a second
      run, `/AETHER.TXT` (written by the AETHER agent at boot) took the slot
      first and was listed as `LongFileName.txt` instead.
  - Mechanism:
    - `fat32_rename` copies the 8.3 record to a new slot and tombstones the
      old one. The VFAT fragments before the old record stay on disk
      (DDR-958 §3). The same holds for `fat32_unlink`.
    - `dir_scan` drops collected fragments only when it steps over the
      `0xE5` byte. `dir_alloc_slot` hands that `0xE5` slot to the next
      create, so the byte is gone.
    - `dir_scan` then attaches the old fragments to the new record. It never
      checks the VFAT checksum that each fragment carries (byte 13), which
      ties the fragment to one 8.3 name.
    - The defect dates from DDR-958, not from this PR. This PR's deferred
      writes changed when AETHER.TXT is created, so that create now often
      falls between the `mv` and the gate's final `cat`.
  - Fix, in `dir_scan`:
    - Each fragment's checksum must equal the checksum of the 8.3 name that
      follows: `sum = ((sum & 1) << 7) + (sum >> 1) + name[i]` over the
      11 name bytes, 8 bits.
    - A fragment whose checksum differs from the run before it starts a new
      run.
    - If the checksum fails, the record shows and matches its 8.3 name only.
    - This also covers fragments orphaned by `fat32_unlink` and by other
      tools. `fat32_create` writes no fragments, and the image tools write
      correct checksums, so no valid long name is lost.
  - New arm 8 in `smoke-rename`. After arm 6's last `cat`:
    - create `/NEWSLOT.TXT` holding `slot-probe-5q1`;
    - print `MARK-SLOT-5q1`;
    - `cat /LongFileName.txt` must print `cat: cannot open /LongFileName.txt`;
    - `cat /NEWSLOT.TXT` must print `slot-probe-5q1`.
    - Both are checked after the marker only.
    - Vacuity: the two local runs above are the unfixed tree. In both, the
      old name opened a file after the create, so the first check fails
      there.
  - Mutant **M19**: the checksum comparison in `dir_scan` removed. Expected
    red on arm 8. M12 to M18 already name P1 mutants in this record, so
    the new ones take the next free numbers.
- **`vfs_read` enters the buffer path for a read that starts past the
  buffer** (CodeRabbit 4767977535, Major).
  - The path was taken whenever `end > b0`. For `off >= b1`, `e0 = b1` is
    below `off`. The count `e0 - off` went negative, and the A3.19 suffix
    read wrote to `buf - (off - e0)`, before the caller's buffer, for
    `end - e0` bytes.
  - A read past EOF while a buffer is live therefore returns a negative
    count. On pdrive, with a stale-size handle, it writes before `buf`.
  - Fix: the buffer path requires `off < b1`. Then
    `off <= s0 < e0 <= end`, and every subtraction is non-negative. A read
    from `b1` on goes to `vfs_read_dev` alone, under the filesystem's own
    EOF rule.
  - New arms, each read while the append buffer is still live:

    | Arm | Volume | Steps | Sentinel |
    |---|---|---|---|
    | A0 | FAT32 | after arm A's append at `ae`, read 4 bytes at `ae + 24` | `PRADYOS_PC_A0 pasteof=1` (the read returns 0) |
    | G0 | SFS | after arm G's write of 16 bytes at 0, read 4 bytes at 24 | `PRADYOS_PC_G0 pasteof=1` |

    - Vacuity: on `968e949`, A0 reads `e0 - off = -8`, plus 0 from the
      device, because FAT32 clamps at the handle's size. G0 reads -8 plus
      what the SFS device returns at 16 for a file with no bytes on disk.
      Neither is 0.
  - Mutant **M20**: the `off < b1` condition removed. Expected red on A0
    and G0.
  - `smoke-pagecache` goes from 16 to 18 sentinels.
- **FAT32 mount checks the volume against the device** (CodeRabbit
  4767867822).
  - `total_sec > bd->capacity_sectors` refuses the mount. Every in-tree
    block driver sets `capacity_sectors`.
  - `num_fats == 0` refuses the mount. With no FAT, the free scan would
    read the data region as a FAT.
  - Not gated:
    - The boot mounts one FAT volume, built well-formed by `fat-image`.
    - A malformed-image arm needs a second FAT disk and a mount path for it,
      and no gate has one.
    - The checks are two comparisons on the boot sector, and the boot's own
      volume must still mount. Every FAT gate checks that.
- **Answered as limits, not changed:**
  - CodeRabbit's Minor on review 6148818048: a write that spans the last
    whole page and the partial last page is written through, not deferred.
    - The data is correct, and the write-through updates any cached page.
    - Deferring it needs a buffer that starts inside a whole page, which
      neither A3.17 nor A3.18 has. This is carried to the handoff.
  - 4766019065, the `O_APPEND` race:
    - CodeRabbit confirmed it predates this PR (4767890714).
    - A fix needs the file-wide end, including buffered appends, not the
      handle's size. It is carried to the handoff, as in A3.19.
  - 4766019014, `fat_set`'s ignored write errors: FAT32's runtime I/O
    errors, carried as in A3.19.

### A3.21 Found on `41fcd1a`: the FAT32 cluster count can wrap (CodeRabbit 4770477789)

- **Mechanism.** `fat32_mount` computes
  `total_clus = (total_sec - data_start) / spc + 2` in 32 bits.
  - Take `reserved = 0`, one FAT, `fatsz32 = 1`, `spc = 1` and
    `total_sec = capacity_sectors = 0xFFFFFFFF`.
  - Every A3.19 and A3.20 check passes, `data_start = 1`, and the count is
    `0xFFFFFFFE + 2 = 2^32`, which wraps to 0.
  - The FAT-size check `fatsz32 * 128 < total_clus` then passes for a
    one-sector FAT, and the free scan is skipped. Later allocation walks a
    FAT that cannot hold the volume's clusters.
- **Fix, before any code:**
  - `reserved == 0` refuses the mount. The FAT would then start in the boot
    sector, which no FAT32 volume does.
  - The count is computed in 64 bits. The mount is refused when it exceeds
    `0x0FFFFFF7`, the cluster numbers FAT32 can name (0 to `0x0FFFFFF6`), or
    when the FAT has fewer entries than the count. Only then is it stored
    in the 32-bit `total_clus`.
  - The cap also keeps `cl * 4` in the free scan inside 32 bits.
- **Not gated**, for A3.20's reasons:
  - The boot mounts one FAT volume, built well-formed by `fat-image`.
  - A malformed-image arm needs a second FAT disk and a mount path for it,
    and no gate has one.
  - The boot's own volume must still mount, and every FAT gate checks that.
- **Checked by arithmetic, not by a mount:** the example above now fails
  the cap (`2^32 > 0x0FFFFFF7`). That the `fat-image` volume still mounts
  is shown by the FAT gates (`smoke-rename`, `smoke-pagecache` and the
  others), run locally and in CI on the code commit.
- **Local mount diagnostic, after the fix** (QEMU TCG, not a gate;
  CodeRabbit 4772476302). The boot's FAT image was copied, its boot sector
  patched, and attached as the FAT disk, with the SFS disk behind it:

  | Image | `41fcd1a` | `bbea36f` |
  |---|---|---|
  | unpatched | not run | mounts FAT32 |
  | `reserved = 0` | not run | refused; SFS mounts |
  | the example above (count wraps to 0) | **mounts FAT32** | refused; SFS mounts |
  | `reserved = 1`, same geometry (count `0xFFFFFFFF`) | refused | refused |

  - The wrap row is the A3.21 case: it mounts before the fix and is refused
    after it, before the free scan.
  - The last row does not isolate the new `0x0FFFFFF7` cap. The older
    FAT-size check (`fatsz32 * 128 < count`) refuses it on both builds.

### A3.22 Found on `bbea36f`: writes that cross the end of the file are written through (CodeRabbit 4772601064)

- **Mechanism.** On an in-place filesystem (FAT32, pdrive), `vfs_write`
  defers a write in one of two ways:
  - the append buffer (A3.17, A3.18) takes a write that starts at the
    file's size `S`, or inside the partial last page `[P, S]`, where
    `P = S & ~(PC_PG - 1)`;
  - the page cache (A3.3, A3.11) takes a write that ends at or before `S`,
    but caches only whole pages (A3.14): a write that touches the partial
    last page `[P, S)` is refused by `pc_get` and written through.
- Two kinds of write fit neither, and go to `fs->write`:
  - **Span:** `off < P` and `off + len > P`. Examples, on an 8,224-byte file:
    64 bytes at 8,190 (across the end), and 2 bytes at 8,191 (inside the
    size, but into the partial last page). When `S` is a whole number of
    pages, `P = S`, and the span is a write across the end.
  - *Correction (found on `d647a44`, CodeRabbit 4776118534).* The first
    draft of this section had the condition `off + len > S` and said the
    2-byte write at 8,191 "already goes to the page cache". That was wrong:
    A3.14 keeps the partial page out of the cache, so that write went to
    `fs->write`. The condition is `off + len > P`.
  - **Hole:** `off > S`. The buffer opens only at `S` or below.
- The A3.20 limit ("a buffer that starts inside a whole page") is withdrawn.
  The span does not need one: it splits at `P`.
- **Fix, before any code:**
  - **Span:** on an in-place filesystem with both paths on, a write with
    `off < P` and `off + len > P` is done in two parts, in
    order, under the mount lock:
    1. `[off, P)` is a write that ends inside the size. It goes the usual
       way: the page cache defers it.
    2. `[P, off + len)` then starts at `P`. The append buffer takes it, as
       an A3.18 tail buffer when `S` is partial (whether `off + len` is
       inside `S` or past it), or as an append when `P = S`.
  - The result is the first part's count, plus the second's when the first
    was whole and the second succeeded. A failed second part is a short
    write: the first part is already done.
  - **Hole:** on an in-place filesystem, a write at `off > S` opens a buffer
    at `S`. The buffer holds zeros for `[S, off)`, then the data.
    - The flush writes the zeros like any other byte, so the device gets a
      hole of zeros, as `fs->write` would give.
    - `defer_reserve` already reserves the growth past `S`.
  - Unchanged: either part falls back to `fs->write` when its own path
    refuses (a part over 16 pages for the cache, or over `PC_AB_MAX` for the
    buffer, a full handle table, a failed reserve). These are the bounded
    fallbacks of A3.11 and A3.17.
  - SFS has neither case: `sfs_write` refuses `off != size` with `-ENOSYS`.
- **New arms** (`smoke-pagecache`, FAT32):

  | Arm | Steps | Sentinel |
  |---|---|---|
  | T3 | on `/PCACHE.TXT` (8,224 bytes after T2), write 64 bytes at 8,190; DISCARD; reopen; read 34 bytes at 8,190 and the size | `PRADYOS_PC_T3 deferred=1` (old bytes on both sides of `P`, size 8,224) |
  | T4 | the same write; fsync; DISCARD; reopen; read 64 bytes at 8,190 | `PRADYOS_PC_T4 kept=1` |
  | T5 | `/PCSPAN.TXT`, 4,096 bytes, fsynced; write 8 bytes at 4,092; DISCARD; reopen; read 8 bytes at 4,092 | `PRADYOS_PC_T5 deferred=1` (4 old bytes, size 4,096) |
  | T6 | the same write; fsync; DISCARD; reopen; read 8 bytes at 4,092 | `PRADYOS_PC_T6 kept=1` |
  | T7 | on `/PCACHE.TXT` (8,254 bytes after T4, `P` = 8,192), write 2 bytes at 8,191; DISCARD; reopen; read 2 bytes at 8,191 and the size | `PRADYOS_PC_T7 deferred=1` (the two `U`s from T4, size 8,254) |
  | T8 | the same write; fsync; DISCARD; reopen; read 2 bytes at 8,191 | `PRADYOS_PC_T8 kept=1` |
  | H0 | write 4 bytes at size + 100; DISCARD; reopen; read the size | `PRADYOS_PC_H0 deferred=1` (size unchanged) |
  | H | the same write; fsync; DISCARD; reopen; read 104 bytes at the old size | `PRADYOS_PC_H kept=1` (100 zeros, then the data) |

  - Vacuity: on `bbea36f`, T3, T5 and H0 are written through. The DISCARD
    then finds nothing to drop, and each reads the new bytes or the new
    size: `deferred=0`. On `d647a44`, T7 is written through (its end is
    inside `S`, so the first condition did not split it): `deferred=0`.
  - T4, T6, T8 and H check that the deferred bytes reach the device. They pass
    on `bbea36f` too; they are not the mutants' arms.
- **Mutants:**
  - **M21**: the span split disabled. Expected red on T3, T5 and T7.
  - **M21b**: the hole buffer disabled. Expected red on H0.
- `smoke-pagecache` goes from 18 to 26 sentinels (A3.23 adds 2 more).

### A3.23 Found on `d647a44`: a hole is filled from a stale handle's size (CodeRabbit 4776165808)

- **Mechanism.** `f->size` is the handle's copy of the size, taken at open
  and moved only by that handle's own writes. Another handle can grow the
  file and write it back (fsync, or the age flush) without this handle
  seeing it.
  - Example (pdrive or FAT32): handles A and B open a 16-byte file. B
    appends 8 bytes and fsyncs; the file is 24 bytes. A writes 4 bytes at 40.
  - A3.22's hole path opens a buffer at A's `S` = 16 and fills `[16, 40)`
    with zeros. The flush writes those zeros over B's 8 bytes.
  - `fs->write` (the merge base) writes only `[40, 44)`, so B's bytes
    survive. The hole buffer is the regression.
  - The same happens after `pc_ab_flush` inside `pc_ab_write`: the flush
    moves the device's end, and the open path then reads the handle's
    `S`.
  - The tail buffer (A3.18) and the span (A3.22) do not have this fault:
    each writes only bytes it read from the device or was given.
- **Fix, before any code:**
  - New optional filesystem op `cur_size(ctx, f, &size)`: 0 and the file's
    current size, or -1 when the filesystem cannot vouch for it.
    - FAT32: read the handle's directory entry. -1 when the read fails, the
      entry is free or deleted, or its first cluster is not the handle's
      (the handle no longer names that file, or it opened the file empty and
      another handle gave it clusters).
    - pdrive: the table entry's size; -1 when the entry is not in use.
    - SFS does not need it: `sfs_write` refuses `off != size`.
  - In `pc_ab_write`, before a hole buffer is opened (`off > S`, in-place
    filesystem), the size is refreshed under the mount lock:
    - `cur_size` returns 0: the handle's `S` becomes the larger of the two.
      If `off` is still past it, the hole buffer opens at the new `S`.
      Otherwise the write is no longer a hole and takes the usual
      decision (append, tail buffer, or the usual way).
    - No `cur_size`, or -1: no hole buffer. The write goes the usual way,
      to `fs->write` (the merge base's behaviour). This is a bounded
      fallback like those of A3.11 and A3.17.
  - Unchanged: the zeros written are only `[S, off)` with the refreshed
    `S`, so bytes below the file's current end are never overwritten by
    the fill.
- **New arms** (`smoke-pagecache`, FAT32, file `/PCSTALE.TXT`):

  | Arm | Steps | Sentinel |
  |---|---|---|
  | R0 | A creates it with 16 bytes, fsync; B opens it, writes 8 bytes at 16, fsync; A writes 4 bytes at 40; DISCARD on A; reopen A; read the size | `PRADYOS_PC_R0 deferred=1` (size 24: A's write was deferred, and DISCARD dropped it) |
  | R | B writes 8 more bytes at 24, fsync (32); A (size 24) writes 4 bytes at 40, fsync; close both; reopen; read 44 bytes | `PRADYOS_PC_R kept=1` (16, 8 and 8 bytes of data, 8 zeros, then A's 4 bytes) |

  - Vacuity: on `d647a44`, R fills `[24, 40)` with zeros, so B's second 8
    bytes read as zeros: `kept=0`. R0 passes on `d647a44` (the hole buffer
    is deferred there too); it guards the fallback, so that a refresh
    which always fails, and writes every hole through, shows red.
- **Mutants:**
  - **M22**: the refreshed size not applied (A keeps its stale `S`).
    Expected red on R.
  - **M21b** (A3.22, the hole buffer disabled) also lands on R0.
- `smoke-pagecache` goes from 26 to 28 sentinels.

### A3.24 Found on `41fcd1a` and `d647a44`: the FAT32 free count makes boot 10 s slower, and `smoke-perrestore` fails

- **Failing artefacts.** `build-and-boot (shard 4)` failed at
  `smoke-perrestore` on `41fcd1a` (run 46894374464) and on `d647a44` (run
  46971233710): "dock never listed both minimized windows". It passed on
  `bbea36f` and on `dev/phase1`.
- **How the gate fails.** The gate starts three click injectors at once.
  The third waits for `PRADYOS_WM_DOCK n=2` for at most 60 s; on expiry it
  clicks anyway (DDR-1036 recorded this fall-through and left it).
  BETA's minimize line came this long after the gate started:

  | Run | Head | BETA minimized | Result |
  |---|---|---|---|
  | 46641747821 | `dev/phase1` `212ffa6` | 47 s | pass |
  | 46647819993 | `7eed608` (before A3.17) | 47 s | pass |
  | 46830090611 | `883fe37` (A3.17) | 50 s | pass |
  | 46921812098 | `bbea36f` | 53 s | pass |
  | 46894374464 | `41fcd1a` | 64 s | fail |
  | 46971233710 | `d647a44` | 67 s | fail |

  Past 60 s, the third injector clicks BETA's dock tile before ALPHA is
  minimized, and `n=2` never comes.
- **Why boot is slower.** The gates that stop at their sentinel lost about
  8 s from `883fe37` on (`smoke-syswait` 26-29 s before, 37-38 s after, in
  CI). Locally (QEMU TCG, `smoke-syswait`, no ext4 disk, two runs each):

  | Tree | `probe-block-begin` (guest ms) | Wall |
  |---|---|---|
  | `212ffa6` | 2,351; 2,324 | 27 s; 27 s |
  | `d647a44` | 3,663; 3,668 | 37 s; 39 s |

  The whole difference is before `[fs] mounted fat32`: four heartbeats
  (2 s of guest time) on `d647a44`, none on `212ffa6`.
- **Mechanism.** A3.17's free-cluster count, run at mount, reads the FAT
  one sector per block request. The test volume's FAT is 1,009 sectors
  (64 MiB, 512-byte clusters), so the mount makes about 1,009 virtio-blk
  requests.
- **Fix, before any code:** the count reads the FAT in runs of up to 64
  sectors (the virtio-blk bounce, DDR-1208), into a 32 KiB buffer allocated
  for the count and freed after it. If that allocation fails, the runs are
  8 sectors, into the 4 KiB `fatbuf`. Unchanged:
  - clusters 2 to `total_clus - 1` are counted, as before;
  - a failed read fails the mount (A3.19);
  - the count runs after the A3.19-A3.21 geometry checks, so a run never
    reaches past the FAT (`fatsz32 * 128 >= nclus`, A3.21).
- **Evidence for the fix, no new gate.** The fix changes how long the count
  takes, not what it counts. Every existing FAT32 gate covers the count
  (A3.17's `defer_reserve` refuses on a wrong one).
  - Expected: `probe-block-begin` back near 2.3 s locally.
  - Expected in CI: `smoke-perrestore` green, with BETA minimized well
    inside 60 s.
  - The injector's 60 s fall-through (DDR-1036) is not changed here: it is
    a gate's behaviour, and changing it is the operator's (7302991087).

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

### A4.11 A stopped first phase ends the pass (CodeRabbit on #181, d758d17)

**The finding.** `reclaim_over_limit` passed no stop pointer to
`reclaim_scan`. If the scan of an over-limit mm stops on `-EIO`, the first
phase moves on, and the ring loop in `swap_reclaim` then visits the same mm.
`evict_one` mapped the failed page back and `rc_cursor` was left on it, so
the second phase writes the same page again. One pass can then cost two
failed writes for that mm, against A2.18's bound of one.

**The path is real.** It needs only a limited mm over its limit and a
failing device (A2.18's path, DDR-1208's failed request). Both phases run
under the faulting thread's mm lock.

**The fix.** `reclaim_over_limit(own, &stop)` passes the stop on to
`reclaim_scan` and ends its loop when the scan stops. `swap_reclaim` returns
what the first phase freed when it stopped, without running the ring loop.
- `-EIO`: the pass costs one failed write, within A2.18's bound.
- `-ENOSPC`: the store is full, so the ring loop could take nothing; A2.12's
  entry test ends the next pass the same way.
- Frames the first phase already freed stay counted in `got`. A scan that
  ends without a stop still falls through to the ring loop, as before.

**Not gated.** No arm makes the device fail or fills the store during arm G
(A2.18's reason). The change moves no line M23 or M23b edits, and no arm's
path when every write succeeds: `stop` is 0 there, and the code runs as
before.

## Amendment 5: P4a (`mlock`) rechecked against `bf93d1f`, before it is built

Written before the code. Section 2's P4 row holds two features. This amendment
splits it:

- **P4a** is `mlock` and `munlock`, designed here.
- **P4b** is 2 MiB huge pages for `MAP_HUGETLB`. It gets its own amendment, for
  two reasons:
  - **Scope.** Every user page-table walker must first handle a PS entry
    (section 2): `vmm_user_range_ok`, the fork walk, `unmap_range`, reclaim, and
    `vmm_cow` and `vmm_protect_range`. That is a separate change, with its own
    mutants (M9, M9b).
  - **Size.** On `f624ce0`, CI printed the `LOCKDEP=1` kernel at 1,860,056 B
    against the 1,867,776 B gate (run 47740645305), 7,720 B of headroom. P4b's
    walker changes may not fit. Raising the stage-2 chunk count is a boot-loader
    change, so it is the operator's (7302991087). P4b's amendment measures the
    cost before asking.

This amendment is based on `dev/phase1` = `bf93d1f` (#181, P3).

### A5.1 What the tree gives P4a

- **Reclaim reaches a page through one function.** `evict_one(mm, va, probe)`
  (`kernel/mm/swap.c`) applies the candidate rule (section 2, V2) and is called
  by the clock scan (`reclaim_scan`) and by `SWAP_PROBE_EVICT`. A refusal there
  covers every eviction.
- **Only the mmap arena is ever evicted** (A1.3: `evict_one` refuses outside
  `[VMM_MMAP_BASE, VMM_MMAP_TOP)`). So a lock matters only for arena pages.
  Stack and image pages are never swapped today.
- **`mmap` is eager** (`sys_mmap.c`: demand paging is deferred). After `mmap`,
  every page of an area is present unless reclaim has since swapped it out.
- **Swap-in of a range exists, but it kills on failure.**
  `swap_prefault_locked(mm, va, len, writable)` walks the range with
  `swap_walk_locked` under `mm->lock`. When the walk fails, it raises an
  uncatchable `SIGKILL` (A1.10 point 4: it serves user copies, which then
  return `-EFAULT`).
- **`SWAP_PROBE_STATE` reports only "is this leaf a swap entry"** (1 or 0). It
  cannot show that a page is COW-shared.
- **`munmap` is whole-area**: partial `munmap` is deferred.
- **`exec` builds a new address space** and destroys the old one
  (`sys_exec.c`). Every PTE of the old image goes with it.
- **The fork walk rebuilds each child leaf from an explicit mask**
  (`vmm_cow.c`, the `childflags` lines). A bit not in that mask is not copied.
- **PTE bits 58:52 are ignored by the MMU.** 52 (`PTE_SW_SHMEM`), 53
  (`PTE_SW_EVERW`) and 54 (`PTE_SW_SWAP`) are taken; 55 is free.

### A5.2 The lock is a PTE bit, and the count is a walk

- **`PTE_SW_LOCKED` = bit 55**, on a present user leaf in the arena. This
  follows `PTE_SW_EVERW` (DDR-1189 A4): per page, no new per-frame or per-area
  state, so it needs no area splitting for a partial `mlock`.
- **`evict_one` refuses a leaf that carries it**, with `-EBUSY`, a new code
  distinct from the candidate rule's `-EINVAL`. The check comes **after** the
  candidate rule and the reference-count check. So `-EBUSY` means "evictable
  but for the lock", and a COW-shared page still answers `-EINVAL`. Arm H3
  relies on that order. `reclaim_scan` already treats any refusal other than
  `-ENOSPC` and `-EIO` as "skip this page".
- **The locked count is a walk, not a counter** (A4.2's reason: a counter must
  be exact at every site that adds or removes a leaf, and a missed site skews it
  silently). `mlock_count(mm)` counts present arena leaves that carry the bit.
  It runs only inside `mlock`, under `mm->lock`. The cost is O(mapped arena
  pages) per `mlock` call, recorded.
- **Every rebuild of a user leaf must carry the bit**, as for EVERW:
  - **`vmm_cow_fault`** (the COW break). The new leaf's flags are built
    fresh; they gain `e & PTE_SW_LOCKED`. A locked page made COW by a fork
    stays locked in the parent once the parent writes it.
  - **`vmm_protect_range`**. Its mask gains `PTE_SW_LOCKED`, so `mprotect` on
    a locked page keeps the lock.
  - **`map_core`** keeps the bit when it is passed in its flags (its mask gains
    it). No path passes it today, so nothing changes.
- **Fork does not copy it.** The `childflags` mask does not include bit 55, so
  the child's leaves are unlocked. This is POSIX: memory locks are not
  inherited by `fork`.
- **A locked page made COW by fork** is not a reclaim candidate anyway
  (`PTE_SW_COW`, refcount 2). It needs no special case.
- **`munmap` and `exec` need no change.** The leaves go with the area or the
  address space, and the count is a walk, so nothing is left to correct.

### A5.3 The interface: `SYS_MLOCK` (130) and `SYS_MUNLOCK` (131)

- **`mlock(addr, len) -> 0 | -EINVAL | -ENOMEM | -EPERM | -EIO`.**
  1. `len` is rounded up to pages, and `addr` must be page-aligned (`-EINVAL`
     otherwise, and for `len == 0`).
  2. `[addr, addr + len)` must lie inside one arena area (`tcb.vma[]`) that is
     private. File `MAP_SHARED`, `shm_open` and `shmat` areas set `shm` to the
     object plus 1. **Anonymous `MAP_SHARED` does not**: it leaves `shm == 0`
     and marks every leaf `PTE_SW_SHMEM` (`sys_mmap.c`, the `shared` branch).
     So the test is both: `shm == 0` and no leaf of the range carries
     `PTE_SW_SHMEM`. A shared page is never swapped out (V2), so every leaf of
     a shared range is present and the walk sees it. Otherwise `-ENOMEM` (the
     range is not a private mapping). Locking a shared area is a recorded
     limit: those pages are never evicted anyway. (`db5d3fe` said both shared
     kinds set `shm`; CodeRabbit 4826552720 found that anonymous `MAP_SHARED`
     does not, and that `mlock` then returned 0 for it.)
  3. An agent (`tcb.is_agent`) gets `-EPERM` (V5).
  4. **The limit.** If `mlock_count(mm)` plus the range's pages not yet locked
     exceeds `MLOCK_MAX_PAGES` (16, 64 KiB, V5), `-ENOMEM`. There is no
     override in P4a. V5's "more needs a `RES_SCHED`-style capability" would
     add a bit to `kernel/cap.h`, and the capability model is the operator's
     (7302991087). It is recorded as a limit and left to that decision.
  5. **Prefault, then lock.** A new entry, `swap_fault_in_locked(mm, lo, hi)`,
     runs the same walk as `swap_prefault_locked` (`swap_walk_locked`) but
     returns the walk's error instead of raising `SIGKILL`. `mlock` is not a
     user copy, so a failed swap-in is the caller's error to handle, not a
     reason to end the process. A later touch of a page that could not be
     brought back gets the fault path's own outcome (V1: `SIGBUS` on a bad
     tag). Only if the walk succeeds does `mlock` set the bit on every leaf in
     the range. All of this runs under `mm->lock`, and reclaim only try-locks
     it (A1.6), so no page can be evicted between the walk and the bit. A
     failed walk (`-EIO`, `-ENOMEM`) returns that error with no page locked:
     all or nothing.
  6. A TLB shootdown is not needed: bit 55 is ignored by the MMU.
- **`munlock(addr, len) -> 0 | -EINVAL | -ENOMEM`.** The same range checks
  (1 and 2), then the bit is cleared on every leaf in the range. Unlocking a
  page that is not locked is not an error.
- **Numbers.** `syscall.h` on `bf93d1f` defines up to 129 (`SYS_MEM_SOFTLIMIT`);
  130 and 131 are free, and `MAX_SYSCALLS` is 192.
- **Not provided:** `mlockall`, `munlockall`, `MCL_FUTURE`, `mlock2`. Recorded.

### A5.4 Gate: arms H0 to H4 in `smoke-mempressure`

The probe is `user/memtest.c`, as for arms A to M and G. One child process, the
holder, runs the H arms. MAIN forks it, and it maps two areas of 16 pages
each: **L**, to be locked, and **U**, a control left unlocked. It fills both
with a pattern. The holder sets a soft limit of 8 pages on itself
(`SYS_MEM_SOFTLIMIT`, A4.4), so reclaim's first phase (A4.3) scans its arena
directly, as arm G's limited child does.

The pressure comes from MAIN, not from the holder: MAIN runs arm G's pressure
child (`arm_gp_child`, one reclaim episode). A fork from the holder would make
every page of L and U copy-on-write, and `evict_one` refuses a COW page
(`-EINVAL`), so U could never be evicted and H would prove nothing.

The arms run in this order: H0, H, H1, H2, H5, H4, H3.

| Arm | Assertion | Mutant | What the mutant breaks |
|---|---|---|---|
| H0 | `mlock(L)` returns 0, then `SWAP_PROBE_EVICT` on a page of L returns `-EBUSY` | M8 | `evict_one` ignores the bit |
| H | after MAIN's pressure, every page of L is resident (`SWAP_PROBE_STATE` 0) and keeps its pattern, and at least one page of U is a swap entry | M8 | the same: L is reclaimed |
| H1 | `mlock` of one page of U (a 17th page) returns `-ENOMEM` | M8b | the limit check removed |
| H2 | `munlock` of the last page of L returns 0, then `SWAP_PROBE_EVICT` on that page returns 0 | M8c | `munlock` does not clear the bit |
| H5 | `mlock` of a one-page anonymous `MAP_SHARED` area returns `-ENOMEM` | M8f | the `PTE_SW_SHMEM` leaf test removed |
| H4 | `mprotect` of the first page of L to read-only and back to read-write, a write to it, then `SWAP_PROBE_EVICT` on it returns `-EBUSY` | M8e | `vmm_protect_range`'s mask drops the bit |
| H3 | the holder forks a child that exits. `SWAP_PROBE_EVICT` on the first page of L returns `-EINVAL` (COW). The holder writes that page (the COW break), reaps the child, and `SWAP_PROBE_EVICT` on the page returns `-EBUSY` | M8d | the COW break drops the bit |

**Why this order.**

- **H4 before H3.** After H3's fork, every writable private page of the holder
  carries `PTE_SW_COW`, and `vmm_protect_range` refuses write on a COW page
  (`mprotect` returns `-EACCES`). So H4 must run while L is still the holder's
  alone. H3 runs last.
- **The limit is removed before H1** (`SYS_MEM_SOFTLIMIT` with 0 bytes). While
  it is set, a repayment (A4.10) can run at the top of any holder syscall and
  evict an unlocked page. After H2's `munlock`, that could evict the page
  before H2's own probe, which would then return `-EINVAL` and fail H2 for a
  reason that is not M8c's.
- **H5 after H2.** With all 16 pages of L locked (at H1), the limit alone
  returns `-ENOMEM` for any one more page, so H5 would pass with the leaf test
  removed. After H2 unlocks one page, 15 are locked, and M8f's `mlock`
  succeeds.
- **H4 and H3 use only the first page of L**, which H2 leaves locked. H2's
  page is swapped out by H2 itself.

**Vacuity, checked arm by arm before the code:**

- **On today's tree** every arm fails: `mlock` is `-ENOSYS`.
- **H's control U.** Without it, H would pass on a tree where pressure never
  reaches the holder. U requires at least one eviction from an area of the
  same age and size in the same arena, under the same limit.
- **H2.** It checks that the page becomes evictable again, not only that
  `munlock` returns 0.
- **H3.** The first probe must return `-EINVAL`, which A5.2's check order makes
  mean "COW". If the fork stopped marking the page COW, that probe would return
  `-EBUSY`, and H3 would fail rather than pass. H3 does not depend on timing:
  if the child exits before the write, the page is still COW (the bit stays
  until a write), and the sole-owner branch of `vmm_cow_fault` builds the leaf
  from the same `newflags` as the copy branch. M8d removes the bit from both.
- **H4.** `mprotect` must rebuild the leaf. Read-only and back is the
  `vmm_protect_range` path, and the write after it shows the page is writable.

**Which arms each mutant reaches.** M8 removes the only source of `-EBUSY`, so
it is red on H0, H, H4 and H3: each of those expects `-EBUSY` or a resident
locked page. It leaves H1 and H2 green (H5 did not exist on its tree). M8b, M8c, M8d and M8f each
reach only their own arm: H1, H2, H3 and H5. M8e reaches H4 and H3: both arms
act on the first page of L, and once M8e drops that page's lock in H4 it stays
unlocked, so H3's last eviction succeeds too. Every mutant's set of red arms
differs from every other's, and H3 keeps a mutant of its own (M8d), so each arm
is shown to depend on its own code. (The first draft of this section, in
`db5d3fe`, said M8 reached H0 and H only. That was wrong. The merged text, in
`72468c0`, said M8e reached H4 only; CI showed H4 and H3, below.)

**Mutant evidence (CI, `smoke-mempressure`, shard 7; #183 comment 7494065665).**
M8 [47836013376](https://github.com/prady4the4bady/Prady4OS/actions/runs/47836013376),
M8b [47836017757](https://github.com/prady4the4bady/Prady4OS/actions/runs/47836017757) and
M8c [47836726115](https://github.com/prady4the4bady/Prady4OS/actions/runs/47836726115) on `a02abc6`;
M8d [47873745595](https://github.com/prady4the4bady/Prady4OS/actions/runs/47873745595),
M8e [47897673537](https://github.com/prady4the4bady/Prady4OS/actions/runs/47897673537) and
M8f [47845639742](https://github.com/prady4the4bady/Prady4OS/actions/runs/47845639742) on `6e1d3c2`.
Each is red on the arms above. The three on `6e1d3c2` are green on the rest.
The three on `a02abc6` are green on the rest of H0–H4, but that tree has no
arm H5, so H5 is untested for M8, M8b and M8c (none of the three touches the
privacy check H5 tests).

**Not gated, recorded:**

- **Agents' `-EPERM`.** `memtest` is sovereign, not an agent, and making the
  probe an agent is its own change.
- **The prefault's error path** (a failing swap device; A2.18's reason).

**Locked pages and the soft limit.** `wset_resident` counts locked pages, so
an mm whose locked pages alone exceed its soft limit stays over it. The first
phase then scans its arena twice per reclaim episode and takes only what is
unlocked. That cost is bounded (`reclaim_scan` stops after two turns) and is
recorded, not changed: the limit counts what the process holds.

### A5.5 Size

P4a adds two syscalls, a walk and three mask changes. The estimate is under
2 KiB, measured before the PR, in all four builds (default, `LOCKDEP=1`,
`RCU_TORTURE=1`, `ZANCHOR_TEST=1`).

### A5.6 Honesty labels

QEMU (TCG) only, not verified on real hardware. The 64 KiB limit has no
override in P4a. No open defect (OPEN-1, OPEN-2, OPEN-12, OPEN-13, U1–U3) is
affected or closed.

## Amendment 6: P4b (2 MiB huge pages) rechecked against `b27518a`, before it is built

Written before the code. This amendment is based on `ddr1183-a6` = `b27518a`
(#186, DDR-1183 A6, 58 stage-2 chunks). That PR is the operator's to merge
(#45 7517538153), and P4b is stacked on it as its own PR. A prototype of the
walker changes, never committed, measured the `LOCKDEP=1` kernel at
1,868,248 B. That is 472 B over the old 1,867,776 B gate and 32,296 B under
A6's 1,900,544 B gate.

### A6.1 What section 2 said, and what changes

Section 2's P4 row says `MAP_HUGETLB` "falls back to 4 KiB pages ... until all
of [the walkers] handle a PS entry". **That fallback is withdrawn.** A
`MAP_HUGETLB` request either gets 2 MiB leaves or fails with `-ENOMEM`. A silent
fallback would let a mutant that ignores the flag pass, and arm I0 tests
exactly that. Section 2's mutant names M9 and M9b were reused by Amendment 3
(the FAT32 buffer). P4b's mutants are therefore M24 to M24h, M24i (A6.7), and M24j and M24k (A6.8).

### A6.2 The interface

`mmap(addr, len, prot, flags, -1, 0)` with `MAP_HUGETLB` (0x40000, the Linux
value):

1. **Private anonymous only.** `MAP_SHARED`, a file descriptor, or `MAP_FIXED`
   returns `-EINVAL`. A non-fixed hint is ignored, as POSIX allows.
2. **Never executable.** `PROT_EXEC` returns `-EINVAL`. The leaves carry NX
   when the CPU has it.
3. **Length.** `len` is rounded up to a multiple of 2 MiB.
4. **Placement.** The base is `mmap_next` rounded up to 2 MiB, placed through
   `mmap_pick_base` like a hint, so it cannot overlap an area. A
   collision returns `-ENOMEM`. `mmap_next` moves past the end.
5. **Backing.** The mapping is backed eagerly: one order-9 block per 2 MiB,
   zeroed, mapped as one PS leaf at the PD level. A block whose physical
   address is not 2 MiB aligned is freed, and the call returns `-ENOMEM`. This
   check fails closed: buddy blocks are naturally aligned (the free path pairs
   `addr ^ size`), so it should never fire. If any block is missing, the leaves
   already mapped are unmapped, and the call returns `-ENOMEM`. Nothing falls
   back to 4 KiB.
6. **Charge.** The area is charged through `aether_mem_charge`, like any
   anonymous mapping (an over-cap agent is killed, as today).
7. **The area** records `huge = 1` in a new `struct vm_area` field.
   `vma_free_slot` clears `huge` on every slot it hands out. That is the one
   place a slot is reused, so a stale flag from an `exec` or `munmap` cannot
   survive. `mm_create` zeroes the whole `mm`, and fork copies the array
   whole.
8. **An empty page table in the PD slot.** A slot can still hold a page table
   from an earlier 4 KiB area that was unmapped there. The table must be empty
   (no present leaf and no swap entry). It is freed, and the range is shot
   down before the PS leaf is written, because the paging-structure caches
   may still hold the old PDE. If the table is not empty, the call returns
   `-ENOMEM`.

### A6.3 Every user page-table walker

| Walker | P4b behaviour | Gate |
|---|---|---|
| `vmm_user_range_ok` | Accepts a present user PS leaf at the PD level and checks RW on it. | I1 (M24b) |
| `vmm_resolve` | Returns block + offset for a PS leaf. Used by `io_uring` and the ELF loader. | not gated |
| fork (`vmm_fork_address_space_cow`) | Copies a PS leaf **eagerly**: a new order-9 block and a 2 MiB `memcpy`. The block is never shared and never COW. | I2 (M24c) |
| `munmap` | A huge area is unmapped by `vmm_unmap_huge`, one PS leaf at a time: clear, shoot down, then free the block (frames are freed after the ack, as DDR-1177 requires). `unmap_range` would skip PS leaves and leak them. | I3 (M24d) |
| exit and exec teardown (`free_subtree`) | Frees a PS leaf at level 2 as an order-9 block. | I4 (M24e) |
| `mprotect` | **Refused with `-EINVAL`** when the range overlaps a huge area. `vmm_protect_range` walks 4 KiB leaves only. | I5 (M24f) |
| `MAP_FIXED` replacement (`mmap_fixed_range`) | **Refused with `-EINVAL`** when the range overlaps a huge area. | I5 (M24g) |
| reclaim (`swap.c` walkers) | Unchanged: they already skip PS at every level, so a huge page is never evicted. | I6 (M24h) |
| `vmm_cow` fault lookup | Unchanged: a PS leaf is a real fault, so a write to a read-only huge mapping is `SIGSEGV`. | not gated |
| `mlock`, `munlock` | Return 0 on a range inside a huge area, before the 64 KiB count, and mark nothing. A huge page is never reclaimed, so "locked in memory" already holds; it is not counted against the limit. An agent still gets `-EPERM` first. (Corrected in A6.7: the first draft said the walks alone gave this, but the count runs before any walk.) | I7 (M24i) |
| `msync` | Unchanged: an anonymous area has nothing to write back. | not gated |
| futex key (`fx_key`) | Resolves a PS leaf through `vmm_resolve_leaf`: the word's physical address is the block plus the offset in 2 MiB. (Added in A6.8: `vmm_resolve_pte` returns 0 on a PS entry, so every futex on a huge area was `-EFAULT`.) | I9 (M24k) |
| soft-limit count (`wset_resident`) | Unchanged: it counts present 4 KiB leaves only, locked ones included, so a huge page is not part of a process's working set against its soft limit (A6.7). The hard cap (`aether_mem_charge`) charges the full 2 MiB. | not gated |

`SWAP_PROBE_HUGE` (13) is new. It returns `-EINVAL` for an address outside the
mmap arena (`VMM_MMAP_BASE` to `VMM_MMAP_TOP`), as every other per-address probe
op does (A6.8). Otherwise, under the mm lock, it reads the PD entry for `va`
and returns:
- 2 for a present PS leaf with a 2 MiB-aligned block;
- 3 for a misaligned one (it should never occur);
- 1 for a page-table pointer;
- 0 for an absent entry.

It answers questions about the caller's own address space only, needs no
privilege, and changes nothing.

### A6.4 Gate: arm I in `smoke-mempressure`

Arms I0 to I5, and I7 to I9, run in one forked child before arm A, while memory is not yet
fragmented. Each prints a value line:

- **I0:** `mmap(4 MiB, RW, PRIVATE|ANON|HUGETLB)` returns a 2 MiB-aligned
  address, and `SWAP_PROBE_HUGE` reads 2 at both 2 MiB halves.
- **I1:** 4096 bytes written into a pipe are `read()` into the mapping at
  offset 2 MiB − 2048, across both leaves, and come back intact.
- **I2:** a forked child reads the parent's pattern at both halves and writes
  its own. The parent still sees its own value, and the child exits 0.
- **I3:** after `munmap`, the free-frame count (`SYS_MEMINFO`) has risen by at
  least 768 of the 1,024 frames.
- **I4:** a grandchild maps 2 MiB huge, touches it and exits. After the reap,
  the free-frame count is within 256 frames of its value before the fork.
- **I7:** `mlock` of a whole 2 MiB huge area returns 0, `mlock` of its first
  4 KiB page returns 0, and `munlock` of the whole area returns 0. It runs after I4 and before I5, whose last step alters the area.
- **I8 (A6.8):** `SWAP_PROBE_HUGE` returns `-EINVAL` at 514 addresses outside
  the arena: each of the 512 2 MiB slots from `0xFFFFFFFF80000000` (every slot
  the slid kernel image can occupy), `0x400000`, and `VMM_MMAP_TOP`. It
  prints how many did not.
- **I9 (A6.8):** on a word at offset 4 KiB + 8 in a fresh 2 MiB huge area,
  holding 7, `FUTEX_WAIT|FUTEX_PRIVATE_FLAG` with an expected value of 8
  returns `-EAGAIN`, and `FUTEX_WAKE|FUTEX_PRIVATE_FLAG` returns 0. I8 and I9
  run after I7 and before I5.
- **I5:** these return `-EINVAL`: `MAP_SHARED|MAP_HUGETLB`,
  `PROT_EXEC|...|MAP_HUGETLB`, `mprotect` of the huge area, and `MAP_FIXED`
  4 KiB over it.

**I6** runs in arm A's child. Before computing its fill it maps 2 MiB huge
and writes a pattern. After its readback it checks the pattern and that the
probe still reads 2, so reclaim under A's pressure left the page resident and
whole.

| Mutant | Change | Expected red |
|---|---|---|
| M24 | `MAP_HUGETLB` ignored: the flag is masked off, so the 4 KiB path maps it | I0, I2, I4, I5, I6 and I7 (the flag is the way into every huge path; I0 is the arm no other mutant turns red. I2 and I4 added in A6.9: their children exit with the probe's verdict) |
| M24b | `vmm_user_range_ok` refuses a PS leaf again | I1 only |
| M24c | fork skips a PS leaf again (`continue`) | I2 only |
| M24d | `munmap` uses `unmap_range` for a huge area | I3 only |
| M24e | `free_subtree` skips a PS leaf again | I4 only |
| M24f | the `mprotect` refusal is removed | I5 only (`vmm_protect_range` fails on the PS leaf, but with `-ENOMEM`, not `-EINVAL`) |
| M24g | the `MAP_FIXED` refusal is removed | I5 only |
| M24h | the reclaim walker's PD-level PS skip is removed | I6 (`bad` > 0: bit 5 cleared in page 0 of the block; A6.9) |
| M24i | the `mlock` huge-area return is removed, so the count runs | I7 only (`mlock` returns `-ENOMEM`: 512 pages against 16) |
| M24j | the arena check on `SWAP_PROBE_HUGE` is removed | I8 only (bad=514: each address reads 0 or 1) |
| M24k | `vmm_resolve_leaf` stops at a PS entry and returns 0 | I9 only (both calls return `-EFAULT`) |

**Vacuity check, done before writing the code.** On `b27518a`, `MAP_HUGETLB`
is an unknown flag bit, and the plain path maps 4 KiB pages. I0 reads 1 there,
not 2, so I0 is red on the unfixed tree. I5 and I6 are red there too:
`MAP_SHARED|MAP_HUGETLB` maps a shared area, `mprotect` and `MAP_FIXED` over a
4 KiB area succeed, and I6's probe reads 1. I1 to I4 exercise only the 4 KiB
path there and can pass on it, which is why each has its own mutant on the
fixed tree. I6's reclaim check would pass on the unfixed tree, given a PS leaf
to check: the reclaim skip predates P4b, and I6 guards it against regression.
M24h is its mutant. (Corrected before the code commit: the first draft of this
paragraph said I5 could pass on the 4 KiB path, and listed M24 as red on I0
only.)

**Not gated, recorded:** `vmm_resolve` (io_uring fixed buffers in a huge
area), a write to a read-only huge mapping (`SIGSEGV`), `msync` on a huge
area, `mlock` by an agent on a huge area (`-EPERM`, as on any area), the empty-page-table case of A6.2 point 8, and the misaligned
block check of point 5 (the buddy never returns one).

### A6.5 Size

Measured locally on the code commit, all four builds, no warnings. `memtest`
is embedded in `kernel.bin`, so arm I's code counts too. CI prints the
evidence on the PR head.

| Build | `kernel.bin` | Before P4b (`b27518a`) | Headroom to 1,900,544 B |
|---|---|---|---|
| default | 1,851,864 B | 1,847,768 B | 48,680 B |
| `LOCKDEP=1` | 1,872,344 B | 1,864,152 B | 28,200 B |
| `RCU_TORTURE=1` | 1,868,248 B | not measured here | 32,296 B |
| `ZANCHOR_TEST=1` | 1,855,960 B | not measured here | 44,584 B |

`LOCKDEP=1` is over the old 1,867,776 B gate, which is why P4b sits on
DDR-1183 A6.

**Remeasured after merging memory PSI (#185, through `dafcc32`), on `52b0244`.**
The two features together cost 8 KiB more than either alone: each crosses a
4 KiB section boundary that neither crosses by itself (#185 alone left every
build unchanged). No warnings.

| Build | `kernel.bin` on `52b0244` | Headroom to 1,900,544 B |
|---|---|---|
| default | 1,860,056 B | 40,488 B |
| `LOCKDEP=1` | 1,876,440 B | 24,104 B |
| `RCU_TORTURE=1` | 1,872,344 B | 28,200 B |
| `ZANCHOR_TEST=1` | 1,860,056 B | 40,488 B |

### A6.6 Honesty labels

QEMU (TCG) only, not verified on real hardware. Huge pages are anonymous,
private and eagerly backed. There are no transparent huge pages, no hugetlbfs,
no reservation pool and no 1 GiB pages. No open defect (OPEN-1, OPEN-2,
OPEN-12, OPEN-13, U1–U3) is affected or closed.

### A6.7 Corrections after review (Codex and CodeRabbit on #188)

**`mlock` on a huge area.**

The A6.3 row for `mlock` said the walks skip PS, so `mlock` on a huge area
returns 0 and is not counted. That was wrong about the code at `34ee299`.
`sys_mlock_locked` checks `have + pages - here > MLOCK_MAX_PAGES` before any
walk, with `pages` taken from the byte length. A 2 MiB area is 512 pages
against a limit of 16, so `mlock` returned `-ENOMEM`. A range of at most 16 pages passed the count
and then failed too: `sw_leaf` returns 0 on a PS entry, so
`swap_leaf_mark_locked` returned `-ENOMEM` (CodeRabbit). Every `mlock` on a
huge area failed.

The design intent stands: a huge page is never reclaimed, so it is already
locked in memory, and counting it would make every huge area unlockable.
`mlock_range` now reports when the one area holding the range is huge.
`sys_mlock_locked` returns 0 for it after the agent check and before the
count; `sys_munlock_locked` returns 0 for it. Nothing is marked, and
`PTE_SW_LOCKED` never appears on a PS leaf.

Gate: arm I7 (A6.4), with mutant M24i. **Vacuity check:** at `34ee299`, both
of I7's `mlock` calls return `-ENOMEM` (the bug above). On `b27518a` the area
is 4 KiB pages and the count refuses the 2 MiB call. So I7 is red on both
unfixed trees.

**The soft limit does not count huge pages (CodeRabbit, kept as is).**
`wset_resident` counts the present 4 KiB leaves of the arena. That is not
exactly the set `reclaim_scan` can evict: an `mlock`ed 4 KiB page is counted
too, though reclaim skips it (A5; corrected in A6.8, CodeRabbit). A huge page
can never be evicted. If it counted, a
process over its soft limit only because of huge pages would have its 4 KiB
pages evicted to pay for memory reclaim cannot free; that turns a victim
preference into a penalty on the wrong pages. The soft limit (A4) is a
reclaim preference, not a cap; the cap is `aether_mem_charge`, which charges
the full 2 MiB at map time. So the soft limit counts present 4 KiB pages, locked ones included, and never a huge page.
Not gated: no arm sets a soft limit on a process with a huge area.

### A6.8 Corrections after the second review (CodeRabbit on `d966cb0`)

**1. `SWAP_PROBE_HUGE` read kernel page tables (security).** At `d966cb0` op 13
passed the caller's `va` straight to `vmm_huge_state`. The upper half of every
user PML4 is the kernel's, so a process with no privilege could probe each
2 MiB slot from `0xFFFFFFFF80000000` and read 1 where a kernel page table
sits and 0 where none does. That reveals the KASLR slide (DDR-1179). Every
other per-address op is already confined: eviction, `probe_slot` (corrupt,
snapshot, restore) and the prefault walk accept the arena only.

Fix: op 13 returns `-EINVAL` when `va < VMM_MMAP_BASE || va >= VMM_MMAP_TOP`,
before the mm lock. A huge area is only ever placed in the arena, so no
legitimate answer is lost. The other ops were checked:
- `SWAP_PROBE_STATE` returns 1 only for a non-present leaf carrying
  `PTE_SW_SWAP`, which no kernel PTE has, so it reads 0 at every kernel
  address and reveals nothing.
- `SWAP_PROBE_COUNT` and `SWAP_PROBE_WATCH` look up the swap counter table by
  (cr3, va) and never walk page tables.
They are left as they are, not gated.

**Gate:** arm I8, mutant M24j. **Vacuity check:** at `d966cb0` every one of
I8's 514 probes returns 0 or 1, so I8 prints bad=514 and is red. (On
`b27518a`, before P4b, op 13 did not exist and returned `-EINVAL` by default.
I8 would pass there, but no leak existed to catch.)

**2. A futex word in a huge area was `-EFAULT` (CodeRabbit, outside the
diff).** `fx_key` resolves the word with `vmm_resolve_pte`, which returns 0 on
a PS entry, so `FUTEX_WAIT` and `FUTEX_WAKE` on any huge mapping failed. A
mutex placed in a huge area would not work. P4b made that memory reachable, so
P4b fixes it rather than recording a limitation.

The fix adds `vmm_resolve_leaf(cr3, va, &span)` in `kernel/mm/vmm.c`. It
returns the 4 KiB PTE as before with `span` = 4 KiB, or the PS entry at the PD
level with `span` = 2 MiB, or 0. `fx_key` takes the frame as
`entry & FX_ADDR & ~(span - 1)`, which also clears the PAT bit (bit 12) of a
PS entry, and the word's physical address as that frame plus
`va & (span - 1)`. The present, user and `PTE_SW_DYING` checks are unchanged
and sit at the same bit positions in a PD entry. A huge area is private, so
its key is (mm, va) whether or not the private flag is given;
`PTE_SW_SHMEM` never appears on a PS entry.

The other `vmm_resolve_pte` callers were checked and need nothing:
- `mprot_exec_ok` runs only after `mprotect` has refused a huge area (I5).
- The page-fault "resolved by another thread" check follows a swap-in, which a
  huge page never needs.
- The `PTE_SW_SHMEM` test in `sys_mmap.c` concerns shared areas, which are
  never huge.

**Gate:** arm I9, mutant M24k. **Vacuity check:** at `d966cb0` both of I9's
calls return `-EFAULT` (-14), so I9 is red. (On `b27518a` the area is 4 KiB
pages and I9 passes, but I0 is red there.)

**3. Wording.** The A6.7 claim that `wset_resident` counts "exactly the set
`reclaim_scan` can evict" was wrong: locked 4 KiB pages are counted and
cannot be evicted. The text in A6.3 and A6.7 now says present 4 KiB leaves,
locked ones included, including the last sentence of A6.7's soft-limit
paragraph, which had said the soft limit governs evictable memory only. The decision itself is unchanged: huge pages are not
counted. The A6.7 entry in `docs/build_status.md` gives sizes measured on
`4b219be`, before memory PSI was merged; that entry now says so, and A6.5
gives the sizes after the merge.

**Size:** measured on the code commit and recorded in its `build_status`
entry.

### A6.9 M24h survived; I6 made able to see it (CI on the A6.8 mutants)

**What happened.** The A6.8 mutants ran in CI on branches built from
`9b40a01`. Ten went red on their own arms. **M24h went green**
([run 48520199647](https://github.com/prady4the4bady/Prady4OS/actions/runs/48520199647),
all jobs success): removing the PD-level `SW_PS` skip from `reclaim_scan` left
I6 at `state=2 bad=0`.

**Mechanism.** Without the skip, `reclaim_scan` takes the PS entry's address
as a page table, so it reads page 0 of the 2 MiB block as 512 PTEs. For each
"PTE" that has the present and user bits, it either clears the accessed bit
(bit 5) in place, or calls `evict_one`, whose `sw_leaf` returns 0 on the PS
entry, so that call fails with `-EINVAL` and changes nothing. The only damage
it can do is therefore clearing bit 5 of data words in page 0 that look like a
present, user, accessed PTE (bits 0, 2 and 5). I6 wrote only word 1 of each
4 KiB page. Page 0's word 1 is `word(0, 77)`, which ends in `0x58`: bit 0 is
clear, so the walker saw no present entry, changed nothing, and I6 could not
tell. The A6.4 claim "I6, or the kernel faults" was not checked against the
data I6 writes. (`vmm_map_huge_in` sets no PAT bit, so the walker's "page
table" is exactly page 0 of the block.)

**Fix (gate only, no kernel change).** I6 now fills all 512 words of page 0
with `word(0, j) | 0x25` (bits 0, 2, 5 set) and checks them after the
readback, as well as word 1 of pages 1 to 511. With the skip in place no
walker reads the block, so the words are untouched. Without it,
`reclaim_scan` clears bit 5 of each one it reaches, and I6 reports `bad` > 0.

**Vacuity check.** On the fixed tree, the skip keeps every word intact, so I6
passes there, as it must. With M24h applied, I6 is red only if reclaim reaches
the huge area during arm A. That is checked locally before the push, and then
in CI by re-running M24h on the new head.

**Other mutants.** M24, M24b–M24g and M24i–M24k ran on `9b40a01`. This change
touches only the data I6 writes and checks. None of those mutants was red on
I6 alone: M24 was red on I0 among others, and the rest on their own arms. So
their results stand. M24h is the one re-run.

**Recorded from the same runs:**
- M24 was red on I2 and I4 as well as on I0, I5, I6 and I7, because those
  children exit with the probe's verdict. The A6.4 table now says so.
- M24g's shard 3 failed in `apt_prepare` before any test ran: the runner's
  Ubuntu source list was empty. That is runner infrastructure, not the
  mutant. M24g is red on I5 in shard 7.
