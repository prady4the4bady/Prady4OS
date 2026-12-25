/* user/audiotest.c -- DDR-1241 P2 (C4.4): sound output, gate smoke-audio.
 * Arms A1 to A8 are printed here. For W1 to W6 this program only plays; what
 * the card played is in a WAV file, which tools/ci/wavcheck.py checks. No frame
 * played for W1 to W6 is silent, and the A arms play silence only, so the
 * checker can leave out the silent frames.
 * The image is one read-only segment, so every buffer is on the stack. */
#include "pradyos.h"
#include "../kernel/audio.h"

#define NONE (-999999)
#define SIGKILL 9
#define PROT_RW 3
#define MAP_SHARED_ANON 0x21

#define nsi pradyos_syscall

struct ts { long s, ns; };
struct procinfo { unsigned pid, ppid, state, flags; char name[16]; unsigned long run, disp; };
struct part { const char *t; long v; };

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static long aud(long op, long a, long b, long c) {
    return nsi6(SYS_AUDIO, op, a, b, c, 0, 0);
}

/* "text value" parts, then " .", in one write. */
static void say(const struct part *p, int parts) {
    char buf[200];
    long n = 0;
    for (int k = 0; k < parts; k++) {
        for (const char *t = p[k].t; *t && n < 170; t++)
            buf[n++] = *t;
        if (p[k].v == NONE)
            continue;
        unsigned long u = p[k].v < 0 ? 0UL - (unsigned long)p[k].v : (unsigned long)p[k].v;
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (p[k].v < 0)
            buf[n++] = '-';
        while (nd)
            buf[n++] = d[--nd];
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}
#define SAY(...) do { const struct part p_[] = { __VA_ARGS__ }; \
                      say(p_, (int)(sizeof p_ / sizeof p_[0])); } while (0)

/* CLOCK_MONOTONIC in ticks of 10 ms. */
static long ticks(void) {
    struct ts t = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)&t, 0);
    return t.s * 100 + t.ns / 10000000;
}
static void nap(long ms) {
    struct ts t = { ms / 1000, ms % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}
/* This process's CPU time in ticks. */
static long cpu(void) {
    struct procinfo pi;
    long me = nsi(SYS_GETPID, 0, 0, 0);
    for (long i = 0; i < 4096 && nsi(SYS_GETPROCS, i, (long)&pi, 0) == 1; i++)
        if ((long)pi.pid == me)
            return (long)pi.run;
    return -1;
}
static long free_streams(void) {
    struct audio_info i;
    return aud(AUDIO_INFO, (long)&i, 0, 0) ? -1 : (long)i.free;
}
static long child_code(long pid) {
    int st = -1;
    return nsi(SYS_WAIT4, pid, (long)&st, 0) == pid ? st : -1;     /* the raw exit code */
}

/* Two numbers -100..100 but never 0, the same as next() in wavcheck.py. */
struct rnd { unsigned x; };
static int small(struct rnd *r) {
    r->x ^= r->x << 13; r->x ^= r->x >> 17; r->x ^= r->x << 5;
    int v = (int)(r->x % 200) - 100;
    return v >= 0 ? v + 1 : v;
}

/* n frames: small numbers times `mul`; only positive ones when `pos`. */
static long play(long h, unsigned seed, int mul, int pos, long n) {
    short f[2048];
    struct rnd r = { seed };
    long bad = 0;
    while (n > 0) {
        long k = n < 1024 ? n : 1024;
        for (long i = 0; i < 2 * k; i++) {
            int v = small(&r);
            f[i] = (short)((pos && v < 0 ? -v : v) * mul);
        }
        if (aud(AUDIO_WRITE, h, (long)f, k * 4) != k * 4)
            bad = 1;
        n -= k;
    }
    return bad;
}
static long same(long h, short l, short r, long n) {
    short f[2048];
    for (int i = 0; i < 1024; i++) {
        f[2 * i] = l;
        f[2 * i + 1] = r;
    }
    long bad = 0;
    for (; n > 0; n -= 1024)
        if (aud(AUDIO_WRITE, h, (long)f, 4096) != 4096)
            bad = 1;
    return bad;
}

/* The WAV arms, in the order in which wavcheck.py expects them. */
static void sounds(void) {
    long h = aud(AUDIO_OPEN, 0, 0, 0), g, bad = h < 0;
    long c0 = cpu(), t0 = ticks();
    bad |= play(h, 1, 317, 0, 48000);                                   /* W1, A1 */
    long d = aud(AUDIO_DRAIN, h, 0, 0), t = ticks() - t0, c = cpu() - c0;
    SAY({"PRADYOS_AUD_A1 r=", d}, {" long=", t >= 90}, {" asleep=", c <= 10});
    SAY({"[aud] A1 ticks=", t}, {" cpu=", c});

    long pid = nsi(SYS_FORK, 0, 0, 0);                                  /* W2 */
    if (pid == 0) {
        long k = aud(AUDIO_OPEN, 0, 0, 0), b = k < 0;
        b |= play(k, 2, 1, 1, 48000);
        b |= aud(AUDIO_DRAIN, k, 0, 0) != 0;
        nsi(SYS_EXIT, b, 0, 0);
    }
    bad |= play(h, 3, 256, 0, 48000);
    bad |= aud(AUDIO_DRAIN, h, 0, 0) != 0;
    bad |= child_code(pid) != 0;

    bad |= aud(AUDIO_VOLUME, h, 128, 64) != 0;                          /* W3 */
    bad |= play(h, 4, 4, 0, 9600);
    bad |= aud(AUDIO_DRAIN, h, 0, 0) != 0;
    bad |= aud(AUDIO_VOLUME, h, 256, 256) != 0;

    bad |= aud(AUDIO_MASTER, 128, 0, 0) != 256;                         /* W4 */
    bad |= play(h, 5, 2, 0, 9600);
    bad |= aud(AUDIO_DRAIN, h, 0, 0) != 0;
    bad |= aud(AUDIO_MASTER, 256, 0, 0) != 128;
    bad |= play(h, 6, 2, 0, 9600);
    bad |= aud(AUDIO_DRAIN, h, 0, 0) != 0;

    g = aud(AUDIO_OPEN, 0, 0, 0);                                       /* W5 */
    bad |= g < 0;
    bad |= same(h, 30000, -30000, 8192);
    bad |= same(g, 30000, -30000, 8192);
    bad |= aud(AUDIO_DRAIN, h, 0, 0) != 0;
    bad |= aud(AUDIO_DRAIN, g, 0, 0) != 0;
    bad |= aud(AUDIO_CLOSE, g, 0, 0) != 0;

    bad |= play(h, 7, 317, 0, 24000);                                   /* W6 */
    bad |= aud(90, 0, 0, 0) != 0;
    bad |= play(h, 8, 317, 0, 24000);
    bad |= aud(AUDIO_DRAIN, h, 0, 0) != 0;
    bad |= aud(AUDIO_CLOSE, h, 0, 0) != 0;
    struct audio_info i = { 0, 0, 0, 0, 0 };
    aud(AUDIO_INFO, (long)&i, 0, 0);
    SAY({"PRADYOS_AUD_W bad=", bad}, {" rate=", i.rate}, {" ch=", i.channels});
    SAY({"[aud] behind=", (long)i.behind});
}

/* Open 4, let a child do the same, and so on; the last one finds none free.
 * Every process returns 0 when what it saw was right. */
static long four_each(int depth) {
    long h[4], bad = 0;
    for (int k = 0; k < 4; k++) {
        h[k] = aud(AUDIO_OPEN, 0, 0, 0);
        bad |= h[k] < 0;
    }
    if (depth == 0)
        bad |= aud(AUDIO_OPEN, 0, 0, 0) != -24;                         /* EMFILE */
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0)
        nsi(SYS_EXIT, depth == 3 ? aud(AUDIO_OPEN, 0, 0, 0) != -28      /* ENOSPC */
                                 : four_each(depth + 1), 0, 0);
    bad |= child_code(pid) != 0;
    for (int k = 0; k < 4; k++)
        bad |= aud(AUDIO_CLOSE, h[k], 0, 0) != 0;
    return bad;
}

static void rules(void) {
    long before = free_streams();
    SAY({"PRADYOS_AUD_A2 all=", before}, {" ok=", !four_each(0)}, {" free=", free_streams()});

    long h = aud(AUDIO_OPEN, 0, 0, 0);
    long shut = aud(AUDIO_CLOSE, h, 0, 0) ? 1 : aud(AUDIO_CLOSE, h, 0, 0);
    long g = aud(AUDIO_OPEN, 0, 0, 0);                                  /* in h's slot */
    long old = aud(AUDIO_VOLUME, h, 1, 1);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0)
        nsi(SYS_EXIT, aud(AUDIO_VOLUME, g, 1, 1) == -9, 0, 0);
    SAY({"PRADYOS_AUD_A3 closed=", shut}, {" same=", g % 16 == h % 16}, {" old=", old},
        {" other=", child_code(pid)});

    short z[4] = { 0, 0, 0, 0 };
    SAY({"PRADYOS_AUD_A4 ptr=", aud(AUDIO_WRITE, g, 0x1000, 8)},
        {" part=", aud(AUDIO_WRITE, g, (long)z, 6)},
        {" vol=", aud(AUDIO_VOLUME, g, 257, 0)}, {" op=", aud(99, 0, 0, 0)});
    aud(AUDIO_CLOSE, g, 0, 0);

    before = free_streams();
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        for (int k = 0; k < 3; k++)
            aud(AUDIO_OPEN, 0, 0, 0);
        nsi(SYS_EXIT, free_streams() == before - 3, 0, 0);
    }
    long took = child_code(pid);
    SAY({"PRADYOS_AUD_A5 took=", took}, {" back=", free_streams() == before});

    /* A child that sleeps in a write of 3 seconds of silence is killed. */
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        long m = nsi6(SYS_MMAP, 0, 576000, PROT_RW, MAP_SHARED_ANON, -1, 0);
        long k = aud(AUDIO_OPEN, 0, 0, 0);
        aud(AUDIO_WRITE, k, m, 576000);
        nsi(SYS_EXIT, 0, 0, 0);
    }
    nap(500);
    long had = free_streams() == before - 1, t0 = ticks();
    long kr = nsi(SYS_KILL, pid, SIGKILL, 0);
    child_code(pid);
    long t = ticks() - t0;
    SAY({"PRADYOS_AUD_A7 slept=", had}, {" kill=", kr}, {" quick=", t < 100},
        {" back=", free_streams() == before});
    SAY({"[aud] A7 ticks=", t});
}

__attribute__((noreturn, force_align_arg_pointer, used)) void audio_main(const char *who) {
    struct audio_info i = { 0, 0, 0, 0, 0 };
    long r = aud(AUDIO_INFO, (long)&i, 0, 0);
    if (*who == 'n') {                                  /* not sovereign */
        r = aud(AUDIO_MASTER, 0, 0, 0);
        aud(AUDIO_INFO, (long)&i, 0, 0);
        SAY({"PRADYOS_AUD_A6 set=", r}, {" master=", i.master});
    } else if (r == -19) {                              /* no card */
        SAY({"PRADYOS_AUD_A8 info=", r}, {" open=", aud(AUDIO_OPEN, 0, 0, 0)},
            {" op=", aud(99, 0, 0, 0)});
    } else {
        sounds();
        rules();
        SAY({"PRADYOS_AUD_DONE", NONE});
    }
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov 16(%rsp), %rdi\n"        /* argv[1] */
        "  and $-16, %rsp\n"
        "  call audio_main\n"
        "  ud2\n");
