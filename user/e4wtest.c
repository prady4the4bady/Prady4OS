/* user/e4wtest.c -- DDR-1218 P1 (C2.3 item 2): ext4 journaled write, gate
 * smoke-fs-ext4w. Built twice (-DE4W_PHASE=1 and 2), both in the probe pack.
 * Runs on the system root, sovereign, and reaches the ext4 volume through
 * the /ext4 mount point (DDR-1213 P4). The probe REPORTS and the gate JUDGES
 * (DDR-1020); each line is one write(2) (DDR-1056).
 *
 * Phase 1 (boot 1, QEMU_PROBES=ext4w), on build/ext4w.img:
 *   E1   fchmod(/ext4/W1.TXT, 0600), then fstat: mode=0600 r=0.
 *   E2   4096 'C' written at offset 4096 of /ext4/W1.TXT, the mount's cached
 *        pages dropped (DISCARD), then read back: wr=4096 rd=ok.
 *   E2X  one byte at offset 8192 (the end): -EFBIG (-27) in P1.
 *   C1   arm the crash hook (VFS_PC_E4CRASH), then fchmod(/ext4/W2.TXT,
 *        0604): the kernel stops after the commit block and prints
 *        [ext4] crash-after-commit. This probe never returns from it.
 *
 * Phase 2 (boots 2 and 3, QEMU_PROBES=ext4w2): the kernel replayed at mount.
 *   J2   fstat /ext4/W2.TXT: mode=0604 (boot 2: PRADYOS's own transaction).
 *   J3   first byte of /ext4/W1.TXT and /ext4/W2.TXT (boot 3: the journal the
 *        host's debugfs wrote: w1=E, and w2=B because of the revoke).
 *   E6   fchmod(/ext4/W1.TXT, 0640), then fstat: mode=0640 r=0.
 *
 * On the tree before DDR-1218, E1 is -EROFS, E2 has no driver write, C1's
 * hook does not exist, and nothing replays (J2, J3). */
#include "pradyos.h"

#ifndef E4W_PHASE
#error "E4W_PHASE must be 1 or 2"
#endif

#define O_RDWR     0x2
#define SEEK_SET   0
#define PC_DISCARD 1
#define PC_E4CRASH 9           /* DDR-1218 §3 */
#ifndef SYS_FCHMOD
#define SYS_FCHMOD 135
#endif
#ifndef SYS_PCACHE_PROBE
#define SYS_PCACHE_PROBE 128
#endif

#define nsi pradyos_syscall
#define NONE (-999999)

/* One line: up to three "text value" pairs, then " .\n", in one write. A
 * value of NONE prints the text only; a value >= 0x10000 + c prints the
 * character c (the J3 bytes). */
#define CH(c) (0x10000L + (unsigned char)(c))
static void say(const char *t0, long v0, const char *t1, long v1, const char *t2, long v2) {
    char buf[160];
    long n = 0;
    const char *ts[3] = { t0, t1, t2 };
    long vs[3] = { v0, v1, v2 };
    for (int k = 0; k < 3 && ts[k]; k++) {
        for (const char *p = ts[k]; *p && n < 140; p++) buf[n++] = *p;
        long v = vs[k];
        if (v == NONE) continue;
        if (v >= 0x10000L) { buf[n++] = (char)(v - 0x10000L); continue; }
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
    say("E4WTEST FAIL: ", NONE, why, v, 0, 0);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

static long ropen(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR, 0);
    if (fd < 0)
        fail(path, fd);
    return fd;
}

/* The permission bits as an octal-looking decimal (0600 -> 600). */
static long mode_of(long fd) {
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
    nsi(SYS_LSEEK, fd, 8192, SEEK_SET);
    long x = nsi(SYS_WRITE, fd, (long)g_buf, 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_E4W_E2 wr=", wr, ok ? " rd=ok" : " rd=bad", NONE, 0, 0);
    say("PRADYOS_E4W_E2X r=", x, 0, 0, 0, 0);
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
#else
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
#endif

__attribute__((noreturn, force_align_arg_pointer))
void _start(void) {
#if E4W_PHASE == 1
    arm_e1();
    arm_e2();
    arm_c1();
#else
    arm_j();
    arm_e6();
#endif
    say("PRADYOS_E4W_DONE phase=", E4W_PHASE, 0, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
