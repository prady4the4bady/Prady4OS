/* user/trimtest.c - DDR-1219 P1: TRIM on SFS (smoke-trim).
 *
 * Built twice, -DTRIM_PHASE=1 and 2, packed as trimtest1 and trimtest2.
 *   Phase 1 (boot 1): write /persist/KEEP.BIN (64 KiB, a known pattern), write
 *   /persist/TRIM.BIN (512 KiB), unlink TRIM.BIN, then SYS_FSTRIM("/persist").
 *   Arm T1: the call reports at least 1024 sectors (the freed 512 KiB).
 *   Phase 2 (boot 2, same image): read KEEP.BIN back. The page cache starts
 *   empty, so the bytes come from the disk. Arm T2: byte-exact.
 * T0 is the kernel's own `[sfs] trim T0 snaps=0` line; T3 is the host's
 * allocated-block count of the image (DDR-1219 §3.3).
 *
 * On the tree before DDR-1219, SYS_FSTRIM is not registered: T1 prints
 * r=-38 ok=0. */
#include "pradyos.h"

#ifndef TRIM_PHASE
#error "TRIM_PHASE must be 1 or 2"
#endif

#define O_RDWR   0x2
#define O_CREAT  0x40
#define nsi pradyos_syscall
#define BUF 4096
#define KEEP_BLOCKS 16                  /* 64 KiB */
#define TRIM_BLOCKS 128                 /* 512 KiB: fits SFS's 256-run free list (DDR-1219 §3.3) */

static void say2(const char *t0, long v0, const char *t1, long v1) {
    char buf[128];
    long n = 0;
    const char *ts[2] = { t0, t1 };
    long vs[2] = { v0, v1 };
    for (int k = 0; k < 2 && ts[k]; k++) {
        for (const char *p = ts[k]; *p && n < 100; p++) buf[n++] = *p;
        unsigned long u = vs[k] < 0 ? 0UL - (unsigned long)vs[k] : (unsigned long)vs[k];
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (vs[k] < 0) buf[n++] = '-';
        while (nd) buf[n++] = d[--nd];
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}

__attribute__((unused)) static void say(const char *s) {
    long n = 0;
    while (s[n]) n++;
    nsi(SYS_WRITE, 1, (long)s, n);
}

__attribute__((noreturn, unused)) static void fail(const char *why, long v) {
    say2("TRIMTEST FAIL: ", 0, why, v);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

/* The KEEP.BIN byte at file offset blk * 4096 + i. */
static unsigned char pat(long blk, long i) {
    return (unsigned char)(i * 7 + blk * 13 + 1);
}

#if TRIM_PHASE == 1
static void write_file(const char *path, long blocks, int keep) {
    unsigned char b[BUF];
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT, 0644);
    if (fd < 0)
        fail(path, fd);
    for (long k = 0; k < blocks; k++) {
        for (long i = 0; i < BUF; i++)
            b[i] = keep ? pat(k, i) : (unsigned char)(0xA5 ^ k);
        long w = nsi(SYS_WRITE, fd, (long)b, BUF);
        if (w != BUF)
            fail("write ", w);
    }
    /* SFS defers buffered writes (DDR-1190 A3.17): without this, the last
     * pages can still be unallocated when TRIM.BIN is unlinked, and then
     * there are fewer freed blocks than the file's length (DDR-1219 §3.3). */
    long f = nsi(SYS_FSYNC, fd, 0, 0);
    if (f != 0)
        fail("fsync ", f);
    nsi(SYS_CLOSE, fd, 0, 0);
}
#endif

__attribute__((noreturn, force_align_arg_pointer))
void _start(void) {
#if TRIM_PHASE == 1
    write_file("/persist/KEEP.BIN", KEEP_BLOCKS, 1);
    write_file("/persist/TRIM.BIN", TRIM_BLOCKS, 0);
    long u = nsi(SYS_UNLINK, (long)"/persist/TRIM.BIN", 0, 0);
    if (u != 0)
        fail("unlink ", u);
    long r = nsi(SYS_FSTRIM, (long)"/persist", 0, 0);
    say2("PRADYOS_TRIM_T1 r=", r, " ok=", r >= 1024 ? 1 : 0);
#else
    unsigned char b[BUF];
    long fd = nsi(SYS_OPEN, (long)"/persist/KEEP.BIN", O_RDWR, 0);
    int ok = fd >= 0;
    for (long k = 0; ok && k < KEEP_BLOCKS; k++) {
        if (nsi(SYS_READ, fd, (long)b, BUF) != BUF) {
            ok = 0;
            break;
        }
        for (long i = 0; i < BUF; i++)
            if (b[i] != pat(k, i)) {
                ok = 0;
                break;
            }
    }
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
    say(ok ? "PRADYOS_TRIM_T2 keep=ok .\n" : "PRADYOS_TRIM_T2 keep=bad .\n");
#endif
    say2("PRADYOS_TRIM_DONE phase=", TRIM_PHASE, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
