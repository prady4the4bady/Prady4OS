/* kernel/virt/svm.c -- DDR-1249: guests on AMD-V with nested paging (AMD64
 * Architecture Programmer's Manual, volume 2, chapter 15 and appendix B/C).
 *
 * The guest's registers are in its VMCB, a page the processor reads and
 * writes, and in struct vm. Every exit comes back here; what is not handled
 * here or in vm.c is the monitor's. */
#include <stdint.h>
#include <string.h>
#include "guest.h"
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

#define EFER_SVME (1ull << 12)

#define MSR_VM_CR 0xC0010114u
#define MSR_HSAVE 0xC0010117u

extern void svm_enter(uint64_t vmcb, uint64_t *gpr, uint64_t host);    /* svm.asm */

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    cpu_cpuid(leaf, sub, &r[0], &r[1], &r[2], &r[3]);
}

/* AMD-V with nested paging, and the firmware has not switched it off. */
static int usable(void) {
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

static void set(struct vm *v, const struct vm_state *s) {
    G64(v, S_RIP) = s->rip;
    G64(v, S_RFLAGS) = s->rflags;
    G64(v, S_CR0) = s->cr0;
    G64(v, S_CR2) = s->cr2;
    G64(v, S_CR3) = s->cr3;
    G64(v, S_CR4) = s->cr4;
    G64(v, S_EFER) = (s->efer & (EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)) | EFER_SVME;
    G64(v, S_DR6) = s->dr6;
    G64(v, S_DR7) = s->dr7;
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
}

static void get(struct vm *v, struct vm_state *s) {
    s->rip = G64(v, S_RIP);
    s->rflags = G64(v, S_RFLAGS);
    s->cr0 = G64(v, S_CR0);
    s->cr2 = G64(v, S_CR2);
    s->cr3 = G64(v, S_CR3);
    s->cr4 = G64(v, S_CR4);
    s->efer = G64(v, S_EFER) & ~EFER_SVME;
    s->dr6 = G64(v, S_DR6);
    s->dr7 = G64(v, S_DR7);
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
}

static int init(struct vm *v) {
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
    return 0;
}

static void keep_paging(struct vm *v) {
    G32(v, C_MISC1) = MISC1 | 1u << 5;              /* CR0 writes, but for TS and MP: GV16 */
}

/* Past an instruction of `n` bytes. */
static void skip(struct vm *v, unsigned n) {
    uint64_t next = G64(v, C_NRIP);
    uint64_t rip = G64(v, S_RIP);
    G64(v, S_RIP) = next > rip && next - rip <= 15 ? next : rip + n;
    G64(v, C_SHADOW) = 0;
}

/* What vm.c needs of the guest's registers. TSC: the difference to the host's. */
static uint64_t reg(struct vm *v, enum vm_reg r, int write, uint64_t val) {
    static const uint16_t at[] = {
        [R_TSC] = C_TSC, [R_EFER] = S_EFER, [R_CR0] = S_CR0, [R_PAT] = S_PAT,
        [R_SYS_CS] = S_SYS_CS, [R_SYS_ESP] = S_SYS_ESP, [R_SYS_EIP] = S_SYS_EIP,
        [R_STAR] = S_STAR, [R_LSTAR] = S_LSTAR, [R_CSTAR] = S_CSTAR,
        [R_SFMASK] = S_SFMASK, [R_KGS] = S_KGS, [R_FS] = S_FS + 8, [R_GS] = S_GS + 8,
    };
    uint64_t svme = r == R_EFER ? EFER_SVME : 0;
    if (write)
        G64(v, at[r]) = val | svme;
    return G64(v, at[r]) & ~svme;
}

static void fault(struct vm *v, unsigned vector, int code) {
    G64(v, C_EVENT) = EV_VALID | EV_FAULT | vector | (code ? EV_CODE : 0);
}

static void past_in(struct vm *v) {
    G64(v, S_RIP) = G64(v, C_INFO2);                /* the exit was this IN */
    G64(v, C_SHADOW) = 0;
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
        return vm_why(r, VM_X_FAIL, 0, exit);
    case 0x6F:                                      /* RDPMC */
        fault(v, 13, 1);
        return 1;
    case 0x72:
        vm_cpuid(v);
        skip(v, 2);
        return 1;
    case 0x76: case 0x89:                           /* INVD, WBINVD */
        skip(v, 2);
        return 1;
    case 0x78:
        skip(v, 1);
        return vm_why(r, VM_X_HLT, 0, 0);
    case 0x7B: {
        unsigned size = (unsigned)(i1 >> 4) & 7u;
        if (i1 & (1u << 2 | 1u << 3))               /* string forms */
            return vm_why(r, VM_X_FAIL, 0, exit);
        r->port = (uint32_t)(i1 >> 16) & 0xFFFFu;
        r->size = size;
        r->in = i1 & 1u;
        if (r->in) {
            v->in_size = size;
        } else {
            r->data = (uint32_t)v->gpr[RAX] & (size == 4 ? ~0u : (1u << 8 * size) - 1u);
            G64(v, S_RIP) = i2;
            G64(v, C_SHADOW) = 0;
        }
        return vm_why(r, VM_X_IO, 0, 0);
    }
    case 0x7C:
        if (vm_msr(v, (int)(i1 & 1u))) {
            fault(v, 13, 1);
            return 1;
        }
        skip(v, 2);
        return 1;
    case 0x7F:
        return vm_why(r, VM_X_SHUTDOWN, 0, 0);
    case 0x73: case 0x7A:                           /* RSM INVLPGA */
    case 0x80: case 0x81: case 0x82: case 0x83:     /* VMRUN VMMCALL VMLOAD VMSAVE */
    case 0x84: case 0x85: case 0x86: case 0x87:     /* STGI CLGI SKINIT RDTSCP */
    case 0x8A: case 0x8B: case 0x8C: case 0x8D:     /* MONITOR MWAIT MWAIT XSETBV */
        fault(v, 6, 0);                                                     /* GV11 */
        return 1;
    case 0x400:                                     /* a nested page fault */
        if (i2 >= v->bytes || (i1 & 1u))                                    /* GV6 */
            return vm_why(r, VM_X_MEM, i2, i1);
        v->want = i2;
        return VM_WANTS_PAGE;
    default:
        return vm_why(r, VM_X_FAIL, 0, exit);
    }
}

static uint64_t enter(struct vm *v) {
    if (v->paged && !(G64(v, S_CR0) & CR0_PG))
        return VM_F_CR0;
    G64(v, S_RAX) = v->gpr[RAX];
    G64(v, S_RSP) = v->gpr[RSP];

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

    v->gpr[RAX] = G64(v, S_RAX);
    v->gpr[RSP] = G64(v, S_RSP);
    return 0;
}

static int  no(void)               { return 0; }
static int  begin(struct vm *v)    { (void)v; return 0; }
static void end(struct vm *v)      { (void)v; }

const struct vm_side svm_side = {
    .kind = VM_KIND_SVM, .leaf = 7,         /* present, writable, "user": the nested walk is a user's */
    .usable = usable, .always_paged = no, .init = init, .keep_paging = keep_paging,
    .begin = begin, .end = end, .get = get, .set = set, .reg = reg, .past_in = past_in,
    .enter = enter, .leave = leave,
};
