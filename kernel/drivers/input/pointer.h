/* kernel/drivers/input/pointer.h — the one pointer that every mouse moves (DDR-1235 P3). */
#ifndef PRADYOS_POINTER_H
#define PRADYOS_POINTER_H
#include <stdint.h>

#define POINTER_STEPS 32768u             /* an absolute axis goes from 0 to 32767 */

void pointer_start(void);                /* a device is there. Any CPU. */

/* For the drivers. The boot CPU only, with interrupts off: both feed it from
 * their interrupts, and none of this has a lock. */
void pointer_to(int axis, uint32_t step);          /* axis 0 across, 1 down */
void pointer_by(int dx, int dy);                   /* pixels, right and down */
/* A report has been read: show the pointer where it is now. */
void pointer_moved(void);
/* The screen has another size now. */
void pointer_screen(void);
void pointer_wheel(int steps);                     /* up is positive */
void pointer_buttons(uint32_t was, uint32_t now);  /* what this device held, and holds */

/* For SYS_MOUSE_POLL. Any CPU. */
int      pointer_state(int *x, int *y, uint32_t *buttons);   /* 0, or -1: no device yet */
uint32_t pointer_take_presses(void);     /* presses that no program has seen; clears them */
int      pointer_take_wheel(void);       /* steps since the last call */

/* For the heartbeat line. */
uint32_t pointer_edges(void);            /* presses the drivers saw (DDR-941) */
uint32_t pointer_hold_max(void);         /* the longest press, in ticks (DDR-1025) */
uint32_t pointer_polls_max(void);        /* most SYS_MOUSE_POLL calls in one press (DDR-1025) */
#endif
