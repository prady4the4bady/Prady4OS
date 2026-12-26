/* kernel/power/powerctl.h -- DDR-1243: SYS_POWER's ops, for the kernel and
 * programs. */
#pragma once

#define POWER_INFO  0           /* (struct power_info *, size) -> 0 */
#define POWER_SLEEP 1           /* (seconds until the alarm; 0: no alarm) -> 0 after the wake */

#define POWER_BATTERY 2         /* (n, struct battery_info *, size) -> 0; -ENODEV: no such
                                 * battery device; -EIO: the firmware's method failed (DDR-1244) */
#define POWER_BATTERY_SEEN 3    /* the same, but at once: the last known answer, -EAGAIN: none */

#define POWER_SLEEP_MAX 86399   /* the clock chip's alarm is a time of day */

enum { WOKE_NEVER, WOKE_ALARM, WOKE_BUTTON, WOKE_OTHER };

struct power_info {
    unsigned int can_sleep;
    unsigned int sleeps;        /* so far */
    unsigned int seconds;       /* the last one, by the clock chip */
    unsigned int woke_by;       /* WOKE_* */
    char blocker[16];           /* what prevents a sleep; "" if nothing does */
};

/* ~0: unknown, where not said otherwise. */
struct battery_info {
    unsigned int present;       /* 0: the bay is empty; then only mains is valid */
    unsigned int mains;         /* 1: plugged in, 0: not, 2: unknown */
    unsigned int state;         /* bits: 1 discharging, 2 charging, 4 critical */
    unsigned int percent;       /* 0 to 100, 255: unknown */
    unsigned int minutes;       /* until empty or full */
    unsigned int unit;          /* 0: mW and mWh, 1: mA and mAh */
    unsigned int rate, left, full, design;
    unsigned int millivolt;
};
