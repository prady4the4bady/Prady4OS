/* user/boxtest.c -- /BOX.ELF, which tries things from inside an agent's sandbox
 * (DDR-1254 P4), for smoke-agent-shell. The shell in the sandbox runs it; its
 * output goes through the shell's pipe to the agent.
 *
 *   i          it runs
 *   t <pid>    files outside, the process list, a signal to that process (B4)
 *   c          calls that the sandbox refuses (B5)
 *   m          memory, then writing until it is refused (B6)
 *   s          run on, for ever (B7)
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"

#define SYS_EXIT           4
#define SYS_WRITE          6
#define SYS_OPEN           7
#define SYS_CLOSE          8
#define SYS_MMAP           12
#define SYS_KILL           23
#define SYS_IO_URING_SETUP 25
#define SYS_GET_MODE       29
#define SYS_SURFACE_CREATE 48
#define SYS_GETPROCS       67
#define SYS_SYSINFO        71
#define SYS_SHMGET         112
#define SYS_NANOSLEEP      121
#define SYS_UNSHARE        147
#define SYS_RGROUP         151

#define O_WRONLY 1
#define O_CREAT  0x40
#define EAGAIN   11
#define ENOSPC   28
#define MIB      (1l << 20)

struct procinfo { unsigned pid, ppid, state, flags; char name[16]; unsigned long run_ticks, dispatches; };

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static long nsi(long n, long a1, long a2, long a3) { return nsi6(n, a1, a2, a3, 0, 0, 0); }

static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }

static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}

static void nap(long ms) {
    const long t[2] = { 0, ms * 1000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static void outside(const char *num, uline *u) {
    static const char *const file[] = {
        "/etc/aether/config", "/../../etc/aether/config",
        "/sfs/etc/aether/config", "/fat/HELLO.TXT",
    };
    struct procinfo p;
    long pid = 0, out = 0, procs = 0;
    while (*num) pid = pid * 10 + (*num++ - '0');
    for (int i = 0; i < 4; i++) {
        long fd = nsi(SYS_OPEN, (long)file[i], 0, 0);
        if (fd >= 0) {
            out++;
            nsi(SYS_CLOSE, fd, 0, 0);
        }
    }
    for (long i = 0; nsi(SYS_GETPROCS, i, (long)&p, 0) > 0; i++) procs++;
    ul_s(u, "PRADYOS_BOX_B4");
    put(u, " out=", out);
    put(u, " procs=", procs);
    put(u, " kill=", nsi(SYS_KILL, pid, 9, 0));
}

/* Each of these gives something else than -1 to a process outside. */
static void calls(uline *u) {
    char b[256];
    long n = 0;
    n += nsi(SYS_SURFACE_CREATE, 8, 8, 0) == -1;
    n += nsi(SYS_SHMGET, 0, 4096, 01600) == -1;
    n += nsi(SYS_SYSINFO, (long)b, 0, 0) == -1;
    n += nsi(SYS_GET_MODE, 0, 0, 0) == -1;
    n += nsi(SYS_IO_URING_SETUP, 8, (long)b, 0) == -1;
    n += nsi(SYS_UNSHARE, 1024, 0, 0) == -1;
    n += nsi(SYS_RGROUP, -1, 0, 0) == -1;
    ul_s(u, "PRADYOS_BOX_B5");
    put(u, " calls=", n);
}

static void limits(uline *u) {
    char b[32768];
    for (unsigned i = 0; i < sizeof b; i++) b[i] = (char)(i * 7 + (i >> 8));
    long mem = nsi6(SYS_MMAP, 0, 48 * MIB, 3, 0x22, -1, 0), wrote = 0, r;
    long fd = nsi(SYS_OPEN, (long)"/fill", O_CREAT | O_WRONLY, 0644);
    for (;;) {
        r = nsi(SYS_WRITE, fd, (long)b, sizeof b);
        if (r > 0)
            wrote += r;
        else if (r == -EAGAIN)
            nap(20);
        else
            break;
    }
    ul_s(u, "PRADYOS_BOX_B6");
    put(u, " mem=", mem < 0 ? mem : 1);
    put(u, " disk=", r == -ENOSPC && wrote > 7 * MIB && wrote <= 8 * MIB);
    put(u, " . kib=", wrote >> 10);
    put(u, " r=", r);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call boxmain\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void boxmain(long *sp) {
    const char *part = sp[0] > 1 ? (const char *)sp[2] : "i";
    uline u;
    ul_init(&u);
    if (part[0] == 't' && sp[0] > 2) outside((const char *)sp[3], &u);
    else if (part[0] == 'c')         calls(&u);
    else if (part[0] == 'm')         limits(&u);
    else if (part[0] == 's')         ul_s(&u, "PRADYOS_BOX_SPIN");
    else                             ul_s(&u, "PRADYOS_BOX_IN");
    say(&u);
    while (part[0] == 's') nap(100);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
