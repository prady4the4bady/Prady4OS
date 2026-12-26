/* kernel/fs/fat32/fat32.c — FAT32 driver.
 *
 * 8.3 short names, nested absolute paths. Read in slices 4a/4b; per-mount
 * context + writes in slice 4c. Each mounted volume owns a fat32_ctx (geometry
 * + two scratch sectors), so multiple FAT32 volumes can be mounted at once.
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
#define FAT32_EOC      0x0FFFFFF8u     /* >= this in the FAT == end of chain    */

struct fat32_ctx {
    struct blk_device *bd;
    uint16_t bps;                  /* bytes per sector (must be 512)            */
    uint8_t  spc;                  /* sectors per cluster                       */
    uint8_t  num_fats;
    uint32_t fatsz;                /* sectors per FAT                           */
    uint32_t fat_start;            /* first FAT sector                          */
    uint32_t data_start;           /* first data sector (cluster 2)             */
    uint32_t root_clus;
    uint32_t total_clus;           /* count of valid cluster numbers (incl 0,1) */
    uint32_t fsinfo_sec;           /* FSInfo sector LBA, 0 if absent            */
    uint32_t free_hint;            /* next-free-cluster search hint             */
    uint64_t scratch;              /* data/dir sector buffer (one PMM page)     */
    uint64_t fatbuf;               /* FAT sector buffer (one PMM page)          */
    uint64_t auxbuf;               /* FSInfo sector buffer (one PMM page)       */
    uint32_t free_clus;            /* DDR-1190 A3.17: free clusters, counted at
                                    * mount, kept by alloc_cluster/free_chain  */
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

static uint8_t *rd_data(struct fat32_ctx *c, uint32_t lba) {
    c->bd->read(c->bd, lba, (void *)(uintptr_t)c->scratch, 1);
    return (uint8_t *)(uintptr_t)c->scratch;
}
static uint8_t *rd_fat(struct fat32_ctx *c, uint32_t lba) {
    c->bd->read(c->bd, lba, (void *)(uintptr_t)c->fatbuf, 1);
    return (uint8_t *)(uintptr_t)c->fatbuf;
}

static uint32_t fat_next(struct fat32_ctx *c, uint32_t clus) {
    uint32_t sec = c->fat_start + (clus * 4) / 512;
    uint32_t off = (clus * 4) % 512;
    return rd32(rd_fat(c, sec), off) & 0x0FFFFFFFu;
}

/* DDR-1213 P3.4: checked forms for dir_scan, whose result the name cache
 * keeps. A failed read returns 0 / sets *err to -EIO; the buffer would still
 * hold the previous sector. */
static uint8_t *rd_data_chk(struct fat32_ctx *c, uint32_t lba) {
    if (c->bd->read(c->bd, lba, (void *)(uintptr_t)c->scratch, 1) != 0)
        return 0;
    return (uint8_t *)(uintptr_t)c->scratch;
}
static uint32_t fat_next_chk(struct fat32_ctx *c, uint32_t clus, int *err) {
    uint32_t sec = c->fat_start + (clus * 4) / 512;
    uint32_t off = (clus * 4) % 512;
    if (c->bd->read(c->bd, sec, (void *)(uintptr_t)c->fatbuf, 1) != 0) {
        *err = -EIO;
        return 0;
    }
    return rd32((uint8_t *)(uintptr_t)c->fatbuf, off) & 0x0FFFFFFFu;
}

static uint32_t clus_first_sector(struct fat32_ctx *c, uint32_t clus) {
    return c->data_start + (clus - 2) * c->spc;
}

static int valid_chain(uint32_t c) { return c >= 2 && c < FAT32_EOC; }

/* "HELLO   TXT" (11 bytes) -> "HELLO.TXT". */
static void fmt_83(const uint8_t *de, char *out) {
    int n = 0;
    for (int i = 0; i < 8 && de[i] != ' '; i++)
        out[n++] = (char)de[i];
    if (de[8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11 && de[i] != ' '; i++)
            out[n++] = (char)de[i];
    }
    out[n] = 0;
}

/* One path component (length `len`, no slashes) -> "NAME    EXT" (11 bytes,
 * space-padded, upper-cased). */
static void comp_key(const char *comp, int len, char *key) {
    for (int i = 0; i < 11; i++)
        key[i] = ' ';
    int n = 0, i = 0;
    while (n < len && comp[n] != '.' && i < 8) {
        char c = comp[n++];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        key[i++] = c;
    }
    while (n < len && comp[n] != '.')
        n++;
    if (n < len && comp[n] == '.') {
        n++;
        int j = 8;
        while (n < len && j < 11) {
            char c = comp[n++];
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            key[j++] = c;
        }
    }
}

struct dirent_info {
    uint32_t first_clus;
    uint32_t size;
    uint8_t  attr;
    uint32_t ent_clus;             /* physical cluster holding this entry */
    uint16_t ent_off;              /* byte offset of the entry within that cluster */
};

static int ci_eq(const char *a, int alen, const char *b, int blen) {
    if (alen != blen)
        return 0;
    for (int i = 0; i < alen; i++) {
        char x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') x = (char)(x - 32);
        if (y >= 'a' && y <= 'z') y = (char)(y - 32);
        if (x != y) return 0;
    }
    return 1;
}

/* Scan the directory whose cluster chain starts at `dir_clus`. Two modes:
 *   want != NULL : find the entry matching name `want` (len `wlen`) — compared
 *                  case-insensitively against the VFAT long name if present, or
 *                  the 8.3 short name otherwise.
 *   want == NULL : return the `index`-th visible entry, filling name_out with its
 *                  long name (or 8.3 name). `.`/`..` are surfaced.
 * Reconstructs VFAT long names (UTF-16 -> ASCII). Returns 0 on hit, -1 at end,
 * -EIO when a directory or FAT sector read fails (DDR-1213 P3.4). */
static int dir_scan(struct fat32_ctx *c, uint32_t dir_clus, const char *want, int wlen,
                    int index, char *name_out, struct dirent_info *out) {
    int count = 0;
    char shortkey[11];
    if (want) comp_key(want, wlen, shortkey);
    char lfn[256];
    int have_lfn = 0;
    uint8_t lfn_sum = 0;   /* DDR-1190 A3.20: the run's VFAT checksum */
    static const int LIDX[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

    uint32_t clus = dir_clus;
    while (valid_chain(clus)) {
        for (uint32_t s = 0; s < c->spc; s++) {
            uint8_t *sec = rd_data_chk(c, clus_first_sector(c, clus) + s);
            if (!sec)
                return -EIO;                   /* P3.4: not a hit or a miss */
            for (int e = 0; e < 16; e++) {
                uint8_t *de = sec + e * 32;
                if (de[0] == 0x00) return -1;          /* end of directory */
                if (de[0] == 0xE5) { have_lfn = 0; continue; }   /* deleted */
                uint8_t attr = de[11];
                if ((attr & ATTR_LFN) == ATTR_LFN) {   /* VFAT long-name fragment */
                    int ord = de[0] & 0x1F;
                    if (ord >= 1 && ord <= 19) {
                        /* DDR-1190 A3.20: a fragment with another checksum
                         * starts a new run; the old one is not this name. */
                        if (!have_lfn || de[13] != lfn_sum) {
                            for (int k = 0; k < 256; k++) lfn[k] = 0;
                            lfn_sum = de[13];
                        }
                        int base = (ord - 1) * 13;
                        for (int k = 0; k < 13 && base + k < 255; k++) {
                            uint16_t ch = de[LIDX[k]] | ((uint16_t)de[LIDX[k] + 1] << 8);
                            lfn[base + k] = (ch == 0 || ch == 0xFFFF) ? 0
                                          : (ch < 128 ? (char)ch : '?');
                        }
                        have_lfn = 1;
                    }
                    continue;
                }
                if (attr & ATTR_VOLUME_ID) { have_lfn = 0; continue; }

                /* Real 8.3 entry: its display name is the accumulated long name
                 * (if any) else the formatted 8.3 name. DDR-1190 A3.20: the
                 * long name belongs to this entry only if its checksum is this
                 * 8.3 name's; fragments orphaned by a rename or unlink are not. */
                if (have_lfn) {
                    uint8_t sum = 0;
                    for (int i = 0; i < 11; i++)
                        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + de[i]);
                    if (sum != lfn_sum)   /* M19 */
                        have_lfn = 0;
                }
                char disp[256];
                int dlen = 0;
                if (have_lfn) {
                    while (dlen < 255 && lfn[dlen]) { disp[dlen] = lfn[dlen]; dlen++; }
                    disp[dlen] = 0;
                } else {
                    fmt_83(de, disp);
                    while (disp[dlen]) dlen++;
                }

                int hit;
                if (want) {
                    hit = (have_lfn && ci_eq(want, wlen, disp, dlen));
                    if (!hit) {                        /* fall back to 8.3 key */
                        int m = 1;
                        for (int i = 0; i < 11; i++)
                            if ((char)de[i] != shortkey[i]) { m = 0; break; }
                        hit = m;
                    }
                } else {
                    hit = (count++ == index);
                }
                if (!hit) { have_lfn = 0; continue; }

                if (name_out)
                    for (int i = 0; i <= dlen; i++) name_out[i] = disp[i];
                if (out) {
                    out->first_clus = ((uint32_t)rd16(de, 20) << 16) | rd16(de, 26);
                    out->size     = rd32(de, 28);
                    out->attr     = attr;
                    out->ent_clus = clus;
                    out->ent_off  = (uint16_t)(s * 512 + e * 32);
                }
                return 0;
            }
        }
        int err = 0;
        clus = fat_next_chk(c, clus, &err);
        if (err)
            return -EIO;
    }
    return -1;
}

/* Resolve `path` as a directory, descending each component; return its starting
 * cluster, or 0 on error. "/" (or "") resolves to the root directory. */
static uint32_t walk_dir(struct fat32_ctx *c, const char *path) {
    uint32_t clus = c->root_clus;
    while (*path) {
        while (*path == '/') path++;
        if (!*path) break;
        int len = 0;
        while (path[len] && path[len] != '/') len++;
        struct dirent_info di;
        if (dir_scan(c, clus, path, len, 0, 0, &di) != 0) return 0;
        if (!(di.attr & ATTR_DIRECTORY)) return 0;   /* not a directory */
        clus = di.first_clus ? di.first_clus : c->root_clus;
        path += len;
    }
    return clus;
}

/* DDR-1190 A3.19: a refused mount frees what it took. */
static int fat32_mount_fail(struct fat32_ctx *c) {
    if (c->scratch) pmm_free_page(c->scratch);
    if (c->fatbuf)  pmm_free_page(c->fatbuf);
    if (c->auxbuf)  pmm_free_page(c->auxbuf);
    kfree(c);
    return -1;
}

static int fat32_mount(struct blk_device *bd, void **ctx_out) {
    struct fat32_ctx *c = (struct fat32_ctx *)kmalloc(sizeof(struct fat32_ctx));
    if (!c)
        return -1;
    memset(c, 0, sizeof(*c));
    c->bd = bd;
    c->scratch = pmm_alloc_page();
    c->fatbuf  = pmm_alloc_page();
    c->auxbuf  = pmm_alloc_page();
    if (!c->scratch || !c->fatbuf || !c->auxbuf)
        return fat32_mount_fail(c);

    uint8_t *b = rd_data(c, 0);
    if (rd16(b, 510) != 0xAA55) return fat32_mount_fail(c);
    uint16_t bps     = rd16(b, 11);
    uint32_t fatsz32 = rd32(b, 36);
    if (bps != 512 || fatsz32 == 0) return fat32_mount_fail(c);   /* not FAT32 */

    c->bps        = bps;
    c->spc        = b[13];
    c->num_fats   = b[16];
    c->fatsz      = fatsz32;
    uint16_t reserved = rd16(b, 14);
    c->fat_start  = reserved;
    c->data_start = reserved + (uint32_t)c->num_fats * fatsz32;
    c->root_clus  = rd32(b, 44);
    c->fsinfo_sec = rd16(b, 48);
    uint32_t total_sec = rd16(b, 19) ? rd16(b, 19) : rd32(b, 32);
    /* DDR-1190 A3.19: the geometry must describe a volume whose FAT covers
     * its clusters, or the free-cluster scan below reads past the FAT. */
    if (!reserved || !c->spc ||
        (uint64_t)reserved + (uint64_t)c->num_fats * fatsz32 >= total_sec)
        return fat32_mount_fail(c);
    /* DDR-1190 A3.20: no FAT, or a volume larger than its device, is refused. */
    if (!c->num_fats || (uint64_t)total_sec > bd->capacity_sectors)
        return fat32_mount_fail(c);
    /* DDR-1190 A3.21: count in 64 bits; refuse a count FAT32 cannot name
     * (0..0x0FFFFFF6) or its FAT cannot hold, before it is narrowed. */
    uint64_t nclus = (uint64_t)(total_sec - c->data_start) / c->spc + 2;
    if (nclus > 0x0FFFFFF7u || (uint64_t)fatsz32 * 128 < nclus)
        return fat32_mount_fail(c);
    c->total_clus = (uint32_t)nclus;
    c->free_hint  = 2;
    /* DDR-1190 A3.17: count the free clusters once; alloc_cluster and
     * free_chain keep the count from here on. A3.19: a failed read fails
     * the mount, never a count from a stale buffer. A3.24: the FAT is read
     * in runs of 64 sectors (the virtio-blk bounce), not one per request;
     * 8 into fatbuf if the run buffer cannot be had. */
    uint64_t runb = pmm_alloc_pages(3);
    uint32_t run = runb ? 64u : 8u;
    uint8_t *fb = (uint8_t *)(uintptr_t)(runb ? runb : c->fatbuf);
    uint32_t fsec = (uint32_t)(((uint64_t)c->total_clus * 4 + 511) / 512);
    for (uint32_t s = 0; s < fsec; s += run) {
        uint32_t n = fsec - s < run ? fsec - s : run;
        if (c->bd->read(c->bd, c->fat_start + s, fb, n) != 0) {
            if (runb) pmm_free_pages(runb, 3);
            return fat32_mount_fail(c);
        }
        for (uint32_t k = 0; k < n * 128; k++) {
            uint32_t cl = s * 128 + k;
            if (cl >= 2 && cl < c->total_clus && (rd32(fb, (int)(k * 4)) & 0x0FFFFFFFu) == 0)
                c->free_clus++;
        }
    }
    if (runb) pmm_free_pages(runb, 3);

    *ctx_out = c;
    return 0;
}

/* List the `index`-th entry of the directory named by `path` ("/" = root). */
static int fat32_readdir(void *ctx, const char *path, int index, char *name, uint32_t *size) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    uint32_t dir = walk_dir(c, path);
    if (!dir)
        return -1;
    struct dirent_info di;
    if (dir_scan(c, dir, 0, 0, index, name, &di) != 0)
        return -1;
    if (size) *size = di.size;
    return 0;
}

/* Open a regular file by absolute path, descending subdirectories. */
static int fat32_open(void *ctx, const char *path, struct vfs_file *out) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    uint32_t clus = c->root_clus;
    while (*path == '/')
        path++;
    for (;;) {
        int len = 0;
        while (path[len] && path[len] != '/') len++;
        if (len == 0)
            return -1;                      /* empty / trailing-slash component */
        struct dirent_info di;
        if (dir_scan(c, clus, path, len, 0, 0, &di) != 0)
            return -1;
        const char *next = path + len;
        while (*next == '/') next++;
        if (*next == 0) {                   /* final component — must be a file */
            if (di.attr & ATTR_DIRECTORY)
                return -1;
            out->cookie      = di.first_clus;
            out->size        = di.size;
            out->dirent_clus = di.ent_clus;
            out->dirent_off  = di.ent_off;
            return 0;
        }
        if (!(di.attr & ATTR_DIRECTORY))    /* intermediate must be a directory */
            return -1;
        clus = di.first_clus ? di.first_clus : c->root_clus;
        path = next;
    }
}

static int fat32_read(void *ctx, const struct vfs_file *f, uint64_t off, void *buf, uint32_t len) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    uint8_t *out = (uint8_t *)buf;
    uint32_t copied = 0;
    uint64_t pos = 0;                       /* file offset of the current sector */
    uint32_t clus = f->cookie;
    while (valid_chain(clus) && copied < len) {
        for (uint32_t s = 0; s < c->spc && copied < len; s++) {
            uint8_t *sec = rd_data(c, clus_first_sector(c, clus) + s);
            for (int i = 0; i < 512 && copied < len; i++) {
                uint64_t fo = pos + i;
                if (fo >= off && fo < f->size)
                    out[copied++] = sec[i];
            }
            pos += 512;
        }
        clus = fat_next(c, clus);
    }
    return (int)copied;
}

/* ---------------------------------------------------------------- writes -- */

/* Write a 28-bit FAT entry value into every FAT copy (reserved hi nibble kept). */
static void fat_set(struct fat32_ctx *c, uint32_t clus, uint32_t val) {
    uint32_t off = (clus * 4) % 512;
    uint32_t rel = (clus * 4) / 512;
    for (uint8_t f = 0; f < c->num_fats; f++) {
        uint32_t sec = c->fat_start + (uint32_t)f * c->fatsz + rel;
        uint8_t *fb = rd_fat(c, sec);
        uint32_t nv = (rd32(fb, off) & 0xF0000000u) | (val & 0x0FFFFFFFu);
        wr32(fb, off, nv);
        c->bd->write(c->bd, sec, fb, 1);
    }
}

/* Adjust FSInfo free-count by `delta` and record `next_free` (best effort,
 * only if the FSInfo signatures validate). Uses its own buffer (auxbuf). */
static void fsinfo_adjust(struct fat32_ctx *c, int delta, uint32_t next_free) {
    if (!c->fsinfo_sec)
        return;
    c->bd->read(c->bd, c->fsinfo_sec, (void *)(uintptr_t)c->auxbuf, 1);
    uint8_t *b = (uint8_t *)(uintptr_t)c->auxbuf;
    if (rd32(b, 0) != 0x41615252u || rd32(b, 484) != 0x61417272u)
        return;                                  /* not a valid FSInfo sector */
    uint32_t freec = rd32(b, 488);
    if (freec != 0xFFFFFFFFu)
        wr32(b, 488, (uint32_t)((int64_t)freec + delta));
    wr32(b, 492, next_free);
    c->bd->write(c->bd, c->fsinfo_sec, b, 1);
}

/* Find a free cluster, mark it end-of-chain, and return it (0 if the disk is
 * full). Scans FAT sector by sector from free_hint, then wraps. */
static uint32_t alloc_cluster(struct fat32_ctx *c) {
    if (c->free_clus <= c->resv_clus)
        return 0;                                /* A3.17: the rest is promised */
    uint32_t total = c->total_clus ? c->total_clus : 0x0FFFFFF0u;
    uint32_t start = c->free_hint < 2 ? 2 : c->free_hint;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t from = (pass == 0) ? start : 2;
        uint32_t to   = (pass == 0) ? total : start;
        uint32_t cl = from;
        while (cl < to) {
            uint32_t sec = c->fat_start + (cl * 4) / 512;
            uint32_t off = (cl * 4) % 512;
            uint8_t *fb = rd_fat(c, sec);
            for (; off < 512 && cl < to; off += 4, cl++) {
                if ((rd32(fb, off) & 0x0FFFFFFFu) == 0) {
                    fat_set(c, cl, 0x0FFFFFFFu);     /* clobbers fatbuf — done scanning */
                    c->free_clus--;                  /* A3.17 */
                    c->free_hint = cl + 1;
                    fsinfo_adjust(c, -1, c->free_hint);
                    return cl;
                }
            }
        }
    }
    return 0;
}

/* Free a whole cluster chain back to the FAT + FSInfo. */
static void free_chain(struct fat32_ctx *c, uint32_t clus) {
    while (valid_chain(clus)) {
        uint32_t nx = fat_next(c, clus);
        fat_set(c, clus, 0);
        c->free_clus++;                          /* A3.17 */
        fsinfo_adjust(c, +1, clus);
        if (clus < c->free_hint) c->free_hint = clus;
        clus = nx;
    }
}

/* Zero every sector of a cluster (used for a freshly allocated directory cluster). */
static void zero_cluster(struct fat32_ctx *c, uint32_t clus) {
    uint8_t *b = (uint8_t *)(uintptr_t)c->scratch;
    memset(b, 0, 512);
    uint32_t base = clus_first_sector(c, clus);
    for (uint32_t s = 0; s < c->spc; s++)
        c->bd->write(c->bd, base + s, b, 1);
}

/* Patch a directory entry's first-cluster + size fields in place. */
static int dirent_update(struct fat32_ctx *c, uint32_t ent_clus, uint16_t ent_off,
                         uint32_t first_clus, uint32_t size) {
    uint32_t sec = clus_first_sector(c, ent_clus) + ent_off / 512;
    uint32_t o   = ent_off % 512;
    uint8_t *b = rd_data(c, sec);
    wr16(b, o + 20, (uint16_t)(first_clus >> 16));
    wr16(b, o + 26, (uint16_t)(first_clus & 0xFFFF));
    wr32(b, o + 28, size);
    uint32_t dt = rtc_fat_datetime();            /* refresh the write timestamp */
    wr16(b, o + 22, (uint16_t)(dt & 0xFFFF));
    wr16(b, o + 24, (uint16_t)(dt >> 16));
    return c->bd->write(c->bd, sec, b, 1);
}

/* Resolve the parent directory cluster of `path`, the 8.3 key of its final
 * component (for writing), and the leaf name+len (for name matching). Returns
 * the parent cluster, or 0 on error. */
static uint32_t resolve_parent(struct fat32_ctx *c, const char *path, char *key,
                               const char **leaf, int *leaf_len) {
    uint32_t clus = c->root_clus;
    while (*path == '/') path++;
    if (!*path) return 0;
    for (;;) {
        int len = 0;
        while (path[len] && path[len] != '/') len++;
        const char *next = path + len;
        while (*next == '/') next++;
        if (*next == 0) {                        /* final component = leaf name */
            if (len == 0) return 0;
            comp_key(path, len, key);
            if (leaf) *leaf = path;
            if (leaf_len) *leaf_len = len;
            return clus;
        }
        struct dirent_info di;
        if (dir_scan(c, clus, path, len, 0, 0, &di) != 0) return 0;
        if (!(di.attr & ATTR_DIRECTORY)) return 0;
        clus = di.first_clus ? di.first_clus : c->root_clus;
        path = next;
    }
}

static void write_new_entry(uint8_t *de, const char *key) {
    memset(de, 0, 32);
    for (int i = 0; i < 11; i++)
        de[i] = (uint8_t)key[i];
    de[11] = ATTR_ARCHIVE;                       /* first cluster + size zero via memset */
    uint32_t dt = rtc_fat_datetime();            /* stamp create/write/access */
    uint16_t time = (uint16_t)(dt & 0xFFFF);
    uint16_t date = (uint16_t)(dt >> 16);
    wr16(de, 14, time);                          /* create time */
    wr16(de, 16, date);                          /* create date */
    wr16(de, 18, date);                          /* last-access date */
    wr16(de, 22, time);                          /* write time */
    wr16(de, 24, date);                          /* write date */
}

/* Reserve a free 32-byte directory slot in the chain starting at `dir`,
 * extending the directory by one zeroed cluster when every slot is taken.
 * Returns 0 and fills *slot_clus / *slot_off, or -1 if the disk is full.
 *
 * DDR-958 §7: shared by fat32_create and fat32_rename. Callers must re-read the
 * slot's sector afterwards -- rd_data hands out c->scratch, the single per-mount
 * page that alloc_cluster and zero_cluster also use, so any pointer taken before
 * this call is stale when it returns. */
static int dir_alloc_slot(struct fat32_ctx *c, uint32_t dir,
                          uint32_t *slot_clus, uint16_t *slot_off) {
    uint32_t clus = dir, last = dir;
    while (valid_chain(clus)) {
        last = clus;
        for (uint32_t s = 0; s < c->spc; s++) {
            uint8_t *b = rd_data(c, clus_first_sector(c, clus) + s);
            for (int e = 0; e < 16; e++) {
                if (b[e * 32] == 0x00 || b[e * 32] == 0xE5) {
                    *slot_clus = clus;
                    *slot_off  = (uint16_t)(s * 512 + e * 32);
                    return 0;
                }
            }
        }
        clus = fat_next(c, clus);
    }
    /* directory full — extend it by one zeroed cluster */
    uint32_t nc = alloc_cluster(c);
    if (!nc)
        return -1;
    zero_cluster(c, nc);
    fat_set(c, last, nc);
    *slot_clus = nc;
    *slot_off  = 0;
    return 0;
}

/* Create an empty regular file at `path` (fails if it already exists). */
static int fat32_create(void *ctx, const char *path, struct vfs_file *out) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    char key[11];
    const char *leaf; int leaf_len;
    uint32_t dir = resolve_parent(c, path, key, &leaf, &leaf_len);
    if (!dir)
        return -1;
    struct dirent_info ex;
    int er = dir_scan(c, dir, leaf, leaf_len, 0, 0, &ex);
    if (er == -EIO)
        return -EIO;                             /* P3.5: not "absent" */
    if (er == 0)
        return -1;                               /* already exists */

    uint32_t slot_clus; uint16_t slot_off;
    if (dir_alloc_slot(c, dir, &slot_clus, &slot_off) != 0)
        return -1;
    uint32_t sec = clus_first_sector(c, slot_clus) + slot_off / 512;
    uint8_t *b = rd_data(c, sec);
    write_new_entry(b + slot_off % 512, key);
    c->bd->write(c->bd, sec, b, 1);
    out->cookie = 0; out->size = 0;
    out->dirent_clus = slot_clus;
    out->dirent_off  = slot_off;
    return 0;
}

/* Write `len` bytes at `off`. Allocates clusters all-or-nothing (rolls back on
 * a short disk so the FS is left unchanged), commits the data, updates the
 * directory entry, then read-back-verifies the written range before success. */
static int fat32_write(void *ctx, struct vfs_file *f, uint64_t off, const void *buf, uint32_t len) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    if (len == 0)
        return 0;
    uint32_t csize = (uint32_t)c->spc * 512;
    uint64_t end = off + len;
    uint32_t need_total = (uint32_t)((end + csize - 1) / csize);

    /* 1) Measure the existing chain. */
    uint32_t first = f->cookie, have = 0, last = 0, cl = first;
    while (valid_chain(cl)) { have++; last = cl; cl = fat_next(c, cl); }

    /* 2) All-or-nothing allocation of the shortfall. */
    uint32_t need = (need_total > have) ? (need_total - have) : 0;
    uint32_t newhead = 0, newtail = 0;
    for (uint32_t i = 0; i < need; i++) {
        uint32_t nc = alloc_cluster(c);
        if (!nc) {                               /* rollback this op's allocations */
            free_chain(c, newhead);
            return -1;
        }
        if (!newhead) newhead = nc; else fat_set(c, newtail, nc);
        newtail = nc;
    }
    if (need) {
        if (first == 0) { first = newhead; f->cookie = newhead; }
        else            { fat_set(c, last, newhead); }
    }

    /* 3) Commit the data (read-modify-write per sector). */
    const uint8_t *src = (const uint8_t *)buf;
    uint64_t pos = 0;
    cl = first;
    while (valid_chain(cl) && pos < end) {
        for (uint32_t s = 0; s < c->spc; s++) {
            uint64_t ss = pos;
            if (ss + 512 > off && ss < end) {
                uint32_t sec = clus_first_sector(c, cl) + s;
                uint8_t *b = rd_data(c, sec);
                for (int i = 0; i < 512; i++) {
                    uint64_t fo = ss + i;
                    if (fo >= off && fo < end)
                        b[i] = src[fo - off];
                }
                c->bd->write(c->bd, sec, b, 1);
            }
            pos += 512;
        }
        cl = fat_next(c, cl);
    }

    /* 4) Update size + the directory entry. */
    uint64_t newsize = (end > f->size) ? end : f->size;
    f->size = newsize;
    /* DDR-1213 P2b: an orphan (`gone`) has no entry of its own; its old slot
     * may hold another file now. */
    if (!f->gone)
        dirent_update(c, f->dirent_clus, f->dirent_off, f->cookie, (uint32_t)newsize);

    /* 5) Read-back verification (mandate): re-read [off,end) and compare. */
    uint32_t verified = 0;
    pos = 0;
    cl = f->cookie;
    while (valid_chain(cl) && pos < end) {
        for (uint32_t s = 0; s < c->spc; s++) {
            uint64_t ss = pos;
            if (ss + 512 > off && ss < end) {
                uint8_t *b = rd_data(c, clus_first_sector(c, cl) + s);
                for (int i = 0; i < 512; i++) {
                    uint64_t fo = ss + i;
                    if (fo >= off && fo < end) {
                        if (b[i] != src[fo - off])
                            return -1;             /* write did not persist */
                        verified++;
                    }
                }
            }
            pos += 512;
        }
        cl = fat_next(c, cl);
    }
    if (verified != len)
        return -1;
    return (int)len;
}

/* Mark the directory entry at (ent_clus, ent_off) deleted. The cluster chain is
 * NOT touched -- a caller that must also release it does so itself. Any VFAT
 * long-name fragments preceding the entry are left as orphans, which dir_scan
 * handles: it clears its accumulated name when it steps over this 0xE5 byte, so
 * the fragments cannot be attributed to a later entry. (DDR-958 §3/§7.) */
static int dirent_tombstone(struct fat32_ctx *c, uint32_t ent_clus, uint16_t ent_off) {
    uint32_t sec = clus_first_sector(c, ent_clus) + ent_off / 512;
    uint8_t *b = rd_data(c, sec);
    b[ent_off % 512] = 0xE5;
    return c->bd->write(c->bd, sec, b, 1);
}

/* Delete a regular file: tombstone its directory entry, then free its chain.
 * DDR-1190 A3.16: the entry goes first. If its write fails the file still
 * owns its clusters (a cached dirty page may yet be written to them); a
 * failure after it only leaks the chain. */
/* DDR-1213 P2b: name_only tombstones the entry and frees no cluster; the
 * file is still open, and fat32_release frees its chain at the last close. */
static int fat32_unlink(void *ctx, const char *path, int name_only) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    char key[11];
    const char *leaf; int leaf_len;
    uint32_t dir = resolve_parent(c, path, key, &leaf, &leaf_len);
    if (!dir)
        return -1;
    struct dirent_info di;
    if (dir_scan(c, dir, leaf, leaf_len, 0, 0, &di) != 0)
        return -1;
    if (di.attr & ATTR_DIRECTORY)
        return -1;                               /* regular files only */
    int r = dirent_tombstone(c, di.ent_clus, di.ent_off);
    if (r != 0)
        return r;
    if (!name_only && valid_chain(di.first_clus))
        free_chain(c, di.first_clus);
    return 0;
}

/* DDR-1213 P2b: truncate to length 0 only, so O_TRUNC empties the file every
 * description shares. Frees the chain, clears the first cluster and the size,
 * and updates the entry unless the file is an orphan (`gone`): an orphan's
 * size lives only in its inode. Any other length is unsupported. */
static int fat32_truncate(void *ctx, struct vfs_file *f, uint64_t len) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    if (len != 0)
        return -ENOSYS;
    /* DDR-1213 P2b.3: the entry first, as fat32_unlink (A3.16): a failure
     * leaves the file whole, and an interruption after it leaks the chain. */
    if (!f->gone) {
        int r = dirent_update(c, f->dirent_clus, f->dirent_off, 0, 0);
        if (r != 0)
            return r;
    }
    uint32_t old = f->cookie;
    f->cookie = 0;
    f->size = 0;
    if (valid_chain(old))
        free_chain(c, old);
    return 0;
}

/* DDR-1213 P2b: the last close of a file unlinked while open. */
static void fat32_release(void *ctx, struct vfs_file *f) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    if (valid_chain(f->cookie))
        free_chain(c, f->cookie);
    f->cookie = 0;
}

/* DDR-1213 P2b: free clusters, for the gate's arm I3. */
static long fat32_free_units(void *ctx) {
    return (long)((struct fat32_ctx *)ctx)->free_clus;
}

/* Rename/move a regular file within one mount (DDR-958).
 *
 * The source's directory entry is COPIED to the destination and the original is
 * tombstoned; the name bytes of the source record are never rewritten in place.
 * That is what keeps a long-named file correct: its VFAT fragments still spell
 * the OLD name, and an in-place 8.3 rewrite would leave dir_scan matching that
 * old name and not the new one (DDR-956 §7, DDR-958 §2). Copying the whole
 * 32-byte record also carries attributes, timestamps, first cluster and size
 * across without restamping them, which is what POSIX rename requires.
 *
 * Semantics follow sfs_rename exactly so `mv` means one thing on every volume:
 * an existing regular-file destination is replaced, a directory destination is
 * refused, and naming the same entry twice is a no-op. */
static int fat32_rename(void *ctx, const char *old_path, const char *new_path,
                        int dst_held) {
    /* DDR-1213 P2c.3: vfs_rename unlinks a held FAT32 destination first
     * (rename_keeps_dst is 0), so dst_held tells this driver nothing. */
    (void)dst_held;
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    char okey[11], nkey[11];
    const char *oleaf, *nleaf; int olen, nlen;

    uint32_t odir = resolve_parent(c, old_path, okey, &oleaf, &olen);
    uint32_t ndir = resolve_parent(c, new_path, nkey, &nleaf, &nlen);
    if (!odir || !ndir)
        return -1;                               /* missing source/dest parent */

    struct dirent_info od;
    if (dir_scan(c, odir, oleaf, olen, 0, 0, &od) != 0)
        return -1;                               /* source does not exist */
    if (od.attr & ATTR_DIRECTORY)
        return -1;                               /* regular files only (DDR-958 §5) */

    /* Same directory record under both names -- e.g. `mv foo.txt FOO.TXT`, which
     * comp_key folds to one 8.3 key. Compared by entry location, not by path
     * string, because the strings differ while the record does not. */
    struct dirent_info nd;
    int dr = dir_scan(c, ndir, nleaf, nlen, 0, 0, &nd);
    if (dr == -EIO)
        return -EIO;                             /* P3.5: not "absent" */
    int have_dst = (dr == 0);
    if (have_dst) {
        if (nd.ent_clus == od.ent_clus && nd.ent_off == od.ent_off)
            return 0;                            /* POSIX no-op */
        if (nd.attr & ATTR_DIRECTORY)
            return -1;                           /* never clobber a directory */
    }

    /* Read the source record before anything moves; rd_data's buffer is reused
     * by every step below. */
    uint8_t ent[32];
    uint8_t *ob = rd_data(c, clus_first_sector(c, od.ent_clus) + od.ent_off / 512);
    memcpy(ent, ob + od.ent_off % 512, 32);
    for (int i = 0; i < 11; i++)
        ent[i] = (uint8_t)nkey[i];               /* only the name changes */

    /* FAT has no journal, so this is three sector writes and a crash can land
     * between them. Removing the destination FIRST means the worst interruption
     * loses only the file the rename was going to destroy anyway; tombstoning
     * the source first would instead leave it reachable under neither name. It
     * also frees the destination's own slot for dir_alloc_slot to hand straight
     * back, so a same-directory mv never puts a duplicate key on disk.
     * (DDR-958 §6.) */
    if (have_dst) {
        if (valid_chain(nd.first_clus))
            free_chain(c, nd.first_clus);
        if (dirent_tombstone(c, nd.ent_clus, nd.ent_off) != 0)
            return -1;
    }

    uint32_t slot_clus; uint16_t slot_off;
    if (dir_alloc_slot(c, ndir, &slot_clus, &slot_off) != 0)
        return -1;
    uint32_t sec = clus_first_sector(c, slot_clus) + slot_off / 512;
    uint8_t *b = rd_data(c, sec);
    memcpy(b + slot_off % 512, ent, 32);
    if (c->bd->write(c->bd, sec, b, 1) != 0)
        return -1;

    return dirent_tombstone(c, od.ent_clus, od.ent_off);
}

/* Release a mount's per-volume resources (the 3 scratch pages + the context). */
static void fat32_umount(void *ctx) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    if (c->scratch) pmm_free_page(c->scratch);
    if (c->fatbuf)  pmm_free_page(c->fatbuf);
    if (c->auxbuf)  pmm_free_page(c->auxbuf);
    kfree(c);
}

/* DDR-1178 A4.2: a FAT32 file is its directory entry. The first cluster
 * (cookie) is 0 for an empty file and changes on its first write, so it
 * cannot name the file; the entry's cluster and byte offset can. */
static uint64_t fat32_ident(void *ctx, const struct vfs_file *f) {
    (void)ctx;
    return ((uint64_t)f->dirent_clus << 16) | f->dirent_off;
}

/* DDR-1190 A3.17, A3.19: reserve the clusters buffered writes growing the
 * file from old_end to new_end will need, so their write-back cannot run out
 * of space. The count assumes the chain holds ceil(old_end / cluster)
 * clusters, as fat32_write leaves it; a longer chain only makes it generous.
 * No growth reserves nothing and is never refused. An empty file (no first
 * cluster) is refused: its first write sets the handle's cookie, which a
 * deferred write could not give back to the writer. */
static uint32_t clus_for(struct fat32_ctx *c, uint64_t bytes) {
    uint32_t csize = (uint32_t)c->spc * 512;
    return csize ? (uint32_t)((bytes + csize - 1) / csize) : 0;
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

/* DDR-1190 A3.23: the size in the handle's directory entry, if that entry
 * is live and still names the handle's chain; -1 otherwise. */
static int fat32_cur_size(void *ctx, const struct vfs_file *f, uint64_t *size) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    if (f->gone)
        return -1;                               /* DDR-1213 P2b: an orphan */
    if (f->dirent_clus < 2 || f->dirent_clus >= c->total_clus)
        return -1;
    uint32_t sec = clus_first_sector(c, f->dirent_clus) + f->dirent_off / 512;
    uint32_t o   = f->dirent_off % 512;
    if (c->bd->read(c->bd, sec, (void *)(uintptr_t)c->scratch, 1) != 0)
        return -1;
    const uint8_t *b = (const uint8_t *)(uintptr_t)c->scratch;
    if (b[o] == 0 || b[o] == 0xE5)
        return -1;                               /* free or deleted */
    uint32_t fc = ((uint32_t)rd16(b, (int)o + 20) << 16) | rd16(b, (int)o + 26);
    if (fc != f->cookie)
        return -1;                               /* not this handle's chain */
    *size = rd32(b, (int)o + 28);
    return 0;
}

/* DDR-1213 P3.1: the directory entry an ident names (its cluster and byte
 * offset, as fat32_ident packs them), or 0 if the place is not in the data
 * area. The pointer is into the scratch buffer: read it before the next read.
 * P3.3: the read is checked; a failed one sets *err to -EIO and returns 0
 * (the scratch buffer would still hold the previous sector). */
static uint8_t *ident_entry(struct fat32_ctx *c, uint64_t ident, int *err) {
    uint32_t clus = (uint32_t)(ident >> 16);
    uint32_t off = (uint32_t)(ident & 0xFFFF);
    *err = 0;
    if (!valid_chain(clus) || off >= (uint32_t)c->spc * 512 || (off & 31))
        return 0;
    if (c->bd->read(c->bd, clus_first_sector(c, clus) + off / 512,
                    (void *)(uintptr_t)c->scratch, 1) != 0) {
        *err = -EIO;
        return 0;
    }
    return (uint8_t *)(uintptr_t)c->scratch + off % 512;
}

/* DDR-1213 P3.1: one component in directory `dir` (0: the root; otherwise
 * the ident of the directory's own entry). */
static int fat32_lookup(void *ctx, uint64_t dir, const char *name, int len,
                        uint64_t *child, int *is_dir) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    uint32_t clus = c->root_clus;
    if (dir) {
        int err;
        uint8_t *de = ident_entry(c, dir, &err);
        if (err)
            return err;                          /* P3.3: not cached */
        if (!de || de[0] == 0x00 || de[0] == 0xE5 || !(de[11] & ATTR_DIRECTORY))
            return -ENOENT;
        uint32_t first = ((uint32_t)rd16(de, 20) << 16) | rd16(de, 26);
        clus = first ? first : c->root_clus;
    }
    struct dirent_info di;
    int sr = dir_scan(c, clus, name, len, 0, 0, &di);
    if (sr == -EIO)
        return -EIO;                             /* P3.4: not cached */
    if (sr != 0)
        return -ENOENT;
    *child = ((uint64_t)di.ent_clus << 16) | di.ent_off;
    *is_dir = (di.attr & ATTR_DIRECTORY) != 0;
    return 0;
}

/* DDR-1213 P3.1: the handle from the entry the ident names. A free or
 * deleted slot is -ENOENT. */
static int fat32_open_ident(void *ctx, uint64_t ident, struct vfs_file *out) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    int err;
    uint8_t *de = ident_entry(c, ident, &err);
    if (err)
        return err;                              /* P3.3: a failed open */
    if (!de || de[0] == 0x00 || de[0] == 0xE5 ||
        (de[11] & ATTR_LFN) == ATTR_LFN || (de[11] & ATTR_VOLUME_ID))
        return -ENOENT;
    if (de[11] & ATTR_DIRECTORY)
        return -EISDIR;
    out->cookie      = ((uint32_t)rd16(de, 20) << 16) | rd16(de, 26);
    out->size        = rd32(de, 28);
    out->dirent_clus = (uint32_t)(ident >> 16);
    out->dirent_off  = (uint16_t)(ident & 0xFFFF);
    return 0;
}

/* DDR-1216 §3.2: FAT32 has no owner or mode. A directory reports 0755, a
 * read-only file 0444, any other file 0644; uid and gid are 0. An orphan,
 * or an entry that is free, deleted or no longer this handle's chain, gets
 * the VFS defaults (-1). */
static int fat32_getattr(void *ctx, const struct vfs_file *f, uint32_t *mode,
                         uint32_t *uid, uint32_t *gid) {
    struct fat32_ctx *c = (struct fat32_ctx *)ctx;
    if (f->gone)
        return -1;
    int err;
    uint8_t *de = ident_entry(c, ((uint64_t)f->dirent_clus << 16) | f->dirent_off,
                              &err);
    if (err)
        return err;              /* P3.3: a failed read reports the defaults */
    if (!de || de[0] == 0x00 || de[0] == 0xE5)
        return -1;
    uint32_t fc = ((uint32_t)rd16(de, 20) << 16) | rd16(de, 26);
    if (fc != f->cookie)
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
