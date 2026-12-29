/* kernel/san/race.h — races between processors (DDR-1262 part 3). Only in the test kernel built with SAN=race. */
#pragma once
#include <stdint.h>

#if SAN_RACE
void race_on(void);                        /* from here on accesses are watched */
void race_beat(void);                      /* from the heartbeat: prints what is new */
void race_tick(void);                      /* from the clock's interrupt: the self-test's arm R6 */
void race_start_test(void);                /* two threads; needs the scheduler and a second processor */

/* For the self-test. Reports about [a, a + n) are kept and not printed; an access that starts at a waits
 * for certain, until `done` is set or some two seconds are over. */
struct race_seen { uint32_t waited, reports; uint64_t ip, with; };
void race_force(const volatile void *a, uint64_t n, const uint32_t *done, struct race_seen *out);
void race_unforce(void);
#endif
