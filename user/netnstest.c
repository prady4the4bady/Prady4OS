/* user/netnstest.c -- DDR-1225 P4a (C3.2): the network namespace, gate
 * smoke-netns. Started twice, with CAP_NET both times: an ordinary process
 * (uid 0) runs W0 to W5, a sovereign one runs W6. Every destination is the
 * machine itself: the kernel's echo server, and two ports where nothing
 * listens. The image is one read-only segment, so every buffer is on the
 * stack; children answer through a shared page. */
#include "pradyos.h"

#define NS_NET  4
#define WNOHANG 1
#define NONE (-999999)

#define SELF 0x7F000001L        /* 127.0.0.1 */
#define ECHO 8007               /* on the machine's list */
#define DEAD 8008               /* not on it */

#define nsi pradyos_syscall

enum { W2_ADD, W4_USER };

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
static void say(const char *t1, long v1, const char *t2, long v2, const char *t3, long v3) {
    const char *t[3] = { t1, t2, t3 };
    long v[3] = { v1, v2, v3 };
    char buf[160];
    long n = 0;
    for (int k = 0; k < 3 && t[k]; k++) {
        for (const char *p = t[k]; *p && n < 120; p++)
            buf[n++] = *p;
        if (v[k] == NONE)
            continue;
        unsigned long u = v[k] < 0 ? 0UL - (unsigned long)v[k] : (unsigned long)v[k];
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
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
    say("NETNSTEST FAIL: ", NONE, why, v, 0, 0);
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
    for (int i = 0; i < 2000; i++) {
        if (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) != -11)
            return;
        nap(10);
    }
    fail("wait ", pid);
}

/* 1 when the echo server answers; an error when the connection is refused;
 * 0 when it is allowed and nothing comes back. The handshake ends on a later
 * tick, so the first writes may find the connection not open yet. */
static long echo(void) {
    long h = nsi(SYS_SOCK_CONNECT, SELF, ECHO, 0);
    if (h < 0)
        return h;
    char b[4] = { 'p', 'i', 'n', 'g' };
    long n = -1;
    for (int i = 0; i < 200 && n != 4; i++) {
        n = nsi(SYS_SOCK_WRITE, h, (long)b, 4);
        if (n != 4)
            nap(10);
    }
    b[0] = b[1] = b[2] = b[3] = 0;
    if (n == 4)
        n = nsi6(SYS_SOCK_READ, h, (long)b, 4, 2000, 0, 0);
    nsi(SYS_SOCK_CLOSE, h, 0, 0);
    return n == 4 && b[0] == 'p' && b[1] == 'i' && b[2] == 'n' && b[3] == 'g';
}

/* 1 when a connection to the port may be opened, or the error. */
static long open_to(long port) {
    long h = nsi(SYS_SOCK_CONNECT, SELF, port, 0);
    if (h < 0)
        return h;
    nsi(SYS_SOCK_CLOSE, h, 0, 0);
    return 1;
}

/* -1 when the lookup is refused, 1 when it is allowed: nobody answers it, so
 * an allowed one ends in some other error after at most 5 s. */
static long dns(void) {
    unsigned ip = 0;
    return nsi(SYS_DNS_RESOLVE, (long)"w.test", (long)&ip, SELF) == -1 ? -1 : 1;
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call netns_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void netns_main(void) {
    long other = open_to(DEAD);
    if (other == 1) {            /* only a sovereign process gets past the list */
        long before = echo();
        long r = nsi(SYS_UNSHARE, NS_NET, 0, 0);
        say("PRADYOS_NETNS_W6 before=", before, " r=", r, " after=", echo());
        say("PRADYOS_NETNS_DONE", NONE, 0, 0, 0, 0);
        quit(0);
    }

    long m = nsi6(SYS_MMAP, 0, 4096, 3, 0x21, -1, 0);     /* shared, anonymous */
    if (m < 0 && m > -4096)
        fail("mmap ", m);
    volatile long *w = (volatile long *)m;

    say("PRADYOS_NETNS_W0 echo=", echo(), " dns=", dns(), " other=", other);
    long out = nsi(SYS_NET_ALLOW, SELF, DEAD + 1, 0);

    long r = nsi(SYS_UNSHARE, NS_NET, 0, 0);
    say("PRADYOS_NETNS_W1 r=", r, " echo=", echo(), " dns=", dns());

    /* W2: a child's rule is the namespace's rule. */
    long c = kid();
    if (c == 0) {
        w[W2_ADD] = nsi(SYS_NET_ALLOW, SELF, ECHO, 0);
        quit(0);
    }
    reap(c);
    say("PRADYOS_NETNS_W2 add=", w[W2_ADD], " echo=", echo(), 0, 0);

    /* W3: the machine's list still decides. */
    r = nsi(SYS_NET_ALLOW, SELF, DEAD, 0);
    say("PRADYOS_NETNS_W3 add=", r, " other=", open_to(DEAD), 0, 0);

    r = nsi(SYS_UNSHARE, NS_NET, 0, 0);
    c = kid();
    if (c == 0) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        w[W4_USER] = nsi(SYS_NET_ALLOW, SELF, DEAD + 2, 0);
        quit(0);
    }
    reap(c);
    say("PRADYOS_NETNS_W4 again=", r, " user=", w[W4_USER], 0, 0);
    say("PRADYOS_NETNS_W5 out=", out, 0, 0, 0, 0);
    quit(0);
}
