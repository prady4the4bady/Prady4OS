/* kernel/drivers/gpu/vga.h -- an emulated VGA card's own mode registers (DDR-1281 P1). */
#pragma once
#include "boot_info.h"

/* Set a mode and describe its picture memory in *fb, as a UEFI loader would.
 * 1: done, 0: no card that this driver knows, -1: the card refused. */
int vga_start(struct boot_fb *fb);
int vga_again(const struct boot_fb *fb);     /* the same mode after a sleep: 0 or -EIO */
