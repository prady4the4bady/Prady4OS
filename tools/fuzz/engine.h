/* tools/fuzz/engine.h -- the fuzzer's half on the host (DDR-1264).
 *
 *   desc.c     what the system calls look like: calls.txt
 *   prog.c     programs: make one, change one, as text
 *   machine.c  a QEMU whose memory is mapped here
 *   fuzz.c     the search, what counts as a finding, and main() */
#ifndef ENGINE_H
#define ENGINE_H
#include <stdint.h>
#include <stdio.h>
#include "../../kernel/san/fuzz.h"

typedef uint64_t u64;
typedef uint32_t u32;

/* --- desc.c --------------------------------------------------------------- */
enum { N_SET, N_OR, N_PTR };
enum { I_RANGE, I_ANY, I_RES, I_LEN, I_SLOT, I_TEXT };
struct item { int kind; u64 lo, hi; int res; char text[128]; };
struct field { int size, gives; struct node *n; };         /* gives: a resource that the call writes here, or -1 */
struct node {
    int kind, maybe;                                       /* maybe: 0 is right too */
    int nitem; struct item *item;                          /* N_SET, N_OR; N_PTR to texts */
    int out, rnd;                                          /* N_PTR: bytes */
    int times, nfield; struct field *field;                /* N_PTR: a structure */
};
struct desc {
    char name[40];
    u32 nr;
    int nargs, gives, sovereign, never;                    /* never: only in programs that are written down */
    struct node *arg[6];
};
extern struct desc g_desc[320];
extern int g_ndesc, g_nres;
extern char g_res[32][12];
void desc_load(const char *calls, const char *numbers);    /* ends the program if a line is wrong */
int  desc_check(void);                                     /* numbers without a line */
int  desc_find(const char *name);

/* --- prog.c --------------------------------------------------------------- */
#define CHUNK 1536
enum { EA_SLOT = 16 };                                     /* the slot's number, put in when it is sent */
struct call {
    int d;                                                 /* index in g_desc */
    struct fuzz_arg a[6];                                  /* FA_DATA counts from this call's own data */
    int len, nrel;
    uint16_t rel[16];                                      /* addresses in the data, as offsets into it */
    uint8_t data[CHUNK];
};
struct prog { int who, n; struct call c[FUZZ_CALLS]; };
void prog_seed(u64 s);
u64  rnd(void);
u32  below(u32 n);
void prog_make(struct prog *p);
void prog_change(struct prog *p, const struct prog *other);
void prog_cut(struct prog *p, int at);
int  prog_pack(const struct prog *p, int slot, struct fuzz_prog *out);     /* 0, or -1: too much data */
void prog_print(FILE *f, const struct prog *p);
int  prog_read(FILE *f, struct prog *p);                   /* 1, or 0 at the end */

/* --- machine.c ------------------------------------------------------------ */
struct result { struct fuzz_result r; u32 n, lost; u64 edge[FUZZ_EDGES]; };
struct config { const char *build, *work, *bad; int cpus, ext4; };
extern struct config g_cfg;
int  machine_start(void);                                  /* 0, or -1 */
void machine_stop(void);
/* 0; 1: the machine did not answer or is gone; 2: *g_halt was set */
int  machine_run(int slot, const struct prog *p, int times, int ms, struct result *res);
int  machine_bad(char *what, int size);                    /* 1: the log has a line that no machine may print */
void machine_log(FILE *to, int lines);
extern volatile int g_halt;
extern int g_patience;                                     /* ms without an answer, then it is dead */

#endif
