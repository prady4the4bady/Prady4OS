/* user/e4wtest.c -- DDR-1218 P1 (C2.3 item 2): ext4 journaled write, gate
 * smoke-fs-ext4w. Built five times (-DE4W_PHASE=1 to 5), all in the probe
 * pack.
 * Runs on the system root, sovereign, and reaches the ext4 volume through
 * the /ext4 mount point (DDR-1213 P4). The probe REPORTS and the gate JUDGES
 * (DDR-1020); each line is one write(2) (DDR-1056).
 *
 * Phase 1 (boot 1, QEMU_PROBES=ext4w), on build/ext4w.img:
 *   E1   fchmod(/ext4/W1.TXT, 0600), then fstat: mode=0600 r=0.
 *   E2   4096 'C' written at offset 4096 of /ext4/W1.TXT, the mount's cached
 *        pages dropped (DISCARD), then read back: wr=4096 rd=ok.
 *   G1-G5 (A7, P2a): extending writes and truncate on /ext4/W3.TXT, W4, W5.
 *        dfree is free_units (VFS_PC_FREE) before minus after.
 *   X2   (A11, P3c) the host-made /ext4/XB.TXT (one full leaf, 340 extents,
 *        byte o is o % 251) read back in full, after G1 and before any write
 *        to a depth-1 file.
 *   X1, X1B (A11): one block appended to /ext4/W4.TXT, which has four
 *        extents and whose goal block is taken, converts it to depth 1;
 *        a second goes into its leaf. ext and depth come from VFS_PC_E4EXT.
 *   E2X  (A7, retargeted by A11) one block appended to /ext4/XB.TXT, whose
 *        leaf is full and whose goal block is taken: -EFBIG (-27), free
 *        units unchanged.
 *   X3, X4 (A11) truncate XB.TXT to 100 blocks (the tree stays), then
 *        W4.TXT to one block (the tree collapses, the leaf is freed).
 *   N1-N4 (A8, P2b): create /ext4/N1.TXT and write it; unlink /ext4/W7.TXT;
 *        create in the full directory /ext4/D; unlink /ext4/N4.TXT while it
 *        is open, read it, close it.
 *   C1   arm the crash hook (VFS_PC_E4CRASH), then fchmod(/ext4/W2.TXT,
 *        0604): the kernel stops after the commit block and prints
 *        [ext4] crash-after-commit. This probe never returns from it.
 *
 * Phase 2 (boots 2 and 3, QEMU_PROBES=ext4w2): the kernel replayed at mount.
 *   J2   fstat /ext4/W2.TXT: mode=0604 (boot 2: PRADYOS's own transaction).
 *   J3   first byte of /ext4/W1.TXT and /ext4/W2.TXT (boot 3: the journal the
 *        host's debugfs wrote: w1=E, and w2=B because of the revoke).
 *   E6   fchmod(/ext4/W1.TXT, 0640), then fstat: mode=0640 r=0.
 *   R1   (A7) size and bytes of /ext4/W6.TXT (boot 6: 4096 zeros, then the
 *        4096 pattern bytes that boot 5's crashed transaction wrote).
 *
 * Phase 4 (boot 7, QEMU_PROBES=ext4w4; A8): /ext4/O1.TXT created with 4096
 * pattern bytes and kept open, the crash hook armed, then the file unlinked:
 * the kernel stops after the commit that put it on the orphan list.
 *
 * Phase 3 (boot 5, QEMU_PROBES=ext4w3): arm the crash hook, then 4096
 * pattern bytes at offset 4096 of the empty /ext4/W6.TXT: one transaction
 * that allocates two blocks (never returns).
 *
 * Phase 5 (boot 9, QEMU_PROBES=ext4w5; A12, P3d): the host put four bad
 * checksums into a fresh image (/V1.TXT's inode, a block of /VD, the leaf of
 * /XB.TXT, group 0's block bitmap).
 *   V0   /ext4/W2.TXT (intact) read back: rd=ok.
 *   V4   one block appended to W2.TXT needs the bad bitmap: r=-5.
 *   V1   open /ext4/V1.TXT reads the bad inode; V2 open /ext4/VD/F.TXT scans
 *        the bad block. sys_open reports any failed open as -ENOENT (-2),
 *        so the kernel's [ext4] checksum mismatch line names the cause.
 *   V3   /ext4/XB.TXT opens (its inode is intact); reading it meets the bad
 *        leaf: r=-5.
 *   V5   fchmod(/ext4/W1.TXT, 0640) after V4 aborted the journal: r=-30.
 *
 * On the tree before DDR-1218, E1 is -EROFS, E2 has no driver write, C1's
 * hook does not exist, and nothing replays (J2, J3). */
#include "pradyos.h"

#ifndef E4W_PHASE
#error "E4W_PHASE must be 1 to 5"
#endif

#define O_RDWR     0x2
#define O_CREAT    0x40
#define SEEK_SET   0
#define PC_DISCARD 1
#define PC_FREE    5
#define PC_E4CRASH 9           /* DDR-1218 §3 */
#define PC_E4EXT   10          /* DDR-1218 A7 */
#ifndef SYS_FTRUNCATE
#define SYS_FTRUNCATE 94
#endif
#ifndef SYS_FCHMOD
#define SYS_FCHMOD 135
#endif
#ifndef SYS_RENAME
#define SYS_RENAME 95
#endif
#ifndef SYS_LINK
#define SYS_LINK 132           /* DDR-1213 P5.1 */
#endif
#ifndef SYS_MKDIR
#define SYS_MKDIR 136          /* DDR-1218 A10 */
#endif
#ifndef SYS_PCACHE_PROBE
#define SYS_PCACHE_PROBE 128
#endif

#define nsi pradyos_syscall
#define NONE (-999999)

/* One line: up to four "text value" pairs (say4; say takes three), then
 * " .\n", in one write. A value of NONE prints the text only; a value
 * 0x10000 + c (c < 256) prints the character c (the J3 bytes). */
#define CH(c) (0x10000L + (unsigned char)(c))
static void say4(const char *t0, long v0, const char *t1, long v1, const char *t2, long v2,
                 const char *t3, long v3) {
    char buf[160];
    long n = 0;
    const char *ts[4] = { t0, t1, t2, t3 };
    long vs[4] = { v0, v1, v2, v3 };
    for (int k = 0; k < 4 && ts[k]; k++) {
        for (const char *p = ts[k]; *p && n < 140; p++) buf[n++] = *p;
        long v = vs[k];
        if (v == NONE) continue;
        if (v >= 0x10000L && v < 0x10100L) { buf[n++] = (char)(v - 0x10000L); continue; }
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
#define say(a, b, c, d, e, f) say4(a, b, c, d, e, f, 0, 0)

__attribute__((noreturn)) static void fail(const char *why, long v) {
    say("E4WTEST FAIL: ", NONE, why, v, 0, 0);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

__attribute__((unused)) static long ropen(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR, 0);
    if (fd < 0)
        fail(path, fd);
    return fd;
}

/* The permission bits as an octal-looking decimal (0600 -> 600). */
__attribute__((unused)) static long mode_of(long fd) {
    long st[18];
    for (int i = 0; i < 18; i++)
        st[i] = -1;                        /* written first: copy-on-write */
    long r = nsi(SYS_FSTAT, fd, (long)st, 0);
    if (r != 0)
        fail("fstat ", r);
    unsigned m = ((const unsigned *)st)[6] & 07777u;
    return (long)(m >> 6 & 7) * 100 + (long)(m >> 3 & 7) * 10 + (long)(m & 7);
}

/* user.ld has no writable segment (W^X by construction), so every buffer
 * is on the stack. */
#define BUF 4096

/* A7: st_size (Linux struct stat, +48). */
__attribute__((unused)) static long size_of(long fd) {
    long st[18];
    for (int i = 0; i < 18; i++)
        st[i] = -1;
    long r = nsi(SYS_FSTAT, fd, (long)st, 0);
    if (r != 0)
        fail("fstat ", r);
    return st[6];
}

/* A7: the pattern byte at file offset i. */
static char pat(long i) { return (char)('a' + i % 26); }

__attribute__((unused)) static long free_units(long fd) {
    return nsi(SYS_PCACHE_PROBE, PC_FREE, fd, 0);
}

/* A11: VFS_PC_E4EXT, (depth << 16) | extents. */
__attribute__((unused)) static long ext_of(long fd) {
    return nsi(SYS_PCACHE_PROBE, PC_E4EXT, fd, 0);
}

/* A7: write n pattern bytes from offset off, in chunks; the total, or the
 * first negative result. */
__attribute__((unused)) static long put_pat(long fd, long off, long n) {
    char g_buf[BUF];
    long done = 0;
    while (done < n) {
        long k = n - done < BUF ? n - done : BUF;
        for (long i = 0; i < k; i++)
            g_buf[i] = pat(off + done + i);
        nsi(SYS_LSEEK, fd, off + done, SEEK_SET);
        long w = nsi(SYS_WRITE, fd, (long)g_buf, k);
        if (w != k)
            return w < 0 ? w : -1;
        done += k;
    }
    return done;
}

/* A7: 1 if [off, off + n) of the device's copy reads as want(i) for each
 * offset i; want is 0 for zeros, 1 for the pattern. */
__attribute__((unused)) static int check(long fd, long off, long n, int want) {
    char g_buf[BUF];
    nsi(SYS_PCACHE_PROBE, PC_DISCARD, fd, 0);    /* from the device */
    long done = 0;
    while (done < n) {
        long k = n - done < BUF ? n - done : BUF;
        nsi(SYS_LSEEK, fd, off + done, SEEK_SET);
        if (nsi(SYS_READ, fd, (long)g_buf, k) != k)
            return 0;
        for (long i = 0; i < k; i++)
            if (g_buf[i] != (want ? pat(off + done + i) : 0))
                return 0;
        done += k;
    }
    return 1;
}

#if E4W_PHASE == 1
static void arm_e1(void) {
    long fd = ropen("/ext4/W1.TXT");
    long r = nsi(SYS_FCHMOD, fd, 0600, 0);
    long m = mode_of(fd);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_E4W_E1 mode=0", m, " r=", r, 0, 0);
}

static void arm_e2(void) {
    char g_buf[BUF];
    long fd = ropen("/ext4/W1.TXT");
    for (int i = 0; i < 4096; i++)
        g_buf[i] = 'C';
    nsi(SYS_LSEEK, fd, 4096, SEEK_SET);
    long wr = nsi(SYS_WRITE, fd, (long)g_buf, 4096);
    nsi(SYS_PCACHE_PROBE, PC_DISCARD, fd, 0);   /* the read comes from the device */
    for (int i = 0; i < 4096; i++)
        g_buf[i] = 0;
    nsi(SYS_LSEEK, fd, 4096, SEEK_SET);
    long rd = nsi(SYS_READ, fd, (long)g_buf, 4096);
    int ok = rd == 4096;
    for (int i = 0; ok && i < 4096; i++)
        ok = g_buf[i] == 'C';
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_E4W_E2 wr=", wr, ok ? " rd=ok" : " rd=bad", NONE, 0, 0);
}

/* A7 G1: an extending write of 10000 bytes into the empty W3. */
static void arm_g1(long fd) {
    long f0 = free_units(fd);
    long wr = put_pat(fd, 0, 10000);
    long f1 = free_units(fd);
    say("PRADYOS_E4W_G1 wr=", wr, " size=", size_of(fd),
        check(fd, 0, 10000, 1) ? " rd=ok dfree=" : " rd=bad dfree=", f0 - f1);
}

/* A7 G2: four rounds of one-block appends, W4 then W5. */
static void arm_g2(void) {
    long a = ropen("/ext4/W4.TXT"), b = ropen("/ext4/W5.TXT");
    long f0 = free_units(a);
    for (long k = 0; k < 4; k++) {
        long r = put_pat(a, k * 4096, 4096);
        if (r != 4096)
            fail("G2 W4 ", r);
        r = put_pat(b, k * 4096, 4096);
        if (r != 4096)
            fail("G2 W5 ", r);
    }
    long f1 = free_units(a);
    say("PRADYOS_E4W_G2 ext=", ext_of(a), " dfree=", f0 - f1, 0, 0);
    nsi(SYS_CLOSE, b, 0, 0);
    /* A11 X1: W4 has four extents and its goal block is W5's last one, so
     * the append converts it to depth 1 (one data block, one leaf). */
    f0 = free_units(a);
    long x = put_pat(a, 4 * 4096, 4096);
    f1 = free_units(a);
    long e = ext_of(a);
    say4("PRADYOS_E4W_X1 r=", x, " ext=", e & 0xFFFF, " depth=", e >> 16, " dfree=", f0 - f1);
    /* X1B: the goal is the leaf block, so a second extent in the leaf. */
    f0 = free_units(a);
    x = put_pat(a, 5 * 4096, 4096);
    if (x != 4096)
        fail("X1B write ", x);
    f1 = free_units(a);
    e = ext_of(a);
    say("PRADYOS_E4W_X1B ext=", e & 0xFFFF, " depth=", e >> 16, " dfree=", f0 - f1);
    nsi(SYS_CLOSE, a, 0, 0);
}

/* A11 X2: the host-made /XB.TXT read back in full, before any write
 * (DDR-1218 §18.3 correction). */
static void arm_x2(void) {
    char g_buf[BUF];
    long fd = ropen("/ext4/XB.TXT");
    nsi(SYS_PCACHE_PROBE, PC_DISCARD, fd, 0);     /* from the device */
    int ok = size_of(fd) == 340L * 4096;
    for (long off = 0; ok && off < 340L * 4096; off += BUF) {
        nsi(SYS_LSEEK, fd, off, SEEK_SET);
        if (nsi(SYS_READ, fd, (long)g_buf, BUF) != BUF)
            ok = 0;
        for (long i = 0; ok && i < BUF; i++)
            if ((unsigned char)g_buf[i] != (off + i) % 251)
                ok = 0;
    }
    long e = ext_of(fd);
    say(ok ? "PRADYOS_E4W_X2 rd=ok ext=" : "PRADYOS_E4W_X2 rd=bad ext=", e & 0xFFFF,
        " depth=", e >> 16, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* §18.11 U1: the host-made /UN.TXT (eight unwritten blocks over freed 'S'
 * blocks) read in full from the device reads as zeros. */
static void arm_u1(void) {
    char g_buf[BUF];
    long fd = ropen("/ext4/UN.TXT");
    nsi(SYS_PCACHE_PROBE, PC_DISCARD, fd, 0);     /* from the device */
    long size = size_of(fd), nz = 0;
    for (long off = 0; off < 32768; off += BUF) {
        nsi(SYS_LSEEK, fd, off, SEEK_SET);
        if (nsi(SYS_READ, fd, (long)g_buf, BUF) != BUF)
            nz = -1;
        for (long i = 0; nz >= 0 && i < BUF; i++)
            nz += g_buf[i] != 0;
    }
    say("PRADYOS_E4W_U1 size=", size, " nz=", nz, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* §18.12 U2: the host-made /HT.TXT (4096 bytes in block 0, i_size 6144, so
 * block 1 is a hole that i_size reaches into). A 100-byte write at 6144 must
 * be refused with -EFBIG and leave the size at 6144. */
static void arm_u2(void) {
    char g_buf[100];
    long fd = ropen("/ext4/HT.TXT");            /* O_RDWR */
    for (int i = 0; i < 100; i++)
        g_buf[i] = 'h';
    nsi(SYS_LSEEK, fd, 6144, SEEK_SET);
    long r = nsi(SYS_WRITE, fd, (long)g_buf, 100);
    say("PRADYOS_E4W_U2 r=", r, " size=", size_of(fd), 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* A11 E2X, X3 on /XB.TXT, then X4 on W4. */
static void arm_x(void) {
    long fd = ropen("/ext4/XB.TXT");
    /* E2X: the leaf is full and the goal block is in use. */
    long f0 = free_units(fd);
    long x = put_pat(fd, 340L * 4096, 4096);
    long f1 = free_units(fd);
    say("PRADYOS_E4W_E2X r=", x, f0 == f1 ? " free=same" : " free=diff", NONE, 0, 0);
    f0 = free_units(fd);
    long r = nsi(SYS_FTRUNCATE, fd, 100L * 4096, 0);
    if (r != 0)
        fail("X3 ftruncate ", r);
    f1 = free_units(fd);
    long e = ext_of(fd);
    say4("PRADYOS_E4W_X3 size=", size_of(fd), " ext=", e & 0xFFFF, " depth=", e >> 16,
         " dfree=", f0 - f1);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = ropen("/ext4/W4.TXT");
    f0 = free_units(fd);
    r = nsi(SYS_FTRUNCATE, fd, 4096, 0);
    if (r != 0)
        fail("X4 ftruncate ", r);
    f1 = free_units(fd);
    e = ext_of(fd);
    say4("PRADYOS_E4W_X4 size=", size_of(fd), " ext=", e & 0xFFFF, " depth=", e >> 16,
         " dfree=", f0 - f1);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* A7 G3-G5 on W3 (10000 bytes after G1). */
static void arm_g345(long fd) {
    long f0 = free_units(fd);
    long r = nsi(SYS_FTRUNCATE, fd, 4096, 0);
    long f1 = free_units(fd);
    if (r != 0)
        fail("G3 ftruncate ", r);
    say("PRADYOS_E4W_G3 size=", size_of(fd), " dfree=", f0 - f1, 0, 0);
    r = nsi(SYS_FTRUNCATE, fd, 6000, 0);
    if (r != 0)
        fail("G4 ftruncate ", r);
    say("PRADYOS_E4W_G4 size=", size_of(fd), check(fd, 4096, 1904, 0) ? " rd=zeros" : " rd=bad", NONE, 0, 0);
    /* G5's setup: pattern bytes past 4096, then a shrink to 5000 leaves
     * them on the device beyond the size (DDR-1218 A7 §14.3). */
    if (put_pat(fd, 4096, 1904) != 1904)
        fail("G5 setup write ", 0);
    r = nsi(SYS_FTRUNCATE, fd, 5000, 0);
    if (r != 0)
        fail("G5 setup ftruncate ", r);
    char z = 'Z';
    nsi(SYS_LSEEK, fd, 12288, SEEK_SET);
    long w = nsi(SYS_WRITE, fd, (long)&z, 1);
    if (w != 1)
        fail("G5 write ", w);
    say("PRADYOS_E4W_G5 off=12288 size=", size_of(fd),
        check(fd, 5000, 12288 - 5000, 0) ? " gap=zeros" : " gap=bad", NONE, 0, 0);
}

/* A8 N1: a new file, written, closed, reopened and read back. */
static void arm_n1(long x) {
    long fd = nsi(SYS_OPEN, (long)"/ext4/N1.TXT", O_RDWR | O_CREAT, 0);
    if (fd < 0) {
        say("PRADYOS_E4W_N1 cr=", fd, 0, 0, 0, 0);
        return;
    }
    long f0 = free_units(x);
    long wr = put_pat(fd, 0, 5000);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = ropen("/ext4/N1.TXT");
    int ok = size_of(fd) == 5000 && check(fd, 0, 5000, 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    long f1 = free_units(x);
    say("PRADYOS_E4W_N1 cr=0 wr=", wr, ok ? " rd=ok dfree=" : " rd=bad dfree=", f0 - f1, 0, 0);
}

/* A8 N2: a plain unlink: the name goes and both blocks are free. */
static void arm_n2(long x) {
    long f0 = free_units(x);
    long r = nsi(SYS_UNLINK, (long)"/ext4/W7.TXT", 0, 0);
    long f1 = free_units(x);
    long o = nsi(SYS_OPEN, (long)"/ext4/W7.TXT", O_RDWR, 0);
    if (o >= 0) {
        nsi(SYS_CLOSE, o, 0, 0);
        o = 0;
    }
    say("PRADYOS_E4W_N2 r=", r, " open=", o, " dfree=", f0 - f1);
}

/* A8 N3: a create in /ext4/D, whose only block is full. */
static void arm_n3(long x) {
    long f0 = free_units(x);
    long fd = nsi(SYS_OPEN, (long)"/ext4/D/NEW.TXT", O_RDWR | O_CREAT, 0);
    long f1 = free_units(x);
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_E4W_N3 cr=", fd < 0 ? fd : 0, " dfree=", f0 - f1, 0, 0);
}

/* A8 N4: an unlink while open frees nothing; the descriptor still reads the
 * bytes, and the close frees the block. */
static void arm_n4(long x) {
    long fd = nsi(SYS_OPEN, (long)"/ext4/N4.TXT", O_RDWR | O_CREAT, 0);
    if (fd < 0 || put_pat(fd, 0, 4096) != 4096)
        fail("N4 setup ", fd);
    long f0 = free_units(x);
    long r = nsi(SYS_UNLINK, (long)"/ext4/N4.TXT", 0, 0);
    long f1 = free_units(x);
    int ok = check(fd, 0, 4096, 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    long f2 = free_units(x);
    say("PRADYOS_E4W_N4 r=", r, ok ? " rd=ok held=" : " rd=bad held=", f0 - f1, " closed=", f1 - f2);
}

/* A9: a regular file of n pattern bytes, closed. */
static void mkpat(const char *path, long n) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT, 0);
    if (fd < 0 || put_pat(fd, 0, n) != n)
        fail(path, fd);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* A9: 1 if path opens with n pattern bytes. */
static int reads(const char *path, long n) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR, 0);
    if (fd < 0)
        return 0;
    int ok = size_of(fd) == n && check(fd, 0, n, 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    return ok;
}

/* A9: open(path)'s result, the descriptor closed: 0 or the error. */
static long gone(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR, 0);
    if (fd >= 0) {
        nsi(SYS_CLOSE, fd, 0, 0);
        return 0;
    }
    return fd;
}

/* A9 K1 to K3: a second name; unlink of one keeps the other; -EEXIST. */
static void arm_k(long x) {
    mkpat("/ext4/K1.TXT", 100);
    long ln = nsi(SYS_LINK, (long)"/ext4/K1.TXT", (long)"/ext4/K1B.TXT", 0);
    say("PRADYOS_E4W_K1 cr=0 ln=", ln, reads("/ext4/K1B.TXT", 100) ? " rd=ok" : " rd=bad",
        NONE, 0, 0);
    long f0 = free_units(x);
    long r = nsi(SYS_UNLINK, (long)"/ext4/K1.TXT", 0, 0);
    long f1 = free_units(x);
    say("PRADYOS_E4W_K2 r=", r, reads("/ext4/K1B.TXT", 100) ? " rd=ok dfree=" : " rd=bad dfree=",
        f0 - f1, 0, 0);
    ln = nsi(SYS_LINK, (long)"/ext4/K1B.TXT", (long)"/ext4/N1.TXT", 0);
    say("PRADYOS_E4W_K3 ln=", ln, 0, 0, 0, 0);
}

/* A9 Q1 to Q4: rename to a new name, over an unheld file, into another
 * directory, and over a held file. */
static void arm_q(long x) {
    mkpat("/ext4/Q1.TXT", 100);
    long f0 = free_units(x);
    long r = nsi(SYS_RENAME, (long)"/ext4/Q1.TXT", (long)"/ext4/Q1B.TXT", 0);
    long f1 = free_units(x);
    say("PRADYOS_E4W_Q1 r=", r, " old=", gone("/ext4/Q1.TXT"),
        reads("/ext4/Q1B.TXT", 100) ? " rd=ok dfree=" : " rd=bad dfree=", f0 - f1);

    mkpat("/ext4/Q2.TXT", 100);
    mkpat("/ext4/Q2T.TXT", 4096);
    f0 = free_units(x);
    r = nsi(SYS_RENAME, (long)"/ext4/Q2.TXT", (long)"/ext4/Q2T.TXT", 0);
    f1 = free_units(x);
    say("PRADYOS_E4W_Q2 r=", r, reads("/ext4/Q2T.TXT", 100) ? " rd=ok dfree=" : " rd=bad dfree=",
        f0 - f1, 0, 0);

    mkpat("/ext4/Q3.TXT", 100);
    r = nsi(SYS_RENAME, (long)"/ext4/Q3.TXT", (long)"/ext4/D/Q3.TXT", 0);
    say("PRADYOS_E4W_Q3 r=", r, " old=", gone("/ext4/Q3.TXT"),
        reads("/ext4/D/Q3.TXT", 100) ? " rd=ok" : " rd=bad", NONE);

    mkpat("/ext4/Q4.TXT", 100);
    mkpat("/ext4/Q4T.TXT", 4096);
    long fd = ropen("/ext4/Q4T.TXT");
    f0 = free_units(x);
    r = nsi(SYS_RENAME, (long)"/ext4/Q4.TXT", (long)"/ext4/Q4T.TXT", 0);
    f1 = free_units(x);
    int ok = check(fd, 0, 4096, 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    long f2 = free_units(x);
    say("PRADYOS_E4W_Q4 r=", r, " dfree=", f0 - f1,
        ok ? " rd=ok closed=" : " rd=bad closed=", f1 - f2);
}

/* A10: an O_CREAT open's result under a directory, closed: 0 or the error
 * (-ENOENT once the directory is gone). */
static long mkin(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT, 0);
    if (fd >= 0) {
        nsi(SYS_CLOSE, fd, 0, 0);
        return 0;
    }
    return fd;
}

/* A10 M1 to M5: mkdir, -EEXIST, removal refused while full, "." refused
 * before routing (§17.9), removal of an empty directory, and a nested pair
 * kept for the host. M6, M6B (§18.10): the mount root, and a trailing slash. */
static void arm_m(long x) {
    long f0 = free_units(x);
    long r = nsi(SYS_MKDIR, (long)"/ext4/MD", 0755, 0);
    long f1 = free_units(x);
    long cr = r == 0 ? mkin("/ext4/MD/F.TXT") : r;
    say("PRADYOS_E4W_M1 r=", r, " dfree=", f0 - f1, " cr=", cr);
    r = nsi(SYS_MKDIR, (long)"/ext4/MD", 0755, 0);
    say("PRADYOS_E4W_M2 r=", r, 0, 0, 0, 0);
    if (cr != 0)
        fail("M3 setup ", cr);
    long full = nsi(SYS_UNLINK, (long)"/ext4/MD", 0, 0);
    say("PRADYOS_E4W_M3 full=", full, " kept=", gone("/ext4/MD/F.TXT"), 0, 0);
    nsi(SYS_UNLINK, (long)"/ext4/MD/F.TXT", 0, 0);
    long dot = nsi(SYS_UNLINK, (long)"/ext4/MD/.", 0, 0);      /* §17.9 item 1 */
    long kept = nsi(SYS_MKDIR, (long)"/ext4/MD", 0755, 0);
    say("PRADYOS_E4W_M5 dot=", dot, " kept=", kept, 0, 0);
    f0 = free_units(x);
    r = nsi(SYS_UNLINK, (long)"/ext4/MD", 0, 0);
    f1 = free_units(x);
    say("PRADYOS_E4W_M3B r=", r, " dfree=", f0 - f1, " gone=", mkin("/ext4/MD/G.TXT"));
    r = nsi(SYS_MKDIR, (long)"/ext4/MK", 0755, 0);
    long sub = nsi(SYS_MKDIR, (long)"/ext4/MK/SUB", 0755, 0);
    say("PRADYOS_E4W_M4 r=", r, " sub=", sub, 0, 0);
    long root = nsi(SYS_MKDIR, (long)"/ext4", 0755, 0);       /* §18.10 */
    long ms = nsi(SYS_MKDIR, (long)"/ext4/MS", 0755, 0);
    if (ms != 0)
        fail("M6 setup ", ms);
    long sl = nsi(SYS_UNLINK, (long)"/ext4/MS/", 0, 0);
    say("PRADYOS_E4W_M6 root=", root, " sl=", sl, " gn=", mkin("/ext4/MS/G.TXT"));
    long fsl = nsi(SYS_UNLINK, (long)"/ext4/W1.TXT/", 0, 0);
    say("PRADYOS_E4W_M6B fsl=", fsl, " kept=", gone("/ext4/W1.TXT"), 0, 0);
}

static void arm_c1(void) {
    long fd = ropen("/ext4/W2.TXT");
    long r = nsi(SYS_PCACHE_PROBE, PC_E4CRASH, fd, 0);
    say("PRADYOS_E4W_ARMED r=", r, 0, 0, 0, 0);
    if (r != 0)
        fail("arm ", r);
    r = nsi(SYS_FCHMOD, fd, 0604, 0);              /* never returns (C1) */
    say("PRADYOS_E4W_C1 returned r=", r, 0, 0, 0, 0);
}
#elif E4W_PHASE == 2
static long first_byte(const char *path) {
    char g_buf[BUF];
    long fd = ropen(path);
    long n = nsi(SYS_READ, fd, (long)g_buf, 4096);
    nsi(SYS_CLOSE, fd, 0, 0);
    if (n <= 0)
        return CH('?');
    for (long i = 1; i < n; i++)
        if (g_buf[i] != g_buf[0])
            return CH('~');                        /* a mixed block */
    return CH(g_buf[0]);
}

static void arm_j(void) {
    long fd = ropen("/ext4/W2.TXT");
    long m = mode_of(fd);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_E4W_J2 mode=0", m, 0, 0, 0, 0);
    say("PRADYOS_E4W_J3 w1=", first_byte("/ext4/W1.TXT"), " w2=", first_byte("/ext4/W2.TXT"), 0, 0);
}

static void arm_e6(void) {
    long fd = ropen("/ext4/W1.TXT");
    long r = nsi(SYS_FCHMOD, fd, 0640, 0);
    long m = mode_of(fd);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_E4W_E6 mode=0", m, " r=", r, 0, 0);
}

/* A7 R1: what boot 5's crashed extending write left in W6. */
static void arm_r1(void) {
    long fd = ropen("/ext4/W6.TXT");
    long n = size_of(fd);
    int ok = n == 8192 && check(fd, 0, 4096, 0) && check(fd, 4096, 4096, 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_E4W_R1 size=", n, ok ? " rd=ok" : " rd=bad", NONE, 0, 0);
}
#elif E4W_PHASE == 4
/* A8 phase 4 (boot 7): a held unlink, crashed after its commit. */
static void arm_o0(void) {
    long fd = nsi(SYS_OPEN, (long)"/ext4/O1.TXT", O_RDWR | O_CREAT, 0);
    if (fd < 0 || put_pat(fd, 0, 4096) != 4096)
        fail("O1 setup ", fd);
    long r = nsi(SYS_PCACHE_PROBE, PC_E4CRASH, fd, 0);
    say("PRADYOS_E4W_ARMED r=", r, 0, 0, 0, 0);
    if (r != 0)
        fail("arm ", r);
    r = nsi(SYS_UNLINK, (long)"/ext4/O1.TXT", 0, 0);   /* never returns */
    say("PRADYOS_E4W_O0 returned r=", r, 0, 0, 0, 0);
}
#elif E4W_PHASE == 5
/* A12 phase 5 (boot 9): reads and a write meet bad checksums (§19.2). */
static void arm_v(void) {
    long fd = ropen("/ext4/W2.TXT");
    int ok = size_of(fd) == 4096;
    {
        char g_buf[BUF];
        nsi(SYS_PCACHE_PROBE, PC_DISCARD, fd, 0);  /* from the device */
        nsi(SYS_LSEEK, fd, 0, SEEK_SET);
        if (nsi(SYS_READ, fd, (long)g_buf, BUF) != BUF)
            ok = 0;
        for (long i = 0; ok && i < BUF; i++)
            if (g_buf[i] != 'B')
                ok = 0;
    }
    say(ok ? "PRADYOS_E4W_V0 rd=ok" : "PRADYOS_E4W_V0 rd=bad", NONE, 0, 0, 0, 0);
    say("PRADYOS_E4W_V4 r=", put_pat(fd, 4096, 4096), 0, 0, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    long r = nsi(SYS_OPEN, (long)"/ext4/V1.TXT", 0, 0);
    say("PRADYOS_E4W_V1 r=", r, 0, 0, 0, 0);
    if (r >= 0) nsi(SYS_CLOSE, r, 0, 0);
    r = nsi(SYS_OPEN, (long)"/ext4/VD/F.TXT", 0, 0);
    say("PRADYOS_E4W_V2 r=", r, 0, 0, 0, 0);
    if (r >= 0) nsi(SYS_CLOSE, r, 0, 0);
    r = nsi(SYS_OPEN, (long)"/ext4/VE/F.TXT", 0, 0);   /* §19.8 item 1 */
    say("PRADYOS_E4W_V6 r=", r < 0 ? r : 0, 0, 0, 0, 0);
    if (r >= 0) nsi(SYS_CLOSE, r, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/ext4/XB.TXT", 0, 0);
    if (fd < 0)
        fail("XB open ", fd);
    {
        char g_buf[BUF];
        nsi(SYS_PCACHE_PROBE, PC_DISCARD, fd, 0);
        nsi(SYS_LSEEK, fd, 0, SEEK_SET);
        r = nsi(SYS_READ, fd, (long)g_buf, BUF);
    }
    say("PRADYOS_E4W_V3 r=", r, 0, 0, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = ropen("/ext4/W1.TXT");
    say("PRADYOS_E4W_V5 r=", nsi(SYS_FCHMOD, fd, 0640, 0), 0, 0, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
}
#else
/* A7 phase 3 (boot 5): the crash hook, then an extending write. */
static void arm_r0(void) {
    long fd = ropen("/ext4/W6.TXT");
    long r = nsi(SYS_PCACHE_PROBE, PC_E4CRASH, fd, 0);
    say("PRADYOS_E4W_ARMED r=", r, 0, 0, 0, 0);
    if (r != 0)
        fail("arm ", r);
    r = put_pat(fd, 4096, 4096);                   /* one transaction; never returns */
    say("PRADYOS_E4W_R0 returned r=", r, 0, 0, 0, 0);
}
#endif

__attribute__((noreturn, force_align_arg_pointer))
void _start(void) {
#if E4W_PHASE == 1
    arm_e1();
    arm_e2();
    long w3 = ropen("/ext4/W3.TXT");
    arm_g1(w3);
    arm_x2();                                      /* A11 */
    arm_u1();                                      /* §18.11 */
    arm_u2();                                      /* §18.12 */
    arm_g2();
    arm_x();                                       /* A11 */
    arm_g345(w3);
    nsi(SYS_CLOSE, w3, 0, 0);
    long x = ropen("/ext4/W1.TXT");                /* A8: free_units' handle */
    arm_n1(x);
    arm_n2(x);
    arm_n3(x);
    arm_n4(x);
    arm_k(x);                                      /* A9 */
    arm_q(x);
    arm_m(x);                                      /* A10 */
    nsi(SYS_CLOSE, x, 0, 0);
    arm_c1();
#elif E4W_PHASE == 2
    arm_j();
    arm_e6();
    arm_r1();
#elif E4W_PHASE == 4
    arm_o0();
#elif E4W_PHASE == 5
    arm_v();                                       /* A12 */
#else
    arm_r0();
#endif
    say("PRADYOS_E4W_DONE phase=", E4W_PHASE, 0, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
