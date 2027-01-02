/* kernel/mm/swap.h — anonymous-memory swap (DDR-1190 Amendment 1, C2.1 P1).
 *
 * A swapped-out page is a NOT-present leaf carrying PTE_SW_SWAP (bit 54) with
 * every flag bit of the page kept and a slot index in its address field
 * (A1.5). Every function here runs with the address space's mm lock held.
 * P1a: the store is RAM and swap-outs come only from SYS_SWAP_PROBE (A1.11).
 */
#pragma once
#include <stdint.h>
#include "vmm.h"        /* vmm_user_range_ok */

struct mm;

#define SWAP_SKIPPED_PINNED 1       /* swap_evict_locked: the mm holds a pin */

/* SYS_SWAP_PROBE ops (A1.12 point 9). */
#define SWAP_PROBE_EVICT    0
#define SWAP_PROBE_PIN      1
#define SWAP_PROBE_UNPIN    2
#define SWAP_PROBE_CORRUPT  3
#define SWAP_PROBE_COUNT    4
#define SWAP_PROBE_STATE    5
#define SWAP_PROBE_SNAP     6
#define SWAP_PROBE_RESTORE  7
#define SWAP_PROBE_SWAPON   8   /* A2.5: sovereign, once per boot */
#define SWAP_PROBE_INUSE    9   /* slots in use, all address spaces (arm B) */
#define SWAP_PROBE_WATCH    10  /* start a zero count for va, so reclaim's
                                 * evictions of it are counted (arm M) */
#define SWAP_PROBE_SCAN     11  /* A2.17: sovereign; (hits << 32) | written
                                 * over every disk slot (arm C2) */
#define SWAP_PROBE_MINFREE  12  /* A2.19: sovereign; the lowest free-frame
                                 * count a user allocation left, then reset */
#define SWAP_PROBE_HUGE     13  /* A6.3: 2 PS leaf, 3 misaligned, 1 table, 0 absent */
#define SWAP_PROBE_SAMEFRAME 14 /* DDR-1189 A6.4: (va1, va2) 1 same frame, 0 not,
                                 * -EFAULT absent; -EPERM unless probe "dynlink" */
#define SWAP_PROBE_HOLD     15  /* DDR-1230: hold each other address space for a
                                 * tick, as reclaim does; (held << 32) | page
                                 * tables replaced meanwhile; va 1: only
                                 * exec_overlaps(); -EPERM unless probe "argv" */

/* Swap in every swapped-out page of [va, va+len). 0, or a negative errno; on
 * a failure the calling thread has been sent SIGKILL (A1.10 point 4). */
int  swap_prefault_locked(struct mm *mm, uint64_t va, uint64_t len, int writable);
/* One page: 1 swapped in, 0 not a swap entry, -EIO (integrity), -ENOMEM. */
int  swap_in_locked(struct mm *mm, uint64_t va);
/* DDR-1190 A5.3 (mlock): swap in every entry of [lo, hi) clamped to the
 * arena; 0 or the walk's error (-EIO, -ENOMEM), with no SIGKILL. */
int  swap_fault_in_locked(struct mm *mm, uint64_t lo, uint64_t hi);
/* A5.2: present user leaves of [lo, hi) carrying every bit of `bit`. */
/* DDR-1267: pages the swap disk can hold; 0 without one (the RAM store adds none). */
uint64_t swap_disk_pages(void);
uint64_t swap_leaf_count_locked(struct mm *mm, uint64_t lo, uint64_t hi, uint64_t bit);
/* A5.3: set (on=1) or clear `bit` on the leaves of [lo, hi); setting needs
 * every leaf present (-ENOMEM, nothing changed, otherwise). */
int  swap_leaf_mark_locked(struct mm *mm, uint64_t lo, uint64_t hi, uint64_t bit, int on);
/* Fork's pre-pass (A1.6): every swap entry of the arena comes back in. */
int  swap_in_all_locked(struct mm *mm);
/* The single eviction of P1a's reclaim: 0, SWAP_SKIPPED_PINNED, or -errno. */
int  swap_evict_locked(struct mm *mm, uint64_t va);
/* Free the slot a swap entry names (unmap, teardown). No-op for any other PTE. */
void swap_entry_release(uint64_t pte);
/* An address space is gone: drop its probe counts. */
void swap_as_gone(uint64_t cr3);
/* A2.2: one reclaim pass. `own` is the caller's mm, already locked (may be
 * NULL); every other mm is try-locked. Returns the frames freed; 0 with the
 * RAM store. Process context, no spinlock held. */
unsigned swap_reclaim(struct mm *own);
/* DDR-1190 A4.10: repay an owed soft-limit excess. Called at the top of every
 * syscall with no lock held; one load when nothing is owed. */
void swap_wset_repay(void);
/* A2.2: ptnode_alloc, and on failure one reclaim pass and one retry. For the
 * user-data-frame sites only, with `own`'s mm lock held. */
void    *swap_frame_alloc(struct mm *own);
void swap_register(void);

/* A1.4: the range check every site makes, with the swap-in in front of it, so
 * a swapped-out page is brought back rather than refused as not present. The
 * caller holds mm->lock, which reclaim also takes, so the pages stay resident
 * until the caller drops it. DDR-1228 D1: for a writer, the pages of the range
 * that fork left shared are copied here, as its own store would. */
int swap_user_range_ok_locked(struct mm *mm, uint64_t cr3, uint64_t va,
                              uint64_t len, int writable);
