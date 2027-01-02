# DDR-1259: a forked process has a name of its own

**Status:** designed; code in the next commit.
**Date:** 2026-12-28
**Refs:** DDR-756 (`SYS_SETNAME`), DDR-1181 (threads).

## 1. The defect

`SYS_SETNAME` stores the name in the caller's thread record (`tcb.name_buf`) and points `tcb.name` at it. `fork` and
`SYS_THREAD_CREATE` hand on the pointer (`sched_create_state(user_launch, 0, parent->name, ...)`), not the text. When the parent has
ended and was reaped, its record is freed, and the child's name points into freed kernel memory. `SYS_GETPROCS`, the panic report and
the heartbeat read it.

**Seen:** the test of DDR-1258 (not merged) renames a process, which forks and ends. The process list did not show the child under that
name (`ended were=0` where 1 was expected).

**Effect:** the child's name changes to whatever the memory holds next. Any program can read up to 15 bytes of reused kernel heap that way.
The record is never written through the pointer.

## 2. The fix

If the parent's name is in its own record, the new thread copies the text into its record and points at that. Names given by the kernel are constants and stay shared. One helper for both places.

## 3. Gate

`smoke-setname` gets one more line. The test's child takes the name `PARENT`, forks and ends; the test collects it, then starts eight
processes named `OTHER`, so that the freed record is used again. The grandchild must still be called `PARENT`:
`PRADYOS_SETNAME_CHILD name=PARENT .`

| Mutant | Change | Expected red |
|---|---|---|
| NM1 | `fork` hands on the pointer again | the new line |

**Not gated:** the same for a thread whose creator ends first (same helper).

## 4. Limits

QEMU (TCG) only, not verified on real hardware.
