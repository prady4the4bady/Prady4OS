/* kernel/syscall/sys_fb.c — ring-3 framebuffer surface NSI (Layer 7, DDR-702).
 *
 * Three handlers over the active display (DDR-1142: virtio-gpu, ADR-028, or
 * the UEFI GOP framebuffer the loader handed over): query geometry, map the
 * front buffer into the caller for direct drawing, and present it. With no
 * display up, all three return -ENODEV so a ring-3 program degrades cleanly.
 */
#include "cred.h"
#include "syscall.h"
#include "sched.h"
#include "mm.h"           /* DDR-1181 */
#include "uaccess.h"
#include "errno.h"
#include "vmm.h"
#include "pmm.h"          /* PAGE_SIZE */
#include "kheap.h"        /* ptnode_free */
#include "display.h"    /* DDR-1142: virtio-gpu or GOP */
#include "virtio_gpu.h" /* DDR-1242: counters and the gate's ops */
#include "pointer.h"
#include "fwcfg.h"      /* probe_enabled */

#define FB_USER_VA 0x8700000000ull   /* below the mmap arena (VMM_MMAP_BASE) */

struct fb_info { uint32_t width, height, stride, bpp; };

static long sys_fb_info(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    uint32_t w, h, stride;
    if (!display_size(&w, &h, &stride))
        return -ENODEV;
    struct fb_info fi = { w, h, stride, 32 };
    if (copyout((void __user *)a1, &fi, sizeof fi) < 0)
        return -EFAULT;
    return 0;
}

static void drop_page(uint64_t phys) {
    ptnode_free((void *)(uintptr_t)phys);
}

/* The virtio GPU's framebuffer is memory with a count of its users, like
 * MAP_SHARED memory: a program that still maps an old one keeps it alive. */
static long map_pages(uint64_t cr3) {
    uint32_t gen = 0, i = 0;
    for (;;) {
        if (!i)                         /* what an earlier call mapped */
            vmm_unmap_range_flush(cr3, FB_USER_VA, VIRTIO_GPU_MAX_PAGES, drop_page);
        uint64_t at = virtio_gpu_page(&gen, i);
        if (at == VIRTIO_GPU_AGAIN) {
            i = 0;
            continue;
        }
        if (!at)
            return (long)FB_USER_VA;
        if (vmm_map_in(cr3, FB_USER_VA + (uint64_t)i * PAGE_SIZE, at,
                       VMM_USER | VMM_RW | VMM_NX | PTE_SW_SHMEM) != 0) {
            drop_page(at);
            vmm_unmap_range_flush(cr3, FB_USER_VA, i, drop_page);
            return -ENOMEM;
        }
        i++;
    }
}

static long sys_fb_map_locked(void) {
    uint32_t h, stride;
    uint64_t cr3 = current_thread->cr3;
    if (!display_size(0, &h, &stride))
        return -ENODEV;
    uint64_t gop = display_gop();
    if (!gop)
        return map_pages(cr3);
    /* DDR-1142: device memory outside the identity map. A GOP base need not be
     * page-aligned, so the in-page offset is carried into the returned VA. */
    uint64_t off  = gop & (PAGE_SIZE - 1);
    uint64_t npages = (off + (uint64_t)stride * h + PAGE_SIZE - 1) / PAGE_SIZE;
    /* DDR-729: PTE_SW_SHARED: a view of memory that no address space owns. */
    uint64_t flags = VMM_USER | VMM_RW | VMM_NX | PTE_SW_SHARED;  /* data surface; never executable */
    for (uint64_t i = 0; i < npages; i++) {
        if (vmm_map_in(cr3, FB_USER_VA + i * PAGE_SIZE,
                       gop - off + i * PAGE_SIZE, flags) != 0)
            return -ENOMEM;                       /* partial map: caller won't use it */
    }
    return (long)(FB_USER_VA + off);
}

/* (rects, n): show what changed; n = 0 is everything (DDR-1242). */
static long sys_fb_flush(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    struct disp_rect r[DISP_RECTS_MAX];
    if (!cred_is_root())
        return -EPERM;                       /* DDR-1222 A4 */
    if (!display_size(0, 0, 0))
        return -ENODEV;
    if (a2 < 0 || a2 > DISP_RECTS_MAX)
        return -EINVAL;
    unsigned n = (unsigned)a2;
    if (n && copyin(r, (const void __user *)a1, n * sizeof r[0]) < 0)
        return -EFAULT;
    return display_present(r, n);
}

static long sys_display(long op, long ptr, long len, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct disp_info i = { 0 };
    if (!cred_is_root())
        return -EPERM;
    if (!display_size(&i.width, &i.height, 0))
        return -ENODEV;
    if (op == DISP_INFO) {
        if (len != (long)sizeof i)
            return -EINVAL;
        virtio_gpu_info(&i);
        return copyout((void __user *)ptr, &i, sizeof i) < 0 ? -EFAULT : 0;
    }
    if (op == DISP_POINTER) {
        uint8_t *image = virtio_gpu_pointer_image();
        if (!image)
            return -ENODEV;
        if (!ptr && !len) {
            virtio_gpu_pointer_hide();
            return 0;
        }
        if (len != DISP_POINTER_BYTES)
            return -EINVAL;
        if (copyin(image, (const void __user *)ptr, DISP_POINTER_BYTES) < 0)
            return -EFAULT;
        return virtio_gpu_pointer_show() == 0 ? 0 : -EIO;
    }
    if (op == DISP_WHERE) {
        struct disp_rect out[DISP_OUTPUTS] = { { 0, 0, i.width, i.height } };
        if (len != (long)sizeof out)
            return -EINVAL;
        if (!display_gop())
            virtio_gpu_outputs(out);
        return copyout((void __user *)ptr, out, sizeof out) < 0 ? -EFAULT : 0;
    }
    if (op == DISP_SWITCH) {
        long rc = virtio_gpu_switch();
        if (rc == 0)
            pointer_screen();
        return rc;
    }
    if (op >= DISP_HOLD && (probe_enabled("display") || probe_enabled("pointer") ||
                            probe_enabled("monitors")))
        return virtio_gpu_test(op, ptr);
    return -EINVAL;
}

/* DDR-1181 §3.3: mapping the framebuffer changes the caller's address space. */
static long sys_fb_map(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (!cred_is_root())
        return -EPERM;                       /* DDR-1222 A4 */
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_fb_map_locked();
    mm_unlock(t);
    return rc;
}

void sys_fb_register(void) {
    syscall_register(SYS_FB_INFO,  sys_fb_info);
    syscall_register(SYS_FB_MAP,   sys_fb_map);
    syscall_register(SYS_FB_FLUSH, sys_fb_flush);
    syscall_register(SYS_DISPLAY,  sys_display);
}
