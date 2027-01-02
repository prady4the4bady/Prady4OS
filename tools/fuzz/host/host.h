/* tools/fuzz/host/host.h -- the kernel's parsers on the build host (DDR-1264 part 2).
 *
 *   engine.c   the search, findings, main()
 *   stand.c    what the kernel sources take from the rest of the kernel
 *   t_*.c      one target each: what to do with an input */
#ifndef HOST_H
#define HOST_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define CHANGES 64
#define OPS     24
#define CLEN    16
#define DISK    (8u << 20)                                 /* the largest base image */

struct change { u32 off; u8 len, b[CLEN]; };
struct input {
    u32 base, nch, nop;
    u32 fail_alloc, fail_io;                               /* the k-th of them fails; 0: none */
    struct change ch[CHANGES];
    u8 op[OPS][4];
};

/* --- a target ------------------------------------------------------------- */
extern const char t_name[];
extern const int  t_ops;                                   /* does it look at op[]? */
extern const int  t_blocks;                                /* what one call may run, in million blocks */
int  host_call(void);
void t_run(const struct input *in);                        /* on g_disk[0 .. g_size) */

/* --- engine.c ------------------------------------------------------------- */
extern u8  *g_disk;                                        /* the base image with the changes */
extern u32  g_size;
void host_read(u64 off, u64 len);                          /* the target has looked at these bytes */
void host_write(u64 off, u64 len);                         /* and changed these: put back after the run */
void host_finding(const char *what) __attribute__((noreturn));
void host_report(const void *pc);                          /* a report begins; does not return for a known place */

/* --- stand.c -------------------------------------------------------------- */
void stand_reset(u32 fail_alloc);                          /* before a run; frees what is left */
void stand_fail(u32 k);                                   /* the k-th from here on fails; 0: none */
void *stand_take(size_t n);                                /* a heap block for a stand-in: never fails */
void stand_give(void *p);
void stand_leaks(void);                                    /* a finding if something is not freed */
u64  stand_held(void);                                    /* bytes of pages in use */
u64  stand_bytes(void);                                   /* bytes of pages and heap in use */
u32  stand_blocks(void);                                  /* how many pieces that is */
int  stand_failed(void);                                   /* has an allocation been made to fail? */
#endif
