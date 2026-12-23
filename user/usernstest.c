/* user/usernstest.c -- DDR-1225 P4b (C3.2): user ids, gate smoke-userns. P (this
 * process, uid 0, sovereign, rooted on the SFS disk) prepares the files and the
 * two processes outside. C, its child, takes the range 100000 to 100999 and
 * does the rest. Answers travel in a shared page and P prints every line. The
 * image is one read-only segment, so every buffer is on the stack. */
#include "pradyos.h"

#define O_RDONLY 0x0
#define O_RDWR   0x2
#define O_CREAT  0x40
#define WNOHANG  1
#define SIGKILL  9
#define NS_HOST  2
#define KEEP     0xFFFFFFFFL
#define NONE     (-999999)

#define BASE     100000L
#define COUNT    1000L

#define nsi pradyos_syscall

enum { READY, GO, U0_UID, U0_TOP, U1_R, U1_IDS, U1_GRP, U1_AGAIN, U2_PRIV, U2_PUB, U2_UID,
       U3_IN, U3_GIN, U4_RD, U4_MODE, U4_OWN, U4_FAR, U5_MODE, U5_OWN, U6_INH, U6_FAR, U6_SET,
       U6_BACK, U7_N, U7_WAS, U8_IN, U8_HALF, U8_OUT };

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
    say("USERNSTEST FAIL: ", NONE, why, v, 0, 0, 0, 0);
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static long kid(void) {
    long p = nsi(SYS_FORK, 0, 0, 0);
    if (p < 0)
        fail("fork ", p);
    return p;
}

static void reap(long pid) {
    int st = 0;
    for (int i = 0; i < 1500; i++) {
        if (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) != -11)
            return;
        nap(10);
    }
    fail("wait ", pid);
}

/* Waits up to 10 s for *p to reach n. */
static void until(volatile long *p, long n) {
    for (int i = 0; i < 1000 && *p < n; i++)
        nap(10);
    if (*p < n)
        fail("not ready ", *p);
}

/* A child that takes these user ids (KEEP: stays as it is), says so and then
 * only waits to be killed. */
static long sleeper(volatile long *w, long r, long e, long s) {
    long had = w[READY];
    long p = kid();
    if (p == 0) {
        if (nsi(SYS_SETRESUID, r, e, s) != 0)
            fail("sleeper ids ", r);
        w[READY] = had + 1;
        for (;;)
            nap(1000);
    }
    until(&w[READY], had + 1);
    return p;
}

/* A new file with this mode and owner. */
static void make(const char *path, long mode, long id) {
    long fd = nsi(SYS_OPEN, (long)path, O_CREAT | O_RDWR, mode);
    if (fd < 0)
        fail("create ", fd);
    if (id && nsi(SYS_FCHOWN, fd, id, id) != 0)
        fail("chown ", id);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* fstat's owner and group (offsets 28 and 32). */
static void owner(long fd, long *uid, long *gid) {
    long st[18];
    for (int i = 0; i < 18; i++)
        st[i] = -1;
    long r = nsi(SYS_FSTAT, fd, (long)st, 0);
    if (r != 0)
        fail("fstat ", r);
    const unsigned *w = (const unsigned *)st;
    *uid = (long)w[7];
    *gid = (long)w[8];
}

/* The six ids as the caller sees them, or-ed together, or one of them. */
static long ids(int which) {
    unsigned id[6] = { 1, 1, 1, 1, 1, 1 };
    if (nsi(SYS_GETRESID, (long)id, 0, 0) != 0)
        fail("getresid ", which);
    if (which >= 0)
        return (long)id[which];
    return (long)(id[0] | id[1] | id[2] | id[3] | id[4] | id[5]);
}

/* How many of six calls that need the real uid 0 are refused. The caller has
 * its own hostname by then if the fourth is not, so the sixth stays in here. */
static long refused(void) {
    char b[64];
    long n = 0;
    n += nsi(SYS_DMESG, (long)b, 16, 0) == -1;
    n += nsi(SYS_INPUT_POLL, (long)b, 1, 0) == -1;
    n += nsi(SYS_FB_FLUSH, 0, 0, 0) == -1;
    n += nsi(SYS_UNSHARE, NS_HOST, 0, 0) == -1;
    n += nsi(SYS_HOSTNAME, (long)"inside", 6, 1) == -1;
    n += nsi(SYS_MOUNTNS, (long)"/", 0, 0) == -1;
    return n;
}

/* C: takes the range, then U1 to U8. `half` and `out` are the two outside. */
__attribute__((noreturn)) static void inside(volatile long *w, long half, long out) {
    unsigned seven = 7;
    if (nsi(SYS_SETGROUPS, 1, (long)&seven, 0) != 0)
        fail("setgroups ", 7);
    w[U1_R] = nsi(SYS_USERMAP, BASE, COUNT, 0);
    w[U1_IDS] = ids(-1);
    w[U1_GRP] = nsi(SYS_GETGROUPS, 0, 0, 0);
    w[U1_AGAIN] = nsi(SYS_USERMAP, 2 * BASE, 10, 0);

    long u, g;
    long fd = nsi(SYS_OPEN, (long)"/unsd/priv", O_RDONLY, 0);
    w[U2_PRIV] = fd < 0 ? fd : 1;
    long pub = nsi(SYS_OPEN, (long)"/unsd/pub", O_RDONLY, 0);
    w[U2_PUB] = pub < 0 ? pub : 1;
    if (pub >= 0) {
        owner(pub, &u, &g);
        w[U2_UID] = u;
        w[U5_MODE] = nsi(SYS_FCHMOD, pub, 0666, 0);
        w[U5_OWN] = nsi(SYS_FCHOWN, pub, 5, 5);
    }

    fd = nsi(SYS_OPEN, (long)"/unsd/new", O_CREAT | O_RDWR, 0600);
    if (fd < 0)
        fail("new ", fd);
    owner(fd, &u, &g);
    w[U3_IN] = u;
    w[U3_GIN] = g;

    fd = nsi(SYS_OPEN, (long)"/unsd/in7", O_RDWR, 0);
    w[U4_RD] = fd < 0 ? fd : 1;
    if (fd >= 0) {
        w[U4_MODE] = nsi(SYS_FCHMOD, fd, 0640, 0);
        nsi(SYS_FCHOWN, fd, 9, KEEP);
        owner(fd, &u, &g);
        w[U4_OWN] = u;
        w[U4_FAR] = nsi(SYS_FCHOWN, fd, COUNT, KEEP);
    }

    long c = kid();
    if (c == 0) {
        w[U6_INH] = ids(1);
        w[U6_FAR] = nsi(SYS_SETRESUID, COUNT, COUNT, COUNT);
        long r = nsi(SYS_SETRESUID, 5, 5, 5);
        w[U6_SET] = r ? r : ids(1);
        w[U6_BACK] = nsi(SYS_SETRESUID, 0, 0, 0);
        quit(0);
    }
    reap(c);

    w[U7_N] = refused();

    long in = sleeper(w, 5, 5, 5);
    w[U8_IN] = nsi(SYS_KILL, in, SIGKILL, 0);
    if (w[U8_IN] == 0)
        reap(in);
    w[U8_HALF] = nsi(SYS_KILL, half, SIGKILL, 0);
    w[U8_OUT] = nsi(SYS_KILL, out, SIGKILL, 0);
    quit(0);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call userns_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void userns_main(void) {
    long m = nsi6(SYS_MMAP, 0, 4096, 3, 0x21, -1, 0);     /* shared, anonymous */
    if (m < 0 && m > -4096)
        fail("mmap ", m);
    volatile long *w = (volatile long *)m;
    for (int i = U0_UID; i <= U8_OUT; i++)
        w[i] = -99;                      /* never answered */

    nsi(SYS_UMASK, 0, 0, 0);
    long r = nsi(SYS_MKDIR, (long)"/unsd", 0777, 0);
    if (r != 0)
        fail("mkdir ", r);
    make("/unsd/priv", 0600, 0);
    make("/unsd/pub", 0644, 0);
    make("/unsd/in7", 0600, BASE + 7);

    long val = 0;
    val += nsi(SYS_USERMAP, 0, COUNT, 0) == -22;
    val += nsi(SYS_USERMAP, BASE, 0, 0) == -22;
    val += nsi(SYS_USERMAP, BASE, 65535, 0) == -22;
    val += nsi(SYS_USERMAP, KEEP - COUNT + 1, COUNT, 0) == -22;
    long c = kid();
    if (c == 0) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        w[U0_UID] = nsi(SYS_USERMAP, BASE, COUNT, 0);
        quit(0);
    }
    reap(c);
    c = kid();
    if (c == 0) {
        w[U0_TOP] = nsi(SYS_USERMAP, KEEP - COUNT, COUNT, 0);
        quit(0);
    }
    reap(c);
    long half = sleeper(w, BASE + 5, 0, 0);
    long out = sleeper(w, KEEP, KEEP, KEEP);
    c = kid();
    if (c == 0) {
        w[U7_WAS] = refused();
        quit(0);
    }
    reap(c);

    c = kid();
    if (c == 0) {
        until(&w[GO], 1);                /* U0's line first: see below */
        inside(w, half, out);
    }
    /* Last, because P is in the range afterwards if this one is not refused. */
    r = nsi(SYS_USERMAP, BASE, COUNT, 0);
    say("PRADYOS_USERNS_U0 val=", val, " uid=", w[U0_UID], " top=", w[U0_TOP], " sov=", r);
    w[GO] = 1;
    reap(c);

    long u = -99, g = -99;
    long fd = nsi(SYS_OPEN, (long)"/unsd/new", O_RDONLY, 0);
    if (fd >= 0)
        owner(fd, &u, &g);
    nsi(SYS_KILL, half, SIGKILL, 0);
    nsi(SYS_KILL, out, SIGKILL, 0);

    say("PRADYOS_USERNS_U1 r=", w[U1_R], " ids=", w[U1_IDS], " grp=", w[U1_GRP],
        " again=", w[U1_AGAIN]);
    say("PRADYOS_USERNS_U2 priv=", w[U2_PRIV], " pub=", w[U2_PUB], " uid=", w[U2_UID], 0, 0);
    say("PRADYOS_USERNS_U3 in=", w[U3_IN], " gin=", w[U3_GIN], " out=", u, " gout=", g);
    say("PRADYOS_USERNS_U4 rd=", w[U4_RD], " mode=", w[U4_MODE], " own=", w[U4_OWN],
        " far=", w[U4_FAR]);
    say("PRADYOS_USERNS_U5 mode=", w[U5_MODE], " own=", w[U5_OWN], 0, 0, 0, 0);
    say("PRADYOS_USERNS_U6 inh=", w[U6_INH], " far=", w[U6_FAR], " set=", w[U6_SET],
        " back=", w[U6_BACK]);
    say("PRADYOS_USERNS_U7 n=", w[U7_N], " was=", w[U7_WAS], 0, 0, 0, 0);
    say("PRADYOS_USERNS_U8 in=", w[U8_IN], " half=", w[U8_HALF], " out=", w[U8_OUT], 0, 0);
    say("PRADYOS_USERNS_DONE", NONE, 0, 0, 0, 0, 0, 0);
    quit(0);
}
