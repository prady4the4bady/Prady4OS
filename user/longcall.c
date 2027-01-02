/* user/longcall.c -- DDR-1267: long system calls give up the processor.
 *
 * A watcher sleeps 10 ms again and again and keeps the longest time between two
 * of its wake-ups. While a system call holds the only processor it cannot wake, so
 * that time is at least as long as the call held on. Counting the wake-ups would
 * not do: after a long call the others get their turn first, and the watcher wakes
 * many times before this program runs again.
 *
 * Each arm is tried up to four times and its best try counts. A call that holds on
 * does so every time; a stall of the host does not come back in every try.
 */
#include "uline.h"

#define SYS_EXIT          4
#define SYS_WRITE         6
#define SYS_READ          5
#define SYS_OPEN          7
#define SYS_CLOSE         8
#define SYS_MMAP         12
#define SYS_MUNMAP       13
#define SYS_EXECVE       14
#define SYS_FORK         15
#define SYS_WAIT4        16
#define SYS_KILL         23
#define SYS_LSEEK        10
#define SYS_UNLINK       68
#define SYS_MEMINFO      74
#define SYS_FTRUNCATE    94
#define SYS_MPROTECT     97
#define SYS_CLOCK_GETTIME 120
#define SYS_NANOSLEEP   121

#define SIGKILL 9
#define MB      (1l << 20)
#define BIG     (384 * MB)
#define HUGE    (384 * MB)
#define PRIV_ANON 0x22
#define HUGETLB   0x40000

/* No writable globals in a probe: what the processes share is a page at a fixed place. */
struct shared { volatile long wakes, gap, started, back; };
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
    long ts[2] = { 0, ms * 1000000 };
    nsi(SYS_NANOSLEEP, (long)ts, 0, 0);
}
static long now_ms(void) {
    long ts[2] = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)ts, 0);
    return ts[0] * 1000 + ts[1] / 1000000;
}
static long free_pages(void) {
    unsigned long m[4] = { 0, 0, 0, 0 };
    nsi(SYS_MEMINFO, (long)m, 0, 0);
    return (long)m[1];
}

enum { L1, L2, L2W, L3, L4, L9, L5, L10, L12, L13, L14, L15, ARMS };
#define FILES L13                            /* from here on: files() */
struct arm { long gap, ms, r; };
#define GAP_MS 50

/* One call under watch. Its best try stays in *a. */
static long watched(struct arm *a, long n, long a1, long a2, long a3, long a4, long a5) {
    nap(20);                                 /* the watcher sleeps again */
    SH->gap = 0;
    long t = now_ms();
    long r = nsi6(n, a1, a2, a3, a4, a5, 0);
    if (n == SYS_FORK && r == 0)
        nsi(SYS_EXIT, 0, 0, 0);              /* the child only has to end */
    t = now_ms() - t;
    for (long w = SH->wakes; SH->wakes < w + 2;)
        nap(10);                             /* its first wake-up after the call counts */
    long gap = SH->gap;
    if (r < 0)
        a->r = r;
    if (gap < a->gap) {
        a->gap = gap;
        a->ms = t;
    }
    return r;
}

static void report(const struct arm *a, int from, int to) {
    static const char name[ARMS][4] = { "L1", "L2", "L2W", "L3", "L4", "L9", "L5", "L10", "L12",
                                       "L13", "L14", "L15" };
    for (int i = from; i < to; i++) {
        uline u;
        ul_init(&u);
        ul_s(&u, "\nPRADYOS_LONG_"); ul_s(&u, name[i]);
        ul_s(&u, " ok="); ul_d(&u, a[i].r == 0 && a[i].gap < GAP_MS);
        ul_s(&u, " gap="); ul_d(&u, a[i].gap);
        ul_s(&u, " ms="); ul_d(&u, a[i].ms);
        ul_s(&u, " r="); ul_d(&u, a[i].r); ul_s(&u, " .\n");
        put(&u);
    }
}

/* A program of one page that ends with 7 at once. It wants `zero` bytes of memory
 * filled with zeroes, which the kernel maps before it starts. */
static long program(const char *path, long zero) {
    unsigned long f[24];
    for (int i = 0; i < 24; i++)
        f[i] = 0;
    f[0] = 0x00010102464C457Ful;             /* 64 bit, little endian */
    f[2] = 0x00000001003E0002ul;             /* ET_EXEC, x86-64 */
    f[3] = 0x80000000B0ul;                   /* the entry */
    f[4] = 64;                               /* program headers: where, */
    f[6] = 64ul << 32 | 56ul << 48;          /* their size */
    f[7] = 2;                                /* and how many */
    f[8] = 1 | 5ul << 32;                    /* PT_LOAD, read and run */
    f[10] = f[11] = 0x8000000000ul;
    f[12] = f[13] = 192;
    f[14] = 4096;
    f[15] = 1 | 6ul << 32;                   /* PT_LOAD, read and write, not in the file */
    f[17] = f[18] = 0x8000001000ul;
    f[20] = (unsigned long)zero;
    f[21] = 4096;
    f[22] = 0x04B800000007BFul;              /* mov $7, %edi; mov $SYS_EXIT, %eax */
    f[23] = 0x050F0000ul;                    /* syscall */
    long fd = nsi(SYS_OPEN, (long)path, 0x241, 0);
    long r = fd < 0 ? fd : nsi(SYS_WRITE, fd, (long)f, sizeof f);
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
    return r == (long)sizeof f ? 0 : -1;
}

/* A program of 256 KiB, the most that execve takes, with 5,550 relocations, all for the last of 2,300 segments: the
 * kernel looks through all of them for each relocation, before it maps anything. It ends with 7 too. */
#define RSEGS 2300ul
#define RRELA (64 + 56 * RSEGS)
#define RCOUNT 5550ul
#define RDYN  (RRELA + 24 * RCOUNT)
#define RSIZE (RDYN + 64)
static void segment(unsigned long *p, unsigned long type, unsigned long flags, unsigned long off,
                    unsigned long va, unsigned long file, unsigned long mem) {
    p[0] = type | flags << 32;
    p[1] = off;
    p[2] = p[3] = va;
    p[4] = file;
    p[5] = mem;
    p[6] = 4096;
}
static long relocations(const char *path) {
    unsigned long *f = (unsigned long *)nsi6(SYS_MMAP, 0, RSIZE, 3, PRIV_ANON, -1, 0);
    if ((long)f < 0)
        return -1;
    f[0] = 0x00010102464C457Ful;
    f[2] = 0x00000001003E0003ul;             /* ET_DYN, x86-64 */
    f[3] = RDYN + 48;
    f[4] = 64;
    f[6] = 64ul << 32 | 56ul << 48;
    f[7] = RSEGS;
    segment(f + 8, 1, 5, 0, 0, RSIZE, RSIZE);
    for (unsigned long i = 1; i < RSEGS - 1; i++)
        segment(f + 8 + 7 * i, 1, 6, 0, 0x100000 + 4096 * i, 0, 8);
    segment(f + 8 + 7 * (RSEGS - 1), 2, 6, RDYN, 0, 48, 48);
    for (unsigned long i = 0; i < RCOUNT; i++) {
        unsigned long *r = f + RRELA / 8 + 3 * i;
        r[0] = 0x100000 + 4096 * (RSEGS - 2);
        r[1] = 8;                            /* R_X86_64_RELATIVE */
        r[2] = 0;
    }
    unsigned long *d = f + RDYN / 8;
    d[0] = 7; d[1] = RRELA;                  /* DT_RELA, DT_RELASZ, the end */
    d[2] = 8; d[3] = 24 * RCOUNT;
    d[4] = d[5] = 0;
    d[6] = 0x04B800000007BFul;
    d[7] = 0x050F0000ul;
    long fd = nsi(SYS_OPEN, (long)path, 0x241, 0), r = fd;
    for (unsigned long o = 0; r >= 0 && o < RSIZE; o += (unsigned long)r) {
        r = nsi(SYS_WRITE, fd, (long)f + (long)o, (long)(RSIZE - o > 65536 ? 65536 : RSIZE - o));
        if (r == -11) {                      /* the budget for writing */
            nap(20);
            r = 0;
        }
    }
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
    nsi(SYS_MUNMAP, (long)f, RSIZE, 0);
    return r > 0 ? 0 : -1;
}

static long child(void) {
    SH->started = SH->back = 0;
    return nsi(SYS_FORK, 0, 0, 0);
}

/* DDR-1277: the length of a file on the ext4 disk. */
#define FLEN (32 * MB)
#define FNAME "/ext4/LONG.BIN"
static void files(struct arm *a) {
    uline u;
    for (int round = 0, good = 0; round < 4 && !good; round++) {
        long fd = nsi(SYS_OPEN, (long)FNAME, 0x242, 0600);
        watched(&a[L13], SYS_FTRUNCATE, fd, FLEN, 0, 0, 0);      /* grows */
        watched(&a[L14], SYS_FTRUNCATE, fd, 4096, 0, 0, 0);      /* shrinks */
        nsi(SYS_FTRUNCATE, fd, FLEN, 0);
        if (nsi(SYS_UNLINK, (long)FNAME, 0, 0) != 0)
            a[L15].r = -1000;
        watched(&a[L15], SYS_CLOSE, fd, 0, 0, 0, 0);             /* the last user of a file with no name */
        good = 1;
        for (int i = FILES; i < ARMS; i++)
            good &= a[i].gap < GAP_MS;
    }
    report(a, FILES, ARMS);

    /* L16: more than the disk has is refused at once. */
    long fd = nsi(SYS_OPEN, (long)FNAME, 0x242, 0600), t = now_ms();
    long r = nsi(SYS_FTRUNCATE, fd, 40960 * MB, 0);
    t = now_ms() - t;
    nsi(SYS_CLOSE, fd, 0, 0);
    nsi(SYS_UNLINK, (long)FNAME, 0, 0);
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_L16 no="); ul_d(&u, fd >= 0 && r < 0);
    ul_s(&u, " soon="); ul_d(&u, t < 300); ul_s(&u, " . r="); ul_d(&u, r);
    ul_s(&u, " ms="); ul_d(&u, t); ul_s(&u, "\n");
    put(&u);

    /* L17: PAST.BIN is one block long and has a block at 10 too. Growing it to two
     * blocks would put block 1 behind block 10. */
    fd = nsi(SYS_OPEN, (long)"/ext4/PAST.BIN", 2, 0);
    r = nsi(SYS_FTRUNCATE, fd, 8192, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_L17 open="); ul_d(&u, fd >= 0);
    ul_s(&u, " no="); ul_d(&u, r < 0); ul_s(&u, " . r="); ul_d(&u, r); ul_s(&u, "\n");
    put(&u);
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    uline u;
    nsi6(SYS_MMAP, (long)SH, 4096, 3, 0x21, -1, 0);
    long watcher = child();
    if (watcher == 0)
        for (long last = now_ms();;) {
            nap(10);
            long t = now_ms();
            if (t - last > SH->gap)
                SH->gap = t - last;
            last = t;
            SH->wakes++;
        }

    struct arm a[ARMS];
    for (int i = 0; i < ARMS; i++) { a[i].gap = 1000000; a[i].ms = a[i].r = 0; }
    long pid, made = program("/LONGBSS.ELF", BIG), made2 = relocations("/LONGREL.ELF");
    for (int round = 0, good = 0; round < 4 && !good; round++) {
        /* L1 to L4: one large mapping from birth to death. */
        long big = watched(&a[L1], SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1);
        watched(&a[L2], SYS_MPROTECT, big, BIG, 1, 0, 0);
        watched(&a[L2W], SYS_MPROTECT, big, BIG, 3, 0, 0);
        pid = watched(&a[L3], SYS_FORK, 0, 0, 0, 0, 0);
        nsi(SYS_WAIT4, pid, 0, 0);
        watched(&a[L4], SYS_MUNMAP, big, BIG, 0, 0, 0);

        /* L9: a child that ended with as much memory of its own, freed by its parent. */
        pid = child();
        if (pid == 0) {
            nsi6(SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1, 0);
            SH->back = 1;
            nsi(SYS_EXIT, 0, 0, 0);
        }
        while (!SH->back)
            nap(10);
        nap(50);                             /* it has ended */
        watched(&a[L9], SYS_WAIT4, pid, 0, 0, 0, 0);

        /* L5: blocks of 2 MiB. */
        long huge = watched(&a[L5], SYS_MMAP, 0, HUGE, 3, PRIV_ANON | HUGETLB, -1);
        nsi(SYS_MUNMAP, huge, HUGE, 0);

        /* L10: a child starts a program that wants as much memory. L12: one with many relocations. */
        for (int i = L10; i <= L12; i++) {
            int st = 0;
            pid = child();
            if (pid == 0) {
                long argv[2] = { (long)(i == L10 ? "/LONGBSS.ELF" : "/LONGREL.ELF"), 0 };
                nap(60);                     /* until the parent watches */
                nsi(SYS_EXECVE, argv[0], (long)argv, 0);
                nsi(SYS_EXIT, 1, 0, 0);
            }
            watched(&a[i], SYS_WAIT4, pid, (long)&st, 0, 0, 0);
            if ((i == L10 ? made : made2) || st != 7)
                a[i].r = -1 - st;
        }

        good = 1;
        for (int i = 0; i < FILES; i++)
            good &= a[i].gap < GAP_MS;
    }
    report(a, 0, FILES);
    files(a);

    /* L7: a child killed in the middle of its mmap takes no more memory from then on. */
    long had = free_pages();
    pid = child();
    if (pid == 0) {
        SH->started = 1;
        nsi6(SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1, 0);
        SH->back = 1;
        nsi(SYS_EXIT, 0, 0, 0);
    }
    while (had - free_pages() < 2000 && !SH->back)
        nap(10);
    long back = SH->back;
    nsi(SYS_KILL, pid, SIGKILL, 0);
    long at = free_pages(), low = at;
    while (nsi(SYS_WAIT4, pid, 0, 1) == -11) {
        long f = free_pages();
        if (f < low)
            low = f;
        nap(10);
    }
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_L7 back="); ul_d(&u, back || SH->back);
    ul_s(&u, " more="); ul_d(&u, at - low > 8192);
    ul_s(&u, " kept="); ul_d(&u, had - free_pages() > 2000);
    ul_s(&u, " . took="); ul_d(&u, at - low); ul_s(&u, "\n");
    put(&u);

    /* L8: more than the computer has is refused before the first page. */
    long t = now_ms();
    long r = nsi6(SYS_MMAP, 0, 1024 * MB, 3, PRIV_ANON, -1, 0);
    long h = nsi6(SYS_MMAP, 0, 1024 * MB, 3, PRIV_ANON | HUGETLB, -1, 0);
    t = now_ms() - t;
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_L8 r="); ul_d(&u, r);
    ul_s(&u, " huge="); ul_d(&u, h);
    ul_s(&u, " soon="); ul_d(&u, t < 300); ul_s(&u, " . ms="); ul_d(&u, t); ul_s(&u, "\n");
    put(&u);

    /* L11: so is a program that wants more. */
    made = program("/LONGBSS.ELF", 1024 * MB);
    long argv[2] = { (long)"/LONGBSS.ELF", 0 };
    t = now_ms();
    r = nsi(SYS_EXECVE, argv[0], (long)argv, 0);
    t = now_ms() - t;
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_L11 no="); ul_d(&u, made == 0 && r < 0);
    ul_s(&u, " soon="); ul_d(&u, t < 300); ul_s(&u, " . r="); ul_d(&u, r);
    ul_s(&u, " ms="); ul_d(&u, t);
    ul_s(&u, "\nPRADYOS_LONG_DONE\n");
    put(&u);
    nsi(SYS_KILL, watcher, SIGKILL, 0);
    nsi(SYS_WAIT4, watcher, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
