/* user/pcachetest.c -- DDR-1190 Amendment 3 (C2.1 P2): page-cache probe, gate
 * smoke-pagecache. Sovereign (SYS_PCACHE_PROBE is), rooted on the FAT32 mount,
 * which overwrites in place, so overwrites inside the size are deferred.
 *
 *   E   the same 4 KiB read twice: the second read makes no filesystem read
 *       (COUNT unchanged), the first made at least one, both return the data.
 *   E2  an overwrite is visible to a read before any write-back.
 *   F0  an overwrite then DISCARD: the read returns the OLD bytes, so the
 *       write was deferred, not written through.
 *   F   an overwrite, fsync, DISCARD: the read returns the NEW bytes.
 *   F2  an overwrite, then DIRTY polled until 0 (at most 20 s), DISCARD: the
 *       NEW bytes (the thread, V6; A3.15).
 *   S   an overwrite, sync() returns 0, DISCARD: the NEW bytes (A3.15).
 *   X   a deferred overwrite, then an append (through), fsync, reopen: the
 *       appended bytes are there, so the write-back kept the new size (A3.16).
 *
 * DISCARD drops every cached page of the mount without writing it, so a read
 * after it shows what is on the device. The probe REPORTS and the gate JUDGES
 * (DDR-1020); each line is one write(2) (DDR-1056). */
#include "pradyos.h"

#define O_RDWR    0x2
#define O_CREAT   0x40
#define O_TRUNC   0x200
#define SEEK_SET  0
#define PC_COUNT   0
#define PC_DISCARD 1
#define PC_DIRTY   2
#define FILE_LEN   8192

#define nsi pradyos_syscall

static void say(const char *s, long a, const char *s2, long b, const char *s3, long c) {
    char buf[160];
    long n = 0;
    const char *parts[3] = { s, s2, s3 };
    long vals[3] = { a, b, c };
    for (int k = 0; k < 3; k++) {
        for (const char *p = parts[k]; p && *p && n < 140; p++) buf[n++] = *p;
        if (!parts[k]) break;
        if (vals[k] == -999999) continue;
        long v = vals[k];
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
#define NONE (-999999)

__attribute__((noreturn)) static void fail(const char *why) {
    say("PCACHE FAIL: ", NONE, why, NONE, 0, NONE);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

struct ts { long sec, nsec; };
static void nap_ms(long ms) {
    struct ts t = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}

/* No writable globals (user.ld): the fd and the buffers live on the stack. */
static long pread_(long fd, long off, char *b, long n) {
    nsi(SYS_LSEEK, fd, off, SEEK_SET);
    return nsi(SYS_READ, fd, (long)b, n);
}
static long pwrite_(long fd, long off, const char *b, long n) {
    nsi(SYS_LSEEK, fd, off, SEEK_SET);
    return nsi(SYS_WRITE, fd, (long)b, n);
}
static int all(const char *b, long n, char c) {
    for (long i = 0; i < n; i++) if (b[i] != c) return 0;
    return 1;
}
static long probe(long fd, long op) { return nsi(SYS_PCACHE_PROBE, op, fd, 0); }

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    char page[4096];
    char b16[16];

    /* The file: 8 KiB of 'A', written as extending writes (through, A3.11). */
    long fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR | O_CREAT | O_TRUNC, 0);
    if (fd < 0) fail("open");
    for (long i = 0; i < 4096; i++) page[i] = 'A';
    if (pwrite_(fd, 0, page, 4096) != 4096 || pwrite_(fd, 4096, page, 4096) != 4096)
        fail("seed write");
    if (probe(fd, PC_DISCARD) != 0) fail("discard op");

    /* E */
    long c0 = probe(fd, PC_COUNT);
    long r1 = pread_(fd, 0, page, 4096);
    int ok1 = r1 == 4096 && all(page, 4096, 'A');
    long c1 = probe(fd, PC_COUNT);
    long r2 = pread_(fd, 0, page, 4096);
    int ok2 = r2 == 4096 && all(page, 4096, 'A');
    long c2 = probe(fd, PC_COUNT);
    say("PRADYOS_PC_E first=", c1 > c0, " second=", c2 - c1, " same=", ok1 && ok2);

    /* E2 */
    for (int i = 0; i < 16; i++) b16[i] = 'B';
    long w = pwrite_(fd, 100, b16, 16);
    for (int i = 0; i < 16; i++) b16[i] = 0;
    long r = pread_(fd, 100, b16, 16);
    say("PRADYOS_PC_E2 wrote=", w, " seen=", r == 16 && all(b16, 16, 'B'), 0, NONE);

    /* F0: no fsync, no wait: DISCARD must lose the overwrite. */
    probe(fd, PC_DISCARD);
    r = pread_(fd, 100, b16, 16);
    say("PRADYOS_PC_F0 deferred=", r == 16 && all(b16, 16, 'A'), 0, NONE, 0, NONE);

    /* F */
    for (int i = 0; i < 16; i++) b16[i] = 'C';
    pwrite_(fd, 200, b16, 16);
    long fs = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    r = pread_(fd, 200, b16, 16);
    say("PRADYOS_PC_F fsync=", fs, " kept=", r == 16 && all(b16, 16, 'C'), 0, NONE);

    /* F2: poll the dirty count, at most 20 s (the 5 s age plus the 1 s
     * period, with margin); a thread that never writes reaches the deadline
     * and the read below shows the old bytes. */
    for (int i = 0; i < 16; i++) b16[i] = 'D';
    pwrite_(fd, 300, b16, 16);
    for (int t = 0; t < 80 && probe(fd, PC_DIRTY) != 0; t++)
        nap_ms(250);
    probe(fd, PC_DISCARD);
    r = pread_(fd, 300, b16, 16);
    say("PRADYOS_PC_F2 kept=", r == 16 && all(b16, 16, 'D'), 0, NONE, 0, NONE);

    /* S: sync must write a fresh overwrite back. */
    for (int i = 0; i < 16; i++) b16[i] = 'E';
    long ws = pwrite_(fd, 400, b16, 16);
    long sy = nsi(SYS_SYNC, 0, 0, 0);
    long dc = probe(fd, PC_DISCARD);
    r = pread_(fd, 400, b16, 16);
    say("PRADYOS_PC_S sync=", sy, " kept=", ws == 16 && dc == 0 && r == 16 && all(b16, 16, 'E'),
        0, NONE);

    /* X */
    for (int i = 0; i < 16; i++) b16[i] = 'F';
    long xo = pwrite_(fd, 600, b16, 16);
    for (int i = 0; i < 16; i++) b16[i] = 'G';
    long xa = pwrite_(fd, FILE_LEN, b16, 16);
    long xf = nsi(SYS_FSYNC, fd, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR, 0);
    for (int i = 0; i < 16; i++) b16[i] = 0;
    r = fd < 0 ? -1 : pread_(fd, FILE_LEN, b16, 16);
    say("PRADYOS_PC_X grown=", xo == 16 && xa == 16 && xf == 0 && r == 16 && all(b16, 16, 'G'),
        0, NONE, 0, NONE);

    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_PC_DONE", NONE, 0, NONE, 0, NONE);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
