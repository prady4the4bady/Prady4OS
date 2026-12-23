/* user/nstest.c -- DDR-1225 P2a (C3.2): process namespaces, gate smoke-pidns.
 * This process (P, uid 0) stays in the root namespace. H, a child from before
 * the namespace, holds a lock and counts. Number 1 (I) is P's first child
 * after SYS_UNSHARE. Results travel in a shared page; P prints every line.
 * The image is one read-only segment, so every buffer is on the stack. */
#include "pradyos.h"

#define O_RDWR    0x2
#define O_CREAT   0x40
#define WNOHANG   1
#define SIGKILL   9
#define SIGUSR1   10
#define SIGCHLD   17
#define SA_SIGINFO 4UL
#define F_GETLK   5
#define F_SETLK   6
#define F_WRLCK   1
#define NONE (-999999)

#define nsi pradyos_syscall

struct flk { short type, whence; int pad; long start, len; int pid, pad2; };
struct procinfo { unsigned pid, ppid, state, flags; char name[16]; unsigned long run, disp; };
struct k_sigaction { unsigned long handler, flags, mask; };
struct k_siginfo { int sig, code, pid, status; };

/* The shared page, at a fixed address so the signal handler can find it. A
 * process is alive while its counter (C_*) moves. */
#define PAGE_VA 0x8E00000000L
enum { C_H, C_A, C_B, H_NUM, H_RDY, I_RDY, C_GLOB, GO, CH_RDY, CH_THR, CH_SIG, CH_END,
       THR_END, G_DONE, SIG_N, SIG_PID, N1_ONE, N1_TWO, N1_THR, N1_FORK, N1_TID,
       N2_N, N2_SUM, N3_R, N4_GLOB, N4_NUM, N5_T, N5_P, N5_T2, N5_P2, N6_PP,
       N8_IN, N8_UID, N9_AUD, N9_LOG, N10_OUT, N10_IN, WORDS };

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

/* "text value" pairs, then " .", in one write. */
static void say(const char *const *ts, const long *vs, int cnt) {
    char buf[200];
    long n = 0;
    for (int k = 0; k < cnt; k++) {
        for (const char *p = ts[k]; *p && n < 170; p++) buf[n++] = *p;
        if (vs[k] == NONE) continue;
        long v = vs[k];
        unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (v < 0) buf[n++] = '-';
        while (nd) buf[n++] = d[--nd];
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}
#define SAY(...) do { const struct { const char *t; long v; } a_[] = { __VA_ARGS__ }; \
        const char *t_[8]; long v_[8]; int n_ = (int)(sizeof a_ / sizeof a_[0]);       \
        for (int i_ = 0; i_ < n_; i_++) { t_[i_] = a_[i_].t; v_[i_] = a_[i_].v; }      \
        say(t_, v_, n_); } while (0)

__attribute__((noreturn)) static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    SAY({ "NSTEST FAIL: ", NONE }, { why, v });
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* 1 once w[i] == v, 0 after 20 s. */
static int until(volatile long *w, int i, long v) {
    for (int k = 0; k < 2000; k++) {
        if (w[i] == v)
            return 1;
        nap(10);
    }
    return 0;
}

/* Does counter c still move within a second? */
static int moves(volatile long *w, int c) {
    long a = w[c];
    for (int k = 0; k < 100; k++) {
        nap(10);
        if (w[c] != a)
            return 1;
    }
    return 0;
}

static long kid(void) {
    long p = nsi(SYS_FORK, 0, 0, 0);
    if (p < 0)
        fail("fork ", p);
    return p;
}

/* The pid, or the error, or -11 when it has not ended within 20 s. */
static long reap(long pid, int *st) {
    for (int i = 0; i < 2000; i++) {
        long r = nsi(SYS_WAIT4, pid, (long)st, WNOHANG);
        if (r != -11)
            return r;
        nap(10);
    }
    return -11;
}

static long lk(long fd, int cmd, struct flk *f) {
    f->type = F_WRLCK; f->whence = 0; f->pad = 0; f->start = 0; f->len = 10;
    f->pid = -7; f->pad2 = 0;
    return nsi(SYS_FCNTL, fd, cmd, (long)f);
}

static long opn(const char *p) {
    long fd = nsi(SYS_OPEN, (long)p, O_RDWR | O_CREAT, 0644);
    if (fd < 0)
        fail("open ", fd);
    return fd;
}

/* The list entry with number `num`: 1 and *out, or 0. */
static int find(long num, struct procinfo *out) {
    for (long i = 0; i < 500; i++) {
        if (nsi(SYS_GETPROCS, i, (long)out, 0) != 1)
            return 0;
        if ((long)out->pid == num)
            return 1;
    }
    return 0;
}

__attribute__((noreturn)) static void count(volatile long *w, int c) {
    for (;;) {
        w[c]++;
        nap(10);
    }
}

/* A thread of number 2: reads its process's number, waits, ends. */
__attribute__((noreturn, force_align_arg_pointer))
static void thr(long arg) {
    volatile long *w = (volatile long *)arg;
    w[N1_THR] = nsi(SYS_GETPID, 0, 0, 0);
    w[CH_THR] = 1;
    until(w, THR_END, 1);
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

__attribute__((noreturn, force_align_arg_pointer))
static void on_usr1(long sig, struct k_siginfo *si) {
    volatile long *w = (volatile long *)PAGE_VA;
    (void)sig;
    w[SIG_PID] = si->pid;
    w[SIG_N]++;
    nsi(SYS_SIGRETURN, 0, 0, 0);
    for (;;) { }
}

/* Number 2: a thread, a lock, a signal to number 1, then the end. */
__attribute__((noreturn)) static void two(volatile long *w) {
    struct flk f;
    w[N1_TWO] = nsi(SYS_GETPID, 0, 0, 0);
    long stk = nsi6(SYS_MMAP, 0, 4 * 4096, 3, 0x22, -1, 0);
    w[N1_TID] = nsi6(SYS_THREAD_CREATE, (long)thr, stk + 4 * 4096, (long)w, 0, 0, 0);
    until(w, CH_THR, 1);
    if (lk(opn("/NSM.TXT"), F_SETLK, &f) != 0)
        fail("member lock ", 0);
    w[CH_RDY] = 1;
    until(w, CH_SIG, 1);
    nsi(SYS_KILL, 1, SIGUSR1, 0);
    until(w, CH_END, 1);
    w[THR_END] = 1;
    quit(5);
}

/* The orphan: `par` is its parent's number. Reports the one that follows. */
__attribute__((noreturn)) static void orphan(volatile long *w, long par) {
    struct procinfo pi;
    long me = nsi(SYS_GETPID, 0, 0, 0);
    w[N6_PP] = -1;
    for (int i = 0; i < 500; i++) {
        if (find(me, &pi) && (long)pi.ppid != par) {
            w[N6_PP] = pi.ppid;
            break;
        }
        nap(10);
    }
    w[G_DONE] = 1;
    count(w, C_A);
}

/* Number 1. */
__attribute__((noreturn)) static void one(volatile long *w) {
    struct k_sigaction sa = { (unsigned long)on_usr1, SA_SIGINFO, 0 };
    struct procinfo pi;
    struct flk f;
    char b[256];
    int st = 0;
    if (nsi(SYS_SIGACTION2, SIGUSR1, (long)&sa, 0) != 0)
        fail("sigaction ", 0);
    w[N1_ONE] = nsi(SYS_GETPID, 0, 0, 0);
    long c = kid();
    if (c == 0)
        two(w);
    w[N1_FORK] = c;
    until(w, CH_RDY, 1);

    long n = 0, sum = 0;
    for (long i = 0; i < 500 && nsi(SYS_GETPROCS, i, (long)&pi, 0) == 1; i++) {
        n++;
        sum += pi.pid;
    }
    w[N2_N] = n;
    w[N2_SUM] = sum;
    w[N3_R] = nsi(SYS_KILL, w[H_NUM], SIGKILL, 0);
    lk(opn("/NSH.TXT"), F_GETLK, &f);
    w[N5_T] = f.type;
    w[N5_P] = f.pid;
    lk(opn("/NSM.TXT"), F_GETLK, &f);
    w[N5_T2] = f.type;
    w[N5_P2] = f.pid;
    w[N8_IN] = nsi(SYS_UNSHARE, 1, 0, 0);
    w[N9_AUD] = nsi(SYS_READ_AUDIT, (long)b, 1, 0);
    w[N9_LOG] = nsi(SYS_DMESG, (long)b, sizeof b, 0);
    w[I_RDY] = 1;
    until(w, GO, 1);

    w[CH_SIG] = 1;
    until(w, SIG_N, 2);
    w[N10_IN] = w[SIG_PID];
    w[N4_GLOB] = nsi(SYS_WAIT4, w[C_GLOB], (long)&st, WNOHANG);
    w[CH_END] = 1;
    w[N4_NUM] = reap(2, &st);

    c = kid();
    if (c == 0) {
        long me = nsi(SYS_GETPID, 0, 0, 0);
        if (kid() == 0)
            orphan(w, me);
        quit(0);
    }
    reap(c, &st);
    until(w, G_DONE, 1);
    if (kid() == 0)
        count(w, C_B);
    while (w[C_B] == 0)
        nap(10);
    quit(0);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call ns_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void ns_main(void) {
    volatile long *w = (volatile long *)PAGE_VA;
    struct procinfo pi;
    struct flk f;
    char b[256];
    int st = 0;
    long m = nsi6(SYS_MMAP, PAGE_VA, 4096, 3, 0x21, -1, 0);   /* shared, anonymous */
    if (m != PAGE_VA)
        fail("mmap ", m);

    /* N0: H can be reached from here in all three ways. */
    long h = kid();
    if (h == 0) {
        if (lk(opn("/NSH.TXT"), F_SETLK, &f) != 0)
            fail("H lock ", 0);
        w[H_RDY] = 1;
        count(w, C_H);
    }
    if (h <= 20)
        fail("H number ", h);
    w[H_NUM] = h;
    until(w, H_RDY, 1);
    long fd = opn("/NSH.TXT");
    long r0 = nsi(SYS_KILL, h, SIGCHLD, 0);
    lk(fd, F_GETLK, &f);
    SAY({ "PRADYOS_NS_N0 sig=", r0 }, { " list=", find(h, &pi) },
        { " lock=", f.type == F_WRLCK && f.pid == h });

    /* N8, the two refusals outside. */
    long c = kid();
    if (c == 0) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        w[N8_UID] = nsi(SYS_UNSHARE, 1, 0, 0);
        quit(0);
    }
    reap(c, &st);
    long bad = nsi(SYS_UNSHARE, 128, 0, 0);

    long u = nsi(SYS_UNSHARE, 1, 0, 0);
    if (u != 0)
        fail("unshare ", u);
    long i1 = kid();
    if (i1 == 0)
        one(w);
    until(w, I_RDY, 1);
    int alive3 = moves(w, C_H);
    int out = find(i1, &pi);
    for (long i = 0; i < 500 && nsi(SYS_GETPROCS, i, (long)&pi, 0) == 1; i++)
        if ((long)pi.ppid == i1)
            w[C_GLOB] = pi.pid;
    nsi(SYS_KILL, i1, SIGUSR1, 0);
    until(w, SIG_N, 1);
    w[N10_OUT] = w[SIG_PID];
    w[GO] = 1;

    long ri = reap(i1, &st);
    int gone = 0;
    for (int k = 0; k < 10 && !gone; k++)
        gone = !moves(w, C_A) && !moves(w, C_B);
    int alive7 = moves(w, C_H);
    long ca = nsi(SYS_READ_AUDIT, (long)b, 1, 0), cl = nsi(SYS_DMESG, (long)b, sizeof b, 0);

    SAY({ "PRADYOS_NS_N1 one=", w[N1_ONE] }, { " two=", w[N1_TWO] }, { " thr=", w[N1_THR] },
        { " fork=", w[N1_FORK] }, { " tid=", w[N1_TID] });
    SAY({ "PRADYOS_NS_N2 n=", w[N2_N] }, { " sum=", w[N2_SUM] }, { " out=", out });
    SAY({ "PRADYOS_NS_N3 r=", w[N3_R] }, { " alive=", alive3 });
    SAY({ "PRADYOS_NS_N4 glob=", w[N4_GLOB] }, { " num=", w[N4_NUM] });
    SAY({ "PRADYOS_NS_N5 t=", w[N5_T] }, { " pid=", w[N5_P] }, { " t2=", w[N5_T2] },
        { " pid2=", w[N5_P2] });
    SAY({ "PRADYOS_NS_N6 ppid=", w[N6_PP] });
    SAY({ "PRADYOS_NS_N7 end=", ri == i1 }, { " gone=", gone }, { " alive=", alive7 });
    SAY({ "PRADYOS_NS_N8 in=", w[N8_IN] }, { " uid=", w[N8_UID] }, { " flag=", bad });
    SAY({ "PRADYOS_NS_N9 aud=", w[N9_AUD] }, { " log=", w[N9_LOG] }, { " ctl=", ca >= 0 && cl > 0 });
    SAY({ "PRADYOS_NS_N10 out=", w[N10_OUT] }, { " in=", w[N10_IN] });
    nsi(SYS_KILL, h, SIGKILL, 0);
    reap(h, &st);
    SAY({ "PRADYOS_NS_DONE", NONE });
    quit(0);
}
