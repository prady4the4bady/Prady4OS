/* user/dmnttest.c - DDR-1223: one filesystem context per disk (smoke-dmount).
 *
 * The gate boots with one SFS disk that is the default root, disk 3 and
 * /persist at once. This probe runs on the default root and is sovereign, so
 * "/persist/X" routes to the mount point and "/X" is the root:
 *   B1  a file written through / and synced reads back through /persist
 *   B2  a file written through /persist and synced reads back through /
 *   B3  B1's file, unlinked through /, is gone through /persist
 * B0 is the kernel's own `[fs] persist blk=3 mounts=1 .` line.
 *
 * On the tree before DDR-1223, /persist is a second context with its own tree
 * root: B1 and B2 print r=-2 same=0. */
#include "pradyos.h"

#define O_RDWR   0x2
#define O_CREAT  0x40
#define nsi pradyos_syscall

static void put(const char *tag, long v, int has_same, int same) {
    char buf[96];
    long n = 0;
    for (const char *p = tag; *p && n < 60; p++) buf[n++] = *p;
    unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
    char d[20];
    int nd = 0;
    do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) buf[n++] = '-';
    while (nd) buf[n++] = d[--nd];
    if (has_same) {
        for (const char *p = " same="; *p; p++) buf[n++] = *p;
        buf[n++] = same ? '1' : '0';
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    put(why, v, 0, 0);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

static void write8(const char *path, const char *what) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT, 0644);
    if (fd < 0)
        fail("DMNTTEST FAIL: open ", fd);
    long w = nsi(SYS_WRITE, fd, (long)what, 8);
    if (w != 8)
        fail("DMNTTEST FAIL: write ", w);
    long f = nsi(SYS_FSYNC, fd, 0, 0);
    if (f != 0)
        fail("DMNTTEST FAIL: fsync ", f);
    nsi(SYS_CLOSE, fd, 0, 0);
}

/* The byte count read, or the open's error; *same = the 8 bytes match. */
static long read8(const char *path, const char *want, int *same) {
    char b[16];
    *same = 0;
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0)
        return fd;
    long r = nsi(SYS_READ, fd, (long)b, sizeof b);
    nsi(SYS_CLOSE, fd, 0, 0);
    int eq = r == 8;
    for (int i = 0; eq && i < 8; i++)
        if (b[i] != want[i]) eq = 0;
    *same = eq;
    return r;
}

__attribute__((noreturn, force_align_arg_pointer))
void _start(void) {
    int same;
    long r;
    write8("/DMA.TXT", "via-root");
    r = read8("/persist/DMA.TXT", "via-root", &same);
    put("PRADYOS_DMNT_B1 r=", r, 1, same);

    write8("/persist/DMB.TXT", "via-pers");
    r = read8("/DMB.TXT", "via-pers", &same);
    put("PRADYOS_DMNT_B2 r=", r, 1, same);

    r = nsi(SYS_UNLINK, (long)"/DMA.TXT", 0, 0);
    if (r != 0)
        fail("DMNTTEST FAIL: unlink ", r);
    r = read8("/persist/DMA.TXT", "via-root", &same);
    put("PRADYOS_DMNT_B3 r=", r, 0, 0);

    put("PRADYOS_DMNT_DONE ", 1, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
