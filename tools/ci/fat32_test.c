/* tools/ci/fat32_test.c: DDR-1236 P1, the FAT32 driver on the build host.
 *
 * Compiles the kernel's own kernel/fs/fat32/fat32.c against a disk in memory.
 * The disk counts every access, refuses one outside itself and can fail the
 * k-th. After each operation a checker, which shares no code with the driver,
 * reads the volume and says whether its files are still whole.
 *
 * Every arm prints one line, with the first case that went wrong; -v prints all
 * of them. With a directory, F13 leaves its volumes there for fsck.fat. Exit 1 if
 * an arm failed.
 */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "blk.h"
#include "vfs.h"
void fat32_register(void);

/* ---- what the driver takes from the kernel ------------------------------- */

static const struct vfs_fs_ops *F;
void vfs_register(const struct vfs_fs_ops *ops) { F = ops; }
uint64_t pmm_alloc_pages(unsigned order) {
    void *p = aligned_alloc(4096, (size_t)4096 << order);
    memset(p, 0xA5, (size_t)4096 << order);
    return (uint64_t)(uintptr_t)p;
}
uint64_t pmm_alloc_page(void) { return pmm_alloc_pages(0); }
void pmm_free_page(uint64_t p) { free((void *)(uintptr_t)p); }
void pmm_free_pages(uint64_t p, unsigned order) { (void)order; free((void *)(uintptr_t)p); }
void *kmalloc(size_t n) { void *p = malloc(n); memset(p, 0xA5, n); return p; }
void kfree(void *p) { free(p); }
uint32_t rtc_fat_datetime(void) { return 0; }
static int said;                           /* messages from the driver          */
void kputs(const char *s) { (void)s; said++; }

/* ---- the disk ------------------------------------------------------------- */

#define DISK 40000u
static uint8_t disk[DISK * 512];
static long io, reads, writes, outside, limit;
static long fail_from, fail_to;            /* accesses fail_from..fail_to fail   */
static long done_to;                       /* writes that fail are done up to here   */
static uint64_t lose_from;                 /* writes from this sector on are lost, 0: none */
static uint64_t bad_lba;                   /* this sector never reads, 0: none   */
static jmp_buf stop;

static int access_ok(struct blk_device *bd, uint64_t lba, uint32_t n) {
    if (++io > limit) longjmp(stop, 1);
    if (n && lba < bd->capacity_sectors && n <= bd->capacity_sectors - lba) return 1;
    outside++;
    return 0;
}
static int d_read(struct blk_device *bd, uint64_t lba, void *b, uint32_t n) {
    reads++;
    if (!access_ok(bd, lba, n)) return -22;
    if ((io >= fail_from && io <= fail_to) || (bad_lba && bad_lba >= lba && bad_lba < lba + n)) {
        memset(b, 0x5A, 512);              /* a failed read may leave anything   */
        return -5;
    }
    memcpy(b, disk + lba * 512, (size_t)n * 512);
    return 0;
}
static int d_write(struct blk_device *bd, uint64_t lba, const void *b, uint32_t n) {
    writes++;
    if (!access_ok(bd, lba, n)) return -22;
    if (lose_from && lba >= lose_from) return 0;
    int bad = io >= fail_from && io <= fail_to;
    if (!bad || io <= done_to) memcpy(disk + lba * 512, b, (size_t)n * 512);
    return bad ? -5 : 0;
}
static struct blk_device dev = { .name = "mem", .read = d_read, .write = d_write };

static void calm(void) {                   /* no failures, counters at 0         */
    io = reads = writes = outside = 0;
    fail_from = fail_to = done_to = -1; bad_lba = lose_from = 0;
    limit = 100000;
}

/* ---- a volume: 32 reserved sectors, two FATs, cluster 2 the root directory -- */

static uint32_t spc, csize, fatsz, data, nclus, sect;
#define EOC 0x0FFFFFFFu

static uint32_t g16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | g16(p + 2) << 16; }
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }
static uint8_t *fatp(int copy, uint32_t c) { return disk + (32 + (uint32_t)copy * fatsz) * 512 + c * 4; }
static uint32_t fat(uint32_t c) { return g32(fatp(0, c)) & 0x0FFFFFFFu; }
static void setfat(uint32_t c, uint32_t v) { p32(fatp(0, c), v); p32(fatp(1, c), v); }
static uint8_t *clus(uint32_t c) { return disk + (data + (uint64_t)(c - 2) * spc) * 512; }

static void format(uint32_t s, uint32_t sectors) {
    memset(disk, 'S', sizeof disk);        /* what earlier files left behind     */
    spc = s; csize = s * 512; sect = sectors;
    fatsz = (sectors / s + 2 + 127) / 128;
    data = 32 + 2 * fatsz;
    nclus = (sectors - data) / s + 2;
    memset(disk, 0, (size_t)data * 512);
    dev.capacity_sectors = sectors;
    uint8_t *b = disk;
    b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90;
    p16(b + 11, 512); b[13] = (uint8_t)s; p16(b + 14, 32); b[16] = 2; b[21] = 0xF8;
    p32(b + 32, sectors); p32(b + 36, fatsz); p32(b + 44, 2); p16(b + 48, 1); p16(b + 510, 0xAA55);
    p16(b + 50, 6); b[66] = 0x29; memcpy(b + 71, "NO NAME    FAT32   ", 19);
    uint8_t *i = disk + 512;
    p32(i, 0x41615252); p32(i + 484, 0x61417272); p32(i + 488, 0xFFFFFFFF); p32(i + 492, 2); p16(i + 510, 0xAA55);
    memcpy(disk + 6 * 512, disk, 1024);
    setfat(0, 0x0FFFFFF8); setfat(1, EOC); setfat(2, EOC);
    memset(clus(2), 0, csize);
}

/* Entry n of the directory in cluster `d`. */
static void entry(uint32_t d, uint32_t n, const char *name, int attr, uint32_t first, uint32_t size) {
    uint8_t *e = clus(d) + n * 32;
    memset(e, 0, 32);
    memcpy(e, name, 11);
    e[11] = (uint8_t)attr;
    p16(e + 20, first >> 16); p16(e + 26, first); p32(e + 28, size);
}

/* What byte `i` of file number `id` is. */
static uint8_t pat(uint32_t id, uint64_t i) { return (uint8_t)(i * 7 + (i >> 8) * 31 + id * 53 + 1); }

/* n clusters from `c` on, `step` apart, holding file `id`. */
static void chain(uint32_t id, uint32_t c, uint32_t n, uint32_t step) {
    for (uint32_t i = 0; i < n; i++) {
        uint32_t at = c + i * step;
        for (uint32_t k = 0; k < csize; k++) clus(at)[k] = pat(id, (uint64_t)i * csize + k);
        setfat(at, i + 1 < n ? at + step : EOC);
    }
}

/* The driver's operations. One that makes more than `limit` accesses is stopped. */
#define ENDLESS (-999)
#define OP(name, args, call) static int name args { if (setjmp(stop)) return ENDLESS; return F->call; }
OP(x_mount,   (void **c), mount(&dev, c))
OP(x_open,    (void *c, const char *p, struct vfs_file *f), open(c, p, f))
OP(x_create,  (void *c, const char *p, struct vfs_file *f), create(c, p, f))
OP(x_read,    (void *c, struct vfs_file *f, uint64_t at, void *b, uint32_t n), read(c, f, at, b, n))
OP(x_write,   (void *c, struct vfs_file *f, uint64_t at, const void *b, uint32_t n), write(c, f, at, b, n))
OP(x_unlink,  (void *c, const char *p), unlink(c, p, 0))
OP(x_noname,  (void *c, const char *p), unlink(c, p, 1))
OP(x_empty,   (void *c, struct vfs_file *f), truncate(c, f, 0))
OP(x_rename,  (void *c, const char *a, const char *b), rename(c, a, b, 0))
OP(x_readdir, (void *c, const char *p, int i, char *n, uint32_t *z), readdir(c, p, i, n, z))
static void *mount(void) {
    void *c = 0;
    return x_mount(&c) == 0 ? c : 0;
}
static struct vfs_file fresh(void) { struct vfs_file f; memset(&f, 0, sizeof f); return f; }

/* ---- the checker ---------------------------------------------------------- */

struct raw { int there; uint32_t first, size; uint8_t e[32]; };
struct rep { long onfree, shared, brokn, lost, copies, freec; };

/* The entry `name` (11 bytes) in the directory that starts at `d`. */
static struct raw look(uint32_t d, const char *name) {
    struct raw r = { 0, 0, 0, { 0 } };
    for (uint32_t n = 0; d >= 2 && d < nclus && n < nclus; n++, d = fat(d))
        for (uint32_t k = 0; k < csize / 32; k++) {
            const uint8_t *e = clus(d) + k * 32;
            if (e[0] == 0) return r;
            if (e[0] == 0xE5 || (e[11] & 0x08) || memcmp(e, name, 11)) continue;
            r.there = 1; r.first = g16(e + 20) << 16 | g16(e + 26); r.size = g32(e + 28);
            memcpy(r.e, e, 32);
            return r;
        }
    return r;
}

/* Bytes of the entry's file that are not `want(i)`, or -1: its chain ends early. */
static long differ(struct raw r, uint8_t (*want)(uint64_t i)) {
    long d = 0;
    uint32_t c = r.first;
    for (uint64_t i = 0; i < r.size; i++) {
        if (i && i % csize == 0) c = fat(c);
        if (c < 2 || c >= nclus) return -1;
        d += clus(c)[i % csize] != want(i);
    }
    return d;
}

static uint16_t owner[DISK];
static void own(struct rep *p, uint16_t id, uint32_t c, uint32_t need) {
    uint32_t n = 0;
    for (; c >= 2 && c < nclus && n < nclus; n++, c = fat(c)) {
        if (fat(c) == 0) p->onfree++;      /* a name on a free cluster           */
        if (owner[c]) p->shared++;         /* one cluster, two owners            */
        owner[c] = id;
    }
    if (n < need || (c < 0x0FFFFFF8u && c)) p->brokn++;
}
static void walk(struct rep *p, uint32_t d, uint16_t *id) {
    own(p, ++*id, d, 1);
    for (uint32_t n = 0; d >= 2 && d < nclus && n < nclus; n++, d = fat(d))
        for (uint32_t k = 0; k < csize / 32; k++) {
            const uint8_t *e = clus(d) + k * 32;
            if (e[0] == 0) return;
            if (e[0] == 0xE5 || (e[11] & 0x08) || e[0] == '.') continue;
            uint32_t first = g16(e + 20) << 16 | g16(e + 26);
            if (e[11] & 0x10) walk(p, first, id);
            else if (first || g32(e + 28)) own(p, ++*id, first, (g32(e + 28) + csize - 1) / csize);
        }
}
static struct rep check(void) {
    struct rep p = { 0, 0, 0, 0, 0, 0 };
    uint16_t id = 0;
    memset(owner, 0, sizeof owner);
    walk(&p, 2, &id);
    for (uint32_t c = 2; c < nclus; c++) {
        p.freec += fat(c) == 0;
        p.lost += fat(c) != 0 && !owner[c];
        p.copies += g32(fatp(0, c)) != g32(fatp(1, c));
    }
    return p;
}

/* ---- the result lines ------------------------------------------------------ */

static int failed, loud;
static char first_bad[160];
static void say(int ok, const char *arm, const char *text) {
    printf("[fat32] %s %s %s%s%s\n", ok ? "ok  " : "FAIL", arm, text, first_bad[0] ? "  first: " : "", first_bad);
    if (!ok) failed = 1;
    first_bad[0] = 0;
}
#define SAY(ok, arm, ...) do { char t_[240]; snprintf(t_, sizeof t_, __VA_ARGS__); say((ok), (arm), t_); } while (0)
#define NOTE(...) do { if (loud) { printf("        "); printf(__VA_ARGS__); puts(""); } \
                       if (!first_bad[0]) snprintf(first_bad, sizeof first_bad, __VA_ARGS__); } while (0)

static uint8_t buf[1 << 20];

/* ---- F1: a read gives the right bytes or an error -------------------------- */

static void f1(void) {
    long cases = 0, wrong = 0, part = 0, errs = 0;
    for (uint32_t s = 1; s <= 8; s *= 8)
        for (int step = 1; step <= 7; step += 6)
            for (long k = 1; ; k++) {
                calm(); format(s, 4000);
                chain(1, 5, 6, (uint32_t)step);
                uint32_t size = 5 * csize + 77;
                entry(2, 0, "GOOD    BIN", 0x20, 5, size);
                void *c = mount();
                struct vfs_file f = fresh();
                x_open(c, "/GOOD.BIN", &f);
                io = 0; fail_from = fail_to = k;
                int r = x_read(c, &f, 0, buf, size + 100);
                long used = io;
                fail_from = -1;
                F->umount(c);
                if (used < k) {            /* that access was never made: done   */
                    if (r != (int)size) { wrong++; NOTE("no failure, r=%d", r); }
                    break;
                }
                cases++;
                long d = 0;
                for (int i = 0; i < r; i++) d += buf[i] != pat(1, (uint64_t)i);
                if (r == ENDLESS) { wrong++; NOTE("spc=%u step=%d k=%ld: endless", s, step, k); }
                else if (r < 0) errs++;
                else if (d) { wrong++; NOTE("spc=%u step=%d k=%ld r=%d", s, step, k, r); }
                else if (r != (int)size) { part++; NOTE("spc=%u step=%d k=%ld r=%d", s, step, k, r); }
            }
    /* A sector that never reads, next to the one that is needed: in the FAT, and in
     * the directory. */
    long next = 0;
    for (int w = 0; w < 2; w++) {
        calm(); format(8, 30000);
        chain(1, 5, 6, 7);
        entry(2, 0, "GOOD    BIN", 0x20, 5, 5 * csize + 77);
        void *c = mount();                 /* the count reads the whole FAT      */
        bad_lba = w ? data + 3 : 32 + 5;
        struct vfs_file f = fresh();
        int o = x_open(c, "/GOOD.BIN", &f), r = x_read(c, &f, 0, buf, 5 * csize + 77);
        if (o || r != (int)(5 * csize + 77)) { next++; NOTE("a bad neighbour, %s: open=%d r=%d", w ? "directory" : "FAT", o, r); }
        F->umount(c);
    }
    SAY(cases > 20 && !wrong && !part && !next, "F1",
        "a file is read, one disk access fails: cases=%ld errors=%ld wrong=%ld cut=%ld bad neighbours that hurt=%ld",
        cases, errs, wrong, part, next);
}

/* ---- F2 to F4, and F14: every operation, every access that can fail --------- */

static uint32_t FSIZE, OSIZE;              /* FILE.BIN and OTHER.BIN             */
static uint8_t w_file(uint64_t i)  { return pat(1, i); }
static uint8_t w_other(uint64_t i) { return pat(2, i); }
static uint8_t w_keep(uint64_t i)  { return pat(3, i); }
static uint8_t w_fill(uint64_t i)  { return pat(4, i); }
static uint8_t w_new(uint64_t i)   { return pat(9, i); }

static uint32_t w_at, w_len;               /* where the operation wrote          */
static uint8_t w_after(uint64_t i) {       /* FILE.BIN after a write             */
    if (i >= w_at && i < (uint64_t)w_at + w_len) return pat(9, i - w_at);
    return i < FSIZE ? pat(1, i) : 0;
}

/* FILE.BIN (2 1/2 clusters, scattered), OTHER.BIN (2), /SUB/KEEP.BIN, and
 * FILLER.BIN in nearly every other cluster, so that an entry written in the
 * wrong place is somebody's. The root directory is full if a cluster is one
 * sector. */
static uint32_t SUB;
static void scene(uint32_t s) {
    calm(); format(s, s == 1 ? 1200 : 2400);
    FSIZE = 2 * csize + csize / 2; OSIZE = 2 * csize;
    chain(1, 4, 3, 5);                     /* 4 9 14                             */
    chain(2, 5, 2, 5);                     /* 5 10                               */
    SUB = 6;
    setfat(SUB, EOC); memset(clus(SUB), 0, csize);
    chain(3, 7, 3, 5);                     /* 7 12 17                            */
    entry(2, 0, "FILE    BIN", 0x20, 4, FSIZE);
    entry(2, 1, "OTHER   BIN", 0x20, 5, OSIZE);
    entry(2, 2, "SUB        ", 0x10, SUB, 0);
    entry(SUB, 0, ".          ", 0x10, SUB, 0);
    entry(SUB, 1, "..         ", 0x10, 0, 0);
    entry(SUB, 2, "KEEP    BIN", 0x20, 7, 3 * csize);
    uint32_t prev = 0, head = 0, n = 0;
    for (uint32_t c = 20; c < nclus; c++) {
        if (c % 11 == 0) continue;         /* free                               */
        for (uint32_t k = 0; k < csize; k++) clus(c)[k] = pat(4, (uint64_t)n * csize + k);
        if (prev) setfat(prev, c); else head = c;
        setfat(c, EOC);
        prev = c; n++;
    }
    entry(2, 3, "FILLER  BIN", 0x20, head, n * csize);
    for (uint32_t k = 4; s == 1 && k < 16; k++) {
        char nm[12];
        snprintf(nm, sizeof nm, "EMPTY%02u BIN", k);
        entry(2, k, nm, 0x20, 0, 0);
    }
}

static int whole(const char *name, uint32_t size, uint8_t (*want)(uint64_t)) {
    struct raw r = look(2, name);
    return r.there && r.size == size && differ(r, want) == 0;
}
static int gone(const char *name) { return !look(2, name).there; }

static int put(void *c, const char *path, int make, uint64_t at, uint32_t len) {
    struct vfs_file f = fresh();
    int r = make ? x_create(c, path, &f) : x_open(c, path, &f);
    if (r) return r;
    for (uint32_t i = 0; i < len; i++) buf[i] = pat(9, i);
    r = x_write(c, &f, at, buf, len);
    return r < 0 ? r : r == (int)len ? 0 : -1000;
}

static int o_create(void *c) { struct vfs_file f = fresh(); return x_create(c, "/NEW.BIN", &f); }
static int d_create(void) { struct raw r = look(2, "NEW     BIN"); return r.there && !r.size && !r.first; }
static int u_create(void) { return gone("NEW     BIN"); }

static int o_first(void *c) { return put(c, "/NEW.BIN", 1, 0, 3 * csize + 99); }
static int d_first(void) { return whole("NEW     BIN", 3 * csize + 99, w_new); }
static int u_first(void) { return u_create() || d_create(); }

/* Twenty clusters: their entries are in two sectors of the FAT. */
static int o_long(void *c) { return put(c, "/NEW.BIN", 1, 0, 19 * csize + 99); }
static int d_long(void) { return whole("NEW     BIN", 19 * csize + 99, w_new); }

static int o_write(void *c) { return put(c, "/FILE.BIN", 0, w_at, w_len); }
static int d_write_(void) { return whole("FILE    BIN", w_at + w_len > FSIZE ? w_at + w_len : FSIZE, w_after); }
static int o_append(void *c) { w_at = FSIZE; w_len = 2 * csize; return o_write(c); }
static int o_past(void *c) { w_at = FSIZE + csize + 700; w_len = 300; return o_write(c); }
static int o_over(void *c) { w_at = 100; w_len = csize + 200; return o_write(c); }
static int u_file(void) { return whole("FILE    BIN", FSIZE, w_file); }
static int u_over(void) {                  /* an overwrite may stop half way     */
    struct raw r = look(2, "FILE    BIN");
    if (!r.there || r.size != FSIZE) return 0;
    uint32_t c = r.first;
    for (uint32_t i = 0; i < r.size; i++) {
        if (i && i % csize == 0) c = fat(c);
        uint8_t v = clus(c)[i % csize];
        if (v != w_file(i) && v != w_after(i)) return 0;
    }
    return 1;
}

static int o_unlink(void *c) { return x_unlink(c, "/FILE.BIN"); }
static int d_unlink(void) { return gone("FILE    BIN"); }

static int o_trunc(void *c) {
    struct vfs_file f = fresh();
    int r = x_open(c, "/FILE.BIN", &f);
    return r ? r : x_empty(c, &f);
}
static int d_trunc(void) { struct raw r = look(2, "FILE    BIN"); return r.there && !r.size && !r.first; }

static int o_move(void *c) { return x_rename(c, "/FILE.BIN", "/SUB/MOVED.BIN"); }
static int d_move(void) {
    struct raw r = look(SUB, "MOVED   BIN");
    return gone("FILE    BIN") && r.there && r.size == FSIZE && differ(r, w_file) == 0;
}
static int u_move(void) { return u_file() && !look(SUB, "MOVED   BIN").there; }

static int o_repl(void *c) { return x_rename(c, "/FILE.BIN", "/OTHER.BIN"); }
static int d_repl(void) { return gone("FILE    BIN") && whole("OTHER   BIN", FSIZE, w_file); }
static int u_repl(void) { return u_file() && whole("OTHER   BIN", OSIZE, w_other); }

static const struct op {
    const char *name;
    int (*run)(void *c);                   /* 0: reported as done                */
    int (*done)(void);                     /* the disk shows the new state       */
    int (*undone)(void);                   /* or the old one, or one between     */
    int other;                             /* OTHER.BIN takes part               */
} OPS[] = {
    { "create", o_create, d_create, u_create, 0 }, { "first write", o_first, d_first, u_first, 0 },
    { "long write", o_long, d_long, u_first, 0 }, { "append", o_append, d_write_, u_file, 0 }, { "write past the end", o_past, d_write_, u_file, 0 },
    { "overwrite", o_over, d_write_, u_over, 0 }, { "delete", o_unlink, d_unlink, u_file, 0 },
    { "empty", o_trunc, d_trunc, u_file, 0 }, { "move", o_move, d_move, u_move, 0 },
    { "replace", o_repl, d_repl, u_repl, 1 },
};
#define NOPS (sizeof OPS / sizeof *OPS)

/* The files no operation touches. */
static int others_whole(const struct op *o) {
    struct raw k = look(SUB, "KEEP    BIN"), f = look(2, "FILLER  BIN");
    return k.there && k.size == 3 * csize && differ(k, w_keep) == 0 && f.there && differ(f, w_fill) == 0 &&
           (o->other || whole("OTHER   BIN", OSIZE, w_other));
}

/* An operation that has worked may still lose the clusters of the file that it
 * removed, if the driver says so.
 * mode 0: the access fails. 1: a write fails although it was done. 2: the disk
 * is gone from there on. 3: two accesses fail, and the first was done. In the last
 * two, a move can leave two names for one file, as after a power cut, but nothing
 * may point at a free cluster. */
static void one_fails(const char *arm, int mode, const char *what) {
    long cases = 0, silent = 0, hurt = 0, count = 0, between = 0, lose = 0;
    for (uint32_t s = 1; s <= 4; s *= 4)
        for (size_t o = 0; o < NOPS; o++)
            for (long k = 1; ; k++) {
                scene(s);
                void *c = mount();
                said = 0;
                io = 0; fail_from = k; fail_to = mode == 2 ? 1L << 40 : k + (mode == 3);
                done_to = mode & 1 ? k : -1;
                int r = OPS[o].run(c);
                long used = io;
                if (r == ENDLESS) {
                    hurt++;
                    NOTE("%s spc=%u k=%ld: endless", OPS[o].name, s, k);
                    if (k > used) break;
                    continue;
                }
                calm();
                struct rep p = check();
                int done = OPS[o].done(), old = OPS[o].undone(), rest = others_whole(&OPS[o]);
                int dup = mode >= 2 && (OPS[o].run == o_move || OPS[o].run == o_repl);
                if (used >= k) cases++;
                if (r == 0 && (!done || ((p.lost || p.copies) && !said))) {
                    silent++;
                    NOTE("%s spc=%u k=%ld: reported as done, done=%d lost=%ld copies=%ld", OPS[o].name, s, k, done, p.lost, p.copies);
                }
                if (!rest || p.onfree || p.brokn || (p.shared && !dup)) {
                    hurt++;
                    NOTE("%s spc=%u k=%ld r=%d: rest=%d onfree=%ld broken=%ld shared=%ld", OPS[o].name, s, k, r, rest, p.onfree, p.brokn, p.shared);
                }
                if (r != 0 && mode < 2 && (p.lost || p.copies)) {
                    lose++;
                    NOTE("%s spc=%u k=%ld r=%d: lost=%ld copies=%ld", OPS[o].name, s, k, r, p.lost, p.copies);
                }
                if (r != 0 && !done && !old && !dup) {
                    between++;
                    NOTE("%s spc=%u k=%ld r=%d: neither the old state nor the new", OPS[o].name, s, k, r);
                }
                long fr = F->free_units(c);
                if (fr > p.freec || (used < k && fr != p.freec)) {
                    count++;
                    NOTE("%s spc=%u k=%ld: the driver counts %ld free clusters, there are %ld", OPS[o].name, s, k, fr, p.freec);
                }
                /* the driver goes on: the next operation must be right */
                if (mode != 2 && !p.onfree && !p.shared && rest) {
                    int z = put(c, "/SUB/NEXT.BIN", 1, 0, 2 * csize + 5);
                    struct raw n = look(SUB, "NEXT    BIN");
                    struct rep q = check();
                    if (z || !n.there || differ(n, w_new) || q.onfree || q.shared || q.brokn || !others_whole(&OPS[o])) {
                        hurt++;
                        NOTE("%s spc=%u k=%ld: the operation after it, z=%d", OPS[o].name, s, k, z);
                    }
                }
                F->umount(c);
                if (used < k) break;
            }
    SAY(cases > 100 && !silent && !hurt && !between && !count && !lose, arm,
        "%s: cases=%ld silent=%ld hurt=%ld between=%ld count=%ld space lost=%ld", what, cases, silent, hurt, between, count, lose);
}

/* ---- F5: damaged volumes --------------------------------------------------- */

static void f5(void) {
    struct vfs_file f = fresh();
    char name[256];
    uint32_t size;
    int r[8], q[3], z[4];
    long far = 0;
#define TRY(to, x) do { io = 0; (to) = (x); far += outside; outside = 0; } while (0)
    calm(); format(1, 39000);              /* a directory that loops             */
    limit = 10000;
    for (uint32_t i = 0; i < 16; i++) entry(2, i, "FILE    BIN", 0x20, 0, 0);
    setfat(2, 2);
    void *c = mount();
    TRY(r[0], x_open(c, "/NOTHERE", &f));
    TRY(r[1], x_readdir(c, "/", 1 << 20, name, &size));
    TRY(r[2], x_create(c, "/NEW.BIN", &f));

    calm(); format(8, 4000);               /* numbers outside the volume         */
    chain(1, 10, 3, 1); setfat(11, 0x00FFFFF0);
    chain(2, 20, 3, 1); setfat(21, 0);
    entry(2, 0, "FAR     BIN", 0x20, 0x01000000, 4096);
    entry(2, 1, "FARLINK BIN", 0x20, 10, 3 * 4096);
    entry(2, 2, "HOLE    BIN", 0x20, 20, 3 * 4096);
    entry(2, 3, "FARDIR     ", 0x10, 0x00800000, 0);
    entry(2, 4, "SHORT   BIN", 0x20, 30, 3 * 4096);
    chain(3, 30, 2, 1);
    entry(2, 5, "CIRCLE  BIN", 0x20, 40, 0x10000000);
    chain(4, 40, 3, 1); setfat(42, 40);
    c = mount();
    f = fresh(); x_open(c, "/FAR.BIN", &f);
    TRY(r[3], x_read(c, &f, 0, buf, 4096));
    f = fresh(); x_open(c, "/FARLINK.BIN", &f);
    TRY(r[4], x_read(c, &f, 8192, buf, 4096));
    f = fresh(); x_open(c, "/HOLE.BIN", &f);
    TRY(r[5], x_read(c, &f, 8192, buf, 4096));
    f = fresh(); x_open(c, "/SHORT.BIN", &f);
    TRY(r[6], x_read(c, &f, 8192, buf, 4096));
    TRY(r[7], x_open(c, "/FARDIR/X", &f));
    int ok = r[0] < 0 && r[0] != ENDLESS && r[1] == -5 && r[2] == -5 && r[3] == -5 && r[4] == -5 &&
             r[5] == -5 && r[6] == -5 && r[7] < 0 && r[7] != ENDLESS;
    struct rep a = check();
    TRY(q[0], x_unlink(c, "/FAR.BIN"));
    TRY(q[1], x_unlink(c, "/FARLINK.BIN"));
    TRY(q[2], x_unlink(c, "/HOLE.BIN"));
    long fr = F->free_units(c), real = check().freec;
    ok = ok && !q[0] && !q[1] && !q[2] && fr == real && real == a.freec + 3;
    f = fresh(); x_open(c, "/SHORT.BIN", &f);
    TRY(z[0], x_write(c, &f, 3 * 4096, "x", 1));
    f = fresh(); x_open(c, "/CIRCLE.BIN", &f);
    TRY(z[1], x_read(c, &f, 0x8000000, buf, 4096));
    long b4 = F->free_units(c);
    TRY(z[2], x_unlink(c, "/CIRCLE.BIN"));
    z[3] = (int)(F->free_units(c) - b4);
    ok = ok && z[0] == -5 && z[1] == -5 && z[2] == 0 && z[3] == 3 && b4 == fr && !far;
    SAY(ok, "F5", "damaged volumes: loop=%d %d %d far=%d %d hole=%d short=%d %d dir=%d circle=%d delete=%d %d %d %d outside=%ld free=%ld of %ld, before %ld",
        r[0], r[1], r[2], r[3], r[4], r[5], r[6], z[0], r[7], z[1], q[0], q[1], q[2], z[2], far, fr, real, a.freec);
}

/* ---- F6: damage at random --------------------------------------------------- */

static uint32_t seed;
static uint32_t rnd(uint32_t n) { seed = seed * 1103515245u + 12345u; return (seed >> 8) % n; }

static void f6(void) {
    long far = 0, endless = 0, most = 0, mounted = 0;
    char name[300], path[400];
    uint32_t size;
    int q;
    for (uint32_t s = 1; s <= 600; s++) {
        seed = s * 2654435761u;
        scene(rnd(2) ? 1 : 4);
        for (uint32_t i = 1 + rnd(12); i; i--) {
            uint8_t *p;
            switch (rnd(4)) {
            case 0: p = disk + 11 + rnd(41); break;                    /* the boot sector  */
            case 1: p = fatp(0, rnd(nclus)) + rnd(4); break;
            case 2: p = clus(2) + rnd(csize); break;
            default: p = clus(SUB) + rnd(96); break;
            }
            *p = (uint8_t)rnd(256);
        }
        io = 0; limit = 200000;
        void *c = mount();
        if (!c) { far += outside; continue; }
        mounted++;
#define ONE(x) do { io = 0; q = (x); if (io > most) most = io; \
                    if (q == ENDLESS) { endless++; NOTE("seed=%u: endless", s); } \
                    if (outside) { far += outside; outside = 0; NOTE("seed=%u: outside", s); } } while (0)
        for (int d = 0; d < 2; d++)
            for (int i = 0; i < 24; i++) {
                ONE(x_readdir(c, d ? "/SUB" : "/", i, name, &size));
                if (q != 0) break;
                snprintf(path, sizeof path, "%s/%s", d ? "/SUB" : "", name);
                struct vfs_file f = fresh();
                ONE(x_open(c, path, &f));
                if (q != 0) continue;
                ONE(x_read(c, &f, 0, buf, 4096));
                ONE(x_read(c, &f, f.size > 4096 ? f.size - 4096 : 0, buf, 4096));
                if (rnd(2)) ONE(x_write(c, &f, rnd(8192), buf, 1 + rnd(5000)));
                if (rnd(4) == 0) ONE(x_unlink(c, path));
                if (rnd(4) == 0) ONE(x_rename(c, path, "/MOVED.BIN"));
            }
        for (size_t o = 0; o < NOPS; o++) ONE(OPS[o].run(c));
        F->umount(c);
    }
    SAY(mounted > 100 && !far && !endless && most < 20000, "F6",
        "600 volumes damaged at random: mounted=%ld outside=%ld endless=%ld most accesses=%ld", mounted, far, endless, most);
}

/* ---- F7: bytes of deleted files ---------------------------------------------- */

static void f7(void) {
    long stale = 0, wrong = 0;
    static const struct { uint32_t have, at; } G[] = {
        { 0, 20000 }, { 0, 1 }, { 100, 101 }, { 100, 5000 }, { 4096, 4097 }, { 5000, 30000 }, { 8191, 8193 },
    };
    for (uint32_t s = 1; s <= 8; s *= 8)
        for (size_t g = 0; g < sizeof G / sizeof *G; g++) {
            calm(); format(s, 4000);
            void *c = mount();
            struct vfs_file f = fresh();
            x_create(c, "/GAP.BIN", &f);
            for (uint32_t i = 0; i < G[g].have; i++) buf[i] = pat(5, i);
            if (G[g].have && x_write(c, &f, 0, buf, G[g].have) != (int)G[g].have) wrong++;
            if (x_write(c, &f, G[g].at, "end", 3) != 3) wrong++;
            memset(buf, 0xEE, G[g].at + 3);
            if (x_read(c, &f, 0, buf, G[g].at + 3) != (int)G[g].at + 3) wrong++;
            for (uint32_t i = 0; i < G[g].at; i++) {
                if (i < G[g].have) wrong += buf[i] != pat(5, i);
                else if (buf[i]) { stale++; NOTE("have=%u at=%u spc=%u", G[g].have, G[g].at, s); }
            }
            wrong += memcmp(buf + G[g].at, "end", 3) != 0;
            struct rep p = check();
            wrong += p.onfree || p.shared || p.brokn || p.lost;
            F->umount(c);
        }
    SAY(!stale && !wrong, "F7", "a write past the end: old bytes in the gap=%ld wrong=%ld", stale, wrong);
}

/* ---- F8: sizes and space ----------------------------------------------------- */

static void f8(void) {
    calm(); format(8, 4000);
    chain(1, 5, 1, 1);
    entry(2, 0, "HUGE    BIN", 0x20, 5, 100);
    void *c = mount();
    struct vfs_file f = fresh();
    x_open(c, "/HUGE.BIN", &f);
    long before = F->free_units(c);
    int a = x_write(c, &f, 0xFFFFFFF8ull, "0123456789", 10);
    int b = x_write(c, &f, 0xFFFFFFFFFFFFFFF8ull, "0123456789", 10);
    int full = x_write(c, &f, 0xFFFFFF00ull, "0123456789", 10);
    struct raw h = look(2, "HUGE    BIN");
    long after = F->free_units(c);
    SAY(a == -27 && b == -27 && full == -28 && h.size == 100 && f.size == 100 && before == after, "F8",
        "a write past 4 GiB: r=%d %d, one with no room: r=%d, clusters taken=%ld", a, b, full, before - after);
    F->umount(c);
    /* clusters that are promised to one file are not for another */
    calm(); format(8, 4000);
    c = mount();
    f = fresh();
    x_create(c, "/ONE.BIN", &f); x_write(c, &f, 0, "x", 1);
    long all = F->free_units(c), got = F->defer_reserve(c, &f, 1, 1, (uint64_t)all * 4096, 0);
    int w1 = put(c, "/TWO.BIN", 1, 0, 2 * 4096);
    F->defer_unreserve(c, (uint64_t)got);
    int w2 = put(c, "/THREE.BIN", 1, 0, 2 * 4096);
    F->umount(c);
    SAY(got == all - 1 && w1 == -28 && w2 == 0, "F8", "clusters promised to one file: promised=%ld of %ld, to another r=%d, after they are back r=%d",
        got, all, w1, w2);
}

/* ---- F9: what is not a FAT32 volume ------------------------------------------ */

static void f9(void) {
    static const struct { const char *what; uint32_t at, n, v; } G[] = {
        { "3 sectors per cluster", 13, 1, 3 }, { "255 sectors per cluster", 13, 1, 255 },
        { "root in cluster 0", 44, 4, 0 }, { "root in cluster 1", 44, 4, 1 },
        { "root outside", 44, 4, 0x02000000 }, { "a 16-bit FAT size", 22, 2, 9 },
        { "a fixed root directory", 17, 2, 512 }, { "another version", 42, 2, 1 },
        { "larger than its disk", 32, 4, 4001 }, { "only a third FAT is in use", 40, 2, 0x82 },
    };
    long taken = 0;
    for (size_t i = 0; i < sizeof G / sizeof *G; i++) {
        calm(); format(8, 4000);
        if (G[i].n == 1) disk[G[i].at] = (uint8_t)G[i].v;
        else if (G[i].n == 2) p16(disk + G[i].at, G[i].v);
        else p32(disk + G[i].at, G[i].v);
        void *c = mount();
        if (c) { taken++; NOTE("%s", G[i].what); F->umount(c); }
    }
    calm(); format(8, 4000);               /* an FSInfo sector among the data    */
    chain(1, 5, 4, 1);
    entry(2, 0, "GOOD    BIN", 0x20, 5, 4 * 4096);
    uint32_t in = data + 3 * 8;            /* the first sector of cluster 5      */
    memcpy(clus(5), disk + 512, 512);
    p16(disk + 48, in);
    void *c = mount();
    uint8_t was[512];
    memcpy(was, clus(5), 512);
    int r = c ? put(c, "/NEW.BIN", 1, 0, 100) : -1;
    int hurt = memcmp(was, clus(5), 512) != 0;
    if (hurt) NOTE("FSInfo was written into a file");
    if (c) F->umount(c);
    calm(); format(8, 4000);               /* only the second FAT is in use      */
    chain(1, 5, 4, 3);
    entry(2, 0, "GOOD    BIN", 0x20, 5, 4 * 4096);
    p16(disk + 40, 0x81);
    memset(fatp(0, 0), 0x77, fatsz * 512);
    c = mount();
    struct vfs_file f = fresh();
    int two = c && x_open(c, "/GOOD.BIN", &f) == 0 && x_read(c, &f, 0, buf, 4 * 4096) == 4 * 4096 &&
              put(c, "/NEW.BIN", 1, 0, 5000) == 0;
    for (uint32_t i = 0; i < 4 * 4096; i++) two = two && buf[i] == (i < 5000 ? pat(9, i) : pat(1, i));
    for (uint32_t i = 0; i < fatsz * 512; i++) two = two && fatp(0, 0)[i] == 0x77;
    if (c) F->umount(c);
    int count = 0;                         /* one access fails while mounting    */
    for (long k = 1; ; k++) {
        scene(1);
        fail_from = fail_to = k;
        c = mount();
        long used = io;
        if (c && F->free_units(c) != check().freec) { count++; NOTE("mounted after a failed read, access %ld", k); }
        if (c) F->umount(c);
        if (used < k) break;
    }
    SAY(!taken && !hurt && r == 0 && two && !count, "F9",
        "what is not a FAT32 volume: mounted=%ld fsinfo=%d r=%d, the second FAT=%d, wrong counts=%d", taken, hurt, r, two, count);
}

/* ---- F10: how many disk accesses it takes ------------------------------------- */

static void f10(void) {
    struct vfs_file f = fresh();
    char name[256];
    uint32_t size;
    long last, all, list, wr_, del;
    calm(); format(1, 30000);
    limit = 200000000;
    chain(1, 10, 8000, 1);                 /* 4 MB in 8000 clusters              */
    entry(2, 0, "BIG     BIN", 0x20, 10, 8000 * 512);
    void *c = mount();
    x_open(c, "/BIG.BIN", &f);
    io = 0; int bad = x_read(c, &f, 7992 * 512, buf, 4096) != 4096; last = io;
    io = 0;
    for (uint32_t p = 0; p < 1000; p++) {
        bad += x_read(c, &f, p * 4096ull, buf, 4096) != 4096;
        for (uint32_t i = 0; i < 4096; i++) bad += buf[i] != pat(1, p * 4096ull + i);
    }
    all = io;
    io = 0; bad += x_unlink(c, "/BIG.BIN") != 0; del = io;
    f = fresh(); bad += x_create(c, "/OUT.BIN", &f) != 0;
    io = 0;
    for (uint32_t p = 0; p < 1000; p++) bad += x_write(c, &f, p * 4096ull, buf, 4096) != 4096;
    wr_ = io;
    F->umount(c);
    calm(); format(8, 30000);              /* a directory of 1000 files          */
    limit = 200000000;
    for (uint32_t i = 0; i < 8; i++) { memset(clus(100 + i), 0, csize); setfat(100 + i, i < 7 ? 101 + i : EOC); }
    entry(2, 0, "MANY       ", 0x10, 100, 0);
    for (uint32_t i = 0; i < 1000; i++) {
        char nm[12];
        snprintf(nm, sizeof nm, "F%07uBIN", i);
        entry(100 + i / 128, i % 128, nm, 0x20, 0, 0);
    }
    c = mount();
    io = 0;
    int n = 0;
    while (x_readdir(c, "/MANY", n, name, &size) == 0) n++;
    list = io;
    F->umount(c);
    SAY(!bad && n == 1000 && last <= 20 && all <= 1100 && del <= 300 && wr_ <= 20000 && list <= 2500, "F10",
        "disk accesses: last page of 4 MB=%ld all of it=%ld deleting it=%ld writing 4 MB=%ld listing 1000 files=%ld (n=%d bad=%d)",
        last, all, del, wr_, list, n, bad);
}

/* ---- F11: names, and what is behind the end of a directory ------------------- */

/* A long-name fragment: `ord` as on the disk, 13 characters, for the 8.3 name. */
static void fragment(uint32_t d, uint32_t n, int ord, const uint16_t *text, const char *shortname) {
    static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    uint8_t *e = clus(d) + n * 32, sum = 0;
    for (int i = 0; i < 11; i++) sum = (uint8_t)((sum << 7) + (sum >> 1) + (uint8_t)shortname[i]);
    memset(e, 0, 32);
    e[0] = (uint8_t)ord; e[11] = 0x0F; e[13] = sum;
    for (int i = 0; i < 13; i++) p16(e + at[i], text[i]);
}

static void f11(void) {
    static const struct { const char *raw; uint16_t text[13]; const char *shown; } N[] = {
        { "A/B\x1b[2J TXT", { 0 }, "A?B?[2J.TXT" }, { "           ", { 0 }, "?" },
        { "UP      TXT", { '.', '.', 0 }, "UP.TXT" }, { "HERE    TXT", { '.', 0 }, "HERE.TXT" },
        { "NONE    TXT", { 0, 'x' }, "NONE.TXT" }, { "SLASH   TXT", { 'a', '/', 'b', 27, 127, 0x20AC, 'c', 0 }, "a?b???c" },
        { "PLAIN   TXT", { 'p', 'l', 'a', 'i', 'n', 0 }, "plain" },
    };
    char name[256];
    uint32_t size;
    int bad = 0, back = 0;
    calm(); format(1, 4000);
    setfat(2, 3); setfat(3, EOC); memset(clus(3), 0, csize);
    uint32_t n = 0;
    for (size_t i = 0; i < sizeof N / sizeof *N; i++) {
        if (i >= 2) { fragment(2 + n / 16, n % 16, 0x41, N[i].text, N[i].raw); n++; }
        entry(2 + n / 16, n % 16, N[i].raw, 0x20, 0, 0); n++;
    }
    void *c = mount();
    for (size_t i = 0; i < sizeof N / sizeof *N; i++)
        if (x_readdir(c, "/", (int)i, name, &size) != 0 || strcmp(name, N[i].shown)) {
            bad++;
            NOTE("name %zu shows as '%.60s'", i, name);
        }
    F->umount(c);
    /* Old entries behind the end mark: next to it, in the next sector, and in the
     * next cluster. A new file takes the place of the mark. */
    for (uint32_t k = 0; k < 3; k++) {
        calm(); format(k == 1 ? 2 : 1, 4000);
        setfat(2, 3); setfat(3, EOC); memset(clus(3), 0, csize);
        uint32_t end = k ? 15 : 5;
        for (uint32_t i = 0; i < end; i++) {
            char nm[12];
            snprintf(nm, sizeof nm, "USED%04uBIN", i);
            entry(2, i, nm, 0x20, 0, 0);
        }
        entry(k == 2 ? 3 : 2, k == 2 ? 0 : end + 1, "GHOST   BIN", 0x20, 9, 100);
        c = mount();
        struct vfs_file f = fresh();
        if (x_open(c, "/GHOST.BIN", &f) == 0 || x_create(c, "/NEW.BIN", &f) != 0 || x_open(c, "/NEW.BIN", &f) != 0) bad++;
        if (x_open(c, "/GHOST.BIN", &f) == 0) { back++; NOTE("an old entry came back, case %u", k); }
        F->umount(c);
    }
    calm(); format(1, 4000);               /* a name goes while it is listed     */
    for (uint32_t i = 0; i < 5; i++) {
        char nm[12];
        snprintf(nm, sizeof nm, "LIST%04uBIN", i);
        entry(2, i, nm, 0x20, 0, 0);
    }
    c = mount();
    for (int i = 0; i < 3; i++) x_readdir(c, "/", i, name, &size);
    x_unlink(c, "/LIST0000.BIN");
    if (x_readdir(c, "/", 3, name, &size) != 0 || strcmp(name, "LIST0004.BIN")) { bad++; NOTE("name 3 is '%.60s'", name); }
    F->umount(c);
    SAY(!bad && !back, "F11", "names from the disk: wrong=%d old entries that came back=%d", bad, back);
}

/* ---- F12: handles that are behind --------------------------------------------- */

static void f12(void) {
    calm(); format(2, 4000);
    void *c = mount();
    struct vfs_file a = fresh(), b, g = fresh();
    for (uint32_t i = 0; i < 10000; i++) buf[i] = pat(1, i);
    x_create(c, "/A.BIN", &a);
    int w = x_write(c, &a, 0, buf, 10000);
    b = a; b.size = 4096;                  /* the page cache has such handles    */
    int r = x_write(c, &b, 0, buf, 4096);
    int kept = w == 10000 && r == 4096 && whole("A       BIN", 10000, w_file);
    /* its name is gone, another file has its place, and a third its first cluster */
    struct vfs_file h = fresh();
    for (uint32_t i = 0; i < 3000; i++) buf[i] = pat(2, i);
    x_unlink(c, "/A.BIN");
    int s0 = x_write(c, &a, 0, "xx", 2), s5 = x_empty(c, &a);
    x_create(c, "/B.BIN", &g);
    x_create(c, "/HOLD1.BIN", &h); x_write(c, &h, 0, buf, 100);
    x_write(c, &g, 0, buf, 3000);
    long fr = F->free_units(c);
    int s1 = x_write(c, &a, 0, "xx", 2), s2 = x_write(c, &a, 20000, "xx", 2), s3 = x_empty(c, &a);
    int held = s0 == -5 && s5 == -5 && s1 == -5 && s2 == -5 && s3 == -5 && whole("B       BIN", 3000, w_other) && F->free_units(c) == fr;
    /* the file was emptied and written again */
    b = g;
    x_empty(c, &g);
    x_create(c, "/HOLD2.BIN", &h); x_write(c, &h, 0, buf, 100);
    x_write(c, &g, 0, buf, 3000);
    int s4 = x_write(c, &b, 0, "xx", 2);
    held &= s4 == -5 && whole("B       BIN", 3000, w_other) && whole("HOLD1   BIN", 100, w_other) &&
            whole("HOLD2   BIN", 100, w_other);
    /* no name any more, but still open */
    x_noname(c, "/B.BIN"); g.gone = 1;
    for (uint32_t i = 0; i < 9000; i++) buf[i] = pat(2, i);
    int o1 = x_write(c, &g, 3000, buf + 3000, 6000);
    memset(buf, 0, 9000);
    int o2 = x_read(c, &g, 0, buf, 9001), right = o1 == 6000 && o2 == 9000 && gone("B       BIN");
    for (uint32_t i = 0; i < 9000; i++) right &= buf[i] == pat(2, i);
    F->release(c, &g);
    struct rep p = check();
    right &= !p.lost && !p.onfree && !p.shared && !p.brokn && F->free_units(c) == p.freec;
    F->umount(c);
    SAY(kept && held && right, "F12", "handles that are behind: size kept=%d refused=%d %d %d %d %d %d others whole=%d orphan=%d",
        kept, s0, s5, s1, s2, s3, s4, held, right);
}

/* ---- F13: random operations on good volumes, against a model ------------------- */

#define MF 42                              /* two directories, both outgrow a sector */
#define MSIZE 15000u
static struct { int there; uint32_t size; uint8_t b[MSIZE]; } model[MF];
static const char *path_of(uint32_t i) {
    static char p[2][24]; static int k;
    k ^= 1;
    snprintf(p[k], sizeof p[k], "%s/F%02u.BIN", i % 3 ? "" : "/SUB", i);
    return p[k];
}
static struct raw raw_of(uint32_t i) {
    char nm[12];
    snprintf(nm, sizeof nm, "F%02u     BIN", i);
    return look(i % 3 ? 2 : SUB, nm);
}
static uint32_t cmp_of;
static uint8_t w_model(uint64_t i) { return model[cmp_of].b[i]; }

static long no_room;                       /* operations refused with -ENOSPC  */
/* One operation. 0 if it did what the model does. */
static int step(void **cp) {
    void *c = *cp;
    uint32_t i = rnd(MF), j = rnd(MF), what = rnd(20);
    struct vfs_file f = fresh();
    const char *p = path_of(i);
    int have = x_open(c, p, &f), r;
    if (have != (model[i].there ? 0 : -2) || (!have && f.size != model[i].size)) return 1;
    if (what < 9) {                        /* write, more often than anything else */
        uint32_t at = rnd(4) ? rnd(model[i].size + 1) : rnd(model[i].size + 3000), n = 1 + rnd(6000);
        if (at + n > MSIZE) return 0;
        if (have && (r = x_create(c, p, &f)) != 0) return r == -28 ? no_room++, 0 : 2;
        if (have) { model[i].there = 1; model[i].size = 0; }
        for (uint32_t k = 0; k < n; k++) buf[k] = (uint8_t)rnd(256);
        r = x_write(c, &f, at, buf, n);
        if (r == -28) return no_room++, 0;
        if (r != (int)n) return 3;
        if (at > model[i].size) memset(model[i].b + model[i].size, 0, at - model[i].size);
        memcpy(model[i].b + at, buf, n);
        if (at + n > model[i].size) model[i].size = at + n;
        return 0;
    }
    if (what < 12) {                       /* read                                */
        if (have) return 0;
        uint32_t at = rnd(f.size + 10), n = 1 + rnd(20000), want = at < f.size ? f.size - at : 0;
        if (n < want) want = n;
        r = x_read(c, &f, at, buf, n);
        return r != (int)want || memcmp(buf, model[i].b + at, want) ? 4 : 0;
    }
    if (what < 14) {
        r = x_unlink(c, p);
        if (r != have) return 5;
        model[i].there = 0;
        return 0;
    }
    if (what == 14) {
        if (have) return 0;
        model[i].size = 0;
        return x_empty(c, &f) ? 6 : 0;
    }
    if (what < 17) {
        r = x_rename(c, p, path_of(j));
        if (r != have && r != -28) return 7;
        if (r || i == j) return 0;
        model[j].size = model[i].size; model[j].there = 1; model[i].there = 0;
        memcpy(model[j].b, model[i].b, MSIZE);
        return 0;
    }
    if (what == 17) {                      /* deleted while it is open, and written */
        if (have || !f.cookie) return 0;
        if (x_noname(c, p)) return 8;
        f.gone = 1;
        model[i].there = 0;
        r = x_write(c, &f, f.size, "tail", 4);
        if (r != 4 && r != -28) return 9;
        F->release(c, &f);
        return 0;
    }
    if (what == 18) {                      /* list both directories               */
        int n[2] = { 0, 0 }, m[2] = { 1, 2 };
        char name[256];
        uint32_t size;
        for (uint32_t k = 0; k < MF; k++) m[k % 3 == 0] += model[k].there;
        for (int k = 0; k < 2; k++)
            while (x_readdir(c, k ? "/SUB" : "/", n[k], name, &size) == 0) n[k]++;
        return n[0] != m[0] || n[1] != m[1] ? 10 : 0;
    }
    F->umount(c);
    *cp = mount();
    return *cp ? 0 : 11;
}

static void f13(const char *dir) {
    static const uint32_t S[] = { 1, 2, 8 };
    long ops = 0, off = 0, dirty = 0;
    for (size_t v = 0; v < 3; v++) {
        calm(); format(S[v], 300 + 150 * (uint32_t)v);
        SUB = 3;
        setfat(SUB, EOC); memset(clus(SUB), 0, csize);
        entry(2, 0, "SUB        ", 0x10, SUB, 0);
        entry(SUB, 0, ".          ", 0x10, SUB, 0);
        entry(SUB, 1, "..         ", 0x10, 0, 0);
        for (uint32_t i = 2; i < nclus; i++) setfat(i, fat(i) | 0x50000000u);
        p32(disk + 512 + 488, 5);          /* a wrong count, from someone else   */
        memset(model, 0, sizeof model);
        seed = 7 + (uint32_t)v;
        void *c = mount();
        for (int k = 0; k < 1400 && c; k++) {
            io = 0; ops++;
            int r = step(&c);
            struct rep p = check();
            if (r) { off++; NOTE("spc=%u operation %d: result %d", S[v], k, r); break; }
            if (p.onfree || p.shared || p.brokn || p.lost || p.copies || (c && F->free_units(c) != p.freec)) {
                dirty++;
                NOTE("spc=%u operation %d: onfree=%ld shared=%ld broken=%ld lost=%ld copies=%ld free=%ld of %ld",
                     S[v], k, p.onfree, p.shared, p.brokn, p.lost, p.copies, F->free_units(c), p.freec);
                break;
            }
        }
        for (uint32_t i = 0; i < MF; i++) {
            struct raw r = raw_of(i);
            cmp_of = i;
            if (r.there != model[i].there || (r.there && (r.size != model[i].size || differ(r, w_model)))) {
                off++;
                NOTE("spc=%u file %u is not what the model says", S[v], i);
            }
        }
        if (c) F->umount(c);
        for (uint32_t i = 2; i < nclus; i++)
            if (g32(fatp(0, i)) >> 28 != 5 || g32(fatp(1, i)) >> 28 != 5) { dirty++; NOTE("spc=%u cluster %u: upper bits", S[v], i); }
        if (g32(disk + 512 + 488) != (uint32_t)check().freec) { dirty++; NOTE("spc=%u FSInfo says %u", S[v], g32(disk + 512 + 488)); }
        if (dir) {                         /* for fsck.fat                       */
            char nm[300];
            snprintf(nm, sizeof nm, "%s/fat32-%u.img", dir, S[v]);
            FILE *o = fopen(nm, "wb");
            if (!o || fwrite(disk, 512, sect, o) != sect || fclose(o)) { off++; NOTE("cannot write %.100s", nm); }
        }
    }
    SAY(ops == 4200 && !off && !dirty && no_room > 20, "F13", "random operations: ops=%ld wrong=%ld damaged=%ld no room=%ld",
        ops, off, dirty, no_room);
}

/* ---- F15: a write of data that is reported as good but was not done ------------ */

static void f15(void) {
    int bad = 0;
    for (size_t o = 0; o < NOPS; o++) {
        if (OPS[o].run != o_first && OPS[o].run != o_append && OPS[o].run != o_past && OPS[o].run != o_over) continue;
        scene(4);
        void *c = mount();
        lose_from = data + spc;            /* everything behind the root         */
        int r = OPS[o].run(c);
        if (r != -5) { bad++; NOTE("%s: r=%d", OPS[o].name, r); }
        F->umount(c);
    }
    SAY(!bad, "F15", "data that never reached the disk: not noticed=%d", bad);
}

/* ---- F16: directories are not files, and files are not directories ------------- */

static void f16(void) {
    scene(4);
    entry(SUB, 3, "FILE    BIN", 0x20, 4, FSIZE);   /* until here: nobody's       */
    setfat(3, EOC); memset(clus(3), 0, csize);      /* a file that holds what a   */
    entry(3, 0, "X          ", 0x20, 5, 100);       /* directory would            */
    entry(2, 4, "LOOKSLIK   ", 0x20, 3, csize);
    void *c = mount();
    struct vfs_file f = fresh();
    char name[256];
    uint32_t size;
    const struct { const char *what; int r, want; } T[] = {
        { "open a directory", x_open(c, "/SUB", &f), -21 }, { "open /", x_open(c, "/", &f), -21 },
        { "delete a directory", x_unlink(c, "/SUB"), -21 }, { "delete /", x_unlink(c, "/"), -21 },
        { "move a directory", x_rename(c, "/SUB", "/DIR"), -21 },
        { "replace a directory", x_rename(c, "/FILE.BIN", "/SUB"), -21 },
        { "open below a file", x_open(c, "/LOOKSLIK/X", &f), -20 },
        { "create below a file", x_create(c, "/LOOKSLIK/Y", &f), -20 },
        { "list a file", x_readdir(c, "/LOOKSLIK", 0, name, &size), -20 },
        { "create a directory's name", x_create(c, "/SUB", &f), -17 },
        { "create a file's name", x_create(c, "/FILE.BIN", &f), -17 },
        { "open in no directory", x_open(c, "/NO/X", &f), -2 },
        { "create in no directory", x_create(c, "/NO/X", &f), -2 },
        { "delete nothing", x_unlink(c, "/NOTHING"), -2 },
        { "move nothing", x_rename(c, "/NOTHING", "/ELSE"), -2 },
        { "move to itself", x_rename(c, "/FILE.BIN", "//file.bin"), 0 },
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof T / sizeof *T; i++)
        if (T[i].r != T[i].want) { bad++; NOTE("%s: %d", T[i].what, T[i].r); }
    if (!u_file() || look(3, "Y          ").there) { bad++; NOTE("something changed"); }
    F->umount(c);
    SAY(!bad, "F16", "files and directories: wrong=%d of %zu", bad, sizeof T / sizeof *T);
}

int main(int argc, char **argv) {
    const char *dir = 0;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "-v") == 0) loud = 1; else dir = argv[i];
    setvbuf(stdout, 0, _IOLBF, 0);
    fat32_register();
    f1();
    one_fails("F2", 0, "one disk access fails");
    one_fails("F3", 1, "one write is done but reported as failed");
    one_fails("F4", 2, "the disk is gone from one access on");
    f5(); f6(); f7(); f8(); f9(); f10(); f11(); f12(); f13(dir);
    one_fails("F14", 3, "two accesses fail, the first was done");
    f15(); f16();
    printf("[fat32] host %s\n", failed ? "FAIL" : "ok");
    return failed;
}
