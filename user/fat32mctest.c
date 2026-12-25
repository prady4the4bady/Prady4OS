/* user/fat32mctest.c — FAT32 multi-cluster read regression probe (DDR-973).
 *
 * ADR-024 §D5 deferred init-driven execve-respawn of PRISM on the report that
 * "execve of a large musl-C ELF read from FAT32 corrupts the loaded image",
 * root-caused at the time only as "most likely FAT32 multi-cluster reads for
 * large files". That attribution was never measured — it was written when
 * execve had only ever been exercised with the 4 KiB *asm* EXECTEST, and the
 * defect was never reproduced afterwards. This probe is the measurement, and
 * it is permanent: it fails loudly if a multi-cluster read ever does corrupt.
 *
 * The FAT volume is mkfs.fat -F32 over 64 MiB, which lands on 1 sector per
 * cluster — a 512-byte cluster. So /BIGPAT.BIN (65,536 B) spans 128 clusters
 * and /CMUSL.ELF (30,488 B) spans 60. Every read below therefore crosses many
 * cluster boundaries, and the arm-B offsets sit on them deliberately.
 *
 * Arm A  sequential whole-file scan, 4 KiB at a time: every one of the 65,536
 *        bytes must equal want_at() below. A chain walk that repeats, skips or
 *        transposes a cluster shifts the pattern and is caught at the first
 *        wrong byte, whose absolute offset is printed. Read want_at()'s comment
 *        before changing the pattern — the obvious one makes this arm vacuous.
 * Arm B  short reads straddling a cluster boundary, reached by lseek, at places
 *        in the chain that do not follow each other.
 * Arm C  execve("/CMUSL.ELF"): sys_execve reads the whole 30,488-byte image in
 *        ONE vfs_read and jumps to it. This is the exact ADR-024 case, end to
 *        end. It does not return; PRADYOS_FAT32_MC_OK is printed first, and
 *        the gate's denominator for the marker cmusl prints is stated there.
 *
 * Freestanding (no libc): raw syscalls, no writable globals (DDR-826/user.ld).
 * The 4 KiB read buffer is a stack local and stays inside the 8 eager stack
 * pages of ADR-038 — vmm_user_range_ok validates syscall pointers WITHOUT
 * faulting them in, so a buffer past the eager window would be rejected. That
 * is also why arm A chunks rather than reading 64 KiB in one call. Arm C is where
 * a single large read is exercised.
 *
 * DDR-1236: on the volume of smoke-fat32, which has damaged files in /BAD (made
 * by tools/ci/fat32_bad.py), the arms are K1 to K6 instead; see damaged().
 */

#include "uline.h"          /* DDR-1056: one write per measured line */

#define SYS_EXIT     4
#define SYS_READ     5
#define SYS_WRITE    6
#define SYS_OPEN     7
#define SYS_CLOSE    8
#define SYS_LSEEK   10
#define SYS_EXECVE  14
#define SYS_GETDENTS 66
#define SYS_UNLINK   68
#define SYS_RENAME   95
#define SYS_FSYNC   126

#define O_RDONLY     0x0
#define O_RDWR       0x2
#define O_CREAT      0x40
#define SEEK_SET     0

#define PAT_BYTES    65536L     /* /BIGPAT.BIN — 128 clusters                  */
#define CHUNK        4096L      /* 8 clusters per read; inside the eager stack */

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void wr(const char *s) { nsi(SYS_WRITE, 1, (long)s, slen(s)); }

/* Decimal, into a caller-supplied stack buffer (no writable globals). */
static void wrdec(long v) {
    char b[24];
    int i = (int)sizeof b;
    b[--i] = 0;
    if (v < 0) { wr("-"); v = -v; }
    if (v == 0) b[--i] = '0';
    while (v > 0) { b[--i] = (char)('0' + (v % 10)); v /= 10; }
    wr(&b[i]);
}

/* The byte the pattern generator wrote at absolute file offset `off`:
 *
 *     byte n = (7n + 3 + 31*(n >> 8)) & 0xFF
 *
 * The 7n+3 term is the texture. The 31*(n>>8) term is what makes the file
 * usable as a chain-walk oracle, and it is NOT decoration -- see DDR-973 sec.6.
 * Plain (7n+3)&0xFF has period 256, and this volume's clusters are 512 B, so
 * under that pattern EVERY cluster holds identical bytes and a chain that
 * repeats, skips or transposes a cluster reads back perfectly. A mutant that
 * re-read cluster 64 instead of advancing passed the gate on the first cut of
 * this probe. 31 is invertible mod 256, so 31*k stamps each of the 256 blocks
 * in the 64 KiB file distinctly; stamping per 256-byte block rather than per
 * cluster keeps the oracle independent of the volume's sectors-per-cluster. */
static unsigned char want_at(long off) {
    return (unsigned char)((7 * off + 3 + 31 * (off >> 8)) & 0xFF);
}

__attribute__((noreturn)) static void fail(const char *why, long off) {
    wr("FAT32MC FAIL: ");
    wr(why);
    wr(" off=");
    wrdec(off);
    wr("\n");
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

__attribute__((noreturn)) static void fail_byte(long off, unsigned char got) {
    wr("FAT32MC FAIL: pattern mismatch off=");
    wrdec(off);
    wr(" got=");
    wrdec((long)got);
    wr(" want=");
    wrdec((long)want_at(off));
    wr("\n");
    nsi(SYS_EXIT, 1, 0, 0);
    for (;;) { }
}

/* One boundary-straddling read: seek, read, verify every byte, and hold the
 * gate's own expectation about the length (a read running off EOF must come
 * back short, not wrapped). A failure exits the process outright via
 * fail()/fail_byte(); the fd goes with it. */
static void straddle(long fd, char *buf, long off, long len) {
    long expect = (off + len > PAT_BYTES) ? (PAT_BYTES - off) : len;
    if (nsi(SYS_LSEEK, fd, off, SEEK_SET) != off) fail("lseek", off);
    long n = nsi(SYS_READ, fd, (long)buf, len);
    if (n != expect) fail("straddle read length at", off);
    for (long i = 0; i < n; i++)
        if ((unsigned char)buf[i] != want_at(off + i))
            fail_byte(off + i, (unsigned char)buf[i]);
}

/* One line: up to three numbers, each with its label. */
static void say(const char *arm, const char *l1, long v1, const char *l2, long v2, const char *l3, long v3) {
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_FAT32_"); ul_s(&u, arm);
    ul_s(&u, l1); ul_d(&u, v1);
    if (l2) { ul_s(&u, l2); ul_d(&u, v2); }
    if (l3) { ul_s(&u, l3); ul_d(&u, v3); }
    ul_s(&u, "\n");
    wr(ul_end(&u));
}

/* Page `n` of the open copy of /BIGPAT.BIN: how many bytes are right, or the
 * error. */
static long page_of(long fd, char *buf, long n) {
    for (long i = 0; i < CHUNK; i++) buf[i] = 0;
    nsi(SYS_LSEEK, fd, n * CHUNK, SEEK_SET);
    long r = nsi(SYS_READ, fd, (long)buf, CHUNK), ok = 0;
    for (long i = 0; i < r; i++) ok += (unsigned char)buf[i] == want_at(n * CHUNK + i);
    return r < 0 ? r : ok;
}

/* A new file with `text` in it. */
static void put(const char *path, const char *text) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT, 0);
    nsi(SYS_WRITE, fd, (long)text, slen(text));
    nsi(SYS_CLOSE, fd, 0, 0);
}
static int same(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}
/* 1 if `path` opens and has just `text` in it. */
static int has(const char *path, const char *text, char *buf) {
    long fd = nsi(SYS_OPEN, (long)path, O_RDONLY, 0), n = nsi(SYS_READ, fd, (long)buf, CHUNK - 1);
    nsi(SYS_CLOSE, fd, 0, 0);
    buf[n > 0 ? n : 0] = 0;
    return n > 0 && same(buf, text);
}

/* The directory of K5, and the long name there. The gate looks for the names with
 * mdir afterwards. */
#define DIR   "/BAD/NAMES/"
#define LONG  "Notes of the year 2026, all of them, in the order in which they were written, with a list at the end.txt"

/* DDR-1236, smoke-fat32. */
__attribute__((noreturn)) static void damaged(char *buf) {
    /* K1: /BAD/LOOP is a directory whose only cluster follows itself, and no
     * entry of it is free. FAT32 allows 65,536 entries: number 70,000 is behind
     * every end, so the listing has to notice that there is none. */
    long o = nsi(SYS_OPEN, (long)"/BAD/LOOP/NOTHERE.TXT", O_RDONLY, 0);
    say("K1", " open=", o, " list=", nsi(SYS_GETDENTS, (long)"/BAD/LOOP", 70000, (long)buf), 0, 0);

    /* K2: a file whose first cluster is behind the volume, still on the disk. */
    long fd = nsi(SYS_OPEN, (long)"/BAD/FAR.BIN", O_RDONLY, 0);
    say("K2", " read=", nsi(SYS_READ, fd, (long)buf, CHUNK), 0, 0, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);

    /* K3: one sector in page 5 never reads. */
    fd = nsi(SYS_OPEN, (long)"/BAD/SECTOR.BIN", O_RDONLY, 0);
    long before = page_of(fd, buf, 4), at = page_of(fd, buf, 5);
    say("K3", " before=", before, " at=", at, " after=", page_of(fd, buf, 6));
    nsi(SYS_CLOSE, fd, 0, 0);

    /* K4: every free cluster of the volume holds 0xEE. A gap has to be zeros. */
    long old = 0, right = 0, pos = 0;
    fd = nsi(SYS_OPEN, (long)"/BAD/GAP.BIN", O_RDWR | O_CREAT, 0);
    nsi(SYS_WRITE, fd, (long)"0123456789", 10);
    nsi(SYS_LSEEK, fd, 20000, SEEK_SET);
    nsi(SYS_WRITE, fd, (long)"end", 3);
    long f = nsi(SYS_FSYNC, fd, 0, 0);
    nsi(SYS_LSEEK, fd, 0, SEEK_SET);
    for (long n; (n = nsi(SYS_READ, fd, (long)buf, CHUNK)) > 0; pos += n)
        for (long i = 0; i < n; i++) {
            long p = pos + i;
            if (p >= 10 && p < 20000) old += buf[i] != 0;
            else right += buf[i] == (p < 10 ? '0' + p : "end"[p - 20000]);
        }
    nsi(SYS_CLOSE, fd, 0, 0);
    say("K4", " old=", old, " right=", right, " fsync=", f);

    /* K5: names that begin alike are two files. One of them moves to a name that
     * needs a larger directory. Both are listed, and open by that name in any case
     * and by their 8.3 name. */
    put(DIR "Notes of 2025.txt", "five");
    put(DIR "Notes of 2026.txt", "six");
    nsi(SYS_RENAME, (long)(DIR "Notes of 2026.txt"), (long)(DIR LONG), 0);
    long listed = 0;
    for (long i = 0; nsi(SYS_GETDENTS, (long)"/BAD/NAMES", i, (long)buf) > 0; i++)
        listed += same(buf, "Notes of 2025.txt") + same(buf, LONG);
    say("K5", " listed=", listed,
        " opened=", has("/bad/names/NOTES OF 2025.TXT", "five", buf) + has(DIR "noteso~1.txt", "five", buf) +
                    has(DIR LONG, "six", buf) + has(DIR "NOTESO~3.TXT", "six", buf),
        " old=", nsi(SYS_OPEN, (long)(DIR "Notes of 2026.txt"), O_RDONLY, 0));

    /* K6: a file's name with something behind it is not that file. */
    o = nsi(SYS_OPEN, (long)"/BAD/SECTOR.BINARY", O_RDONLY, 0);
    long u = nsi(SYS_UNLINK, (long)"/BAD/SECTOR.BINARY", 0, 0);
    say("K6", " open=", o, " delete=", u, " still=", nsi(SYS_OPEN, (long)"/BAD/SECTOR.BIN", O_RDONLY, 0) >= 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    const char *pat = "/BIGPAT.BIN";
    char buf[CHUNK];

    long d = nsi(SYS_OPEN, (long)"/BAD/SECTOR.BIN", O_RDONLY, 0);
    if (d >= 0) {
        nsi(SYS_CLOSE, d, 0, 0);
        damaged(buf);
    }

    /* ---- Arm A: sequential whole-file scan ------------------------------ */
    long fd = nsi(SYS_OPEN, (long)pat, O_RDONLY, 0);
    if (fd < 0) fail("open /BIGPAT.BIN", fd);

    long pos = 0;
    while (pos < PAT_BYTES) {
        long want = PAT_BYTES - pos;
        if (want > CHUNK) want = CHUNK;
        long n = nsi(SYS_READ, fd, (long)buf, want);
        if (n != want) { nsi(SYS_CLOSE, fd, 0, 0); fail("short sequential read at", pos); }
        for (long i = 0; i < n; i++)
            if ((unsigned char)buf[i] != want_at(pos + i)) {
                nsi(SYS_CLOSE, fd, 0, 0);
                fail_byte(pos + i, (unsigned char)buf[i]);
            }
        pos += n;
    }
    /* Past EOF the read must be empty, not a wrapped or repeated cluster. */
    if (nsi(SYS_READ, fd, (long)buf, 16) != 0) { nsi(SYS_CLOSE, fd, 0, 0); fail("read past EOF returned data", PAT_BYTES); }

    /* ---- Arm B: boundary straddles --------------------------------------- */
    /* Offsets 511/1023/4095/32767 sit one byte before a cluster edge, so each
     * read spans two clusters; 510 spans one with a byte to spare on each side;
     * 65530 runs off the end and must come back short by exactly 10.
     *
     * Written as six calls, not a table: a `static const` array lands in
     * .lrodata under this build's code model, which user/user.ld does not name
     * (it matches .rodata*) and which therefore only ends up inside the PT_LOAD
     * by lld's orphan placement. Every other probe in user/ avoids that by
     * having no such array, and this one is not the place to start depending on
     * it -- nor to edit a linker script 40+ shipped probes share. */
    straddle(fd, buf,   511,  2);
    straddle(fd, buf,   510,  4);
    straddle(fd, buf,  1023,  3);
    straddle(fd, buf,  4095,  2);
    straddle(fd, buf, 32767,  2);
    straddle(fd, buf, 65530, 16);   /* short by 10 at EOF */

    nsi(SYS_CLOSE, fd, 0, 0);

    { uline u; ul_init(&u);                       /* DDR-1056: ONE write */
      ul_s(&u, "PRADYOS_FAT32_MC_OK bytes="); ul_d(&u, PAT_BYTES);
      ul_s(&u, " clusters=128 straddles=6\n"); wr(ul_end(&u)); }

    /* ---- Arm C: the ADR-024 case itself -------------------------------- */
    /* sys_execve reads all 30,488 bytes of /CMUSL.ELF in one vfs_read and
     * enters it. On success cmusl prints PRADYOS_MUSL_OK and this thread never
     * comes back here; the gate asserts that marker appears TWICE, because the
     * boot already runs one SFS-loaded copy (main.c CMUSL.ELF) — one occurrence
     * means this exec did not happen. */
    nsi(SYS_EXECVE, (long)"/CMUSL.ELF", 0, 0);

    /* Only reached if execve failed. */
    fail("execve /CMUSL.ELF returned", 0);
}
