/* kernel/aether/tune.h -- the numbers of the kernel that an agent may propose to
 * change (DDR-1254 P5). The kernel keeps the bounds; a human approves. */
#ifndef PRADYOS_TUNE_H
#define PRADYOS_TUNE_H

#include <stdint.h>

#define TUNE_SLICE     0u     /* ticks an ordinary thread runs at a time        */
#define TUNE_WRITEBACK 1u     /* ticks until a changed file page is written     */
#define TUNE_RECLAIM   2u     /* free pages below which pages go to swap        */
#define TUNE_COUNT     3u

struct tune_req { uint32_t knob, value; };      /* the payload of ACTION_TUNE   */

extern uint32_t g_tune[TUNE_COUNT];
static inline uint32_t tune(unsigned knob) { return __atomic_load_n(&g_tune[knob], __ATOMIC_RELAXED); }

int  tune_ok(const struct tune_req *q);         /* a knob, and within its bounds */
void tune_register(void);

#endif /* PRADYOS_TUNE_H */
