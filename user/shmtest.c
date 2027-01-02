/* user/shmtest.c — DDR-1178 P1: anonymous MAP_SHARED across fork (C1.3).
 *
 * Four arms (DDR-1178 §4). Every passing line carries a value the KERNEL
 * produced, so a probe that skipped the behaviour cannot print it:
 *   A  a shared page written by the child reads 0x22 in the parent.
 *   B  a private page written by the child still reads 0x11 in the parent.
 *   C  256 cycles of (mmap, fork, child write+exit, wait, munmap), run once
 *      with a PRIVATE page (baseline: COW copy freed at child exit) and once
 *      with a SHARED page. The shared loop's SYS_SYSINFO.free_pages drop
 *      exceeds the private loop's by < 128; a per-cycle shared leak adds
 *      >= 256. A bare bound on the shared drop was measured too thin: fork
 *      churn alone dropped 96 (CI run 39177510529, DDR-1178 §4). Each
 *      loop's drop is taken by pm_measure (DDR-1185): the system-wide count
 *      moved by -182 in a private loop while other processes ran (run
 *      40217768311), so only a trial with quiet traffic around it counts.
 *   F  the child munmaps the inherited shared region: rc 0 (its VMA table was
 *      copied at fork), and the parent's page survives (refcount, arm A).
 *   E  mprotect(RW) on a shared page, then fork: the child's 0x44 reaches the
 *      parent (PTE_SW_SHMEM survives vmm_protect_range).
 *   D  MAP_SHARED with an fd, MAP_SHARED|MAP_PRIVATE, MAP_SHARED|PROT_EXEC are
 *      each -EINVAL.
 * C runs only after A held: without a working shared map it is vacuous.
 *
 * P2 arms G-M (SysV) and P3 arms N-S (shm_open(SHM_ANON)) follow; their
 * pass conditions are the tables in DDR-1178 Amendments 2 and 3.
 */
#include "pagemeter.h"   /* DDR-1185 */

#define SYS_EXIT     4
#define SYS_WRITE    6
#define SYS_MMAP    12
#define SYS_MUNMAP  13
#define SYS_FORK    15
#define SYS_WAIT4   16
#define SYS_MPROTECT 97
#define SYS_YIELD     3
#define SYS_SHMGET  112          /* DDR-1178 Amendment 2 (P2) */
#define SYS_SHMAT   113
#define SYS_SHMDT   114
#define SYS_SHMCTL  115
#define IPC_PRIVATE  0
#define IPC_RMID     0
#define SHM_RDONLY   010000
#define EACCES       13
#define EIDRM        43
#define COMM_VA 0x8E00030000ul   /* MAP_SHARED page for arm I's early child */
#define SYS_CLOSE      8         /* DDR-1178 Amendment 3 (P3) */
#define SYS_DUP2      18
#define SYS_FTRUNCATE 94
#define SYS_SHM_OPEN 116
#define SHM_ANON      1L
#define O_RDONLY      0
#define O_RDWR        2
#define O_CREAT    0x40
#define Q_CYCLES     64          /* twice SHM_MAX: a slot leak fails at 33 */
#define SYS_READ       5         /* DDR-1178 Amendment 4 (P4) */
#define SYS_OPEN       7
#define SYS_LSEEK     10
#define SYS_UNLINK    68
#define SYS_RENAME    95
#define SYS_MSYNC    119
#define O_TRUNC    0x200
#define MS_ASYNC       1
#define MS_INVALIDATE  2
#define MS_SYNC        4
#define ENOMEM        12
#define EBUSY         16
#define FG_CYCLES     40         /* past SHM_MAX: a file object that outlives
                                  * its last detach fails before cycle 33 */
#define F_PATH  "/SHMFILE.BIN"
#define FG_PATH "/SHMFG.BIN"
#define FH_PATH "/SHMFH.BIN"     /* DDR-1178 A4.7 */
#define FI_PATH "/SHMFI.BIN"     /* DDR-1178 A4.8 */
#define FR_PATH "/SHMFR.BIN"     /* DDR-1178 A4.10 */
#define FJ_PATH "/SHMFJ.BIN"
#define FI_POLLS  1000
#define FH_ROUNDS   16
#define FH_CPU_A     1           /* the msync thread (main) */
#define FH_CPU_B     2           /* the writer thread; never the BSP */
#define FH_SPIN  (1L << 31)      /* spin bound per wait, iterations */
#define SYS_THREAD_CREATE 110    /* DDR-1181 */
#define SYS_THREAD_EXIT   111
#define SYS_SCHED_CPU     118    /* DDR-1186: op 0 GET, 1 PIN */
#define SEG_PAGES   16
#define RECLAIM_MIN (SEG_PAGES - 4)

#define PROT_RW      3
#define PROT_RWX     7
#define MAP_SHARED   0x01
#define MAP_PRIVATE  0x02
#define MAP_ANON     0x20
#define EINVAL       22

#define SHM_VA  0x8E00000000ul   /* inside [VMM_MMAP_BASE, VMM_MMAP_TOP) */
#define PRIV_VA 0x8E00001000ul
#define LOOP_VA 0x8E00010000ul
#define MPR_VA  0x8E00020000ul
#define CYCLES  256
#define LEAK_BOUND 128           /* half the mutant's minimum effect (DDR-1178 §4) */

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}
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

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void wr(const char *s) { nsi(SYS_WRITE, 1, (long)s, slen(s)); }
static char *dec(char *p, long v) {
    if (v < 0) { *p++ = '-'; v = -v; }
    char t[20]; int n = 0;
    do { t[n++] = (char)('0' + (v % 10)); v /= 10; } while (v);
    while (n) *p++ = t[--n];
    return p;
}
static char *hex2(char *p, unsigned v) {
    const char *h = "0123456789abcdef";
    *p++ = '0'; *p++ = 'x'; *p++ = h[(v >> 4) & 15]; *p++ = h[v & 15];
    return p;
}
static char *str(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
static void line2(const char *a, long v) {
    char b[96], *p = str(b, a); p = dec(p, v); *p++ = '\n'; *p = 0; wr(b);
}
static __attribute__((noreturn)) void fail(const char *what, long v) {
    char b[96], *p = str(b, "PRADYOS_SHM FAIL "); p = str(p, what); *p++ = '=';
    p = dec(p, v); *p++ = '\n'; *p = 0; wr(b);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

/* Arms J and L read the raw system-wide count across ONE syscall on a
 * uniprocessor (DDR-1185 §3 residual), through the meter's sampler. */
static unsigned long free_pages(void) {
    unsigned long t, f;
    pm_sample(&t, &f);
    return f;
}
static long mmap6(long va, long prot, long flags, long fd) {
    return nsi6(SYS_MMAP, va, 4096, prot, flags, fd, 0);
}
static int reap(long kid) {
    int st = 0;
    long r = nsi(SYS_WAIT4, kid, (long)&st, 0);
    if (r != kid) fail("wait4", r);
    return st;
}

/* ---- DDR-1178 Amendment 4 (P4): shared file mappings, arms FA-FG ---------
 * The probe is FAT-rooted (main.c). Every arm reads the FILE through a fresh
 * fd, or after the writer is reaped, never through the mapping that wrote it,
 * so a pass needs the bytes on disk, not only in the shared frame. */
static void hexline(const char *a, unsigned v) {
    char b[96], *p = str(b, a); p = hex2(p, v); *p++ = '\n'; *p = 0; wr(b);
}

/* One byte of `path` at `off`, through a new fd. */
static unsigned pread1(const char *path, long off) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDONLY, 0);
    if (fd < 0) fail("f_reopen", fd);
    if (nsi(SYS_LSEEK, fd, off, 0) != off) fail("f_lseek", off);
    unsigned char c = 0;
    long n = nsi(SYS_READ, fd, (long)&c, 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    if (n != 1) fail("f_read", n);
    return c;
}

/* Create `path` with `n` zero bytes; returns the open O_RDWR fd. */
static long make_file(const char *path, long n) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT, 0);
    if (fd < 0) fail("f_create", fd);
    unsigned char z[512];
    for (int i = 0; i < 512; i++) z[i] = 0;
    for (long done = 0; done < n; done += 512)
        if (nsi(SYS_WRITE, fd, (long)z, 512) != 512) fail("f_fill", done);
    return fd;
}

/* DDR-1178 A4.7, arm FH. On fh_arm's stack (probes keep no mutable globals,
 * DDR-826): a different page from the mapping, so B's spin never touches the
 * page whose TLB entry is under test. */
struct fh_state {
    volatile unsigned char *page;
    volatile long go, ack, bplaced, bfail;
};

static int fh_wait(volatile long *v, long want) {
    for (long i = 0; i < FH_SPIN; i++) {
        long x = __atomic_load_n(v, __ATOMIC_ACQUIRE);
        if (x == want) return 1;
        if (x == -1) return 0;                          /* the writer has stopped */
        __asm__ volatile("pause");
    }
    return 0;
}

/* Thread B: two stores per round, waiting between them by spinning with no
 * syscall, so CPU FH_CPU_B makes no CR3 write between the stores. */
__attribute__((noreturn, force_align_arg_pointer)) static void fh_writer(long arg) {
    struct fh_state *f = (struct fh_state *)arg;
    if (nsi(SYS_SCHED_CPU, 1, FH_CPU_B, 0) != 0) f->bfail = 1;
    for (long r = 0; r < FH_ROUNDS && !f->bfail; r++) {
        if (!fh_wait(&f->go, 2 * r + 1)) { f->bfail = 2; break; }
        long on = nsi(SYS_SCHED_CPU, 0, 0, 0);
        f->page[0] = (unsigned char)(0x10 + r);          /* X_r */
        __atomic_store_n(&f->ack, 2 * r + 1, __ATOMIC_RELEASE);
        if (!fh_wait(&f->go, 2 * r + 2)) { f->bfail = 3; break; }
        f->page[0] = (unsigned char)(0x80 + r);          /* Y_r */
        if (on == FH_CPU_B && nsi(SYS_SCHED_CPU, 0, 0, 0) == FH_CPU_B)
            __atomic_add_fetch(&f->bplaced, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&f->ack, 2 * r + 2, __ATOMIC_RELEASE);
    }
    /* A4.11: "finished" replaces the last answer, so the main thread must have seen that first. */
    if (!f->bfail && !fh_wait(&f->go, 2 * FH_ROUNDS + 1)) f->bfail = 4;
    __atomic_store_n(&f->ack, -1, __ATOMIC_RELEASE);
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

/* FH (DDR-1178 A4.7): B on another CPU stores, A msyncs, B stores again,
 * A msyncs again. Without the shootdown B's second store hits a stale TLB
 * entry that already has D, the PTE stays clean, and the write is lost. */
static void fh_arm(void) {
    struct fh_state st = {0}, *f = &st;
    if (nsi(SYS_SCHED_CPU, 1, FH_CPU_A, 0) != 0) fail("fh_pin", FH_CPU_A);
    long hfd = make_file(FH_PATH, 4096);
    long m = nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, hfd, 0);
    if (m < 0) fail("fh_mmap", m);
    f->page = (volatile unsigned char *)m;
    long stk = nsi6(SYS_MMAP, 0, 16384, PROT_RW, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stk < 0) fail("fh_stack", stk);
    long tid = nsi6(SYS_THREAD_CREATE, (long)fh_writer, stk + 16384, (long)f, 0, 0, 0);
    if (tid < 0) fail("fh_thread", tid);
    long lost = 0, aplaced = 0;
    for (long r = 0; r < FH_ROUNDS; r++) {
        __atomic_store_n(&f->go, 2 * r + 1, __ATOMIC_RELEASE);
        if (!fh_wait(&f->ack, 2 * r + 1)) fail("fh_x", f->bfail * 100 + r);
        long on = nsi(SYS_SCHED_CPU, 0, 0, 0);
        long rc = nsi(SYS_MSYNC, m, 4096, MS_SYNC);   /* writes X_r, clears D */
        if (rc != 0) fail("fh_msync1", rc);
        __atomic_store_n(&f->go, 2 * r + 2, __ATOMIC_RELEASE);
        if (r == FH_ROUNDS - 1) {                       /* A4.11: look away, 30 ms, so a lost answer shows */
            volatile const unsigned long *ns = (volatile const unsigned long *)0x00007FFFFFF00000ull;
            for (unsigned long t0 = *ns; *ns - t0 < 30000000u; ) __asm__ volatile("pause");
        }
        if (!fh_wait(&f->ack, 2 * r + 2)) fail("fh_y", f->bfail * 100 + r);
        rc = nsi(SYS_MSYNC, m, 4096, MS_SYNC);        /* must write Y_r */
        if (rc != 0) fail("fh_msync2", rc);
        if (on == FH_CPU_A && nsi(SYS_SCHED_CPU, 0, 0, 0) == FH_CPU_A) aplaced++;
        if (pread1(FH_PATH, 0) != (unsigned)(0x80 + r)) lost++;
    }
    __atomic_store_n(&f->go, 2 * FH_ROUNDS + 1, __ATOMIC_RELEASE);
    if (!fh_wait(&f->ack, -1) || f->bfail) fail("fh_join", f->bfail);
    nsi(SYS_MUNMAP, stk, 0, 0);                         /* B has exited */
    long placed = aplaced < f->bplaced ? aplaced : f->bplaced;
    {
        char b[96], *p = str(b, "PRADYOS_SHM_FH rounds="); p = dec(p, FH_ROUNDS);
        p = str(p, " lost="); p = dec(p, lost);
        p = str(p, " placed="); p = dec(p, placed); *p++ = '\n'; *p = 0; wr(b);
    }
    nsi(SYS_MUNMAP, m, 0, 0);
    nsi(SYS_CLOSE, hfd, 0, 0);
    nsi(SYS_SCHED_CPU, 2, 0, 0);                       /* unpin */
}

/* FI (DDR-1178 A4.8): an orphan's exit write-back. C2's parent C1 is gone
 * before C2 exits, so C2 is reparented to init and init's wait4 does the last
 * mm_put. A positive arm only: it does not reach the reaper, so the A4.8
 * authorization-context fix is not gated by it (S4-8 survived). */
static void fi_arm(void) {
    long hfd = make_file(FI_PATH, 4096);
    nsi(SYS_CLOSE, hfd, 0, 0);
    long c1 = nsi(SYS_FORK, 0, 0, 0);
    if (c1 < 0) fail("fi_fork1", c1);
    if (c1 == 0) {
        long c2 = nsi(SYS_FORK, 0, 0, 0);
        if (c2 == 0) {
            for (int i = 0; i < 50; i++) nsi(SYS_YIELD, 0, 0, 0);   /* let C1 go */
            long cf = nsi(SYS_OPEN, (long)FI_PATH, O_RDWR, 0);
            if (cf < 0) nsi(SYS_EXIT, 2, 0, 0);
            volatile unsigned char *cp = (volatile unsigned char *)
                nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, cf, 0);
            if ((long)cp < 0) nsi(SYS_EXIT, 3, 0, 0);
            cp[0] = 0xf1;
            nsi(SYS_EXIT, 0, 0, 0);                 /* no msync, no munmap */
            for (;;) { }
        }
        nsi(SYS_EXIT, c2 < 0 ? 4 : 0, 0, 0);       /* C1 leaves C2 orphaned */
        for (;;) { }
    }
    if (reap(c1)) fail("fi_c1", 0);
    unsigned v = 0;
    for (int p = 0; p < FI_POLLS && v != 0xf1; p++) {
        for (int i = 0; i < 20; i++) nsi(SYS_YIELD, 0, 0, 0);
        v = pread1(FI_PATH, 0);
    }
    hexline("PRADYOS_SHM_FI orphan=", v);
}

/* FR (DDR-1178 A4.10, #108): the reaper does the last mm_put. The kernel
 * spawned this process, so its parent_pid is 0 and only the reaper takes its
 * zombie. It forks a verifier V first, so V holds no mapping of the file; then
 * it maps the file, stores a byte and exits with neither msync nor munmap. V
 * reads the file back and prints the last two sentinels. Must be the last arm. */
static __attribute__((noreturn)) void fr_arm(void) {
    long hfd = make_file(FR_PATH, 4096);
    nsi(SYS_CLOSE, hfd, 0, 0);
    long vp = nsi(SYS_FORK, 0, 0, 0);
    if (vp < 0) fail("fr_fork", vp);
    if (vp == 0) {
        unsigned v = 0;
        for (int p = 0; p < FI_POLLS && v != 0x9c; p++) {
            for (int i = 0; i < 20; i++) nsi(SYS_YIELD, 0, 0, 0);
            v = pread1(FR_PATH, 0);
        }
        hexline("PRADYOS_SHM_FR reaper=", v);
        wr("PRADYOS_SHM_DONE\n");
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    long cf = nsi(SYS_OPEN, (long)FR_PATH, O_RDWR, 0);
    if (cf < 0) fail("fr_open", cf);
    volatile unsigned char *cp = (volatile unsigned char *)
        nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, cf, 0);
    if ((long)cp < 0) fail("fr_mmap", (long)cp);
    cp[0] = 0x9c;
    nsi(SYS_EXIT, 0, 0, 0);                         /* no msync, no munmap */
    for (;;) { }
}

/* FJ (DDR-1178 A4.8): a mapped file may not grow by write(2); a write inside
 * its mapped size is still allowed. */
static void fj_arm(void) {
    long jfd = make_file(FJ_PATH, 4096);
    long m = nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, jfd, 0);
    if (m < 0) fail("fj_mmap", m);
    unsigned char b = 0x5a;
    if (nsi(SYS_LSEEK, jfd, 4096, 0) != 4096) fail("fj_lseek", 4096);
    long grow = nsi(SYS_WRITE, jfd, (long)&b, 1);
    if (nsi(SYS_LSEEK, jfd, 0, 0) != 0) fail("fj_lseek", 0);
    long inplace = nsi(SYS_WRITE, jfd, (long)&b, 1);
    {
        char o[96], *p = str(o, "PRADYOS_SHM_FJ grow="); p = dec(p, grow);
        p = str(p, " inplace="); p = dec(p, inplace); *p++ = '\n'; *p = 0; wr(o);
    }
    nsi(SYS_MUNMAP, m, 0, 0);
    nsi(SYS_CLOSE, jfd, 0, 0);
}

static void file_arms(void) {
    /* FA: msync writes a dirty page to the file. */
    long ffd = make_file(F_PATH, 8192);
    volatile unsigned char *fp = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 8192, PROT_RW, MAP_SHARED, ffd, 0);
    if ((long)fp < 0) fail("fa_mmap", (long)fp);
    fp[4096] = 0xa1;
    long r = nsi(SYS_MSYNC, (long)fp, 8192, MS_SYNC);
    if (r != 0) fail("fa_msync", r);
    hexline("PRADYOS_SHM_FA msync=", pread1(F_PATH, 4096));

    /* FB: the same page, dirtied again after that write-back. Passes only if
     * write-back cleared D and dropped the TLB entry (A4.4 step 2). */
    fp[4096] = 0xb2;
    r = nsi(SYS_MSYNC, (long)fp, 8192, MS_ASYNC);
    if (r != 0) fail("fb_msync", r);
    hexline("PRADYOS_SHM_FB redirty=", pread1(F_PATH, 4096));

    /* FC: a second, independent mmap of the file sees the first one's store
     * with no write-back: one object per file. */
    long f2 = nsi(SYS_OPEN, (long)F_PATH, O_RDWR, 0);
    if (f2 < 0) fail("fc_open", f2);
    volatile unsigned char *fq = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 8192, PROT_RW, MAP_SHARED, f2, 0);
    if ((long)fq < 0) fail("fc_mmap", (long)fq);
    fp[0] = 0xc3;
    hexline("PRADYOS_SHM_FC shared=", fq[0]);
    nsi(SYS_MUNMAP, (long)fq, 0, 0);
    nsi(SYS_CLOSE, f2, 0, 0);

    /* FD: munmap writes back, with no msync. */
    fp[4097] = 0xd4;
    nsi(SYS_MUNMAP, (long)fp, 0, 0);
    hexline("PRADYOS_SHM_FD munmap=", pread1(F_PATH, 4097));
    nsi(SYS_CLOSE, ffd, 0, 0);

    /* FE: a child maps the file, stores and exits with neither msync nor
     * munmap; its address space is released when it is reaped. */
    long ek = nsi(SYS_FORK, 0, 0, 0);
    if (ek < 0) fail("fe_fork", ek);
    if (ek == 0) {
        long cf = nsi(SYS_OPEN, (long)F_PATH, O_RDWR, 0);
        if (cf < 0) nsi(SYS_EXIT, 2, 0, 0);
        volatile unsigned char *cp = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 8192, PROT_RW, MAP_SHARED, cf, 0);
        if ((long)cp < 0) nsi(SYS_EXIT, 3, 0, 0);
        cp[4098] = 0xe5;
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    int est = reap(ek);
    hexline("PRADYOS_SHM_FE exit=", est ? 0 : pread1(F_PATH, 4098));

    /* FF: the refusals of A4.2. */
    long frej = 0;
    long ro = nsi(SYS_OPEN, (long)F_PATH, O_RDONLY, 0);
    if (ro < 0) fail("ff_open", ro);
    long rr = nsi6(SYS_MMAP, 0, 8192, PROT_RW, MAP_SHARED, ro, 0);
    if (rr == -EACCES) frej++;
    else if (rr >= 0) nsi(SYS_MUNMAP, rr, 0, 0);
    nsi(SYS_CLOSE, ro, 0, 0);
    long fw = nsi(SYS_OPEN, (long)F_PATH, O_RDWR, 0);
    if (fw < 0) fail("ff_open2", fw);
    if (nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, fw, 8192) == -EINVAL) frej++;
    volatile unsigned char *fr = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 8192, PROT_RW, MAP_SHARED, fw, 0);
    if ((long)fr < 0) fail("ff_mmap", (long)fr);
    if (nsi(SYS_FTRUNCATE, fw, 4096, 0) == -EBUSY) frej++;
    long tr = nsi(SYS_OPEN, (long)F_PATH, O_RDWR | O_TRUNC, 0);
    if (tr == -EBUSY) frej++;
    else if (tr >= 0) nsi(SYS_CLOSE, tr, 0, 0);
    if (nsi(SYS_UNLINK, (long)F_PATH, 0, 0) == -EBUSY) frej++;
    if (nsi(SYS_RENAME, (long)F_PATH, (long)"/SHMREN.BIN", 0) == -EBUSY) frej++;
    if (nsi(SYS_MSYNC, (long)fr, 8192, MS_SYNC | MS_INVALIDATE) == -EINVAL) frej++;
    if (nsi(SYS_MSYNC, 0x8E00F00000L, 4096, MS_SYNC) == -ENOMEM) frej++;
    line2("PRADYOS_SHM_FF rejects=", frej);
    nsi(SYS_MUNMAP, (long)fr, 0, 0);
    nsi(SYS_CLOSE, fw, 0, 0);

    /* FG: every cycle's object goes at its last detach. */
    long gfd = make_file(FG_PATH, 4096);
    nsi(SYS_CLOSE, gfd, 0, 0);
    long opened = 0;
    for (int c = 0; c < FG_CYCLES; c++) {
        long g = nsi(SYS_OPEN, (long)FG_PATH, O_RDWR, 0);
        if (g < 0) break;
        volatile unsigned char *gp = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, g, 0);
        if ((long)gp < 0) { nsi(SYS_CLOSE, g, 0, 0); break; }
        opened++;
        gp[0] = (unsigned char)c;
        nsi(SYS_MUNMAP, (long)gp, 0, 0);
        nsi(SYS_CLOSE, g, 0, 0);
    }
    {
        char b[96], *p = str(b, "PRADYOS_SHM_FG cycles="); p = dec(p, FG_CYCLES);
        p = str(p, " opened="); p = dec(p, opened); *p++ = '\n'; *p = 0; wr(b);
    }

    fh_arm();                   /* DDR-1178 A4.7 */
    fi_arm();                   /* DDR-1178 A4.8 */
    fj_arm();
}

/* One arm-C trial: CYCLES x (mmap, fork, child write+exit, wait, munmap). The
 * free-page drop is taken by pm_measure (DDR-1185), not here. */
static long loop_run(void *ctx) {
    long flags = *(long *)ctx;
    for (long i = 0; i < CYCLES; i++) {
        long r = mmap6((long)LOOP_VA, PROT_RW, flags, -1);
        if (r != (long)LOOP_VA) fail("loop_mmap", r);
        long k = nsi(SYS_FORK, 0, 0, 0);
        if (k < 0) fail("loop_fork", k);
        if (k == 0) {
            *(volatile unsigned char *)LOOP_VA = 0x33;
            nsi(SYS_EXIT, 0, 0, 0);
            for (;;) { }
        }
        reap(k);
        nsi(SYS_MUNMAP, (long)LOOP_VA, 4096, 0);
    }
    return CYCLES;                      /* one forked tcb per cycle */
}
static void line_pm(const char *a, const struct pm_result *r) {
    char b[160], *p = str(b, a);
    p = str(p, " trials="); p = dec(p, r->trials);
    p = str(p, " rej_pre="); p = dec(p, r->rej_pre);
    p = str(p, " rej_post="); p = dec(p, r->rej_post);
    p = str(p, " rej_procs="); p = dec(p, r->rej_procs);
    *p++ = '\n'; *p = 0; wr(b);
}

/* Arm Q trial (P3): Q_CYCLES x (shm_open, ftruncate, mmap, write, close while
 * mapped, read back, munmap). Creates no tcb. A trial re-runs the loop, so
 * opened is reset each time and ok only ever drops. */
struct q_ctx { long opened, ok; };
static long q_run(void *ctx) {
    struct q_ctx *c = (struct q_ctx *)ctx;
    c->opened = 0;
    for (long i = 0; i < Q_CYCLES; i++) {
        long fd = nsi(SYS_SHM_OPEN, SHM_ANON, O_RDWR, 0);
        if (fd < 0) break;
        c->opened++;
        if (nsi(SYS_FTRUNCATE, fd, 4 * 4096, 0) != 0) { c->ok = 0; break; }
        volatile unsigned char *q = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 4 * 4096, PROT_RW, MAP_SHARED, fd, 0);
        if ((long)q < 0) { c->ok = 0; break; }
        q[3 * 4096] = (unsigned char)i;
        nsi(SYS_CLOSE, fd, 0, 0);
        if (q[3 * 4096] != (unsigned char)i) c->ok = 0;
        nsi(SYS_MUNMAP, (long)q, 0, 0);
    }
    return 0;
}

/* Arm M trial: a child creates a segment, never attaches or RMIDs it, and
 * exits; the parent reaps it. One forked tcb. */
static long m_run(void *ctx) {
    (void)ctx;
    long mk = nsi(SYS_FORK, 0, 0, 0);
    if (mk < 0) fail("m_fork", mk);
    if (mk == 0) {
        long m = nsi(SYS_SHMGET, IPC_PRIVATE, SEG_PAGES * 4096, 0);
        nsi(SYS_EXIT, m < 0 ? 4 : 0, 0, 0);
        for (;;) { }
    }
    if (reap(mk) != 0) fail("m_child", -1);
    return 1;
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    long r = mmap6((long)SHM_VA, PROT_RW, MAP_SHARED | MAP_ANON, -1);
    if (r != (long)SHM_VA) fail("mmap", r);
    r = mmap6((long)PRIV_VA, PROT_RW, MAP_PRIVATE | MAP_ANON, -1);
    if (r != (long)PRIV_VA) fail("mmap_priv", r);
    volatile unsigned char *sh = (volatile unsigned char *)SHM_VA;
    volatile unsigned char *pv = (volatile unsigned char *)PRIV_VA;
    *sh = 0x11; *pv = 0x11;

    long kid = nsi(SYS_FORK, 0, 0, 0);
    if (kid < 0) fail("fork", kid);
    if (kid == 0) {
        *sh = 0x22; *pv = 0x22;
        long u = nsi(SYS_MUNMAP, (long)SHM_VA, 4096, 0);
        nsi(SYS_EXIT, u == 0 ? 0 : 7, 0, 0);
        for (;;) { }
    }
    int kst = reap(kid);

    char b[96], *p;
    unsigned a = *sh, pb = *pv;
    p = str(b, "PRADYOS_SHM_A shared="); p = hex2(p, a); *p++ = '\n'; *p = 0; wr(b);
    p = str(b, "PRADYOS_SHM_B private="); p = hex2(p, pb); *p++ = '\n'; *p = 0; wr(b);
    line2("PRADYOS_SHM_F child_munmap_ok=", kst == 0);
    nsi(SYS_MUNMAP, (long)SHM_VA, 4096, 0);
    nsi(SYS_MUNMAP, (long)PRIV_VA, 4096, 0);

    if (a == 0x22) {
        /* DDR-1185: each loop's drop comes from a trial with no foreign page
         * traffic around it. Inconclusive (no clean trial) is leaked_ok=0. */
        struct pm_result rpv, rsh;
        long fpv = MAP_PRIVATE | MAP_ANON, fsh = MAP_SHARED | MAP_ANON;
        int okpv = pm_measure(loop_run, &fpv, &rpv);
        int oksh = pm_measure(loop_run, &fsh, &rsh);
        /* A baseline below zero is still taken as zero (CI run 39516558534:
         * private=-225, shared=0, before the meter): it can only subtract
         * less, so a real per-cycle shared leak (>= 256) still fails. */
        long drop = rsh.drop - (rpv.drop > 0 ? rpv.drop : 0);
        p = str(b, "PRADYOS_SHM_C cycles="); p = dec(p, CYCLES);
        p = str(p, " leaked_ok="); p = dec(p, okpv && oksh && drop < LEAK_BOUND);
        *p++ = '\n'; *p = 0; wr(b);
        line2("[shm] free_pages drop private=", rpv.drop);
        line2("[shm] free_pages drop shared=", rsh.drop);
        line_pm("[shm] C meter private", &rpv);
        line_pm("[shm] C meter shared", &rsh);
        line2("[shm] C conclusive=", okpv && oksh);
    }

    if (a == 0x22) {
        r = mmap6((long)MPR_VA, PROT_RW, MAP_SHARED | MAP_ANON, -1);
        if (r != (long)MPR_VA) fail("mpr_mmap", r);
        volatile unsigned char *mp = (volatile unsigned char *)MPR_VA;
        *mp = 0x11;
        r = nsi(SYS_MPROTECT, (long)MPR_VA, 4096, PROT_RW);
        if (r != 0) fail("mprotect", r);
        long k = nsi(SYS_FORK, 0, 0, 0);
        if (k < 0) fail("mpr_fork", k);
        if (k == 0) {
            *mp = 0x44;
            nsi(SYS_EXIT, 0, 0, 0);
            for (;;) { }
        }
        reap(k);
        p = str(b, "PRADYOS_SHM_E mprotect_shared="); p = hex2(p, *mp); *p++ = '\n'; *p = 0; wr(b);
        nsi(SYS_MUNMAP, (long)MPR_VA, 4096, 0);
    }

    long rejects = 0;
    if (mmap6((long)SHM_VA, PROT_RW, MAP_SHARED, 0) == -EINVAL) rejects++;
    if (mmap6((long)SHM_VA, PROT_RW, MAP_SHARED | MAP_PRIVATE | MAP_ANON, -1) == -EINVAL) rejects++;
    if (mmap6((long)SHM_VA, PROT_RWX, MAP_SHARED | MAP_ANON, -1) == -EINVAL) rejects++;
    line2("PRADYOS_SHM_D rejects=", rejects);

    /* ---- P2 (DDR-1178 Amendment 2): SysV shared memory, IPC_PRIVATE only ---- */
    /* I's child is forked BEFORE the segment exists, so its capability table
     * never receives the shmid: it can only learn the number, through C. */
    volatile long *C = (volatile long *)COMM_VA;
    if (mmap6((long)COMM_VA, PROT_RW, MAP_SHARED | MAP_ANON, -1) != (long)COMM_VA)
        fail("comm_mmap", -1);
    C[0] = C[1] = C[2] = C[3] = 0;
    long early = nsi(SYS_FORK, 0, 0, 0);
    if (early < 0) fail("i_fork", early);
    if (early == 0) {
        while (!C[0]) nsi(SYS_YIELD, 0, 0, 0);
        long forged = 0;
        if (nsi(SYS_SHMAT, C[1], 0, 0) >= 0) forged++;          /* the real id   */
        for (long gen = 1; gen <= 4; gen++)                       /* every guess   */
            for (long slot = 0; slot < 64; slot++)
                if (nsi(SYS_SHMAT, (gen << 6) | slot, 0, 0) >= 0) forged++;
        C[2] = forged;
        C[3] = 1;
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }

    /* G: a key is a namespace; only IPC_PRIVATE is accepted. */
    line2("PRADYOS_SHM_G key=", nsi(SYS_SHMGET, 0x1234, 4096, 0));

    /* H: shared through the segment across a fork made after shmget. */
    long id = nsi(SYS_SHMGET, IPC_PRIVATE, SEG_PAGES * 4096, 0);
    if (id < 0) fail("shmget", id);
    volatile unsigned char *hp = (volatile unsigned char *)nsi(SYS_SHMAT, id, 0, 0);
    if ((long)hp < 0) fail("shmat", (long)hp);
    hp[0] = 0x55;
    long hk = nsi(SYS_FORK, 0, 0, 0);
    if (hk < 0) fail("h_fork", hk);
    if (hk == 0) {
        volatile unsigned char *q = (volatile unsigned char *)nsi(SYS_SHMAT, id, 0, 0);
        if ((long)q < 0) nsi(SYS_EXIT, 2, 0, 0);
        /* Through the INHERITED mapping: a fresh shmat maps the frames writable
         * whatever fork does, so writing via q passed with fork COWing (S2-2). */
        hp[0] = 0x66;
        nsi(SYS_SHMDT, (long)q, 0, 0);   /* J must not depend on the exit path */
        nsi(SYS_SHMDT, (long)hp, 0, 0);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    reap(hk);
    {
        char b[96], *p = str(b, "PRADYOS_SHM_H shared="); p = hex2(p, hp[0]);
        *p++ = '\n'; *p = 0; wr(b);
    }

    /* I: the early child holds the number, not the capability. */
    C[1] = id;
    C[0] = 1;
    reap(early);
    line2("PRADYOS_SHM_I forged=", C[3] ? C[2] : -1);

    /* J: IPC_RMID marks; a new attach is -EIDRM; the last detach frees. */
    if (nsi(SYS_SHMCTL, id, IPC_RMID, 0) != 0) fail("rmid", -1);
    long eidrm = nsi(SYS_SHMAT, id, 0, 0);
    if (hp[0] != 0x66) fail("j_mapping_lost", hp[0]);
    unsigned long jf0 = free_pages();
    if (nsi(SYS_SHMDT, (long)hp, 0, 0) != 0) fail("shmdt", -1);
    long jgain = (long)free_pages() - (long)jf0;
    {
        char b[96], *p = str(b, "PRADYOS_SHM_J eidrm="); p = dec(p, eidrm);
        p = str(p, " freed_ok="); p = dec(p, jgain >= RECLAIM_MIN);
        *p++ = '\n'; *p = 0; wr(b);
    }

    /* K: SHM_RDONLY really is read-only, and mprotect cannot undo it. */
    long id2 = nsi(SYS_SHMGET, IPC_PRIVATE, 4096, 0);
    if (id2 < 0) fail("shmget2", id2);
    long kk = nsi(SYS_FORK, 0, 0, 0);
    if (kk < 0) fail("k_fork", kk);
    if (kk == 0) {
        volatile unsigned char *q = (volatile unsigned char *)nsi(SYS_SHMAT, id2, 0, SHM_RDONLY);
        if ((long)q < 0) nsi(SYS_EXIT, 3, 0, 0);
        q[0] = 0x77;                    /* must fault: the child dies here */
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    int kkst = reap(kk);
    long kro = nsi(SYS_SHMAT, id2, 0, SHM_RDONLY);
    if (kro < 0) fail("shmat_ro", kro);
    long kmp = nsi(SYS_MPROTECT, kro, 4096, PROT_RW);
    {
        char b[96], *p = str(b, "PRADYOS_SHM_K ro_faulted="); p = dec(p, kkst != 0 && kkst != 3);
        p = str(p, " ro_mprotect="); p = dec(p, kmp);
        *p++ = '\n'; *p = 0; wr(b);
    }
    nsi(SYS_SHMDT, kro, 0, 0);
    nsi(SYS_SHMCTL, id2, IPC_RMID, 0);

    /* L: a child that exits still attached is a detach (the exit path). */
    long id3 = nsi(SYS_SHMGET, IPC_PRIVATE, SEG_PAGES * 4096, 0);
    if (id3 < 0) fail("shmget3", id3);
    long la = nsi(SYS_SHMAT, id3, 0, 0);
    if (la < 0) fail("shmat3", la);
    long lk = nsi(SYS_FORK, 0, 0, 0);
    if (lk < 0) fail("l_fork", lk);
    if (lk == 0) {
        *(volatile unsigned char *)la = 0x11;   /* inherited attachment, no shmdt */
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    reap(lk);
    unsigned long lf0 = free_pages();
    nsi(SYS_SHMCTL, id3, IPC_RMID, 0);
    nsi(SYS_SHMDT, la, 0, 0);
    line2("PRADYOS_SHM_L nattch_fork=", (long)free_pages() - (long)lf0 >= RECLAIM_MIN);

    /* M: a segment nobody attached and nobody RMID'd goes when its last
     * holder (the child that created it) is gone. The window spans a fork,
     * the child's run and exit and the reap, so other processes run in it:
     * the drop comes from pm_measure (DDR-1185). Inconclusive is red. */
    struct pm_result rm;
    int okm = pm_measure(m_run, 0, &rm);
    line2("PRADYOS_SHM_M reclaimed=", okm && rm.drop < RECLAIM_MIN);
    line2("[shm] M drop=", rm.drop);
    line_pm("[shm] M meter", &rm);

    /* T (DDR-1178 A2.4): a removed segment's shmid must not reach the next
     * segment created in its slot. t1 is removed before any attach, so it is
     * reclaimed at once; the lowest free slot is taken first, so without the
     * dead-slot rule t2 lands in t1's slot and shmat(t1) maps t2 (stale=153). */
    long t1 = nsi(SYS_SHMGET, IPC_PRIVATE, 4096, 0);
    if (t1 < 0) fail("t_shmget1", t1);
    if (nsi(SYS_SHMCTL, t1, IPC_RMID, 0) != 0) fail("t_rmid1", -1);
    long t2 = nsi(SYS_SHMGET, IPC_PRIVATE, 4096, 0);
    if (t2 < 0) fail("t_shmget2", t2);
    volatile unsigned char *tp = (volatile unsigned char *)nsi(SYS_SHMAT, t2, 0, 0);
    if ((long)tp < 0) fail("t_shmat2", (long)tp);
    tp[0] = 0x99;
    long tstale = nsi(SYS_SHMAT, t1, 0, 0);
    if (tstale >= 0) {
        long byte = ((volatile unsigned char *)tstale)[0];
        nsi(SYS_SHMDT, tstale, 0, 0);
        tstale = byte;
    }
    nsi(SYS_SHMDT, (long)tp, 0, 0);
    nsi(SYS_SHMCTL, t2, IPC_RMID, 0);
    line2("PRADYOS_SHM_T stale=", tstale);

    /* ---- P3 (DDR-1178 Amendment 3): shm_open(SHM_ANON), fd-held objects ---- */
    /* N: the fd names the object, and off selects the page. */
    long nfd = nsi(SYS_SHM_OPEN, SHM_ANON, O_RDWR | O_CREAT, 0600);
    if (nfd < 0) fail("shm_open", nfd);
    if (nsi(SYS_FTRUNCATE, nfd, 2 * 4096, 0) != 0) fail("n_ftruncate", -1);
    volatile unsigned char *np = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 2 * 4096, PROT_RW, MAP_SHARED, nfd, 0);
    if ((long)np < 0) fail("n_mmap", (long)np);
    np[4096] = 0x55;
    long nk = nsi(SYS_FORK, 0, 0, 0);
    if (nk < 0) fail("n_fork", nk);
    if (nk == 0) {
        volatile unsigned char *q = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, nfd, 4096);
        if ((long)q < 0) nsi(SYS_EXIT, 2, 0, 0);
        if (q[0] != 0x55) nsi(SYS_EXIT, 3, 0, 0);   /* off ignored: page 0 */
        q[0] = 0x66;
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    int nkst = reap(nk);
    {
        char b[96], *p = str(b, "PRADYOS_SHM_N fdshared="); p = hex2(p, nkst ? 0 : np[4096]);
        *p++ = '\n'; *p = 0; wr(b);
    }
    nsi(SYS_MUNMAP, (long)np, 0, 0);

    /* O: no names (D1(c)), and only O_RDWR. */
    long orej = 0;
    if (nsi(SYS_SHM_OPEN, (long)"/pradyos", O_RDWR | O_CREAT, 0600) == -EACCES) orej++;
    if (nsi(SYS_SHM_OPEN, 0, O_RDWR | O_CREAT, 0600) == -EACCES) orej++;
    if (nsi(SYS_SHM_OPEN, SHM_ANON, O_RDONLY, 0600) == -EINVAL) orej++;
    if (nsi(SYS_SHM_OPEN, SHM_ANON, O_RDWR | 0x400, 0600) == -EINVAL) orej++;
    line2("PRADYOS_SHM_O rejects=", orej);

    /* P: the size is set exactly once, and mappings stay inside it. */
    long prej = 0;
    long pfd = nsi(SYS_SHM_OPEN, SHM_ANON, O_RDWR, 0);
    if (pfd < 0) fail("p_open", pfd);
    if (nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, pfd, 0) == -EINVAL) prej++;
    if (nsi(SYS_FTRUNCATE, pfd, 0, 0) == -EINVAL) prej++;
    if (nsi(SYS_FTRUNCATE, pfd, 257L * 4096, 0) == -EINVAL) prej++;
    if (nsi(SYS_FTRUNCATE, pfd, 4096, 0) != 0) fail("p_ftruncate", -1);
    if (nsi(SYS_FTRUNCATE, pfd, 2 * 4096, 0) == -EINVAL) prej++;
    if (nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, pfd, 4096) == -EINVAL) prej++;
    if (nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_PRIVATE, pfd, 0) == -EINVAL) prej++;
    /* CodeRabbit 4443548860: a length that wraps npages to 0 is refused, not
     * mapped as an empty area holding a leaked attach. */
    if (nsi6(SYS_MMAP, 0, -1L, PROT_RW, MAP_SHARED, pfd, 0) == -EINVAL) prej++;
    line2("PRADYOS_SHM_P rejects=", prej);
    nsi(SYS_CLOSE, pfd, 0, 0);

    /* Q: close while mapped keeps the object; the last detach frees it. The
     * Q_CYCLES loop is a long multi-syscall window, so its drop comes from
     * pm_measure (DDR-1185); inconclusive is red. */
    struct q_ctx qc = { 0, 1 };
    struct pm_result rq;
    int okq = pm_measure(q_run, &qc, &rq);
    {
        char b[96], *p = str(b, "PRADYOS_SHM_Q cycles="); p = dec(p, Q_CYCLES);
        p = str(p, " opened="); p = dec(p, qc.opened);
        p = str(p, " leaked_ok="); p = dec(p, okq && qc.ok && rq.drop < LEAK_BOUND);
        *p++ = '\n'; *p = 0; wr(b);
        line2("[shm] P3 free_pages drop=", rq.drop);
        line_pm("[shm] Q meter", &rq);
    }

    /* R: the child's inherited fd alone keeps the object (fd_clone holds). */
    long rfd = nsi(SYS_SHM_OPEN, SHM_ANON, O_RDWR, 0);
    if (rfd < 0) fail("r_open", rfd);
    if (nsi(SYS_FTRUNCATE, rfd, 4096, 0) != 0) fail("r_ftruncate", -1);
    volatile unsigned char *rp = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, rfd, 0);
    if ((long)rp < 0) fail("r_mmap", (long)rp);
    rp[0] = 0x77;
    nsi(SYS_MUNMAP, (long)rp, 0, 0);            /* no mapping is inherited */
    C[0] = C[2] = 0;
    long rk = nsi(SYS_FORK, 0, 0, 0);
    if (rk < 0) fail("r_fork", rk);
    if (rk == 0) {
        while (!C[0]) nsi(SYS_YIELD, 0, 0, 0);
        volatile unsigned char *q = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, rfd, 0);
        C[2] = (long)q < 0 ? 0 : q[0];
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    nsi(SYS_CLOSE, rfd, 0, 0);                  /* the parent's hold goes first */
    C[0] = 1;
    reap(rk);
    {
        char b[96], *p = str(b, "PRADYOS_SHM_R child_hold="); p = hex2(p, (unsigned)C[2]);
        *p++ = '\n'; *p = 0; wr(b);
    }

    /* S: a dup2'd entry is a holder of its own. */
    long sfd = nsi(SYS_SHM_OPEN, SHM_ANON, O_RDWR, 0);
    if (sfd < 0) fail("s_open", sfd);
    if (nsi(SYS_FTRUNCATE, sfd, 4096, 0) != 0) fail("s_ftruncate", -1);
    volatile unsigned char *sp = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, sfd, 0);
    if ((long)sp < 0) fail("s_mmap", (long)sp);
    sp[0] = 0x88;
    nsi(SYS_MUNMAP, (long)sp, 0, 0);
    if (nsi(SYS_DUP2, sfd, 20, 0) != 20) fail("s_dup2", -1);
    nsi(SYS_CLOSE, sfd, 0, 0);
    volatile unsigned char *sq = (volatile unsigned char *)nsi6(SYS_MMAP, 0, 4096, PROT_RW, MAP_SHARED, 20, 0);
    {
        char b[96], *p = str(b, "PRADYOS_SHM_S dup_hold="); p = hex2(p, (long)sq < 0 ? 0 : sq[0]);
        *p++ = '\n'; *p = 0; wr(b);
    }
    if ((long)sq >= 0) nsi(SYS_MUNMAP, (long)sq, 0, 0);
    nsi(SYS_CLOSE, 20, 0, 0);

    file_arms();
    fr_arm();      /* never returns: its verifier prints FR and PRADYOS_SHM_DONE */
}
