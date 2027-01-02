/* kernel/drivers/input/ps2mouse.h -- a mouse on the PS/2 port (DDR-1281 P2). */
#pragma once
#include <stdint.h>

struct ps2mouse_bytes {                 /* a report that is coming in */
    uint8_t  b[4];
    unsigned n, len;                    /* bytes here; bytes in a report, 0: no mouse */
    uint64_t when;                      /* of the last byte, in ticks */
};
struct ps2mouse_report {
    int dx, dy, wheel;                  /* right, down, up */
    uint32_t buttons;                   /* left 1, right 2, middle 4 */
};

void ps2mouse_init(void);               /* at boot: look for one */
void ps2mouse_wake(void);               /* after a sleep, interrupts off */
void ps2mouse_feed(uint8_t b);          /* a byte of the mouse. Boot CPU, interrupts off. */
/* One byte more: 1 when the report is whole. */
int  ps2mouse_take(struct ps2mouse_bytes *in, uint8_t b, uint64_t now, struct ps2mouse_report *r);
