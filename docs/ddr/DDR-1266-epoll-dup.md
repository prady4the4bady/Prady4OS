# DDR-1266: an epoll descriptor that was copied with `dup2`

Status: built. Results in the pull request. Ref: DDR-787 (pipe ends are counted), DDR-1178 A3.2 (shared memory holds), DDR-1213 P1 (open file descriptions), DDR-1037 (`poll`, its test program), DDR-1264 (the fuzzer that found it).

## 1. The defect

`dup2` copies a descriptor's entry and counts the new user of a pipe end, a shared memory object or an open file. For an epoll descriptor it only copies the pointer. Closing one of the two frees the interest table (`fd_free_ex`, `kernel/proc/fd.c`: "sole owner (not inherited/dup'd)"); the other one then points to freed memory, and closing it frees the same memory again.

So any program, without any right, can stop the machine with two calls, because a program's end closes what is still open:

```
epoll_create(3)
dup2(3, 0)
```

`kfree: double free` is a kernel panic. If something else took the memory between the two closes, the second one frees memory in use instead, and `epoll_wait` and `epoll_ctl` on the copy read and write a foreign object of 2 KiB.

Found by the search over all system calls (DDR-1264), repeated by it on a fresh machine and shortened to these two lines. The defect is as old as `dup2` and `epoll` (Phase 5b).

`fork` and thread creation are right: the child's entry is cleared, an epoll descriptor is not inherited.

## 2. Change

`struct epoll` counts the descriptors that point to it. `epoll_create` starts at one, `dup2` adds one, `fd_free_ex` takes one away and frees the table with the last. The copy is then the same epoll instance, as POSIX says for `dup2` and as Linux does.

A descriptor table belongs to one thread, and the entry is never copied into another one, so all descriptors of an instance are in the same table. The count is atomic all the same, as the other three are: it stays right if threads share their table later (DDR-1181 P4).

## 3. Gate

Two lines more in `smoke-poll` (`user/polltest.c`):

| Line | What runs | Expected |
|---|---|---|
| `PRADYOS_POLL_DUP` | copy an epoll descriptor, add a pipe with data through the copy, wait through the original; close the original, make another epoll instance, wait through the copy | both waits give the event: `n=1 after=1` |
| `PRADYOS_POLL_DUPFREE` | 3000 times: create, copy, close both; compare the free pages before and after | fewer than 1500 pages are missing: `kept=0` |

On the old code the other instance gets the freed memory, which it clears: `after=0`, and the closes that follow free twice.
If the table were never freed, 3000 of them would keep 3000 pages (one object of this size per page), so 1500 stands well away from both results; other programs run at the same time.

| Mutant | Change | Expected red on |
|---|---|---|
| EP1 | `dup2` does not count (the old code) | DUP |
| EP2 | the last close does not free | DUPFREE |

## 4. The line that could pass without testing (found by the review of #269)

`PRADYOS_POLL_DUPFREE` did not look at what its calls returned. If `close` failed and kept the descriptor, the table would be full after about 60 rounds, every later `epoll_create` would fail, no memory would be taken, and the line would say `kept=0`.

- The test counts a round only if `epoll_create`, `dup2` and both `close` succeeded. The line is now `kept=0 rounds=3000 .`, and the gate wants it in full.
- Mutant EP3: `close` of an epoll descriptor returns `-EIO` and keeps it. Expected red on DUPFREE. The old line passes on it.
- EP1 and EP2 are unchanged; EP2 stays red on `kept=1`.
