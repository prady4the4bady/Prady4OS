/* kernel/san/san.h — address and unwritten-memory checks (DDR-1262 part 1).
 *
 * Only in the test kernel built with SAN=addr. In every other build each of these is nothing. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#if SAN_ADDR
/* For a file whose code works on memory that belongs to nobody, or runs inside a check. */
#define SAN_FILE_EXEMPT _Pragma("clang attribute push(__attribute__((no_sanitize(\"kernel-address\"))), apply_to = function)")
#define SAN_FILE_END    _Pragma("clang attribute pop")
#define SAN_GAP 16u                        /* the heap adds this to every request */

uint64_t san_start(uint64_t base, uint64_t end);  /* takes its bits from the end of this memory; the new end */
void san_give(uint64_t a, uint64_t n);     /* may be used, nothing written yet */
void san_take(uint64_t a, uint64_t n);     /* belongs to nobody */
void san_written(const volatile void *p, uint64_t n);  /* somebody the compiler cannot see wrote here */
void san_read_out(const void *p, uint64_t n);  /* these bytes leave the kernel */
int  san_may(uint64_t a);
void san_copy(void *d, const void *s, uint64_t n);  /* the written bits go with the bytes */
void san_selftest(void);
void san_beat(void);                       /* from the heartbeat: once, when enough was checked */
/* For the self-test: the next report at this address is wanted and not printed. */
enum { SAN_GAP_ = 1, SAN_FREED, SAN_PAGE, SAN_UNWRITTEN, SAN_LEAK };
void        san_expect(uint64_t a);
int         san_got(void);                 /* its kind, or 0 */
unsigned    san_reports(void);
const char *san_kind(int kind);
int  kheap_where(uint64_t a);              /* 1: a freed object, 2: a gap, 0: not a heap page */
#else
#define SAN_FILE_EXEMPT
#define SAN_FILE_END
#define san_beat()          ((void)0)
#define san_give(a, n)      ((void)0)
#define san_take(a, n)      ((void)0)
#define san_written(p, n)   ((void)0)
#define san_read_out(p, n)  ((void)0)
#endif
