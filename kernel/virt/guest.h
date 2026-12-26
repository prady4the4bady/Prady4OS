/* kernel/virt/guest.h -- DDR-1249: a guest inside the kernel. vm.c is what both
 * processors' guests share; svm.c is AMD-V, vmx.c is VT-x. */
#pragma once
#include <stdint.h>
#include "vm.h"

struct rgroup;

enum { RAX, RCX, RDX, RBX, RSP };       /* gpr[]; then rbp rsi rdi r8 .. r15 */

struct vm {
    uint64_t gpr[16];
    uint8_t  fpu[512] __attribute__((aligned(16)));
    uint64_t dr[4];
    uint64_t bytes;             /* its memory */
    uint64_t root;              /* the nested table's top */
    uint64_t pages;             /* charged beyond VM_BASE_PAGES */
    struct rgroup *grp;
    uint8_t *vmcb;              /* AMD: the VMCB. Intel: the VMCS */
    uint64_t hsave, host;       /* AMD: where the processor and VMSAVE keep the host.
                                 * Intel: the VMXON page, the MSR lists */
    uint32_t irq;               /* a vector to deliver, or 0 */
    uint32_t in_size;           /* an IN waits for its answer */
    uint64_t want;              /* the page of VM_WANTS_PAGE */
    uint32_t gen, owner;
    uint8_t  busy;
    uint8_t  paged;             /* must keep paging on */
    uint8_t  past_in;           /* the answer is there: go on behind the IN */

    /* VT-x only: what the processor does not keep the way the guest sees it. */
    uint64_t cr0, cr4;          /* as the guest wrote them */
    uint64_t cr2, dr6, tsc;     /* tsc: added to the processor's */
    uint64_t event;             /* as in struct vm_state */
    uint64_t host_cr0, host_cr4;
    uint32_t cr8;
    uint8_t  pdptrs;            /* the PAE pointers have to be read again */
};

/* The registers behind a guest's MSRs. */
enum vm_reg {
    R_TSC, R_EFER, R_CR0, R_PAT, R_SYS_CS, R_SYS_ESP, R_SYS_EIP,
    R_STAR, R_LSTAR, R_CSTAR, R_SFMASK, R_KGS, R_FS, R_GS, R_COUNT
};

#define EFER_SCE  (1ull << 0)
#define EFER_LME  (1ull << 8)
#define EFER_LMA  (1ull << 10)
#define EFER_NXE  (1ull << 11)
#define CR0_PG    (1ull << 31)
#define MSR_EFER_ 0xC0000080u

/* vm.c */
unsigned vm_kind(void);         /* VM_KIND_*, or 0: no guests here */
int  vm_always_paged(void);     /* no guest without paging on this processor */
int  vm_init_guest(struct vm *v);       /* its power-on state; -ENOMEM */
/* DDR-1249 5.1: does real-mode code at guest address `at` come from the nested
 * tables (an OUT) and not from the host's memory (a HLT)? 1, 0, or an error. */
int  vm_confines(struct vm *v, uint64_t at);
void vm_keep_paging(struct vm *v);
int  vm_get(struct vm *v, struct vm_state *s);          /* 0 or -ENODEV */
int  vm_set(struct vm *v, const struct vm_state *s);
void vm_answer(struct vm *v, uint32_t value);
/* One turn, interrupts off. 1: go on; 0: *r says why not; -ENOMEM. */
int  vm_turn(struct vm *v, struct vm_run *r);
int  vm_why(struct vm_run *r, uint32_t why, uint64_t addr, uint64_t code);     /* 0 */
void vm_cpuid(struct vm *v);
int  vm_msr(struct vm *v, int write);   /* not 0: a #GP */

/* sys_vm.c: the page of guest address `at`: made when `make`, else 0 when there
 * is none. */
uint64_t vm_page(struct vm *v, uint64_t at, int make);

#define VM_WANTS_PAGE 2

/* What a processor's side gives vm.c. begin and end stand around everything
 * from `get` on; begin gives 0, or not where this processor will not do it.
 * enter: into the guest and back, 0 or a code for VM_X_FAIL; leave: what
 * vm_turn returns, or VM_WANTS_PAGE for v->want. */
struct vm_side {
    unsigned kind;
    uint64_t leaf;              /* flags of a page's entry in the nested tables */
    int      (*usable)(void);
    int      (*always_paged)(void);
    int      (*init)(struct vm *v);
    void     (*keep_paging)(struct vm *v);
    int      (*begin)(struct vm *v);
    void     (*end)(struct vm *v);
    void     (*get)(struct vm *v, struct vm_state *s);
    void     (*set)(struct vm *v, const struct vm_state *s);
    uint64_t (*reg)(struct vm *v, enum vm_reg r, int write, uint64_t val);
    void     (*past_in)(struct vm *v);
    uint64_t (*enter)(struct vm *v);
    int      (*leave)(struct vm *v, struct vm_run *r);
};
extern const struct vm_side svm_side, vmx_side;
uint64_t vm_leaf_flags(void);
