/* user/dactest.c -- DDR-1222 P1 (C3.1): credentials and discretionary access
 * checks, gate smoke-dac. Runs as uid 0, prepares /sfs/dac (SFS), drops to
 * uid 1000 / gid 1000 and tries each case (§9.3). One line per arm; the
 * gate asserts the values. The image is one read-only segment, so every
 * buffer is on the stack and the thread's shared words are in a mapping. */
#include "pradyos.h"

#define O_RDONLY  0x0
#define O_WRONLY  0x1
#define O_RDWR    0x2
#define O_CREAT   0x40
#define O_TRUNC   0x200

#ifndef SYS_MKDIR
#define SYS_MKDIR 136
#endif
#ifndef SYS_FCHMOD
#define SYS_FCHMOD 135
#endif
#ifndef SYS_GETRESID
#define SYS_GETRESID 139
#endif
#ifndef SYS_SPAWN_AGENT
#define SYS_SPAWN_AGENT 35
#endif
#ifndef SYS_SETRESUID
#define SYS_SETRESUID 140
#endif
#ifndef SYS_SETRESGID
#define SYS_SETRESGID 141
#endif
#ifndef SYS_SETGROUPS
#define SYS_SETGROUPS 143
#endif
#ifndef SYS_FCHOWN
#define SYS_FCHOWN 144
#endif
#ifndef SYS_UMASK
#define SYS_UMASK 145
#endif
#ifndef SYS_FSTRIM
#define SYS_FSTRIM 137
#endif
#ifndef SYS_SNAPSHOT
#define SYS_SNAPSHOT 138       /* (path, op, arg): 0 create, 1 list, 2 open */
#endif
#ifndef SYS_KILL_AGENT
#define SYS_KILL_AGENT 36
#endif
#ifndef SYS_THREAD_CREATE
#define SYS_THREAD_CREATE 110
#endif
#ifndef SYS_THREAD_EXIT
#define SYS_THREAD_EXIT 111
#endif

#define nsi pradyos_syscall
#define NONE (-999999)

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
        for (const char *p = ts[k]; *p && n < 180; p++) buf[n++] = *p;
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

__attribute__((noreturn)) static void fail(const char *why, long v) {
    say("DACTEST FAIL: ", NONE, why, v, 0, 0, 0, 0);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

/* An octal value printed so it reads as octal (0644 -> 644). */
static long octd(unsigned m) {
    long r = 0, p = 1;
    do { r += (long)(m % 8) * p; p *= 10; m /= 8; } while (m);
    return r;
}

/* fstat's st_mode, st_uid and st_gid (offsets 24, 28, 32). */
static void attr(long fd, unsigned *mode, unsigned *uid, unsigned *gid) {
    long st[18];
    for (int i = 0; i < 18; i++)
        st[i] = -1;
    if (nsi(SYS_FSTAT, fd, (long)st, 0) != 0)
        fail("fstat ", fd);
    const unsigned *w = (const unsigned *)st;
    *mode = w[6];
    *uid = w[7];
    *gid = w[8];
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* As root: make a file with mode (umask 0) and owner. */
static void mkfile(const char *path, long mode, long uid, long gid) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        fail("create ", fd);
    if (nsi(SYS_WRITE, fd, (long)"dac\n", 4) != 4)
        fail("write ", fd);
    if (uid || gid) {
        long r = nsi(SYS_FCHOWN, fd, uid, gid);
        if (r != 0)
            fail("fchown ", r);
    }
    nsi(SYS_CLOSE, fd, 0, 0);
}

static void mkd(const char *path, long mode) {
    long r = nsi(SYS_MKDIR, (long)path, mode, 0);
    if (r != 0 && r != -17)
        fail("mkdir ", r);
}

/* Open, and print 0 for a descriptor (closed) or the error. */
static long try_open(const char *path, long flags) {
    long fd = nsi(SYS_OPEN, (long)path, flags, 0);
    if (fd >= 0) {
        nsi(SYS_CLOSE, fd, 0, 0);
        return 0;
    }
    return fd;
}

/* D20: the length of a directory's first name, 0 when it has none, or the
 * error. */
static long list1(const char *dir) {
    char nm[256];
    return nsi(SYS_GETDENTS, (long)dir, 0, (long)nm);
}

/* D19: how many of the eight shared-device and log calls return -EPERM. The
 * arguments ask for nothing, so the calls that are let through do no harm. */
static long refused(void) {
    long n = 0;
    n += nsi(46, 0, 0, 0) == -1;              /* SYS_INPUT_POLL   */
    n += nsi(96, 0, 0, 0) == -1;              /* SYS_KEY_POLL     */
    n += nsi(47, 0, 0, 0) == -1;              /* SYS_MOUSE_POLL   */
    n += nsi(44, 0, 0, 0) == -1;              /* SYS_FB_MAP       */
    n += nsi(45, 0, 0, 0) == -1;              /* SYS_FB_FLUSH     */
    n += nsi(52, -1, 0, 0) == -1;             /* SYS_SURFACE_CMAP */
    n += nsi(73, 0, 0, 0) == -1;              /* SYS_DMESG        */
    n += nsi(37, 0, 0, 0) == -1;              /* SYS_READ_AUDIT   */
    return n;
}

/* D11: the thread waits until the main thread has dropped (word 1), then
 * reads its own credentials into word 2. */
__attribute__((noreturn, force_align_arg_pointer))
static void thr(long arg) {
    volatile long *w = (volatile long *)arg;
    for (int i = 0; i < 500 && w[1] == 0; i++)
        nap(10);
    unsigned id[6] = { 0, 0, 0, 0, 0, 0 };
    nsi(SYS_GETRESID, (long)id, 0, 0);
    w[2] = (long)id[0] + 1;               /* 0 means "not yet" */
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call dac_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void dac_main(void) {
    /* --- prepare, as uid 0 ------------------------------------------------ */
    nsi(SYS_UMASK, 0, 0, 0);
    mkd("/sfs/dac", 0755);
    mkd("/sfs/dac/t", 01777);
    mkd("/sfs/dac/p", 0700);
    mkd("/sfs/dac/p/q", 0755);
    mkfile("/sfs/dac/p/q/x", 0644, 0, 0);
    mkfile("/sfs/dac/t/root", 0644, 0, 0);
    mkfile("/sfs/dac/s600", 0600, 0, 0);
    mkfile("/sfs/dac/s644", 0644, 0, 0);
    mkfile("/sfs/dac/g640", 0640, 0, 1000);
    mkfile("/sfs/dac/o640", 0640, 0, 2000);
    mkfile("/sfs/dac/mine", 0644, 1000, 1000);
    mkd("/sfs/dac/lx", 0711);                 /* D20: search only, read only */
    mkfile("/sfs/dac/lx/g", 0644, 0, 0);
    mkd("/sfs/dac/lr", 0744);
    mkfile("/sfs/dac/lr/f", 0644, 0, 0);
    nsi(SYS_UMASK, 022, 0, 0);

    /* D15: an old version of a private file, opened once as uid 0. */
    mkfile("/sfs/dacsnap", 0600, 0, 0);
    long snap = nsi(SYS_SNAPSHOT, (long)"/sfs", 0, 0);
    if (snap <= 0)
        fail("snapshot ", snap);
    long sroot = nsi(SYS_SNAPSHOT, (long)"/sfs/dacsnap", 2, snap);
    if (sroot >= 0) {
        nsi(SYS_CLOSE, sroot, 0, 0);
        sroot = 0;
    }

    /* D18: a child that stays uid 0 and exits 7 when a byte arrives. */
    int go[2];
    if (nsi(SYS_PIPE, (long)go, 0, 0) != 0)
        fail("pipe ", 18);
    long rootkid = nsi(SYS_FORK, 0, 0, 0);
    if (rootkid == 0) {
        char b = 0;
        nsi(SYS_READ, go[0], (long)&b, 1);
        nsi(SYS_EXIT, b == 'g' ? 7 : 8, 0, 0);
        for (;;) { }
    }
    if (rootkid < 0)
        fail("fork ", rootkid);
    long refroot = refused();                 /* D19, as uid 0 */

    /* D11's thread: a stack of four pages, its words at the bottom. */
    long stk = nsi6(SYS_MMAP, 0, 4 * 4096, 3, 0x22, -1, 0);
    if (stk < 0 && stk > -4096)
        fail("mmap ", stk);
    volatile long *w = (volatile long *)stk;
    w[0] = 1;                                 /* clear_tid word */
    w[1] = 0;
    w[2] = 0;
    long tid = nsi6(SYS_THREAD_CREATE, (long)thr, stk + 4 * 4096, stk, 0, (long)&w[0], 0);
    if (tid < 0)
        fail("thread ", tid);

    /* --- drop ---------------------------------------------------------- */
    long r = nsi(SYS_SETGROUPS, 0, 0, 0);
    if (r != 0)
        fail("setgroups ", r);
    r = nsi(SYS_SETRESGID, 1000, 1000, 1000);
    if (r != 0)
        fail("setresgid ", r);
    r = nsi(SYS_SETRESUID, 1000, 1000, 1000);
    if (r != 0)
        fail("setresuid ", r);
    w[1] = 1;

    unsigned id[6] = { 9, 9, 9, 9, 9, 9 };
    nsi(SYS_GETRESID, (long)id, 0, 0);
    say("PRADYOS_DAC_D1 r=", id[0], ",", id[1], ",", id[2], 0, 0);
    say("PRADYOS_DAC_D1G g=", id[3], ",", id[4], ",", id[5], 0, 0);

    say("PRADYOS_DAC_D2 r=", try_open("/sfs/dac/s600", O_RDONLY), 0, 0, 0, 0, 0, 0);
    say("PRADYOS_DAC_D3 rd=", try_open("/sfs/dac/s644", O_RDONLY),
        " wr=", try_open("/sfs/dac/s644", O_WRONLY), 0, 0, 0, 0);
    say("PRADYOS_DAC_D4 wr=", try_open("/sfs/dac/mine", O_WRONLY), 0, 0, 0, 0, 0, 0);

    long fd = nsi(SYS_OPEN, (long)"/sfs/dac/t/new", O_RDWR | O_CREAT, 0666);
    if (fd < 0)
        fail("D5 create ", fd);
    unsigned m, u, g;
    attr(fd, &m, &u, &g);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_DAC_D5 uid=", u, " gid=", g, 0, 0, 0, 0);

    say("PRADYOS_DAC_D6 r=", nsi(SYS_UNLINK, (long)"/sfs/dac/t/root", 0, 0), 0, 0, 0, 0, 0, 0);
    say("PRADYOS_DAC_D7 r=", nsi(SYS_SETRESUID, 0, 0, 0), 0, 0, 0, 0, 0, 0);

    fd = nsi(SYS_OPEN, (long)"/sfs/dac/s644", O_RDONLY, 0);
    if (fd < 0)
        fail("D8 open ", fd);
    say("PRADYOS_DAC_D8 r=", nsi(SYS_FCHMOD, fd, 0666, 0), 0, 0, 0, 0, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);

    say("PRADYOS_DAC_D9 r=", try_open("/sfs/dac/p/q/x", O_RDONLY), 0, 0, 0, 0, 0, 0);
    say("PRADYOS_DAC_D10 grp=", try_open("/sfs/dac/g640", O_RDONLY),
        " oth=", try_open("/sfs/dac/o640", O_RDONLY), 0, 0, 0, 0);

    for (int i = 0; i < 500 && w[2] == 0; i++)
        nap(10);
    say("PRADYOS_DAC_D11 t=", w[2] - 1, 0, 0, 0, 0, 0, 0);

    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        unsigned c[6] = { 9, 9, 9, 9, 9, 9 };
        nsi(SYS_GETRESID, (long)c, 0, 0);
        say("PRADYOS_DAC_D12 c=", c[0], 0, 0, 0, 0, 0, 0);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    if (pid < 0)
        fail("fork ", pid);
    int st = 0;
    nsi(SYS_WAIT4, pid, (long)&st, 0);

    long old = nsi(SYS_UMASK, 077, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/sfs/dac/t/u", O_RDWR | O_CREAT, 0666);
    if (fd < 0)
        fail("D13 create ", fd);
    attr(fd, &m, &u, &g);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_DAC_D13 old=0", octd((unsigned)old), " mode=0", octd(m), 0, 0, 0, 0);

    say("PRADYOS_DAC_D14 r=", nsi(SYS_SNAPSHOT, (long)"/sfs", 0, 0), 0, 0, 0, 0, 0, 0);
    long sv = nsi(SYS_SNAPSHOT, (long)"/sfs/dacsnap", 2, snap);
    if (sv >= 0) {
        nsi(SYS_CLOSE, sv, 0, 0);
        sv = 0;
    }
    say("PRADYOS_DAC_D15 root=", sroot, " r=", sv, 0, 0, 0, 0);
    say("PRADYOS_DAC_D16 r=", nsi(SYS_FSTRIM, (long)"/sfs", 0, 0), 0, 0, 0, 0, 0, 0);
    /* D17 (A3): no roster slot (-1). The child's euid is in the kernel's line. */
    say("PRADYOS_DAC_D17 ok=", nsi(SYS_SPAWN_AGENT, 0, (long)"test", -1) > 0, 0, 0, 0, 0, 0, 0);

    /* D18 (A4): both kill calls against a uid 0 process, then our own child. */
    long k0 = nsi(SYS_KILL, rootkid, 9, 0);
    long k1 = nsi(SYS_KILL_AGENT, rootkid, 0, 0);
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0)
        for (;;) nap(50);
    if (pid < 0)
        fail("fork ", pid);
    long k2 = nsi(SYS_KILL, pid, 9, 0);
    if (k2 == 0)
        nsi(SYS_WAIT4, pid, (long)&st, 0);
    nsi(SYS_WRITE, go[1], (long)"g", 1);
    st = -1;
    nsi(SYS_WAIT4, rootkid, (long)&st, 0);
    say("PRADYOS_DAC_D18 root=", k0, " agent=", k1, " own=", k2, " st=", st);
    say("PRADYOS_DAC_D19 root=", refroot, " n=", refused(), 0, 0, 0, 0);

    say("PRADYOS_DAC_D20 priv=", list1("/sfs/dac/p"), " up=", list1("/sfs/dac/p/q"),
        " x=", list1("/sfs/dac/lx"), " r=", list1("/sfs/dac/lr"));

    say("PRADYOS_DAC_DONE", NONE, 0, 0, 0, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
