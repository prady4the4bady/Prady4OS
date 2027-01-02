/* tools/fuzz/host/t_elf.c -- the program loader (DDR-1264 4.1).
 *
 * An input is {u32 length of the program, u32 length of the interpreter}, then the two files. Every path names the
 * interpreter. The address space is a list of pages that says no to what the page tables would take silently. */
#include <stdlib.h>
#include <string.h>
#include <elf.h>
#undef ELFCLASS64
#include "host.h"
#include "elf.h"
#include "vmm.h"
#include "kheap.h"
#include "vfs.h"
#include "textcache.h"
#include "pmm.h"
#include "swap.h"
#include "sched.h"
#include "rgroup.h"
#include "aslr.h"
#include "vdso_page.h"
#include "metric_page.h"

const char t_name[] = "elf";
const int  t_ops = 0;
const int  t_blocks = 100;

#define FRAMES 600                                         /* memory for 2.4 MB, then there is none */
#define SLOTS  2048                                        /* a power of two */
#define AS     0x1000ull

static struct { u64 va, pa, flags; } g_map[FRAMES + 1];
static u16 g_slot[SLOTS];                                  /* by address; 0: free, else 1 + place in g_map */
static u32 g_maps, g_frames, g_as;
static u64 g_charged, g_rnd;
static const u8 *g_ld;
static u32 g_ldlen, g_reads, g_breaths, g_failio;

/* --- memory ---------------------------------------------------------------- */
void *ptnode_alloc(void) {
    if (g_frames >= FRAMES)
        return 0;
    void *p = (void *)(uintptr_t)pmm_alloc_page();
    if (p) {
        memset(p, 0, 4096);
        g_frames++;
    }
    return p;
}
void ptnode_free(void *p) {
    g_frames--;
    pmm_free_page((u64)(uintptr_t)p);
}
uint64_t vmm_new_address_space(void) {
    if (g_as)
        host_finding("a second address space");
    void *p = ptnode_alloc();                              /* so that it can fail, and is missed when it is lost */
    if (!p)
        return 0;
    g_map[FRAMES].pa = (u64)(uintptr_t)p;
    g_as = 1;
    g_maps = 0;
    memset(g_slot, 0, sizeof g_slot);
    return AS;
}
static u16 *slot(u64 va) {
    u32 i = (u32)((va >> 12) * 2654435761u >> 7) & (SLOTS - 1);
    while (g_slot[i] && g_map[g_slot[i] - 1].va != va)
        i = (i + 1) & (SLOTS - 1);
    return &g_slot[i];
}
int vmm_map_in(uint64_t as, uint64_t va, uint64_t pa, uint64_t flags) {
    if (as != AS || !g_as)
        host_finding("a page for an address space that is not there");
    if ((va | pa) & 4095)
        host_finding("a page at an odd address");
    if (va < VMM_USER_MIN || va >= USER_STACK_TOP)
        host_finding("a page outside a program's addresses");
    if (!(flags & VMM_USER))
        host_finding("a page of the program that it cannot use");
    if ((flags & VMM_RW) && !(flags & VMM_NX))
        host_finding("a page that can be written and run");
    u16 *at = slot(va);
    if (*at)
        host_finding("a page is mapped over another");
    if (g_maps == FRAMES)
        return -12;
    g_map[g_maps].va = va;
    g_map[g_maps].flags = flags;
    g_map[g_maps++].pa = pa;
    *at = (u16)g_maps;
    return 0;
}
/* The loader asks only for a place that it is going to write to. */
uint64_t vmm_resolve(uint64_t as, uint64_t va) {
    if (as != AS || !g_as)
        host_finding("an address space that is not there");
    u16 at = *slot(va & ~4095ull);
    if (at && !(g_map[at - 1].flags & VMM_RW))
        host_finding("a relocation in a page that cannot be written");
    return at ? g_map[at - 1].pa : 0;
}
void vmm_destroy_address_space(uint64_t as) {
    if (as != AS || !g_as)
        host_finding("an address space is given back twice");
    g_as = 0;
    for (u32 i = 0; i < g_maps; i++)
        ptnode_free((void *)(uintptr_t)g_map[i].pa);
    ptnode_free((void *)(uintptr_t)g_map[FRAMES].pa);
}
uint64_t pmm_total_page_count(void) { return 1u << 18; }   /* 1 GB, or the end of memory is never met */
uint64_t swap_disk_pages(void) { return 0; }
uint64_t ktime_mono_ns(void) { return 0; }
int sched_breathe(uint64_t *since) { (void)since; return ++g_breaths == g_failio * 8u; }   /* killed: give up */
int  rg_mem_charge(struct rgroup *g, uint64_t pages) { (void)g; g_charged += pages; return 0; }
void rg_mem_uncharge(struct rgroup *g, uint64_t pages) { (void)g; g_charged -= pages; }
void vdso_map_user(uint64_t as) { (void)as; }
void metric_page_map_user(uint64_t as) { (void)as; }
uint64_t aslr_random(void) { return g_rnd = g_rnd * 6364136223846793005ull + 1442695040888963407ull; }

/* --- the interpreter's file ------------------------------------------------ */
int vfs_open_want(cap_t cap, int mnt, const char *path, int want, struct vfs_file *out) {
    (void)cap; (void)mnt; (void)want;
    memset(out, 0, sizeof *out);
    out->size = g_ldlen;
    return strlen(path) ? 0 : -2;
}
int vfs_run_ok(unsigned prof, const char *path) { (void)prof; (void)strlen(path); return 0; }
int vfs_read(cap_t cap, const struct vfs_file *f, uint64_t off, void *to, uint32_t n) {
    (void)cap;
    if (++g_reads == g_failio)
        return -5;
    if (off >= f->size)
        return 0;
    if (n > f->size - off)
        n = (u32)(f->size - off);
    memcpy(to, g_ld + off, n);
    return (int)n;
}
int vfs_default_mnt(void) { return 0; }
int tc_open(cap_t cap, const struct vfs_file *f, struct mm *own, struct tc_ref *out) {
    (void)cap; (void)f; (void)own; (void)out;
    return -2;                                             /* not in the cache: copy */
}
uint64_t tc_page(const struct tc_ref *r, uint32_t pg) { (void)r; (void)pg; return 0; }

/* --- elf_load_args makes a process; it is not run here ----------------------- */
struct mm *mm_create(uint64_t cr3) { (void)cr3; return 0; }
void mm_put(struct mm *mm) { (void)mm; }
struct tcb *sched_create_user(const char *name, uint64_t rip, uint64_t sp) { (void)name; (void)rip; (void)sp; return 0; }
cap_t cap_create(struct cap_table *t, uint32_t type, uint64_t id, uint32_t rights) {
    (void)t; (void)type; (void)id; (void)rights;
    return 0;
}

/* --- a run ------------------------------------------------------------------ */
/* What the loader looks at: the headers, and what the headers of kind 2 (dynamic) and 3 (interpreter) point to. */
static void looked_at(u32 at, u32 len) {
    Elf64_Ehdr eh;
    if (len < sizeof eh)
        return;
    memcpy(&eh, g_disk + at, sizeof eh);
    host_read(at, sizeof eh);
    for (u32 i = 0; i < eh.e_phnum && i < 32; i++) {
        Elf64_Phdr ph;
        u64 o = eh.e_phoff + (u64)i * eh.e_phentsize;
        if (o > len || len - o < sizeof ph)
            return;
        memcpy(&ph, g_disk + at + o, sizeof ph);
        host_read(at + o, sizeof ph);
        if ((ph.p_type == PT_DYNAMIC || ph.p_type == PT_INTERP) && ph.p_offset < len) {
            u64 n = len - ph.p_offset;
            host_read(at + ph.p_offset, n < ph.p_filesz ? n : ph.p_filesz);
        }
    }
    for (u32 i = 0; i < eh.e_shnum && i < 32; i++) {        /* the relocations; the kernel finds them by address */
        Elf64_Shdr sh;
        u64 o = eh.e_shoff + (u64)i * sizeof sh;
        if (o > len || len - o < sizeof sh)
            return;
        memcpy(&sh, g_disk + at + o, sizeof sh);
        if (sh.sh_type == SHT_RELA && sh.sh_offset < len && sh.sh_size <= len - sh.sh_offset)
            host_read(at + sh.sh_offset, sh.sh_size);
    }
}

static void build(const u8 *prog, u32 n, const struct exec_args *args, const struct elf_fs *fs) {
    u64 as = 0, entry = 0, rsp = 0;
    struct user_layout lay;
    g_charged = 0;
    int r = elf_build_image(prog, n, "prog", args, fs, &as, &entry, &rsp, &lay);
    if (r != ELF_OK) {
        if (r > 0)
            host_finding("a result that is no error");
        if (g_as)
            host_finding("an address space is left behind");
        if (g_charged)
            host_finding("the group stays charged");
        return;
    }
    if (as != AS || !g_as)
        host_finding("success without an address space");
    if (g_charged != lay.pages)
        host_finding("the group is charged another number of pages");
    if (rsp & 15)
        host_finding("the stack is not aligned");
    if (rsp >= lay.stack_top || lay.stack_top > USER_STACK_TOP || !vmm_resolve(as, rsp))
        host_finding("the stack is not there");
    vmm_destroy_address_space(as);
    rg_mem_uncharge(0, lay.pages);
}

void t_run(const struct input *in) {
    static const char blob[] = "one\0\0three\0A=1";
    struct exec_args args = { blob, sizeof blob, 3, 1 }, odd = { blob, sizeof blob, 20, 12 };
    struct elf_fs fs = { .cap = 1, .mnt = 0, .prof = 1 };
    u32 len[2];
    if (g_size < 8)
        return;
    memcpy(len, g_disk, 8);
    host_read(0, 8);
    if (len[0] > g_size - 8)
        len[0] = g_size - 8;
    if (len[1] > g_size - 8 - len[0])
        len[1] = g_size - 8 - len[0];
    u8 *prog = malloc(len[0] ? len[0] : 1), *ld = malloc(len[1] ? len[1] : 1);
    if (!prog || !ld)
        abort();
    memcpy(prog, g_disk + 8, len[0]);
    memcpy(ld, g_disk + 8 + len[0], len[1]);
    looked_at(8, len[0]);
    looked_at(8 + len[0], len[1]);
    g_ld = ld;
    g_ldlen = len[1];
    g_rnd = 7;
    g_reads = g_breaths = g_frames = g_as = 0;
    g_failio = in->fail_io;
    build(prog, len[0], 0, 0);
    host_call();
    build(prog, len[0], &args, &fs);
    host_call();
    g_rnd = ~0ull / 3;
    build(prog, len[0], &odd, &fs);
    free(prog);
    free(ld);
}
