/* user/rgrouptest.c -- DDR-1225 P5a (C3.2): resource groups, gate smoke-rgroup.
 * P (this process, uid 0, sovereign, rooted on the FAT disk) is in no group. Each
 * arm is a new child that makes the call and does the work; answers travel in a
 * shared page and P prints every line. CPU shares are measured here, from the time
 * stamp counter, and times with a system call, which pays the last debt first.
 * The image is one read-only segment, so every buffer is mapped or on the stack. */
#include "pradyos.h"

#define O_RDWR     0x2
#define O_CREAT    0x40
#define WNOHANG    1
#define SIGKILL    9
#define SIGTERM    15
#define PC_DISCARD 1
#define PROT_RW    3
#define SHARED     0x01
#define ANON_SHR   0x21
#define ANON_PRV   0x22
#define EAGAIN_    (-11)
#define NONE       (-999999)

#define BIG        65536L      /* the file most arms write over: 16 pages */
#define SMALL      16384L      /* the file G6 reads: 4 pages */

#define nsi pradyos_syscall

enum { VAL, UID, THR, AGAIN, LIM, FREE, S0, S1, S2, KID, NAPS, SPIN, COUNT, CALL,
       EACH, BULK, DISK, CACHED, MAP, OWES, T_UP, T_END, WORDS };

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

/* One line of "text value" pairs, written with one write. */
struct line { char b[240]; long n; };

static void add(struct line *l, const char *s, long v) {
    while (*s && l->n < 200)
        l->b[l->n++] = *s++;
    if (v == NONE)
        return;
    unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
    char d[20];
    int nd = 0;
    do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0)
        l->b[l->n++] = '-';
    while (nd)
        l->b[l->n++] = d[--nd];
}

static void put(struct line *l) {
    l->b[l->n++] = ' ';
    l->b[l->n++] = '.';
    l->b[l->n++] = '\n';
    nsi(SYS_WRITE, 1, (long)l->b, l->n);
    l->n = 0;
}

__attribute__((noreturn)) static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    struct line l;
    l.n = 0;
    add(&l, "RGROUPTEST FAIL: ", NONE);
    add(&l, why, v);
    put(&l);
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static long now_ms(void) {
    long t[2] = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)t, 0);
    return t[0] * 1000 + t[1] / 1000000;
}

static inline unsigned long tsc(void) {
    unsigned lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((unsigned long)hi << 32) | lo;
}

static long kid(void) {
    long p = nsi(SYS_FORK, 0, 0, 0);
    if (p < 0)
        fail("fork ", p);
    return p;
}

/* 1 when pid ended within ms, 0 when it did not. */
static long gone(long pid, long ms) {
    int st = 0;
    long end = now_ms() + ms;
    for (;;) {
        long r = nsi(SYS_WAIT4, pid, (long)&st, WNOHANG);
        if (r != EAGAIN_)
            return r == pid;
        if (now_ms() > end)
            return 0;
        nap(10);
    }
}

static void reap(long pid) {
    if (!gone(pid, 60000))
        fail("wait ", pid);
}

/* Waits up to 10 s for *p to reach n. */
static void until(volatile long *p, long n) {
    for (int i = 0; i < 1000 && *p < n; i++)
        nap(10);
    if (*p < n)
        fail("not ready ", *p);
}

static long rgroup(long cpu, long mem, long io) {
    return nsi(SYS_RGROUP, cpu, mem, io);
}

static void join(long cpu, long io) {
    long r = rgroup(cpu, 0, io);
    if (r != 0)
        fail("rgroup ", r);
}

static long file(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_CREAT | O_RDWR, 0644);
    if (fd < 0)
        fail("open ", fd);
    return fd;
}

/* len bytes from the file's start, written or read. */
static void whole(long nr, long fd, char *buf, long len) {
    if (nsi(SYS_LSEEK, fd, 0, 0) != 0)
        fail("seek ", fd);
    for (long at = 0; at < len; ) {
        long r = nsi(nr, fd, (long)buf + at, len - at);
        if (r <= 0) {                      /* say where, and how long the file is now */
            long st[18];
            struct line l;
            l.n = 0;
            if (nsi(SYS_FSTAT, fd, (long)st, 0) != 0)
                st[6] = -1;
            add(&l, "RGROUPTEST at=", at);
            add(&l, " size=", st[6]);
            add(&l, " off=", nsi(SYS_LSEEK, fd, 0, 1));
            put(&l);
            fail(nr == SYS_WRITE ? "write " : "read ", r);
        }
        at += r;
    }
}

/* The thousandths of win ms in which this thread ran. It did not wherever two
 * reads of the counter are more than 1 ms (per_ms) apart. Makes no call. */
static long spin(unsigned long per_ms, long win) {
    unsigned long t0 = tsc(), last = t0, ran = 0, t;
    do {
        t = tsc();
        if (t - last < per_ms)
            ran += t - last;
        last = t;
    } while (t - t0 < (unsigned long)win * per_ms);
    return (long)(ran * 1000 / (t - t0));
}

/* The same, but it sleeps for 1 ms each time it has run for 3 ms. */
static long spin_nap(unsigned long per_ms, long win) {
    unsigned long t0 = tsc(), ran = 0, t = t0;
    while (t - t0 < (unsigned long)win * per_ms) {
        unsigned long got = 0, last = tsc();
        while (got < 3 * per_ms) {
            t = tsc();
            if (t - last < per_ms)
                got += t - last;
            last = t;
        }
        ran += got;
        nap(1);
        t = tsc();
    }
    return (long)(ran * 1000 / (t - t0));
}

/* G0: a second thread, alive until told to end. */
__attribute__((noreturn, force_align_arg_pointer))
static void thr(long arg) {
    volatile long *w = (volatile long *)arg;
    w[T_UP] = 1;
    for (int i = 0; i < 1000 && w[T_END] == 0; i++)
        nap(10);
    w[T_UP] = 2;
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

static void refusals(volatile long *w) {
    long p = kid();
    if (p == 0) {
        static const long bad[6][3] = {
            { 0, 0, 0 }, { -1, 0, 0 }, { 64001, 0, 0 }, { 100, 1, 0 },
            { 0, 0, 4095 }, { 0, 0, (1L << 40) + 1 } };
        for (int i = 0; i < 6; i++)
            w[VAL] += rgroup(bad[i][0], bad[i][1], bad[i][2]) == -22;
        quit(0);
    }
    reap(p);
    p = kid();
    if (p == 0) {
        if (nsi(SYS_SETRESUID, 1000, 1000, 1000) != 0)
            fail("setresuid ", 1000);
        w[UID] = rgroup(100, 0, 0);
        quit(0);
    }
    reap(p);
    p = kid();
    if (p == 0) {
        long stk = nsi6(SYS_MMAP, 0, 4 * 4096, PROT_RW, ANON_PRV, -1, 0);
        long t = nsi6(SYS_THREAD_CREATE, (long)thr, stk + 4 * 4096, (long)w, 0, 0, 0);
        if (t < 0)
            fail("thread ", t);
        until(&w[T_UP], 1);
        w[THR] = rgroup(100, 0, 0);
        w[T_END] = 1;
        until(&w[T_UP], 2);
        quit(0);
    }
    reap(p);
    p = kid();
    if (p == 0) {
        join(64000, 1L << 40);
        w[AGAIN] = rgroup(100, 0, 0);
        quit(0);
    }
    reap(p);
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    long m = nsi6(SYS_MMAP, 0, 4096, PROT_RW, ANON_SHR, -1, 0);
    long b = nsi6(SYS_MMAP, 0, BIG, PROT_RW, ANON_PRV, -1, 0);
    if (m < 0 || b < 0)
        fail("mmap ", m < 0 ? m : b);
    volatile long *w = (volatile long *)m;
    char *buf = (char *)b;
    struct line l;
    l.n = 0;
    for (int i = 0; i < WORDS; i++)
        w[i] = 0;
    for (long i = 0; i < BIG; i++)
        buf[i] = (char)('a' + i % 23);

    /* Both files on the disk, and the first one in the page cache too. */
    long big = file("/RGBIG.BIN"), small = file("/RGSMALL.BIN");
    whole(SYS_WRITE, big, buf, BIG);
    whole(SYS_WRITE, small, buf, SMALL);
    if (nsi(SYS_FSYNC, big, 0, 0) != 0 || nsi(SYS_FSYNC, small, 0, 0) != 0)
        fail("fsync ", big);
    whole(SYS_READ, big, buf, BIG);

    unsigned long c0 = tsc();
    long m0 = now_ms();
    nap(100);
    unsigned long c1 = tsc();
    long m1 = now_ms();
    unsigned long per_ms = (c1 - c0) / (unsigned long)(m1 - m0);

    refusals(w);
    add(&l, "PRADYOS_RG_G0 val=", w[VAL]);
    add(&l, " uid=", w[UID]);
    add(&l, " thr=", w[THR]);
    add(&l, " again=", w[AGAIN]);
    put(&l);

    /* G1: a program that never makes a call, limited and not. */
    long p = kid();
    if (p == 0) {
        join(200, 0);
        spin(per_ms, 300);
        w[LIM] = spin(per_ms, 2000);
        quit(0);
    }
    reap(p);
    p = kid();
    if (p == 0) {
        for (int i = 0; i < 5 && w[FREE] <= 300; i++)
            w[FREE] = spin(per_ms, 1000);
        quit(0);
    }
    reap(p);
    add(&l, "PRADYOS_RG_G1 lim=", w[LIM] >= 50 && w[LIM] <= 300);
    add(&l, " free=", w[FREE] > 300);
    put(&l);

    /* G2: three programs of one group on two CPUs. */
    p = kid();
    if (p == 0) {
        join(200, 0);
        long k[2];
        for (int i = 0; i < 2; i++) {
            k[i] = kid();
            if (k[i] == 0) {
                spin(per_ms, 300);
                w[S1 + i] = spin(per_ms, 2000);
                if (i == 0)
                    w[KID] = rgroup(100, 0, 0);
                quit(0);
            }
        }
        spin(per_ms, 300);
        w[S0] = spin(per_ms, 2000);
        reap(k[0]);
        reap(k[1]);
        quit(0);
    }
    reap(p);
    long sum = w[S0] + w[S1] + w[S2];
    add(&l, "PRADYOS_RG_G2 sum=", sum >= 50 && sum <= 300);
    add(&l, " kid=", w[KID]);
    put(&l);

    /* G3: a program that is often asleep when the tick comes. */
    p = kid();
    if (p == 0) {
        join(100, 0);
        spin_nap(per_ms, 300);
        w[NAPS] = spin_nap(per_ms, 2000);
        quit(0);
    }
    reap(p);
    add(&l, "PRADYOS_RG_G3 nap=", w[NAPS] >= 25 && w[NAPS] <= 200);
    put(&l);

    /* G4: about 16 s of debt, then a program that spins and one that calls.
     * Each says so before its write: a tick that waited for the write to return
     * comes before the program's next instruction, and puts it to sleep there. */
    long a = kid();
    if (a == 0) {
        long fd = file("/RGBIG.BIN");
        join(0, 4096);
        w[SPIN] = 1;
        whole(SYS_WRITE, fd, buf, BIG);
        for (;;)
            w[COUNT]++;
    }
    long c = kid();
    if (c == 0) {
        long fd = file("/RGBIG.BIN");
        join(0, 4096);
        w[CALL] = 1;
        whole(SYS_WRITE, fd, buf, BIG);
        nsi(SYS_GETPID, 0, 0, 0);
        w[CALL] = 2;
        for (;;)
            nap(1000);
    }
    until(&w[SPIN], 1);
    until(&w[CALL], 1);
    nap(1000);
    long n0 = w[COUNT];
    nap(200);
    long owed = w[COUNT] == n0 && w[CALL] == 1;
    nsi(SYS_KILL, a, SIGKILL, 0);
    long killed = gone(a, 5000);
    nsi(SYS_KILL, c, SIGTERM, 0);
    long termed = gone(c, 5000);
    if (!termed)
        nsi(SYS_KILL, c, SIGKILL, 0);
    add(&l, "PRADYOS_RG_G4 owed=", owed);
    add(&l, " kill=", killed);
    add(&l, " term=", termed);
    put(&l);

    /* G5: writes over cached bytes, which the kernel's own thread puts on the
     * disk later: 16 small ones, a large one, and that one in no group. */
    p = kid();
    if (p == 0) {
        long fd = file("/RGBIG.BIN");
        join(0, 8192);
        long t = now_ms();
        for (int i = 0; i < 16; i++) {
            if (nsi(SYS_WRITE, fd, (long)buf, 512) != 512)
                fail("small write ", i);
            nap(5);
        }
        w[EACH] = now_ms() - t;
        quit(0);
    }
    reap(p);
    p = kid();
    if (p == 0) {
        long fd = file("/RGBIG.BIN");
        join(0, 32768);
        long t = now_ms();
        whole(SYS_WRITE, fd, buf, BIG);
        w[BULK] = now_ms() - t;
        quit(0);
    }
    reap(p);
    long t = now_ms();
    whole(SYS_WRITE, big, buf, BIG);
    long unlimited = now_ms() - t;
    add(&l, "PRADYOS_RG_G5 each=", w[EACH] >= 700);
    add(&l, " bulk=", w[BULK] >= 1500);
    add(&l, " free=", unlimited < 750);
    put(&l);

    /* G7: a shared writable mapping of a file that is in the page cache. */
    p = kid();
    if (p == 0) {
        long fd = file("/RGBIG.BIN");
        join(0, 32768);
        t = now_ms();
        long at = nsi6(SYS_MMAP, 0, BIG, PROT_RW, SHARED, fd, 0);
        if (at < 0)
            fail("shared mmap ", at);
        w[MAP] = now_ms() - t;
        quit(0);
    }
    reap(p);
    add(&l, "PRADYOS_RG_G7 map=", w[MAP] >= 1500);
    put(&l);

    /* G8: a member in debt after a write, and a write outside to another file
     * of the same filesystem. Nothing older waits to go to the disk. */
    if (nsi(SYS_SYNC, 0, 0, 0) != 0)
        fail("sync ", 0);
    p = kid();
    if (p == 0) {
        long fd = file("/RGBIG.BIN");
        join(0, 4096);
        w[OWES] = 1;
        whole(SYS_WRITE, fd, buf, SMALL);
        nsi(SYS_GETPID, 0, 0, 0);
        w[OWES] = 2;
        for (;;)
            nap(1000);
    }
    until(&w[OWES], 1);
    nap(200);
    t = now_ms();
    whole(SYS_WRITE, small, buf, 512);
    long outside = now_ms() - t;
    long asleep = w[OWES] == 1;
    nsi(SYS_KILL, p, SIGKILL, 0);
    reap(p);
    add(&l, "PRADYOS_RG_G8 out=", outside < 500 && asleep);
    put(&l);

    /* G6: the same bytes from the disk, then from the page cache. */
    if (nsi(SYS_FSYNC, small, 0, 0) != 0 || nsi(SYS_FSYNC, big, 0, 0) != 0)
        fail("fsync ", small);
    long d = nsi(SYS_PCACHE_PROBE, PC_DISCARD, small, 0);
    if (d < 0)
        fail("discard ", d);
    p = kid();
    if (p == 0) {
        for (long i = 0; i < SMALL; i += 4096)
            buf[i] = 0;         /* a page still shared with P is refused (DDR-1228) */
        join(0, 16384);
        t = now_ms();
        whole(SYS_READ, small, buf, SMALL);
        w[DISK] = now_ms() - t;
        t = now_ms();
        whole(SYS_READ, small, buf, SMALL);
        w[CACHED] = now_ms() - t;
        quit(0);
    }
    reap(p);
    add(&l, "PRADYOS_RG_G6 disk=", w[DISK] >= 750);
    add(&l, " again=", w[CACHED] < 500);
    put(&l);

    /* What was measured: thousandths of a CPU, then milliseconds. */
    add(&l, "PRADYOS_RG_CPU lim=", w[LIM]);
    add(&l, " free=", w[FREE]);
    add(&l, " sum=", w[S0]);
    add(&l, "+", w[S1]);
    add(&l, "+", w[S2]);
    add(&l, " nap=", w[NAPS]);
    put(&l);
    add(&l, "PRADYOS_RG_MS each=", w[EACH]);
    add(&l, " bulk=", w[BULK]);
    add(&l, " free=", unlimited);
    add(&l, " map=", w[MAP]);
    add(&l, " out=", outside);
    add(&l, " disk=", w[DISK]);
    add(&l, " again=", w[CACHED]);
    put(&l);
    add(&l, "PRADYOS_RG_DONE", NONE);
    put(&l);
    quit(0);
}
