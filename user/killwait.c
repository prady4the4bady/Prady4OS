/* user/killwait.c -- DDR-1269: SIGKILL ends a thread that waits in the kernel.
 *
 * Arms W, G, F, R run without an argument; "S" and "D" are processes of their
 * own, because only the program the kernel started may use the network, so the
 * one that is killed has to be the program itself and its child reports.
 * "Ended" means within 2 s of the kill. Every wait that is tested lasts at
 * least 5 s when nobody is killed.
 */
#include "uline.h"

#define SYS_GETPID        2
#define SYS_YIELD         3
#define SYS_EXIT          4
#define SYS_WRITE         6
#define SYS_MMAP         12
#define SYS_FORK         15
#define SYS_WAIT4        16
#define SYS_KILL         23
#define SYS_SOCK_CONNECT 39
#define SYS_SOCK_READ    41
#define SYS_CHECKPOINT   84
#define SYS_RESUME       85
#define SYS_DNS_RESOLVE 103
#define SYS_THREAD_CREATE 110
#define SYS_CLOCK_GETTIME 120
#define SYS_NANOSLEEP   121

#define SIGKILL   9
#define SIGCHLD  17
#define WNOHANG   1
#define LIMIT_MS 2000
#define NOBODY   0x0A00024Dl      /* 10.0.2.77: no machine has this address */

/* No writable globals in a probe: what the processes share is a page at a fixed place. */
struct shared { volatile long in, kid, count, tries; };
#define SH ((struct shared *)0x8E00000000ul)

static long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static long nsi(long n, long a1, long a2, long a3) { return nsi6(n, a1, a2, a3, 0, 0, 0); }

static void put(uline *u) { nsi(SYS_WRITE, 1, (long)u->b, u->n); }
static void nap(long ms) {
    long ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    nsi(SYS_NANOSLEEP, (long)ts, 0, 0);
}
static long now_ms(void) {
    long ts[2] = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)ts, 0);
    return ts[0] * 1000 + ts[1] / 1000000;
}
static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

/* Wait until the other side is in its call, and then a little longer. */
static void wait_in(void) {
    for (int i = 0; i < 1000 && !SH->in; i++)
        nap(10);
    nap(200);
}

/* Reap `pid` within the limit: 1 and its status, or 0. */
static int ended(long pid, int *st, long *ms) {
    long t = now_ms();
    for (;;) {
        long r = nsi(SYS_WAIT4, pid, (long)st, WNOHANG);
        *ms = now_ms() - t;
        if (r == pid)
            return 1;
        if (*ms > LIMIT_MS)
            return 0;
        nap(10);
    }
}

static long sleeper(void) {
    long k = nsi(SYS_FORK, 0, 0, 0);
    if (k == 0) {
        nap(60000);
        quit(0);
    }
    return k;
}

__attribute__((noreturn, force_align_arg_pointer)) static void waits(void) {
    SH->in = 1;
    nsi(SYS_WAIT4, SH->kid, 0, 0);
    nsi(SYS_WAIT4, SH->kid, 0, 0);          /* G: a wake-up without the kill is no end */
    quit(0);
    for (;;) { }
}

static void arm_w(void) {
    uline u;
    int st = -99;
    long ms = 0;
    SH->in = SH->kid = 0;
    long a = nsi(SYS_FORK, 0, 0, 0);
    if (a == 0) {
        SH->kid = sleeper();
        waits();
    }
    wait_in();
    nsi(SYS_KILL, a, SIGKILL, 0);
    int e = ended(a, &st, &ms);
    int left = SH->kid > 0 && nsi(SYS_KILL, SH->kid, SIGKILL, 0) == 0;
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_KILLWAIT W ended="); ul_d(&u, e);
    ul_s(&u, " code="); ul_d(&u, st);        /* 0: it left by itself, before the kill */
    ul_s(&u, " left="); ul_d(&u, left);
    ul_s(&u, " . ms="); ul_d(&u, ms); ul_s(&u, "\n");
    put(&u);
}

static void arm_g(void) {
    uline u;
    int st = -1;
    long ms = 0;
    SH->in = SH->kid = 0;
    long a = nsi(SYS_FORK, 0, 0, 0);
    if (a == 0) {
        SH->kid = sleeper();
        long stk = nsi6(SYS_MMAP, 0, 16384, 3, 0x22, -1, 0);
        long tid = nsi6(SYS_THREAD_CREATE, (long)waits, stk + 16384, 0, 0, 0, 0);
        wait_in();
        quit(tid > 0 && SH->in ? 7 : 1);
    }
    wait_in();
    int e = ended(a, &st, &ms);
    if (SH->kid > 0)
        nsi(SYS_KILL, SH->kid, SIGKILL, 0);
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_KILLWAIT G ended="); ul_d(&u, e);
    ul_s(&u, " code="); ul_d(&u, st);
    ul_s(&u, " . ms="); ul_d(&u, ms); ul_s(&u, "\n");
    put(&u);
}

/* A child that counts its system calls. */
static long counter(void) {
    SH->count = 0;
    long a = nsi(SYS_FORK, 0, 0, 0);
    if (a == 0)
        for (;;) {
            SH->count = SH->count + 1;
            nsi(SYS_GETPID, 0, 0, 0);
            nap(1);
        }
    for (int i = 0; i < 1000 && !SH->count; i++)
        nap(10);
    return a;
}

static void arm_fr(int resume) {
    uline u;
    int st = 0;
    long ms = 0;
    long a = counter();
    long rc = nsi(SYS_CHECKPOINT, a, 0, 0);
    nap(200);
    long c = SH->count;
    /* Has no effect on it, but is a signal. One could let it pass only the call
     * that does not count; four take it round its loop twice. */
    for (int i = 0; i < 4; i++) {
        if (resume)
            nsi(SYS_KILL, a, SIGCHLD, 0);
        nap(75);
    }
    int still = rc == 0 && c > 0 && SH->count == c;
    int on = 0;
    if (resume) {
        nsi(SYS_RESUME, a, 0, 0);
        nap(300);
        on = SH->count > c;
    }
    nsi(SYS_KILL, a, SIGKILL, 0);
    int e = ended(a, &st, &ms);
    ul_init(&u);
    ul_s(&u, resume ? "\nPRADYOS_KILLWAIT R still=" : "\nPRADYOS_KILLWAIT F still=");
    ul_d(&u, still);
    if (resume) { ul_s(&u, " on="); ul_d(&u, on); }
    else        { ul_s(&u, " ended="); ul_d(&u, e); }
    ul_s(&u, " . ms="); ul_d(&u, ms); ul_s(&u, "\n");
    put(&u);
}

/* S and D: the child kills its parent and watches it go. A dead process is not
 * found any more, so the kill is refused. */
static void arm_net(char arm) {
    uline u;
    SH->in = 0;
    long me = nsi(SYS_GETPID, 0, 0, 0);
    if (nsi(SYS_FORK, 0, 0, 0) == 0) {
        int gone = 0;
        for (int i = 0; i < 6000 && SH->in < 20; i++) {     /* 200 ms in one call */
            nap(10);
            SH->in = SH->in ? SH->in + 1 : 0;
        }
        long t = now_ms(), ms = 0, was = SH->in >= 20;
        nsi(SYS_KILL, me, SIGKILL, 0);
        while (!gone && ms <= LIMIT_MS) {
            nap(10);
            gone = nsi(SYS_KILL, me, SIGCHLD, 0) < 0;
            ms = now_ms() - t;
        }
        ul_init(&u);
        ul_s(&u, "\nPRADYOS_KILLWAIT "); ul_c(&u, arm);
        ul_s(&u, " in="); ul_d(&u, was);
        ul_s(&u, " ended="); ul_d(&u, gone);
        ul_s(&u, " . ms="); ul_d(&u, ms);
        ul_s(&u, " tries="); ul_d(&u, SH->tries); ul_s(&u, "\n");
        put(&u);
        quit(0);
    }
    for (;;) {                                /* the network may not be up yet */
        unsigned int ip = 0;
        long r;
        char b[64];
        SH->tries = SH->tries + 1;
        if (arm == 'S') {
            long h = nsi(SYS_SOCK_CONNECT, NOBODY, 9, 0);
            if (h >= 0) {
                SH->in = 1;
                r = nsi6(SYS_SOCK_READ, h, (long)b, sizeof b, 60000, 0, 0);
                (void)r;
            }
        } else {
            SH->in = 1;
            r = nsi(SYS_DNS_RESOLVE, (long)"nobody.test", (long)&ip, NOBODY);
            (void)r;
        }
        SH->in = 0;
        nap(100);
    }
}

__asm__(".globl _start\n_start:\n mov %rsp,%rdi\n and $-16,%rsp\n call xmain\n ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void xmain(long *sp) {
    const char *arg = sp[0] > 1 ? (const char *)sp[2] : "";
    if (nsi6(SYS_MMAP, (long)SH, 4096, 3, 0x21 | 0x10, -1, 0) != (long)SH) {
        uline u;
        ul_init(&u);
        ul_s(&u, "\nPRADYOS_KILLWAIT no shared page\n");
        put(&u);
        quit(1);
    }
    if (arg[0] == 'S' || arg[0] == 'D')
        arm_net(arg[0]);
    arm_w();
    arm_g();
    arm_fr(0);
    arm_fr(1);
    quit(0);
    for (;;) { }
}
