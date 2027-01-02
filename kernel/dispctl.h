/* kernel/dispctl.h -- DDR-1242: SYS_FB_FLUSH's rectangles and SYS_DISPLAY's ops,
 * for the kernel and programs. */
#pragma once

#define DISP_RECTS_MAX 16       /* in one SYS_FB_FLUSH */
struct disp_rect { unsigned int x, y, w, h; };

#define DISP_INFO  0            /* (struct disp_info *, size) -> 0 */
#define DISP_POINTER 1          /* (image, DISP_POINTER_BYTES); (0, 0) hides it */
#define DISP_POINTER_SIDE  64   /* BGRA; the tip is the first pixel */
#define DISP_POINTER_BYTES (DISP_POINTER_SIDE * DISP_POINTER_SIDE * 4)

#define DISP_OUTPUTS 4
#define DISP_WHERE  2           /* (struct disp_rect [DISP_OUTPUTS], size): each output's part; w 0: dark */
#define DISP_SWITCH 3           /* use the outputs as they are now; then map again */

/* Only with the probes of smoke-display, -pointer and -monitors. */
#define DISP_HOLD  90           /* (1: do not look at the device's answers, 0: do) */
#define DISP_IRQ   91           /* (0: the device's interrupt off, 1: on) */
#define DISP_SPOIL 92           /* the next transfer names no resource */
#define DISP_SLOT  93           /* (1: take a request slot as a switch does; 0: give it back -> 1: untouched) */

struct disp_info {
    unsigned int  width, height;
    unsigned int  waiting;      /* callers that sleep in SYS_FB_FLUSH */
    unsigned int  pad;
    unsigned long frames;       /* ended */
    unsigned long transfers, kicks;
    unsigned long by_irq, by_hand;      /* who saw a frame end */
    unsigned long changes;              /* the device's outputs were different */
};
