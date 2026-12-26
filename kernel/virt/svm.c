/* kernel/virt/svm.c -- DDR-1249: guests on AMD-V with nested paging (AMD64
 * Architecture Programmer's Manual, volume 2, chapter 15 and appendix B/C).
 *
 * The guest's registers are in its VMCB, a page the processor reads and
 * writes, and in struct vm. Every exit comes back here; what is not handled
 * here is the monitor's. */
#include <stdint.h>
#include <string.h>
#include "svm.h"
#include "errno.h"
#include "kheap.h"
#include "pmm.h"
#include "sched.h"
#include "cpu_mitigations.h"       /* cpu_rdmsr, cpu_wrmsr */

/* The VMCB: the control area, then from 0x400 the guest's state. */
enum {
    C_CR = 0x000, C_EXC = 0x008, C_MISC1 = 0x00C, C_MISC2 = 0x010,
    C_IOPM = 0x040, C_MSRPM = 0x048, C_TSC = 0x050, C_ASID = 0x058, C_TLB = 0x05C,
    C_INT = 0x060, C_INT_VECTOR = 0x064, C_SHADOW = 0x068,
    C_EXIT = 0x070, C_INFO1 = 0x078, C_INFO2 = 0x080, C_INTINFO = 0x088,
    C_NP = 0x090, C_EVENT = 0x0A8, C_NCR3 = 0x0B0, C_NRIP = 0x0C8,
    S_ES = 0x400, S_CS = 0x410, S_SS = 0x420, S_DS = 0x430, S_FS = 0x440, S_GS = 0x450,
    S_GDT = 0x460, S_LDT = 0x470, S_IDT = 0x480, S_TR = 0x490,
    S_CPL = 0x4CB, S_EFER = 0x4D0, S_CR4 = 0x548, S_CR3 = 0x550, S_CR0 = 0x558,
    S_DR7 = 0x560, S_DR6 = 0x568, S_RFLAGS = 0x570, S_RIP = 0x578, S_RSP = 0x5D8,
    S_RAX = 0x5F8, S_STAR = 0x600, S_LSTAR = 0x608, S_CSTAR = 0x610, S_SFMASK = 0x618,
    S_KGS = 0x620, S_SYS_CS = 0x628, S_SYS_ESP = 0x630, S_SYS_EIP = 0x638,
    S_CR2 = 0x640, S_PAT = 0x668,
};
#define G8(v, o)  (*(volatile uint8_t *)((v)->vmcb + (o)))
#define G16(v, o) (*(volatile uint16_t *)((v)->vmcb + (o)))
#define G32(v, o) (*(volatile uint32_t *)((v)->vmcb + (o)))
#define G64(v, o) (*(volatile uint64_t *)((v)->vmcb + (o)))

#define MISC1 (1u << 0 | 1u << 1 | 1u << 2 | 1u << 3 |      /* INTR NMI SMI INIT */ \
               1u << 15 | 1u << 18 | 1u << 19 |             /* RDPMC CPUID RSM */ \
               1u << 22 | 1u << 24 | 1u << 26 |             /* INVD HLT INVLPGA */ \
               1u << 27 | 1u << 28 | 1u << 29 | 1u << 31)   /* ports MSRs task-switch shutdown */
#define MISC2 (0x7Fu | 1u << 7 | 1u << 9 |                  /* VMRUN .. SKINIT RDTSCP WBINVD */ \
               1u << 10 | 1u << 11 | 1u << 12 | 1u << 13)   /* MONITOR MWAIT MWAIT-armed XSETBV */
#define EXC   (1u << 1 | 1u << 17 | 1u << 18)               /* #DB #AC #MC: section 5 */

#define V_IRQ      (1u << 8)
#define V_MASKING  (1u << 24)
#define EV_VALID   (1ull << 31)
#define EV_CODE    (1ull << 11)
#define EV_TYPE(e) ((unsigned)((e) >> 8) & 7u)
#define EV_FAULT   (3ull << 8)

#define EFER_SCE  (1ull << 0)
#define EFER_LME  (1ull << 8)
#define EFER_LMA  (1ull << 10)
#define EFER_NXE  (1ull << 11)
#define EFER_SVME (1ull << 12)
#define CR0_PG    (1ull << 31)
#define CR4_OSXSAVE (1u << 18)

#define MSR_EFER_ 0xC0000080u
#define MSR_VM_CR 0xC0010114u
#define MSR_HSAVE 0xC0010117u
#define PAT_RESET 0x0007040600070406ull

#define NPT_FLAGS 7u                /* present, writable, "user": the nested walk is a user's */

enum { RAX, RCX, RDX, RBX, RSP };

extern void svm_enter(uint64_t vmcb, uint64_t *gpr, uint64_t host);    /* svm.asm */

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    cpu_cpuid(leaf, sub, &r[0], &r[1], &r[2], &r[3]);
}
static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* AMD-V with nested paging, and the firmware has not switched it off. */
int svm_usable(void) {
    uint32_t r[4];
    cpuid(0x80000000u, 0, r);
    if (r[0] < 0x8000000Au)
        return 0;
    cpuid(0x80000001u, 0, r);
    if (!(r[2] & (1u << 2)))
        return 0;
    cpuid(0x8000000Au, 0, r);
    if (!(r[3] & 1u) || r[1] < 2)                   /* nested paging, a number for the guest */
        return 0;
    return !(cpu_rdmsr(MSR_VM_CR) & (1u << 4));     /* SVMDIS */
}

static void put_seg(struct vm *v, unsigned at, const struct vm_seg *s) {
    G16(v, at) = s->sel;
    G16(v, at + 2) = s->attr & 0xFFFu;
    G32(v, at + 4) = s->limit;
    G64(v, at + 8) = s->base;
}
static void get_seg(struct vm *v, unsigned at, struct vm_seg *s) {
    s->sel = G16(v, at);
    s->attr = G16(v, at + 2);
    s->limit = G32(v, at + 4);
    s->base = G64(v, at + 8);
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

void svm_set(struct vm *v, const struct vm_state *s) {
    memcpy(v->gpr, s->gpr, sizeof v->gpr);
    memcpy(v->dr, s->dr, sizeof v->dr);
    memcpy(v->fpu, s->fpu, sizeof v->fpu);
    uint32_t mx;
    memcpy(&mx, v->fpu + 24, sizeof mx);
    mx &= mxcsr_mask();                                                     /* GV12 */
    memcpy(v->fpu + 24, &mx, sizeof mx);
    G64(v, S_RAX) = s->gpr[RAX];
    G64(v, S_RSP) = s->gpr[RSP];
    G64(v, S_RIP) = s->rip;
    G64(v, S_RFLAGS) = s->rflags;
    G64(v, S_CR0) = s->cr0;
    G64(v, S_CR2) = s->cr2;
    G64(v, S_CR3) = s->cr3;
    G64(v, S_CR4) = s->cr4;
    G64(v, S_EFER) = (s->efer & (EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)) | EFER_SVME;
    G64(v, S_DR6) = s->dr6;
    G64(v, S_DR7) = s->dr7;
    G64(v, C_TSC) = s->tsc - rdtsc();
    put_seg(v, S_ES, &s->es);
    put_seg(v, S_CS, &s->cs);
    put_seg(v, S_SS, &s->ss);
    put_seg(v, S_DS, &s->ds);
    put_seg(v, S_FS, &s->fs);
    put_seg(v, S_GS, &s->gs);
    put_seg(v, S_GDT, &s->gdt);
    put_seg(v, S_LDT, &s->ldt);
    put_seg(v, S_IDT, &s->idt);
    put_seg(v, S_TR, &s->tr);
    G8(v, S_CPL) = (s->ss.attr >> 5) & 3u;
    G64(v, S_STAR) = s->star;
    G64(v, S_LSTAR) = s->lstar;
    G64(v, S_CSTAR) = s->cstar;
    G64(v, S_SFMASK) = s->sfmask;
    G64(v, S_KGS) = s->kgs;
    G64(v, S_SYS_CS) = s->sys_cs;
    G64(v, S_SYS_ESP) = s->sys_esp;
    G64(v, S_SYS_EIP) = s->sys_eip;
    G64(v, S_PAT) = s->pat;
    G64(v, C_EVENT) = s->event;
    G64(v, C_SHADOW) = s->shadow & 1u;
    G32(v, C_INT) = V_MASKING | (uint32_t)(s->cr8 & 15u);
    v->irq = s->irq >= 32 && s->irq < 256 ? s->irq : 0;
    v->in_size = 0;                 /* rip stands on the IN: it asks again */
}

void svm_get(struct vm *v, struct vm_state *s) {
    memset(s, 0, sizeof *s);
    memcpy(s->gpr, v->gpr, sizeof s->gpr);
    memcpy(s->dr, v->dr, sizeof s->dr);
    memcpy(s->fpu, v->fpu, sizeof s->fpu);
    s->gpr[RAX] = G64(v, S_RAX);
    s->gpr[RSP] = G64(v, S_RSP);
    s->rip = G64(v, S_RIP);
    s->rflags = G64(v, S_RFLAGS);
    s->cr0 = G64(v, S_CR0);
    s->cr2 = G64(v, S_CR2);
    s->cr3 = G64(v, S_CR3);
    s->cr4 = G64(v, S_CR4);
    s->efer = G64(v, S_EFER) & ~EFER_SVME;
    s->dr6 = G64(v, S_DR6);
    s->dr7 = G64(v, S_DR7);
    s->tsc = rdtsc() + G64(v, C_TSC);
    get_seg(v, S_ES, &s->es);
    get_seg(v, S_CS, &s->cs);
    get_seg(v, S_SS, &s->ss);
    get_seg(v, S_DS, &s->ds);
    get_seg(v, S_FS, &s->fs);
    get_seg(v, S_GS, &s->gs);
    get_seg(v, S_GDT, &s->gdt);
    get_seg(v, S_LDT, &s->ldt);
    get_seg(v, S_IDT, &s->idt);
    get_seg(v, S_TR, &s->tr);
    s->star = G64(v, S_STAR);
    s->lstar = G64(v, S_LSTAR);
    s->cstar = G64(v, S_CSTAR);
    s->sfmask = G64(v, S_SFMASK);
    s->kgs = G64(v, S_KGS);
    s->sys_cs = G64(v, S_SYS_CS);
    s->sys_esp = G64(v, S_SYS_ESP);
    s->sys_eip = G64(v, S_SYS_EIP);
    s->pat = G64(v, S_PAT);
    s->event = G64(v, C_EVENT);
    s->shadow = (uint32_t)G64(v, C_SHADOW) & 1u;
    s->cr8 = G32(v, C_INT) & 15u;
    s->irq = v->irq;
}

/* Power-on, but at 0:7C00, where a firmware jumps to a boot sector. */
int svm_init_guest(struct vm *v) {
    /* 12 KiB of ones, for every guest: all ports, and all MSRs (which need 8).
     * The processor only reads it. */
    static uint64_t g_all;
    uint64_t all = __atomic_load_n(&g_all, __ATOMIC_ACQUIRE);
    if (!all) {
        all = pmm_alloc_pages(2);
        if (!all)
            return -ENOMEM;
        memset((void *)(uintptr_t)all, 0xFF, 4 * PAGE_SIZE);
        uint64_t none = 0;
        if (!__atomic_compare_exchange_n(&g_all, &none, all, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            pmm_free_pages(all, 2);
            all = none;
        }
    }
    G32(v, C_EXC) = EXC;
    G32(v, C_MISC1) = MISC1;
    G32(v, C_MISC2) = MISC2;
    G64(v, C_IOPM) = all;
    G64(v, C_MSRPM) = all;
    G32(v, C_ASID) = 1;
    G8(v, C_TLB) = 1;                               /* flush at every entry */
    G64(v, C_NP) = 1;
    G64(v, C_NCR3) = v->root;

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
    svm_set(v, s);
    kfree(s);
    return 0;
}

void svm_keep_paging(struct vm *v) {
    v->paged = 1;
    G32(v, C_MISC1) = MISC1 | 1u << 5;              /* CR0 writes, but for TS and MP: GV16 */
}

int svm_confines(struct vm *v, uint64_t at) {
    struct vm_run r;
    G64(v, S_CS + 8) = at;
    G64(v, S_RIP) = 0;
    while (svm_turn(v, &r) > 0)
        __asm__ volatile("sti; nop; cli" ::: "memory");
    return r.why == VM_X_IO;
}

/* Past an instruction of `n` bytes. */
static void skip(struct vm *v, unsigned n) {
    uint64_t next = G64(v, C_NRIP);
    uint64_t rip = G64(v, S_RIP);
    G64(v, S_RIP) = next > rip && next - rip <= 15 ? next : rip + n;
    G64(v, C_SHADOW) = 0;
}

static void fault(struct vm *v, unsigned vector, int code) {
    G64(v, C_EVENT) = EV_VALID | EV_FAULT | vector | (code ? EV_CODE : 0);
}

static int canonical(uint64_t a) {
    return (uint64_t)((int64_t)(a << 16) >> 16) == a;
}

/* The guest's own MSRs. 0, or -1 for a #GP. */
static int msr(struct vm *v, uint32_t n, int write, uint64_t *val) {
    unsigned at;
    int addr = 0;
    switch (n) {
    case 0x10:                                      /* TSC */
        if (write) G64(v, C_TSC) = *val - rdtsc();
        else       *val = rdtsc() + G64(v, C_TSC);
        return 0;
    case 0x1B:                                      /* APIC_BASE: the boot CPU, no APIC */
        if (!write) *val = 0xFEE00100u;
        return write ? -1 : 0;
    case MSR_EFER_: {
        uint64_t have = G64(v, S_EFER);
        if (!write) {
            *val = have & ~EFER_SVME;
            return 0;
        }
        uint64_t may = EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE;
        if ((*val & ~may) || (((*val ^ have) & EFER_LME) && (G64(v, S_CR0) & CR0_PG)))
            return -1;
        G64(v, S_EFER) = (*val & ~EFER_LMA) | (have & EFER_LMA) | EFER_SVME;
        return 0;
    }
    case 0x277:                                     /* PAT */
        for (int i = 0; write && i < 64; i += 8) {
            unsigned t = (unsigned)(*val >> i) & 0xFFu;
            if (t > 7 || t == 2 || t == 3)
                return -1;
        }
        at = S_PAT;
        break;
    case 0x174:       at = S_SYS_CS;  break;
    case 0x175:       at = S_SYS_ESP; addr = 1; break;
    case 0x176:       at = S_SYS_EIP; addr = 1; break;
    case 0xC0000081u: at = S_STAR;    break;
    case 0xC0000082u: at = S_LSTAR;   addr = 1; break;
    case 0xC0000083u: at = S_CSTAR;   addr = 1; break;
    case 0xC0000084u: at = S_SFMASK;  break;
    case 0xC0000100u: at = S_FS + 8;  addr = 1; break;
    case 0xC0000101u: at = S_GS + 8;  addr = 1; break;
    case 0xC0000102u: at = S_KGS;     addr = 1; break;
    default:                                                                /* GV10 */
        return -1;
    }
    if (!write)
        *val = G64(v, at);
    else if (addr && !canonical(*val))
        return -1;
    else
        G64(v, at) = *val;
    return 0;
}

/* What a guest sees of the processor: only what works in one. */
static void guest_cpuid(struct vm *v) {
    uint32_t leaf = (uint32_t)G64(v, S_RAX), sub = (uint32_t)v->gpr[RCX], r[4];
    cpuid(leaf, sub, r);
    switch (leaf) {
    case 0:
        if (r[0] > 7) r[0] = 7;
        break;
    case 1:
        r[1] = (r[1] & 0xFF00u) | 1u << 16;         /* CLFLUSH size, one processor, number 0 */
        r[2] &= 1u << 0 | 1u << 1 | 1u << 9 | 1u << 13 | 1u << 19 | 1u << 20 |
                1u << 22 | 1u << 23 | 1u << 25 | 1u << 30;
        r[2] |= 1u << 31;                           /* a hypervisor */
        /* no MCE, APIC, MTRR, MCA, DS, ACPI, HTT, TM */
        r[3] &= ~(1u << 7 | 1u << 9 | 1u << 12 | 1u << 14 | 1u << 21 | 1u << 22 |
                  1u << 28 | 1u << 29 | 1u << 31);
        break;
    case 7:
        r[0] = 0;
        r[1] = sub ? 0 : r[1] & (1u << 0 | 1u << 7 | 1u << 9 | 1u << 18 | 1u << 20);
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
        r[2] &= 1u << 0;                            /* LAHF in 64-bit mode */
        r[3] &= ~(1u << 7 | 1u << 9 | 1u << 12 | 1u << 14 | 1u << 27);
        break;
    case 0x80000002u: case 0x80000003u: case 0x80000004u:
        break;
    case 0x80000008u:
        r[1] = r[2] = r[3] = 0;
        break;
    default:
        r[0] = r[1] = r[2] = r[3] = 0;
    }
    G64(v, S_RAX) = r[0];
    v->gpr[RBX] = r[1];
    v->gpr[RCX] = r[2];
    v->gpr[RDX] = r[3];
}

/* The value of an IN of `size` bytes: AL and AX keep the rest of RAX. */
void svm_answer(struct vm *v, uint32_t value) {
    uint64_t rax = G64(v, S_RAX);
    if (v->in_size == 4)
        rax = value;
    else if (v->in_size == 2)
        rax = (rax & ~0xFFFFull) | (value & 0xFFFFu);
    else
        rax = (rax & ~0xFFull) | (value & 0xFFu);
    G64(v, S_RAX) = rax;
    G64(v, S_RIP) = G64(v, C_INFO2);                /* the exit was this IN */
    G64(v, C_SHADOW) = 0;
    v->in_size = 0;
}

static int why(struct vm_run *r, uint32_t w, uint64_t addr, uint64_t code) {
    r->why = w;
    r->addr = addr;
    r->code = code;
    return 0;
}

static int leave(struct vm *v, struct vm_run *r) {
    uint32_t exit = G32(v, C_EXIT);                 /* the upper half says nothing more */
    uint64_t i1 = G64(v, C_INFO1), i2 = G64(v, C_INFO2);

    /* An event was on its way in when this exit came: once more (GV3). QEMU
     * says "exception" of an interrupt; no exception has a number above 31. A
     * software interrupt comes again by itself. */
    uint64_t ev = G64(v, C_INTINFO);
    G64(v, C_EVENT) = 0;
    if (ev & EV_VALID) {
        unsigned type = EV_TYPE(ev), vec = ev & 0xFFu;
        if (vec >= 32 && type == 3) {
            type = 0;
            ev &= ~(7ull << 8);
        }
        if (type == 0)
            v->irq = 0;                             /* it is this one now */
        if (type != 4 && !(type == 3 && (vec == 3 || vec == 4)))
            G64(v, C_EVENT) = ev;
    } else if (!(G32(v, C_INT) & V_IRQ)) {
        v->irq = 0;                                 /* delivered */
    }

    switch (exit) {
    case 0x60: case 0x61: case 0x62: case 0x63:     /* INTR NMI SMI INIT: it comes in now */
        return 1;
    case 0x41:                                      /* #DB */
        fault(v, 1, 0);
        return 1;
    case 0x51:                                      /* #AC, its code is always 0 */
        fault(v, 17, 1);
        return 1;
    case 0x52:                                      /* #MC: the host's */
        __asm__ volatile("int $18");
        return 1;
    case VM_F_CR0:
        return why(r, VM_X_FAIL, 0, exit);
    case 0x6F:                                      /* RDPMC */
        fault(v, 13, 1);
        return 1;
    case 0x72:
        guest_cpuid(v);
        skip(v, 2);
        return 1;
    case 0x76: case 0x89:                           /* INVD, WBINVD */
        skip(v, 2);
        return 1;
    case 0x78:
        skip(v, 1);
        return why(r, VM_X_HLT, 0, 0);
    case 0x7B: {
        unsigned size = (unsigned)(i1 >> 4) & 7u;
        if (i1 & (1u << 2 | 1u << 3))               /* string forms */
            return why(r, VM_X_FAIL, 0, exit);
        r->port = (uint32_t)(i1 >> 16) & 0xFFFFu;
        r->size = size;
        r->in = i1 & 1u;
        if (r->in) {
            v->in_size = size;
        } else {
            r->data = (uint32_t)G64(v, S_RAX) & (size == 4 ? ~0u : (1u << 8 * size) - 1u);
            G64(v, S_RIP) = i2;
            G64(v, C_SHADOW) = 0;
        }
        return why(r, VM_X_IO, 0, 0);
    }
    case 0x7C: {
        uint64_t val = (uint32_t)G64(v, S_RAX) | v->gpr[RDX] << 32;
        if (msr(v, (uint32_t)v->gpr[RCX], (int)(i1 & 1u), &val)) {
            fault(v, 13, 1);
            return 1;
        }
        if (!(i1 & 1u)) {
            G64(v, S_RAX) = (uint32_t)val;
            v->gpr[RDX] = val >> 32;
        }
        skip(v, 2);
        return 1;
    }
    case 0x7F:
        return why(r, VM_X_SHUTDOWN, 0, 0);
    case 0x73: case 0x7A:                           /* RSM INVLPGA */
    case 0x80: case 0x81: case 0x82: case 0x83:     /* VMRUN VMMCALL VMLOAD VMSAVE */
    case 0x84: case 0x85: case 0x86: case 0x87:     /* STGI CLGI SKINIT RDTSCP */
    case 0x8A: case 0x8B: case 0x8C: case 0x8D:     /* MONITOR MWAIT MWAIT XSETBV */
        fault(v, 6, 0);                                                     /* GV11 */
        return 1;
    case 0x400:                                     /* a nested page fault */
        if (i2 >= v->bytes || (i1 & 1u))                                    /* GV6 */
            return why(r, VM_X_MEM, i2, i1);
        return vm_page(v, i2, 1) ? 1 : -ENOMEM;
    default:
        return why(r, VM_X_FAIL, 0, exit);
    }
}

int svm_turn(struct vm *v, struct vm_run *r) {
    if (v->paged && !(G64(v, S_CR0) & CR0_PG))
        return why(r, VM_X_FAIL, 0, VM_F_CR0);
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

    uint32_t in = G32(v, C_INT) & ~(0xFFFFF0u);     /* keeps the guest's CR8 */
    if (v->irq)
        in |= V_IRQ | (v->irq >> 4) << 16;                                  /* GV4 */
    G32(v, C_INT) = in | V_MASKING;
    G32(v, C_INT_VECTOR) = v->irq;
    G64(v, C_EXIT) = 0;
    G64(v, C_INTINFO) = 0;

    uint64_t efer = cpu_rdmsr(MSR_EFER_);
    cpu_wrmsr(MSR_EFER_, efer | EFER_SVME);
    cpu_wrmsr(MSR_HSAVE, v->hsave);
    svm_enter((uint64_t)(uintptr_t)v->vmcb, v->gpr, v->host);
    cpu_wrmsr(MSR_HSAVE, 0);
    cpu_wrmsr(MSR_EFER_, efer);

    __asm__ volatile("mov %%dr0, %0; mov %%dr1, %1; mov %%dr2, %2; mov %%dr3, %3"
                     : "=r"(v->dr[0]), "=r"(v->dr[1]), "=r"(v->dr[2]), "=r"(v->dr[3]));
    __asm__ volatile("mov %0, %%dr0; mov %0, %%dr1; mov %0, %%dr2; mov %0, %%dr3" :: "r"(0ull));
    __asm__ volatile("fxsave64 (%0)" :: "r"(v->fpu) : "memory");
    if (cr4 & CR4_OSXSAVE)
        __asm__ volatile("xsetbv" :: "c"(0), "a"(xlo), "d"(xhi));
    sched_fpu_over_suspend(1);                                              /* GV8 */
    return leave(v, r);
}
