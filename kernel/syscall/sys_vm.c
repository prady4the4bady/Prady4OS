/* kernel/syscall/sys_vm.c -- DDR-1249: SYS_VM, guests for a monitor program.
 * The processor's side is kernel/virt/.
 *
 * g_lk guards the table and `busy`. Whoever set `busy` has the guest alone, so
 * nothing below holds a lock while it copies, allocates or runs one. */
#include <stdint.h>
#include <string.h>
#include "syscall.h"
#include "errno.h"
#include "sched.h"
#include "signal.h"
#include "spinlock.h"
#include "uaccess.h"
#include "kheap.h"
#include "pmm.h"
#include "swap.h"
#include "cred.h"
#include "mac.h"
#include "rgroup.h"
#include "../vdso/vdso_page.h"
#include "../virt/guest.h"

#define VMS        4u
#define BASE_PAGES 5u           /* struct vm, the VMCB, two for the host, the top table */

_Static_assert(sizeof(struct vm) <= PAGE_SIZE, "a guest's record is one page");

static spinlock_t g_lk = SPINLOCK_INIT;
static struct vm *g_vm[VMS];
static uint32_t g_gen;

/* A zeroed page that the guest's group pays for. */
static uint64_t page(struct vm *v) {
    if (rg_mem_charge(v->grp, 1) < 0)
        return 0;
    void *p = ptnode_alloc();
    if (!p && swap_reclaim(0))
        p = ptnode_alloc();
    if (!p) {
        rg_mem_uncharge(v->grp, 1);
        return 0;
    }
    v->pages++;
    return (uint64_t)(uintptr_t)p;
}

uint64_t vm_page(struct vm *v, uint64_t at, int make) {
    uint64_t next = v->root;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t *e = (uint64_t *)(uintptr_t)next + ((at >> shift) & 511u);
        if (!*e) {
            uint64_t p = make ? page(v) : 0;                                /* GV5 */
            if (!p)
                return 0;
            *e = p | (shift > 12 ? 7u : vm_leaf_flags());
        }
        next = *e & ~0xFFFull;
    }
    return next;
}

/* Everything a guest has. Nobody can reach it any more. */
static void destroy(struct vm *v) {
    uint64_t *l4 = (uint64_t *)(uintptr_t)v->root;
    for (unsigned a = 0; l4 && a < 512; a++) {
        uint64_t *l3 = (uint64_t *)(uintptr_t)(l4[a] & ~0xFFFull);
        for (unsigned b = 0; l3 && b < 512; b++) {
            uint64_t *l2 = (uint64_t *)(uintptr_t)(l3[b] & ~0xFFFull);
            for (unsigned c = 0; l2 && c < 512; c++) {
                uint64_t *l1 = (uint64_t *)(uintptr_t)(l2[c] & ~0xFFFull);
                for (unsigned d = 0; l1 && d < 512; d++)
                    if (l1[d])
                        ptnode_free((void *)(uintptr_t)(l1[d] & ~0xFFFull));
                if (l1)
                    ptnode_free(l1);
            }
            if (l2)
                ptnode_free(l2);
        }
        if (l3)
            ptnode_free(l3);
    }
    if (l4)
        ptnode_free(l4);
    if (v->vmcb)
        ptnode_free(v->vmcb);
    if (v->hsave)
        ptnode_free((void *)(uintptr_t)v->hsave);
    if (v->host)
        ptnode_free((void *)(uintptr_t)v->host);
    struct rgroup *grp = v->grp;
    uint64_t pages = v->pages;
    ptnode_free(v);
    rg_mem_uncharge(grp, pages);
    rg_mem_give(&grp, BASE_PAGES);
}

/* DDR-1249 §3: with the last thread of its process, from sched_exit. That
 * thread may have been ended inside VM_RUN, so `busy` says nothing here. */
void vm_reap_pid(uint32_t pid) {
    for (unsigned k = 0; k < VMS; k++) {
        uint64_t fl = spin_lock_irqsave(&g_lk);
        struct vm *v = g_vm[k];
        if (v && v->owner == pid)
            g_vm[k] = 0;
        else
            v = 0;
        spin_unlock_irqrestore(&g_lk, fl);
        if (v)
            destroy(v);
    }
}

/* A guest in its power-on state that is not in the table yet, or NULL. */
static struct vm *make(uint64_t bytes) {
    struct rgroup *grp;
    if (rg_mem_take(&grp, BASE_PAGES) < 0)
        return 0;
    struct vm *v = ptnode_alloc();
    if (!v) {
        rg_mem_give(&grp, BASE_PAGES);
        return 0;
    }
    v->grp = grp;
    v->bytes = bytes;
    v->owner = current_thread->tgid;
    v->vmcb = ptnode_alloc();
    v->root = (uint64_t)(uintptr_t)ptnode_alloc();
    v->hsave = (uint64_t)(uintptr_t)ptnode_alloc();
    v->host = (uint64_t)(uintptr_t)ptnode_alloc();
    if (!v->vmcb || !v->root || !v->hsave || !v->host || vm_init_guest(v)) {
        destroy(v);
        return 0;
    }
    return v;
}

/* DDR-1249 5.1: must a guest have paging on here? Asked once. */
static int paged_only(void) {
    static int g_known;                             /* 1 no, 2 yes */
    int known = __atomic_load_n(&g_known, __ATOMIC_ACQUIRE);
    if (!known && vm_always_paged())
        return 1;
    if (!known) {
        struct vm *v = make(~0ull);
        uint8_t *host = ptnode_alloc();
        uint8_t *own = v && host ? (uint8_t *)(uintptr_t)vm_page(v, (uint64_t)(uintptr_t)host, 1) : 0;
        if (own) {
            host[0] = 0xF4;                         /* HLT */
            own[0] = 0xE6;                          /* OUT 0x80, AL */
            own[1] = 0x80;
            int c = vm_confines(v, (uint64_t)(uintptr_t)host);
            known = c < 0 ? 0 : c ? 1 : 2;                                  /* GV15 */
            __atomic_store_n(&g_known, known, __ATOMIC_RELEASE);
        }
        if (host)
            ptnode_free(host);
        if (v)
            destroy(v);
        if (!known)
            return -ENOMEM;
    }
    return known == 2;
}

static long create(long mib) {
    if (mib < 1 || mib > VM_MAX_MIB)
        return -EINVAL;
    int paged = paged_only();
    struct vm *v = paged < 0 ? 0 : make((uint64_t)mib << 20);
    if (!v)
        return -ENOMEM;
    if (paged)
        vm_keep_paging(v);
    long h = -ENOSPC;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    for (unsigned k = 0; k < VMS && h < 0; k++)
        if (!g_vm[k]) {
            g_gen = g_gen % 0x0FFFFFFFu + 1;        /* never 0 */
            v->gen = g_gen;
            g_vm[k] = v;
            h = (long)v->gen * (long)VMS + (long)k;
        }
    spin_unlock_irqrestore(&g_lk, fl);
    if (h < 0)
        destroy(v);
    return h;
}

/* The caller's guest h, for the caller alone until give_back; or NULL and *r. */
static struct vm *take(long h, long *r) {
    struct vm *v = 0;
    *r = -EBADF;
    if (h < 0)
        return 0;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    struct vm *f = g_vm[h % (long)VMS];
    if (f && (long)f->gen == h / (long)VMS && f->owner == current_thread->tgid) {  /* GV2 */
        if (f->busy) {
            *r = -EBUSY;
        } else {
            f->busy = 1;
            v = f;
        }
    }
    spin_unlock_irqrestore(&g_lk, fl);
    return v;
}
static void give_back(struct vm *v) {
    uint64_t fl = spin_lock_irqsave(&g_lk);
    v->busy = 0;
    spin_unlock_irqrestore(&g_lk, fl);
}

static long copy(struct vm *v, long ptr, int write) {
    static const uint8_t none[256];
    struct vm_copy c;
    long pages = 0;
    if (copyin(&c, (const void __user *)(uintptr_t)ptr, sizeof c) < 0)
        return -EFAULT;
    if (c.len > VM_COPY_MAX || c.addr > v->bytes || c.len > v->bytes - c.addr)
        return -EINVAL;
    for (uint64_t done = 0; done < c.len;) {
        uint64_t at = c.addr + done, off = at & (PAGE_SIZE - 1);
        uint64_t n = PAGE_SIZE - off;
        if (n > c.len - done)
            n = c.len - done;
        uint64_t p = vm_page(v, at, write);
        void __user *u = (void __user *)(uintptr_t)(c.buf + done);
        if (p) {
            void *k = (void *)(uintptr_t)(p + off);
            if ((write ? copyin(k, u, n) : copyout(u, k, n)) < 0)
                return -EFAULT;
            pages++;
        } else if (write) {
            return -ENOMEM;
        } else {
            if (n > sizeof none)
                n = sizeof none;
            if (copyout(u, none, n) < 0)
                return -EFAULT;
        }
        done += n;
    }
    return write ? 0 : pages;
}

static long run(struct vm *v, long ptr) {
    struct vm_run r;
    if (copyin(&r, (const void __user *)(uintptr_t)ptr, sizeof r) < 0)
        return -EFAULT;
    if (r.irq != -1 && (r.irq < 32 || r.irq > 255))
        return -EINVAL;
    if (r.irq != -1 && v->irq)
        return -EBUSY;
    if (r.irq != -1)
        v->irq = (uint32_t)r.irq;
    if (v->in_size)
        vm_answer(v, r.answer);
    r.why = r.port = r.size = r.in = r.data = r.pad = 0;
    r.addr = r.code = 0;
    uint64_t end = r.ms ? ktime_mono_ns() + (uint64_t)r.ms * 1000000u : 0;
    long rc;
    for (;;) {
        /* Calls run with interrupts off, and an interrupt is what ends most
         * turns: let it in, and whoever is to run next (section 4). */
        __asm__ volatile("sti; nop; cli" ::: "memory");                     /* GV7 */
        struct tcb *t = current_thread;
        if (signal_interruptible(t) || signal_kill_pending(t) || signal_fatal_pending(t)) {
            rc = -EINTR;                                                    /* GV14 */
            break;
        }
        if (end && ktime_mono_ns() >= end) {
            r.why = VM_X_TIME;
            rc = 0;
            break;
        }
        rc = vm_turn(v, &r);
        if (rc <= 0)
            break;
    }
    r.waiting = v->irq != 0;
    return copyout((void __user *)(uintptr_t)ptr, &r, sizeof r) < 0 ? -EFAULT : rc;
}

static long sys_vm(long op, long h, long ptr, long len, long a5, long a6) {
    (void)a5; (void)a6;
    if (!vm_kind())
        return -ENODEV;
    if (!cred_is_root() || !mac_may(MAC_ROOT))                              /* GV1 */
        return -EPERM;
    if (op == VM_INFO) {
        int paged = paged_only();
        if (paged < 0)
            return paged;
        struct vm_info i = { vm_kind(), VM_MAX_MIB, 0, (uint32_t)paged };
        uint64_t fl = spin_lock_irqsave(&g_lk);
        for (unsigned k = 0; k < VMS; k++)
            i.free += !g_vm[k];
        spin_unlock_irqrestore(&g_lk, fl);
        return copyout((void __user *)(uintptr_t)ptr, &i, sizeof i) < 0 ? -EFAULT : 0;
    }
    if (op == VM_CREATE)
        return create(len);
    if (op < VM_DESTROY || op > VM_RUN)
        return -EINVAL;
    long r;
    struct vm *v = take(h, &r);
    if (!v)
        return r;
    struct vm_state s;
    r = 0;
    switch (op) {
    case VM_DESTROY: {
        uint64_t fl = spin_lock_irqsave(&g_lk);
        g_vm[h % (long)VMS] = 0;
        spin_unlock_irqrestore(&g_lk, fl);
        destroy(v);
        return 0;
    }
    case VM_GET:
        r = vm_get(v, &s);
        if (!r && copyout((void __user *)(uintptr_t)ptr, &s, sizeof s) < 0)
            r = -EFAULT;
        break;
    case VM_SET:
        if (copyin(&s, (const void __user *)(uintptr_t)ptr, sizeof s) < 0)
            r = -EFAULT;
        else
            r = vm_set(v, &s);
        break;
    case VM_READ:
    case VM_WRITE:
        r = copy(v, ptr, op == VM_WRITE);
        break;
    default:
        r = run(v, ptr);
    }
    give_back(v);
    return r;
}

void sys_vm_register(void) {
    syscall_register(SYS_VM, sys_vm);
}
