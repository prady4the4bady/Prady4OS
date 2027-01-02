/* tools/fuzz/host/engine.c -- the search on the build host (DDR-1264 4.3, 4.4).
 *
 *   <target> run  <options> <seconds>       search; findings and kept inputs go to the work directory
 *   <target> play <options> <file>          run the inputs in the file, print what happened
 *   <target> thin <options> <n>             at most n of the kept inputs that reach the most
 *   <target> kept <options> <file>          they find nothing and reach what "# places <n>" says
 *   <target> gate <options> <finding>...    these are found, repeated and shortened (the toy)
 *   options: -b base image (again for more), -w work directory, -s seed
 *
 * A child process runs the inputs, many one after the other; when one ends it, the input is in shared memory and
 * the report in <work>/report.txt. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <semaphore.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "host.h"

void __sanitizer_print_stack_trace(void);
void __asan_on_error(void);
void *__asan_get_report_pc(void);
void __ubsan_on_report(void);

#define MAP    (1u << 16)
#define CMPS   4096
#define BASES  8
#define SECT   512u
#define NSECT  (DISK / SECT)

struct cmp { u64 a, b; u32 size; };
struct shared {
    sem_t go, done;
    struct input in;
    u32 want_cmp, want_report;
    u64 pc, known[64];                                     /* where the report began; those that were reported */
    u32 nknown;
    u32 ncmp, nhit, nsect;
    struct cmp cmp[CMPS];
    u8  count[MAP];                                        /* how often this step from place to place */
    u32 hit[MAP];
    u64 place[MAP];
    u32 nplace;
    u8  seen[NSECT];
    u32 sect[NSECT];                                       /* sectors that were read */
    u64 used;                                              /* blocks of the last input's longest call */
};
static struct shared *S;

u8  *g_disk;
u32  g_size;
static u8  *g_base[BASES];
static u32  g_bsize[BASES];
static int  g_nbase, g_child = -1, g_since;
static char g_work[300] = "build/fuzzhost";
static u64  g_rnd = 1;

static u64 rnd(void) {
    g_rnd ^= g_rnd << 13;
    g_rnd ^= g_rnd >> 7;
    g_rnd ^= g_rnd << 17;
    return g_rnd * 0x2545F4914F6CDD1Dull;
}
static u32 below(u32 n) { return n ? (u32)((rnd() >> 32) * n >> 32) : 0; }
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* --- in the child --------------------------------------------------------- */
static u64 g_last;
static u32 g_dirty[NSECT], g_ndirty;
static u8  g_isdirty[NSECT];

const char *__asan_default_options(void) {
    return "detect_leaks=0:quarantine_size_mb=4:allocator_may_return_null=1:exitcode=99:detect_stack_use_after_return=0";
}
const char *__ubsan_default_options(void) { return "print_stacktrace=1"; }

/* A call's time is counted in blocks run: the same on every machine, and however busy it is. */
static u64 g_left, g_used;
static void host_stop_clock(void);

static void used_up(void) {
    host_stop_clock();
    fprintf(stderr, "HOST: more than its time\n");
    __sanitizer_print_stack_trace();
    _exit(97);
}

/* Before every call to the kernel's code. 0: this input has run enough, let it end. */
int host_call(void) {
    u64 all = (u64)t_blocks * 1000000, now = g_left ? all - g_left : 0;
    S->used = now > S->used ? now : S->used;
    g_used += now;
    g_left = all;
    return g_used < 4 * all;
}

void __sanitizer_cov_trace_pc(void) {
    if (g_left && --g_left == 0)
        used_up();
    u64 pc = (u64)(uintptr_t)__builtin_return_address(0);
    u32 at = (u32)((pc * 0x9E3779B97F4A7C15ull ^ g_last) >> 40) & (MAP - 1);
    g_last = pc * 0xC2B2AE3D27D4EB4Full;
    if (!S)
        return;
    if (!S->count[at]) {
        S->hit[S->nhit++] = at;
        S->place[at] = pc;
    }
    if (S->count[at] < 255)
        S->count[at]++;
}
static void compared(u64 a, u64 b, u32 size) {
    if (a == b || !S || !S->want_cmp || S->ncmp >= CMPS)
        return;
    for (u32 i = S->ncmp; i-- > 0 && i + 16 > S->ncmp;)    /* a loop says the same again and again */
        if (S->cmp[i].a == a && S->cmp[i].b == b)
            return;
    S->cmp[S->ncmp++] = (struct cmp){ a, b, size };
}
void __sanitizer_cov_trace_cmp1(u8 a, u8 b) { compared(a, b, 1); }
void __sanitizer_cov_trace_cmp2(u16 a, u16 b) { compared(a, b, 2); }
void __sanitizer_cov_trace_cmp4(u32 a, u32 b) { compared(a, b, 4); }
void __sanitizer_cov_trace_cmp8(u64 a, u64 b) { compared(a, b, 8); }
void __sanitizer_cov_trace_const_cmp1(u8 a, u8 b) { compared(a, b, 1); }
void __sanitizer_cov_trace_const_cmp2(u16 a, u16 b) { compared(a, b, 2); }
void __sanitizer_cov_trace_const_cmp4(u32 a, u32 b) { compared(a, b, 4); }
void __sanitizer_cov_trace_const_cmp8(u64 a, u64 b) { compared(a, b, 8); }
void __sanitizer_cov_trace_cmpf(float a, float b) { (void)a; (void)b; }
void __sanitizer_cov_trace_cmpd(double a, double b) { (void)a; (void)b; }
void __sanitizer_cov_trace_switch(u64 v, u64 *c) {
    if (S && S->want_cmp && c[0])
        compared(v, c[2 + (u32)(S->ncmp * 7 + (u32)v) % c[0]], (u32)c[1] / 8);
}
int host_memcmp(const void *a, const void *b, size_t n) {
    u64 x = 0, y = 0;
    memcpy(&x, a, n < 8 ? n : 8);
    memcpy(&y, b, n < 8 ? n : 8);
    if (n)
        compared(x, y, n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 1);
    return memcmp(a, b, n);
}

void host_read(u64 off, u64 len) {
    for (u64 s = off / SECT; len && s <= (off + len - 1) / SECT && s < NSECT; s++)
        if (!S->seen[s]) {
            S->seen[s] = 1;
            S->sect[S->nsect++] = (u32)s;
        }
}
static void dirty(u64 off, u64 len) {
    for (u64 s = off / SECT; len && s <= (off + len - 1) / SECT && s < NSECT; s++)
        if (!g_isdirty[s]) {
            g_isdirty[s] = 1;
            g_dirty[g_ndirty++] = (u32)s;
        }
}
void host_write(u64 off, u64 len) { dirty(off, len); }

/* The report itself takes time. The signal must not come in the middle of it: its handler
 * would wait for a lock that the report holds. */
static void host_stop_clock(void) {
    struct itimerval t = { { 0, 0 }, { 0, 0 } };
    g_left = 0;
    setitimer(ITIMER_VIRTUAL, &t, 0);
}
/* Writing a report takes long, and the search meets the same mistakes again and again. */
void host_report(const void *pc) {
    host_stop_clock();
    S->pc = (u64)(uintptr_t)pc;
    for (u32 i = 0; !S->want_report && i < S->nknown; i++)
        if (S->known[i] == S->pc)
            _exit(95);
}
void __asan_on_error(void) { host_report(__asan_get_report_pc()); }
void __ubsan_on_report(void) { host_stop_clock(); }

void host_finding(const char *what) {
    host_stop_clock();
    fprintf(stderr, "HOST: %s\n", what);
    __sanitizer_print_stack_trace();
    _exit(98);
}
static void too_long(int sig) {                             /* a loop inside the C library */
    (void)sig;
    used_up();
}

static void one(void) {
    static u32 was = ~0u;
    const struct input *in = &S->in;
    u32 b = in->base % (u32)g_nbase;
    if (b != was) {
        memcpy(g_disk, g_base[b], g_bsize[b]);
        was = b;
    } else {
        for (u32 i = 0; i < g_ndirty; i++)
            memcpy(g_disk + g_dirty[i] * SECT, g_base[b] + g_dirty[i] * SECT, SECT);
    }
    for (u32 i = 0; i < g_ndirty; i++)
        g_isdirty[g_dirty[i]] = 0;
    g_ndirty = 0;
    g_size = g_bsize[b];
    for (u32 i = 0; i < in->nch; i++) {
        const struct change *c = &in->ch[i];
        if (c->off < g_size && c->len <= g_size - c->off) {
            dirty(c->off, c->len);
            memcpy(g_disk + c->off, c->b, c->len);
        }
    }
    for (u32 i = 0; i < S->nhit; i++)
        S->count[S->hit[i]] = 0;
    for (u32 i = 0; i < S->nsect; i++)
        S->seen[S->sect[i]] = 0;
    S->nhit = S->nsect = S->ncmp = 0;
    g_last = 0;
    stand_reset(in->fail_alloc);
    struct itimerval t = { { 0, 0 }, { 20, 0 } };
    setitimer(ITIMER_VIRTUAL, &t, 0);
    S->used = g_used = g_left = 0;
    host_call();
    t_run(in);
    host_call();
    host_stop_clock();
}

static void child(void) {
    char name[400];
    snprintf(name, sizeof name, "%s/report.txt", g_work);
    if (!freopen(name, "w", stderr))
        _exit(96);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    setvbuf(stderr, 0, _IONBF, 0);                         /* _exit() writes nothing out */
    signal(SIGVTALRM, too_long);
    for (;;) {
        while (sem_wait(&S->go))
            ;
        one();
        sem_post(&S->done);
    }
}

/* --- in the parent -------------------------------------------------------- */
static void end_child(void) {
    if (g_child > 0) {
        kill(g_child, SIGKILL);
        waitpid(g_child, 0, 0);
    }
    g_child = -1;
}

/* 0: it ran; 1: a finding, its name in what ("": a known one). */
static int run(const struct input *in, int cmps, char *what, size_t size) {
    if (g_child < 0 || ++g_since > 5000) {
        end_child();
        g_since = 0;
        sem_init(&S->go, 1, 0);
        sem_init(&S->done, 1, 0);
        fflush(stdout);
        if ((g_child = fork()) == 0)
            child();
    }
    S->in = *in;
    S->want_cmp = (u32)cmps;
    sem_post(&S->go);
    for (int i = 0;; i++) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_nsec += 5000000;
        if (t.tv_nsec >= 1000000000) {
            t.tv_nsec -= 1000000000;
            t.tv_sec++;
        }
        if (sem_timedwait(&S->done, &t) == 0)
            return 0;
        int st;
        if (errno == ETIMEDOUT && waitpid(g_child, &st, WNOHANG) == g_child) {
            g_child = -1;
            if (WIFEXITED(st) && WEXITSTATUS(st) == 95) {
                *what = 0;
                return 1;
            }
            break;
        }
        if (i == 12000) {                                   /* 60 s: it does not even use the processor */
            end_child();
            snprintf(what, size, "it waits for ever");
            return 1;
        }
    }
    /* The first line that says what, and the first frame in the kernel's files. */
    char name[400], l[600], kind[200] = "it ended", where[200] = "";
    snprintf(name, sizeof name, "%s/report.txt", g_work);
    FILE *f = fopen(name, "r");
    while (f && fgets(l, sizeof l, f)) {
        char *p, *q;
        l[strcspn(l, "\n")] = 0;
        if (!strncmp(l, "HOST: ", 6))
            snprintf(kind, sizeof kind, "%.190s", l + 6);
        else if ((p = strstr(l, "ERROR: AddressSanitizer: ")))
            snprintf(kind, sizeof kind, "%.*s", (int)strcspn(p + 25, " "), p + 25);
        else if ((p = strstr(l, "runtime error: ")))
            snprintf(kind, sizeof kind, "%.190s", p + 15);
        /* A loop is stopped anywhere: its name is the outermost function. */
        if ((!*where || !strncmp(kind, "more than", 9)) && (p = strstr(l, " in ")) && strstr(l, "    #") &&
            ((q = strstr(l, "kernel/")) || (q = strstr(l, "third_party/"))))
            snprintf(where, sizeof where, "%.*s %s", (int)strcspn(p + 4, " "), p + 4, q);
        else if (!*where && (p = strstr(l, " in ")) && strstr(l, "    #") && (q = strstr(l, "t_toy.c")))
            snprintf(where, sizeof where, "%.*s %s", (int)strcspn(p + 4, " "), p + 4, q);
        if (!strncmp(l, "freed by", 8) || !strncmp(l, "previously", 10))
            break;
    }
    if (f)
        fclose(f);
    if (!strncmp(kind, "more than", 9))
        where[strcspn(where, " ")] = 0;
    int k = 0;
    for (int i = 0; kind[i]; i++)                          /* the same mistake with another number */
        if (kind[i] < '0' || kind[i] > '9')
            kind[k++] = kind[i];
    kind[k < 40 ? k : 40] = 0;
    snprintf(what, size, "%s: %s", kind, where);
    return 1;
}

/* --- inputs as text ------------------------------------------------------- */
static void print(FILE *f, const struct input *in) {
    fprintf(f, "base %u\n", in->base);
    for (u32 i = 0; i < in->nch; i++) {
        fprintf(f, "ch 0x%x ", in->ch[i].off);
        for (int k = 0; k < in->ch[i].len; k++)
            fprintf(f, "%02x", in->ch[i].b[k]);
        fputc('\n', f);
    }
    for (u32 i = 0; i < in->nop; i++)
        fprintf(f, "op %u %u %u %u\n", in->op[i][0], in->op[i][1], in->op[i][2], in->op[i][3]);
    if (in->fail_alloc)
        fprintf(f, "fail alloc %u\n", in->fail_alloc);
    if (in->fail_io)
        fprintf(f, "fail io %u\n", in->fail_io);
    fputc('\n', f);
}
static int readone(FILE *f, struct input *in) {
    char l[300], hex[80];
    int got = 0;
    unsigned a, b, c, d;
    memset(in, 0, sizeof *in);
    while (fgets(l, sizeof l, f)) {
        if (*l == '#')
            continue;
        if (*l == '\n') {
            if (got)
                return 1;
            continue;
        }
        got = 1;
        if (sscanf(l, "base %u", &a) == 1) {
            in->base = a;
        } else if (sscanf(l, "ch 0x%x %79s", &a, hex) == 2 && in->nch < CHANGES && strlen(hex) <= 2 * CLEN) {
            struct change *ch = &in->ch[in->nch++];
            ch->off = a;
            for (; sscanf(hex + 2 * ch->len, "%2x", &b) == 1; ch->len++)
                ch->b[ch->len] = (u8)b;
        } else if (sscanf(l, "op %u %u %u %u", &a, &b, &c, &d) == 4 && in->nop < OPS) {
            u8 *o = in->op[in->nop++];
            o[0] = (u8)a; o[1] = (u8)b; o[2] = (u8)c; o[3] = (u8)d;
        } else if (sscanf(l, "fail alloc %u", &a) == 1) {
            in->fail_alloc = a;
        } else if (sscanf(l, "fail io %u", &a) == 1) {
            in->fail_io = a;
        } else {
            fprintf(stderr, "not an input: %s", l);
            exit(2);
        }
    }
    return got;
}

/* --- what was reached ----------------------------------------------------- */
static u8  g_have[MAP];                                    /* one bit for each class of counts */
static u32 g_nhave, g_nplace;
static u64 g_places[1u << 17];

static int add_place(u64 pc) {
    u32 h = (u32)(pc * 0x9E3779B97F4A7C15ull >> 47);
    for (; g_places[h]; h = (h + 1) & 0x1ffff)
        if (g_places[h] == pc)
            return 0;
    g_places[h] = pc;
    g_nplace++;
    return 1;
}
static u8 class_of(u8 n) {
    return n == 1 ? 1 : n == 2 ? 2 : n == 3 ? 4 : n < 8 ? 8 : n < 16 ? 16 : n < 32 ? 32 : n < 128 ? 64 : 128;
}
static int news(void) {
    int fresh = 0;
    for (u32 i = 0; i < S->nhit; i++) {
        u32 at = S->hit[i];
        u8 c = class_of(S->count[at]);
        if (!(g_have[at] & c)) {
            g_have[at] |= c;
            g_nhave++;
            fresh++;
        }
        add_place(S->place[at]);
    }
    return fresh;
}

/* --- changes -------------------------------------------------------------- */
static struct input **g_kept;
static int g_nkept;
static u8  *g_view;                                        /* the image of the input that ran last */
static u32 g_vsize, g_vsect[NSECT], g_nvsect;
static struct cmp g_vcmp[CMPS];
static u32 g_nvcmp;

static void view(const struct input *in) {
    u32 b = in->base % (u32)g_nbase;
    static u32 was = ~0u;
    static struct input old;
    g_vsize = g_bsize[b];
    if (was != b)
        memcpy(g_view, g_base[b], g_vsize);
    else
        for (u32 i = 0; i < old.nch; i++)
            if (old.ch[i].off < g_vsize && old.ch[i].len <= g_vsize - old.ch[i].off)
                memcpy(g_view + old.ch[i].off, g_base[b] + old.ch[i].off, old.ch[i].len);
    was = b;
    old = *in;
    for (u32 i = 0; i < in->nch; i++)
        if (in->ch[i].off < g_vsize && in->ch[i].len <= g_vsize - in->ch[i].off)
            memcpy(g_view + in->ch[i].off, in->ch[i].b, in->ch[i].len);
    g_nvsect = S->nsect;
    memcpy(g_vsect, S->sect, S->nsect * sizeof *g_vsect);
    g_nvcmp = S->ncmp;
    memcpy(g_vcmp, S->cmp, S->ncmp * sizeof *g_vcmp);
}
static int put(struct input *in, u32 off, const void *b, u32 len) {
    if (off >= g_vsize || len > g_vsize - off || !len || len > CLEN)
        return 0;
    for (u32 i = 0; i < in->nch; i++)                      /* the same place again */
        if (in->ch[i].off <= off && off + len <= in->ch[i].off + in->ch[i].len) {
            memcpy(in->ch[i].b + (off - in->ch[i].off), b, len);
            return 1;
        }
    if (in->nch == CHANGES)
        return 0;
    struct change *c = &in->ch[in->nch++];
    c->off = off;
    c->len = (u8)len;
    memcpy(c->b, b, len);
    return 1;
}
static u32 somewhere(void) {
    if (!g_nvsect)
        return below(g_vsize);
    u32 s = g_vsect[below(2) ? below(g_nvsect) : below(g_nvsect < 8 ? g_nvsect : 8)];
    return s * SECT + below(SECT);
}
static void bytes(u8 *b, u64 v, int size, int big) {
    for (int i = 0; i < size; i++)
        b[i] = (u8)(v >> 8 * (big ? size - 1 - i : i));
}
/* Where the bytes stand in what was read; starts at a random sector. */
static long look(const u8 *b, int size) {
    for (u32 i = 0, from = below(g_nvsect); i < g_nvsect; i++) {
        u32 at = g_vsect[(from + i) % g_nvsect] * SECT;
        if (at >= g_vsize)
            continue;
        u32 len = g_vsize - at < SECT ? g_vsize - at : SECT, k = below(len);
        for (u32 n = 0; n < len; n++, k = k + 1 == len ? 0 : k + 1)
            if (at + k + (u32)size <= g_vsize && g_view[at + k] == b[0] && !memcmp(g_view + at + k, b, (size_t)size))
                return at + k;
    }
    return -1;
}
/* The other side of a comparison, where one side stands. */
static int swap(struct input *in, struct cmp c, int near) {
    u8 x[8], y[8];
    if (near)
        c.b += below(2) ? 1 : ~0ull;
    for (int turn = 0; turn < 2; turn++) {
        u64 t = c.a;
        c.a = c.b;
        c.b = t;                                           /* first: b stands there, a goes in */
        for (int size = c.size > 8 ? 8 : (int)c.size; size; size /= 2) {
            if (size < 8 && ((c.a | c.b) >> 8 * size))
                break;
            for (int big = 0; big < (size > 1 ? 2 : 1); big++) {
                bytes(x, c.b, size, big);
                bytes(y, c.a, size, big);
                long at = look(x, size);
                if (at >= 0)
                    return put(in, (u32)at, y, (u32)size);
            }
        }
        if (c.size == 4 && c.b >> 24) {                    /* a checksum in two halves */
            bytes(x, c.b & 0xffff, 2, 0);
            long lo = look(x, 2);
            if (lo >= 0) {
                bytes(x, c.b >> 16, 2, 0);
                for (long at = lo - 256; at < lo + 256; at++)
                    if (at >= 0 && at + 2 <= (long)g_vsize && !memcmp(g_view + at, x, 2)) {
                        bytes(y, c.a & 0xffff, 2, 0);
                        put(in, (u32)lo, y, 2);
                        bytes(y, c.a >> 16, 2, 0);
                        return put(in, (u32)at, y, 2);
                    }
            }
        }
    }
    return 0;
}
static u64 odd_number(void) {
    static const u64 n[] = { 0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 33, 63, 64, 127, 128, 255, 256, 511, 512, 1023, 1024,
                             4095, 4096, 4097, 32767, 32768, 65535, 65536, 0x7fffffff, 0x80000000, 0xffffffff,
                             0x100000000, 0x7fffffffffffffff, 0x8000000000000000, ~0ull };
    u64 v = n[below(sizeof n / sizeof *n)];
    return below(4) ? v : v + below(9) - 4;
}
static void some_op(u8 *o) {
    o[0] = (u8)below(28);                                  /* 24 and up: what a target has of its own */
    for (int i = 1; i < 4; i++)
        o[i] = (u8)(below(3) ? below(16) : below(256));
}
static void change(struct input *in) {
    u8 b[CLEN];
    for (u32 k = 1 + below(4); k; k--) {
        u32 w = below(100);
        if (w < 35 && g_nvcmp) {
            swap(in, g_vcmp[below(g_nvcmp)], !below(4));
        } else if (w < 55) {
            u32 size = 1u << below(4);
            bytes(b, odd_number(), (int)size, !below(6));
            put(in, somewhere() / size * size, b, size);
        } else if (w < 65) {
            u32 size = 1u << below(4), off = somewhere() / size * size;
            u64 v = 0;
            if (off + size <= g_vsize) {
                memcpy(&v, g_view + off, size);
                v += below(2) ? 1 + below(16) : ~(u64)below(16);
                put(in, off, &v, size);
            }
        } else if (w < 70) {
            u32 n = 1 + below(CLEN), from = somewhere();
            if (from + n <= g_vsize) {
                memcpy(b, g_view + from, n);
                put(in, somewhere() / 4 * 4, b, n);
            }
        } else if (w < 74 && in->nch) {
            u32 i = below(in->nch);
            memmove(&in->ch[i], &in->ch[i + 1], (--in->nch - i) * sizeof *in->ch);
        } else if (w < 78) {
            const struct input *o = g_kept[below((u32)g_nkept)];
            if (o->base == in->base)
                for (u32 i = 0; i < o->nch; i++)
                    put(in, o->ch[i].off, o->ch[i].b, o->ch[i].len);
        } else if (w < 80) {
            in->fail_alloc = below(2) ? 1 + below(60) : 0;
        } else if (w < 82) {
            in->fail_io = below(2) ? 1 + below(200) : 0;
        } else if (!t_ops) {
            b[0] = (u8)rnd();
            put(in, somewhere(), b, 1);
        } else if (w < 92 && in->nop < OPS) {
            u32 i = below(in->nop + 1);
            memmove(in->op[i + 1], in->op[i], (in->nop++ - i) * sizeof *in->op);
            some_op(in->op[i]);
        } else if (w < 95 && in->nop) {
            u32 i = below(in->nop);
            memmove(in->op[i], in->op[i + 1], (--in->nop - i) * sizeof *in->op);
        } else if (in->nop) {
            in->op[below(in->nop)][1 + below(3)] = (u8)(below(2) ? below(16) : rnd());
        }
    }
}

/* A change breaks checksums: put right what was compared and did not fit, as long as something does not. */
static void put_right(struct input *in) {
    char what[300];
    for (int i = 0; i < 6; i++) {
        if (run(in, 1, what, sizeof what))
            return;
        view(in);
        u32 k = g_nvcmp;
        while (k-- > 0)
            if (g_vcmp[k].size == 4 && g_vcmp[k].a >> 24 && g_vcmp[k].b >> 24 && swap(in, g_vcmp[k], 0))
                break;
        if (k == ~0u)
            return;
    }
}

/* --- findings ------------------------------------------------------------- */
static struct { char what[300]; int times, repeated; struct input *in; } g_known[200];
static int g_nknown;

static int same(const struct input *in, const char *what) {
    char w[300];
    end_child();
    S->want_report = 1;
    int r = run(in, 0, w, sizeof w) && !strcmp(w, what);
    S->want_report = 0;
    return r;
}
static void shorten(struct input *in, const char *what) {
    struct input t = *in;
    if ((t.fail_alloc = 0, same(&t, what)))
        *in = t;
    t = *in;
    if ((t.fail_io = 0, same(&t, what)))
        *in = t;
    for (int again = 1; again;) {
        again = 0;
        for (u32 i = in->nch; i-- > 0;) {
            t = *in;
            memmove(&t.ch[i], &t.ch[i + 1], (--t.nch - i) * sizeof *t.ch);
            int ok = same(&t, what);
            if (!ok) {                                     /* perhaps only a checksum is wrong now */
                put_right(&t);
                ok = t.nch < in->nch && same(&t, what);
            }
            if (ok) {
                *in = t;
                again = 1;
            }
            if (i > in->nch)
                i = in->nch;
        }
        for (u32 i = in->nop; i-- > 0;) {
            t = *in;
            memmove(t.op[i], t.op[i + 1], (--t.nop - i) * sizeof *t.op);
            if (same(&t, what)) {
                *in = t;
                again = 1;
            }
        }
    }
}
static void finding(struct input in, const char *what) {
    char name[400], l[600];
    if (!*what)
        return;
    for (int i = 0; i < g_nknown; i++)
        if (!strcmp(g_known[i].what, what)) {
            g_known[i].times++;
            return;
        }
    if (g_nknown == 200)
        return;
    int repeated = same(&in, what);
    if (repeated)
        shorten(&in, what);
    snprintf(name, sizeof name, "%s/finding-%s-%d.txt", g_work, t_name, g_nknown);
    snprintf(g_known[g_nknown].what, sizeof g_known[0].what, "%s", what);
    g_known[g_nknown].times = 1;
    g_known[g_nknown].repeated = repeated;
    if (!(g_known[g_nknown].in = malloc(sizeof in)))
        exit(2);
    *g_known[g_nknown++].in = in;
    FILE *f = fopen(name, "w");
    if (!f) {
        perror(name);
        exit(2);
    }
    fprintf(f, "# %s%s\n", what, repeated ? "" : " (not repeated in a fresh process)");
    print(f, &in);
    S->pc = 0;
    same(&in, what);                                       /* its report, once more */
    if (repeated && S->pc && S->nknown < 64)
        S->known[S->nknown++] = S->pc;
    snprintf(l, sizeof l, "%s/report.txt", g_work);
    FILE *r = fopen(l, "r");
    for (int i = 0; r && i < 40 && fgets(l, sizeof l, r); i++)
        fprintf(f, "# %s", l);
    if (r)
        fclose(r);
    fclose(f);
    printf("[host] %s: FOUND %s; %s, %u changes, %u calls: %s\n", t_name, what, repeated ? "repeated" : "once", in.nch,
           in.nop, name);
    fflush(stdout);
}

/* --- the commands --------------------------------------------------------- */
static void keep(const struct input *in) {
    if (g_nkept % 256 == 0 && !(g_kept = realloc(g_kept, sizeof *g_kept * (size_t)(g_nkept + 256))))
        exit(2);
    if (!(g_kept[g_nkept] = malloc(sizeof *in)))
        exit(2);
    *g_kept[g_nkept++] = *in;
}
static int load(const char *file) {
    struct input in;
    FILE *f = fopen(file, "r");
    int n = 0;
    if (!f)
        return 0;
    for (; readone(f, &in); n++)
        keep(&in);
    fclose(f);
    return n;
}
static long search(double seconds, long most, int enough) {
    char what[300], name[400];
    double t0 = now(), tell = t0 + 60;
    long n = 0;
    int start = g_nkept;
    snprintf(name, sizeof name, "%s/kept-%s.txt", g_work, t_name);
    if (!start) {
        struct input in;
        for (int b = 0; b < g_nbase; b++) {
            memset(&in, 0, sizeof in);
            in.base = (u32)b;
            keep(&in);
            for (u32 i = 0; t_ops && i < 12; i++) {
                for (in.nop = 0; in.nop < 12; in.nop++)
                    some_op(in.op[in.nop]);
                keep(&in);
            }
        }
        start = g_nkept;
    }
    for (int i = 0; i < start; i++) {
        if (run(g_kept[i], 0, what, sizeof what))
            finding(*g_kept[i], what);
        else
            news();
    }
    while (now() - t0 < seconds && (!most || n < most) && (!enough || g_nknown < enough)) {
        int late = below(2) ? g_nkept : below(2) ? 64 : 8;
        if (late > g_nkept)
            late = g_nkept;
        struct input from = *g_kept[g_nkept - 1 - (int)below((u32)late)];
        if (run(&from, 1, what, sizeof what)) {
            finding(from, what);
            continue;
        }
        view(&from);
        for (int i = 0; i < 60; i++, n++) {
            struct input in = from;
            change(&in);
            if (!below(3)) {
                u32 cmps = g_nvcmp;                        /* put_right() looks at others */
                static struct cmp keepc[CMPS];
                memcpy(keepc, g_vcmp, cmps * sizeof *keepc);
                put_right(&in);
                if (!run(&from, 0, what, sizeof what))
                    view(&from);
                g_nvcmp = cmps;
                memcpy(g_vcmp, keepc, cmps * sizeof *keepc);
            }
            if (run(&in, 0, what, sizeof what)) {
                finding(in, what);
            } else if (news()) {
                keep(&in);
                FILE *f = fopen(name, g_nkept == start + 1 ? "w" : "a");
                if (f) {
                    print(f, &in);
                    fclose(f);
                }
            }
        }
        if (now() > tell) {
            printf("[host] %s: %.0f s, %ld inputs, %d kept, %u steps, %u places, %d findings\n", t_name, now() - t0, n,
                   g_nkept, g_nhave, g_nplace, g_nknown);
            fflush(stdout);
            tell += 60;
        }
    }
    printf("[host] %s: %.0f s, %ld inputs, %d kept, %u steps, %u places, %d findings\n", t_name, now() - t0, n, g_nkept,
           g_nhave, g_nplace, g_nknown);
    return n;
}

static int play(const char *file, unsigned *least) {
    char what[300], l[200];
    int bad = 0, n = load(file);
    u64 most = 0;
    FILE *f = fopen(file, "r");
    *least = 0;
    while (f && !*least && fgets(l, sizeof l, f))
        sscanf(l, "# places %u", least);
    if (f)
        fclose(f);
    for (int i = 0; i < n; i++) {
        if (run(g_kept[i], 0, what, sizeof what)) {
            printf("[host] %s, input %d: %s\n", t_name, i + 1, what);
            print(stdout, g_kept[i]);
            bad++;
        } else {
            most = S->used > most ? S->used : most;
            news();
        }
    }
    printf("[host] %s: %d inputs, %d findings, %u places of at least %u, longest call %llu thousand blocks\n", t_name, n, bad,
           g_nplace, *least, (unsigned long long)most / 1000);
    return n ? bad : -1;
}

static int thin(int most) {
    char name[400], what[300];
    snprintf(name, sizeof name, "%s/kept-%s.txt", g_work, t_name);
    int n = load(name);
    u64 **have = calloc((size_t)n + 1, sizeof *have);
    u32 *nhave = calloc((size_t)n + 1, sizeof *nhave);
    if (!have || !nhave)
        return 2;
    for (int i = 0; i < n; i++) {
        if (run(g_kept[i], 0, what, sizeof what) || !(have[i] = malloc(sizeof **have * (S->nhit + 1))))
            continue;
        for (u32 k = 0; k < S->nhit; k++)
            have[i][nhave[i]++] = S->place[S->hit[k]];
    }
    for (int taken = 0; taken < most; taken++) {
        u32 top = 0;
        int best = -1;
        for (int i = 0; i < n; i++) {
            u32 fresh = 0;
            for (u32 k = 0; k < nhave[i]; k++) {
                u32 h = (u32)(have[i][k] * 0x9E3779B97F4A7C15ull >> 47);
                while (g_places[h] && g_places[h] != have[i][k])
                    h = (h + 1) & 0x1ffff;
                fresh += !g_places[h];
            }
            if (fresh > top) {
                top = fresh;
                best = i;
            }
        }
        if (best < 0)
            break;
        for (u32 k = 0; k < nhave[best]; k++)
            add_place(have[best][k]);
        print(stdout, g_kept[best]);
    }
    printf("# reached: %u\n", g_nplace);
    return 0;
}

/* Arms Y1 to Y3: each of the texts stands in a finding. Y4: each finding among them comes again in a fresh process, and no change
 * and no call in it can be left out. */
static int gate(int n, char **want) {
    int all = 1, found = 0, short_enough = 1;
    u32 most = 0;
    for (int i = 0; i < n; i++) {
        int k = 0;
        while (k < g_nknown && !strstr(g_known[k].what, want[i]))
            k++;
        printf("[fuzz-host] Y%d ok=%d %s .\n", i + 1, k < g_nknown, k < g_nknown ? g_known[k].what : want[i]);
        if (k == g_nknown) {
            all = 0;
            continue;
        }
        const struct input *in = g_known[k].in;
        found++;
        short_enough &= g_known[k].repeated;
        most = in->nch > most ? in->nch : most;
        for (u32 j = 0; j < in->nch + in->nop; j++) {
            struct input t = *in;
            if (j < in->nch)
                memmove(&t.ch[j], &t.ch[j + 1], (--t.nch - j) * sizeof *t.ch);
            else
                memmove(t.op[j - in->nch], t.op[j - in->nch + 1], (--t.nop - (j - in->nch)) * sizeof *t.op);
            u32 left = t.nch;
            int ok = same(&t, g_known[k].what);
            if (!ok) {                                     /* without it only a checksum is wrong */
                put_right(&t);
                ok = t.nch <= left && same(&t, g_known[k].what);
            }
            if (ok)
                short_enough = 0;
        }
    }
    printf("[fuzz-host] Y4 ok=%d changes=%u .\n", found && short_enough, most);
    return !all || !short_enough;
}

int main(int argc, char **argv) {
    int c, rc = 2;
    const char *cmd = argc > 1 ? argv[1] : "";
    optind = 2;
    while ((c = getopt(argc, argv, "b:w:s:")) != -1) {
        if (c == 'w') {
            snprintf(g_work, sizeof g_work, "%s", optarg);
        } else if (c == 's') {
            g_rnd = strtoull(optarg, 0, 0) * 0x9E3779B97F4A7C15ull | 1;
        } else if (c == 'b' && g_nbase < BASES) {
            FILE *f = fopen(optarg, "r");
            if (!f || !(g_base[g_nbase] = malloc(DISK))) {
                perror(optarg);
                return 2;
            }
            g_bsize[g_nbase] = (u32)fread(g_base[g_nbase], 1, DISK, f);
            g_nbase++;
            fclose(f);
        } else {
            return 2;
        }
    }
    if (!g_nbase) {
        fprintf(stderr, "no base image (-b)\n");
        return 2;
    }
    mkdir(g_work, 0777);
    S = mmap(0, sizeof *S, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    g_disk = malloc(DISK);
    g_view = malloc(DISK);
    if (S == MAP_FAILED || !g_disk || !g_view)
        return 2;
    if (!strcmp(cmd, "run") && optind < argc) {
        char name[400];
        snprintf(name, sizeof name, "%s/kept-%s.txt", g_work, t_name);
        load(name);
        search(atof(argv[optind]), 0, 0);
        rc = g_nknown != 0;
    } else if (!strcmp(cmd, "play") && optind < argc) {
        unsigned least;
        rc = play(argv[optind], &least) != 0;
    } else if (!strcmp(cmd, "thin") && optind < argc) {
        rc = thin(atoi(argv[optind]));
    } else if (!strcmp(cmd, "kept") && optind < argc) {
        unsigned least;
        int bad = play(argv[optind], &least);
        rc = bad || !least || g_nplace < least;
    } else if (!strcmp(cmd, "gate")) {
        search(300, 0, argc - optind);
        rc = gate(argc - optind, argv + optind);
    }
    end_child();
    return rc;
}
