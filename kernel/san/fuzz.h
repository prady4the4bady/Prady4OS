/* kernel/san/fuzz.h — what the fuzzing engine on the host, the executor and the kernel share (DDR-1264).
 *
 * One area of the machine's memory, which the host maps as a file. Included by all three, so only
 * fixed-width types here. */
#pragma once
#include <stdint.h>

#define FUZZ_MARK  "PRADYOS-FUZZ-01"       /* 16 bytes with its zero, at the start of a page */
#define FUZZ_SLOTS 4u                      /* one executor each */
#define FUZZ_CALLS 16u
#define FUZZ_DATA  4096u
#define FUZZ_EDGES 32768u
#define FUZZ_VA    0x8E10000000ull         /* where a program finds its data; the page after it is not there */
#define SYS_FUZZ   191
#define FUZZ_STORE 1000                    /* no calls: the program itself copies (at, off, from, bytes) */
#define FUZZ_LOAD  1001                    /* and reads (at, off, bytes) */

enum { FA_VALUE, FA_RESULT, FA_DATA, FA_WORD };  /* v | result of call `from`, else v | FUZZ_VA + v | the word at data[v] */
struct fuzz_arg  { uint32_t kind, from; uint64_t v; };
struct fuzz_call { uint32_t nr, nargs; struct fuzz_arg a[6]; };
enum { FW_ROOT, FW_USER, FW_AGENT, FW_SOVEREIGN };
struct fuzz_prog {
    uint32_t ncalls, who, times, ms;       /* run so often in new children; each may take so long */
    struct fuzz_call c[FUZZ_CALLS];
    uint8_t data[FUZZ_DATA];
};
struct fuzz_result {
    uint32_t at;                           /* calls that came back; the next one is running */
    int32_t  status;                       /* of the child */
    uint32_t stuck;                        /* it was killed and is still there */
    uint32_t slow;                         /* it had to be killed */
    int64_t  ret[FUZZ_CALLS];
    uint64_t pages[2];                     /* free pages before and after */
};

enum { FS_IDLE, FS_READY, FS_RUNNING, FS_DONE };
struct fuzz_slot {
    uint32_t state, seq;                   /* the host sets READY and IDLE, the machine RUNNING and DONE */
    struct fuzz_prog prog;
    struct fuzz_result res;
    uint32_t nedges, lost;
    uint64_t edge[FUZZ_EDGES];             /* block << 32 | the block before; the low halves, as linked */
};
struct fuzz_area {
    char mark[16];
    uint32_t slots, size;                  /* so that old and new sides notice each other */
    struct fuzz_slot s[FUZZ_SLOTS];
};

/* SYS_FUZZ (op, slot, ...). Only in the kernel built with SAN=fuzz. */
enum {
    FUZZ_GET = 1,                          /* (slot, struct fuzz_prog *) waits for the next program */
    FUZZ_PUT,                              /* (slot, const struct fuzz_result *): done */
    FUZZ_ON,                               /* (slot, who): the calling thread is measured from now on */
    FUZZ_RET,                              /* (slot, i, value): call i came back */
    FUZZ_OFF,
    FUZZ_DOOR = 32, FUZZ_AFTER_FREE, FUZZ_STUCK, FUZZ_KEEP  /* mistakes on purpose, for the gate */
};

#ifdef PRADYOS_KERNEL_FUZZ
void fuzz_register(void);
uint32_t cov_irq_in(void);                 /* what an interrupt does belongs to no program */
void cov_irq_out(uint32_t was);
long fuzz_mistake(long op, long slot, long v);
#endif
