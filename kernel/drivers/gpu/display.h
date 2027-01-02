/* kernel/drivers/gpu/display.h -- one display source, two backends (DDR-1142).
 *
 * virtio-gpu when it is up, otherwise the UEFI GOP framebuffer the loader
 * handed over, otherwise a VGA card of an emulator (DDR-1281), which then counts
 * as a GOP one. Every consumer of "the framebuffer" (sys_fb, the pointer's
 * absolute-coordinate scaling) asks here, never a backend directly, so a machine
 * with no virtio-gpu still has a desktop if its firmware set a video mode.
 */
#pragma once
#include <stdint.h>
#include "dispctl.h"

/* Read the loader's boot_fb block. Call once, early, while the low page is
 * still exactly as the loader left it. Records only; maps nothing. */
void display_capture_boot(void);

/* After PCIe enumeration (so virtio-gpu has had its chance): choose the
 * backend, map the GOP framebuffer if it is the one, print one "[fb] gop" line,
 * and -- under the "gop" probe -- draw the four-quadrant test pattern. */
void display_init(void);

/* The active framebuffer's size, stride in BYTES. 0 when there is no display.
 * Any out-pointer may be 0. It can change when a program switches the outputs. */
int display_size(uint32_t *w, uint32_t *h, uint32_t *stride_bytes);

/* The PHYSICAL address of a GOP framebuffer's first pixel (not page-aligned in
 * general), 0 when the framebuffer is not a GOP one. */
uint64_t display_gop(void);

/* Do these n rectangles lie on a screen of this size? */
int display_rects_ok(const struct disp_rect *r, unsigned n, uint32_t w, uint32_t h);

/* Push what changed to the scanout: n rectangles, or everything with n = 0.
 * 0, -EINVAL, -EIO or -ENODEV. A GOP framebuffer IS the scanout, so there is
 * nothing to push. */
int display_present(const struct disp_rect *r, unsigned n);
