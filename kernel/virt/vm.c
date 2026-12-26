/* kernel/virt/vm.c -- DDR-1249 9.2: what guests on AMD-V and on VT-x share, so
 * that one rule holds for both: what CPUID shows, which MSRs there are, and the
 * registers that neither processor switches. */
#include <stdint.h>
#include <string.h>
#include "guest.h"
#include "errno.h"
#include "kheap.h"
#include "sched.h"
#include "cpu_mitigations.h"       /* cpu_rdmsr, cpu_wrmsr */

#define CR4_OSXSAVE (1u << 18)
#define PAT_RESET   0x0007040600070406ull

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static const struct vm_side *side(void) {
    static const struct vm_side *g_side;
    const struct vm_side *s = __atomic_load_n(&g_side, __ATOMIC_ACQUIRE);
    if (!s) {
        s = svm_side.usable() ? &svm_side : vmx_side.usable() ? &vmx_side : 0;
        __atomic_store_n(&g_side, s, __ATOMIC_RELEASE);
    }
    return s;
}
unsigned vm_kind(void) {
    const struct vm_side *s = side();
    return s ? s->kind : 0;
}
uint64_t vm_leaf_flags(void) {
    return side()->leaf;
}
int vm_always_paged(void) {
    return side()->always_paged();
}

int vm_why(struct vm_run *r, uint32_t why, uint64_t addr, uint64_t code) {
    r->why = why;
    r->addr = addr;
    r->code = code;
    return 0;
}

/* The bits of MXCSR that the processor has. Loading others is a #GP here. */
static uint32_t mxcsr_mask(void) {
    uint8_t a[512] __attribute__((aligned(16)));
    memset(a, 0, sizeof a);
    __asm__ volatile("fxsave64 (%0)" :: "r"(a) : "memory");
    uint32_t m;
    memcpy(&m, a + 28, sizeof m);
    return m ? m : 0xFFBFu;
}

/* Behind an IN whose answer has come. Between begin and end. */
static void go_past_in(struct vm *v) {
    if (v->past_in)
        side()->past_in(v);
    v->past_in = 0;
}

int vm_set(struct vm *v, const struct vm_state *s) {
    if (side()->begin(v))
        return -ENODEV;
    memcpy(v->gpr, s->gpr, sizeof v->gpr);
    memcpy(v->dr, s->dr, sizeof v->dr);
    memcpy(v->fpu, s->fpu, sizeof v->fpu);
    uint32_t mx;
    memcpy(&mx, v->fpu + 24, sizeof mx);
    mx &= mxcsr_mask();                                                     /* GV12 */
    memcpy(v->fpu + 24, &mx, sizeof mx);
    side()->set(v, s);
    side()->reg(v, R_TSC, 1, s->tsc - rdtsc());
    v->irq = s->irq >= 32 && s->irq < 256 ? s->irq : 0;
    v->in_size = v->past_in = 0;    /* rip stands on the IN: it asks again */
    side()->end(v);
    return 0;
}

int vm_get(struct vm *v, struct vm_state *s) {
    if (side()->begin(v))
        return -ENODEV;
    go_past_in(v);
    memset(s, 0, sizeof *s);
    memcpy(s->gpr, v->gpr, sizeof v->gpr);
    memcpy(s->dr, v->dr, sizeof v->dr);
    memcpy(s->fpu, v->fpu, sizeof v->fpu);
    side()->get(v, s);
    s->tsc = rdtsc() + side()->reg(v, R_TSC, 0, 0);
    s->irq = v->irq;
    side()->end(v);
    return 0;
}

/* Power-on, but at 0:7C00, where a firmware jumps to a boot sector. */
int vm_init_guest(struct vm *v) {
    if (side()->init(v))
        return -ENOMEM;
    struct vm_state *s = kmalloc(sizeof *s);
    if (!s)
        return -ENOMEM;
    memset(s, 0, sizeof *s);
    const struct vm_seg data = { 0, 0x93, 0xFFFF, 0 };
    s->es = s->ss = s->ds = s->fs = s->gs = s->cs = data;
    s->cs.attr = 0x9B;
    s->gdt.limit = s->idt.limit = 0xFFFF;
    s->ldt = (struct vm_seg){ 0, 0x82, 0xFFFF, 0 };
    s->tr = (struct vm_seg){ 0, 0x8B, 0xFFFF, 0 };
    s->rip = 0x7C00;
    s->rflags = 2;
    s->cr0 = 0x10;
    s->dr6 = 0xFFFF0FF0u;
    s->dr7 = 0x400;
    s->pat = PAT_RESET;
    s->fpu[0] = 0x7F; s->fpu[1] = 0x03;             /* FCW after FNINIT */
    s->fpu[24] = 0x80; s->fpu[25] = 0x1F;           /* MXCSR */
    int rc = vm_set(v, s);
    kfree(s);
    return rc;
}

int vm_confines(struct vm *v, uint64_t at) {
    struct vm_run r;
    struct vm_state *s = kmalloc(sizeof *s);
    if (!s)
        return -ENOMEM;
    int rc = vm_get(v, s);
    s->cs.base = at;
    s->rip = 0;
    if (!rc)
        rc = vm_set(v, s);
    kfree(s);
    if (rc)
        return rc;
    while ((rc = vm_turn(v, &r)) > 0)
        __asm__ volatile("sti; nop; cli" ::: "memory");
    return rc ? rc : r.why == VM_X_IO;
}

void vm_keep_paging(struct vm *v) {
    v->paged = 1;
    side()->keep_paging(v);
}

/* The value of an IN of `size` bytes: AL and AX keep the rest of RAX. */
void vm_answer(struct vm *v, uint32_t value) {
    uint64_t rax = v->gpr[RAX];
    if (v->in_size == 4)
        rax = value;
    else if (v->in_size == 2)
        rax = (rax & ~0xFFFFull) | (value & 0xFFFFu);
    else
        rax = (rax & ~0xFFull) | (value & 0xFFu);
    v->gpr[RAX] = rax;
    v->past_in = 1;
    v->in_size = 0;
}

static int canonical(uint64_t a) {
    return (uint64_t)((int64_t)(a << 16) >> 16) == a;
}

/* The guest's own MSRs. 0, or -1 for a #GP. */
static int msr(struct vm *v, uint32_t n, int write, uint64_t *val) {
    uint64_t (*reg)(struct vm *, enum vm_reg, int, uint64_t) = side()->reg;
    enum vm_reg at;
    int addr = 0;
    switch (n) {
    case 0x10:                                      /* TSC */
        if (write) reg(v, R_TSC, 1, *val - rdtsc());
        else       *val = rdtsc() + reg(v, R_TSC, 0, 0);
        return 0;
    case 0x1B:                                      /* APIC_BASE: the boot CPU, no APIC */
        if (!write) *val = 0xFEE00100u;
        return write ? -1 : 0;
    case MSR_EFER_: {
        uint64_t have = reg(v, R_EFER, 0, 0);
        if (!write) {
            *val = have;
            return 0;
        }
        uint64_t may = EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE;
        if ((*val & ~may) || (((*val ^ have) & EFER_LME) && (reg(v, R_CR0, 0, 0) & CR0_PG)))
            return -1;
        reg(v, R_EFER, 1, (*val & ~EFER_LMA) | (have & EFER_LMA));
        return 0;
    }
    case 0x277:                                     /* PAT */
        for (int i = 0; write && i < 64; i += 8) {
            unsigned t = (unsigned)(*val >> i) & 0xFFu;
            if (t > 7 || t == 2 || t == 3)
                return -1;
        }
        at = R_PAT;
        break;
    case 0x174:       at = R_SYS_CS;  break;
    case 0x175:       at = R_SYS_ESP; addr = 1; break;
    case 0x176:       at = R_SYS_EIP; addr = 1; break;
    case 0xC0000081u: at = R_STAR;    break;
    case 0xC0000082u: at = R_LSTAR;   addr = 1; break;
    case 0xC0000083u: at = R_CSTAR;   addr = 1; break;
    case 0xC0000084u: at = R_SFMASK;  break;
    case 0xC0000100u: at = R_FS;      addr = 1; break;
    case 0xC0000101u: at = R_GS;      addr = 1; break;
    case 0xC0000102u: at = R_KGS;     addr = 1; break;
    default:                                                                /* GV10 */
        return -1;
    }
    if (!write)
        *val = reg(v, at, 0, 0);
    else if (addr && !canonical(*val))
        return -1;
    else
        reg(v, at, 1, *val);
    return 0;
}

int vm_msr(struct vm *v, int write) {
    uint64_t val = (v->gpr[RDX] << 32) | (uint32_t)v->gpr[RAX];
    if (msr(v, (uint32_t)v->gpr[RCX], write, &val))
        return -1;
    if (!write) {
        v->gpr[RAX] = (uint32_t)val;
        v->gpr[RDX] = val >> 32;
    }
    return 0;
}

/* What a guest sees of the processor: only what works in one. */
void vm_cpuid(struct vm *v) {
    uint32_t leaf = (uint32_t)v->gpr[RAX], sub = (uint32_t)v->gpr[RCX], r[4];
    cpu_cpuid(leaf, sub, &r[0], &r[1], &r[2], &r[3]);
    switch (leaf) {
    case 0:
        if (r[0] > 7) r[0] = 7;
        break;
    case 1:
        r[1] = (r[1] & 0xFF00u) | 1u << 16;         /* CLFLUSH size, one processor, number 0 */
        r[2] = (r[2] & VM_CPU_1C_ONLY) | 1u << 31;  /* a hypervisor */
        r[3] &= ~VM_CPU_1D_HIDE;
        break;
    case 7:
        r[0] = 0;
        r[1] = sub ? 0 : r[1] & VM_CPU_7B_ONLY;
        r[2] = r[3] = 0;
        break;
    case 0x40000000u:
        r[0] = leaf;
        memcpy(&r[1], "PradyosGuest", 12);
        break;
    case 0x80000000u:
        if (r[0] > 0x80000008u) r[0] = 0x80000008u;
        break;
    case 0x80000001u:
        r[2] &= VM_CPU_X1C_ONLY;
        r[3] &= ~VM_CPU_X1D_HIDE;
        break;
    case 0x80000002u: case 0x80000003u: case 0x80000004u:
        break;
    case 0x80000008u:
        r[1] = r[2] = r[3] = 0;
        break;
    default:
        r[0] = r[1] = r[2] = r[3] = 0;
    }
    v->gpr[RAX] = r[0];
    v->gpr[RBX] = r[1];
    v->gpr[RCX] = r[2];
    v->gpr[RDX] = r[3];
}

int vm_turn(struct vm *v, struct vm_run *r) {
    if (side()->begin(v))
        return vm_why(r, VM_X_FAIL, 0, VM_F_OFF);
    go_past_in(v);
    /* The guest's x87 and SSE. With XSAVE the rest is out of its reach only
     * while XCR0 does not have it (section 4). */
    uint64_t cr4;
    uint32_t xlo = 0, xhi = 0;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    sched_fpu_over_suspend(0);
    if (cr4 & CR4_OSXSAVE) {
        __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
        __asm__ volatile("xsetbv" :: "c"(0), "a"(3u), "d"(0u));             /* GV9 */
    }
    __asm__ volatile("fxrstor64 (%0)" :: "r"(v->fpu) : "memory");
    __asm__ volatile("mov %0, %%dr0; mov %1, %%dr1; mov %2, %%dr2; mov %3, %%dr3"
                     :: "r"(v->dr[0]), "r"(v->dr[1]), "r"(v->dr[2]), "r"(v->dr[3]));

    uint64_t refused = side()->enter(v);

    __asm__ volatile("mov %%dr0, %0; mov %%dr1, %1; mov %%dr2, %2; mov %%dr3, %3"
                     : "=r"(v->dr[0]), "=r"(v->dr[1]), "=r"(v->dr[2]), "=r"(v->dr[3]));
    __asm__ volatile("mov %0, %%dr0; mov %0, %%dr1; mov %0, %%dr2; mov %0, %%dr3" :: "r"(0ull));
    __asm__ volatile("fxsave64 (%0)" :: "r"(v->fpu) : "memory");
    if (cr4 & CR4_OSXSAVE)
        __asm__ volatile("xsetbv" :: "c"(0), "a"(xlo), "d"(xhi));
    sched_fpu_over_suspend(1);                                              /* GV8 */

    int rc = refused ? vm_why(r, VM_X_FAIL, 0, refused) : side()->leave(v, r);
    side()->end(v);
    if (rc == VM_WANTS_PAGE)        /* only now: making one may wait for a disk */
        rc = vm_page(v, v->want, 1) ? 1 : -ENOMEM;
    return rc;
}
