/* user/mnttest.c -- DDR-1225 P3 (C3.2): the mount namespace, gate smoke-mountns.
 * This process (P, uid 0, sovereign so that /fat and /sfs route) narrows its own
 * view step by step. K, a child from before, keeps the whole tree. Results
 * travel in a shared page; P prints every line. The image is one read-only
 * segment, so every buffer is on the stack. */
#include "pradyos.h"

#define O_RDWR  0x2
#define O_CREAT 0x40
#define O_TRUNC 0x200
#define WNOHANG 1
#define HIDE_FAT 1
#define NONE (-999999)

#define nsi pradyos_syscall

enum { K_GO, K_OPEN, V1_N, V2_R, V8_IN, V8_OUT, T_GO, T_END, V9_R, V9_S, V9_UP, V10_RM, V10_MV };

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
static void say(const char *t1, long v1, const char *t2, long v2, const char *t3, long v3,
                const char *t4, long v4) {
    const char *t[4] = { t1, t2, t3, t4 };
    long v[4] = { v1, v2, v3, v4 };
    char buf[190];
    long n = 0;
    for (int k = 0; k < 4 && t[k]; k++) {
        for (const char *p = t[k]; *p && n < 150; p++)
            buf[n++] = *p;
        if (v[k] == NONE)
            continue;
        unsigned long u = v[k] < 0 ? 0UL - (unsigned long)v[k] : (unsigned long)v[k];
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u && n + nd < 170);
        if (v[k] < 0)
            buf[n++] = '-';
        while (nd)
            buf[n++] = d[--nd];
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
    say("MNTTEST FAIL: ", NONE, why, v, 0, 0, 0, 0);
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* Waits up to 20 s for w[i] to become 1. */
static void until(volatile long *w, int i) {
    for (int k = 0; k < 2000 && w[i] != 1; k++)
        nap(10);
}

static long kid(void) {
    long p = nsi(SYS_FORK, 0, 0, 0);
    if (p < 0)
        fail("fork ", p);
    return p;
}

static void reap(long pid) {
    int st = 0;
    for (int i = 0; i < 2000; i++) {
        if (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) != -11)
            return;
        nap(10);
    }
    fail("wait ", pid);
}

/* 1 when p opens for reading. */
static long opens(const char *p) {
    long fd = nsi(SYS_OPEN, (long)p, 0, 0);
    if (fd < 0)
        return 0;
    nsi(SYS_CLOSE, fd, 0, 0);
    return 1;
}

/* 1 when the four bytes at the start of descriptor fd are s. */
static long holds(long fd, const char *s) {
    char b[4] = { 0, 0, 0, 0 };
    nsi(SYS_LSEEK, fd, 0, 0);
    return nsi(SYS_READ, fd, (long)b, 4) == 4 && b[0] == s[0] && b[1] == s[1] &&
           b[2] == s[2] && b[3] == s[3];
}

static long text(const char *p, const char *s) {
    long fd = nsi(SYS_OPEN, (long)p, 0, 0);
    if (fd < 0)
        return 0;
    long r = holds(fd, s);
    nsi(SYS_CLOSE, fd, 0, 0);
    return r;
}

/* p, created or emptied, holding the four bytes at s. SFS makes the missing
 * directories. 1 on success. */
static long put(const char *p, const char *s) {
    long fd = nsi(SYS_OPEN, (long)p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return 0;
    long n = nsi(SYS_WRITE, fd, (long)s, 4);
    nsi(SYS_CLOSE, fd, 0, 0);
    return n == 4;
}

/* How many names "/" lists. */
static long list(void) {
    char nm[256];
    long n = 0;
    while (n < 50 && nsi(SYS_GETDENTS, (long)"/", n, (long)nm) > 0)
        n++;
    return n;
}

static long view(const char *root, long hide) {
    return nsi(SYS_MOUNTNS, (long)root, hide, 0);
}

/* V9: a thread from before its process's root moved. */
__attribute__((noreturn, force_align_arg_pointer))
static void thr(long arg) {
    volatile long *w = (volatile long *)arg;
    until(w, T_GO);
    w[V9_S] = text("/s.txt", "sub.");
    w[V9_UP] = opens("/../in.txt");
    w[T_END] = 1;
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call mnt_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void mnt_main(void) {
    long m = nsi6(SYS_MMAP, 0, 4096, 3, 0x21, -1, 0);     /* shared, anonymous */
    if (m < 0 && m > -4096)
        fail("mmap ", m);
    volatile long *w = (volatile long *)m;

    long made = put("/sfs/mns/out.txt", "out.") + put("/sfs/mns/box/in.txt", "in..") +
                put("/sfs/mns/box/sub/s.txt", "sub.") + put("/sfs/mns/box/void/t", "t...");
    if (made != 4)
        fail("files ", made);
    nsi(SYS_UNLINK, (long)"/sfs/mns/box/void/t", 0, 0);
    long old = nsi(SYS_OPEN, (long)"/sfs/mns/out.txt", 0, 0);

    long n = opens("/fat/HELLO.TXT") + opens("/sfs/mns/out.txt") +
             opens("/sfs/../fat/HELLO.TXT") + opens("/ARGTEST.ELF");
    say("PRADYOS_MNT_V0 n=", n, 0, 0, 0, 0, 0, 0);

    long k = kid();
    if (k == 0) {
        until(w, K_GO);
        w[K_OPEN] = opens("/HELLO.TXT");
        quit(0);
    }

    /* V1, V2: what is refused, in a child so that a wrong yes stays there. */
    long c = kid();
    if (c == 0) {
        long bad = 0;
        bad += view("/", 16) == -22;
        bad += nsi(SYS_MOUNTNS, (long)"/", 0, 1) == -22;
        bad += view("/NODIR", 0) == -2;
        bad += view("/HELLO.TXT", 0) == -20;
        bad += nsi(SYS_MOUNTNS, 16, 0, 0) == -14;
        w[V1_N] = bad;
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        w[V2_R] = view("/", 0);
        quit(0);
    }
    reap(c);
    say("PRADYOS_MNT_V1 n=", w[V1_N], 0, 0, 0, 0, 0, 0);
    say("PRADYOS_MNT_V2 r=", w[V2_R], 0, 0, 0, 0, 0, 0);

    long r = view("/", HIDE_FAT);
    long gone = !opens("/fat/HELLO.TXT") + !opens("//fat//HELLO.TXT") +
                !opens("/sfs/../fat/HELLO.TXT") + !opens("/./fat/HELLO.TXT");
    say("PRADYOS_MNT_V3 r=", r, " gone=", gone,
        " left=", opens("/sfs/mns/out.txt") + opens("/HELLO.TXT"), 0, 0);

    r = view("/", 0);
    say("PRADYOS_MNT_V4 r=", r, " gone=", !opens("/fat/HELLO.TXT"), 0, 0, 0, 0);

    r = view("/sfs", 0);
    say("PRADYOS_MNT_V5 r=", r, " out=", text("/mns/out.txt", "out."),
        " gone=", !opens("/sfs/mns/out.txt") + !opens("/HELLO.TXT"), 0, 0);

    r = view("/mns/box", 0);
    long in = text("/in.txt", "in..");
    long ls = list();
    gone = !opens("/mns/out.txt") + (nsi(SYS_EXECVE, (long)"/ARGTEST.ELF", 0, 0) < 0);
    say("PRADYOS_MNT_V6 r=", r, " in=", in, " list=", ls, " gone=", gone);

    gone = !opens("/../out.txt") + !opens("/sub/../../out.txt") +
           !opens("/../../mns/out.txt") + !opens("../out.txt");
    put("/../out.txt", "bad.");
    say("PRADYOS_MNT_V7 gone=", gone, " keep=", holds(old, "out."), 0, 0, 0, 0);

    c = kid();
    if (c == 0) {
        w[V8_IN] = text("/in.txt", "in..");
        w[V8_OUT] = opens("/HELLO.TXT");
        quit(0);
    }
    reap(c);
    say("PRADYOS_MNT_V8 in=", w[V8_IN], " out=", w[V8_OUT], 0, 0, 0, 0);

    c = kid();
    if (c == 0) {
        long stk = nsi6(SYS_MMAP, 0, 4 * 4096, 3, 0x22, -1, 0);
        nsi6(SYS_THREAD_CREATE, (long)thr, stk + 4 * 4096, (long)w, 0, 0, 0);
        w[V9_R] = view("/sub", 0);
        w[T_GO] = 1;
        until(w, T_END);
        quit(0);
    }
    reap(c);
    say("PRADYOS_MNT_V9 r=", w[V9_R], " s=", w[V9_S], " up=", w[V9_UP],
        " keep=", text("/in.txt", "in.."));

    c = kid();
    if (c == 0) {
        view("/void", 0);
        w[V10_RM] = nsi(SYS_UNLINK, (long)"/", 0, 0);
        w[V10_MV] = nsi(SYS_RENAME, (long)"/", (long)"/x", 0);
        quit(0);
    }
    reap(c);
    say("PRADYOS_MNT_V10 rm=", w[V10_RM], " mv=", w[V10_MV],
        " there=", list() == ls + 1, 0, 0);                  /* V7 made one */

    w[K_GO] = 1;
    reap(k);
    say("PRADYOS_MNT_V11 other=", w[K_OPEN], 0, 0, 0, 0, 0, 0);
    say("PRADYOS_MNT_DONE", NONE, 0, 0, 0, 0, 0, 0);
    quit(0);
}
