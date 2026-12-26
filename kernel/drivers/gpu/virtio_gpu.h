/* kernel/drivers/gpu/virtio_gpu.h — VirtIO-GPU 2D framebuffer (ADR-028, DDR-1242). */
#pragma once
#include <stdint.h>
#include "dispctl.h"

/* Bring up a virtio-gpu device. Called once from kmain's PCIe scan; it waits
 * with hlt, because the boot thread must not sleep. */
void virtio_gpu_init(uint8_t bus, uint8_t dev, uint8_t func);

/* The scanout framebuffer (BGRA8888) and its geometry, or 0 if no GPU is up. */
uint8_t *virtio_gpu_fb(uint32_t *w, uint32_t *h, uint32_t *stride);

/* Show what changed: n rectangles that lie on the screen, or everything with
 * n = 0. Sleeps until the device has shown it. 0 or -EIO. */
int virtio_gpu_present(const struct disp_rect *r, unsigned n);

void virtio_gpu_info(struct disp_info *i);
long virtio_gpu_test(long op, long arg);        /* DISP_HOLD and above */
