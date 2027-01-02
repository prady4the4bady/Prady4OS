/* tools/fuzz/host/t_fs.c -- a file-system driver on a disk in memory (DDR-1264 4.1).
 * It does what the VFS does and nothing the VFS never does: one handle for one open file, a file that is open is
 * unlinked with name_only and freed at the last close, no change on a transaction that was not begun. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "blk.h"
#include "vfs.h"

#ifndef FS_NAME
#error "FS_NAME and FS_INIT say which driver"
#endif
void FS_INIT(void);
/* A file system without a disk says how much memory it may take. */
#ifndef FS_MEMORY
#define FS_MEMORY 0
#endif
const char t_name[] = FS_NAME;
const int  t_ops = 1;
const int  t_blocks = 100;

static const struct vfs_fs_ops *F;
void vfs_register(const struct vfs_fs_ops *ops) { F = ops; }
uint64_t ktime_mono_ns(void) { return 0; }                 /* DDR-1277 */
int sched_breathe(uint64_t *since) { (void)since; return 0; }

/* --- the disk ------------------------------------------------------------- */
static u32 g_io, g_fail_io;
static u32 g_call_io;                       /* in this one call */
static int g_iofail;

static int bad_access(struct blk_device *bd, u64 lba, u64 n) {
    g_io++;
    if (++g_call_io > 100000)
        host_finding("one call: more than 100000 accesses to the disk");
    if (!n || lba >= bd->capacity_sectors || n > bd->capacity_sectors - lba)
        return -22;
    if (g_io == g_fail_io) {
        g_iofail = 1;
        return -5;
    }
    return 0;
}
static int d_read(struct blk_device *bd, u64 lba, void *b, u32 n) {
    int r = bad_access(bd, lba, n);
    if (r)
        return r;
    host_read(lba * 512, (u64)n * 512);
    memcpy(b, g_disk + lba * 512, (size_t)n * 512);
    return 0;
}
static int d_write(struct blk_device *bd, u64 lba, const void *b, u32 n) {
    int r = bad_access(bd, lba, n);
    if (r)
        return r;
    host_write(lba * 512, (u64)n * 512);
    memcpy(g_disk + lba * 512, b, (size_t)n * 512);
    return 0;
}
static int d_flush(struct blk_device *bd) { (void)bd; return 0; }
static long d_discard(struct blk_device *bd, u64 lba, u32 n) { return bad_access(bd, lba, n) ? -5 : (long)n; }
static struct blk_device g_bd = { .name = "mem", .read = d_read, .write = d_write, .flush = d_flush, .discard = d_discard };
unsigned blk_count(void) { return 1; }
struct blk_device *blk_get(unsigned i) { return i ? 0 : &g_bd; }

/* --- the calls ------------------------------------------------------------ */
#define HANDLES 4
static struct { struct vfs_file f; int used, gone; u64 id; } h[HANDLES];
static const char *const g_path[16] = {
    "/", "/A.TXT", "/B.BIN", "/DIR", "/DIR/C.TXT", "/NEW", "/DIR/NEW2", "/DIR/SUB", "/DIR/SUB/D", "/BIG.BIN",
    "/a name that is longer than eight and three.text", "/LINK", "/NOT/THERE", "/A.TXT/B", "/HOLE", "/DIR/",
};
static u64 number(u8 a, u8 b) {
    static const u64 n[] = { 0, 1, 511, 512, 513, 4095, 4096, 4097, 8192, 65536, 1 << 20, 0x7fffffff, 0xffffffff,
                             0x100000000, 0x7ffffffffffff000, 1 << 19 };
    return a < 16 ? n[a] + (b < 16 ? 0 : b) : (u64)a * 256 + b;
}
static u64 ident(void *c, const struct vfs_file *f) { return F->ident ? F->ident(c, f) : 0; }

/* The handle that holds the file with this path, or -1. */
static int holder(void *c, const char *path) {
    struct vfs_file f;
    memset(&f, 0, sizeof f);
    if (!F->ident || F->open(c, path, &f))
        return -1;
    for (int i = 0; i < HANDLES; i++)
        if (h[i].used && !h[i].gone && h[i].id == ident(c, &f))
            return i;
    return -1;
}
static void name_gone(void *c, int i) {
    if (i < 0)
        return;
    if (F->links && F->links(c, &h[i].f) > 0)
        return;
    h[i].gone = 1;
    h[i].f.gone = 1;
}
static void close_it(void *c, int i) {
    if (h[i].used && h[i].gone && F->release)
        F->release(c, &h[i].f);
    h[i].used = h[i].gone = 0;
}
static void take(void *c, int i, const struct vfs_file *f) {
    u64 id = ident(c, f);
    for (int k = 0; k < HANDLES; k++)                      /* open already: the VFS shares that handle */
        if (h[k].used && !h[k].gone && h[k].id == id)
            return;
    close_it(c, i);
    h[i].f = *f;
    h[i].used = 1;
    h[i].id = id;
}
static int each(void *arg, u32 mode, u32 uid, u32 gid, int last) {
    (void)mode; (void)uid; (void)gid; (void)last;
    return ++*(int *)arg > 1000;
}

static int g_txn;
static void list(void *c, const char *path) {
    char *name = malloc(VFS_NAME_MAX + 1);
    for (int i = 0; name && i < 40; i++) {
        u32 size = 0;
        if (F->readdir(c, path, i, name, &size))
            break;
        if (memchr(name, 0, VFS_NAME_MAX + 1) == 0)
            host_finding("a name without an end");
    }
    free(name);
}

static void call(void *c, const u8 *o) {
    const char *p = g_path[o[1] & 15], *q = g_path[o[2] & 15];
    int i = o[1] % HANDLES;
    struct vfs_file f;
    u32 mode, uid, gid;
    u64 size;
    memset(&f, 0, sizeof f);
    switch (o[0] % 24) {
    case 0: list(c, p); break;
    case 1: case 2:
        if (F->open(c, p, &f) == 0)
            take(c, o[2] % HANDLES, &f);
        break;
    case 3:
        if (F->create_as && (o[3] & 1) ? F->create_as(c, p, o[3] & 0777u, o[2], 5, &f) == 0 : F->create && F->create(c, p, &f) == 0)
            take(c, o[2] % HANDLES, &f);
        break;
    case 4: case 5: case 6: case 7:
        if (h[i].used) {
            int write = (o[0] % 24) > 5 && F->write;
            u64 off = o[2] < 128 ? h[i].f.size : number(o[2] & 31, o[3]);
            u32 len = 1u << (o[3] % 18);
            len += o[3] >> 5;
            u8 *b = malloc(len);
            if (!b || off + len < off || off + len > INT64_MAX) {
                free(b);
                break;
            }
            if (write) {
                memset(b, o[3], len);
                F->write(c, &h[i].f, off, b, len);
            } else {
                F->read(c, &h[i].f, off, b, len);
            }
            free(b);
        }
        break;
    case 8:
        if (F->unlink) {
            int k = holder(c, p);
            if (k >= 0 && !F->release)
                break;
            if (F->unlink(c, p, k >= 0) >= 0)
                name_gone(c, k);
        }
        break;
    case 9: case 10:
        if (F->rename) {
            int k = holder(c, q), src = holder(c, p);
            if (k >= 0 && !F->release)
                break;
            if (src >= 0 && !F->nc_exact && !F->link)      /* the VFS gives such a handle its new place itself */
                close_it(c, src);
            if (k >= 0 && !F->rename_keeps_dst) {
                if (F->unlink(c, q, 1) >= 0)
                    name_gone(c, k);
                k = -1;
            }
            if (F->rename(c, p, q, k >= 0) >= 0 && k != src)
                name_gone(c, k);
        }
        break;
    case 11:
        if (F->truncate && h[i].used)
            F->truncate(c, &h[i].f, number(o[2], o[3]));
        break;
    case 12:
        if (F->link)
            F->link(c, p, q);
        break;
    case 13:
        if (F->mkdir)
            F->mkdir(c, p, o[3], o[2], 7);
        break;
    case 14:
        if (F->free_units)
            F->free_units(c);
        if (h[i].used) {
            if (F->links)
                F->links(c, &h[i].f);
            if (F->getattr)
                F->getattr(c, &h[i].f, &mode, &uid, &gid);
            if (F->cur_size && !h[i].gone)
                F->cur_size(c, &h[i].f, &size);
        }
        break;
    case 15:
        if (h[i].used && F->setmode)
            F->setmode(c, &h[i].f, o[2]);
        if (h[i].used && F->setown && (o[3] & 1))
            F->setown(c, &h[i].f, o[2], o[3]);
        break;
    case 16:
        if (F->pathattr) {
            int n = 0;
            F->pathattr(c, p, each, &n);
        }
        break;
    case 17:
        if (F->lookup) {
            u64 dir = 0;
            int isdir = 1;
            for (const char *s = p; *s && isdir;) {
                while (*s == '/')
                    s++;
                int len = (int)strcspn(s, "/");
                if (!len || F->lookup(c, dir, s, len, &dir, &isdir))
                    return;
                s += len;
            }
            if (!isdir && F->open_ident && F->open_ident(c, dir, &f) == 0)
                take(c, o[2] % HANDLES, &f);
        }
        break;
    case 18:
        if (F->txn_begin && !g_txn && F->txn_begin(c) == 0)
            g_txn = 1;
        else if (g_txn) {
            g_txn = 0;
            if (o[1] & 1) {
                F->txn_commit(c);
            } else {
                F->txn_abort(c);
                for (int k = 0; k < HANDLES; k++)          /* they may name what is gone again */
                    h[k].used = h[k].gone = 0;
            }
        }
        break;
    case 19:
        if (F->trim && !g_txn)
            F->trim(c);
        break;
    case 20:
        if (F->snap && !g_txn) {
            u64 id[VFS_SNAP_MAX];
            if (o[1] & 1)
                F->snap(c, VFS_SNAP_CREATE, id);
            long n = F->snap(c, VFS_SNAP_LIST, id);
            if (n > 0 && F->open_version && F->open_version(c, q, id[(u64)o[3] % (u64)n], &f) == 0) {
                u8 *b = malloc(4096);
                if (b)
                    F->read(c, &f, 0, b, 4096);
                free(b);
            }
        }
        break;
    case 21:
        if (h[i].used && F->agent_made && !h[i].gone)
            F->agent_made(c, &h[i].f, o[2] & 1);
        break;
    case 22:
        if (h[i].used && F->defer_reserve && !h[i].gone) {
            u64 end = h[i].f.size, to = end + number(o[2], o[3]);
            long n = to > end ? F->defer_reserve(c, &h[i].f, end, end, to, 1) : -1;
            if (n > 0 && F->defer_unreserve)
                F->defer_unreserve(c, (u64)n);
        }
        break;
    case 23: close_it(c, i); break;
    }
}

void t_run(const struct input *in) {
    void *c = 0;
    if (!F)
        FS_INIT();
    memset(h, 0, sizeof h);
    g_bd.capacity_sectors = g_size / 512;
    g_io = g_call_io = 0;
    g_fail_io = in->fail_io;
    g_iofail = g_txn = 0;
    if (F->mount(FS_MEMORY ? 0 : &g_bd, &c)) {
        stand_leaks();
        return;
    }
    list(c, "/");
    for (u32 i = 0; i < in->nop; i++) {
        if (!host_call())
            break;
        g_call_io = 0;
        call(c, in->op[i]);
        if (FS_MEMORY && stand_held() > FS_MEMORY)
            host_finding("more memory than it may take");
    }
    if (g_txn)
        F->txn_abort(c);
    for (int i = 0; i < HANDLES; i++)
        close_it(c, i);
    if (!F->umount)
        return;
    F->umount(c);
    stand_leaks();
    if (g_iofail || stand_failed())
        return;
    g_io = g_call_io = g_fail_io = 0;
    stand_reset(0);
    if (F->mount(&g_bd, &c))
        host_finding("the volume does not mount again");
    list(c, "/");
    F->umount(c);
    stand_leaks();
}
