/* kernel/virt/vmx.c -- DDR-1249 section 9: guests on VT-x with nested paging
 * (Intel's Software Developer's Manual, volume 3, chapters 24 to 31 and
 * appendices A to C).
 *
 * The guest's registers are in its VMCS, which only VMREAD and VMWRITE reach and
 * only between begin and end. Every exit comes back here; what is not handled
 * here or in vm.c is the monitor's. */
#include <stdint.h>
#include <string.h>
#include "guest.h"
#include "errno.h"
#include "cpu_mitigations.h"       /* cpu_rdmsr, cpu_wrmsr */

/* The VMCS's fields. A segment's selector, limit, rights and base are at the
 * same distance from their first ones for all eight. */
enum {
    G_SEL = 0x0800, H_CS = 0x0C02, H_SS = 0x0C04, H_TR = 0x0C0C,
    C_EXIT_STORE = 0x2006, C_EXIT_LOAD = 0x2008, C_ENTRY_LOAD = 0x200A,
    C_TSC_OFFSET = 0x2010, C_EPTP = 0x201A, X_GPA = 0x2400,
    G_LINK = 0x2800, G_DEBUGCTL = 0x2802, G_PAT = 0x2804, G_EFER = 0x2806, G_PDPTE = 0x280A,
    H_PAT = 0x2C00, H_EFER = 0x2C02,
    C_PIN = 0x4000, C_PROC = 0x4002, C_EXC = 0x4004, C_EXIT_CTL = 0x400C,
    C_EXIT_STORES = 0x400E, C_EXIT_LOADS = 0x4010, C_ENTRY_CTL = 0x4012,
    C_ENTRY_LOADS = 0x4014, C_ENTRY_EVENT = 0x4016, C_ENTRY_ERROR = 0x4018, C_PROC2 = 0x401E,
    X_ERROR = 0x4400, X_REASON = 0x4402, X_EVENT = 0x4404,
    X_VECTORING = 0x4408, X_VECTORING_ERROR = 0x440A, X_LENGTH = 0x440C,
    G_LIMIT = 0x4800, G_GDT_LIMIT = 0x4810, G_IDT_LIMIT = 0x4812, G_RIGHTS = 0x4814,
    G_BLOCKED = 0x4824, G_ACTIVITY = 0x4826, G_SYS_CS = 0x482A, H_SYS_CS = 0x4C00,
    C_CR0_MASK = 0x6000, C_CR4_MASK = 0x6002, C_CR0_SHOWN = 0x6004, C_CR4_SHOWN = 0x6006,
    X_QUAL = 0x6400,
    G_CR0 = 0x6800, G_CR3 = 0x6802, G_CR4 = 0x6804, G_BASE = 0x6806,
    G_GDT_BASE = 0x6816, G_IDT_BASE = 0x6818, G_DR7 = 0x681A, G_RSP = 0x681C, G_RIP = 0x681E,
    G_RFLAGS = 0x6820, G_PENDING_DB = 0x6822, G_SYS_ESP = 0x6824, G_SYS_EIP = 0x6826,
    H_CR0 = 0x6C00, H_CR3 = 0x6C02, H_CR4 = 0x6C04, H_FS_BASE = 0x6C06, H_GS_BASE = 0x6C08,
    H_TR_BASE = 0x6C0A, H_GDT_BASE = 0x6C0C, H_IDT_BASE = 0x6C0E, H_SYS_ESP = 0x6C10,
    H_SYS_EIP = 0x6C12,
};
enum { ES, CS, SS, DS, FS, GS, LDT, TR };       /* the processor's order */

#define MSR_FEATURE   0x3Au
#define MSR_ARCH_CAP  0x10Au
#define MSR_FLUSH_CMD 0x10Bu
#define MSR_PAT       0x277u
#define VMX_BASIC     0x480u
#define VMX_PROC      0x482u
#define VMX_CR0_ONE   0x486u        /* bits that must be 1 */
#define VMX_CR4_ONE   0x488u
#define VMX_PROC2     0x48Bu
#define VMX_EPT       0x48Cu
#define VMX_TRUE_PIN  0x48Du
#define VMX_TRUE_PROC 0x48Eu
#define VMX_TRUE_EXIT 0x48Fu
#define VMX_TRUE_ENTRY 0x490u

#define PIN   (1u << 0 | 1u << 3)                           /* interrupts, NMI */
#define PROC_WINDOW (1u << 2)
#define PROC  (1u << 3 | 1u << 7 | 1u << 10 | 1u << 11 |    /* TSC offset HLT MWAIT RDPMC */ \
               1u << 19 | 1u << 20 | 1u << 24 |             /* CR8, ports */ \
               1u << 29 | 1u << 31)                         /* MONITOR, PROC2 */
#define PROC2_EPT  (1u << 1)
#define PROC2_WBINVD (1u << 6)
#define PROC2_FREE (1u << 7)                                /* "unrestricted guest" */
#define EXIT  (1u << 2 | 1u << 9 | 1u << 18 | 1u << 19 |    /* DR7, 64-bit host, PAT */ \
               1u << 20 | 1u << 21)                         /* EFER */
#define ENTRY (1u << 2 | 1u << 14 | 1u << 15)               /* DR7 PAT EFER */
#define ENTRY_LONG (1u << 9)
#define EXC   (1u << 1 | 1u << 17 | 1u << 18)               /* #DB #AC #MC: section 5 */
#define EPT_NEEDS (1ull << 6 | 1ull << 14 | 1ull << 20 | 1ull << 26)
#define EPT_ROOT  (6u | 3u << 3)                            /* write-back, four levels */

#define EV_VALID   (1ull << 31)
#define EV_CODE    (1ull << 11)
#define EV_TYPE(e) ((unsigned)((e) >> 8) & 7u)
#define EV_FAULT   (3ull << 8)

#define CR0_PE (1ull << 0)
#define CR0_MP (1ull << 1)
#define CR0_TS (1ull << 3)
#define CR0_NE (1ull << 5)
#define CR0_NW (1ull << 29)
#define CR0_CD (1ull << 30)
#define CR0_ALL 0xE005003Full
#define CR4_PAE  (1ull << 5)
#define CR4_VMXE (1ull << 13)
/* What a guest may set: up to OSXMMEXCPT, FSGSBASE, SMEP, SMAP. CPUID shows it
 * nothing that needs another bit. */
#define CR4_MAY  (0x7FFull | 1ull << 16 | 1ull << 20 | 1ull << 21)
#define RFLAGS_IF (1ull << 9)
#define RFLAGS_TF (1ull << 8)
#define DR6_ONES  0xFFFF0FF0ull

extern int vmx_enter(uint64_t *gpr);            /* vmx.asm */

static inline uint64_t rd(uint64_t field) {
    uint64_t val = 0;
    __asm__ volatile("vmread %1, %0" : "=r"(val) : "r"(field) : "cc");
    return val;
}
static inline void wr(uint64_t field, uint64_t val) {
    __asm__ volatile("vmwrite %1, %0" :: "r"(field), "r"(val) : "cc");
}

/* ---- what the processor has ---- */

static int has(uint32_t msr, uint32_t bits) {               /* may they be 1? */
    return ((uint32_t)(cpu_rdmsr(msr) >> 32) & bits) == bits;
}
static uint32_t with_fixed(uint32_t msr, uint32_t bits) {   /* and what must be 1 */
    return bits | (uint32_t)cpu_rdmsr(msr);
}

static int usable(void) {
    uint32_t r[4];
    cpu_cpuid(1, 0, &r[0], &r[1], &r[2], &r[3]);
    if (!(r[2] & (1u << 5)))
        return 0;
    if ((cpu_rdmsr(MSR_FEATURE) & 5u) == 1u)                /* locked, and off */
        return 0;
    uint64_t basic = cpu_rdmsr(VMX_BASIC);
    if (!(basic & (1ull << 55)) || ((basic >> 50) & 15u) != 6u)
        return 0;
    /* EFER, PAT and the rest; and CR3 not among what must end a turn */
    return has(VMX_TRUE_PIN, PIN) && has(VMX_TRUE_PROC, PROC | PROC_WINDOW) &&
           !(cpu_rdmsr(VMX_TRUE_PROC) & (3u << 15)) &&
           has(VMX_TRUE_EXIT, EXIT) && has(VMX_TRUE_ENTRY, ENTRY | ENTRY_LONG) &&
           has(VMX_PROC2, PROC2_EPT) && (cpu_rdmsr(VMX_EPT) & EPT_NEEDS) == EPT_NEEDS;
}
static int always_paged(void) {
    return !has(VMX_PROC2, PROC2_FREE);
}

/* ---- VMX operation: only between these two ---- */

static int begin(struct vm *v) {
    uint64_t on = cpu_rdmsr(MSR_FEATURE);
    if (!(on & 1u)) {                               /* the firmware left it to us */
        cpu_wrmsr(MSR_FEATURE, on | 5u);
        on = cpu_rdmsr(MSR_FEATURE);
    }
    if (!(on & 4u))
        return -1;
    __asm__ volatile("mov %%cr0, %0; mov %%cr4, %1" : "=r"(v->host_cr0), "=r"(v->host_cr4));
    __asm__ volatile("mov %0, %%cr0; mov %1, %%cr4"
                     :: "r"(v->host_cr0 | CR0_NE), "r"(v->host_cr4 | CR4_VMXE));
    uint8_t failed;
    uint64_t vmcs = (uint64_t)(uintptr_t)v->vmcb;
    __asm__ volatile("vmxon %1; setbe %0" : "=q"(failed) : "m"(v->hsave) : "cc", "memory");
    if (!failed) {
        __asm__ volatile("vmclear %0" :: "m"(vmcs) : "cc", "memory");
        __asm__ volatile("vmptrld %1; setbe %0" : "=q"(failed) : "m"(vmcs) : "cc", "memory");
        if (!failed)
            return 0;
        __asm__ volatile("vmxoff" ::: "cc");
    }
    __asm__ volatile("mov %0, %%cr4; mov %1, %%cr0" :: "r"(v->host_cr4), "r"(v->host_cr0));
    return -1;
}

static void end(struct vm *v) {
    uint64_t vmcs = (uint64_t)(uintptr_t)v->vmcb;
    __asm__ volatile("vmclear %0" :: "m"(vmcs) : "cc", "memory");
    __asm__ volatile("vmxoff" ::: "cc");
    __asm__ volatile("mov %0, %%cr4; mov %1, %%cr0" :: "r"(v->host_cr4), "r"(v->host_cr0));
}

/* ---- the MSRs of SYSCALL: a list for the guest and one for the host ---- */

struct msr_entry {
    uint32_t msr, zero;
    uint64_t val;
};
#define MSRS 5u
static const uint32_t g_msr[MSRS] = {
    0xC0000081u, 0xC0000082u, 0xC0000083u, 0xC0000084u, 0xC0000102u    /* R_STAR .. R_KGS */
};
static struct msr_entry *guest_msrs(struct vm *v) {
    return (struct msr_entry *)(uintptr_t)v->host;
}

/* ---- CR0: some bits stay the host's ---- */

static uint64_t cr0_mask(const struct vm *v) {
    return v->paged ? ~(CR0_TS | CR0_MP) : ~CR0_ALL | CR0_CD | CR0_NW | CR0_NE | 1ull << 4;
}
static uint64_t cr0(struct vm *v) {                 /* as the guest sees it */
    uint64_t m = cr0_mask(v);
    return (rd(G_CR0) & ~m) | (v->cr0 & m);
}
static void put_cr0(struct vm *v, uint64_t val) {
    uint64_t ones = cpu_rdmsr(VMX_CR0_ONE);
    if (!always_paged())
        ones &= ~(CR0_PE | CR0_PG);
    v->cr0 = val;
    wr(C_CR0_SHOWN, val);
    wr(G_CR0, (val & ~(CR0_CD | CR0_NW)) | ones);
    v->pdptrs = 1;
}

static uint64_t reg(struct vm *v, enum vm_reg r, int write, uint64_t val) {
    static const uint16_t at[R_COUNT] = {
        [R_EFER] = G_EFER, [R_PAT] = G_PAT, [R_SYS_CS] = G_SYS_CS, [R_SYS_ESP] = G_SYS_ESP,
        [R_SYS_EIP] = G_SYS_EIP, [R_FS] = G_BASE + 2 * FS, [R_GS] = G_BASE + 2 * GS,
    };
    uint64_t *mem = r == R_TSC ? &v->tsc :
                    r >= R_STAR && r <= R_KGS ? &guest_msrs(v)[r - R_STAR].val : 0;
    if (r == R_CR0)
        return cr0(v);                              /* nobody writes it this way */
    if (write && mem)
        *mem = val;
    else if (write)
        wr(at[r], val);
    return mem ? *mem : rd(at[r]);
}

/* ---- the whole state ---- */

static void put_seg(unsigned n, const struct vm_seg *s) {
    uint32_t a = (s->attr & 0xFFu) | (s->attr & 0xF00u) << 4;
    if (!(s->attr & 0x80u))
        a |= 1u << 16;                              /* "unusable" */
    else if (s->attr & 0x10u)
        a |= 1u;                                    /* the processor wants "accessed" */
    wr(G_SEL + 2 * n, s->sel);
    wr(G_LIMIT + 2 * n, s->limit);
    wr(G_RIGHTS + 2 * n, a);
    wr(G_BASE + 2 * n, s->base);
}
static void get_seg(unsigned n, struct vm_seg *s) {
    uint32_t a = (uint32_t)rd(G_RIGHTS + 2 * n);
    s->sel = (uint16_t)rd(G_SEL + 2 * n);
    s->attr = (uint16_t)((a & 0xFFu) | ((a >> 4) & 0xF00u));
    if (a & (1u << 16))
        s->attr &= (uint16_t)~0x80u;
    s->limit = (uint32_t)rd(G_LIMIT + 2 * n);
    s->base = rd(G_BASE + 2 * n);
}

static void set(struct vm *v, const struct vm_state *s) {
    put_cr0(v, s->cr0);
    v->cr4 = s->cr4;
    v->cr2 = s->cr2;
    v->dr6 = s->dr6;
    v->cr8 = (uint32_t)(s->cr8 & 15u);
    v->event = s->event;
    wr(G_RIP, s->rip);
    wr(G_RFLAGS, s->rflags);
    wr(G_CR3, s->cr3);
    wr(G_CR4, (s->cr4 & CR4_MAY) | cpu_rdmsr(VMX_CR4_ONE));
    wr(G_EFER, s->efer & (EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE));
    wr(G_DR7, s->dr7);
    put_seg(ES, &s->es);
    put_seg(CS, &s->cs);
    put_seg(SS, &s->ss);
    put_seg(DS, &s->ds);
    put_seg(FS, &s->fs);
    put_seg(GS, &s->gs);
    put_seg(LDT, &s->ldt);
    put_seg(TR, &s->tr);
    wr(G_GDT_BASE, s->gdt.base);
    wr(G_GDT_LIMIT, s->gdt.limit);
    wr(G_IDT_BASE, s->idt.base);
    wr(G_IDT_LIMIT, s->idt.limit);
    reg(v, R_STAR, 1, s->star);
    reg(v, R_LSTAR, 1, s->lstar);
    reg(v, R_CSTAR, 1, s->cstar);
    reg(v, R_SFMASK, 1, s->sfmask);
    reg(v, R_KGS, 1, s->kgs);
    wr(G_SYS_CS, s->sys_cs);
    wr(G_SYS_ESP, s->sys_esp);
    wr(G_SYS_EIP, s->sys_eip);
    wr(G_PAT, s->pat);
    wr(G_DEBUGCTL, 0);
    wr(G_LINK, ~0ull);
    wr(G_ACTIVITY, 0);
    /* STI's shadow is refused where IF is clear, MOV SS's never. With TF the
     * processor wants to hear that a single step is due. */
    int shadow = s->shadow & 1u;
    wr(G_BLOCKED, shadow ? 2 : 0);
    wr(G_PENDING_DB, shadow && (s->rflags & RFLAGS_TF) ? 1u << 14 : 0);
}

static void get(struct vm *v, struct vm_state *s) {
    s->rip = rd(G_RIP);
    s->rflags = rd(G_RFLAGS);
    s->cr0 = cr0(v);
    s->cr2 = v->cr2;
    s->cr3 = rd(G_CR3);
    s->cr4 = (rd(G_CR4) & CR4_MAY) | (v->cr4 & ~CR4_MAY);
    s->cr8 = v->cr8;
    s->efer = rd(G_EFER);
    s->dr6 = v->dr6;
    s->dr7 = rd(G_DR7);
    get_seg(ES, &s->es);
    get_seg(CS, &s->cs);
    get_seg(SS, &s->ss);
    get_seg(DS, &s->ds);
    get_seg(FS, &s->fs);
    get_seg(GS, &s->gs);
    get_seg(LDT, &s->ldt);
    get_seg(TR, &s->tr);
    s->gdt.base = rd(G_GDT_BASE);
    s->gdt.limit = (uint32_t)rd(G_GDT_LIMIT);
    s->idt.base = rd(G_IDT_BASE);
    s->idt.limit = (uint32_t)rd(G_IDT_LIMIT);
    s->star = reg(v, R_STAR, 0, 0);
    s->lstar = reg(v, R_LSTAR, 0, 0);
    s->cstar = reg(v, R_CSTAR, 0, 0);
    s->sfmask = reg(v, R_SFMASK, 0, 0);
    s->kgs = reg(v, R_KGS, 0, 0);
    s->sys_cs = rd(G_SYS_CS);
    s->sys_esp = rd(G_SYS_ESP);
    s->sys_eip = rd(G_SYS_EIP);
    s->pat = rd(G_PAT);
    s->event = v->event;
    s->shadow = (rd(G_BLOCKED) & 3u) != 0;
}

static int init(struct vm *v) {
    uint32_t revision = (uint32_t)cpu_rdmsr(VMX_BASIC) & 0x7FFFFFFFu;
    memcpy(v->vmcb, &revision, sizeof revision);
    memcpy((void *)(uintptr_t)v->hsave, &revision, sizeof revision);
    if (begin(v))
        return -1;
    uint32_t proc2 = PROC2_EPT;
    if (has(VMX_PROC2, PROC2_WBINVD))
        proc2 |= PROC2_WBINVD;
    if (!always_paged())
        proc2 |= PROC2_FREE;
    wr(C_PIN, with_fixed(VMX_TRUE_PIN, PIN));
    wr(C_PROC2, with_fixed(VMX_PROC2, proc2));
    wr(C_EXIT_CTL, with_fixed(VMX_TRUE_EXIT, EXIT));
    wr(C_EXC, EXC);
    wr(C_EPTP, v->root | EPT_ROOT);
    struct msr_entry *g = guest_msrs(v);
    for (unsigned k = 0; k < MSRS; k++)
        g[k].msr = g[MSRS + k].msr = g_msr[k];
    wr(C_ENTRY_LOAD, v->host);
    wr(C_EXIT_STORE, v->host);                      /* SWAPGS changes one of them */
    wr(C_EXIT_LOAD, v->host + MSRS * sizeof *g);
    wr(C_ENTRY_LOADS, MSRS);
    wr(C_EXIT_STORES, MSRS);
    wr(C_EXIT_LOADS, MSRS);
    end(v);
    return 0;
}

static void keep_paging(struct vm *v) {
    (void)v;                                        /* cr0_mask looks at v->paged */
}

/* Past the instruction that ended the turn. */
static void skip(void) {
    wr(G_RIP, rd(G_RIP) + rd(X_LENGTH));
    wr(G_BLOCKED, rd(G_BLOCKED) & ~3ull);
}
static void past_in(struct vm *v) {
    (void)v;
    skip();                                         /* the exit was this IN */
}

static void fault(struct vm *v, unsigned vector, int code) {
    v->event = EV_VALID | EV_FAULT | vector | (code ? EV_CODE : 0);
}

/* ---- into the guest ---- */

struct __attribute__((packed)) table {
    uint16_t limit;
    uint64_t base;
};

static uint64_t tss_base(const struct table *gdt, uint16_t tr) {
    const uint64_t *d = (const uint64_t *)(uintptr_t)(gdt->base + (tr & 0xFFF8u));
    return ((d[0] >> 16) & 0xFFFFFFu) | ((d[0] >> 56) << 24) | d[1] << 32;
}

/* PAE paging without long mode: its four pointers live in the processor. After
 * SET, or a change of CR0 that ended the turn, they have to come from memory. */
static void read_pdptrs(struct vm *v) {
    if (!v->pdptrs)
        return;
    v->pdptrs = 0;
    if (!(cr0(v) & CR0_PG) || !(rd(G_CR4) & CR4_PAE) || (rd(G_EFER) & EFER_LMA))
        return;
    uint64_t at = rd(G_CR3) & 0xFFFFFFE0u, page = at < v->bytes ? vm_page(v, at, 0) : 0;
    const uint64_t *p = (const uint64_t *)(uintptr_t)(page + (at & 0xFFFu));
    for (unsigned k = 0; k < 4; k++)
        wr(G_PDPTE + 2 * k, page ? p[k] : 0);
}

/* L1 terminal fault: a guest must not find the host's data in that cache. */
static void flush_l1(void) {
    uint32_t r[4];
    cpu_cpuid(7, 0, &r[0], &r[1], &r[2], &r[3]);
    if (!(r[3] & (1u << 28)))
        return;
    uint64_t cap = r[3] & (1u << 29) ? cpu_rdmsr(MSR_ARCH_CAP) : 0;
    if (!(cap & (1u << 0 | 1u << 3)))               /* free of it, or no need to flush */
        cpu_wrmsr(MSR_FLUSH_CMD, 1);
}

static uint64_t enter(struct vm *v) {
    if (v->paged && !(cr0(v) & CR0_PG))
        return VM_F_CR0;
    if ((v->cr4 & ~CR4_MAY) || (v->cr0 & (CR0_CD | CR0_NW)) == CR0_NW)
        return 33;                                  /* it would refuse them, if it saw them */

    /* the guest's */
    read_pdptrs(v);
    uint64_t efer = rd(G_EFER);
    wr(G_RSP, v->gpr[RSP]);
    wr(C_CR0_MASK, cr0_mask(v));
    wr(C_CR4_MASK, ~CR4_MAY);
    wr(C_CR4_SHOWN, 0);
    wr(C_TSC_OFFSET, v->tsc);
    wr(C_ENTRY_CTL, with_fixed(VMX_TRUE_ENTRY, ENTRY | (efer & EFER_LMA ? ENTRY_LONG : 0)));

    /* A waiting interrupt goes in now, or the turn ends as soon as it can. */
    uint32_t proc = PROC;
    if (v->irq && v->irq >> 4 > v->cr8) {
        if (!v->event && (rd(G_RFLAGS) & RFLAGS_IF) && !(rd(G_BLOCKED) & 3u)) {
            v->event = EV_VALID | v->irq;
            v->irq = 0;
        } else {
            proc |= PROC_WINDOW;
        }
    }
    wr(C_PROC, with_fixed(VMX_TRUE_PROC, proc));
    uint64_t ev = v->event & (EV_VALID | 0xFFFu);
    if (!(rd(G_CR0) & CR0_PE))
        ev &= ~EV_CODE;                             /* real mode has no error codes */
    wr(C_ENTRY_EVENT, ev);
    wr(C_ENTRY_ERROR, v->event >> 32);

    /* the host's: another thread, perhaps another processor than last time */
    struct table gdt, idt;
    uint16_t cs, ss, tr, ds, es, fs, gs, ldt;
    uint64_t cr3, cr2;
    __asm__ volatile("sgdt %0; sidt %1" : "=m"(gdt), "=m"(idt));
    __asm__ volatile("mov %%cs, %0; mov %%ss, %1; str %2; sldt %3"
                     : "=r"(cs), "=r"(ss), "=r"(tr), "=r"(ldt));
    __asm__ volatile("mov %%ds, %0; mov %%es, %1; mov %%fs, %2; mov %%gs, %3"
                     : "=r"(ds), "=r"(es), "=r"(fs), "=r"(gs));
    __asm__ volatile("mov %%cr3, %0; mov %%cr2, %1" : "=r"(cr3), "=r"(cr2));
    uint64_t fs_base = cpu_rdmsr(MSR_IA32_FS_BASE), gs_base = cpu_rdmsr(0xC0000101u);
    wr(H_CR0, v->host_cr0 | CR0_NE);
    wr(H_CR3, cr3);
    wr(H_CR4, v->host_cr4 | CR4_VMXE);
    wr(H_CS, cs);
    wr(H_SS, ss);
    wr(H_TR, tr);
    wr(H_TR_BASE, tss_base(&gdt, tr));
    wr(H_FS_BASE, fs_base);
    wr(H_GS_BASE, gs_base);
    wr(H_GDT_BASE, gdt.base);
    wr(H_IDT_BASE, idt.base);
    wr(H_SYS_CS, cpu_rdmsr(0x174));
    wr(H_SYS_ESP, cpu_rdmsr(0x175));
    wr(H_SYS_EIP, cpu_rdmsr(0x176));
    wr(H_PAT, cpu_rdmsr(MSR_PAT));
    wr(H_EFER, cpu_rdmsr(MSR_EFER_));
    struct msr_entry *g = guest_msrs(v);
    for (unsigned k = 0; k < MSRS; k++)
        g[MSRS + k].val = cpu_rdmsr(g_msr[k]);

    static const uint64_t all[2];
    __asm__ volatile("invept %0, %1" :: "m"(all), "r"(2ull) : "cc", "memory");
    flush_l1();
    __asm__ volatile("mov %0, %%dr6; mov %1, %%cr2" :: "r"(v->dr6), "r"(v->cr2));
    int failed = vmx_enter(v->gpr);
    __asm__ volatile("mov %%dr6, %0; mov %%cr2, %1" : "=r"(v->dr6), "=r"(v->cr2));
    __asm__ volatile("mov %0, %%dr6; mov %1, %%cr2" :: "r"(DR6_ONES), "r"(cr2));

    /* What the exit does not put back. A selector takes its base along. */
    __asm__ volatile("lgdt %0; lidt %1" :: "m"(gdt), "m"(idt));
    if (ldt)
        __asm__ volatile("lldt %0" :: "r"(ldt));
    __asm__ volatile("mov %0, %%ds; mov %1, %%es" :: "r"(ds), "r"(es));
    if (fs) {
        __asm__ volatile("mov %0, %%fs" :: "r"(fs));
        cpu_wrmsr(MSR_IA32_FS_BASE, fs_base);
    }
    if (gs) {
        __asm__ volatile("mov %0, %%gs" :: "r"(gs));
        cpu_wrmsr(0xC0000101u, gs_base);
    }
    if (failed)
        return VM_F_ENTRY + (failed == 1 ? rd(X_ERROR) : 0);
    v->gpr[RSP] = rd(G_RSP);
    return 0;
}

/* ---- and out of it ---- */

/* The guest writes CR0, and a bit changes that is the host's or that `paged`
 * holds. What the processor would do is done here. 0, VM_F_CR0, or -1: a #GP. */
static long write_cr0(struct vm *v, uint64_t val) {
    uint64_t old = cr0(v), efer = rd(G_EFER);
    if (val >> 32 || ((val & CR0_NW) && !(val & CR0_CD)) || ((val & CR0_PG) && !(val & CR0_PE)))
        return -1;
    val = (val & CR0_ALL) | 1u << 4;
    if (v->paged && ((val ^ old) & ~(CR0_TS | CR0_MP)))
        return VM_F_CR0;
    int l = rd(G_RIGHTS + 2 * CS) >> 13 & 1u;
    if ((val ^ old) & CR0_PG) {
        if (l && (efer & EFER_LME))
            return -1;
        if ((val & CR0_PG) && (efer & EFER_LME)) {
            if (!(rd(G_CR4) & CR4_PAE) || (rd(G_RIGHTS + 2 * TR) & 15u) != 11u)
                return -1;
            efer |= EFER_LMA;
        } else {
            efer &= ~EFER_LMA;
        }
        wr(G_EFER, efer);
    }
    put_cr0(v, val);
    return 0;
}

static int cr_access(struct vm *v, struct vm_run *r) {
    uint64_t q = rd(X_QUAL);
    unsigned cr = q & 15u, kind = (q >> 4) & 3u, n = (q >> 8) & 15u;
    uint64_t val = v->gpr[n];
    if (!((rd(G_EFER) & EFER_LMA) && (rd(G_RIGHTS + 2 * CS) >> 13 & 1u)))
        val = (uint32_t)val;
    long rc = -1;
    if (cr == 8 && kind == 1) {
        v->gpr[n] = v->cr8;
        rc = 0;
    } else if (cr == 8) {
        if (val < 16) {
            v->cr8 = (uint32_t)val;
            rc = 0;
        }
    } else if (cr == 0) {
        if (kind == 2)                              /* CLTS */
            val = cr0(v) & ~CR0_TS;
        else if (kind == 3)                         /* LMSW cannot clear PE */
            val = (cr0(v) & ~0xEull) | ((q >> 16) & 15u);
        rc = write_cr0(v, val);
    }                                               /* CR4: a bit it may not have */
    if (rc > 0)
        return vm_why(r, VM_X_FAIL, 0, (uint64_t)rc);
    if (rc)
        fault(v, 13, 1);
    else
        skip();
    return 1;
}

static int leave(struct vm *v, struct vm_run *r) {
    uint32_t reason = (uint32_t)rd(X_REASON), exit = reason & 0xFFFFu;
    uint64_t q = rd(X_QUAL);
    if (reason >> 31)                               /* the state was refused: nothing ran */
        return vm_why(r, VM_X_FAIL, 0, exit);

    /* An event was on its way in when this exit came: once more. An INT comes
     * again by itself. */
    uint64_t ev = rd(X_VECTORING);
    v->event = 0;
    if ((ev & EV_VALID) && (EV_TYPE(ev) == 0 || EV_TYPE(ev) == 2 || EV_TYPE(ev) == 3))
        v->event = (ev & (EV_VALID | 0xFFFu)) |
                   (ev & EV_CODE ? rd(X_VECTORING_ERROR) << 32 : 0);

    switch (exit) {
    case 0: {                                       /* an exception, or an NMI */
        uint64_t x = rd(X_EVENT);
        unsigned vec = x & 0xFFu;
        if (EV_TYPE(x) == 2) {
            __asm__ volatile("int $2");             /* the host's */
        } else if (vec == 18) {
            __asm__ volatile("int $18");
        } else if (vec == 17) {
            fault(v, 17, 1);                        /* its code is always 0 */
        } else {                                    /* #DB: nothing has changed yet */
            v->dr6 = (v->dr6 & ~15ull) | DR6_ONES | (q & 0x600Fu);
            wr(G_DR7, rd(G_DR7) & ~(1ull << 13));
            if (EV_TYPE(x) == 5)                    /* INT1 */
                skip();
            wr(G_BLOCKED, rd(G_BLOCKED) & ~3ull);
            fault(v, 1, 0);
        }
        return 1;
    }
    case 1: case 7:                                 /* an interrupt comes in now, or may */
        return 1;
    case 2:
        return vm_why(r, VM_X_SHUTDOWN, 0, 0);
    case 10:
        vm_cpuid(v);
        skip();
        return 1;
    case 12:
        skip();
        return vm_why(r, VM_X_HLT, 0, 0);
    case 13: case 54:                               /* INVD, WBINVD */
        skip();
        return 1;
    case 15:                                        /* RDPMC */
        fault(v, 13, 1);
        return 1;
    case 28:
        return cr_access(v, r);
    case 30: {
        unsigned size = (unsigned)(q & 7u) + 1u;
        if (q & (1u << 4))                          /* string forms */
            return vm_why(r, VM_X_FAIL, 0, exit);
        r->port = (uint32_t)(q >> 16) & 0xFFFFu;
        r->size = size;
        r->in = (q >> 3) & 1u;
        if (r->in) {
            v->in_size = size;
        } else {
            r->data = (uint32_t)v->gpr[RAX] & (size == 4 ? ~0u : (1u << 8 * size) - 1u);
            skip();
        }
        return vm_why(r, VM_X_IO, 0, 0);
    }
    case 31: case 32:
        if (vm_msr(v, exit == 32)) {
            fault(v, 13, 1);
            return 1;
        }
        skip();
        return 1;
    case 11: case 17:                               /* GETSEC RSM */
    case 18: case 19: case 20: case 21: case 22:    /* VMCALL and the other VMX instructions */
    case 23: case 24: case 25: case 26: case 27:
    case 36: case 39: case 50: case 53: case 55:    /* MWAIT MONITOR INVEPT INVVPID XSETBV */
        fault(v, 6, 0);
        return 1;
    case 48: {                                      /* a nested page fault */
        uint64_t at = rd(X_GPA);
        if (at >= v->bytes || (q & 0x38u))
            return vm_why(r, VM_X_MEM, at, ((q & 0x38u) != 0) | (q & 2u) | 4u | (q & 4u) << 2);
        v->want = at;
        return VM_WANTS_PAGE;
    }
    default:
        return vm_why(r, VM_X_FAIL, 0, exit);
    }
}

const struct vm_side vmx_side = {
    .kind = VM_KIND_VMX, .leaf = 7 | 6 << 3,        /* read, write, run; write-back */
    .usable = usable, .always_paged = always_paged, .init = init, .keep_paging = keep_paging,
    .begin = begin, .end = end, .get = get, .set = set, .reg = reg, .past_in = past_in,
    .enter = enter, .leave = leave,
};
