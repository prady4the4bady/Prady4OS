/* kernel/drivers/input/touch.h -- fingers on a screen become the pointer (DDR-1245).
 * All on the boot CPU with interrupts off, like the pointer's own functions. */
#ifndef PRADYOS_TOUCH_H
#define PRADYOS_TOUCH_H
#include <stdint.h>

#define TOUCH_SLOTS 10u

/* One slot changed. id < 0: the finger is gone. at: 0 to POINTER_STEPS - 1. */
void touch_slot(unsigned slot, int32_t id, const uint32_t at[2]);
void touch_report(void);                /* the report is complete */
void touch_tick(void);                  /* from the timer */
void touch_forget(void);                /* the device was reset: no finger, no button */
#endif
