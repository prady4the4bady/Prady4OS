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
 * reference count P1 adds, and V3 shows it is not vacuous). */
#include "pradyos.h"

#define O_RDWR    0x2
#define O_CREAT   0x40
#define O_TRUNC   0x200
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
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    say("VFSTEST FAIL: ", NONE, why, v, 0, 0, 0, 0);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

static long open_new(const char *path) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT | O_TRUNC, 0);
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

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call vfs_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void vfs_main(void) {
    say("PRADYOS_VFS_START", NONE, 0, 0, 0, 0, 0, 0);
    arm_o1();
    arm_o2();
    arm_o3();
    arm_o4();
    say("PRADYOS_VFS_DONE", NONE, 0, 0, 0, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
