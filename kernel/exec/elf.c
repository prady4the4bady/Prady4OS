/* kernel/exec/elf.c — static ELF64 loader with W^X (Phase 5a, ADR-021).
 *
 * The image is copied into freshly allocated physical frames through the kernel
 * identity map, then mapped into the new process address space with permissions
 * derived from each PT_LOAD's p_flags. The kernel writes file bytes via the
 * frame's physical (identity) address, so a text segment can be populated even
 * though its user mapping is read-execute only — no page is ever writable and
 * executable at once.
 *
 * DDR-1189 Amendment 2 (C1.6 P2): an ET_DYN without PT_INTERP (a static PIE)
 * loads at a random base, and its R_X86_64_RELATIVE relocations are applied
 * here, each target checked first: aligned, and inside a writable PT_LOAD, so
 * the loader never writes to text (L1).
 *
 * DDR-1189 Amendment 3 (C1.6 P3a-3): an image with PT_INTERP gets its
 * interpreter mapped too, page by page from the file, at a random base in
 * [USER_PIE_TOP, USER_IMAGE_TOP). The kernel then relocates nothing: the
 * interpreter relocates itself and the program. AT_BASE is the interpreter's
 * bias, the other auxv entries describe the program, and the entry is the
 * interpreter's.
 */
#include "elf.h"
#include "vmm.h"
#include "kheap.h"
#include "pmm.h"
#include "sched.h"
#include "mm.h"           /* DDR-1181 */
#include "rgroup.h"       /* DDR-1225 §13.3 */
#include "cred.h"         /* DAC_X */
#include "swap.h"         /* DDR-1267: swap_disk_pages */
#include "textcache.h"    /* DDR-1189 A6.2: shared interpreter text */
#include "errno.h"
#include "cap.h"
#include "syscall.h"
#include "string.h"
#include "vfs.h"        /* FS_RES_ID + vfs_default_mnt for the 5b FS grant */
#include "vdso_page.h"  /* vdso_map_user — read-only clock page (IMP-C) */
#include "metric_page.h" /* metric_page_map_user — sealed objective root (DDR-795) */
#include "aslr.h"        /* DDR-1189 A1 P1-4: aslr_random */

/* --- ELF64 on-disk format (System V gABI; a public spec, clean-room) -------- */

struct elf64_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed));

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed));

_Static_assert(sizeof(struct elf64_ehdr) == 64, "Elf64_Ehdr must be 64 bytes");
_Static_assert(sizeof(struct elf64_phdr) == 56, "Elf64_Phdr must be 56 bytes");

#define ET_EXEC      2
#define ET_DYN       3
#define EM_X86_64    62
#define PT_LOAD      1
#define PT_DYNAMIC   2
#define PT_INTERP    3
#define PF_X         0x1
#define PF_W         0x2
#define PF_R         0x4

#define ELFCLASS64   2
#define ELFDATA2LSB  1
#define EV_CURRENT   1

#define AT_NULL      0
#define AT_PHDR      3
#define AT_PHENT     4
#define AT_PHNUM     5
#define AT_PAGESZ    6
#define AT_BASE      7
#define AT_ENTRY     9
#define AT_RANDOM   25

/* PT_DYNAMIC tags and relocation types P2 reads (DDR-1189 A2 P2-2). */
#define DT_NULL      0
#define DT_NEEDED    1
#define DT_PLTRELSZ  2
#define DT_RELA      7
#define DT_RELASZ    8
#define DT_RELAENT   9
#define DT_REL      17
#define DT_RELSZ    18
#define DT_JMPREL   23
#define DT_RELRSZ   35
#define DT_RELR     36
#define R_X86_64_NONE     0
#define R_X86_64_RELATIVE 8

struct elf64_rela {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
};
_Static_assert(sizeof(struct elf64_rela) == 24, "Elf64_Rela must be 24 bytes");

/* --- user address-space layout (PML4 slot 1: [512 GiB, 1 TiB), per ADR-021) - */
#define USER_MIN         0x8000000000ull            /* 512 GiB                  */
#define USER_MAX         0x10000000000ull           /* 1 TiB                    */
/* ADR-038: USER_STACK_TOP / _SIZE / _BOT now live in vmm.h, because the #PF
 * growth path needs the SAME range test this loader maps against. Defining them
 * in two places is the mirrored-definition bug class (DDR-822/825): the two
 * copies drift and the guard silently stops being a guard. One definition. */

/* DDR-1189 A2 P2-1: the image bounds (vmm.h) and how they relate. */
_Static_assert(USER_IMAGE_TOP <= VMM_MMAP_BASE, "images end below the mmap arena");
_Static_assert(USER_IMAGE_TOP <= USER_STACK_LOWEST_BOT - PAGE_SIZE,
               "images end below every stack window and its guard page");
_Static_assert(USER_PIE_BASE + USER_PIE_ASLR_PAGES * PAGE_SIZE <= USER_PIE_TOP,
               "every drawn PIE base is below USER_PIE_TOP");
_Static_assert(USER_PIE_TOP <= USER_IMAGE_TOP, "the PIE window is inside the image window");
/* DDR-1189 A3 P3a-3: the interpreter's base is drawn in the first 1 GiB of
 * [USER_PIE_TOP, USER_IMAGE_TOP), 18 bits (L3). */
_Static_assert(USER_PIE_TOP + USER_PIE_ASLR_PAGES * PAGE_SIZE <= USER_IMAGE_TOP,
               "every drawn interpreter base is below USER_IMAGE_TOP");
#define INTERP_PATH_MAX 256       /* PATH_MAX of sys_exec.c, NUL included */

static inline uint64_t page_down(uint64_t x) { return x & ~((uint64_t)PAGE_SIZE - 1); }
static inline uint64_t page_up(uint64_t x)   { return (x + PAGE_SIZE - 1) & ~((uint64_t)PAGE_SIZE - 1); }

static uint64_t kstrlen(const char *s) {
    uint64_t n = 0;
    while (s[n]) n++;
    return n;
}

/* Program header i. The table was checked to lie inside the image. */
static const struct elf64_phdr *elf_ph(const uint8_t *img,
                                       const struct elf64_ehdr *eh, uint16_t i) {
    return (const struct elf64_phdr *)(img + eh->e_phoff + (uint64_t)i * eh->e_phentsize);
}

/* The file offset of [va, va + len) (link addresses) when the file part of one
 * PT_LOAD holds all of it, else ~0. Every PT_LOAD's file range was checked. */
static uint64_t elf_va_to_off(const uint8_t *img, const struct elf64_ehdr *eh,
                              uint64_t va, uint64_t len) {
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = elf_ph(img, eh, i);
        if (ph->p_type != PT_LOAD || va < ph->p_vaddr)
            continue;
        uint64_t d = va - ph->p_vaddr;
        if (d <= ph->p_filesz && len <= ph->p_filesz - d)
            return ph->p_offset + d;
    }
    return ~0ull;
}

/* DDR-1189 A2 P2-3: 1 when the 8 bytes at `off` (a link address) lie inside a
 * writable PT_LOAD. A relocation anywhere else -- text, read-only data, or no
 * segment at all -- is refused, so the loader never writes to text (L1). */
static int elf_target_writable(const uint8_t *img, const struct elf64_ehdr *eh,
                               uint64_t off) {
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = elf_ph(img, eh, i);
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_W) || ph->p_memsz < 8)
            continue;
        if (off >= ph->p_vaddr && off - ph->p_vaddr <= ph->p_memsz - 8)
            return 1;
    }
    return 0;
}

/* DDR-1189 A2 P2-2 (Codex on #156): 1 when e_entry (a link address) lies inside
 * an executable PT_LOAD. */
static int elf_entry_exec(const uint8_t *img, const struct elf64_ehdr *eh) {
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = elf_ph(img, eh, i);
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X))
            continue;
        if (eh->e_entry >= ph->p_vaddr && eh->e_entry - ph->p_vaddr < ph->p_memsz)
            return 1;
    }
    return 0;
}

/* DDR-1189 A2 P2-2, P2-3: read PT_DYNAMIC, find the RELA table in the file and
 * check every entry, all before the address space exists, so a refusal has
 * written nothing. On success, out_off and out_n give the table (n may be 0). */
static int elf_dyn_rela(const uint8_t *img, uint64_t image_len,
                        const struct elf64_ehdr *eh, const struct elf64_phdr *dynph,
                        uint64_t *out_off, uint64_t *out_n) {
    *out_off = 0;
    *out_n = 0;
    if (dynph->p_offset > image_len || dynph->p_filesz > image_len - dynph->p_offset)
        return ELF_E_DYN;
    uint64_t rela = 0, relasz = 0, relaent = sizeof(struct elf64_rela);
    int have_rela = 0;
    for (uint64_t o = 0; o + 16 <= dynph->p_filesz; o += 16) {
        uint64_t d[2];
        memcpy(d, img + dynph->p_offset + o, sizeof d);
        if (d[0] == DT_NULL)
            break;
        switch (d[0]) {
        case DT_NEEDED:            /* libraries are P3's */
        case DT_REL: case DT_RELSZ:
        case DT_RELR: case DT_RELRSZ:
            return ELF_E_DYN;
        case DT_JMPREL:            /* PLT relocations: a table this loader */
        case DT_PLTRELSZ:          /* does not read; empty (0) is accepted */
            if (d[1])
                return ELF_E_DYN;
            break;
        case DT_RELA:    rela = d[1]; have_rela = 1; break;
        case DT_RELASZ:  relasz = d[1]; break;
        case DT_RELAENT: relaent = d[1]; break;
        default: break;
        }
    }
    if (relaent != sizeof(struct elf64_rela) ||
        relasz % sizeof(struct elf64_rela) != 0 || (relasz && !have_rela))
        return ELF_E_DYN;
    if (relasz == 0)
        return ELF_OK;
    uint64_t off = elf_va_to_off(img, eh, rela, relasz);
    if (off == ~0ull)
        return ELF_E_DYN;
    uint64_t n = relasz / sizeof(struct elf64_rela), since = ktime_mono_ns();
    for (uint64_t k = 0; k < n; k++) {
        if (k % 16 == 0 && sched_breathe(&since))  /* DDR-1267 A2: each looks at every segment */
            return ELF_E_NOMEM;
        struct elf64_rela r;
        memcpy(&r, img + off + k * sizeof r, sizeof r);
        uint32_t type = (uint32_t)r.r_info;
        if (type == R_X86_64_NONE)
            continue;
        if (type != R_X86_64_RELATIVE || (r.r_info >> 32) != 0)
            return ELF_E_RELOC;
        if (r.r_offset & 7u)
            return ELF_E_RELOC;
        if (!elf_target_writable(img, eh, r.r_offset))
            return ELF_E_RELOC;
    }
    *out_off = off;
    *out_n = n;
    return ELF_OK;
}

/* Map one freshly zeroed user page into `as` at `va` with `flags`, copying any
 * overlapping file bytes first (via the frame's identity view): from `image`,
 * or with `vf` set from that file (DDR-1189 A3 P3a-3: the interpreter is read
 * page by page, never whole). ELF_OK; ELF_E_NOMEM; or ELF_E_INTERP when the
 * file could not be read. */
static int load_page(uint64_t as, uint64_t va, uint64_t flags,
                     const uint8_t *image, const struct vfs_file *vf, cap_t cap,
                     uint64_t seg_vaddr, uint64_t file_off, uint64_t file_sz) {
    void *frame = ptnode_alloc();                  /* zeroed -> BSS/padding is 0 */
    if (!frame)
        return ELF_E_NOMEM;
    uint64_t phys = (uint64_t)(uintptr_t)frame;

    /* Intersect this page [va, va+PAGE) with the file-backed part of the segment
     * [seg_vaddr, seg_vaddr+file_sz). */
    uint64_t copy_lo = va > seg_vaddr ? va : seg_vaddr;
    uint64_t seg_file_end = seg_vaddr + file_sz;
    uint64_t page_end = va + PAGE_SIZE;
    uint64_t copy_hi = page_end < seg_file_end ? page_end : seg_file_end;
    if (copy_hi > copy_lo) {
        uint64_t page_off = copy_lo - va;
        uint64_t seg_off  = copy_lo - seg_vaddr;
        if (vf) {
            uint32_t n = (uint32_t)(copy_hi - copy_lo);   /* at most one page */
            if (vfs_read(cap, vf, file_off + seg_off,
                         (uint8_t *)(uintptr_t)phys + page_off, n) != (int)n) {
                ptnode_free(frame);
                return ELF_E_INTERP;
            }
        } else {
            memcpy((uint8_t *)(uintptr_t)phys + page_off,
                   image + file_off + seg_off, (size_t)(copy_hi - copy_lo));
        }
    }

    if (vmm_map_in(as, va, phys, flags) != 0) {
        ptnode_free(frame);
        return ELF_E_NOMEM;
    }
    return ELF_OK;
}

/* The ELF header, and the program-header table inside the first `hdr_len`
 * bytes. */
static int elf_check_ehdr(const uint8_t *img, uint64_t hdr_len) {
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)img;
    if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F'  ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_ident[6] != EV_CURRENT)
        return ELF_E_MAGIC;
    if ((eh->e_type != ET_EXEC && eh->e_type != ET_DYN) || eh->e_machine != EM_X86_64)
        return ELF_E_MACHINE;
    if (eh->e_phentsize < sizeof(struct elf64_phdr) || eh->e_phnum == 0)
        return ELF_E_PHDR;
    /* program-header table fully inside the image */
    uint64_t ph_bytes = (uint64_t)eh->e_phnum * eh->e_phentsize;
    if (eh->e_phoff > hdr_len || ph_bytes > hdr_len - eh->e_phoff)
        return ELF_E_PHDR;
    return ELF_OK;
}

/* Pass 1, before anything is allocated: every PT_LOAD's file range (inside
 * `file_len`), W^X and extent; for ET_DYN, at most one PT_DYNAMIC; at most one
 * PT_INTERP (DDR-1189 A3 P3a-3; A2 refused it for ET_DYN, and ET_EXEC ignored
 * it). [*lo, *hi) is the page-rounded span, *hi == 0 when there is no PT_LOAD. */
static int elf_scan(const uint8_t *img, uint64_t file_len, const struct elf64_ehdr *eh,
                    const struct elf64_phdr **out_dyn, const struct elf64_phdr **out_interp,
                    uint64_t *out_lo, uint64_t *out_hi) {
    const int is_dyn = (eh->e_type == ET_DYN);
    const struct elf64_phdr *dynph = 0, *interp = 0;
    uint64_t lo = ~0ull, hi = 0;
    uint64_t prev_end = 0;                         /* page_up end of the last PT_LOAD */
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = elf_ph(img, eh, i);
        if (ph->p_type == PT_INTERP) {
            if (interp)
                return ELF_E_INTERP;
            interp = ph;
            continue;
        }
        if (is_dyn && ph->p_type == PT_DYNAMIC) {
            if (dynph)
                return ELF_E_DYN;
            dynph = ph;
            continue;
        }
        if (ph->p_type != PT_LOAD)
            continue;
        /* file range valid */
        if (ph->p_filesz > ph->p_memsz ||
            ph->p_offset > file_len || ph->p_filesz > file_len - ph->p_offset)
            return ELF_E_SEGMENT;
        /* W^X: never both writable and executable */
        if ((ph->p_flags & PF_W) && (ph->p_flags & PF_X))
            return ELF_E_WX;
        if (ph->p_memsz == 0)
            continue;
        /* both under 1 TiB, so the sum below cannot wrap */
        if (ph->p_vaddr > USER_MAX || ph->p_memsz > USER_MAX)
            return ELF_E_RANGE;
        uint64_t vstart = page_down(ph->p_vaddr);
        uint64_t vend   = page_up(ph->p_vaddr + ph->p_memsz);
        /* PT_LOADs ascend by p_vaddr (the gABI requires it) and share no page,
         * ET_EXEC and ET_DYN alike (CodeRabbit on #156). map_core replaces a
         * present leaf without a check, so a shared page would leak the earlier
         * frame, drop its bytes and take the later segment's permissions --
         * after the relocation-target and entry checks had read the earlier
         * segment's flags. */
        if (vstart < prev_end)
            return ELF_E_SEGMENT;
        prev_end = vend;
        if (vstart < lo) lo = vstart;
        if (vend > hi)   hi = vend;
    }
    *out_dyn = dynph;
    *out_interp = interp;
    *out_lo = lo;
    *out_hi = hi;
    return ELF_OK;
}

/* DDR-1267: 1 when the PT_LOADs have more pages than memory and swap together.
 * elf_scan has bounded every one of them. */
static int elf_never_fits(const uint8_t *img, const struct elf64_ehdr *eh) {
    uint64_t n = 0;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = elf_ph(img, eh, i);
        if (ph->p_type == PT_LOAD && ph->p_memsz)
            n += (page_up(ph->p_vaddr + ph->p_memsz) - page_down(ph->p_vaddr)) / PAGE_SIZE;
    }
    return n > pmm_total_page_count() + swap_disk_pages();
}

/* Map every PT_LOAD of `eh` at `bias` into `as`: from `img` (the whole file),
 * or with `vf` set page by page from that file. */
static int elf_map_loads(uint64_t as, const uint8_t *img, const struct elf64_ehdr *eh,
                         uint64_t bias, const struct vfs_file *vf, cap_t cap) {
    /* DDR-1189 A6.2 (call site 1): the interpreter's whole file-backed pages
     * of a segment without PF_W map the text cache's frames. */
    struct tc_ref tr;
    int use_tc = 0;
    if (vf) {
        int trc = tc_open(cap, vf, 0, &tr);
        if (trc == -EIO)
            return ELF_E_INTERP;
        use_tc = trc == 0;                         /* D9b: never */
    }
    uint64_t since = ktime_mono_ns();
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = elf_ph(img, eh, i);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
            continue;

        uint64_t flags = VMM_USER;                 /* present is added by map_core */
        if (ph->p_flags & PF_W) flags |= VMM_RW;
        if (!(ph->p_flags & PF_X)) flags |= VMM_NX;   /* W^X: only X stays executable */

        /* bias is page-aligned (a page-aligned base minus a page-aligned lo) */
        uint64_t vstart = page_down(ph->p_vaddr) + bias;
        uint64_t vend   = page_up(ph->p_vaddr + ph->p_memsz) + bias;
        int share = use_tc && !(ph->p_flags & PF_W) &&
                    ((ph->p_offset - ph->p_vaddr) & (PAGE_SIZE - 1)) == 0;
        uint64_t fs0 = ph->p_vaddr + bias, fs1 = fs0 + ph->p_filesz;
        for (uint64_t va = vstart; va < vend; va += PAGE_SIZE) {
            if (sched_breathe(&since))             /* DDR-1267: killed */
                return ELF_E_NOMEM;
            uint64_t f = 0;
            if (share && va >= fs0 && va + PAGE_SIZE <= fs1) {
                uint64_t pg = (ph->p_offset + (va - fs0)) / PAGE_SIZE;
                f = pg < tr.npages ? tc_page(&tr, (uint32_t)pg) : 0;
                if (f && vmm_map_in(as, va, f, flags) != 0) {
                    ptnode_free((void *)(uintptr_t)f);
                    return ELF_E_NOMEM;
                }
            }
            int rc = f ? ELF_OK : load_page(as, va, flags, img, vf, cap, ph->p_vaddr + bias,
                                            ph->p_offset, ph->p_filesz);
            if (rc != ELF_OK)
                return rc;
        }
    }
    return ELF_OK;
}

/* DDR-1225 §13.3: what the PT_LOADs of an image cost. */
static uint64_t elf_load_pages(const uint8_t *img, const struct elf64_ehdr *eh) {
    uint64_t n = 0;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = elf_ph(img, eh, i);
        if (ph->p_type == PT_LOAD && ph->p_memsz)
            n += rg_area_pages((page_up(ph->p_vaddr + ph->p_memsz) -
                                page_down(ph->p_vaddr)) / PAGE_SIZE);
    }
    return n;
}

/* A build that failed: what it took goes back, then the charge. */
static int build_undo(uint64_t as, struct rgroup *g, uint64_t pages, int rc) {
    if (as)
        vmm_destroy_address_space(as);
    rg_mem_uncharge(g, pages);
    return rc;
}

/* DDR-1189 A3 P3a-3: the interpreter named by `ip` in `img`, opened, its
 * header read into `hdr` (one zeroed page) and checked as an image is, and its
 * base drawn. Everything before the address space exists, so a refusal has
 * mapped nothing. */
static int elf_interp_open(const uint8_t *img, uint64_t image_len,
                           const struct elf64_phdr *ip, const struct elf_fs *fs,
                           struct vfs_file *ivf, uint8_t *hdr, uint64_t *out_bias) {
    if (!fs || fs->mnt < 0)
        return ELF_E_INTERP;                       /* a kernel spawn has no fs */
    if (ip->p_offset > image_len || ip->p_filesz > image_len - ip->p_offset ||
        ip->p_filesz < 2 || ip->p_filesz > INTERP_PATH_MAX)
        return ELF_E_INTERP;
    char path[INTERP_PATH_MAX];
    memcpy(path, img + ip->p_offset, (size_t)ip->p_filesz);
    if (path[0] != '/' || path[ip->p_filesz - 1] != 0)
        return ELF_E_INTERP;                       /* absolute, NUL-terminated */
    if (vfs_open_want((cap_t)fs->cap, fs->mnt, path, DAC_X, ivf) != 0 ||     /* K8: DAC_R */
        (fs->prof && vfs_run_ok(fs->prof, path) != 0) ||                     /* K34: 0 && */
        ivf->size == 0)
        return ELF_E_INTERP;
    uint32_t n = ivf->size < PAGE_SIZE ? (uint32_t)ivf->size : (uint32_t)PAGE_SIZE;
    if (n < sizeof(struct elf64_ehdr) || vfs_read((cap_t)fs->cap, ivf, 0, hdr, n) != (int)n)
        return ELF_E_INTERP;
    /* Its header and program headers lie in its first page (every linker puts
     * them at offset 64); its PT_LOAD file ranges are checked against its size. */
    int rc = elf_check_ehdr(hdr, n);
    if (rc != ELF_OK)
        return rc;
    const struct elf64_ehdr *ieh = (const struct elf64_ehdr *)hdr;
    if (ieh->e_type != ET_DYN)
        return ELF_E_INTERP;
    const struct elf64_phdr *idyn, *iinterp;
    uint64_t ilo, ihi;
    rc = elf_scan(hdr, ivf->size, ieh, &idyn, &iinterp, &ilo, &ihi);
    if (rc != ELF_OK)
        return rc;
    if (iinterp || ihi == 0)
        return ELF_E_INTERP;                       /* no interpreter of its own */
    if (!elf_entry_exec(hdr, ieh))
        return ELF_E_ENTRY;
    uint64_t base = USER_PIE_TOP + (aslr_random() & (USER_PIE_ASLR_PAGES - 1)) * PAGE_SIZE;
    if (ihi - ilo > USER_IMAGE_TOP - base)
        return ELF_E_RANGE;
    *out_bias = base - ilo;
    return ELF_OK;
}

int elf_build_image(const void *image, uint64_t image_len, const char *name,
                    const struct exec_args *args, const struct elf_fs *fs,
                    uint64_t *out_as, uint64_t *out_entry, uint64_t *out_rsp,
                    struct user_layout *out_lay) {
    if (!image || image_len < sizeof(struct elf64_ehdr) ||
        !out_as || !out_entry || !out_rsp || !out_lay)
        return ELF_E_ARGS;

    const uint8_t *img = (const uint8_t *)image;
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)image;
    int rc = elf_check_ehdr(img, image_len);
    if (rc != ELF_OK)
        return rc;
    uint64_t ph_bytes = (uint64_t)eh->e_phnum * eh->e_phentsize;

    const int is_dyn = (eh->e_type == ET_DYN);
    const struct elf64_phdr *dynph, *interp;
    uint64_t lo, hi;
    rc = elf_scan(img, image_len, eh, &dynph, &interp, &lo, &hi);
    if (rc != ELF_OK)
        return rc;

    /* DDR-1189 A2 P2-1: one bound for every image, [USER_MIN, USER_IMAGE_TOP),
     * clear of the surface, framebuffer and mmap windows and of every stack
     * window (CodeRabbit on #154), so an image loads or fails the same way
     * whatever the draws. An ET_DYN gets a random page-aligned base, 18 bits
     * within 1 GiB (L3), and must end at or below USER_PIE_TOP. */
    uint64_t bias = 0;
    if (hi != 0) {                                 /* at least one PT_LOAD */
        if (is_dyn) {
            uint64_t base = USER_PIE_BASE +
                (aslr_random() & (USER_PIE_ASLR_PAGES - 1)) * PAGE_SIZE;
            if (hi - lo > USER_PIE_TOP - base)
                return ELF_E_RANGE;
            bias = base - lo;
        } else if (lo < USER_MIN || hi > USER_IMAGE_TOP) {
            return ELF_E_RANGE;
        }
        /* A3 P3a-3: the interpreter window is above USER_PIE_TOP, and map_core
         * replaces a present leaf without a check, so a program that has an
         * interpreter ends at or below it (an ET_DYN already does). */
        if (interp && hi + bias > USER_PIE_TOP)
            return ELF_E_RANGE;
    }

    /* DDR-1189 A2 P2-2, P2-3: the relocation table, every entry checked. */
    uint64_t rela_off = 0, rela_n = 0;
    if (dynph && !interp) {                        /* A3: an interpreter relocates */
        int drc = elf_dyn_rela(img, image_len, eh, dynph, &rela_off, &rela_n);
        if (drc != ELF_OK)
            return drc;
    }

    /* DDR-1189 A2 P2-2 (Codex on #156): an ET_DYN's entry must lie in an
     * executable PT_LOAD. A shared object or a malformed PIE is then refused
     * with ENOEXEC here, before execve commits, instead of faulting after it. */
    if (is_dyn && !elf_entry_exec(img, eh))
        return ELF_E_ENTRY;

    /* DDR-1189 A3 P3a-3: the interpreter, opened and checked before the
     * address space exists. Its header page lives until it is mapped. */
    struct vfs_file ivf;
    uint8_t *ihdr = 0;
    uint64_t ibias = 0, ientry = 0;
    if (interp) {
        ihdr = (uint8_t *)ptnode_alloc();
        if (!ihdr)
            return ELF_E_NOMEM;
        rc = elf_interp_open(img, image_len, interp, fs, &ivf, ihdr, &ibias);
        if (rc != ELF_OK) {
            ptnode_free(ihdr);
            return rc;
        }
        ientry = ((const struct elf64_ehdr *)ihdr)->e_entry + ibias;
    }

    /* DDR-1225 §13.3: all of the new image at once, before any of it is taken.
     * In execve the old one is still there, and is given back after the switch. */
    struct rgroup *g = rg_of(current_thread);
    uint64_t pages = RG_PROC_PAGES + USER_STACK_EAGER_PAGES + elf_load_pages(img, eh);
    if (interp)
        pages += elf_load_pages(ihdr, (const struct elf64_ehdr *)ihdr);
    uint64_t as = 0;
    if (elf_never_fits(img, eh) ||                 /* DDR-1267 */
        (ihdr && elf_never_fits(ihdr, (const struct elf64_ehdr *)ihdr)))
        rc = ELF_E_NOMEM;
    else
        rc = rg_mem_charge(g, pages) < 0 ? ELF_E_NOMEM : ELF_OK;     /* B15 */
    if (rc == ELF_OK) {
        as = vmm_new_address_space();
        if (!as)
            rc = build_undo(0, g, pages, ELF_E_NOMEM);
    }
    if (rc != ELF_OK) {
        if (ihdr)
            ptnode_free(ihdr);
        return rc;
    }

    rc = elf_map_loads(as, img, eh, bias, 0, 0);
    if (rc == ELF_OK && interp)
        rc = elf_map_loads(as, ihdr, (const struct elf64_ehdr *)ihdr, ibias, &ivf,
                           (cap_t)fs->cap);
    if (ihdr)
        ptnode_free(ihdr);

    /* DDR-1189 A2 P2-3: apply R_X86_64_RELATIVE. Each target was checked to be
     * 8-aligned inside a writable PT_LOAD, so it sits in one private, freshly
     * mapped frame; the write goes through that frame's identity view, as
     * load_page copies file bytes (the new address space is not current). */
    for (uint64_t k = 0; k < rela_n && rc == ELF_OK; k++) {
        struct elf64_rela r;
        memcpy(&r, img + rela_off + k * sizeof r, sizeof r);
        if ((uint32_t)r.r_info == R_X86_64_NONE)
            continue;
        uint64_t va = r.r_offset + bias;
        uint64_t phys = vmm_resolve(as, va);
        if (!phys) {
            rc = ELF_E_RELOC;
            break;
        }
        *(uint64_t *)(uintptr_t)(phys + (va & (PAGE_SIZE - 1))) = bias + (uint64_t)r.r_addend;
    }

    if (rc != ELF_OK)
        return build_undo(as, g, pages, rc);

    /* DDR-1189 A2 P2-4: AT_PHDR when the file part of a PT_LOAD holds the
     * program headers, else AT_PHDR and AT_PHNUM stay 0. ET_DYN, and (A3
     * P3a-3) any image with an interpreter, which reads them to find it. */
    const uint64_t aux_bias = bias;    /* AT_PHDR and AT_ENTRY carry the bias */
    const int aux_prog = is_dyn || interp != 0;
    uint64_t at_phdr = 0, at_phnum = 0;
    if (aux_prog) {
        for (uint16_t i = 0; i < eh->e_phnum; i++) {
            const struct elf64_phdr *ph = elf_ph(img, eh, i);
            if (ph->p_type != PT_LOAD || eh->e_phoff < ph->p_offset)
                continue;
            uint64_t d = eh->e_phoff - ph->p_offset;
            if (d <= ph->p_filesz && ph_bytes <= ph->p_filesz - d) {
                at_phdr = ph->p_vaddr + d + aux_bias;
                at_phnum = eh->e_phnum;
                break;
            }
        }
    }

    /* --- user stack: 8 MiB RW+NX, guard page below, SysV ABI initial frame --- */
    /* ADR-038: map ONLY the top page here; the rest of the 8 MiB is faulted in
     * on first touch (vmm_stack_fault, called from the #PF path). The eager loop
     * this replaces cost 2048 frames per process whether or not they were ever
     * touched — measured by DDR-943 driving pmmfree to 2096 of 28630, i.e. one
     * stack's headroom. The top page cannot be lazy: elf.c writes the SysV
     * initial frame (argc/argv/envp/auxv) into it just below, through its
     * identity view, before the thread ever runs. */
    /* DDR-1189 Amendment 1 (P1-2): this image's layout, 16 bits for the stack
     * top within 256 MiB and 18 bits for the mmap base within 1 GiB (L3).
     * Drawn before the caller's image is touched; aslr_random cannot fail. */
    struct user_layout lay;
    lay.stack_top = USER_STACK_TOP - (aslr_random() & (USER_STACK_ASLR_PAGES - 1)) * PAGE_SIZE;
    lay.mmap_base = VMM_MMAP_BASE + (aslr_random() & 0x3FFFFull) * PAGE_SIZE;
    lay.pages = pages;

    uint64_t top_phys = 0;
    for (uint64_t i = 0; i < USER_STACK_EAGER_PAGES; i++) {
        uint64_t va = lay.stack_top - (i + 1) * PAGE_SIZE;
        void *frame = ptnode_alloc();
        if (!frame)
            return build_undo(as, g, pages, ELF_E_NOMEM);
        uint64_t phys = (uint64_t)(uintptr_t)frame;
        if (vmm_map_in(as, va, phys, VMM_USER | VMM_RW | VMM_NX) != 0) {
            ptnode_free(frame);
            return build_undo(as, g, pages, ELF_E_NOMEM);
        }
        if (i == 0)
            top_phys = phys;              /* the SysV initial frame lives here */
    }
    /* the guard page, the one just below lay.stack_top - USER_STACK_SIZE, is
     * left unmapped. */

    /* Build argc/argv/envp/auxv in the top stack page via its identity view.
     * Pointers stored in the frame are USER virtual addresses. */
    uint8_t *kp = (uint8_t *)(uintptr_t)top_phys;
    uint64_t top_uva = lay.stack_top - PAGE_SIZE;
    const char *prog = name ? name : "prog";
    uint64_t nlen = kstrlen(prog) + 1;

    uint64_t sp = PAGE_SIZE;

    /* DDR-1032: lay the marshalled strings down first and remember each one's
     * USER virtual address, then build the pointer arrays above them. With no
     * args this reduces to exactly the previous frame -- argc=1, argv[0]=path --
     * which is why every existing probe keeps booting unchanged. */
    uint64_t uva[EXEC_ARG_MAX_ENTRIES];
    unsigned nstr = 0;
    unsigned nargc, nenvc;

    if (args && args->argc && args->blob &&
        (unsigned)(args->argc + args->envc) <= EXEC_ARG_MAX_ENTRIES &&
        args->blob_len <= EXEC_ARG_MAX_BYTES) {
        sp -= args->blob_len;
        memcpy(kp + sp, args->blob, (size_t)args->blob_len);
        /* Walk the copy, not the source: the offsets are identical and this
         * cannot run off the end, because blob_len bounds it. */
        uint64_t base = sp;
        for (uint32_t o = 0; o < args->blob_len && nstr < EXEC_ARG_MAX_ENTRIES; ) {
            uva[nstr++] = top_uva + base + o;
            while (o < args->blob_len && kp[base + o]) o++;
            o++;                                   /* step over the NUL */
        }
        nargc = args->argc;
        nenvc = args->envc;
        if (nargc + nenvc > nstr) {                /* blob short of its own counts */
            nargc = nstr; nenvc = 0;
        }
    } else {
        sp -= nlen;
        memcpy(kp + sp, prog, (size_t)nlen);
        uva[0] = top_uva + sp;
        nstr = 1; nargc = 1; nenvc = 0;
    }
    sp &= ~15ull;                                  /* 16-align the structure end */

    /* DDR-1232 P3: AT_RANDOM. musl makes its canary from the first eight bytes
     * and the value its heap checks itself with from the others. */
    sp -= 16;
    *(uint64_t *)(kp + sp) = aslr_random();        /* PR2: 1 */
    *(uint64_t *)(kp + sp + 8) = aslr_random();    /* PR2: 1 */
    const uint64_t rnd_uva = top_uva + sp;

    /* The frame is 9 fixed slots (6 auxv + 2 terminators + argc) plus one per
     * string. Each is 8 bytes, so RSP lands 16-aligned only when that TOTAL is
     * EVEN -- pad one slot when it is odd. The pad goes first, at the highest
     * address, where nothing reads it.
     *
     * The first fixed frame was 7+1+0 = 8, already even, which is why no pad ever
     * existed and why getting this backwards was easy: the first draft padded on
     * EVEN and shipped a misaligned stack for argc=3/envc=1 (11 slots). Nothing
     * in the assembly receiver can feel that, so `PRADYOS_ARGV_ALIGN` was added
     * to measure RSP at entry -- it read `bad`, which is how this was caught. */
    /* DDR-1189 A2 P2-4: an ET_DYN frame has 4 more auxv pairs, 8 slots, so the
     * parity this reads is the same. */
    /* A3 P3a-3: AT_BASE is one more pair (2 slots), so the parity holds. */
    const unsigned fixed = 9u + (aux_prog ? 8u : 0u) + (interp ? 2u : 0u);
    if (((fixed + nargc + nenvc) & 1u) != 0u) { sp -= 8; *(uint64_t *)(kp + sp) = 0; }

    /* push high->low so the final (lowest) slot is argc; RSP stays 16-aligned */
    sp -= 8; *(uint64_t *)(kp + sp) = 0;           /* auxv[1].val  (AT_NULL)     */
    sp -= 8; *(uint64_t *)(kp + sp) = AT_NULL;     /* auxv[1].type               */
    sp -= 8; *(uint64_t *)(kp + sp) = PAGE_SIZE;   /* auxv[0].val                */
    sp -= 8; *(uint64_t *)(kp + sp) = AT_PAGESZ;   /* auxv[0].type               */
    sp -= 8; *(uint64_t *)(kp + sp) = rnd_uva;     /* DDR-1232 P3 */
    sp -= 8; *(uint64_t *)(kp + sp) = AT_RANDOM;   /* PR1: 1, AT_IGNORE */
    if (interp) {                                  /* A3 P3a-3: the interpreter's bias */
        sp -= 8; *(uint64_t *)(kp + sp) = ibias;
        sp -= 8; *(uint64_t *)(kp + sp) = AT_BASE;
    }
    if (aux_prog) {                                /* ahead of AT_PAGESZ (P2-4)  */
        sp -= 8; *(uint64_t *)(kp + sp) = eh->e_entry + aux_bias;
        sp -= 8; *(uint64_t *)(kp + sp) = AT_ENTRY;
        sp -= 8; *(uint64_t *)(kp + sp) = at_phnum;
        sp -= 8; *(uint64_t *)(kp + sp) = AT_PHNUM;
        sp -= 8; *(uint64_t *)(kp + sp) = eh->e_phentsize;
        sp -= 8; *(uint64_t *)(kp + sp) = AT_PHENT;
        sp -= 8; *(uint64_t *)(kp + sp) = at_phdr;
        sp -= 8; *(uint64_t *)(kp + sp) = AT_PHDR;
    }
    sp -= 8; *(uint64_t *)(kp + sp) = 0;           /* envp terminator            */
    for (unsigned i = nenvc; i-- > 0; ) {
        sp -= 8; *(uint64_t *)(kp + sp) = uva[nargc + i];
    }
    sp -= 8; *(uint64_t *)(kp + sp) = 0;           /* argv terminator            */
    for (unsigned i = nargc; i-- > 0; ) {
        sp -= 8; *(uint64_t *)(kp + sp) = uva[i];
    }
    sp -= 8; *(uint64_t *)(kp + sp) = nargc;       /* argc                       */
    uint64_t user_rsp = top_uva + sp;

    vdso_map_user(as);          /* IMP-C: read-only vDSO clock page in every user AS */
    metric_page_map_user(as);   /* F#68/DDR-795: read-only sealed objective root */

    *out_as    = as;
    *out_entry = interp ? ientry : eh->e_entry + bias;   /* A3: the interpreter's */
    *out_rsp   = user_rsp;
    *out_lay   = lay;
    return ELF_OK;
}

int elf_load(const void *image, uint64_t image_len, const char *name,
             struct tcb **out) {
    /* DDR-1085: the pre-existing entry point, now one line. Passing 0 here is the
     * literal this function's body used to pass, so all 61 existing call sites
     * keep DDR-1032's "behave exactly as before" frame -- argc=1, argv[0]=name. */
    return elf_load_args(image, image_len, name, 0, out);
}

int elf_load_args(const void *image, uint64_t image_len, const char *name,
                  const struct exec_args *args, struct tcb **out) {
    if (!out)
        return ELF_E_ARGS;

    uint64_t as, entry, user_rsp;
    struct user_layout lay;
    int rc = elf_build_image(image, image_len, name, args, 0, &as, &entry, &user_rsp, &lay);
    if (rc != ELF_OK)
        return rc;

    const char *prog = name ? name : "prog";

    /* --- ready ring-3 thread ------------------------------------------------- */
    /* sched_create_user inserts a READY thread into the run ring immediately, so
     * mask interrupts until cr3/user_arg are set — otherwise a timer tick could
     * schedule it with cr3 == 0 (kernel master AS), where its user pages are not
     * mapped, and it would fault on the first ring-3 instruction. */
    /* DDR-1181: the mm that will own `as`, made before the thread exists so
     * the thread is never visible without one. */
    struct mm *mm = mm_create(as);
    if (!mm)
        return build_undo(as, rg_of(current_thread), lay.pages, ELF_E_NOMEM);
    mm->pages = lay.pages;             /* DDR-1225 §13.1: the caller's group is mm's */
    mm->stack_top = lay.stack_top;     /* DDR-1189 A1 P1-2 */
    mm->mmap_base = lay.mmap_base;
    mm->mmap_next = lay.mmap_base;
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    struct tcb *t = sched_create_user(prog, entry, user_rsp);
    if (t) {
        t->mm  = mm;
        t->cr3 = as;
        /* exactly one capability delivered in RDI: console display */
        t->user_arg = (uint64_t)cap_create(t->caps, RES_DEVICE, CONSOLE_RES_ID, CAP_DISPLAY);
        /* 5b (ADR-022): grant an FS capability + root mount so the fd-based file
         * syscalls (sys_open/read/...) can reach the VFS on this process's behalf. */
        t->fs_cap   = cap_create(t->caps, RES_FILE, FS_RES_ID, CAP_FS_READ | CAP_FS_WRITE);
        t->root_mnt = vfs_default_mnt();
    }
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");

    if (!t) {
        mm_put(mm);                    /* last ref: destroys `as` */
        return ELF_E_THREAD;
    }
    *out = t;
    return ELF_OK;
}
