/* user/setnametest.c — SYS_SETNAME self-rename probe (DDR-756).
 *
 * Self-contained round-trip: rename self to "KILROY", then walk SYS_GETPROCS to
 * find our own pid and confirm the process table now shows the new name. All-pass
 * -> PRADYOS_SETNAME_OK, else "SETNAME FAIL" + exit 1.
 *
 * Freestanding (no libc): raw syscalls, no writable globals (user.ld).
 */

#define SYS_GETPID   2
#define SYS_EXIT     4
#define SYS_READ     5
#define SYS_WRITE    6
#define SYS_FORK     15
#define SYS_WAIT4    16
#define SYS_PIPE     17
#define SYS_KILL     23
#define SYS_GETPROCS 67
#define SYS_SETNAME  75
#define SYS_NANOSLEEP 121

#include "include/uline.h"

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

struct procinfo {
    unsigned int pid, ppid, state, flags;
    char name[16];
    unsigned long long run_ticks, dispatches;
};

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void wr(const char *s) { nsi(SYS_WRITE, 1, (long)s, slen(s)); }

__attribute__((noreturn)) static void fail(const char *why) {
    wr("SETNAME FAIL: ");
    wr(why);
    wr("\n");
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

static int streq(const char *a, const char *b) {
    long i = 0;
    while (a[i] && a[i] == b[i]) i++;
    return a[i] == 0 && b[i] == 0;
}

static __attribute__((noreturn)) void rest(void) {      /* until it is killed */
    const long t[2] = { 60, 0 };
    for (;;) nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* DDR-1259: a process takes a name, forks and ends, and its record is used again.
 * What is the child called? */
static void child_name(void) {
    int p[2], st;
    long kid = 0, other[8];
    if (nsi(SYS_PIPE, (long)p, 0, 0) != 0) fail("pipe");
    long mid = nsi(SYS_FORK, 0, 0, 0);
    if (mid == 0) {
        nsi(SYS_SETNAME, (long)"PARENT", 0, 0);
        kid = nsi(SYS_FORK, 0, 0, 0);
        if (kid == 0) rest();
        nsi(SYS_WRITE, p[1], (long)&kid, sizeof kid);
        nsi(SYS_EXIT, 0, 0, 0);
    }
    if (nsi(SYS_READ, p[0], (long)&kid, sizeof kid) != sizeof kid || kid <= 0) fail("fork");
    nsi(SYS_WAIT4, mid, (long)&st, 0);
    for (int i = 0; i < 8; i++)
        if ((other[i] = nsi(SYS_FORK, 0, 0, 0)) == 0) {
            nsi(SYS_SETNAME, (long)"OTHER", 0, 0);
            rest();
        }
    const long t[2] = { 0, 300000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
    struct procinfo pi;
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_SETNAME_CHILD name=");
    for (long i = 0; nsi(SYS_GETPROCS, i, (long)&pi, 0) > 0; i++)
        if ((long)pi.pid == kid)
            for (int k = 0; k < 16 && pi.name[k]; k++)
                ul_c(&u, pi.name[k] >= ' ' && pi.name[k] < 127 ? pi.name[k] : '?');
    ul_s(&u, " .\n");
    nsi(SYS_KILL, kid, 9, 0);
    for (int i = 0; i < 8; i++)
        if (other[i] > 0) {
            nsi(SYS_KILL, other[i], 9, 0);
            nsi(SYS_WAIT4, other[i], (long)&st, 0);
        }
    wr(ul_end(&u));
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    const char *newname = "KILROY";
    if (nsi(SYS_SETNAME, (long)newname, 0, 0) != 0)
        fail("SYS_SETNAME returned error");

    long mypid = nsi(SYS_GETPID, 0, 0, 0);

    /* Walk the process table and confirm our own entry carries the new name. */
    struct procinfo pi;
    int found = 0;
    for (long i = 0; ; i++) {
        if (nsi(SYS_GETPROCS, i, (long)&pi, 0) <= 0) break;
        if ((long)pi.pid == mypid) {
            if (!streq(pi.name, newname)) fail("name not updated in process table");
            found = 1;
            break;
        }
    }
    if (!found) fail("own pid not found in process table");

    child_name();
    wr("PRADYOS_SETNAME_OK\n");
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
