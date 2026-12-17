/* user/dynshare.c — DDR-1189 Amendment 6 (C1.6 P4), arms H1 to H5.
 *
 * A dynamically linked musl program (PT_INTERP /lib/ld-musl-x86_64.so.1), so
 * the kernel maps libc.so as its interpreter. dyntest runs it through execve
 * and checks it exits 0; the gate greps the PRADYOS_DYN_H lines. Frame
 * identity comes from SWAP_PROBE_SAMEFRAME (op 14 of SYS_SWAP_PROBE), which
 * exists only on a boot that selected the dynlink probe. File and memory calls
 * are raw NSI calls: the shared libc maps only the calls its ld.so makes.
 * QEMU only, not verified on real hardware. */
#include <stdint.h>
#include <sys/auxv.h>

#define SYS_WRITE       6
#define SYS_OPEN        7
#define SYS_CLOSE       8
#define SYS_FSTAT       9
#define SYS_MMAP       12
#define SYS_MUNMAP     13
#define SYS_UNLINK     68
#define SYS_RENAME     95
#define SYS_MPROTECT   97
#define SYS_SWAP_PROBE 125
#define OP_SAMEFRAME   14

#define O_RDONLY 0x0
#define O_RDWR   0x2
#define O_CREAT  0x40
#define O_TRUNC  0x200
#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4
#define MAP_PRIVATE 2
#define PG 4096L

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

static void wr(const char *s) {
    long n = 0;
    while (s[n])
        n++;
    nsi(SYS_WRITE, 1, (long)s, n);
}

static void kv(const char *key, long v) {
    char d[24];
    int i = 23;
    int neg = v < 0;
    unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    d[i] = 0;
    do {
        d[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg)
        d[--i] = '-';
    wr(" ");
    wr(key);
    wr("=");
    wr(d + i);
}

static void kvs(const char *key, const char *v) {
    wr(" ");
    wr(key);
    wr("=");
    wr(v);
}

static long same(const void *a, const void *b) {
    return nsi(SYS_SWAP_PROBE, OP_SAMEFRAME, (long)a, (long)b);
}

static const uint8_t *map_ro(long fd, long len, long prot, long off) {
    long r = nsi6(SYS_MMAP, 0, len, prot, MAP_PRIVATE, fd, off);
    return r < 0 && r > -4096 ? 0 : (const uint8_t *)r;
}

static long fsize(long fd, uint64_t *ino) {
    uint64_t st[18];                               /* Linux struct stat, 144 B */
    if (nsi(SYS_FSTAT, fd, (long)st, 0) != 0)
        return -1;
    if (ino)
        *ino = st[1];                              /* st_ino */
    return (long)st[6];                            /* st_size */
}

/* Create `path` holding `len` bytes of `c`; 0 or -1. */
static int make_file(const char *path, char c, long len) {
    static char buf[PG];
    for (long i = 0; i < PG; i++)
        buf[i] = c;
    long fd = nsi(SYS_OPEN, (long)path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    for (long o = 0; o < len; o += PG)
        if (nsi(SYS_WRITE, fd, (long)buf, PG) != PG) {
            nsi(SYS_CLOSE, fd, 0, 0);
            return -1;
        }
    nsi(SYS_CLOSE, fd, 0, 0);
    return 0;
}

static void h123(void) {
    static const char lib[] = "/LIB/ld-musl-x86_64.so.1";
    long fd = nsi(SYS_OPEN, (long)lib, O_RDONLY, 0);
    long size = fd >= 0 ? fsize(fd, 0) : -1;
    long np = size > 0 ? (size + PG - 1) / PG : 0;
    const uint8_t *m1 = np ? map_ro(fd, np * PG, PROT_READ | PROT_EXEC, 0) : 0;
    const uint8_t *m2 = np ? map_ro(fd, np * PG, PROT_READ | PROT_EXEC, 0) : 0;
    long shared = 0;
    for (long i = 0; m1 && m2 && i < np; i++)
        shared += same(m1 + i * PG, m2 + i * PG) == 1;
    wr("PRADYOS_DYN_H1");
    kv("shared", shared);
    kv("of", np);
    wr("\n");

    /* H2: the interpreter page at AT_BASE is file page 0 (first PT_LOAD at
     * offset 0), the same frame as the mapping's page 0. */
    unsigned long base = getauxval(AT_BASE);
    wr("PRADYOS_DYN_H2");
    kv("same", m1 && base ? same((const void *)base, m1) : -99);
    wr("\n");

    /* H3: write access copies a shared page; the other mapping keeps its bytes. */
    uint8_t *m3 = (uint8_t *)(m1 ? map_ro(fd, PG, PROT_READ, PG) : 0);
    long before = m3 ? same(m3, m1 + PG) : -99;
    long mp = m3 ? nsi(SYS_MPROTECT, (long)m3, PG, PROT_READ | PROT_WRITE) : -99;
    long after = m3 ? same(m3, m1 + PG) : -99;
    int other = 0;
    if (m3 && mp == 0) {
        uint8_t v = m1[PG];
        m3[0] = (uint8_t)(v ^ 0xFF);
        other = m1[PG] == v && m3[0] == (uint8_t)(v ^ 0xFF);
    }
    wr("PRADYOS_DYN_H3");
    kv("before", before);
    kv("after", after);
    kvs("other", other ? "ok" : "bad");
    kv("mp", mp);
    wr("\n");
    if (fd >= 0)
        nsi(SYS_CLOSE, fd, 0, 0);
}

/* H4: write(2) drops the file's entry (D9d). */
static void h4(void) {
    static const char p[] = "/H4.BIN";
    static char b[PG];
    long ok = make_file(p, 'A', 2 * PG) == 0;
    long r = ok ? nsi(SYS_OPEN, (long)p, O_RDONLY, 0) : -1;
    const uint8_t *a = r >= 0 ? map_ro(r, 2 * PG, PROT_READ, 0) : 0;
    const uint8_t *b2 = r >= 0 ? map_ro(r, 2 * PG, PROT_READ, 0) : 0;
    long before = a && b2 ? same(a, b2) : -99;
    for (long i = 0; i < PG; i++)
        b[i] = 'B';
    long w = nsi(SYS_OPEN, (long)p, O_RDWR, 0);
    long wn = w >= 0 ? nsi(SYS_WRITE, w, (long)b, PG) : -1;
    if (w >= 0)
        nsi(SYS_CLOSE, w, 0, 0);
    const uint8_t *c = r >= 0 && wn == PG ? map_ro(r, 2 * PG, PROT_READ, 0) : 0;
    wr("PRADYOS_DYN_H4");
    kv("before", before);
    kvs("new", c && c[0] == 'B' && c[PG] == 'A' ? "ok" : "bad");
    kvs("old", a && a[0] == 'A' ? "ok" : "bad");
    kv("after", a && c ? same(a, c) : -99);
    wr("\n");
    if (r >= 0)
        nsi(SYS_CLOSE, r, 0, 0);
}

/* H5: a rename onto a cached file drops the mount's entries (D9e). The old
 * file is removed first so the new one takes the directory's first free slot,
 * which fat32_rename hands back to the renamed file. */
static void h5(void) {
    static const char p[] = "/H5.BIN";
    static const char q[] = "/H5N.BIN";
    nsi(SYS_UNLINK, (long)p, 0, 0);
    nsi(SYS_UNLINK, (long)q, 0, 0);
    uint64_t ino0 = 0, ino1 = 1;
    long before = -99;
    if (make_file(p, 'C', PG) == 0) {
        long r = nsi(SYS_OPEN, (long)p, O_RDONLY, 0);
        if (r >= 0) {
            fsize(r, &ino0);
            const uint8_t *x = map_ro(r, PG, PROT_READ, 0);
            const uint8_t *y = map_ro(r, PG, PROT_READ, 0);
            before = x && y ? same(x, y) : -99;
            if (x)
                nsi(SYS_MUNMAP, (long)x, PG, 0);
            if (y)
                nsi(SYS_MUNMAP, (long)y, PG, 0);
            nsi(SYS_CLOSE, r, 0, 0);
        }
    }
    long rn = make_file(q, 'D', PG) == 0 ? nsi(SYS_RENAME, (long)q, (long)p, 0) : -99;
    const uint8_t *z = 0;
    long r2 = rn == 0 ? nsi(SYS_OPEN, (long)p, O_RDONLY, 0) : -1;
    if (r2 >= 0) {
        fsize(r2, &ino1);
        z = map_ro(r2, PG, PROT_READ, 0);
    }
    wr("PRADYOS_DYN_H5");
    kv("before", before);
    kvs("id", ino0 == ino1 ? "same" : "differs");
    kvs("new", z && z[0] == 'D' ? "ok" : "bad");
    kv("rn", rn);
    wr("\n");
    if (r2 >= 0)
        nsi(SYS_CLOSE, r2, 0, 0);
}

int main(void) {
    h123();
    h4();
    h5();
    return 0;
}
