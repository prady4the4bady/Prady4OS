/* kernel/power/power.h -- DDR-1243: suspend to RAM. */
#pragma once
#include <stdint.h>
#include "powerctl.h"

/* A driver of a device that loses its state in a suspend. A driver without the
 * three functions cannot start its device again, so the machine does not sleep. */
struct power_driver {
    const char *name;
    int  (*idle)(void);             /* 1: the device works on nothing; looks itself.
                                     * -1: a thread has to end that work, so not while
                                     * the threads are held */
    void (*stop)(void);             /* interrupts off, after idle() said 1 */
    int  (*start)(void);            /* 0, or -errno; in a thread, which may sleep */
};

/* Called once by a driver when its first device works. *d is copied. */
void power_register(const struct power_driver *d);

int  power_sleep(uint32_t seconds);
void power_info(struct power_info *i);

/* At boot: whether the machine can sleep, or what prevents it. */
void power_say(void);

void power_disk_probe(void);    /* tests: §9.3 */
void power_usb_probe(void);     /* §10.4 */
