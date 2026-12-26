/* kernel/drivers/input/touch.c -- gestures (DDR-1245 section 3).
 *
 * A finger that comes down is not a click yet: it can be the first of two. */
#include "touch.h"
#include "pointer.h"
#include "irq.h"                         /* g_ticks */

#define NEAR    12                       /* pixels that a finger may tremble */
#define REST    50                       /* ticks until a resting finger is a right click */
#define STEP    40                       /* pixels for one step of the wheel */
#define LEFT    1u
#define RIGHT   2u

enum { IDLE, WAIT, DRAG, SCROLL, OVER };

static struct { int32_t id; uint32_t at[2]; int down; } g_f[TOUCH_SLOTS];
static int      g_state;
static unsigned g_a, g_b;                /* the fingers of the gesture: their slots */
static int32_t  g_ida, g_idb;
static uint32_t g_from[2];               /* where the first came down */
static uint64_t g_since;
static int      g_base;                  /* SCROLL: the height, in pixels, that was reported */

void touch_slot(unsigned slot, int32_t id, const uint32_t at[2]) {
    if (slot >= TOUCH_SLOTS)
        return;
    g_f[slot].down = id >= 0;
    g_f[slot].id = id;
    g_f[slot].at[0] = at[0];
    g_f[slot].at[1] = at[1];
}

static void go(const uint32_t at[2]) {
    pointer_to(0, at[0]);
    pointer_to(1, at[1]);
}

static void click(uint32_t button) {
    go(g_from);
    pointer_buttons(0, button);
    pointer_buttons(button, 0);
}

static int there(unsigned slot, int32_t id) {
    return g_f[slot].down && g_f[slot].id == id;
}

static int height(void) {                /* of both fingers together */
    int a[2], b[2];
    pointer_pixel(g_f[g_a].at, a);
    pointer_pixel(g_f[g_b].at, b);
    return (a[1] + b[1]) / 2;
}

static int far(void) {
    int a[2], b[2];
    pointer_pixel(g_from, a);
    pointer_pixel(g_f[g_a].at, b);
    int dx = a[0] - b[0], dy = a[1] - b[1];
    return dx * dx + dy * dy >= NEAR * NEAR;
}

void touch_report(void) {
    unsigned n = 0, other = TOUCH_SLOTS, one = TOUCH_SLOTS;
    for (unsigned i = 0; i < TOUCH_SLOTS; i++) {
        if (!g_f[i].down)
            continue;
        n++;
        if (one == TOUCH_SLOTS) one = i;
        if (g_state == WAIT && !(i == g_a && g_f[i].id == g_ida) && other == TOUCH_SLOTS)
            other = i;
    }
    if (g_state == IDLE && n) {
        g_state = WAIT;
        g_a = one;
        g_ida = g_f[one].id;
        g_from[0] = g_f[one].at[0];
        g_from[1] = g_f[one].at[1];
        g_since = g_ticks;
        go(g_from);
        pointer_unseen();
        for (unsigned i = one + 1; i < TOUCH_SLOTS && other == TOUCH_SLOTS; i++)
            if (g_f[i].down)
                other = i;               /* both came in one report */
    }
    if (g_state == WAIT) {
        if (!there(g_a, g_ida)) {
            click(LEFT);
            g_state = OVER;
        } else if (other < TOUCH_SLOTS) {
            g_b = other;
            g_idb = g_f[other].id;
            g_base = height();
            g_state = SCROLL;
        } else if (far()) {
            go(g_from);
            pointer_buttons(0, LEFT);
            g_state = DRAG;
        }
    }
    if (g_state == DRAG) {
        if (there(g_a, g_ida)) {
            go(g_f[g_a].at);
        } else {
            pointer_buttons(LEFT, 0);
            g_state = OVER;
        }
    } else if (g_state == SCROLL) {
        if (there(g_a, g_ida) && there(g_b, g_idb)) {
            int steps = (height() - g_base) / STEP;      /* down: the content comes along */
            g_base += steps * STEP;
            if (steps)
                pointer_wheel(steps);
        } else {
            g_state = OVER;
        }
    }
    if (g_state == OVER && !n)
        g_state = IDLE;
}

void touch_tick(void) {
    if (g_state == WAIT && g_ticks - g_since >= REST) {
        click(RIGHT);
        g_state = OVER;
    }
}

void touch_forget(void) {
    for (unsigned i = 0; i < TOUCH_SLOTS; i++)
        g_f[i].down = 0;
    if (g_state == DRAG)
        pointer_buttons(LEFT, 0);
    g_state = IDLE;
}
