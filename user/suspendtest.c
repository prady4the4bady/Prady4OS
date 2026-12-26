/* user/suspendtest.c -- DDR-1243: suspend to RAM, gate smoke-suspend.
 * tools/ci/suspcheck.py looks at the screen at each SHOT line, wakes the machine
 * where no alarm does, and counts QEMU's own suspend events. The image is one
 * read-only segment: what is written lives on the stack or in shared memory.
 * With the argument U: a USB keyboard and mouse, after the kernel's probe `sususb`. */
#include "pradyos.h"
#include "../kernel/power/powerctl.h"
#include "../kernel/audio.h"

#define NONE (-999999)
#define nsi pradyos_syscall
#define O_RDWR  0x2
#define O_CREAT 0x40
#define O_TRUNC 0x200
#define ECHO_HOST 0x0A000264L           /* 10.0.2.100, port 7: QEMU runs `cat` */
#define BLOCK 8192

struct ts { long s, ns; };
struct part { const char *t; long v; };
struct mouse { int x, y; unsigned buttons; int wheel; };
struct fb_info { unsigned width, height, stride, bpp; };
struct key { unsigned char code, mods, down, ascii; };

/* What the children report. */
struct shared {
    volatile long frames, wrote;                        /* D4: the player */
    volatile long count[4], cpu[4], stop;
    volatile long slept, slept_end;                     /* ms: S5's child */
    volatile long loops[4], bad[4], go;
};
/* What must survive a sleep: 16 SSE registers, rbx rbp r12-r15, %fs:0. */
struct regs { unsigned long sse[32], gp[6], tls; };

long sus_sleep(long seconds, const struct regs *in, struct regs *out);
__asm__(".globl sus_sleep\n"
        "sus_sleep:\n"
        "  push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
        "  push %rdx\n"
        "  .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "  movups 16*\\n(%rsi), %xmm\\n\n"
        "  .endr\n"
        "  mov 256(%rsi), %rbx\n mov 264(%rsi), %rbp\n mov 272(%rsi), %r12\n"
        "  mov 280(%rsi), %r13\n mov 288(%rsi), %r14\n mov 296(%rsi), %r15\n"
        "  mov %rdi, %rsi\n mov $1, %edi\n xor %edx, %edx\n mov $159, %eax\n"
        "  syscall\n"
        "  mov %fs:0, %rcx\n"
        "  pop %rdx\n"
        "  .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "  movups %xmm\\n, 16*\\n(%rdx)\n"
        "  .endr\n"
        "  mov %rbx, 256(%rdx)\n mov %rbp, 264(%rdx)\n mov %r12, 272(%rdx)\n"
        "  mov %r13, 280(%rdx)\n mov %r14, 288(%rdx)\n mov %r15, 296(%rdx)\n"
        "  mov %rcx, 304(%rdx)\n"
        "  pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
        "  ret\n");
_Static_assert(SYS_POWER == 159 && POWER_SLEEP == 1, "sus_sleep");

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

static long nsi6(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static long ms(long clock) {
    struct ts t = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, clock, (long)&t, 0);
    return t.s * 1000 + t.ns / 1000000;
}
static void nap(long m) {
    struct ts t = { m / 1000, m % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}
static struct power_info info(void) {
    struct power_info i;
    if (nsi(SYS_POWER, POWER_INFO, (long)&i, sizeof i))
        i.can_sleep = i.sleeps = i.woke_by = 99;
    return i;
}
static long power(long op, long a) { return nsi(SYS_POWER, op, a, 0); }

/* Let the checker look, and wait for its click. */
static void shot(long n) {
    struct mouse m;
    SAY({ "PRADYOS_SUS_SHOT n=", n });
    while (nsi(SYS_MOUSE_POLL, (long)&m, 0, 0) || !(m.buttons & 1))
        nap(10);
    while (!nsi(SYS_MOUSE_POLL, (long)&m, 0, 0) && (m.buttons & 1))
        nap(10);
}

/* The same as paint(..., 1) in tools/ci/dispcheck.py. */
static void picture(void) {
    struct fb_info f;
    long r = nsi(SYS_FB_INFO, (long)&f, 0, 0);
    unsigned char *at = (unsigned char *)nsi(SYS_FB_MAP, 0, 0, 0);
    if (r || (long)at < 0)
        return;
    for (unsigned y = 0; y < f.height; y++)
        for (unsigned x = 0; x < f.width; x++) {
            unsigned char *p = at + (unsigned long)y * f.stride + x * 4UL;
            p[0] = (unsigned char)((x ^ y) + (x >> 8) * 41 + 17);
            p[1] = (unsigned char)(y * 5 + 53);
            p[2] = (unsigned char)(x * 3 + 29);
            p[3] = 0xFF;
        }
    nsi(SYS_FB_FLUSH, 0, 0, 0);
}

/* ---- network: one connection for the whole test ---------------------------- */
static long echo(long h, char tag) {
    char b[4] = { 's', 'u', 's', tag };
    long n = -1;
    for (int i = 0; i < 100 && n != 4; i++) {
        n = nsi(SYS_SOCK_WRITE, h, (long)b, 4);
        if (n != 4)
            nap(20);
    }
    b[0] = b[1] = b[2] = b[3] = 0;
    return n == 4 && nsi6(SYS_SOCK_READ, h, (long)b, 4, 4000, 0, 0) == 4 &&
           b[0] == 's' && b[1] == 'u' && b[2] == 's' && b[3] == tag;
}

/* ---- files ------------------------------------------------------------------- */
static void fill(unsigned char *b, unsigned seed) {
    for (unsigned k = 0; k < BLOCK; k++)
        b[k] = (unsigned char)(k * 7 + (k >> 8) * 31 + seed);
}
static long same(const unsigned char *b, unsigned seed) {
    for (unsigned k = 0; k < BLOCK; k++)
        if (b[k] != (unsigned char)(k * 7 + (k >> 8) * 31 + seed))
            return 0;
    return 1;
}
static long write_file(const char *path, unsigned char *b, unsigned seed) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    fill(b, seed);
    long r = fd < 0 ? fd : nsi(SYS_WRITE, fd, (long)b, BLOCK) != BLOCK ? -1 : nsi(SYS_FSYNC, fd, 0, 0);
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
    return r;
}
static long read_file(const char *path, unsigned char *b, unsigned seed) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR, 0);
    long r = fd >= 0 && nsi(SYS_READ, fd, (long)b, BLOCK) == BLOCK && same(b, seed);
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
    return r;
}

/* ---- children ------------------------------------------------------------------ */
__attribute__((noreturn)) static void counter(struct shared *s, int c) {
    nsi(SYS_SCHED_CPU, 1, c, 0);
    while (!s->stop) {
        s->cpu[c] = nsi(SYS_SCHED_CPU, 0, 0, 0);
        for (int k = 0; k < 20000; k++)
            s->count[c]++;
    }
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
__attribute__((noreturn)) static void worker(struct shared *s, int c) {
    unsigned char b[BLOCK];
    char path[] = "/SUSW0.TXT";
    path[5] = (char)('0' + c);
    unsigned seed = (unsigned)c * 50;
    while (!s->stop) {
        seed++;
        s->bad[c] += write_file(path, b, seed) != 0;
        s->bad[c] += !read_file(path, b, seed);
        s->loops[c]++;
    }
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
static void reap(const long *pid, int n) {
    int st;
    for (int k = 0; k < n; k++)
        nsi(SYS_WAIT4, pid[k], (long)&st, 0);
}

/* ---- one sleep with everything around it (S1 to S6) ----------------------------- */
static void one_sleep(struct shared *s, long h) {
    unsigned char b[BLOCK];
    unsigned long tls[2] = { 0x5AFE1234ABCD0077UL, 0 };
    struct regs in, out;
    long pid[5], st0[4];
    for (int k = 0; k < 32; k++)
        in.sse[k] = 0x0123456789ABCDEFUL * (unsigned long)(k + 3);
    for (int k = 0; k < 6; k++)
        in.gp[k] = 0xF00D000000000001UL * (unsigned long)(k + 5);
    in.tls = tls[0];
    nsi(SYS_SET_TLS, (long)tls, 0, 0);

    long w = write_file("/SUS1.TXT", b, 1), net = echo(h, '1');
    for (int c = 0; c < 4; c++) {
        pid[c] = nsi(SYS_FORK, 0, 0, 0);
        if (!pid[c])
            counter(s, c);
    }
    for (int k = 0; k < 500 && !(s->count[0] && s->count[1] && s->count[2] && s->count[3]); k++)
        nap(10);
    /* A sleep begins with a sync. The start of the system still writes files, so
     * wait until one is quick, or S5's 500 ms are over before the machine sleeps. */
    long quick = 0, t0;
    for (int k = 0; k < 100 && quick < 3; k++) {
        t0 = ms(1);
        nsi(SYS_SYNC, 0, 0, 0);
        t0 = ms(1) - t0;
        quick = t0 < 100 ? quick + 1 : 0;
        nap(100);
    }
    pid[4] = nsi(SYS_FORK, 0, 0, 0);
    if (!pid[4]) {
        nsi(SYS_SCHED_CPU, 1, 1, 0);                /* not on the boot CPU */
        long t = ms(1);
        s->go = 1;
        nap(500);
        s->slept_end = ms(1);
        s->slept = s->slept_end - t;
        nsi(SYS_EXIT, 0, 0, 0);
    }
    while (!s->go)
        nap(1);

    long mono = ms(1), real = ms(0);
    long r = sus_sleep(3, &in, &out);
    long back = ms(1);
    mono = back - mono;
    real = ms(0) - real;
    struct power_info i = info();
    SAY({ "PRADYOS_SUS_RAW mono=", mono }, { " real=", real }, { " slept=", i.seconds },
        { " woke=", i.woke_by });
    SAY({ "PRADYOS_SUS_S1 r=", r }, { " alarm=", i.woke_by == WOKE_ALARM },
        { " mono=", mono >= 0 && mono < 1500 },
        { " real=", real - mono >= 2000 && real - mono <= 6000 },
        { " slept=", i.seconds >= 3 && i.seconds <= 6 });
    long sse = 0, gp = 0;
    for (int k = 0; k < 32; k++)
        sse += in.sse[k] != out.sse[k];
    for (int k = 0; k < 6; k++)
        gp += in.gp[k] != out.gp[k];
    SAY({ "PRADYOS_SUS_S2 sse=", sse }, { " gp=", gp }, { " tls=", out.tls == in.tls });
    long keep = read_file("/SUS1.TXT", b, 1), w2 = write_file("/SUS2.TXT", b, 2);
    SAY({ "PRADYOS_SUS_S3 before=", w }, { " kept=", keep }, { " after=", w2 },
        { " read=", read_file("/SUS2.TXT", b, 2) });

    for (int c = 0; c < 4; c++)
        st0[c] = s->count[c];
    nap(500);
    long run = 0, home = 0;
    for (int c = 0; c < 4; c++) {
        run += s->count[c] > st0[c];
        home += s->cpu[c] == c;
    }
    SAY({ "PRADYOS_SUS_S4 run=", run }, { " home=", home });
    for (int k = 0; k < 300 && !s->slept; k++)
        nap(10);
    s->stop = 1;
    reap(pid, 5);
    s->stop = 0;
    long t = ms(1);
    nap(50);
    t = ms(1) - t;
    SAY({ "PRADYOS_SUS_RAW half=", s->slept }, { " end=", s->slept_end - back }, { " short=", t },
        { " quick=", quick });
    SAY({ "PRADYOS_SUS_S5 half=", s->slept >= 500 && s->slept < 900 },
        { " across=", s->slept_end > back }, { " short=", t >= 50 && t < 200 });
    SAY({ "PRADYOS_SUS_S6 before=", net }, { " after=", echo(h, '2') });
    nsi(SYS_SET_TLS, 0, 0, 0);
}

static void input(void) {
    struct key k[16];
    struct mouse m = { 0, 0, 0, 0 };
    long n, key = 0;
    while (nsi(SYS_KEY_POLL, (long)k, 16, 0) > 0) { }
    shot(2);
    nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);
    while ((n = nsi(SYS_KEY_POLL, (long)k, 16, 0)) > 0)
        for (long j = 0; j < n; j++)
            if (k[j].down)
                key = key * 1000 + k[j].code;
    SAY({ "PRADYOS_SUS_S8 x=", m.x }, { " y=", m.y }, { " key=", key });
}

static void ten(struct shared *s, long h) {
    long pid[4], ok = 0, bad = 0, work = 0;
    for (int c = 0; c < 4; c++) {
        pid[c] = nsi(SYS_FORK, 0, 0, 0);
        if (!pid[c])
            worker(s, c);
    }
    nap(500);
    for (int k = 0; k < 10; k++) {
        long r = power(POWER_SLEEP, 1);
        ok += r == 0;
        if (r)
            SAY({ "PRADYOS_SUS_RAW sleep ", k }, { " r=", r });
        nap(200);
    }
    s->stop = 1;
    reap(pid, 4);
    for (int c = 0; c < 4; c++) {
        bad += s->bad[c];
        work += s->loops[c] >= 10;
    }
    SAY({ "PRADYOS_SUS_RAW loops=", s->loops[0] }, { ",", s->loops[1] }, { ",", s->loops[2] },
        { ",", s->loops[3] });
    SAY({ "PRADYOS_SUS_S9 ok=", ok }, { " bad=", bad }, { " work=", work }, { " net=", echo(h, '3') });
}

/* ---- D4 and D5: a sleep in the middle of a sound ------------------------------- */
/* The frames of pattern(1, 317, 96000) in tools/ci/wavcheck.py. */
#define SOUND 96000L
static void player(struct shared *s) {
    short f[2048];
    unsigned x = 1;
    long h = nsi6(SYS_AUDIO, AUDIO_OPEN, 0, 0, 0, 0, 0), bad = h < 0;
    while (!bad && s->frames < SOUND) {
        long n = SOUND - s->frames < 1024 ? SOUND - s->frames : 1024;
        for (long i = 0; i < 2 * n; i++) {
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            int v = (int)(x % 200) - 100;
            f[i] = (short)((v >= 0 ? v + 1 : v) * 317);
        }
        bad = nsi6(SYS_AUDIO, AUDIO_WRITE, h, (long)f, n * 4, 0, 0) != n * 4;
        s->frames += n;
    }
    bad |= nsi6(SYS_AUDIO, AUDIO_DRAIN, h, 0, 0, 0, 0) != 0;
    nsi(SYS_EXIT, bad, 0, 0);
}
static void sound(struct shared *s) {
    int st = -1;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (!pid)
        player(s);
    while (s->frames < SOUND / 3)
        nap(1);
    s->wrote = s->frames;
    long r = power(POWER_SLEEP, 2), then = s->frames;
    nsi(SYS_WAIT4, pid, (long)&st, 0);
    SAY({ "PRADYOS_SUS_D4 r=", r }, { " during=", s->wrote < SOUND && then < SOUND },
        { " bad=", st }, { " sleeps=", info().sleeps });
    nap(300);                                       /* the card stops */
    SAY({ "PRADYOS_SUS_SOUND_DONE", NONE });
    nsi(SYS_EXIT, 0, 0, 0);
}

/* ---- U3 to U5: a keyboard and a mouse behind a USB hub ---------------------------- */
/* 1 as soon as key `code` goes down (or up), within `limit` ms. */
static long key_goes(int code, int down, long limit) {
    struct key k[16];
    for (long end = ms(1) + limit; ms(1) < end; nap(10))
        for (long n = nsi(SYS_KEY_POLL, (long)k, 16, 0); n > 0; n--)
            if (k[n - 1].code == code && k[n - 1].down == down)
                return 1;
    return 0;
}
static void usb_input(void) {
    struct mouse was = { 0, 0, 0, 0 }, m = { 0, 0, 0, 0 };
    for (int k = 0; k < 1200 && info().sleeps < 6; k++)
        nap(100);
    SAY({ "PRADYOS_SUS_HOLD", NONE });                  /* the checker holds `a` down */
    long down = key_goes('a', 1, 20000), r = power(POWER_SLEEP, 1);
    SAY({ "PRADYOS_SUS_U3 r=", r }, { " down=", down }, { " up=", key_goes('a', 0, 500) });
    nsi(SYS_MOUSE_POLL, (long)&was, 0, 0);
    SAY({ "PRADYOS_SUS_PRESS", NONE });                 /* now `b`, and the mouse */
    SAY({ "PRADYOS_SUS_U4 key=", key_goes('b', 1, 10000) });
    for (int k = 0; k < 500 && (m.x <= was.x || m.y <= was.y); k++) {
        nap(10);
        nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);
    }
    SAY({ "PRADYOS_SUS_U5 right=", m.x > was.x }, { " down=", m.y > was.y });
    SAY({ "PRADYOS_SUS_SLEEPS n=", info().sleeps });
    SAY({ "PRADYOS_SUS_USB_DONE", NONE });
    nsi(SYS_EXIT, 0, 0, 0);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call suspend_main\n"
        "  ud2\n");
__attribute__((noreturn, force_align_arg_pointer, used)) void suspend_main(const long *sp) {
    struct power_info i = info();
    if (!i.can_sleep) {                             /* the boot whose firmware has no S3 */
        long r = power(POWER_SLEEP, 1), same = 1;
        for (int k = 0; k < 9; k++)
            same &= i.blocker[k] == "firmware"[k];
        nap(50);
        SAY({ "PRADYOS_SUS_S12 r=", r }, { " firmware=", same }, { " sleeps=", info().sleeps });
        nsi(SYS_EXIT, 0, 0, 0);
    }
    if (sp[0] == 2)
        usb_input();
    struct shared *s = (struct shared *)nsi6(SYS_MMAP, 0, 4096, 3, 0x21, -1, 0);
    if ((long)s < 0)
        nsi(SYS_EXIT, 1, 0, 0);
    struct audio_info card;
    if (!nsi6(SYS_AUDIO, AUDIO_INFO, (long)&card, 0, 0, 0, 0))
        sound(s);
    long pid = nsi(SYS_FORK, 0, 0, 0);              /* a child is not sovereign */
    if (!pid)
        nsi(SYS_EXIT, power(POWER_SLEEP, 1) == -1, 0, 0);
    int st = -1;
    nsi(SYS_WAIT4, pid, (long)&st, 0);
    SAY({ "PRADYOS_SUS_S10 plain=", st }, { " long=", power(POWER_SLEEP, 86400) },
        { " op=", power(7, 0) }, { " size=", nsi(SYS_POWER, POWER_INFO, (long)&i, 8) },
        { " sleeps=", info().sleeps });

    long h = -1;
    for (int k = 0; k < 60 && h < 0; k++) {
        h = nsi(SYS_SOCK_CONNECT, ECHO_HOST, 7, 0);
        if (h >= 0 && !echo(h, '0')) {
            nsi(SYS_SOCK_CLOSE, h, 0, 0);
            h = -1;
        }
        if (h < 0)
            nap(500);
    }
    picture();
    shot(1);
    one_sleep(s, h);
    input();

    SAY({ "PRADYOS_SUS_NOALARM", NONE });
    long r = power(POWER_SLEEP, 0);
    SAY({ "PRADYOS_SUS_S11 r=", r }, { " woke=", info().woke_by });

    ten(s, h);
    SAY({ "PRADYOS_SUS_SLEEPS n=", info().sleeps });
    shot(3);
    SAY({ "PRADYOS_SUS_DONE", NONE });
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
