/* user/scftest.c -- DDR-1225 P1 (C3.2): the system call filter, gate
 * smoke-scfilter. The parent never filters itself: each arm runs in a child,
 * which reports through a shared page, and the parent prints one line. The
 * image is one read-only segment, so every buffer is on the stack. */
#include "pradyos.h"

#define O_RDWR    0x2
#define O_CREAT   0x40
#define WNOHANG   1
#define IORING_OP_READ  0
#define IORING_OP_WRITE 1
#define NONE (-999999)

#define nsi pradyos_syscall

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

/* Up to four "text value" pairs, then " .", in one write. */
static void say(const char *t0, long v0, const char *t1, long v1,
                const char *t2, long v2, const char *t3, long v3) {
    char buf[200];
    long n = 0;
    const char *ts[4] = { t0, t1, t2, t3 };
    long vs[4] = { v0, v1, v2, v3 };
    for (int k = 0; k < 4 && ts[k]; k++) {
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

__attribute__((noreturn)) static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    say("SCFTEST FAIL: ", NONE, why, v, 0, 0, 0, 0);
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* Allow every call except no (and no2 when it is not negative). */
static long deny(long no, long no2) {
    unsigned long a[3] = { ~0UL, ~0UL, ~0UL };
    a[no >> 6] &= ~(1UL << (no & 63));
    if (no2 >= 0)
        a[no2 >> 6] &= ~(1UL << (no2 & 63));
    return nsi(SYS_SCFILTER, (long)a, 0, 0);
}

static long kid(void) {
    long p = nsi(SYS_FORK, 0, 0, 0);
    if (p < 0)
        fail("fork ", p);
    return p;
}

/* The child's status, or -11 when it has not ended within 10 s. */
static long reap(long pid) {
    int st = -1;
    for (int i = 0; i < 1000; i++) {
        long r = nsi(SYS_WAIT4, pid, (long)&st, WNOHANG);
        if (r == pid)
            return st;
        if (r != -11)
            fail("wait ", r);
        nap(10);
    }
    return -11;
}

static void put_sqe(char *ring, int i, int op, long fd, char *buf, int len) {
    char *s = ring + 32 + 32 * i;         /* sqes[i]: after the 32-byte header */
    for (int k = 0; k < 32; k++) s[k] = 0;
    s[0] = (char)op;
    *(int *)(s + 4)            = (int)fd;
    *(unsigned long *)(s + 8)  = (unsigned long)buf;
    *(unsigned *)(s + 16)      = (unsigned)len;
    *(unsigned long *)(s + 24) = (unsigned long)(i + 1);
}

static int cqe_res(char *ring, int i) {
    return *(int *)(ring + 32 + 32 * 8 + 16 * i + 8);  /* cqes[i].res */
}

/* F5: runs before the filter is set (word 1 says it is), then calls. */
__attribute__((noreturn, force_align_arg_pointer))
static void thr(long arg) {
    volatile long *w = (volatile long *)arg;
    w[0] = nsi(SYS_GETPID, 0, 0, 0);
    for (int i = 0; i < 500 && w[1] == 0; i++)
        nap(10);
    w[2] = nsi(SYS_GETPID, 0, 0, 0);
    w[3] = 1;
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

/* F6: EXECTEST with its output on a pipe; the bytes that arrived. */
static long exec_run(int filtered, long *st) {
    int p[2];
    char b[64];
    if (nsi(SYS_PIPE, (long)p, 0, 0) != 0)
        fail("pipe ", 6);
    long pid = kid();
    if (pid == 0) {
        nsi(SYS_DUP2, p[1], 1, 0);
        nsi(SYS_CLOSE, p[0], 0, 0);
        nsi(SYS_CLOSE, p[1], 0, 0);
        if (filtered)
            deny(SYS_WRITE, -1);
        nsi(SYS_EXECVE, (long)"/EXECTEST.ELF", 0, 0);
        quit(99);
    }
    nsi(SYS_CLOSE, p[1], 0, 0);
    *st = reap(pid);
    long n = nsi(SYS_READ, p[0], (long)b, sizeof b);
    nsi(SYS_CLOSE, p[0], 0, 0);
    return n;
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call scf_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void scf_main(void) {
    long m = nsi6(SYS_MMAP, 0, 4096, 3, 0x21, -1, 0);     /* shared, anonymous */
    if (m < 0 && m > -4096)
        fail("mmap ", m);
    volatile long *w = (volatile long *)m;

    /* F0: the call works, and so does a call left in. F1: a call left out is
     * refused and does nothing. */
    long fd = nsi(SYS_OPEN, (long)"/SCF.TXT", O_RDWR | O_CREAT, 0644);
    if (fd < 0)
        fail("create ", fd);
    nsi(SYS_CLOSE, fd, 0, 0);
    long pid = kid();
    if (pid == 0) {
        w[0] = deny(SYS_UNLINK, -1);
        w[1] = nsi(SYS_GETPID, 0, 0, 0) > 0;
        w[2] = nsi(SYS_UNLINK, (long)"/SCF.TXT", 0, 0);
        quit(0);
    }
    long st = reap(pid);
    fd = nsi(SYS_OPEN, (long)"/SCF.TXT", O_RDWR, 0);
    say("PRADYOS_SCF_F0 r=", w[0], " ok=", w[1], " st=", st, 0, 0);
    say("PRADYOS_SCF_F1 r=", w[2], " kept=", fd >= 0, 0, 0, 0, 0);
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);

    /* F2: allowing everything afterwards gives nothing back. */
    pid = kid();
    if (pid == 0) {
        unsigned long all[3] = { ~0UL, ~0UL, ~0UL };
        deny(SYS_GETPID, -1);
        w[0] = nsi(SYS_SCFILTER, (long)all, 0, 0);
        w[1] = nsi(SYS_GETPID, 0, 0, 0);
        quit(0);
    }
    reap(pid);
    say("PRADYOS_SCF_F2 again=", w[0], " r=", w[1], 0, 0, 0, 0);

    /* F3: the ring. The write is refused, the read beside it is not. */
    int in[2], out[2];
    if (nsi(SYS_PIPE, (long)in, 0, 0) != 0 || nsi(SYS_PIPE, (long)out, 0, 0) != 0)
        fail("pipe ", 3);
    nsi(SYS_WRITE, in[1], (long)"ring", 4);
    pid = kid();
    if (pid == 0) {
        char wb[4] = { 'b', 'a', 'd', '!' }, rb[8];
        nsi(SYS_CLOSE, out[0], 0, 0);
        long rv = nsi(SYS_IO_URING_SETUP, 8, 0, 0);
        w[0] = w[1] = w[2] = -98;
        if (rv > 0) {
            char *ring = (char *)rv;
            deny(SYS_WRITE, -1);
            put_sqe(ring, 0, IORING_OP_WRITE, out[1], wb, 4);
            put_sqe(ring, 1, IORING_OP_READ, in[0], rb, 4);
            w[0] = nsi(SYS_IO_URING_ENTER, rv, 2, 0);
            w[1] = cqe_res(ring, 0);
            w[2] = cqe_res(ring, 1);
        }
        quit(0);
    }
    nsi(SYS_CLOSE, out[1], 0, 0);
    reap(pid);
    char b[8];
    long n = nsi(SYS_READ, out[0], (long)b, sizeof b);
    say("PRADYOS_SCF_F3 n=", w[0], " wr=", w[1], " rd=", w[2], " pipe=", n);

    /* F4: a forked child keeps it. */
    pid = kid();
    if (pid == 0) {
        deny(SYS_GETPID, -1);
        long c = nsi(SYS_FORK, 0, 0, 0);
        if (c == 0) {
            w[0] = nsi(SYS_GETPID, 0, 0, 0);
            quit(0);
        }
        reap(c);
        quit(0);
    }
    reap(pid);
    say("PRADYOS_SCF_F4 r=", w[0], 0, 0, 0, 0, 0, 0);

    /* F5: a thread that was already running is held to it. */
    pid = kid();
    if (pid == 0) {
        for (int i = 0; i < 4; i++)
            w[i] = 0;
        long stk = nsi6(SYS_MMAP, 0, 4 * 4096, 3, 0x22, -1, 0);
        long tid = nsi6(SYS_THREAD_CREATE, (long)thr, stk + 4 * 4096, (long)w, 0, 0, 0);
        if (tid < 0)
            quit(1);
        for (int i = 0; i < 500 && w[0] == 0; i++)
            nap(10);
        deny(SYS_GETPID, -1);
        w[1] = 1;
        for (int i = 0; i < 500 && w[3] == 0; i++)
            nap(10);
        quit(0);
    }
    st = reap(pid);
    say("PRADYOS_SCF_F5 before=", w[0] > 0, " after=", w[2], " st=", st, 0, 0);

    /* F6: execve keeps it. The unfiltered run shows the pipe would fill. */
    long s1, s2;
    long c1 = exec_run(0, &s1);
    long c2 = exec_run(1, &s2);
    say("PRADYOS_SCF_F6 ctl=", c1 > 0, " n=", c2, " st=", s2, 0, 0);

    /* F7: with nothing allowed a process can still end. */
    pid = kid();
    if (pid == 0) {
        unsigned long none[3] = { 0, 0, 0 };
        nsi(SYS_SCFILTER, (long)none, 0, 0);
        quit(7);
    }
    say("PRADYOS_SCF_F7 st=", reap(pid), 0, 0, 0, 0, 0, 0);

    say("PRADYOS_SCF_DONE", NONE, 0, 0, 0, 0, 0, 0);
    quit(0);
}
