/* kernel/drivers/gpu/virtio_gpu.h — VirtIO-GPU 2D framebuffer (ADR-028, DDR-1242). */
#pragma once
#include <stdint.h>
#include "dispctl.h"

/* Bring up a virtio-gpu device. Called once from kmain's PCIe scan; it waits
 * with hlt, because the boot thread must not sleep. */
void virtio_gpu_init(uint8_t bus, uint8_t dev, uint8_t func);

#define VIRTIO_GPU_MAX_PAGES 4096u              /* a framebuffer: 16 MiB */

/* The framebuffer's size (BGRA8888). 0 if no GPU is up. */
int virtio_gpu_size(uint32_t *w, uint32_t *h, uint32_t *stride);

/* Its page i, with a reference for the caller; 0 after the last. Start at 0: that
 * sets *gen. VIRTIO_GPU_AGAIN: there is another framebuffer now. */
#define VIRTIO_GPU_AGAIN 1ull
uint64_t virtio_gpu_page(uint32_t *gen, uint32_t i);

/* Use the outputs as the device reports them now. Sleeps. 0, -EBUSY, -ENOMEM,
 * -EIO or -ENODEV. After -EIO too the framebuffer may be another one. */
int virtio_gpu_switch(void);
void virtio_gpu_outputs(struct disp_rect out[DISP_OUTPUTS]);

/* Show what changed: n rectangles, or everything with n = 0. Sleeps until the
 * device has shown it. 0, -EIO, or -EINVAL when one is not on the screen. */
int virtio_gpu_present(const struct disp_rect *r, unsigned n);

/* The pointer that the device draws over the picture. image(): the memory for
 * DISP_POINTER_BYTES, or 0 without a device; show() sends it, sleeps, and
 * returns 0 or -EIO. at() may be called in an interrupt. */
uint8_t *virtio_gpu_pointer_image(void);
int virtio_gpu_pointer_show(void);
void virtio_gpu_pointer_hide(void);
void virtio_gpu_pointer_at(uint32_t x, uint32_t y);
void virtio_gpu_pointer_gone(void);      /* until the next _at (DDR-1245) */
/* Move a place below a smaller output up to its lowest line. */
void virtio_gpu_inside(uint32_t at[2]);

void virtio_gpu_info(struct disp_info *i);
long virtio_gpu_test(long op, long arg);        /* DISP_HOLD and above */
