/* kernel/syscall/sys_exec.c — sys_execve: replace the calling process image
 * (Phase 5b slice 7, ADR-022).
 *
 * Reads an ELF from the process root filesystem, builds a fresh W^X address
 * space for it (elf_build_image — the same loader core elf_load uses), then
 * atomically replaces the current process: close non-stdio fds, point the TCB
 * at the new address space, tear down the old one, and drop to ring 3 at the new
 * entry via the standard IRETQ helper (enter_user_mode, as in the first launch).
 *
 * Why this is safe mid-syscall: SYSCALL entry clears IF (MSR_SFMASK), so the
 * handler runs without preemption; kernel stacks are mapped in every address
 * space (the scheduler relies on the same fact), so switching CR3 here does not
 * pull the stack out from under us; and both the SYSCALL and interrupt entry
 * paths reset RSP to the thread's kernel-stack top, so abandoning the current
 * syscall frame when we drop to ring 3 leaks nothing.
 *
 * On success it never returns. On any failure BEFORE the commit point the old
 * image keeps running and a negative errno is returned (the new partial address
 * space, if any, is torn down by elf_build_image).
 *
 * Baseline scope (ADR-022): argv[0] is the path; argv/envp marshalling and
 * close-on-exec are deferred. The image must fit the platform's 256 KiB user-ELF
 * budget (EXEC_MAX, matching the Makefile user-ELF cap and the SFS bootstrap
 * buffer; PROC-D / ADR-023 raised it from 8 KiB so musl binaries load).
 */
#include "sys_exec.h"
#include "syscall.h"
#include "sched.h"
#include "mm.h"           /* DDR-1181 */
#include "shm.h"
#include "fd.h"
#include "vfs.h"
#include "elf.h"
#include "vmm.h"
#include "uaccess.h"
#include "kheap.h"
#include "errno.h"
#include "pmm.h"               /* PAGE_SIZE */
#include "rgroup.h"            /* DDR-1225 §13.3 */
#include "cred.h"              /* DAC_X */
#include "mac.h"               /* mac_set */
#include "../aether/aether.h"  /* aether_audit */
#include "cpu_mitigations.h"   /* cpu_wrmsr, MSR_IA32_FS_BASE (DDR-1205) */
#include <stddef.h>

#define PATH_MAX 256
#define EXEC_MAX (256u * 1024u)   /* user-ELF size budget: 256 KiB (PROC-D, ADR-023).
                                   * kmalloc routes this to the buddy PMM (order-6),
                                   * matching the Makefile cap + SFS bootstrap buffer. */

extern void enter_user_mode(uint64_t rip, uint64_t rsp, uint64_t arg); /* usermode.asm */

/* DDR-1032: copy one NULL-terminated user vector of C strings into `blob`.
 * Returns the number of strings, or a negative errno.
 *
 * This MUST run while the CALLER's address space is still live -- i.e. before
 * elf_build_image, and long before the CR3 switch below. That ordering is the
 * whole reason the strings are flattened into a kernel blob rather than passed
 * down as user pointers: by the time the new stack is written, the pointers
 * would refer to an address space that is about to be destroyed. */
static long marshal_vec(long uvec, char *blob, uint32_t cap, uint32_t *off,
                        unsigned max_entries) {
    unsigned n = 0;
    if (!uvec)
        return 0;
    for (; n < max_entries; n++) {
        uint64_t p = 0;
        if (copyin(&p, (const void __user *)(uintptr_t)(uvec + (long)(n * 8)),
                   sizeof p) < 0)
            return -EFAULT;
        if (!p)
            break;                             /* the NULL terminator */
        if (*off >= cap)
            return -E2BIG;
        size_t len = 0;
        ssize_t r = copyinstr(blob + *off, (const void __user *)(uintptr_t)p,
                              (size_t)(cap - *off), &len);
        if (r < 0)
            return (long)r;                    /* -EFAULT or -ENAMETOOLONG */
        *off += (uint32_t)len + 1;             /* keep the NUL: the blob is flat */
    }
    if (n >= max_entries)
        return -E2BIG;
    return (long)n;
}

/* What kmalloc takes for n bytes: at most a page, or a power of two of them. */
static uint64_t buf_pages(uint32_t n) {
    uint64_t p = 1;
    while (p * PAGE_SIZE < n)
        p <<= 1;
    return p;
}

/* The file and the arguments are read, or it failed: neither is needed again. */
static long exec_drop(uint8_t *buf, char *argblob, struct rgroup *g, uint64_t pages, long rc) {
    kfree(argblob);
    kfree(buf);
    rg_mem_uncharge(g, pages);
    return rc;
}

/* DDR-1230 §3.1: how often an execve met reclaim (or the probe that stands in
 * for it) on its own address space: a second reference with one thread, and a
 * wait for the lock. The gate needs both to have happened. */
static uint32_t g_exec_met, g_exec_waited;
uint64_t exec_overlaps(void) {
    return (uint64_t)__atomic_load_n(&g_exec_met, __ATOMIC_RELAXED) << 32 |
           __atomic_load_n(&g_exec_waited, __ATOMIC_RELAXED);
}

static long sys_execve(long upath, long uargv, long uenvp, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    struct tcb *t = current_thread;
    /* DDR-1254 5.2: an agent's process starts programs only in a sandbox. */
    if (sched_of_agent(t) && !t->cred->box) {                                   /* BX5: 0 && */
        aether_audit(t->pid, 0, SYS_EXECVE, AR_CAP_DENIED);
        return -EPERM;
    }
    if (t->root_mnt < 0)
        return -ENOENT;                        /* no filesystem to exec from */
    /* DDR-1181 §3.5: exec replaces the address space every live thread runs
     * in. POSIX kills the other threads first; P1 refuses instead (P4), which
     * also keeps t->cr3 constant while the mm is shared. tcbs, not live
     * (§4.8 R14): an exited sibling stays on its CPU, in this address space,
     * until it switches away, and only its reap (after it is off-CPU) detaches
     * it. Not refs (DDR-1230): reclaim holds one while it works on this mm. */
    if (t->mm && __atomic_load_n(&t->mm->refs, __ATOMIC_ACQUIRE) >
                 __atomic_load_n(&t->mm->tcbs, __ATOMIC_ACQUIRE))
        __atomic_add_fetch(&g_exec_met, 1, __ATOMIC_RELAXED);
    if (t->mm && __atomic_load_n(&t->mm->tcbs, __ATOMIC_ACQUIRE) > 1)
        return -EBUSY;

    char kpath[PATH_MAX];
    ssize_t plen = copyinstr(kpath, (const void __user *)(uintptr_t)upath,
                             sizeof kpath, NULL);
    if (plen < 0)
        return (long)plen;                     /* -EFAULT or -ENAMETOOLONG */

    /* Open + size the target before any address-space work. */
    struct vfs_file vf;
    int or = vfs_open_want(t->fs_cap, t->root_mnt, kpath, DAC_X, &vf);      /* K7: DAC_R */
    if (or != 0)
        return or == -EACCES ? or : -ENOENT;   /* DDR-1225 §14.3 */
    if (vf.size == 0 || vf.size > EXEC_MAX)
        return -ENOEXEC;
    /* DDR-1225 §15.2: the profile the program will run in, if the caller is in
     * none. Neither a sovereign process nor an undo may be in one. */
    int prof = vfs_start_prof(kpath);
    if (prof < 0)
        return prof;
    if (prof && (t->is_sovereign || t->rb_log))                             /* K35: 0 && */
        return -EPERM;

    uint32_t isize = (uint32_t)vf.size;
    struct rgroup *g = rg_of(t);
    uint64_t bpages = buf_pages(isize);        /* DDR-1225 §13.3; B16: 0 */
    if (rg_mem_charge(g, bpages) < 0)
        return -ENOMEM;
    uint8_t *buf = (uint8_t *)kmalloc(isize);
    if (!buf)
        return exec_drop(0, 0, g, bpages, -ENOMEM);
    if (vfs_read(t->fs_cap, &vf, 0, buf, isize) != (int)isize)
        return exec_drop(buf, 0, g, bpages, -EIO);

    /* DDR-1032: marshal argv/envp while the caller's address space is still the
     * live one. A failure here is recoverable -- nothing has been committed.
     * DDR-1229: the buffer is this call's own. elf_build_image reads it last,
     * after it may have waited for the disk (the interpreter), and by then
     * another process can be here. */
    char *argblob = (char *)kmalloc(EXEC_ARG_MAX_BYTES);   /* not on the kernel stack */
    if (!argblob)
        return exec_drop(buf, 0, g, bpages, -ENOMEM);
    struct exec_args eargs = { argblob, 0, 0, 0 };
    uint32_t off = 0;
    long na = marshal_vec(uargv, argblob, EXEC_ARG_MAX_BYTES, &off,
                          EXEC_ARG_MAX_ENTRIES);
    if (na < 0)
        return exec_drop(buf, argblob, g, bpages, na);
    long ne = marshal_vec(uenvp, argblob, EXEC_ARG_MAX_BYTES, &off,
                          (unsigned)(EXEC_ARG_MAX_ENTRIES - na));
    if (ne < 0)
        return exec_drop(buf, argblob, g, bpages, ne);
    eargs.blob_len = off;
    eargs.argc     = (uint16_t)na;
    eargs.envc     = (uint16_t)ne;

    /* Build the new address space. This does NOT touch the current image, so a
     * failure here leaves the caller running unharmed. */
    uint64_t new_as = 0, entry = 0, new_rsp = 0;
    struct user_layout lay;
    struct elf_fs efs = { t->fs_cap, t->root_mnt, (unsigned)prof };   /* DDR-1189 A3 P3a-3 */
    int rc = elf_build_image(buf, isize, kpath, na > 0 ? &eargs : 0, &efs,
                             &new_as, &entry, &new_rsp, &lay);
    (void)exec_drop(buf, argblob, g, bpages, 0);
    if (rc != ELF_OK)
        return rc == ELF_E_NOMEM ? -ENOMEM : -ENOEXEC;           /* §13.4; B18 */

    /* DDR-1178 A4.4: write back the old image's shared file mappings while
     * its address space is still t->cr3 (mm->cr3 moves to new_as below) and
     * the filesystem may still block. Only this thread runs in the mm (the
     * tcbs check above), so nothing dirties a page after this. */
    shm_writeback_vmas(t->mm);

    /* ---- point of no return: commit the new image (IF is clear here) ---- */
    for (int fd = 3; fd < FD_MAX; fd++)
        fd_free(t, fd);                        /* keep stdio (0/1/2) across exec */

    /* DDR-1230: under the mm lock, as every change of an address space. Reclaim
     * walks the page tables, and sleeps on the swap disk, with only this lock
     * held; without it the free below pulls them from under it. */
    if (t->mm && !kmutex_trylock(&t->mm->lock)) {
        __atomic_add_fetch(&g_exec_waited, 1, __ATOMIC_RELAXED);
        mm_lock(t);
    }
    uint64_t old_as = t->cr3;
    t->cr3        = new_as;
    t->mm->cr3    = new_as;   /* DDR-1181: cached copy and owner written together */
    signal_exec_reset(t);   /* DDR-1174: old handler VAs mean nothing in the new image */
    if (prof)               /* DDR-1225 §15.2: only now, so a failure changes nothing */
        mac_set(t->cred, (unsigned)prof);
    t->fs_base = 0;         /* DDR-1205: nor does the old image's thread pointer; */
    cpu_wrmsr(MSR_IA32_FS_BASE, 0);   /* IF is clear, so no switch reloads it first */
    t->user_rip   = entry;
    t->user_stack = new_rsp;
    shm_release_vmas(t->mm);   /* DDR-1178 A2.2: the old image's attachments end */
    for (int i = 0; i < VM_AREA_MAX; i++) { t->mm->vma[i].base = 0; t->mm->vma[i].npages = 0; }
    aether_mem_uncharge(t, t->mm->mem_used);   /* DDR-1258: they are gone */
    /* DDR-1189 A1 P1-2: the new image's drawn layout (it used to be the fixed
     * VMM_MMAP_BASE here). Mutant D2b puts that back; arm B catches it. */
    t->mm->stack_top = lay.stack_top;
    t->mm->mmap_base = lay.mmap_base;
    t->mm->mmap_next = lay.mmap_base;
    uint64_t old_pages = t->mm->pages;
    t->mm->pages = lay.pages;                  /* charged by elf_build_image */

    /* Activate the new AS before freeing the old one — never free the live CR3. */
    __asm__ volatile("mov %0, %%cr3" :: "r"(new_as) : "memory");
    if (old_as)
        vmm_destroy_address_space(old_as);
    rg_mem_uncharge(g, old_pages);             /* DDR-1225 §13.3; B17 */
    mm_unlock(t);
    sched_fpu_reset();                         /* DDR-1250 D4 */

    enter_user_mode(entry, new_rsp, t->user_arg);   /* -> ring 3; never returns */
    return 0;                                  /* unreachable (C3-4) */
}

void sys_exec_register(void) {
    syscall_register(SYS_EXECVE, sys_execve);
}
