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
#include "display.h"    /* DDR-1142: virtio-gpu or GOP */
#include "virtio_gpu.h" /* DDR-1242: counters and the gate's ops */
#include "fwcfg.h"      /* probe_enabled */

#define FB_USER_VA 0x8700000000ull   /* below the mmap arena (VMM_MMAP_BASE) */

struct fb_info { uint32_t width, height, stride, bpp; };

static long sys_fb_info(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    uint32_t w, h, stride;
    if (!display_fb(&w, &h, &stride, 0))
        return -ENODEV;
    struct fb_info fi = { w, h, stride, 32 };
    if (copyout((void __user *)a1, &fi, sizeof fi) < 0)
        return -EFAULT;
    return 0;
}

static long sys_fb_map_locked(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a1; (void)a2; (void)a3; (void)a4;
    uint32_t w, h, stride;
    uint64_t fb_phys;
    if (!display_fb(&w, &h, &stride, &fb_phys))
        return -ENODEV;
    struct tcb *t = current_thread;
    /* DDR-1142: map the PHYSICAL address the backend reports. This used to be
     * `phys = (uintptr_t)fb` ("identity-mapped: phys == kvirt"), true of
     * virtio-gpu's PMM buffer and false of a GOP framebuffer, which is device
     * memory outside the identity map. A GOP base need not be page-aligned, so
     * the in-page offset is carried into the returned VA. */
    uint64_t off  = fb_phys & (PAGE_SIZE - 1);
    uint64_t phys = fb_phys - off;
    uint64_t bytes = off + (uint64_t)stride * h;
    uint64_t npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    /* DDR-729: PTE_SW_SHARED marks this a VIEW of the GPU-owned scanout frames, so
     * vmm_destroy_address_space (free_subtree) never frees them when a client that
     * mapped the FB exits — the GPU resource is not the client's private memory. */
    uint64_t flags = VMM_USER | VMM_RW | VMM_NX | PTE_SW_SHARED;  /* data surface; never executable */
    for (uint64_t i = 0; i < npages; i++) {
        if (vmm_map_in(t->cr3, FB_USER_VA + i * PAGE_SIZE,
                       phys + i * PAGE_SIZE, flags) != 0)
            return -ENOMEM;                       /* partial map: caller won't use it */
    }
    return (long)(FB_USER_VA + off);
}

/* (rects, n): show what changed; n = 0 is everything (DDR-1242). */
static long sys_fb_flush(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    struct disp_rect r[DISP_RECTS_MAX];
    uint32_t w, h;
    if (!cred_is_root())
        return -EPERM;                       /* DDR-1222 A4 */
    if (!display_fb(&w, &h, 0, 0))
        return -ENODEV;
    if (a2 < 0 || a2 > DISP_RECTS_MAX)
        return -EINVAL;
    unsigned n = (unsigned)a2;
    if (n && copyin(r, (const void __user *)a1, n * sizeof r[0]) < 0)
        return -EFAULT;
    for (unsigned k = 0; k < n; k++)
        if (!r[k].w || !r[k].h || r[k].x >= w || r[k].w > w - r[k].x ||
            r[k].y >= h || r[k].h > h - r[k].y)
            return -EINVAL;
    return display_present(r, n) == 0 ? 0 : -EIO;
}

static long sys_display(long op, long ptr, long len, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct disp_info i = { 0 };
    if (!cred_is_root())
        return -EPERM;
    if (!display_fb(&i.width, &i.height, 0, 0))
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
    if (op >= DISP_HOLD && (probe_enabled("display") || probe_enabled("pointer")))
        return virtio_gpu_test(op, ptr);
    return -EINVAL;
}

/* DDR-1181 §3.3: mapping the framebuffer changes the caller's address space. */
static long sys_fb_map(long a1, long a2, long a3, long a4, long a5, long a6) {
    if (!cred_is_root())
        return -EPERM;                       /* DDR-1222 A4 */
    struct tcb *t = current_thread;
    mm_lock(t);
    long rc = sys_fb_map_locked(a1, a2, a3, a4, a5, a6);
    mm_unlock(t);
    return rc;
}

void sys_fb_register(void) {
    syscall_register(SYS_FB_INFO,  sys_fb_info);
    syscall_register(SYS_FB_MAP,   sys_fb_map);
    syscall_register(SYS_FB_FLUSH, sys_fb_flush);
    syscall_register(SYS_DISPLAY,  sys_display);
}
