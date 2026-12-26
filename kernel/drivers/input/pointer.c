/* kernel/drivers/input/pointer.c — the one pointer that every mouse moves (DDR-1235 P3).
 *
 * The state was part of virtio_input.c until a second driver needed it. */
#include "pointer.h"
#include "display.h"
#include "virtio_gpu.h"
#include "irq.h"                         /* g_ticks */

extern uint32_t sys_mouse_poll_count(void);        /* kernel/syscall/sys_input.c */

static volatile int g_there;
/* Across and down: 0 to 2^31 - 1 for the whole screen. It starts in the middle. */
static volatile uint32_t g_at[2] = { 1u << 30, 1u << 30 };
static volatile int      g_wheel;
static uint32_t          g_holders[3];   /* devices that hold left, right, middle (M3) */
static volatile uint32_t g_buttons;
/* DDR-1026: SYS_MOUSE_POLL reads the state now, it is no queue. A press that is
 * over before the next poll is kept here, so that one poll still sees it. */
static volatile uint32_t g_presses;

static volatile uint32_t g_edges, g_hold_max, g_polls_max;
static uint64_t g_down_tick;
static uint32_t g_polls_then;

static void screen(uint32_t size[2]) {
    if (!display_size(&size[0], &size[1], 0) || !size[0] || !size[1]) {
        size[0] = 1024;                  /* DDR-1142 */
        size[1] = 768;
    }
}

static uint32_t pixel(uint32_t at, uint32_t size) {
    return (uint32_t)((uint64_t)at * size >> 31);
}

void pointer_moved(void) {
    uint32_t size[2];
    screen(size);
    virtio_gpu_pointer_at(pixel(g_at[0], size[0]), pixel(g_at[1], size[1]));
}

void pointer_screen(void) {
    if (__atomic_load_n(&g_there, __ATOMIC_ACQUIRE))
        pointer_moved();
}

/* The pixel it is on. Below a smaller output there is no picture. */
static void place(uint32_t at[2], const uint32_t size[2]) {
    at[0] = pixel(g_at[0], size[0]);
    at[1] = pixel(g_at[1], size[1]);
    virtio_gpu_inside(at);
}

void pointer_start(void) {
    __atomic_store_n(&g_there, 1, __ATOMIC_RELEASE);
    pointer_moved();
}

void pointer_to(int axis, uint32_t step) {
    if (step >= POINTER_STEPS) step = POINTER_STEPS - 1;
    g_at[axis] = step << 16;
}

void pointer_by(int dx, int dy) {
    const int by[2] = { dx, dy };
    uint32_t size[2], at[2];
    screen(size);
    place(at, size);
    for (int a = 0; a < 2; a++) {
        if (!by[a]) continue;
        int64_t p = (int64_t)at[a] + by[a];
        if (p < 0) p = 0;
        if (p >= size[a]) p = (int64_t)size[a] - 1;
        /* The middle of the pixel: the way back to pixels then always gives p. */
        g_at[a] = (uint32_t)(((2 * (uint64_t)p + 1) << 30) / size[a]);
    }
}

void pointer_wheel(int steps) {
    __atomic_add_fetch(&g_wheel, steps, __ATOMIC_SEQ_CST);
}

static void pressed(uint32_t bit) {
    __atomic_add_fetch(&g_edges, 1, __ATOMIC_RELAXED);
    __atomic_or_fetch(&g_presses, bit, __ATOMIC_SEQ_CST);
    g_down_tick = g_ticks;
    g_polls_then = sys_mouse_poll_count();
    g_buttons |= bit;
}

static void released(uint32_t bit) {
    uint32_t held = (uint32_t)(g_ticks - g_down_tick);
    uint32_t polls = sys_mouse_poll_count() - g_polls_then;
    if (held > g_hold_max) g_hold_max = held;
    if (polls > g_polls_max) g_polls_max = polls;
    g_buttons &= ~bit;
}

void pointer_buttons(uint32_t was, uint32_t now) {
    for (unsigned b = 0; b < 3; b++) {
        uint32_t bit = 1u << b;
        if (!((was ^ now) & bit)) continue;
        if (now & bit) {
            if (g_holders[b]++ == 0) pressed(bit);
        } else if (--g_holders[b] == 0) {
            released(bit);
        }
    }
}

int pointer_state(int *x, int *y, uint32_t *buttons) {
    uint32_t size[2], at[2];
    if (!__atomic_load_n(&g_there, __ATOMIC_ACQUIRE))
        return -1;
    screen(size);
    place(at, size);
    *x = (int)at[0];
    *y = (int)at[1];
    *buttons = g_buttons;
    return 0;
}

uint32_t pointer_take_presses(void) {
    return __atomic_exchange_n(&g_presses, 0, __ATOMIC_SEQ_CST);
}
int pointer_take_wheel(void) {
    return __atomic_exchange_n(&g_wheel, 0, __ATOMIC_SEQ_CST);
}

uint32_t pointer_edges(void)     { return __atomic_load_n(&g_edges, __ATOMIC_RELAXED); }
uint32_t pointer_hold_max(void)  { return __atomic_load_n(&g_hold_max, __ATOMIC_RELAXED); }
uint32_t pointer_polls_max(void) { return __atomic_load_n(&g_polls_max, __ATOMIC_RELAXED); }
