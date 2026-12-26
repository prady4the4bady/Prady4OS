/* kernel/power/powerctl.h -- DDR-1243: SYS_POWER's ops, for the kernel and
 * programs. */
#pragma once

#define POWER_INFO  0           /* (struct power_info *, size) -> 0 */
#define POWER_SLEEP 1           /* (seconds until the alarm; 0: no alarm) -> 0 after the wake */

#define POWER_SLEEP_MAX 86399   /* the clock chip's alarm is a time of day */

enum { WOKE_NEVER, WOKE_ALARM, WOKE_BUTTON, WOKE_OTHER };

struct power_info {
    unsigned int can_sleep;
    unsigned int sleeps;        /* so far */
    unsigned int seconds;       /* the last one, by the clock chip */
    unsigned int woke_by;       /* WOKE_* */
    char blocker[16];           /* what prevents a sleep; "" if nothing does */
};
