/* kernel/virt/vm.h -- DDR-1249: SYS_VM's ops and structures, for the kernel and
 * programs. SYS_VM is (op, handle, ptr, len); root only. */
#pragma once

#define VM_INFO    1            /* (0, struct vm_info *) -> 0 | -ENODEV */
#define VM_CREATE  2            /* (0, 0, MiB) -> handle | -EINVAL|-ENOSPC|-ENOMEM */
#define VM_DESTROY 3            /* (handle) -> 0 | -EBUSY */
#define VM_GET     4            /* (handle, struct vm_state *) -> 0 */
#define VM_SET     5            /* (handle, struct vm_state *) -> 0 */
#define VM_READ    6            /* (handle, struct vm_copy *) -> pages that exist */
#define VM_WRITE   7            /* (handle, struct vm_copy *) -> 0 */
#define VM_RUN     8            /* (handle, struct vm_run *) -> 0 | -EINTR|-EBUSY|-ENOMEM */

#define VM_KIND_SVM  1u
#define VM_KIND_VMX  2u
#define VM_MAX_MIB   128
#define VM_COPY_MAX  0x100000ul  /* bytes in one VM_READ or VM_WRITE */

/* Codes of VM_X_FAIL that are not the processor's number for the exit. */
#define VM_F_CR0     0x65ul     /* paging off, or a change of CR0, where `paged` */
#define VM_F_ENTRY   0x10000ul  /* VT-x: an entry refused, plus the instruction error */
#define VM_F_OFF     0x20000ul  /* this processor's firmware has VT-x off */

/* What CPUID shows a guest of the processor's features: only the bits of an
 * _ONLY mask, all but the bits of a _HIDE mask (DDR-1249 section 5). */
#define VM_CPU_1C_ONLY  (1u << 0 | 1u << 1 | 1u << 9 | 1u << 13 | 1u << 19 | 1u << 20 | \
                         1u << 22 | 1u << 23 | 1u << 25 | 1u << 30)
/* no MCE, APIC, MTRR, MCA, DS, ACPI, HTT, TM */
#define VM_CPU_1D_HIDE  (1u << 7 | 1u << 9 | 1u << 12 | 1u << 14 | 1u << 21 | 1u << 22 | \
                         1u << 28 | 1u << 29 | 1u << 31)
#define VM_CPU_7B_ONLY  (1u << 0 | 1u << 7 | 1u << 9 | 1u << 18 | 1u << 20)
#define VM_CPU_X1C_ONLY (1u << 0)               /* LAHF in 64-bit mode */
#define VM_CPU_X1D_HIDE (1u << 7 | 1u << 9 | 1u << 12 | 1u << 14 | 1u << 27)

/* Why VM_RUN came back. */
#define VM_X_IO       1u        /* port, size, in, data */
#define VM_X_HLT      2u
#define VM_X_TIME     3u        /* `ms` have passed */
#define VM_X_MEM      4u        /* addr: not in the guest's memory; code: the access */
#define VM_X_SHUTDOWN 5u        /* a triple fault */
#define VM_X_FAIL     6u        /* code: what the processor refused or V1 cannot do */

struct vm_info {
    unsigned int kind, max_mib, free;
    unsigned int paged;         /* 1: a guest must have paging on, always (DDR-1249 5.1) */
};
struct vm_copy {
    unsigned long addr, buf, len;               /* guest memory, the caller's, bytes */
};
/* After -EINTR `irq` and `answer` were taken: go on with -1. */
struct vm_run {
    /* in */
    int           irq;          /* a vector 32..255 to deliver, or -1 */
    unsigned int  ms;           /* at most this long; 0: no limit */
    unsigned int  answer;       /* what the IN that ended the last run reads */
    /* out */
    unsigned int  why;
    unsigned int  port, size, in, data;
    unsigned int  waiting;      /* the vector is not delivered yet */
    unsigned int  pad;
    unsigned long addr, code;
};

/* attr: type in bits 0-3, S 4, DPL 5-6, P 7, AVL 8, L 9, D/B 10, G 11. */
struct vm_seg {
    unsigned short sel, attr;
    unsigned int   limit;
    unsigned long  base;
};
/* Everything the processor keeps for a guest. Written to a file, it is the
 * guest, together with its memory. */
struct vm_state {
    unsigned long gpr[16];      /* rax rcx rdx rbx rsp rbp rsi rdi r8 .. r15 */
    unsigned long rip, rflags, cr0, cr2, cr3, cr4, cr8, efer;
    unsigned long dr[4], dr6, dr7, tsc;
    struct vm_seg es, cs, ss, ds, fs, gs, gdt, ldt, idt, tr;
    unsigned long star, lstar, cstar, sfmask, kgs, sys_cs, sys_esp, sys_eip, pat;
    unsigned long event;        /* a delivery that was interrupted */
    unsigned int  irq;          /* a waiting vector, or 0 */
    unsigned int  shadow;       /* STI or MOV SS came just before */
    unsigned char fpu[512];     /* FXSAVE64 */
};
