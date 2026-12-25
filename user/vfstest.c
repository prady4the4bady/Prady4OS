/* user/vfstest.c -- DDR-1213 P1 (C2.2): open file descriptions, gate
 * smoke-vfs. Rooted on the default mount (FAT32). Each arm prints one line;
 * the probe REPORTS and the gate JUDGES (DDR-1020); each line is one write(2)
 * (DDR-1056).
 *
 *   O1  dup2, then one byte through each fd: both fds report offset 2 and the
 *       file holds "ab". Private copies give offset 1 on each and "b".
 *   O2  the same across fork: the child writes "c", the parent waits until
 *       the shared offset reads 1 and writes "p"; the child exits once the
 *       offset reads 2. Result: offset 2 and "cp". Nothing is closed before
 *       both writes, so O2 does not depend on close order (V3 is O4's).
 *       Private copies never see the other side's offset: each wait gives up
 *       after 3 s and the result is "p".
 *   O3  FAT32 size: 100 bytes written through one fd, then a read of the whole
 *       file through its dup returns all 100 bytes. A private copy holds the
 *       size 0 it had at dup time, and FAT32 clamps reads to it (got=0).
 *   O4  a forked child closes its fd and exits; the parent's fd (same
 *       description) still reads the 3 bytes and writes 1. A description freed
 *       by the first close fails here (mutant V3).
 *
 * On the tree before P1, O1, O2 and O3 fail; O4 passes there (it guards the
 * reference count P1 adds, and V3 shows it is not vacuous).
 *
 * DDR-1213 P2b (P2b.1): the inode table. The probe is spawned twice, rooted
 * on FAT32 (VFSTEST, which also runs O1 to O4) and on SFS (VFSTEST2); each
 * asks SYS_PCACHE_PROBE's FSKIND and runs that filesystem's arms:
 *   FAT32: I1 I2 I3 I4 I4b I7 I11 I13 I14     SFS: I1b I2 I5
 * Before each read that must come from the device, every clean cached page of
 * the mount is dropped (DISCARD), so a cache hit cannot hide a freed or
 * reused block. The probe is sovereign for those probe ops only.
 *
 * DDR-1213 P3.1: the name cache, on both mounts (D1S, D2S, D3S on SFS):
 *   D1  open a file once, watch it (NCWATCH), then 100 open/read/close
 *       cycles: ok is hits + lookups == 100 with at most 5 lookups.
 *   D2  an open of a missing name fails, a create of it succeeds, and a
 *       plain open of it then succeeds (a stale negative entry fails it).
 *   D3  b is open, so the cache holds b and b's inode survives; rename a
 *       over b; an open of b reads a's bytes.
 *
 * DDR-1213 P4.1: mount points. M1 to M3C run in a third instance (VFSTEST3,
 * P4.2) on the system root, sovereign since P4.5 (argv[1] "M"), which the
 * DDR-967 wait covers; M4 runs in the SFS-rooted run; M5 in a fourth,
 * VFSTEST4, not sovereign (argv[1] "N").
 *   M1  /fat/HELLO.TXT reads /HELLO.TXT's bytes; /sfs/m1.txt, created
 *       through the prefix, is listed in /sfs and not in /.
 *   M2  rename /sfs/m1.txt to /fat/M1.TXT is -EXDEV; the source stays.
 *   M3  /sfs/../HELLO.TXT is the root's file; /sfs/d3/../m1.txt is SFS's.
 *   M3B /sfs/../../HELLO.TXT is the root's file too (P4.4).
 *   M3C //sfs/m1.txt and five /sfs hops with four .. are SFS's m1.txt.
 *   M5  not sovereign: /sfs/FILE0 does not open, no routing (P4.5).
 *   M4  on an SFS root, /fat/HELLO.TXT does not open (no routing).
 *
 * DDR-1213 P5.1: hard links. L4 runs on FAT32 (-EPERM); L1 to L3 and L5 to
 * L9 on SFS. n is st_nlink from fstat. */
#include "pradyos.h"

#define O_RDWR    0x2
#define O_CREAT   0x40
#define O_TRUNC   0x200
#define PC_DISCARD 1
#define PC_DIRTY   2
#define PC_FSKIND  4
#define PC_FREE    5
#define PC_NCWATCH 6           /* DDR-1213 P3.1 */
#define PC_NCLOOK  7
#define PC_NCHIT   8
#ifndef SEEK_END
#define SEEK_END 2
#endif
#ifndef SYS_LINK
#define SYS_LINK 132            /* DDR-1213 P5.1 */
#endif
#ifndef SYS_GETDENTS
#define SYS_GETDENTS 66        /* DDR-742 */
#endif
#define SEEK_SET  0
#define SEEK_CUR  1

#define nsi pradyos_syscall

/* One line: up to four "text value" pairs, then a newline, in one write. A
 * text pair with value NONE prints the text only. */
#define NONE (-999999)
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
    buf[n++] = ' ';                 /* DDR-1213 P5.4: the last value ends */
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    say("VFSTEST FAIL: ", NONE, why, v, 0, 0, 0, 0);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

static long open_new(const char *path) {
    /* DDR-1222 A1 item 12: SYS_OPEN honours the mode; W1 expects 0644. */
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        fail("open ", fd);
    return fd;
}

/* Read the whole file through a fresh open, so the result is what the file
 * holds, not what one description thinks. Returns the byte count. */
static long slurp(const char *path, char *buf, long max) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR, 0);
    if (fd < 0)
        fail("reopen ", fd);
    long n = nsi(SYS_READ, fd, (long)buf, max);
    nsi(SYS_CLOSE, fd, 0, 0);
    return n;
}

/* The file's bytes as one printable token, "-" when empty. */
static void token(const char *b, long n, char *out) {
    long k = 0;
    for (; k < n && k < 15; k++) out[k] = (b[k] >= 0x21 && b[k] <= 0x7e) ? b[k] : '?';
    if (k == 0) out[k++] = '-';
    out[k] = 0;
}

static long child_wait(long pid) {
    int status = 0;
    long w = nsi(SYS_WAIT4, pid, (long)&status, 0);
    return w == pid ? status : -1;
}

static void arm_o1(void) {
    static const char path[] = "/VFSO1.TXT";
    long a = open_new(path);
    long b = nsi(SYS_DUP2, a, 20, 0);
    if (b != 20)
        fail("O1 dup2 ", b);
    long wa = nsi(SYS_WRITE, a, (long)"a", 1);
    long wb = nsi(SYS_WRITE, b, (long)"b", 1);
    long oa = nsi(SYS_LSEEK, a, 0, SEEK_CUR);
    long ob = nsi(SYS_LSEEK, b, 0, SEEK_CUR);
    nsi(SYS_CLOSE, a, 0, 0);
    nsi(SYS_CLOSE, b, 0, 0);
    char buf[32], tok[16];
    long n = slurp(path, buf, sizeof buf);
    token(buf, n, tok);
    if (wa != 1 || wb != 1)
        fail("O1 write ", wa * 10 + wb);
    say("PRADYOS_VFS_O1 off1=", oa, " off2=", ob, " len=", n, 0, 0);
    say("PRADYOS_VFS_O1D ", NONE, tok, NONE, 0, 0, 0, 0);
}

struct ts { long sec, nsec; };

/* Wait (at most 3 s) until fd's offset reads `want`. Returns 1 when it did. */
static int wait_off(long fd, long want) {
    struct ts t = { 0, 10000000L };                 /* 10 ms */
    for (int i = 0; i < 300; i++) {
        if (nsi(SYS_LSEEK, fd, 0, SEEK_CUR) == want)
            return 1;
        nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
    }
    return 0;
}

static void arm_o2(void) {
    static const char path[] = "/VFSO2.TXT";
    long fd = open_new(path);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid < 0)
        fail("O2 fork ", pid);
    if (pid == 0) {
        long w = nsi(SYS_WRITE, fd, (long)"c", 1);
        wait_off(fd, 2);                            /* the parent has written */
        nsi(SYS_EXIT, w == 1 ? 0 : 1, 0, 0);
        for (;;) { }
    }
    int saw = wait_off(fd, 1);                      /* the child has written */
    long wp = nsi(SYS_WRITE, fd, (long)"p", 1);
    long off = nsi(SYS_LSEEK, fd, 0, SEEK_CUR);
    long st = child_wait(pid);
    nsi(SYS_CLOSE, fd, 0, 0);
    char buf[32], tok[16];
    long n = slurp(path, buf, sizeof buf);
    token(buf, n, tok);
    if (st != 0 || wp != 1)
        fail("O2 child/write ", st * 10 + wp);
    say("PRADYOS_VFS_O2 off=", off, " len=", n, " saw=", saw, 0, 0);
    say("PRADYOS_VFS_O2D ", NONE, tok, NONE, 0, 0, 0, 0);
}

static void arm_o3(void) {
    static const char path[] = "/VFSO3.TXT";
    long a = open_new(path);
    long b = nsi(SYS_DUP2, a, 21, 0);
    if (b != 21)
        fail("O3 dup2 ", b);
    char buf[200];
    for (int i = 0; i < 100; i++) buf[i] = (char)('A' + i % 26);
    long w = nsi(SYS_WRITE, a, (long)buf, 100);
    if (w != 100)
        fail("O3 write ", w);
    long s = nsi(SYS_LSEEK, b, 0, SEEK_SET);
    for (int i = 0; i < 200; i++) buf[i] = 0;
    long got = nsi(SYS_READ, b, (long)buf, 200);
    int same = got == 100;
    for (int i = 0; same && i < 100; i++) same = buf[i] == (char)('A' + i % 26);
    nsi(SYS_CLOSE, a, 0, 0);
    nsi(SYS_CLOSE, b, 0, 0);
    say("PRADYOS_VFS_O3 seek=", s, " got=", got, " same=", same, 0, 0);
}

static void arm_o4(void) {
    static const char path[] = "/VFSO4.TXT";
    long fd = open_new(path);
    if (nsi(SYS_WRITE, fd, (long)"xyz", 3) != 3)
        fail("O4 write ", 0);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid < 0)
        fail("O4 fork ", pid);
    if (pid == 0) {
        nsi(SYS_CLOSE, fd, 0, 0);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    long st = child_wait(pid);
    long s = nsi(SYS_LSEEK, fd, 0, SEEK_SET);
    char buf[16];
    long rd = nsi(SYS_READ, fd, (long)buf, sizeof buf);
    int same = rd == 3 && buf[0] == 'x' && buf[1] == 'y' && buf[2] == 'z';
    long wr = nsi(SYS_WRITE, fd, (long)"!", 1);
    long cl = nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_O4 st=", st, " seek=", s, " rd=", rd, " same=", same);
    say("PRADYOS_VFS_O4W wr=", wr, " close=", cl, 0, 0, 0, 0);
}


/* ---- DDR-1213 P2b ------------------------------------------------------- */

static long probe(long fd, long op) { return nsi(SYS_PCACHE_PROBE, op, fd, 0); }

static long open_rw(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR, 0);
    if (fd < 0)
        fail("open_rw ", fd);
    return fd;
}

static long st_size(long fd) {
    long st[18];                                    /* struct stat, 144 B */
    if (nsi(SYS_FSTAT, fd, (long)st, 0) != 0)
        return -1;
    return st[6];                                   /* st_size at +48     */
}

/* xorshift bytes: incompressible, so SFS's LZ4 cannot shrink them. */
static void fill(char *b, long n, unsigned seed) {
    unsigned x = seed * 2654435761u + 1;
    for (long i = 0; i < n; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        b[i] = (char)x;
    }
}

static int same(const char *a, const char *b, long n) {
    for (long i = 0; i < n; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

static long put(long fd, const char *b, long n) {
    long w = nsi(SYS_WRITE, fd, (long)b, n);
    if (w != n)
        fail("write ", w);
    return w;
}

/* Read n bytes at offset 0 through fd, after dropping the mount's cached
 * pages, so the bytes come from the device. Returns the count read. */
static long rd0(long fd, char *b, long n, int discard) {
    if (discard)
        probe(fd, PC_DISCARD);
    nsi(SYS_LSEEK, fd, 0, SEEK_SET);
    long got = 0;
    while (got < n) {
        long k = nsi(SYS_READ, fd, (long)(b + got), n - got);
        if (k < 0 && got == 0)
            return k;                               /* the error, not 0 */
        if (k <= 0) break;
        got += k;
    }
    return got;
}

/* user.ld has no writable segment (not even for a pointer): the three
 * 64 KiB buffers are one anonymous MAP_FIXED mapping at a fixed address in
 * the user range, made in vfs_main before the first P2b arm. */
#define BUFBASE 0x8800000000L
#define g_a ((char *)BUFBASE)
#define g_b ((char *)(BUFBASE + 65536))
#define g_r ((char *)(BUFBASE + 2 * 65536))

static inline long nsi6(long n, long a1, long a2, long a3,
                        long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

static void bufs(void) {
    long p = nsi6(SYS_MMAP, BUFBASE, 3 * 65536, 3 /* PROT_READ|PROT_WRITE */,
                  0x32 /* MAP_PRIVATE|MAP_FIXED|MAP_ANON */, -1, 0);
    if (p != BUFBASE)
        fail("mmap ", p);
    for (long i = 0; i < 3 * 65536; i++)            /* fault every page in */
        g_a[i] = 0;
}

/* I1: open A, unlink it, write C into the clusters free_chain would hand
 * back; A's fd still reads A. */
static void arm_i1(void) {
    long fd = open_new("/I1A.TXT");
    fill(g_a, 8192, 11);
    put(fd, g_a, 8192);
    nsi(SYS_FSYNC, fd, 0, 0);                       /* no append buffer left */
    long u = nsi(SYS_UNLINK, (long)"/I1A.TXT", 0, 0);
    long c = open_new("/I1C.TXT");
    fill(g_b, 8192, 12);
    put(c, g_b, 8192);
    nsi(SYS_CLOSE, c, 0, 0);
    long got = rd0(fd, g_r, 8192, 1);
    int ok = got == 8192 && same(g_r, g_a, 8192);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_I1 unlink=", u, " got=", got, " same=", ok, 0, 0);
}

/* I2: open A, unlink, create A again and write it; the old fd reads the old
 * bytes, a new open the new ones. On FAT32 the create reuses the slot. */
static void arm_i2(const char *tag) {
    long fd = open_new("/I2.TXT");
    put(fd, "OLDOLDOL", 8);
    nsi(SYS_FSYNC, fd, 0, 0);                       /* DISCARD drops buffers */
    long u = nsi(SYS_UNLINK, (long)"/I2.TXT", 0, 0);
    long n = open_new("/I2.TXT");
    put(n, "NEWNEWNE", 8);
    nsi(SYS_FSYNC, n, 0, 0);
    nsi(SYS_CLOSE, n, 0, 0);
    long gold = rd0(fd, g_r, 8, 1);
    int oldok = gold == 8 && same(g_r, "OLDOLDOL", 8);
    long n2 = open_rw("/I2.TXT");
    long gnew = rd0(n2, g_r, 8, 0);
    int newok = gnew == 8 && same(g_r, "NEWNEWNE", 8);
    nsi(SYS_CLOSE, n2, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    say(tag, NONE, " unlink=", u, " old=", oldok, " new=", newok);
}

/* I3 (FAT32): the unlink frees nothing while the fd is open (held=1), and
 * the last close frees it all (same=1). The count is taken after the create,
 * so a directory cluster the create may add is not in it. */
static void arm_i3(void) {
    long fd = open_new("/I3.TXT");
    long f0 = probe(fd, PC_FREE);
    fill(g_a, 8192, 31);
    put(fd, g_a, 8192);
    nsi(SYS_FSYNC, fd, 0, 0);                       /* every cluster counted */
    long f1 = probe(fd, PC_FREE);
    nsi(SYS_UNLINK, (long)"/I3.TXT", 0, 0);
    long f2 = probe(fd, PC_FREE);
    nsi(SYS_CLOSE, fd, 0, 0);
    long s = open_new("/I3S.TXT");                  /* any fd on the mount */
    long f3 = probe(s, PC_FREE);
    nsi(SYS_CLOSE, s, 0, 0);
    say("PRADYOS_VFS_I3 used=", f0 - f1, " held=", f2 == f1, " same=", f3 == f0, 0, 0);
}

/* I4 (FAT32): open A, unlink, create A in the same slot with 4 bytes, then
 * grow the old file through its fd. The new file's entry is unchanged. */
static void arm_i4(void) {
    long fd = open_new("/I4.TXT");
    put(fd, "AAAAAAAA", 8);
    nsi(SYS_UNLINK, (long)"/I4.TXT", 0, 0);
    long n = open_new("/I4.TXT");
    put(n, "BBBB", 4);
    nsi(SYS_CLOSE, n, 0, 0);
    fill(g_a, 4096, 41);
    nsi(SYS_LSEEK, fd, 8, SEEK_SET);
    long w = nsi(SYS_WRITE, fd, (long)g_a, 4096);
    nsi(SYS_FSYNC, fd, 0, 0);
    long n2 = open_rw("/I4.TXT");
    long got = rd0(n2, g_r, 64, 1);
    int ok = got == 4 && same(g_r, "BBBB", 4);
    nsi(SYS_CLOSE, n2, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_I4 grow=", w, " got=", got, " same=", ok, 0, 0);
}

/* I4b (FAT32): open A, unlink, create B (it takes A's slot), ftruncate A's
 * fd to 0. B's entry is unchanged. */
static void arm_i4b(void) {
    long fd = open_new("/I4B.TXT");
    put(fd, "AAAAAAAA", 8);
    nsi(SYS_UNLINK, (long)"/I4B.TXT", 0, 0);
    long b = open_new("/I4BB.TXT");
    put(b, "BBBBBBBB", 8);
    nsi(SYS_CLOSE, b, 0, 0);
    long tr = nsi(SYS_FTRUNCATE, fd, 0, 0);
    long b2 = open_rw("/I4BB.TXT");
    long got = rd0(b2, g_r, 64, 1);
    int ok = got == 8 && same(g_r, "BBBBBBBB", 8);
    nsi(SYS_CLOSE, b2, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_I4B trunc=", tr, " got=", got, " same=", ok, 0, 0);
}

/* I5 (SFS) and I7 (FAT32): O_TRUNC empties the file every earlier fd sees. */
static void arm_trunc(const char *tag) {
    long a = open_new("/IT.TXT");
    long b = open_rw("/IT.TXT");
    put(a, "12345678", 8);
    long t = nsi(SYS_OPEN, (long)"/IT.TXT", O_RDWR | O_TRUNC, 0);
    long sa = st_size(a), sb = st_size(b);
    long got = rd0(a, g_r, 64, 1);
    if (t >= 0) nsi(SYS_CLOSE, t, 0, 0);
    nsi(SYS_CLOSE, a, 0, 0);
    nsi(SYS_CLOSE, b, 0, 0);
    say(tag, NONE, " size1=", sa, " size2=", sb, " rd=", got);
}

/* I11 (FAT32): two opens of one empty file share one handle: two 4 KiB
 * writes, one through each, make one chain holding both parts. */
static void arm_i11(void) {
    long c = open_new("/I11.TXT");
    nsi(SYS_CLOSE, c, 0, 0);
    long a = open_rw("/I11.TXT");
    long b = open_rw("/I11.TXT");
    long f0 = probe(a, PC_FREE);
    fill(g_a, 8192, 111);
    put(a, g_a, 4096);
    nsi(SYS_LSEEK, b, 4096, SEEK_SET);
    put(b, g_a + 4096, 4096);
    nsi(SYS_FSYNC, a, 0, 0);
    nsi(SYS_FSYNC, b, 0, 0);
    long f1 = probe(a, PC_FREE);
    long got = rd0(a, g_r, 8192, 1);
    int ok = got == 8192 && same(g_r, g_a, 8192);
    nsi(SYS_CLOSE, a, 0, 0);
    nsi(SYS_CLOSE, b, 0, 0);
    say("PRADYOS_VFS_I11 got=", got, " same=", ok, " used=", f0 - f1, 0, 0);
}

/* I13 (FAT32): open A, rename A to B, create A. A's first fd and B read
 * "old", the new A reads "new". */
static void arm_i13(void) {
    long fd = open_new("/I13A.TXT");
    put(fd, "old", 3);
    long rn = nsi(SYS_RENAME, (long)"/I13A.TXT", (long)"/I13B.TXT", 0);
    long n = open_new("/I13A.TXT");
    put(n, "new", 3);
    nsi(SYS_CLOSE, n, 0, 0);
    long g1 = rd0(fd, g_r, 16, 1);
    int fdok = g1 == 3 && same(g_r, "old", 3);
    long b = open_rw("/I13B.TXT");
    long g2 = rd0(b, g_r, 16, 0);
    int bok = g2 == 3 && same(g_r, "old", 3);
    nsi(SYS_CLOSE, b, 0, 0);
    long a2 = open_rw("/I13A.TXT");
    long g3 = rd0(a2, g_r, 16, 0);
    int aok = g3 == 3 && same(g_r, "new", 3);
    nsi(SYS_CLOSE, a2, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_I13 rename=", rn, " fd=", fdok, " b=", bok, " a=", aok);
}

/* I14 (FAT32): an overwrite inside the size leaves dirty pages; after the
 * unlink they are still dirty (dirty>0 checked first, so the arm cannot pass
 * on a written-back file) and the read through the fd returns them. No
 * DISCARD here: it would drop the pages under test. */
static void arm_i14(void) {
    long fd = open_new("/I14.TXT");
    fill(g_a, 8192, 141);
    put(fd, g_a, 8192);
    nsi(SYS_FSYNC, fd, 0, 0);
    fill(g_b, 8192, 142);
    nsi(SYS_LSEEK, fd, 0, SEEK_SET);
    put(fd, g_b, 8192);                             /* deferred: dirty pages */
    long d0 = probe(fd, PC_DIRTY);
    nsi(SYS_UNLINK, (long)"/I14.TXT", 0, 0);
    long d1 = probe(fd, PC_DIRTY);
    long got = rd0(fd, g_r, 8192, 0);
    int ok = got == 8192 && same(g_r, g_b, 8192);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_I14 dirty0=", d0 > 0, " dirty1=", d1 > 0, " got=", got, " same=", ok);
}

/* I1b (SFS): open A (16 KiB: four 4 KiB writes, four one-block extents, the
 * most a file's four inline extents hold), unlink; B, written the same way,
 * would take A's runs if the unlink had queued them; A's fd still reads A. */
static void arm_i1b(void) {
    long fd = open_new("/I1BA");
    fill(g_a, 16384, 1);
    put(fd, g_a, 16384);
    nsi(SYS_FSYNC, fd, 0, 0);
    long u = nsi(SYS_UNLINK, (long)"/I1BA", 0, 0);
    long b = open_new("/I1BB");
    fill(g_b, 16384, 2);
    put(b, g_b, 16384);
    nsi(SYS_FSYNC, b, 0, 0);
    nsi(SYS_CLOSE, b, 0, 0);
    long got = rd0(fd, g_r, 16384, 1);
    int ok = got == 16384 && same(g_r, g_a, 16384);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_I1B unlink=", u, " got=", got, " same=", ok, 0, 0);
}

/* I6 (SFS, DDR-1213 P2c.1): 20 cycles of an O_TRUNC open, a 16 KiB write
 * (four one-block extents) and an fsync. The allocator's free count may drift
 * by at most I6_BOUND blocks (P2c.2: the fixed tree's drift plus a margin).
 * Without the truncate reclaim each cycle leaks at least the four data
 * blocks and the truncated inode block. */
#define I6_BOUND 330   /* DDR-1213 P2c.2: fixed 282, V4e 377 */
static void arm_i6(void) {
    long fd = open_new("/I6.TXT");
    long f0 = probe(fd, PC_FREE);
    nsi(SYS_CLOSE, fd, 0, 0);
    long bad = 0;
    for (int i = 0; i < 20; i++) {
        long t = nsi(SYS_OPEN, (long)"/I6.TXT", O_RDWR | O_TRUNC, 0);
        if (t < 0) { bad++; continue; }
        fill(g_a, 16384, 60 + (unsigned)i);
        if (nsi(SYS_WRITE, t, (long)g_a, 16384) != 16384) bad++;
        if (nsi(SYS_FSYNC, t, 0, 0) != 0) bad++;   /* DDR-1213 P2c.3 */
        nsi(SYS_CLOSE, t, 0, 0);
    }
    long s = open_rw("/I6.TXT");
    long f1 = probe(s, PC_FREE);
    nsi(SYS_CLOSE, s, 0, 0);
    long d = f0 - f1;
    say("PRADYOS_VFS_I6 ok=", f0 > 0 && f1 > 0 && d <= I6_BOUND, " bad=", bad,
        " drift=", d, 0, 0);
}

/* ---- DDR-1213 P3.1: the name cache ---------------------------------- */

static void arm_d1(const char *tag, const char *path, int make) {
    if (make) {
        long m = open_new(path);
        put(m, "d1d1", 4);
        nsi(SYS_CLOSE, m, 0, 0);
    }
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0)
        fail("D1 open ", fd);
    char ref[8], b[8];
    long n0 = nsi(SYS_READ, fd, (long)ref, 8);
    long bad = probe(fd, PC_NCWATCH) != 0 || n0 <= 0;
    for (int i = 0; i < 100; i++) {
        long t = nsi(SYS_OPEN, (long)path, 0, 0);
        if (t < 0) { bad++; continue; }
        long n = nsi(SYS_READ, t, (long)b, 8);
        if (n != n0 || !same(b, ref, n)) bad++;
        nsi(SYS_CLOSE, t, 0, 0);
    }
    long looks = probe(fd, PC_NCLOOK), hits = probe(fd, PC_NCHIT);
    nsi(SYS_CLOSE, fd, 0, 0);
    say(tag, looks + hits == 100 && looks >= 0 && looks <= 5, " bad=", bad,
        " looks=", looks, " hits=", hits);
}

static void arm_d2(const char *tag) {
    nsi(SYS_UNLINK, (long)"/D2.TXT", 0, 0);
    long a = nsi(SYS_OPEN, (long)"/D2.TXT", O_RDWR, 0);
    if (a >= 0) nsi(SYS_CLOSE, a, 0, 0);
    long c = nsi(SYS_OPEN, (long)"/D2.TXT", O_RDWR | O_CREAT, 0);
    if (c >= 0) nsi(SYS_CLOSE, c, 0, 0);
    long b = nsi(SYS_OPEN, (long)"/D2.TXT", O_RDWR, 0);
    if (b >= 0) nsi(SYS_CLOSE, b, 0, 0);
    say(tag, a < 0, " made=", c >= 0, " open=", b >= 0, 0, 0);
}

static void arm_d3(const char *tag) {
    long a = open_new("/D3A.TXT");
    put(a, "aaaa", 4);
    nsi(SYS_CLOSE, a, 0, 0);
    long b = open_new("/D3B.TXT");
    put(b, "bbbb", 4);
    nsi(SYS_CLOSE, b, 0, 0);
    long h = nsi(SYS_OPEN, (long)"/D3B.TXT", O_RDWR, 0);   /* fills b's entry */
    long rn = nsi(SYS_RENAME, (long)"/D3A.TXT", (long)"/D3B.TXT", 0);
    long n = nsi(SYS_OPEN, (long)"/D3B.TXT", O_RDWR, 0);
    char got[4] = { 0, 0, 0, 0 };
    if (n >= 0) {
        nsi(SYS_READ, n, (long)got, 4);
        nsi(SYS_CLOSE, n, 0, 0);
    }
    if (h >= 0) nsi(SYS_CLOSE, h, 0, 0);
    say(tag, rn, " held=", h >= 0, " a=", n >= 0 && same(got, "aaaa", 4), 0, 0);
}

/* DDR-1213 P4.1. The bytes of path (up to 32), or -1 if it does not open. */
static long grab(const char *path, char *b) {
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0)
        return -1;
    long n = nsi(SYS_READ, fd, (long)b, 32);
    nsi(SYS_CLOSE, fd, 0, 0);
    return n;
}

/* 1 if dir lists name (ASCII case ignored, for FAT32's 8.3 names). */
static int listed(const char *dir, const char *name) {
    char nm[256];
    for (long i = 0; i < 512; i++) {
        long len = nsi(SYS_GETDENTS, (long)dir, i, (long)nm);
        if (len <= 0)
            return 0;
        int k = 0;
        for (; nm[k] && name[k]; k++) {
            char a = nm[k], c = name[k];
            if (a >= 'a' && a <= 'z') a = (char)(a - 32);
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            if (a != c) break;
        }
        if (!nm[k] && !name[k])
            return 1;
    }
    return 0;
}

static void arm_m(void) {
    char ref[32], b[32];
    long n0 = grab("/HELLO.TXT", ref);
    if (n0 <= 0)
        fail("M1 hello ", n0);
    long n1 = grab("/fat/HELLO.TXT", b);
    int fat = n1 == n0 && same(b, ref, n0);
    /* P4.3, P4.5: the SFS run's DISCARD drops an append not yet on the
     * device, between the write and the fsync too. Write, fsync and read
     * back until the bytes are durable (at most 8 rounds). */
    long c = -1;
    for (int t = 0; t < 8; t++) {
        c = nsi(SYS_OPEN, (long)"/sfs/m1.txt", O_RDWR | O_CREAT | O_TRUNC, 0);
        if (c < 0)
            break;
        put(c, "m1m1", 4);
        if (nsi(SYS_FSYNC, c, 0, 0) != 0)
            fail("M1 fsync ", c);
        nsi(SYS_CLOSE, c, 0, 0);
        if (grab("/sfs/m1.txt", b) == 4 && same(b, "m1m1", 4))
            break;
    }
    int sfs = c >= 0 && listed("/sfs", "m1.txt") && !listed("/", "m1.txt");
    say("PRADYOS_VFS_M1 ok=", fat && sfs, " sfs=", sfs, " fat=", fat, 0, 0);

    long r = nsi(SYS_RENAME, (long)"/sfs/m1.txt", (long)"/fat/M1.TXT", 0);
    long k = grab("/sfs/m1.txt", b);
    say("PRADYOS_VFS_M2 r=", r, " kept=", k == 4 && same(b, "m1m1", 4), 0, 0, 0, 0);

    long u = grab("/sfs/../HELLO.TXT", b);
    int up = u == n0 && same(b, ref, n0);
    long o = grab("/sfs/d3/../m1.txt", b);
    int over = o == 4 && same(b, "m1m1", 4);
    say("PRADYOS_VFS_M3 ok=", up && over, " up=", up, " over=", over, 0, 0);

    long u2 = grab("/sfs/../../HELLO.TXT", b);   /* M3B, DDR-1213 P4.4 */
    say("PRADYOS_VFS_M3B up2=", u2 == n0 && same(b, ref, n0), 0, 0, 0, 0, 0, 0);

    long d = grab("//sfs/m1.txt", b);            /* M3C, DDR-1213 P4.5 */
    int dbl = d == 4 && same(b, "m1m1", 4);
    long h = grab("/sfs/../sfs/../sfs/../sfs/../sfs/m1.txt", b);
    int hops = h == 4 && same(b, "m1m1", 4);
    say("PRADYOS_VFS_M3C dbl=", dbl, " hops=", hops, 0, 0, 0, 0);
}

/* M5 (P4.5): a caller that is not sovereign is not routed, so /sfs/FILE0
 * (one of the ten files the kernel makes on the SFS root before any probe
 * runs) is looked up on the FAT32 root, where it does not exist. getdents
 * cannot tell: it reports any error but -EIO as the end of the directory. */
static void arm_m5(void) {
    long r = nsi(SYS_OPEN, (long)"/sfs/FILE0", 0, 0);
    if (r >= 0) {
        nsi(SYS_CLOSE, r, 0, 0);
        r = 0;
    }
    say("PRADYOS_VFS_M5 r=", r, 0, 0, 0, 0, 0, 0);
}

static void arm_m4(void) {
    long fd = nsi(SYS_OPEN, (long)"/fat/HELLO.TXT", 0, 0);
    if (fd >= 0) nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_M4 r=", fd < 0 ? fd : 0, 0, 0, 0, 0, 0, 0);
}

/* DDR-1213 P3.3 item 5: HAM0P9 and HA1C4B share one FNV-1a hash
 * (0xbf6187b4), so they share an SFS directory key. A rename onto HA1C4B
 * must not replace HAM0P9's record. */
static void arm_d4s(void) {
    long k = open_new("/HAM0P9");
    put(k, "keep", 4);
    nsi(SYS_CLOSE, k, 0, 0);
    long x = open_new("/D4X.TXT");
    put(x, "xxxx", 4);
    nsi(SYS_CLOSE, x, 0, 0);
    long h = nsi(SYS_OPEN, (long)"/HAM0P9", 0, 0);       /* fills its entry */
    if (h >= 0) nsi(SYS_CLOSE, h, 0, 0);
    long rn = nsi(SYS_RENAME, (long)"/D4X.TXT", (long)"/HA1C4B", 0);
    long n = nsi(SYS_OPEN, (long)"/HAM0P9", 0, 0);
    char got[4] = { 0, 0, 0, 0 };
    if (n >= 0) {
        nsi(SYS_READ, n, (long)got, 4);
        nsi(SYS_CLOSE, n, 0, 0);
    }
    say("PRADYOS_VFS_D4S r=", rn, " keep=", n >= 0 && same(got, "keep", 4), 0, 0, 0, 0);
}

/* DDR-1226: a directory may not move into its own tree, because its name is
 * its only link to the root. Moving it elsewhere still works, also to a name
 * that begins with its own. */
static void arm_d5s(void) {
    long f = open_new("/D5D/F");                    /* SFS makes /D5D */
    put(f, "keep", 4);
    nsi(SYS_CLOSE, f, 0, 0);
    nsi(SYS_CLOSE, open_new("/D5D/E/G"), 0, 0);
    long self = nsi(SYS_RENAME, (long)"/D5D", (long)"/D5D/X", 0);
    long deep = nsi(SYS_RENAME, (long)"/D5D", (long)"/D5D/E/X", 0);
    char got[4] = { 0, 0, 0, 0 };
    long n = nsi(SYS_OPEN, (long)"/D5D/F", 0, 0);
    if (n >= 0) {
        nsi(SYS_READ, n, (long)got, 4);
        nsi(SYS_CLOSE, n, 0, 0);
    }
    long mv = nsi(SYS_RENAME, (long)"/D5D", (long)"/D5DX", 0);
    long m = nsi(SYS_OPEN, (long)"/D5DX/E/G", 0, 0);
    if (m >= 0)
        nsi(SYS_CLOSE, m, 0, 0);
    say("PRADYOS_VFS_D5S self=", self, " deep=", deep,
        " keep=", n >= 0 && same(got, "keep", 4), " mv=", mv == 0 && m >= 0);
}

/* ---- DDR-1213 P5.1: hard links ------------------------------------------ */
static long nlink_of(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0)
        return fd;
    long st[18];
    long r = nsi(SYS_FSTAT, fd, (long)st, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    return r == 0 ? st[2] : -1;                      /* st_nlink at +16 */
}

static long lnk(const char *a, const char *b) {
    return nsi(SYS_LINK, (long)a, (long)b, 0);
}

/* SFS takes at most 16 KiB per write and four extents per file, so a file
 * of up to 48 KiB goes in 16 KiB pieces. */
static void mk(const char *path, const char *b, long n) {
    long fd = open_new(path);
    for (long o = 0; o < n; o += 16384)
        put(fd, b + o, n - o < 16384 ? n - o : 16384);
    nsi(SYS_FSYNC, fd, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* DDR-1213 P5.2: the last name of a 16 KiB file (4 data blocks) going
 * frees 3 blocks net on the fixed tree (measured); a delete that frees no
 * data gives 0 or less (the commit's own metadata). */
#define L_FREED 2

/* The SFS free count through any fd on the mount. */
static long free_now(void) {
    long fd = open_new("/LFREE");
    long f = probe(fd, PC_FREE);
    nsi(SYS_CLOSE, fd, 0, 0);
    return f;
}

static void arm_l1_l3(void) {
    mk("/L1A", "abcdefgh", 8);
    long k = lnk("/L1A", "/L1B");
    long na = nlink_of("/L1A"), nb = nlink_of("/L1B");
    long w = nsi(SYS_OPEN, (long)"/L1A", O_RDWR, 0);
    if (w >= 0) {
        nsi(SYS_LSEEK, w, 0, SEEK_END);              /* SFS appends only */
        put(w, "WXYZ", 4);
        nsi(SYS_FSYNC, w, 0, 0);
        nsi(SYS_CLOSE, w, 0, 0);
    }
    char b[32];
    long n = grab("/L1B", b);
    say("PRADYOS_VFS_L1 link=", k, " na=", na, " nb=", nb, " same=", n == 12 && same(b + 8, "WXYZ", 4));

    long u = nsi(SYS_UNLINK, (long)"/L1A", 0, 0);
    n = grab("/L1B", b);
    say("PRADYOS_VFS_L2 unlink=", u, " rd=", n == 12 && same(b, "abcdefghWXYZ", 12),
        " n=", nlink_of("/L1B"), 0, 0);

    fill(g_a, 16384, 7);
    mk("/L3A", g_a, 16384);
    lnk("/L3A", "/L3B");
    nsi(SYS_UNLINK, (long)"/L3A", 0, 0);
    long f0 = free_now();
    long u2 = nsi(SYS_UNLINK, (long)"/L3B", 0, 0);
    long f1 = free_now();
    say("PRADYOS_VFS_L3 unlink=", u2, " freed=", f1 - f0 >= L_FREED, 0, 0, 0, 0);
}

static void arm_l4(void) {
    say("PRADYOS_VFS_L4 r=", lnk("/HELLO.TXT", "/L4.TXT"), 0, 0, 0, 0, 0, 0);
}

static void arm_l5_l9(void) {
    char b[32];
    nsi(SYS_UNLINK, (long)"/L5B", 0, 0);
    long a = nsi(SYS_OPEN, (long)"/L5B", 0, 0);      /* a cached miss */
    if (a >= 0) nsi(SYS_CLOSE, a, 0, 0);
    mk("/L5A", "l5l5", 4);
    long k = lnk("/L5A", "/L5B");
    long o = nsi(SYS_OPEN, (long)"/L5B", 0, 0);
    if (o >= 0) nsi(SYS_CLOSE, o, 0, 0);
    say("PRADYOS_VFS_L5 miss=", a < 0, " link=", k, " open=", o >= 0, 0, 0);

    mk("/L6A", "12345678", 8);
    lnk("/L6A", "/L6B");
    long t = nsi(SYS_OPEN, (long)"/L6A", O_RDWR | O_TRUNC, 0);
    if (t >= 0) nsi(SYS_CLOSE, t, 0, 0);
    long fb = nsi(SYS_OPEN, (long)"/L6B", 0, 0);
    long sz = fb >= 0 ? st_size(fb) : -1;
    if (fb >= 0) nsi(SYS_CLOSE, fb, 0, 0);
    say("PRADYOS_VFS_L6 size=", sz, " n=", nlink_of("/L6B"), 0, 0, 0, 0);

    mk("/L7A", "aaaa", 4);
    lnk("/L7A", "/L7B");
    long f1 = nsi(SYS_OPEN, (long)"/L7B", O_RDWR, 0);
    nsi(SYS_UNLINK, (long)"/L7A", 0, 0);
    long f2 = nsi(SYS_OPEN, (long)"/L7B", O_RDWR, 0);
    int got = 0;
    if (f1 >= 0 && f2 >= 0) {
        nsi(SYS_LSEEK, f2, 0, SEEK_END);             /* SFS appends only */
        put(f2, "QQQQ", 4);
        nsi(SYS_LSEEK, f1, 4, SEEK_SET);
        got = nsi(SYS_READ, f1, (long)b, 4) == 4 && same(b, "QQQQ", 4);
    }
    if (f1 >= 0) nsi(SYS_CLOSE, f1, 0, 0);
    if (f2 >= 0) nsi(SYS_CLOSE, f2, 0, 0);
    say("PRADYOS_VFS_L7 got=", got, 0, 0, 0, 0, 0, 0);

    mk("/L8A", "aaaa", 4);
    fill(g_a, 16384, 9);
    mk("/L8B", g_a, 16384);
    lnk("/L8B", "/L8C");
    nsi(SYS_RENAME, (long)"/L8A", (long)"/L8B", 0);
    long n8 = nlink_of("/L8C");
    long g0 = free_now();
    nsi(SYS_UNLINK, (long)"/L8C", 0, 0);
    long g1 = free_now();
    say("PRADYOS_VFS_L8 n=", n8, " freed=", g1 - g0 >= L_FREED, 0, 0, 0, 0);

    mk("/L9A", "nine", 4);
    lnk("/L9A", "/L9B");
    long r = nsi(SYS_RENAME, (long)"/L9A", (long)"/L9B", 0);
    long oa = nsi(SYS_OPEN, (long)"/L9A", 0, 0);
    long ob = nsi(SYS_OPEN, (long)"/L9B", 0, 0);
    if (oa >= 0) nsi(SYS_CLOSE, oa, 0, 0);
    if (ob >= 0) nsi(SYS_CLOSE, ob, 0, 0);
    say("PRADYOS_VFS_L9 rename=", r, " a=", oa >= 0, " b=", ob >= 0, " n=", nlink_of("/L9B"));
}

/* ---- DDR-1216 P1: file locks (FL1 to FL15) ----------------------------
 * A page present at a fork is copy-on-write and the kernel's copyout into
 * one can fail (P2b.1), so every buffer a syscall writes is written by this
 * code first. Every wait for a child that could hang is bounded (cwait). */
#ifndef SYS_FLOCK
#define SYS_FLOCK 133
#endif
#ifndef SYS_FCNTL
#define SYS_FCNTL 134
#endif
#define LK_SH 1
#define LK_EX 2
#define LK_NB 4
#define LK_UN 8
#define F_GETLK  5
#define F_SETLK  6
#define F_SETLKW 7
#define F_RDLCK  0
#define F_WRLCK  1
#define F_UNLCK  2

struct kflock { short type, whence; long start, len; int pid; int pad; };
struct fl_ts { long sec, nsec; };

static void nap(long ms) {
    struct fl_ts t;
    t.sec = ms / 1000;
    t.nsec = (ms % 1000) * 1000000L;
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}

static long flk(long fd, long op) { return nsi(SYS_FLOCK, fd, op, 0); }

static long plk(long fd, long cmd, int type, long start, long len) {
    struct kflock f;
    f.type = (short)type; f.whence = 0; f.start = start; f.len = len;
    f.pid = 0; f.pad = 0;
    return nsi(SYS_FCNTL, fd, cmd, (long)&f);
}

/* A child's status, or -99 after `ms` (then SIGKILL and reap). */
static long cwait(long pid, long ms) {
    int st = 0;
    for (long i = 0; i < ms / 10; i++) {
        st = 0;
        long w = nsi(SYS_WAIT4, pid, (long)&st, 1 /* WNOHANG */);
        if (w == pid)
            return st;
        if (w < 0 && w != -11)
            return -98;
        nap(10);
    }
    nsi(SYS_KILL, pid, 9, 0);
    st = 0;
    nsi(SYS_WAIT4, pid, (long)&st, 0);
    return -99;
}

static void mkpipe(int *p) {
    p[0] = -1; p[1] = -1;
    long r = nsi(SYS_PIPE, (long)p, 0, 0);
    if (r != 0)
        fail("FL pipe ", r);
}

static void prd(int fd, void *b, long n) {
    char *c = (char *)b;
    for (long i = 0; i < n; i++) c[i] = 0;
    long got = 0;
    while (got < n) {
        long r = nsi(SYS_READ, fd, (long)(c + got), n - got);
        if (r <= 0) break;
        got += r;
    }
}

static void pwr(int fd, const void *b, long n) { nsi(SYS_WRITE, fd, (long)b, n); }

static long fl_open(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT, 0);
    if (fd < 0)
        fail("FL open ", fd);
    return fd;
}

static void fl1(const char *path, const char *label) {
    long fd = fl_open(path);
    long r0 = flk(fd, LK_EX);
    int c2p[2], p2c[2];
    mkpipe(c2p); mkpipe(p2c);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        nsi(SYS_CLOSE, c2p[0], 0, 0); nsi(SYS_CLOSE, p2c[1], 0, 0);
        long v[3];
        long cf = fl_open(path);
        v[0] = flk(cf, LK_EX | LK_NB);
        v[1] = flk(cf, LK_SH | LK_NB);
        char b = 'r';
        pwr(c2p[1], &b, 1);
        prd(p2c[0], &b, 1);                         /* the parent unlocked */
        v[2] = flk(cf, LK_EX | LK_NB);
        pwr(c2p[1], v, sizeof v);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    nsi(SYS_CLOSE, c2p[1], 0, 0); nsi(SYS_CLOSE, p2c[0], 0, 0);
    char b;
    long v[3];
    prd(c2p[0], &b, 1);
    flk(fd, LK_UN);
    b = 'g';
    pwr(p2c[1], &b, 1);
    prd(c2p[0], v, sizeof v);
    cwait(pid, 3000);
    nsi(SYS_CLOSE, c2p[0], 0, 0); nsi(SYS_CLOSE, p2c[1], 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    if (r0 != 0)
        fail("FL1 lock ", r0);
    say(label, v[0], " sh=", v[1], " after=", v[2], 0, 0);
}

static void fl2_4(void) {
    long a = fl_open("/FL2.TXT"), b = fl_open("/FL2.TXT"), c = fl_open("/FL2.TXT");
    long s1 = flk(a, LK_SH | LK_NB), s2 = flk(b, LK_SH | LK_NB), x = flk(c, LK_EX | LK_NB);
    nsi(SYS_CLOSE, a, 0, 0); nsi(SYS_CLOSE, b, 0, 0); nsi(SYS_CLOSE, c, 0, 0);
    say("PRADYOS_VFS_FL2 sh1=", s1, " sh2=", s2, " ex=", x, 0, 0);

    long f = fl_open("/FL3.TXT");
    long d = nsi(SYS_DUP2, f, 30, 0);
    flk(f, LK_EX);
    long un = flk(d, LK_UN);
    long o = fl_open("/FL3.TXT");
    long other = flk(o, LK_EX | LK_NB);
    nsi(SYS_CLOSE, o, 0, 0); nsi(SYS_CLOSE, d, 0, 0); nsi(SYS_CLOSE, f, 0, 0);
    say("PRADYOS_VFS_FL3 un=", un, " other=", other, 0, 0, 0, 0);

    f = fl_open("/FL4.TXT");
    flk(f, LK_EX);
    o = fl_open("/FL4.TXT");             /* P1.7: opened while f lives, so */
    nsi(SYS_CLOSE, f, 0, 0);             /* its address differs, and it    */
    other = flk(o, LK_EX | LK_NB);       /* holds the inode across f's put */
    nsi(SYS_CLOSE, o, 0, 0);
    say("PRADYOS_VFS_FL4 other=", other, 0, 0, 0, 0, 0, 0);
}

static void fl5(void) {
    long fd = fl_open("/FL5.TXT");
    flk(fd, LK_EX);
    int c2p[2];
    mkpipe(c2p);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        nsi(SYS_CLOSE, c2p[0], 0, 0);
        long cf = fl_open("/FL5.TXT");
        char b = 'r';
        pwr(c2p[1], &b, 1);
        long r = flk(cf, LK_EX);                    /* blocks */
        nsi(SYS_EXIT, r == 0 ? 0 : 1, 0, 0);
        for (;;) { }
    }
    nsi(SYS_CLOSE, c2p[1], 0, 0);
    char b;
    prd(c2p[0], &b, 1);
    nap(200);
    flk(fd, LK_UN);
    long st = cwait(pid, 2000);
    nsi(SYS_CLOSE, c2p[0], 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL5 woke=", st == 0, 0, 0, 0, 0, 0, 0);
}

/* A child that runs fn on its own fd of path and sends back 3 values. */
static void fl_child3(const char *path, int which, long *v) {
    int c2p[2];
    mkpipe(c2p);
    long ppid = nsi(SYS_GETPID, 0, 0, 0);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        nsi(SYS_CLOSE, c2p[0], 0, 0);
        long r[3];
        r[0] = r[1] = r[2] = -77;
        long cf = fl_open(path);
        if (which == 6) {
            r[0] = plk(cf, F_SETLK, F_WRLCK, 50, 10);
            r[1] = plk(cf, F_SETLK, F_WRLCK, 100, 100);
            struct kflock g;
            g.type = F_WRLCK; g.whence = 0; g.start = 50; g.len = 10; g.pid = 0; g.pad = 0;
            long q = nsi(SYS_FCNTL, cf, F_GETLK, (long)&g);
            r[2] = q == 0 && g.type == F_WRLCK && g.pid == ppid && g.start == 0 && g.len == 100;
        } else if (which == 8) {
            r[0] = plk(cf, F_SETLK, F_WRLCK, 45, 10);
            r[1] = plk(cf, F_SETLK, F_WRLCK, 10, 10);
            r[2] = plk(cf, F_SETLK, F_WRLCK, 70, 10);
        } else {
            r[0] = plk(cf, F_SETLK, F_WRLCK, 0, 10);
        }
        pwr(c2p[1], r, sizeof r);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    nsi(SYS_CLOSE, c2p[1], 0, 0);
    prd(c2p[0], v, 3 * sizeof(long));
    cwait(pid, 3000);
    nsi(SYS_CLOSE, c2p[0], 0, 0);
}

static void fl6_8(void) {
    long v[3];
    long fd = fl_open("/FL6.TXT");
    plk(fd, F_SETLK, F_WRLCK, 0, 100);
    fl_child3("/FL6.TXT", 6, v);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL6 mid=", v[0], " tail=", v[1], " gl=", v[2], 0, 0);

    fd = fl_open("/FL7.TXT");
    plk(fd, F_SETLK, F_WRLCK, 0, 100);
    long f2 = fl_open("/FL7.TXT");
    nsi(SYS_CLOSE, f2, 0, 0);                       /* the POSIX close rule */
    fl_child3("/FL7.TXT", 7, v);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL7 child=", v[0], 0, 0, 0, 0, 0, 0);

    fd = fl_open("/FL8.TXT");
    plk(fd, F_SETLK, F_WRLCK, 0, 100);
    plk(fd, F_SETLK, F_UNLCK, 40, 20);
    fl_child3("/FL8.TXT", 8, v);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL8 hole=", v[0], " left=", v[1], " right=", v[2], 0, 0);
}

/* FL9: A holds [0,10) and waits for [10,20); B holds [10,20) and asks for
 * [0,10): B gets -EDEADLK (its exit status). */
static void fl9(void) {
    long pf = fl_open("/FL9.TXT");
    nsi(SYS_CLOSE, pf, 0, 0);
    int a2p[2], p2a[2], b2p[2], p2b[2];
    mkpipe(a2p); mkpipe(p2a); mkpipe(b2p); mkpipe(p2b);
    char b = 'x';
    long pa = nsi(SYS_FORK, 0, 0, 0);
    if (pa == 0) {
        long f = fl_open("/FL9.TXT");
        plk(f, F_SETLK, F_WRLCK, 0, 10);
        pwr(a2p[1], &b, 1);
        prd(p2a[0], &b, 1);
        long r = plk(f, F_SETLKW, F_WRLCK, 10, 10);
        nsi(SYS_EXIT, r, 0, 0);
        for (;;) { }
    }
    prd(a2p[0], &b, 1);
    long pb = nsi(SYS_FORK, 0, 0, 0);
    if (pb == 0) {
        long f = fl_open("/FL9.TXT");
        plk(f, F_SETLK, F_WRLCK, 10, 10);
        pwr(b2p[1], &b, 1);
        prd(p2b[0], &b, 1);
        long r = plk(f, F_SETLKW, F_WRLCK, 0, 10);
        nsi(SYS_EXIT, r, 0, 0);
        for (;;) { }
    }
    nsi(SYS_CLOSE, a2p[1], 0, 0); nsi(SYS_CLOSE, b2p[1], 0, 0);
    nsi(SYS_CLOSE, p2a[0], 0, 0); nsi(SYS_CLOSE, p2b[0], 0, 0);
    prd(b2p[0], &b, 1);
    b = 'g';
    pwr(p2a[1], &b, 1);                             /* A asks and sleeps */
    nap(500);
    pwr(p2b[1], &b, 1);                             /* B closes the cycle */
    long dl = cwait(pb, 3000);
    cwait(pa, 3000);
    nsi(SYS_CLOSE, a2p[0], 0, 0); nsi(SYS_CLOSE, b2p[0], 0, 0);
    nsi(SYS_CLOSE, p2a[1], 0, 0); nsi(SYS_CLOSE, p2b[1], 0, 0);
    say("PRADYOS_VFS_FL9 dl=", dl, 0, 0, 0, 0, 0, 0);
}

static void fl10(void) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        long f = fl_open("/FL10.TXT");
        plk(f, F_SETLK, F_WRLCK, 0, 100);
        nsi(SYS_EXIT, 0, 0, 0);                     /* no unlock */
        for (;;) { }
    }
    cwait(pid, 3000);
    long fd = fl_open("/FL10.TXT");
    long after = plk(fd, F_SETLK, F_WRLCK, 0, 10);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL10 after=", after, 0, 0, 0, 0, 0, 0);
}

struct fl_sa { unsigned long handler, flags, mask; };
#define FL_SA_SIGINFO 0x4ul
#ifndef SYS_SIGACTION2
#define SYS_SIGACTION2 109
#endif

__attribute__((noreturn, force_align_arg_pointer))
static void fl_on_usr1(long sig, void *si) {
    (void)sig; (void)si;
    nsi(SYS_SIGRETURN, 0, 0, 0);
    for (;;) { }
}

static void fl11(void) {
    long fd = fl_open("/FL11.TXT");
    plk(fd, F_SETLK, F_WRLCK, 0, 100);
    int c2p[2];
    mkpipe(c2p);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        struct fl_sa a;
        a.handler = (unsigned long)fl_on_usr1; a.flags = FL_SA_SIGINFO; a.mask = 0;
        if (nsi(SYS_SIGACTION2, 10 /* SIGUSR1 */, (long)&a, 0) != 0)
            nsi(SYS_EXIT, 2, 0, 0);
        long f = fl_open("/FL11.TXT");
        char b = 'r';
        pwr(c2p[1], &b, 1);
        long r = plk(f, F_SETLKW, F_WRLCK, 0, 10);
        nsi(SYS_EXIT, r, 0, 0);
        for (;;) { }
    }
    nsi(SYS_CLOSE, c2p[1], 0, 0);                   /* EOF if the child dies */
    char b;
    prd(c2p[0], &b, 1);
    nap(300);
    nsi(SYS_KILL, pid, 10, 0);
    long r = cwait(pid, 3000);
    nsi(SYS_CLOSE, c2p[0], 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL11 r=", r, 0, 0, 0, 0, 0, 0);
}

static void fl12(void) {
    long fd = fl_open("/FL12.TXT");
    long fl = flk(fd, LK_EX);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        long f = fl_open("/FL12.TXT");
        nsi(SYS_EXIT, plk(f, F_SETLK, F_WRLCK, 0, 0), 0, 0);
        for (;;) { }
    }
    long px = cwait(pid, 3000);
    flk(fd, LK_UN);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL12 fl=", fl, " px=", px, 0, 0, 0, 0);
}

/* FL13 and FL15: a thread made with SYS_THREAD_CREATE. */
#ifndef SYS_THREAD_CREATE
#define SYS_THREAD_CREATE 110
#endif
#ifndef SYS_THREAD_EXIT
#define SYS_THREAD_EXIT 111
#endif

__attribute__((noreturn, force_align_arg_pointer))
static void fl_thr_exit(long arg) {
    (void)arg;
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

__attribute__((noreturn, force_align_arg_pointer))
static void fl_thr_lock(long arg) {
    (void)arg;
    long f = nsi(SYS_OPEN, (long)"/FL15.LCK", O_RDWR, 0);
    if (f >= 0)
        plk(f, F_SETLK, F_WRLCK, 0, 10);
    nsi(SYS_THREAD_EXIT, 0, 0, 0);                  /* drops f, keeps the lock */
    for (;;) { }
}

/* Four fresh pages: the thread's stack grows down from the top, and the
 * first word is its clear_tid word. The image is one read-only segment
 * (.lbss included), so no static variable can be written. */
static long fl_stack(void) {
    long s = nsi6(SYS_MMAP, 0, 4 * 4096, 3, 0x22 /* MAP_PRIVATE|MAP_ANON */, -1, 0);
    if (s < 0 && s > -4096)
        fail("FL stack ", s);
    return s;
}

static int tid_wait(volatile int *w) {
    for (int i = 0; i < 300 && *w; i++)
        nap(10);
    return *w;
}

static void fl13(void) {
    long fd = fl_open("/FL13.TXT");
    plk(fd, F_SETLK, F_WRLCK, 0, 100);
    long stk = fl_stack();
    volatile int *tw = (volatile int *)stk;
    *tw = 1;
    long tid = nsi6(SYS_THREAD_CREATE, (long)fl_thr_exit, stk + 4 * 4096, 0, 0, (long)tw, 0);
    if (tid < 0)
        fail("FL13 thread ", tid);
    int thr = tid_wait(tw);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        long f = fl_open("/FL13.TXT");
        long r = -11;
        for (int i = 0; i < 40 && r == -11; i++) {
            r = plk(f, F_SETLK, F_WRLCK, 0, 10);
            nap(50);
        }
        nsi(SYS_EXIT, r, 0, 0);
        for (;;) { }
    }
    long child = cwait(pid, 4000);
    plk(fd, F_SETLK, F_UNLCK, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_FL13 child=", child, " thr=", thr, 0, 0, 0, 0);
}

static void fl14(void) {
    int c2p[2];
    mkpipe(c2p);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        long f = fl_open("/FL14.TXT");
        plk(f, F_SETLK, F_WRLCK, 0, 100);
        char b = 'l';
        pwr(c2p[1], &b, 1);
        nsi(SYS_EXIT, 0, 0, 0);                     /* a zombie until reaped */
        for (;;) { }
    }
    nsi(SYS_CLOSE, c2p[1], 0, 0);
    char b;
    prd(c2p[0], &b, 1);
    long fd = fl_open("/FL14.TXT");
    long got = -11;
    for (int i = 0; i < 40 && got != 0; i++) {
        got = plk(fd, F_SETLK, F_WRLCK, 0, 10);
        if (got != 0)
            nap(50);
    }
    cwait(pid, 3000);
    nsi(SYS_CLOSE, fd, 0, 0);
    nsi(SYS_CLOSE, c2p[0], 0, 0);
    say("PRADYOS_VFS_FL14 got=", got, 0, 0, 0, 0, 0, 0);
}

static void fl15(void) {
    long pf = fl_open("/FL15.LCK");
    nsi(SYS_CLOSE, pf, 0, 0);
    int c2p[2], p2c[2];
    mkpipe(c2p); mkpipe(p2c);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        long stk = fl_stack();
        volatile int *tw = (volatile int *)stk;
        *tw = 1;
        long tid = nsi6(SYS_THREAD_CREATE, (long)fl_thr_lock, stk + 4 * 4096, 0, 0, (long)tw, 0);
        int thr = tid >= 0 ? tid_wait(tw) : 1;
        char b = thr == 0 ? 'k' : 'n';
        pwr(c2p[1], &b, 1);
        prd(p2c[0], &b, 1);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    nsi(SYS_CLOSE, c2p[1], 0, 0);
    nsi(SYS_CLOSE, p2c[0], 0, 0);
    char b;
    prd(c2p[0], &b, 1);
    long fd = fl_open("/FL15.LCK");
    long held = plk(fd, F_SETLK, F_WRLCK, 0, 10);
    if (held == 0)
        plk(fd, F_SETLK, F_UNLCK, 0, 10);
    pwr(p2c[1], &b, 1);
    cwait(pid, 3000);
    long after = plk(fd, F_SETLK, F_WRLCK, 0, 10);
    nsi(SYS_CLOSE, fd, 0, 0);
    nsi(SYS_CLOSE, c2p[0], 0, 0);
    nsi(SYS_CLOSE, p2c[1], 0, 0);
    if (b != 'k')
        fail("FL15 thread ", b);
    say("PRADYOS_VFS_FL15 held=", held, " after=", after, 0, 0, 0, 0);
}

/* ---- DDR-1216 P2: owner and mode ---------------------------------------- */
/* The mode as a number whose decimal digits are its octal digits, so say()
 * prints 0100644 as "0" then 100644. */
static long octd(unsigned m) {
    long r = 0, p = 1;
    do { r += (long)(m % 8) * p; p *= 10; m /= 8; } while (m);
    return r;
}

/* fstat's st_mode, st_uid and st_gid (offsets 24, 28, 32). */
static void attr(long fd, unsigned *mode, unsigned *uid, unsigned *gid) {
    long st[18];
    for (int i = 0; i < 18; i++)
        st[i] = -1;                      /* written first: copy-on-write */
    long r = nsi(SYS_FSTAT, fd, (long)st, 0);
    if (r != 0)
        fail("W fstat ", r);
    const unsigned *w = (const unsigned *)st;
    *mode = w[6];
    *uid = w[7];
    *gid = w[8];
}

static void arm_w1(void) {
    unsigned m, u, g;
    long fd = open_new("/W1.TXT");
    attr(fd, &m, &u, &g);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_W1 mode=0", octd(m), " uid=", u, " gid=", g, 0, 0);
}

static void arm_w2(void) {
    unsigned m, u, g;
    long fd = open_new("/W2.TXT");
    long r = nsi(SYS_FCHMOD, fd, 0600, 0);
    nsi(SYS_CLOSE, fd, 0, 0);            /* the only fd: the inode leaves */
    fd = nsi(SYS_OPEN, (long)"/W2.TXT", 0, 0);
    if (fd < 0)
        fail("W2 reopen ", fd);
    attr(fd, &m, &u, &g);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_W2 r=", r, " mode=0", octd(m), 0, 0, 0, 0);
}

static void arm_w4(void) {
    unsigned m, u, g;
    long fd = open_new("/W4.TXT");
    long r = nsi(SYS_FCHMOD, fd, 0600, 0);
    attr(fd, &m, &u, &g);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_W4 r=", r, " mode=0", octd(m), 0, 0, 0, 0);
}

static void arm_w5(void) {
    long fd = nsi(SYS_OPEN, (long)"/ext4/EXT4.TXT", 0, 0);
    long r = fd < 0 ? fd - 1000 : nsi(SYS_FCHMOD, fd, 0600, 0);
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_VFS_W5 r=", r, 0, 0, 0, 0, 0, 0);
}

/* FL16 (P1.9.2): H holds [0,10), B [10,20), A [20,30). A asks for [0,20)
 * and sleeps; B asks for [20,30) and must get -EDEADLK, although the first
 * record blocking A may be H's (H waits for nothing). `bfirst` swaps which of
 * H and B locks first, so one run puts H's record first in table order. */
static long fl16_child(const char *path, long s, long l, long ws, long wl,
                       int ready, int go) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid == 0) {
        char b = 'x';
        long f = fl_open(path);
        plk(f, F_SETLK, F_WRLCK, s, l);
        pwr(ready, &b, 1);
        prd(go, &b, 1);
        long r = wl ? plk(f, F_SETLKW, F_WRLCK, ws, wl) : 0;
        nsi(SYS_EXIT, r, 0, 0);
        for (;;) { }
    }
    return pid;
}

static long fl16_run(const char *path, int bfirst) {
    long pf = fl_open(path);
    nsi(SYS_CLOSE, pf, 0, 0);
    int rd[2], gh[2], gb[2], ga[2];
    mkpipe(rd); mkpipe(gh); mkpipe(gb); mkpipe(ga);
    char b = 'x';
    long ph, pb;
    if (bfirst) {
        pb = fl16_child(path, 10, 10, 20, 10, rd[1], gb[0]);
        prd(rd[0], &b, 1);
        ph = fl16_child(path, 0, 10, 0, 0, rd[1], gh[0]);
        prd(rd[0], &b, 1);
    } else {
        ph = fl16_child(path, 0, 10, 0, 0, rd[1], gh[0]);
        prd(rd[0], &b, 1);
        pb = fl16_child(path, 10, 10, 20, 10, rd[1], gb[0]);
        prd(rd[0], &b, 1);
    }
    long pa = fl16_child(path, 20, 10, 0, 20, rd[1], ga[0]);
    prd(rd[0], &b, 1);
    b = 'g';
    pwr(ga[1], &b, 1);                              /* A asks and sleeps */
    nap(500);
    pwr(gb[1], &b, 1);                              /* B closes the cycle */
    long dl = cwait(pb, 3000);
    pwr(gh[1], &b, 1);                              /* H lets go */
    cwait(ph, 3000);
    cwait(pa, 3000);
    nsi(SYS_CLOSE, rd[0], 0, 0); nsi(SYS_CLOSE, rd[1], 0, 0);
    nsi(SYS_CLOSE, gh[0], 0, 0); nsi(SYS_CLOSE, gh[1], 0, 0);
    nsi(SYS_CLOSE, gb[0], 0, 0); nsi(SYS_CLOSE, gb[1], 0, 0);
    nsi(SYS_CLOSE, ga[0], 0, 0); nsi(SYS_CLOSE, ga[1], 0, 0);
    return dl;
}

static void fl16(void) {
    long d1 = fl16_run("/FL16A.TXT", 0);
    long d2 = fl16_run("/FL16B.TXT", 1);
    say("PRADYOS_VFS_FL16 dl1=", d1, " dl2=", d2, 0, 0, 0, 0);
}

static void arm_fl(void) {
    fl1("/FL1.TXT", "PRADYOS_VFS_FL1 ex=");
    fl2_4();
    fl5();
    fl6_8();
    fl9();
    fl10();
    fl11();
    fl12();
    fl13();
    fl14();
    fl15();
    fl16();
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call vfs_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void vfs_main(long *sp) {
    const char *role = sp[0] >= 2 ? (const char *)sp[2] : "";
    if (role[0] == 'M' || role[0] == 'N') {         /* P4.5: VFSTEST3, VFSTEST4 */
        if (role[0] == 'M') {
            arm_m();
            arm_w5();                               /* DDR-1216 P2.2: /ext4 */
        } else
            arm_m5();
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    long kind = probe(1, PC_FSKIND);               /* stdout is not a file */
    long s = nsi(SYS_OPEN, (long)"/VFSK.TXT", O_RDWR | O_CREAT, 0);
    if (s >= 0) {
        kind = probe(s, PC_FSKIND);
        nsi(SYS_CLOSE, s, 0, 0);
    }
    if (kind == 2) {                                /* SFS (VFSTEST2)     */
        say("PRADYOS_VFS_SFS_START", NONE, 0, 0, 0, 0, 0, 0);
        bufs();
        arm_i1b();
        arm_i2("PRADYOS_VFS_I2S");
        arm_trunc("PRADYOS_VFS_I5");
        arm_i6();
        arm_d1("PRADYOS_VFS_D1S ok=", "/D1D/D1.TXT", 1);
        arm_d2("PRADYOS_VFS_D2S miss=");
        arm_d3("PRADYOS_VFS_D3S rename=");
        arm_m4();
        arm_d4s();                                  /* P3.3 item 5 */
        arm_d5s();                                  /* DDR-1226 */
        arm_l1_l3();
        arm_l5_l9();
        arm_fl();                                   /* DDR-1216 P1 */
        arm_w1();                                   /* DDR-1216 P2 */
        arm_w2();
        say("PRADYOS_VFS_SFS_DONE", NONE, 0, 0, 0, 0, 0, 0);
        nsi(SYS_EXIT, 0, 0, 0);
        for (;;) { }
    }
    if (kind != 1)
        fail("fskind ", kind);
    say("PRADYOS_VFS_START", NONE, 0, 0, 0, 0, 0, 0);
    arm_o1();
    arm_o2();
    arm_o3();
    arm_o4();
    bufs();             /* after O2/O4's forks: a page present at a fork is
                         * copy-on-write, and a read(2) into one returned
                         * -EFAULT on this tree (recorded in P2b.1) */
    arm_i1();
    arm_i2("PRADYOS_VFS_I2F");
    arm_i3();
    arm_i4();
    arm_i4b();
    arm_trunc("PRADYOS_VFS_I7");
    arm_i11();
    arm_i13();
    arm_i14();
    arm_d1("PRADYOS_VFS_D1 ok=", "/DOCS/NOTE.TXT", 0);
    arm_d2("PRADYOS_VFS_D2 miss=");
    arm_d3("PRADYOS_VFS_D3 rename=");
    arm_l4();
    fl1("/FL1.TXT", "PRADYOS_VFS_FL1F ex=");       /* DDR-1216 P1: FAT32 */
    arm_w4();                                       /* DDR-1216 P2 */
    say("PRADYOS_VFS_DONE", NONE, 0, 0, 0, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
