/* user/conwritetest.c -- DDR-1265: a long write to the console gives up the processor.
 *
 * A child writes 4 MiB to the console and notes in shared memory when write() came back.
 *   W1  the parent sleeps 50 ms meanwhile and is awake again first
 *   W2  it kills the child, which ends inside its write(), not when all is printed
 *   W3  a second child, with a handler, gets a signal in its write(), which returns a part
 *   W4  a third one, without a handler, gets SIGTERM and ends as in W2
 *   W5  a handler writes 512 KiB while another signal waits: that write() is not cut short
 * One processor.
 */
#include "uline.h"

#define SYS_GETPID      2
#define SYS_EXIT        4
#define SYS_WRITE       6
#define SYS_MMAP       12
#define SYS_FORK       15
#define SYS_WAIT4      16
#define SYS_KILL       23
#define SYS_SIGRETURN  24
#define SYS_SIGACTION2 109
#define SYS_NANOSLEEP  121

#define SIGKILL  9
#define SIGUSR1 10
#define SIGUSR2 12
#define SIGTERM 15
#define SA_SIGINFO 4ul
#define WNOHANG  1
#define LEN     (4l << 20)
#define PIECE   256

/* No writable globals in a probe: what the two share is a page at a fixed place. */
struct shared { volatile long started, back, n, runs, inside; };
#define SH ((struct shared *)0x8E00000000ul)

struct k_sigaction { unsigned long handler, flags, mask; };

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
    long ts[2] = { 0, ms * 1000000 };
    nsi(SYS_NANOSLEEP, (long)ts, 0, 0);
}

__attribute__((noreturn, force_align_arg_pointer)) static void on_usr1(void) {
    SH->runs++;
    nsi(SYS_SIGRETURN, 0, 0, 0);
    for (;;) { }
}

static void on(int sig, void (*f)(void)) {
    struct k_sigaction sa = { (unsigned long)f, SA_SIGINFO, 0 };
    nsi(SYS_SIGACTION2, sig, (long)&sa, 0);
}

/* A child that writes. Returns when it is about to. */
static long writer(const char *buf, int handler) {
    SH->started = SH->back = SH->n = SH->runs = 0;
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        if (handler)
            on(SIGUSR1, on_usr1);
        SH->started = 1;
        SH->n = nsi(SYS_WRITE, 1, (long)buf, LEN);
        SH->back = 1;
        nsi(SYS_EXIT, 7, 0, 0);
    }
    while (pid > 0 && !SH->started)
        nap(10);
    return pid;
}

static long ended(long pid) {
    int st = 0;
    nsi(SYS_WAIT4, pid, (long)&st, 0);
    return st;
}

/* Signal a child that writes. Is it gone long before all could be printed? */
static void gone(uline *u, const char *arm, long pid, int sig) {
    int st = 0;
    long r = 0;
    nsi(SYS_KILL, pid, sig, 0);
    for (int i = 0; i < 100 && r != pid; i++) {
        nap(10);
        r = nsi(SYS_WAIT4, pid, (long)&st, WNOHANG);
    }
    int soon = r == pid;
    if (!soon)
        st = (int)ended(pid);
    ul_s(u, arm);           ul_d(u, SH->back);
    ul_s(u, " soon=");      ul_d(u, soon);
    ul_s(u, " status=");    ul_d(u, st); ul_s(u, " .\n");
}

__attribute__((noreturn, force_align_arg_pointer)) static void on_hold(void) {
    nsi(SYS_KILL, nsi(SYS_GETPID, 0, 0, 0), SIGUSR2, 0);    /* waits for this handler's end */
    SH->n = nsi(SYS_WRITE, 1, SH->back, LEN / 8);
    SH->inside = SH->runs;
    nsi(SYS_SIGRETURN, 0, 0, 0);
    for (;;) { }
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    uline u;
    nsi6(SYS_MMAP, (long)SH, 4096, 3, 0x21, -1, 0);
    char *buf = (char *)nsi6(SYS_MMAP, 0, LEN, 3, 0x22, -1, 0);
    for (long i = 0; i < LEN; i++)
        buf[i] = i % 64 == 63 ? '\n' : '.';

    long pid = writer(buf, 0);
    nap(50);
    long back = SH->back;
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_CONW_W1 back="); ul_d(&u, back);
    gone(&u, " .\nPRADYOS_CONW_W2 back=", pid, SIGKILL);
    put(&u);

    pid = writer(buf, 1);
    nap(50);
    nsi(SYS_KILL, pid, SIGUSR1, 0);
    long st = ended(pid);
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_CONW_W3 short="); ul_d(&u, SH->n > 0 && SH->n < LEN && SH->n % PIECE == 0);
    ul_s(&u, " runs="); ul_d(&u, SH->runs);
    ul_s(&u, " status="); ul_d(&u, st); ul_s(&u, " .\n");
    put(&u);

    pid = writer(buf, 0);
    nap(50);
    ul_init(&u);
    gone(&u, "\nPRADYOS_CONW_W4 back=", pid, SIGTERM);
    put(&u);

    SH->n = SH->runs = 0;
    SH->inside = -1;
    SH->back = (long)buf;
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        on(SIGUSR2, on_usr1);
        on(SIGUSR1, on_hold);
        nsi(SYS_KILL, nsi(SYS_GETPID, 0, 0, 0), SIGUSR1, 0);
        nap(10);                    /* the held signal comes at the next system call's end */
        nsi(SYS_EXIT, 7, 0, 0);
    }
    st = ended(pid);
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_CONW_W5 whole="); ul_d(&u, SH->n == LEN / 8);
    ul_s(&u, " inside="); ul_d(&u, SH->inside);
    ul_s(&u, " runs="); ul_d(&u, SH->runs);
    ul_s(&u, " status="); ul_d(&u, st); ul_s(&u, " .\n");
    put(&u);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
