/* kernel/fs/fat32/fat32.c — FAT32 driver.
 *
 * Nested absolute paths; VFAT long names are read, 8.3 names are written. Each
 * mounted volume owns a fat32_ctx, so several can be mounted at once. The VFS
 * holds the mount's lock around every op that uses the context.
 *
 * DDR-1236: every disk access is checked and no number on the disk is believed.
 * A failed access and a damaged volume are both -EIO. Section 3 of that record
 * has the order of the writes and what happens when one of them fails.
 */
#include "fat32.h"
#include "vfs.h"
#include "blk.h"
#include "pmm.h"
#include "kheap.h"
#include "console.h"
#include "string.h"
#include "rtc.h"
#include "errno.h"     /* DDR-1213 P2b: -ENOSYS from fat32_truncate */

#define ATTR_VOLUME_ID 0x08
#define ATTR_DIRECTORY 0x10
#define ATTR_ARCHIVE   0x20
#define ATTR_LFN       0x0F            /* RO|HID|SYS|VOL — a long-name fragment */
#define FAT32_EOC      0x0FFFFFF8u     /* >= this in the FAT == end of the list */
#define FAT32_END      0x0FFFFFFFu     /* what this driver writes there         */
#define RUN            8u              /* sectors in a page: the longest access */
#define DIR_MAX        65536u          /* entries in a directory (2 MiB)        */
#define NPOS           4u

/* Cluster number `idx` (0 is the first) of the list that starts at `first`. */
struct fat_pos { uint32_t first, idx, clus; };

struct fat32_ctx {
    struct blk_device *bd;
    uint32_t spc;                  /* sectors per cluster                       */
    uint32_t num_fats;             /* copies of the FAT that are kept           */
    uint32_t fatsz;                /* sectors per FAT                           */
    uint32_t fat_start;            /* first sector of the FAT that is read      */
    uint32_t data_start;           /* first data sector (cluster 2)             */
    uint32_t root_clus;
    uint32_t total_clus;           /* clusters are 2 .. total_clus - 1          */
    uint32_t fsinfo_sec;           /* FSInfo sector, 0 if there is none to use  */
    uint32_t free_hint;            /* where the search for a free one starts    */
    uint8_t *data;                 /* page: file and directory sectors          */
    uint8_t *back;                 /* page: a write, read back                  */
    uint8_t *aux;                  /* page: FSInfo, and at 512 the sector of a
                                    * directory entry (ent_get)                 */
    uint8_t *fat;                  /* page: `fat_n` sectors of the FAT from
                                    * `fat_sec` on; none if fat_n is 0          */
    uint32_t ent_lba;              /* which sector that is                      */
    uint32_t fat_sec, fat_n;
    int32_t  fat_dirty;            /* the one of them with changes, or -1       */
    uint32_t freed;                /* entries set to 0 in that one              */
    struct fat_pos pos[NPOS];      /* R5: places in lists, unused if first is 0 */
    uint32_t pos_next;
    uint32_t rd_dir, rd_from;      /* R6: entry number `rd_from` of directory   */
    int      rd_index;             /* `rd_dir` is the first one not yet listed
                                    * when `rd_index` were; rd_dir 0: none      */
    uint32_t free_clus;            /* DDR-1190 A3.17: free clusters, counted at
                                    * mount; never more than there are (W8)     */
    uint32_t resv_clus;            /* A3.17: promised to buffered appends       */
};

static uint16_t rd16(const uint8_t *p, int o) { return p[o] | ((uint16_t)p[o + 1] << 8); }
static uint32_t rd32(const uint8_t *p, int o) {
    return p[o] | ((uint32_t)p[o + 1] << 8) | ((uint32_t)p[o + 2] << 16) | ((uint32_t)p[o + 3] << 24);
}
static void wr16(uint8_t *p, int o, uint16_t v) { p[o] = v & 0xFF; p[o + 1] = (v >> 8) & 0xFF; }
static void wr32(uint8_t *p, int o, uint32_t v) {
    p[o] = v & 0xFF; p[o + 1] = (v >> 8) & 0xFF; p[o + 2] = (v >> 16) & 0xFF; p[o + 3] = (v >> 24) & 0xFF;
}
static uint32_t least(uint64_t a, uint64_t b) { return (uint32_t)(a < b ? a : b); }
/* The first cluster in a directory entry. */
static uint32_t first_of(const uint8_t *de) { return ((uint32_t)rd16(de, 20) << 16) | rd16(de, 26); }

/* ---------------------------------------------------------------- the disk -- */

static int dread(struct fat32_ctx *c, uint32_t lba, void *buf, uint32_t n) {
    return c->bd->read(c->bd, lba, buf, n) == 0 ? 0 : -EIO;
}
static int dwrite(struct fat32_ctx *c, uint32_t lba, const void *buf, uint32_t n) {
    return c->bd->write(c->bd, lba, buf, n) == 0 ? 0 : -EIO;
}

/* Write `n` sectors of the data page and compare them with what the disk then
 * has (the read-back mandate). */
static int run_write(struct fat32_ctx *c, uint32_t lba, uint32_t n) {
    if (dwrite(c, lba, c->data, n) != 0 || dread(c, lba, c->back, n) != 0 ||
        memcmp(c->data, c->back, (size_t)n * 512) != 0)
        return -EIO;
    return 0;
}

/* R2: a number that names a cluster of this volume. */
static int good(const struct fat32_ctx *c, uint32_t clus) {
    return clus >= 2 && clus < c->total_clus;
}
static uint32_t first_sector(const struct fat32_ctx *c, uint32_t clus) {
    return c->data_start + (clus - 2) * c->spc;
}

/* ----------------------------------------------------------------- the FAT -- */

static void pos_drop(struct fat32_ctx *c) {
    for (uint32_t k = 0; k < NPOS; k++)
        c->pos[k].first = 0;
}

/* Write the changed sector to every copy of the FAT. If that fails the page still
 * has what belongs there, and the callers undo their change in it. */
static int fat_sync(struct fat32_ctx *c) {
    if (c->fat_dirty < 0)
        return 0;
    uint32_t k = (uint32_t)c->fat_dirty, freed = c->freed;
    c->fat_dirty = -1;
    c->freed = 0;
    for (uint32_t f = 0; f < c->num_fats; f++)
        if (dwrite(c, c->fat_start + f * c->fatsz + c->fat_sec + k, c->fat + k * 512, 1) != 0)
            return -EIO;
    c->free_clus += freed;                   /* W8: they are free on the disk */
    return 0;
}

/* Bring FAT sector `rel` into the page, with its neighbours if they can be read. */
static int fat_page(struct fat32_ctx *c, uint32_t rel) {
    if (rel - c->fat_sec < c->fat_n)
        return 0;
    int r = fat_sync(c);
    if (r)
        return r;
    uint32_t at = rel & ~(RUN - 1), n = least(c->fatsz - at, RUN);
    c->fat_n = 0;
    if (dread(c, c->fat_start + at, c->fat, n) != 0) {
        at = rel;
        n = 1;
        if (dread(c, c->fat_start + at, c->fat, 1) != 0)
            return -EIO;
    }
    c->fat_sec = at;
    c->fat_n = n;
    return 0;
}

static int fat_get(struct fat32_ctx *c, uint32_t clus, uint32_t *val) {
    int r = fat_page(c, clus / 128);
    if (r)
        return r;
    *val = rd32(c->fat + (clus / 128 - c->fat_sec) * 512, (int)(clus % 128 * 4)) & 0x0FFFFFFFu;
    return 0;
}

/* Change an entry (its upper four bits stay). Only in the page: at most one
 * sector there has changes, and fat_sync writes it. */
static int fat_put(struct fat32_ctx *c, uint32_t clus, uint32_t val) {
    uint32_t rel = clus / 128;
    int r = 0;
    if (c->fat_dirty >= 0 && c->fat_sec + (uint32_t)c->fat_dirty != rel)
        r = fat_sync(c);
    if (r == 0)
        r = fat_page(c, rel);
    if (r)
        return r;
    uint8_t *e = c->fat + (rel - c->fat_sec) * 512 + clus % 128 * 4;
    wr32(e, 0, (rd32(e, 0) & 0xF0000000u) | val);
    c->fat_dirty = (int32_t)(rel - c->fat_sec);
    return 0;
}

/* W8: the free count and where to look next, if the count has changed. Other
 * systems take both as hints, so a failed write is not an error. */
static void fsinfo_put(struct fat32_ctx *c) {
    if (!c->fsinfo_sec || rd32(c->aux, 488) == c->free_clus)
        return;
    wr32(c->aux, 488, c->free_clus);
    wr32(c->aux, 492, c->free_hint);
    if (dwrite(c, c->fsinfo_sec, c->aux, 1) != 0)
        wr32(c->aux, 488, 0xFFFFFFFFu);      /* not known: try again next time */
}

/* ----------------------------------------------------------- cluster lists -- */

/* Cluster number `want` of the list that starts at `first`. 0: *clus is it. 1:
 * the list ends before it; *clus is its last cluster, *have how many there are.
 * -EIO: a failed read, or damage (R2, R3). */
static int chain_at(struct fat32_ctx *c, uint32_t first, uint32_t want,
                    uint32_t *clus, uint32_t *have) {
    struct fat_pos *p = 0;
    uint32_t i = 0, cl = first;
    int r = 0;
    if (!good(c, first))
        return -EIO;
    for (uint32_t k = 0; k < NPOS; k++)
        if (c->pos[k].first == first && c->pos[k].idx <= want && (!p || c->pos[k].idx > p->idx))
            p = &c->pos[k];
    if (p) {
        i = p->idx;
        cl = p->clus;
    }
    while (i < want) {
        uint32_t nx;
        r = fat_get(c, cl, &nx);
        if (r)
            return r;
        if (nx >= FAT32_EOC) {
            r = 1;
            break;
        }
        if (!good(c, nx) || ++i >= c->total_clus)
            return -EIO;
        cl = nx;
    }
    if (!p) {
        p = &c->pos[c->pos_next];
        c->pos_next = (c->pos_next + 1) % NPOS;
    }
    p->first = first;
    p->idx = i;
    p->clus = cl;
    *clus = cl;
    *have = i + 1;
    return r;
}

/* Where sector `sec` of the list that starts at `first` is, and how many sectors
 * from there on, at most `max`, follow each other on the disk. As chain_at. */
static int run_at(struct fat32_ctx *c, uint32_t first, uint32_t sec, uint32_t max,
                  uint32_t *lba, uint32_t *n) {
    uint32_t idx = sec / c->spc, clus, nx, have;
    int r = chain_at(c, first, idx, &clus, &have);
    if (r)
        return r;
    uint32_t got = c->spc - sec % c->spc;
    *lba = first_sector(c, clus) + sec % c->spc;
    while (got < max && chain_at(c, first, ++idx, &nx, &have) == 0 && nx == clus + 1) {
        clus = nx;
        got += c->spc;
    }
    *n = least(got, max);
    return 0;
}

/* Give back the list that starts at `clus` (W7). Setting each entry to 0 ends a
 * circle; damage ends the walk. -EIO: the rest stays marked as used. */
static int chain_free(struct fat32_ctx *c, uint32_t clus) {
    int r = 0;
    pos_drop(c);
    while (good(c, clus)) {
        uint32_t nx;
        r = fat_get(c, clus, &nx);
        if (r || nx == 0)
            break;
        r = fat_put(c, clus, 0);
        if (r)
            break;
        c->freed++;
        if (clus < c->free_hint)
            c->free_hint = clus;
        clus = nx;
    }
    int s = fat_sync(c);
    return r ? r : s;
}

/* The same for a file whose name is gone, or names other clusters now: that has
 * worked, so an error here only loses space. */
static void chain_drop(struct fat32_ctx *c, uint32_t clus) {
    if (clus && chain_free(c, clus) != 0)
        kputs("[fat32] a deleted file's clusters stay marked as used (disk error)\r\n");
    fsinfo_put(c);
}

/* Mark a free cluster as used; the list goes on at `next`. */
static int chain_take(struct fat32_ctx *c, uint32_t clus, uint32_t next) {
    int r = fat_put(c, clus, next);
    if (r == 0)
        c->free_clus--;                      /* W8: before it is on the disk */
    return r;
}

/* Take `n` free clusters as one list. Each of them is linked forward before the
 * list has an owner, so after a failed access all of it can be found from its
 * head and given back. 0: the whole list is on the disk (W2). */
static int chain_new(struct fat32_ctx *c, uint32_t n, uint32_t *head) {
    uint32_t cl = c->free_hint, last = 0, got = 0;
    int r = 0;
    *head = 0;
    if (c->free_clus < c->resv_clus || c->free_clus - c->resv_clus < n)
        return -ENOSPC;                      /* A3.17: the rest is promised */
    for (uint32_t k = 2; r == 0 && got < n && k < c->total_clus; k++, cl++) {
        uint32_t v;
        if (!good(c, cl))
            cl = 2;
        r = fat_get(c, cl, &v);
        if (r || v)
            continue;
        if (last)
            r = chain_take(c, last, cl);
        else
            *head = cl;
        last = cl;
        got++;
    }
    if (r == 0 && got < n)
        r = -ENOSPC;
    if (r == 0)
        r = chain_take(c, last, FAT32_END);
    if (r == 0)
        r = fat_sync(c);
    if (r) {
        if (*head)
            (void)chain_free(c, *head);
        return r;
    }
    c->free_hint = cl;
    return 0;
}

/* Let the list that ends at `last` go on at `head` (W4). If that fails, the old
 * end is written again, and only if that worked is the new list given back. */
static int chain_end(struct fat32_ctx *c, uint32_t last, uint32_t head) {
    if (fat_put(c, last, FAT32_END) == 0 && fat_sync(c) == 0)
        (void)chain_free(c, head);
    return -EIO;
}
static int chain_link(struct fat32_ctx *c, uint32_t last, uint32_t head) {
    if (fat_put(c, last, head) == 0 && fat_sync(c) == 0)
        return 0;
    return chain_end(c, last, head);
}

/* ------------------------------------------------------------- directories -- */

/* What a lookup found. */
struct found {
    uint32_t    dir;               /* first cluster of the directory            */
    const char *leaf;              /* the last name of the path, `len` bytes    */
    int         len;
    uint32_t    first, size;       /* the file: first cluster and size          */
    uint32_t    ent_clus;          /* its directory entry: cluster, and         */
    uint16_t    ent_off;           /* byte offset in it                         */
    uint8_t     attr;
    uint32_t    room;              /* not found: number of the first free entry */
};

/* R9: characters of a name from the disk that no path can hold, or that would
 * steer a terminal. */
static char shown(uint32_t ch) {
    return ch < 0x20 || ch == '/' || ch >= 0x7F ? '?' : (char)ch;
}

/* "HELLO   TXT" (11 bytes) -> "HELLO.TXT"; returns the length. */
static int fmt_83(const uint8_t *de, char *out) {
    int n = 0;
    for (int i = 0; i < 8 && de[i] != ' '; i++)
        out[n++] = shown(de[i]);
    if (n == 0)
        out[n++] = '?';
    if (de[8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11 && de[i] != ' '; i++)
            out[n++] = shown(de[i]);
    }
    out[n] = 0;
    return n;
}

static char upper(char ch) { return ch >= 'a' && ch <= 'z' ? (char)(ch - 32) : ch; }

/* One path component (length `len`, no slashes) -> "NAME    EXT" (11 bytes,
 * space-padded, upper-cased). */
static void comp_key(const char *comp, int len, uint8_t *key) {
    int n = 0;
    memset(key, ' ', 11);
    for (int i = 0; n < len && comp[n] != '.'; n++)
        if (i < 8)
            key[i++] = (uint8_t)upper(comp[n]);
    n++;
    for (int j = 8; n < len && j < 11; n++)
        key[j++] = (uint8_t)upper(comp[n]);
}

static int ci_eq(const char *a, const char *b, int len) {
    for (int i = 0; i < len; i++)
        if (upper(a[i]) != upper(b[i]))
            return 0;
    return 1;
}

/* Read sector `sec` of directory `dir` and up to seven that follow it on the
 * disk. As chain_at; a directory without an end is damage (R3). */
static int dir_read(struct fat32_ctx *c, uint32_t dir, uint32_t sec, uint32_t *lba, uint32_t *n) {
    int r = run_at(c, dir, sec, RUN, lba, n);
    if (r)
        return r;
    if (sec >= DIR_MAX / 16)
        return -EIO;
    if (dread(c, *lba, c->data, *n) == 0)
        return 0;
    *n = 1;
    return dread(c, *lba, c->data, 1);
}

/* Look through directory `f->dir`. With `want` (`wlen` bytes): the entry of that
 * name, compared without case with the VFAT long name, or with the 8.3 name.
 * Without: entry number `index`, its name in name_out (`.` and `..` count).
 * 0: found. 1: not there, f->room is set. -EIO (DDR-1213 P3.4: never "absent"). */
static int dir_scan(struct fat32_ctx *c, struct found *f, const char *want, int wlen,
                    int index, char *name_out) {
    static const uint8_t LIDX[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    char lfn[256], sfn[13];
    uint8_t key[11], lfn_sum = 0;            /* DDR-1190 A3.20: its VFAT checksum */
    int have_lfn = 0, have_room = 0, count = 0;
    uint32_t ent = 0, sec0 = 0, lba = 0, n = 0;
    if (want)
        comp_key(want, wlen, key);
    else if (c->rd_dir == f->dir && index >= c->rd_index) {
        ent = c->rd_from;                    /* R6 */
        count = c->rd_index;
    }
    for (;; ent++) {
        if (ent / 16 >= sec0 + n) {
            sec0 = ent / 16;
            int r = dir_read(c, f->dir, sec0, &lba, &n);
            if (r < 0)
                return r;
            if (r) {                         /* full: it has to grow */
                if (!have_room)
                    f->room = ent;
                return 1;
            }
        }
        const uint8_t *de = c->data + (ent / 16 - sec0) * 512 + ent % 16 * 32;
        uint8_t attr = de[11];
        if (de[0] == 0x00 || de[0] == 0xE5) {
            if (!have_room)
                f->room = ent;
            have_room = 1;
            have_lfn = 0;
            if (de[0] == 0x00)
                return 1;                    /* the end of the directory */
            continue;
        }
        if ((attr & ATTR_LFN) == ATTR_LFN) { /* VFAT long-name fragment */
            int ord = de[0] & 0x1F;
            if (ord < 1 || ord > 19)
                continue;
            /* A3.20: another checksum starts another name. */
            if (!have_lfn || de[13] != lfn_sum) {
                memset(lfn, 0, sizeof(lfn));
                lfn_sum = de[13];
            }
            for (int k = 0; k < 13; k++) {
                uint16_t ch = rd16(de, LIDX[k]);
                lfn[(ord - 1) * 13 + k] = ch == 0 || ch == 0xFFFF ? 0 : shown(ch);
            }
            have_lfn = 1;
            continue;
        }
        if (attr & ATTR_VOLUME_ID) {
            have_lfn = 0;
            continue;
        }
        /* An 8.3 entry. The long name before it is its own only if the checksum
         * is this name's (A3.20), and only if it is a name at all (R9). */
        uint8_t sum = 0;
        for (int i = 0; i < 11; i++)
            sum = (uint8_t)((sum << 7) + (sum >> 1) + de[i]);
        if (have_lfn && (sum != lfn_sum || !lfn[0] ||
                         (lfn[0] == '.' && (!lfn[1] || (lfn[1] == '.' && !lfn[2])))))
            have_lfn = 0;
        const char *name = have_lfn ? lfn : sfn;
        int len = have_lfn ? (int)strlen(lfn) : fmt_83(de, sfn);
        int hit = want ? (have_lfn && len == wlen && ci_eq(want, name, len)) || memcmp(de, key, 11) == 0
                       : count++ == index;
        have_lfn = 0;
        if (!hit)
            continue;
        if (!want) {
            memcpy(name_out, name, (size_t)len + 1);
            c->rd_dir = f->dir;
            c->rd_from = ent + 1;
            c->rd_index = index + 1;
        }
        uint32_t s = lba + (ent / 16 - sec0) - c->data_start;
        f->first = first_of(de);
        f->size = rd32(de, 28);
        f->attr = attr;
        f->ent_clus = s / c->spc + 2;
        f->ent_off = (uint16_t)(s % c->spc * 512 + ent % 16 * 32);
        return 0;
    }
}

/* Look `path` up from the root. 0: found. 1: everything but the last name is
 * there. "/" has no last name: f->len is 0 and the result 0. */
static int find(struct fat32_ctx *c, const char *path, struct found *f) {
    f->dir = c->root_clus;
    f->attr = ATTR_DIRECTORY;
    f->first = c->root_clus;
    while (*path == '/')
        path++;
    for (f->len = 0; *path; ) {
        f->leaf = path;
        f->len = 0;
        while (path[f->len] && path[f->len] != '/')
            f->len++;
        path += f->len;
        while (*path == '/')
            path++;
        int r = dir_scan(c, f, f->leaf, f->len, 0, 0);
        if (r)
            return r == 1 && *path ? -ENOENT : r;
        if (*path && !(f->attr & ATTR_DIRECTORY))
            return -ENOTDIR;
        if (*path)
            f->dir = f->first ? f->first : c->root_clus;
    }
    return 0;
}

/* A file: directories, "/" among them, are not opened, removed or replaced. */
static int find_file(struct fat32_ctx *c, const char *path, struct found *f) {
    int r = find(c, path, f);
    return r == 0 && (f->attr & ATTR_DIRECTORY) ? -EISDIR : r;
}

/* The directory entry at byte `off` of cluster `clus`, for reading or for
 * ent_change. -ENOENT: there is no such place on this volume. */
static int ent_get(struct fat32_ctx *c, uint32_t clus, uint32_t off, uint8_t **de) {
    if (!good(c, clus) || off >= c->spc * 512 || off % 32)
        return -ENOENT;
    c->ent_lba = first_sector(c, clus) + off / 512;
    *de = c->aux + 512 + off % 512;
    return dread(c, c->ent_lba, c->aux + 512, 1);
}

/* Write `rec` in its place. 0: done. 1: that failed, and what was there before
 * has been written again. -EIO: that failed too, so nobody knows. */
static int ent_change(struct fat32_ctx *c, uint8_t *de, const uint8_t *rec) {
    uint8_t was[32];
    memcpy(was, de, 32);
    memcpy(de, rec, 32);
    if (dwrite(c, c->ent_lba, c->aux + 512, 1) == 0)
        return 0;
    memcpy(de, was, 32);
    return dwrite(c, c->ent_lba, c->aux + 512, 1) == 0 ? 1 : -EIO;
}

/* The entry of an open file: in use, and with the handle's first cluster (W6).
 * -ENOENT if it is not the file's any more. */
static int ent_mine(struct fat32_ctx *c, const struct vfs_file *f, uint8_t **de) {
    int r = ent_get(c, f->dirent_clus, f->dirent_off, de);
    if (r)
        return r;
    if ((*de)[0] == 0x00 || (*de)[0] == 0xE5 || ((*de)[11] & ATTR_VOLUME_ID) ||
        first_of(*de) != f->cookie)
        return -ENOENT;
    return 0;
}

/* First cluster, size and the time of the last change. */
static void rec_file(uint8_t *rec, uint32_t first, uint32_t size) {
    uint32_t dt = rtc_fat_datetime();
    wr16(rec, 20, (uint16_t)(first >> 16));
    wr16(rec, 26, (uint16_t)first);
    wr32(rec, 28, size);
    wr16(rec, 22, (uint16_t)dt);
    wr16(rec, 24, (uint16_t)(dt >> 16));
}

/* Add a cluster full of zeros to the directory whose last cluster is `last`. */
static int dir_grow(struct fat32_ctx *c, uint32_t last) {
    uint32_t head;
    int r = chain_new(c, 1, &head);
    if (r)
        return r;
    memset(c->data, 0, RUN * 512);
    for (uint32_t s = 0; r == 0 && s < c->spc; s += RUN)
        r = run_write(c, first_sector(c, head) + s, least(c->spc - s, RUN));
    if (r == 0)
        return chain_link(c, last, head);
    (void)chain_free(c, head);
    return r;
}

/* Put `rec` into entry number `room` of directory `dir`, a free one. Its place
 * comes back in *clus and *off. */
static int name_put(struct fat32_ctx *c, uint32_t dir, uint32_t room, const uint8_t *rec,
                    uint32_t *clus, uint16_t *off) {
    uint32_t last, have, lba, n;
    uint8_t *de;
    c->rd_dir = 0;
    if (room >= DIR_MAX)
        return -ENOSPC;
    int r = chain_at(c, dir, room / 16 / c->spc, &last, &have);
    if (r == 1)
        r = dir_grow(c, last);
    if (r == 0)
        r = run_at(c, dir, room / 16, 1, &lba, &n);
    if (r)
        return r < 0 ? r : -EIO;
    *clus = (lba - c->data_start) / c->spc + 2;
    *off = (uint16_t)((lba - c->data_start) % c->spc * 512 + room % 16 * 32);
    r = ent_get(c, *clus, *off, &de);
    if (r)
        return r;
    /* W9: if this was the end of the directory, the end is now one further. */
    if (de[0] == 0x00 && room % 16 != 15)
        de[32] = 0;
    else if (de[0] == 0x00 && room + 1 < DIR_MAX) {
        r = run_at(c, dir, room / 16 + 1, 1, &lba, &n);
        if (r == 0)
            r = dread(c, lba, c->data, 1);
        if (r == 0 && c->data[0]) {
            c->data[0] = 0;
            r = dwrite(c, lba, c->data, 1);
        }
        if (r < 0)
            return r;
    }
    return ent_change(c, de, rec) ? -EIO : 0;
}

/* Take the name at (clus, off) away. As ent_change; 1 also if it could not be
 * read, because nothing has changed then. */
static int name_drop(struct fat32_ctx *c, uint32_t clus, uint16_t off) {
    uint8_t *de, rec[32];
    if (ent_get(c, clus, off, &de) != 0)
        return 1;
    c->rd_dir = 0;
    memcpy(rec, de, 32);
    rec[0] = 0xE5;
    return ent_change(c, de, rec);
}

/* ----------------------------------------------------------- names (vfs ops) */

/* Entry number `index` of the directory `path`. */
static int fat32_readdir(void *ctx, const char *path, int index, char *name, uint32_t *size) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    struct found f;
    int r = find(c, path, &f);
    if (r == 0 && !(f.attr & ATTR_DIRECTORY))
        r = -ENOTDIR;
    if (r == 0) {
        f.dir = f.first ? f.first : c->root_clus;
        r = dir_scan(c, &f, 0, 0, index, name);
    }
    if (r)
        return r == 1 ? -ENOENT : r;
    if (size)
        *size = f.size;
    return 0;
}

static int fat32_open(void *ctx, const char *path, struct vfs_file *out) {
    struct found f;
    int r = find_file((struct fat32_ctx *)ctx, path, &f);
    if (r)
        return r == 1 ? -ENOENT : r;
    out->cookie      = f.first;
    out->size        = f.size;
    out->dirent_clus = f.ent_clus;
    out->dirent_off  = f.ent_off;
    return 0;
}

/* An empty regular file at `path`. */
static int fat32_create(void *ctx, const char *path, struct vfs_file *out) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    struct found f;
    uint8_t rec[32];
    int r = find(c, path, &f);
    if (r != 1)
        return r ? r : -EEXIST;
    memset(rec, 0, 32);
    comp_key(f.leaf, f.len, rec);
    rec[11] = ATTR_ARCHIVE;
    rec_file(rec, 0, 0);
    memcpy(rec + 14, rec + 22, 4);               /* made when it was changed */
    memcpy(rec + 18, rec + 24, 2);               /* and last looked at       */
    r = name_put(c, f.dir, f.room, rec, &out->dirent_clus, &out->dirent_off);
    fsinfo_put(c);
    if (r)
        return r;
    out->cookie = 0;
    out->size = 0;
    return 0;
}

/* Delete a regular file. The entry goes first (DDR-1190 A3.16). DDR-1213 P2b:
 * name_only frees no cluster; the file is still open, and fat32_release does it
 * at the last close. */
static int fat32_unlink(void *ctx, const char *path, int name_only) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    struct found f;
    int r = find_file(c, path, &f);
    if (r)
        return r == 1 ? -ENOENT : r;
    if (name_drop(c, f.ent_clus, f.ent_off) != 0)
        return -EIO;
    if (!name_only)
        chain_drop(c, f.first);
    return 0;
}

/* Rename or move a regular file within the volume (DDR-958): an existing file is
 * replaced, a directory is not, and the same entry under two spellings is left
 * alone. Attributes, times, clusters and size go along. The order and what
 * happens when a write fails: DDR-1236, section 3. */
static int fat32_rename(void *ctx, const char *old_path, const char *new_path,
                        int dst_held) {
    /* DDR-1213 P2c.3: vfs_rename unlinks a held FAT32 destination first
     * (rename_keeps_dst is 0), so dst_held tells this driver nothing. */
    (void)dst_held;
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    struct found o, n;
    uint8_t *de, rec[32], was[32];
    uint32_t clus;
    uint16_t off;
    int r = find_file(c, old_path, &o);
    if (r)
        return r == 1 ? -ENOENT : r;
    int absent = find_file(c, new_path, &n);
    if (absent < 0)
        return absent;                           /* P3.5: not "absent" */
    if (!absent && n.ent_clus == o.ent_clus && n.ent_off == o.ent_off)
        return 0;
    r = ent_get(c, o.ent_clus, o.ent_off, &de);
    if (r)
        return r;
    memcpy(rec, de, 32);
    if (absent) {
        comp_key(n.leaf, n.len, rec);
        rec[12] = 0;                             /* the old name's upper case flags */
        r = name_put(c, n.dir, n.room, rec, &clus, &off);
        fsinfo_put(c);
        if (r)
            return r;
        r = name_drop(c, o.ent_clus, o.ent_off);
        if (r == 1)
            (void)name_drop(c, clus, off);       /* the old name is back */
        return r ? -EIO : 0;
    }
    r = ent_get(c, n.ent_clus, n.ent_off, &de);
    if (r)
        return r;
    memcpy(was, de, 32);
    memcpy(rec, was, 11);                        /* the destination's own name */
    rec[12] = was[12];
    if (ent_change(c, de, rec) != 0)
        return -EIO;
    r = name_drop(c, o.ent_clus, o.ent_off);
    if (r == 1 && ent_get(c, n.ent_clus, n.ent_off, &de) == 0)
        (void)ent_change(c, de, was);            /* both files are back */
    if (r)
        return -EIO;
    chain_drop(c, n.first);
    return 0;
}

/* DDR-1178 A4.2: a FAT32 file is its directory entry. The first cluster
 * (cookie) is 0 for an empty file and changes on its first write, so it
 * cannot name the file; the entry's cluster and byte offset can. */
static uint64_t fat32_ident(void *ctx, const struct vfs_file *f) {
    (void)ctx;
    return ((uint64_t)f->dirent_clus << 16) | f->dirent_off;
}

/* DDR-1213 P3.1: the entry an ident names, if it is in use. */
static int ident_get(struct fat32_ctx *c, uint64_t ident, uint8_t **de) {
    int r = ent_get(c, (uint32_t)(ident >> 16), (uint32_t)(ident & 0xFFFF), de);
    return r == 0 && ((*de)[0] == 0x00 || (*de)[0] == 0xE5) ? -ENOENT : r;
}

/* DDR-1213 P3.1: one component in directory `dir` (0: the root; otherwise
 * the ident of the directory's own entry). */
static int fat32_lookup(void *ctx, uint64_t dir, const char *name, int len,
                        uint64_t *child, int *is_dir) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    struct found f;
    f.dir = c->root_clus;
    if (dir) {
        uint8_t *de;
        int r = ident_get(c, dir, &de);
        if (r)
            return r;                            /* -EIO is not cached (P3.3) */
        if (!(de[11] & ATTR_DIRECTORY))
            return -ENOENT;
        if (first_of(de))
            f.dir = first_of(de);
    }
    int r = dir_scan(c, &f, name, len, 0, 0);
    if (r)
        return r == 1 ? -ENOENT : r;
    *child = ((uint64_t)f.ent_clus << 16) | f.ent_off;
    *is_dir = (f.attr & ATTR_DIRECTORY) != 0;
    return 0;
}

/* DDR-1213 P3.1: the handle from the entry the ident names. */
static int fat32_open_ident(void *ctx, uint64_t ident, struct vfs_file *out) {
    uint8_t *de;
    int r = ident_get((struct fat32_ctx *)ctx, ident, &de);
    if (r)
        return r;
    if (de[11] & ATTR_VOLUME_ID)                 /* a long-name fragment too */
        return -ENOENT;
    if (de[11] & ATTR_DIRECTORY)
        return -EISDIR;
    out->cookie      = first_of(de);
    out->size        = rd32(de, 28);
    out->dirent_clus = (uint32_t)(ident >> 16);
    out->dirent_off  = (uint16_t)(ident & 0xFFFF);
    return 0;
}

/* DDR-1216 §3.2: FAT32 has no owner or mode. A directory reports 0755, a
 * read-only file 0444, any other file 0644; uid and gid are 0. An orphan, or an
 * entry that is not this handle's any more, gets the VFS defaults (-1). */
static int fat32_getattr(void *ctx, const struct vfs_file *f, uint32_t *mode,
                         uint32_t *uid, uint32_t *gid) {
    uint8_t *de;
    if (f->gone || ent_mine((struct fat32_ctx *)ctx, f, &de) != 0)
        return -1;
    *mode = (de[11] & ATTR_DIRECTORY) ? 0755 : (de[11] & 0x01) ? 0444 : 0644;
    *uid = 0;
    *gid = 0;
    return 0;
}

static int fat32_setmode(void *ctx, const struct vfs_file *f, uint32_t mode) {
    (void)ctx; (void)f; (void)mode;
    return -EPERM;                               /* V27: return 0 */
}

/* DDR-1190 A3.23: the size in the handle's directory entry, if that entry
 * is live and still names the handle's list; -1 otherwise. */
static int fat32_cur_size(void *ctx, const struct vfs_file *f, uint64_t *size) {
    uint8_t *de;
    if (f->gone || ent_mine((struct fat32_ctx *)ctx, f, &de) != 0)
        return -1;
    *size = rd32(de, 28);
    return 0;
}

/* ------------------------------------------------------------------- data -- */

/* All the bytes there are, up to `len`, or -EIO (R4). */
static int fat32_read(void *ctx, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    uint8_t *out = (uint8_t *)buf;
    if (off >= f->size)
        return 0;
    len = least(len, f->size - off);
    for (uint32_t done = 0, k; done < len; done += k) {
        uint64_t pos = off + done;
        uint32_t at = (uint32_t)(pos % 512), lba, n;
        uint32_t want = least(((uint64_t)at + (len - done) + 511) / 512, RUN);
        if (run_at(c, f->cookie, (uint32_t)(pos / 512), want, &lba, &n) != 0 ||
            dread(c, lba, c->data, n) != 0)
            return -EIO;
        k = least(n * 512 - at, len - done);
        memcpy(out + done, c->data + at, k);
    }
    return (int)len;
}

/* Write bytes [off, end) of a file, and zeros from its end `size` up to `off`
 * (W3). Its first `have` clusters are in the list `first`, the others in the new
 * list `head`. Old bytes are read only where a sector keeps some of them. */
static int data_write(struct fat32_ctx *c, uint32_t first, uint32_t have, uint32_t head,
                      uint64_t size, uint64_t off, const uint8_t *src, uint64_t end) {
    uint64_t from = off < size ? off : size, cut = (uint64_t)have * c->spc;
    uint32_t n;
    for (uint64_t pos = from & ~511ull; pos < end; pos += n * 512) {
        uint64_t sec = pos / 512;
        uint32_t max = least((end - pos + 511) / 512, RUN), lba;
        int r = sec < cut ? run_at(c, first, (uint32_t)sec, least(max, cut - sec), &lba, &n)
                          : run_at(c, head, (uint32_t)(sec - cut), max, &lba, &n);
        if (r)
            return -EIO;
        uint32_t len = n * 512;
        memset(c->data, 0, len);
        int before = pos < from, after = end < pos + len && end < size;
        if ((before && dread(c, lba, c->data, 1) != 0) ||
            (after && (n > 1 || !before) && dread(c, lba + n - 1, c->data + len - 512, 1) != 0))
            return -EIO;
        if (size < pos + len) {
            uint32_t keep = size > pos ? (uint32_t)(size - pos) : 0;
            memset(c->data + keep, 0, len - keep);
        }
        uint32_t a = off > pos ? least(off - pos, len) : 0, b = least(end - pos, len);
        if (a < b)
            memcpy(c->data + a, src + (pos + a - off), b - a);
        r = run_write(c, lba, n);
        if (r)
            return r;
    }
    return 0;
}

/* Write `len` bytes at `off`: the clusters, the data, the link, the entry (W2 to
 * W4). The handle changes only if all of it worked. */
static int fat32_write(void *ctx, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    uint32_t csize = c->spc * 512, first = f->cookie, last = 0, have = 0, head = 0;
    uint64_t end = off + len, size = f->size;
    uint8_t *de = 0, rec[32];
    int r;
    if (len == 0)
        return 0;
    if (off > 0xFFFFFFFFu || end > 0xFFFFFFFFu)
        return -EFBIG;                           /* W1 */
    if (!f->gone) {                              /* DDR-1213 P2b: an orphan has none */
        if (ent_mine(c, f, &de) != 0)
            return -EIO;                         /* W6 */
        size = rd32(de, 28);
        memcpy(rec, de, 32);
    }
    uint32_t need = (uint32_t)((end + csize - 1) / csize);
    r = first ? chain_at(c, first, need - 1, &last, &have) : 1;
    if (r < 0)
        return r;
    if (r == 0)
        have = need;
    else if (size > (uint64_t)have * csize) {
        if (!f->gone)
            return -EIO;                         /* a list shorter than its file */
        size = (uint64_t)have * csize;
    }
    if (need > have) {
        r = chain_new(c, need - have, &head);
        if (r) {
            fsinfo_put(c);
            return r;
        }
    }
    r = data_write(c, first, have, head, size, off, (const uint8_t *)buf, end);
    if (r && head)
        (void)chain_free(c, head);
    if (r == 0 && head && first)
        r = chain_link(c, last, head);
    if (r == 0 && de) {
        rec_file(rec, first ? first : head, (uint32_t)(end > size ? end : size));
        r = ent_change(c, de, rec);
        if (r == 1 && head && first)
            (void)chain_end(c, last, head);      /* the old entry is back */
        else if (r == 1 && head)
            (void)chain_free(c, head);
    }
    fsinfo_put(c);
    if (r)
        return -EIO;
    if (!first)
        f->cookie = head;
    if (end > f->size)
        f->size = end;
    return (int)len;
}

/* DDR-1213 P2b: truncate to length 0 only, so O_TRUNC empties the file every
 * description shares. The entry first, as fat32_unlink (P2b.3), unless the file
 * is an orphan. Any other length is unsupported. */
static int fat32_truncate(void *ctx, struct vfs_file *f, uint64_t len) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    uint32_t old = f->cookie;
    if (len != 0)
        return -ENOSYS;
    if (!f->gone) {
        uint8_t *de, rec[32];
        if (ent_mine(c, f, &de) != 0)
            return -EIO;
        memcpy(rec, de, 32);
        rec_file(rec, 0, 0);
        if (ent_change(c, de, rec) != 0)
            return -EIO;
    }
    f->cookie = 0;
    f->size = 0;
    chain_drop(c, old);
    return 0;
}

/* DDR-1213 P2b: the last close of a file unlinked while open. */
static void fat32_release(void *ctx, struct vfs_file *f) {
    chain_drop((struct fat32_ctx *)ctx, f->cookie);
    f->cookie = 0;
}

/* DDR-1213 P2b: free clusters, for the gate's arm I3. */
static long fat32_free_units(void *ctx) {
    return (long)((struct fat32_ctx *)ctx)->free_clus;
}

/* DDR-1190 A3.17, A3.19: reserve the clusters buffered writes growing the
 * file from old_end to new_end will need, so their write-back cannot run out
 * of space. The count assumes the list holds ceil(old_end / cluster)
 * clusters, as fat32_write leaves it; a longer one only makes it generous.
 * No growth reserves nothing and is never refused. An empty file (no first
 * cluster) is refused: its first write sets the handle's cookie, which a
 * deferred write could not give back to the writer. */
static uint32_t clus_for(struct fat32_ctx *c, uint64_t bytes) {
    uint32_t csize = c->spc * 512;
    return (uint32_t)((bytes + csize - 1) / csize);
}
static long fat32_defer_reserve(void *ctx, const struct vfs_file *f, uint64_t dev_end,
                                uint64_t old_end, uint64_t new_end, uint32_t nwrites) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    (void)dev_end; (void)nwrites;
    if (f->cookie == 0 || new_end > 0xFFFFFFFFull)
        return -1;
    uint32_t a = clus_for(c, old_end), b = clus_for(c, new_end);
    uint32_t add = b > a ? b - a : 0;
    if (!add)
        return 0;                                /* A3.19: no growth          */
    if (c->free_clus < c->resv_clus || c->free_clus - c->resv_clus < add)
        return -1;                               /* the write would find no space */
    c->resv_clus += add;
    return (long)add;
}
static void fat32_defer_unreserve(void *ctx, uint64_t units) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    c->resv_clus = c->resv_clus > units ? c->resv_clus - (uint32_t)units : 0;
}

/* ------------------------------------------------------------------ mount -- */

static void fat32_umount(void *ctx) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    if (c->data) pmm_free_page((uint64_t)(uintptr_t)c->data);
    if (c->back) pmm_free_page((uint64_t)(uintptr_t)c->back);
    if (c->aux)  pmm_free_page((uint64_t)(uintptr_t)c->aux);
    if (c->fat)  pmm_free_page((uint64_t)(uintptr_t)c->fat);
    kfree(c);
}

/* Read the boot sector (R8). 0: a volume this driver can use. */
static int geometry(struct fat32_ctx *c) {
    const uint8_t *b = c->data;
    if (dread(c, 0, c->data, 1) != 0 || rd16(b, 510) != 0xAA55 || rd16(b, 11) != 512)
        return -1;
    c->spc       = b[13];
    c->num_fats  = b[16];
    c->fatsz     = rd32(b, 36);
    c->root_clus = rd32(b, 44);
    c->fat_start = rd16(b, 14);
    c->fsinfo_sec = rd16(b, 48);
    uint32_t total = rd16(b, 19) ? rd16(b, 19) : rd32(b, 32), flags = rd16(b, 40);
    uint64_t data = (uint64_t)c->fat_start + (uint64_t)c->num_fats * c->fatsz;
    /* The root directory's size and the 16-bit FAT size are 0 on FAT32 only. */
    if (rd16(b, 17) || rd16(b, 22) || rd16(b, 42) || !c->fatsz || !c->fat_start || !c->num_fats ||
        !c->spc || c->spc > 128 || (c->spc & (c->spc - 1)))
        return -1;
    /* DDR-1190 A3.19 to A3.21: the volume fits its device, and its FAT covers
     * its clusters, or the count below reads past the FAT. In 64 bits, before
     * anything is narrowed; FAT32 can name clusters up to 0x0FFFFFF6. */
    if (data >= total || total > c->bd->capacity_sectors)
        return -1;
    c->data_start = (uint32_t)data;
    uint64_t nclus = (uint64_t)(total - c->data_start) / c->spc + 2;
    if (nclus > 0x0FFFFFF7u || (uint64_t)c->fatsz * 128 < nclus)
        return -1;
    c->total_clus = (uint32_t)nclus;
    if (!good(c, c->root_clus))
        return -1;
    if (c->fsinfo_sec >= c->fat_start)
        c->fsinfo_sec = 0;
    if (flags & 0x80) {                          /* only one FAT is in use */
        if ((flags & 15) >= c->num_fats)
            return -1;
        c->fat_start += (flags & 15) * c->fatsz;
        c->num_fats = 1;
    }
    return 0;
}

/* DDR-1190 A3.17: count the free clusters once; from here on the driver keeps
 * the count. A3.24: in runs of 64 sectors (the virtio-blk bounce), or of 8 if
 * the buffer for that cannot be had. A failed read fails the mount. */
static int count_free(struct fat32_ctx *c) {
    uint64_t big = pmm_alloc_pages(3);
    uint32_t run = big ? 64 : RUN, n;
    uint8_t *fb = big ? (uint8_t *)(uintptr_t)big : c->fat;
    uint32_t sectors = (uint32_t)(((uint64_t)c->total_clus * 4 + 511) / 512);
    int r = 0;
    for (uint32_t s = 0; r == 0 && s < sectors; s += n) {
        n = least(sectors - s, run);
        r = dread(c, c->fat_start + s, fb, n);
        for (uint32_t k = 0; r == 0 && k < n * 128; k++)
            if (good(c, s * 128 + k) && (rd32(fb, (int)(k * 4)) & 0x0FFFFFFFu) == 0) {
                if (c->free_clus++ == 0)
                    c->free_hint = s * 128 + k;
            }
    }
    if (big)
        pmm_free_pages(big, 3);
    return r;
}

static int fat32_mount(struct blk_device *bd, void **ctx_out) {
    struct fat32_ctx *c = (struct fat32_ctx *)kmalloc(sizeof(struct fat32_ctx));
    if (!c)
        return -1;
    memset(c, 0, sizeof(*c));
    c->bd = bd;
    c->fat_dirty = -1;
    c->data = (uint8_t *)(uintptr_t)pmm_alloc_page();
    c->back = (uint8_t *)(uintptr_t)pmm_alloc_page();
    c->aux  = (uint8_t *)(uintptr_t)pmm_alloc_page();
    c->fat  = (uint8_t *)(uintptr_t)pmm_alloc_page();
    if (!c->data || !c->back || !c->aux || !c->fat || geometry(c) != 0 || count_free(c) != 0) {
        fat32_umount(c);                         /* A3.19: what it took */
        return -1;
    }
    if (c->fsinfo_sec && (dread(c, c->fsinfo_sec, c->aux, 1) != 0 ||
                          rd32(c->aux, 0) != 0x41615252u || rd32(c->aux, 484) != 0x61417272u))
        c->fsinfo_sec = 0;
    *ctx_out = c;
    return 0;
}

static const struct vfs_fs_ops fat32_ops = {
    .name    = "fat32",
    .mount   = fat32_mount,
    .open    = fat32_open,
    .create  = fat32_create,
    .read    = fat32_read,
    .write   = fat32_write,
    .unlink  = fat32_unlink,
    .rename  = fat32_rename,                     /* DDR-958 */
    .readdir = fat32_readdir,
    .umount  = fat32_umount,
    .ident = fat32_ident,     /* DDR-1178 A4.2 */
    .shared_write = 1,         /* DDR-1178 A4.2: writes in place */
    .defer_reserve   = fat32_defer_reserve,      /* DDR-1190 A3.17 */
    .defer_unreserve = fat32_defer_unreserve,
    .size_by_handle  = 1,      /* fat32_read clamps to the handle's size */
    .cur_size        = fat32_cur_size,           /* DDR-1190 A3.23 */
    .truncate        = fat32_truncate,           /* DDR-1213 P2b: length 0 */
    .release         = fat32_release,
    .free_units      = fat32_free_units,
    .lookup          = fat32_lookup,             /* DDR-1213 P3.1 */
    .open_ident      = fat32_open_ident,
    .getattr         = fat32_getattr,            /* DDR-1216 P2 */
    .setmode         = fat32_setmode,
};

void fat32_register(void) {
    vfs_register(&fat32_ops);
}
