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
 *   X   a deferred overwrite, then an append, fsync, reopen: the appended
 *       bytes are there, so the write-back kept the new size (A3.16, A3.17).
 *   A   an append, DISCARD, reopen: the bytes are gone, so the append waited
 *       in the append buffer (A3.17).
 *   A2  an append, fsync, DISCARD, reopen: the bytes are there.
 *   T0  that overwrite's buffer exists and holds no reservation: the file
 *       did not grow (A3.19).
 *   T   a 1-byte overwrite inside the partial last page, DISCARD: the old
 *       byte, so the tail waited in the buffer (A3.18).
 *   T2  the same overwrite, fsync, DISCARD: the new byte.
 *
 * Run with argument SFS (a second instance, rooted on the SFS mount), it runs
 * the SFS arms instead (A3.17):
 *   G   create, append, DISCARD, reopen: the bytes are gone (deferred).
 *   G2  append, fsync, DISCARD, reopen: the bytes are there.
 *
 * DISCARD drops every cached page of the mount without writing it, so a read
 * after it shows what is on the device. The probe REPORTS and the gate JUDGES
 * (DDR-1020); each line is one write(2) (DDR-1056). */
#include "pradyos.h"

#define O_RDWR    0x2
#define O_CREAT   0x40
#define O_TRUNC   0x200
#define SEEK_SET  0
#define SEEK_END  2
#define PC_COUNT   0
#define PC_DISCARD 1
#define PC_DIRTY   2
#define PC_RESV    3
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

/* A3.17: the SFS arms, on the SFS root. */
__attribute__((noreturn)) static void sfs_main(void) {
    char b16[16];
    long fd = nsi(SYS_OPEN, (long)"/PCG.TXT", O_RDWR | O_CREAT | O_TRUNC, 0);
    if (fd < 0) fail("sfs open");

    /* G */
    for (int i = 0; i < 16; i++) b16[i] = 'G';
    long gw = nsi(SYS_WRITE, fd, (long)b16, 16);
    /* G0 (A3.20): a read past the live buffer's end reads the device only. */
    long g0 = pread_(fd, 24, b16, 4);
    say("PRADYOS_PC_G0 pasteof=", gw == 16 && g0 == 0, 0, NONE, 0, NONE);
    long gd = probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCG.TXT", O_RDWR, 0);
    for (int i = 0; i < 16; i++) b16[i] = 0;
    long r = fd < 0 ? -1 : pread_(fd, 0, b16, 16);
    say("PRADYOS_PC_G deferred=", gw == 16 && gd == 0 && r == 0, 0, NONE, 0, NONE);

    /* G2 */
    for (int i = 0; i < 16; i++) b16[i] = 'K';
    long kw = fd < 0 ? -1 : pwrite_(fd, 0, b16, 16);
    long kf = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCG.TXT", O_RDWR, 0);
    for (int i = 0; i < 16; i++) b16[i] = 0;
    r = fd < 0 ? -1 : pread_(fd, 0, b16, 16);
    say("PRADYOS_PC_G2 kept=", kw == 16 && kf == 0 && r == 16 && all(b16, 16, 'K'),
        0, NONE, 0, NONE);

    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_PC_GDONE", NONE, 0, NONE, 0, NONE);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call pc_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void pc_main(long *spp) {
    const char *role = spp[0] >= 2 ? (const char *)spp[2] : "";
    if (role[0] == 'S' && role[1] == 'F' && role[2] == 'S' && role[3] == 0)
        sfs_main();
    char page[4096];
    char b16[16];

    /* The file: 8 KiB of 'A'. The writes are appends, which wait in the
     * append buffer (A3.17), so they are fsynced before the DISCARD below,
     * or the DISCARD would drop them (A3.19). */
    long fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR | O_CREAT | O_TRUNC, 0);
    if (fd < 0) fail("open");
    for (long i = 0; i < 4096; i++) page[i] = 'A';
    if (pwrite_(fd, 0, page, 4096) != 4096 || pwrite_(fd, 4096, page, 4096) != 4096)
        fail("seed write");
    if (nsi(SYS_FSYNC, fd, 0, 0) != 0) fail("seed fsync");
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

    /* A: append at the file's actual end (FILE_LEN + 16 here), so each arm
     * tests its own step even when an earlier one went wrong. */
    long ae = fd < 0 ? -1 : nsi(SYS_LSEEK, fd, 0, SEEK_END);
    for (int i = 0; i < 16; i++) b16[i] = 'H';
    long aw = ae < 0 ? -1 : pwrite_(fd, ae, b16, 16);
    /* A0 (A3.20): a read past the live buffer's end reads the device only,
     * which FAT32 clamps at the handle's size. */
    r = ae < 0 ? -1 : pread_(fd, ae + 24, b16, 4);
    say("PRADYOS_PC_A0 pasteof=", aw == 16 && r == 0, 0, NONE, 0, NONE);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR, 0);
    r = fd < 0 || ae < 0 ? -1 : pread_(fd, ae, b16, 16);
    say("PRADYOS_PC_A deferred=", aw == 16 && r == 0, 0, NONE, 0, NONE);

    /* A2 */
    long je = fd < 0 ? -1 : nsi(SYS_LSEEK, fd, 0, SEEK_END);
    for (int i = 0; i < 16; i++) b16[i] = 'J';
    long jw = je < 0 ? -1 : pwrite_(fd, je, b16, 16);
    long jf = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR, 0);
    for (int i = 0; i < 16; i++) b16[i] = 0;
    r = fd < 0 || je < 0 ? -1 : pread_(fd, je, b16, 16);
    say("PRADYOS_PC_A2 kept=", jw == 16 && jf == 0 && r == 16 && all(b16, 16, 'J'),
        0, NONE, 0, NONE);

    /* T: the file is FILE_LEN + 32 bytes; its last page holds 32 ('G' from
     * X, then 'J' from A2). One byte at FILE_LEN + 3 is a 'G'. */
    char one = 'T';
    long tw = fd < 0 ? -1 : pwrite_(fd, FILE_LEN + 3, &one, 1);
    long tr = fd < 0 ? -1 : probe(fd, PC_RESV);
    say("PRADYOS_PC_T0 noresv=", tw == 1 && tr == 0, 0, NONE, 0, NONE);
    probe(fd, PC_DISCARD);
    one = 0;
    r = fd < 0 ? -1 : pread_(fd, FILE_LEN + 3, &one, 1);
    say("PRADYOS_PC_T deferred=", tw == 1 && r == 1 && one == 'G', 0, NONE, 0, NONE);

    /* T2 */
    one = 'T';
    long t2w = fd < 0 ? -1 : pwrite_(fd, FILE_LEN + 3, &one, 1);
    long t2f = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    one = 0;
    r = fd < 0 ? -1 : pread_(fd, FILE_LEN + 3, &one, 1);
    say("PRADYOS_PC_T2 kept=", t2w == 1 && t2f == 0 && r == 1 && one == 'T',
        0, NONE, 0, NONE);

    /* T3 (A3.22): 64 bytes at FILE_LEN - 2 run from page 1 across the end
     * (FILE_LEN + 32). Both parts are deferred, so DISCARD loses both. */
    char sp[104];
    for (int i = 0; i < 64; i++) sp[i] = 'U';
    long t3w = fd < 0 ? -1 : pwrite_(fd, FILE_LEN - 2, sp, 64);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR, 0);
    for (int i = 0; i < 34; i++) sp[i] = 0;
    r = fd < 0 ? -1 : pread_(fd, FILE_LEN - 2, sp, 34);
    long t3s = fd < 0 ? -1 : nsi(SYS_LSEEK, fd, 0, SEEK_END);
    say("PRADYOS_PC_T3 deferred=", t3w == 64 && r == 34 && sp[0] == 'A' && sp[1] == 'A' &&
        sp[2] == 'G' && t3s == FILE_LEN + 32, 0, NONE, 0, NONE);

    /* T4 */
    for (int i = 0; i < 64; i++) sp[i] = 'U';
    long t4w = fd < 0 ? -1 : pwrite_(fd, FILE_LEN - 2, sp, 64);
    long t4f = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR, 0);
    for (int i = 0; i < 64; i++) sp[i] = 0;
    r = fd < 0 ? -1 : pread_(fd, FILE_LEN - 2, sp, 64);
    say("PRADYOS_PC_T4 kept=", t4w == 64 && t4f == 0 && r == 64 && all(sp, 64, 'U'),
        0, NONE, 0, NONE);

    /* T7 (A3.22 corrected): the file is FILE_LEN + 62 now, so its last
     * page starts at FILE_LEN. 2 bytes at FILE_LEN - 1 end inside the size
     * but touch that partial page; both parts are deferred. */
    sp[0] = sp[1] = 'V';
    long t7w = fd < 0 ? -1 : pwrite_(fd, FILE_LEN - 1, sp, 2);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR, 0);
    sp[0] = sp[1] = 0;
    r = fd < 0 ? -1 : pread_(fd, FILE_LEN - 1, sp, 2);
    long t7s = fd < 0 ? -1 : nsi(SYS_LSEEK, fd, 0, SEEK_END);
    say("PRADYOS_PC_T7 deferred=", t7w == 2 && r == 2 && all(sp, 2, 'U') &&
        t7s == FILE_LEN + 62, 0, NONE, 0, NONE);

    /* T8 */
    sp[0] = sp[1] = 'V';
    long t8w = fd < 0 ? -1 : pwrite_(fd, FILE_LEN - 1, sp, 2);
    long t8f = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCACHE.TXT", O_RDWR, 0);
    sp[0] = sp[1] = 0;
    r = fd < 0 ? -1 : pread_(fd, FILE_LEN - 1, sp, 2);
    say("PRADYOS_PC_T8 kept=", t8w == 2 && t8f == 0 && r == 2 && all(sp, 2, 'V'),
        0, NONE, 0, NONE);
    nsi(SYS_CLOSE, fd, 0, 0);

    /* T5 (A3.22): a whole-page file; 8 bytes at 4092 cross its end. */
    fd = nsi(SYS_OPEN, (long)"/PCSPAN.TXT", O_RDWR | O_CREAT | O_TRUNC, 0);
    for (long i = 0; i < 4096; i++) page[i] = 'a';
    long t5s = fd < 0 ? -1 : pwrite_(fd, 0, page, 4096);
    long t5f = nsi(SYS_FSYNC, fd, 0, 0);
    for (int i = 0; i < 8; i++) sp[i] = 'b';
    long t5w = fd < 0 ? -1 : pwrite_(fd, 4092, sp, 8);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCSPAN.TXT", O_RDWR, 0);
    for (int i = 0; i < 8; i++) sp[i] = 0;
    r = fd < 0 ? -1 : pread_(fd, 4092, sp, 8);
    say("PRADYOS_PC_T5 deferred=", t5s == 4096 && t5f == 0 && t5w == 8 && r == 4 &&
        all(sp, 4, 'a'), 0, NONE, 0, NONE);

    /* T6 */
    for (int i = 0; i < 8; i++) sp[i] = 'b';
    long t6w = fd < 0 ? -1 : pwrite_(fd, 4092, sp, 8);
    long t6f = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCSPAN.TXT", O_RDWR, 0);
    for (int i = 0; i < 8; i++) sp[i] = 0;
    r = fd < 0 ? -1 : pread_(fd, 4092, sp, 8);
    say("PRADYOS_PC_T6 kept=", t6w == 8 && t6f == 0 && r == 8 && all(sp, 8, 'b'),
        0, NONE, 0, NONE);

    /* H0 (A3.22): 4 bytes 100 past the end (4100 after T6). */
    long hs = fd < 0 ? -1 : nsi(SYS_LSEEK, fd, 0, SEEK_END);
    for (int i = 0; i < 4; i++) sp[i] = 'c';
    long h0w = hs < 0 ? -1 : pwrite_(fd, hs + 100, sp, 4);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCSPAN.TXT", O_RDWR, 0);
    long h0s = fd < 0 ? -1 : nsi(SYS_LSEEK, fd, 0, SEEK_END);
    say("PRADYOS_PC_H0 deferred=", hs == 4100 && h0w == 4 && h0s == hs, 0, NONE, 0, NONE);

    /* H: the same write, fsynced; the hole reads as zeros. */
    for (int i = 0; i < 4; i++) sp[i] = 'c';
    long hw = hs < 0 ? -1 : pwrite_(fd, hs + 100, sp, 4);
    long hf = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCSPAN.TXT", O_RDWR, 0);
    for (int i = 0; i < 104; i++) sp[i] = 'x';
    r = fd < 0 || hs < 0 ? -1 : pread_(fd, hs, sp, 104);
    say("PRADYOS_PC_H kept=", hw == 4 && hf == 0 && r == 104 && all(sp, 100, 0) &&
        all(sp + 100, 4, 'c'), 0, NONE, 0, NONE);

    nsi(SYS_CLOSE, fd, 0, 0);

    /* R0 (A3.23): handle A's size goes stale when handle B grows the file
     * and fsyncs. A's write past its stale end is still deferred. */
    fd = nsi(SYS_OPEN, (long)"/PCSTALE.TXT", O_RDWR | O_CREAT | O_TRUNC, 0);
    for (int i = 0; i < 16; i++) sp[i] = 'p';
    long r0a = fd < 0 ? -1 : pwrite_(fd, 0, sp, 16);
    long r0f = nsi(SYS_FSYNC, fd, 0, 0);
    long fb = nsi(SYS_OPEN, (long)"/PCSTALE.TXT", O_RDWR, 0);
    for (int i = 0; i < 8; i++) sp[i] = 'q';
    long r0b = fb < 0 ? -1 : pwrite_(fb, 16, sp, 8);
    long r0g = nsi(SYS_FSYNC, fb, 0, 0);
    for (int i = 0; i < 4; i++) sp[i] = 'r';
    long r0w = fd < 0 ? -1 : pwrite_(fd, 40, sp, 4);
    probe(fd, PC_DISCARD);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCSTALE.TXT", O_RDWR, 0);
    long r0s = fd < 0 ? -1 : nsi(SYS_LSEEK, fd, 0, SEEK_END);
    say("PRADYOS_PC_R0 deferred=", r0a == 16 && r0f == 0 && r0b == 8 && r0g == 0 &&
        r0w == 4 && r0s == 24, 0, NONE, 0, NONE);

    /* R: B grows it to 32 and fsyncs; A (size 24) writes at 40 and fsyncs.
     * B's bytes survive; only [32, 40) is the hole. */
    for (int i = 0; i < 8; i++) sp[i] = 's';
    long rb = fb < 0 ? -1 : pwrite_(fb, 24, sp, 8);
    long rg = nsi(SYS_FSYNC, fb, 0, 0);
    for (int i = 0; i < 4; i++) sp[i] = 'r';
    long rw = fd < 0 ? -1 : pwrite_(fd, 40, sp, 4);
    long rf = nsi(SYS_FSYNC, fd, 0, 0);
    probe(fd, PC_DISCARD);              /* the read below comes from storage */
    nsi(SYS_CLOSE, fb, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);
    fd = nsi(SYS_OPEN, (long)"/PCSTALE.TXT", O_RDWR, 0);
    for (int i = 0; i < 44; i++) sp[i] = 'x';
    r = fd < 0 ? -1 : pread_(fd, 0, sp, 44);
    say("PRADYOS_PC_R kept=", rb == 8 && rg == 0 && rw == 4 && rf == 0 && r == 44 &&
        all(sp, 16, 'p') && all(sp + 16, 8, 'q') && all(sp + 24, 8, 's') &&
        all(sp + 32, 8, 0) && all(sp + 40, 4, 'r'), 0, NONE, 0, NONE);
    nsi(SYS_CLOSE, fd, 0, 0);
    say("PRADYOS_PC_DONE", NONE, 0, NONE, 0, NONE);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
