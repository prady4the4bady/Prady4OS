/* kernel/virt/svm.h -- DDR-1249: a guest, and the AMD-V side of it. */
#pragma once
#include <stdint.h>
#include "vm.h"

struct rgroup;

struct vm {
    uint64_t gpr[16];           /* rax and rsp live in the VMCB meanwhile */
    uint8_t  fpu[512] __attribute__((aligned(16)));
    uint64_t dr[4];
    uint64_t bytes;             /* its memory */
    uint64_t root;              /* the nested table's top */
    uint64_t pages;             /* charged beyond VM_BASE_PAGES */
    struct rgroup *grp;
    uint8_t *vmcb;
    uint64_t hsave, host;       /* where the processor and VMSAVE keep the host */
    uint32_t irq;               /* a vector to deliver, or 0 */
    uint32_t in_size;           /* an IN waits for its answer */
    uint32_t gen, owner;
    uint8_t  busy;
    uint8_t  paged;             /* must keep paging on */
};

int  svm_usable(void);
int  svm_init_guest(struct vm *v);      /* its power-on state; -ENOMEM */
void svm_keep_paging(struct vm *v);
/* DDR-1249 5.1: does real-mode code at guest address `at` come from the nested
 * tables (an OUT) and not from the host's memory (a HLT)? */
int  svm_confines(struct vm *v, uint64_t at);
void svm_get(struct vm *v, struct vm_state *s);
void svm_set(struct vm *v, const struct vm_state *s);
void svm_answer(struct vm *v, uint32_t value);
/* One turn, interrupts off. 1: go on; 0: *r says why not; -ENOMEM. */
int  svm_turn(struct vm *v, struct vm_run *r);

/* The page of guest address `at`: made when `make`, else 0 when there is none. */
uint64_t vm_page(struct vm *v, uint64_t at, int make);
