/* kernel/san/ub.h — undefined behaviour (DDR-1262 part 2). Only in the test kernel built with SAN=ub. */
#pragma once
#include <stdint.h>

#if SAN_UB
enum { UB_NONE, UB_ADD, UB_SUB, UB_MUL, UB_NEG, UB_DIV, UB_SHIFT, UB_INDEX, UB_PTR, UB_BOOL,
       UB_BUILTIN, UB_LEN, UB_NULLARG };
/* The operand of the trap: Clang's own numbers (SanitizerHandler). */
enum { UBT_UNREACHED = 1, UBT_DIVIDE = 3, UBT_ACCESS = 22 };

unsigned ub_count(void);                   /* places recorded so far */
int      ub_wanted(unsigned i, int later); /* place i is the self-test's: not a report. Returns its kind */
void     ub_beat(void);                    /* prints what is new */
int      ub_trap_kind(uint64_t rip);       /* the operand of a ud1 there, or 0 */
int      ub_report(uint64_t rip);          /* prints a trap of these checks; 0: it is not one */
void     ub_selftest(void);
long     ub_victim(long what);             /* the lines that trap on purpose; run by harden_ub_try */
int      harden_ub_try(long what);         /* the operand of the trap that ended it, 0 none, -1 another fault */
#endif
