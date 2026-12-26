/* kernel/fs/vfs/textcache.h — DDR-1189 Amendment 6 (C1.6 P4): shared text.
 *
 * A small table of immutable frames, one entry per whole file (at most
 * TC_MAX_PAGES pages), keyed (mount, ident). Read-only private mappings of a
 * read-only fd (the A3 x_ok condition) and the kernel's interpreter mapping
 * map these frames instead of copying the file. No mapping of them is ever
 * writable; every change to the file's bytes or its key drops the entry
 * (A6.3). QEMU (TCG) only, not verified on real hardware. */
#ifndef PRADYOS_TEXTCACHE_H
#define PRADYOS_TEXTCACHE_H

#include <stdint.h>
#include "cap.h"

struct vfs_file;
struct mm;

#define TC_MAX_ENT   4
#define TC_MAX_PAGES 256

/* One mapping's hold on one entry generation (A6.3: pages from one entry). */
struct tc_ref {
    uint64_t gen;
    uint32_t npages;
};

/* Find or fill the entry for `f`, read with `cap`. 0 and *out set: map pages
 * with tc_page. -EIO: a hit whose read right `cap` lacks (A6.2). Any other
 * negative: do not use the cache, copy as before (A6.2 fallbacks). `own` is
 * the mapper's mm for swap_frame_alloc, or 0 for a plain ptnode_alloc. */
int      tc_open(cap_t cap, const struct vfs_file *f, struct mm *own, struct tc_ref *out);

/* The frame of file page `pg`, with one more reference the caller now owns
 * (mapped, or given back with ptnode_free), or 0 when the entry is gone or
 * `pg` is past it: copy that page as before. */
uint64_t tc_page(const struct tc_ref *r, uint32_t pg);

void     tc_drop_file(int mnt, uint64_t ident);   /* write, truncate */
void     tc_drop_mount(int mnt);                  /* names, rekey, unmount */
void     tc_shrink(void);                         /* memory pressure: the LRU entry */

#endif
