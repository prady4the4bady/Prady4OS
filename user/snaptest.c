/* user/snaptest.c - DDR-1219 P3: the snapshot interface (smoke-snap).
 *
 * Built twice, -DSNAP_PHASE=1 and 2, packed as snaptest1 and snaptest2.
 *   Phase 1 (boot 1, fresh /persist): arms N0, N1, N2, N3, N4, N6, N5 in that
 *   order (DDR-1219 §8.3).
 *   Phase 2 (boot 2, same image): N7, the snapshots survive a reboot and the
 *   first still reads v1, from the disk (the page cache starts empty).
 *
 * On the tree before DDR-1219 P3, SYS_SNAPSHOT is not registered: N0 prints
 * r=-38 and passes; every later arm fails (§8.5). */
#include "pradyos.h"

#ifndef SNAP_PHASE
#error "SNAP_PHASE must be 1 or 2"
#endif

#define O_RDWR   0x2
#define O_CREAT  0x40
#define nsi pradyos_syscall
#define SNAP_CREATE 0
#define SNAP_LIST   1
#define SNAP_OPEN   2
#define SNAP_MAX    16
#ifndef SYS_PCACHE_PROBE
#define SYS_PCACHE_PROBE 128
#endif
#define PC_RESV     3     /* VFS_PC_RESV: -ENOENT when the file has no append buffer */

/* "<t0><v0><t1><v1>... ." with up to four tag/number pairs; a tag of 0 ends. */
static void say4(const char *t0, long v0, const char *t1, long v1,
                 const char *t2, long v2, const char *t3, long v3) {
    char buf[192];
    long n = 0;
    const char *ts[4] = { t0, t1, t2, t3 };
    long vs[4] = { v0, v1, v2, v3 };
    for (int k = 0; k < 4 && ts[k]; k++) {
        for (const char *p = ts[k]; *p && n < 160; p++) buf[n++] = *p;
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

static void say(const char *s) {
    long n = 0;
    while (s[n]) n++;
    nsi(SYS_WRITE, 1, (long)s, n);
}

__attribute__((noreturn, unused)) static void fail(const char *why, long v) {
    say4("SNAPTEST FAIL: ", 0, why, v, 0, 0, 0, 0);
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

/* Read up to 7 bytes of fd from offset 0 into out (NUL-terminated); a
 * failed read leaves "err". */
static void read_all(long fd, char out[8]) {
    long r = fd < 0 ? -1 : nsi(SYS_READ, fd, (long)out, 7);
    if (r < 0) {
        out[0] = 'e'; out[1] = 'r'; out[2] = 'r'; r = 3;
    }
    out[r] = 0;
}

/* Read snapshot `id` of S.TXT; "none" when it does not open. */
static void read_snap(long id, char out[8]) {
    long fd = nsi(SYS_SNAPSHOT, (long)"/persist/S.TXT", SNAP_OPEN, id);
    if (fd < 0) {
        out[0] = 'n'; out[1] = 'o'; out[2] = 'n'; out[3] = 'e'; out[4] = 0;
        return;
    }
    read_all(fd, out);
    nsi(SYS_CLOSE, fd, 0, 0);
}

__attribute__((unused)) static void putnum(long v) {
    char d[24];
    int nd = 0;
    unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
    do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) d[nd++] = '-';
    char o[24];
    for (int i = 0; i < nd; i++) o[i] = d[nd - 1 - i];
    nsi(SYS_WRITE, 1, (long)o, nd);
}

static void line(const char *head, const char *a, const char *va,
                 const char *b, const char *vb) {
    say(head); say(a); say(va);
    if (b) { say(b); say(vb); }
    say(" .\n");
}

#if SNAP_PHASE == 1
static void write_at(long fd, long off, const char *s, long n) {
    if (nsi(SYS_LSEEK, fd, off, 0) != off)
        fail("lseek ", off);
    long w = nsi(SYS_WRITE, fd, (long)s, n);
    if (w != n)
        fail("write ", w);
}
#endif

__attribute__((noreturn, force_align_arg_pointer))
void _start(void) {
    uint64_t ids[SNAP_MAX];
    char got[8];
#if SNAP_PHASE == 1
    char got2[8];
    /* N0: FAT32 has no snapshot op. */
    say4("PRADYOS_SNAP_N0 r=", nsi(SYS_SNAPSHOT, (long)"/fat", SNAP_CREATE, 0),
         0, 0, 0, 0, 0, 0);

    /* N1: S.TXT is v1 and durable, then one snapshot, listed. The fsync
     * keeps the page-cache write-back out of N1 and N2 (SN1 is N6's). */
    long fd = nsi(SYS_OPEN, (long)"/persist/S.TXT", O_RDWR | O_CREAT, 0644);
    if (fd < 0)
        fail("open ", fd);
    write_at(fd, 0, "v1", 2);
    long f = nsi(SYS_FSYNC, fd, 0, 0);
    if (f != 0)
        fail("fsync ", f);
    long id1 = nsi(SYS_SNAPSHOT, (long)"/persist", SNAP_CREATE, 0);
    long n = nsi(SYS_SNAPSHOT, (long)"/persist", SNAP_LIST, (long)ids);
    say("PRADYOS_SNAP_N1 id=");
    say(id1 > 0 ? "ok" : "bad");
    say4(" n=", n, " same=", n == 1 && id1 > 0 && ids[0] == (uint64_t)id1, 0, 0, 0, 0);
    if (id1 <= 0)
        fail("create ", id1);

    /* N2: SFS is append-only (§8.8): truncate, append v2, sync. The live
     * fd then reads first, so its page is cached under the live key. */
    long t = nsi(SYS_FTRUNCATE, fd, 0, 0);
    if (t != 0)
        fail("ftruncate ", t);
    write_at(fd, 0, "v2", 2);
    f = nsi(SYS_FSYNC, fd, 0, 0);
    if (f != 0)
        fail("fsync2 ", f);
    long lf = nsi(SYS_OPEN, (long)"/persist/S.TXT", O_RDWR, 0);
    read_all(lf, got2);
    read_snap(id1, got);
    line("PRADYOS_SNAP_N2", " snap=", got, " live=", got2);

    /* N3: the snapshot fd is read-only. */
    long sf = nsi(SYS_SNAPSHOT, (long)"/persist/S.TXT", SNAP_OPEN, id1);
    long wr = sf < 0 ? sf : nsi(SYS_WRITE, sf, (long)"zz", 2);
    say4("PRADYOS_SNAP_N3 wr=", wr, 0, 0, 0, 0, 0, 0);
    if (sf >= 0)
        nsi(SYS_CLOSE, sf, 0, 0);

    /* N4: an unknown id, and a nested path (the SFS limit, §8.1). */
    long bad  = nsi(SYS_SNAPSHOT, (long)"/persist/S.TXT", SNAP_OPEN, 0xFFFFFFL);
    long nest = nsi(SYS_SNAPSHOT, (long)"/persist/D/S.TXT", SNAP_OPEN, id1);
    if (bad >= 0) nsi(SYS_CLOSE, bad, 0, 0);
    if (nest >= 0) nsi(SYS_CLOSE, nest, 0, 0);
    say4("PRADYOS_SNAP_N4 bad=", bad, " nest=", nest, 0, 0, 0, 0);

    /* N6: an append waits in the append buffer; create writes it back.
     * The sync frees the buffer slots other mounts hold, and VFS_PC_RESV
     * shows the append waiting (held=1) and written back (after=-2):
     * DDR-1219 §8.9. */
    long y = nsi(SYS_SYNC, 0, 0, 0);
    if (y != 0)
        fail("sync ", y);
    write_at(fd, 2, "x", 1);
    long held = nsi(SYS_PCACHE_PROBE, PC_RESV, fd, 0) >= 0;
    long id2 = nsi(SYS_SNAPSHOT, (long)"/persist", SNAP_CREATE, 0);
    long after = nsi(SYS_PCACHE_PROBE, PC_RESV, fd, 0);
    read_snap(id2, got2);
    read_snap(id1, got);
    say("PRADYOS_SNAP_N6 held="); putnum(held); say(" after="); putnum(after);
    line("", " snap2=", got2, " snap1=", got);
    if (lf >= 0)
        nsi(SYS_CLOSE, lf, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);

    /* N5: 14 more fit (16 retained); the seventeenth is refused. */
    long made = 0;
    for (int k = 0; k < 14; k++)
        if (nsi(SYS_SNAPSHOT, (long)"/persist", SNAP_CREATE, 0) > 0)
            made++;
    long full = nsi(SYS_SNAPSHOT, (long)"/persist", SNAP_CREATE, 0);
    say4("PRADYOS_SNAP_N5 made=", made, " full=", full, 0, 0, 0, 0);
#else
    /* N7: after the reboot, all 16 are listed and the first reads v1. */
    long n = nsi(SYS_SNAPSHOT, (long)"/persist", SNAP_LIST, (long)ids);
    if (n > 0)
        read_snap((long)ids[0], got);
    else {
        got[0] = 'n'; got[1] = 'o'; got[2] = 'n'; got[3] = 'e'; got[4] = 0;
    }
    say("PRADYOS_SNAP_N7 n=");
    putnum(n);
    line("", " snap=", got, 0, 0);
#endif
    say4("PRADYOS_SNAP_DONE phase=", SNAP_PHASE, 0, 0, 0, 0, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
