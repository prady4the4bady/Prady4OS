/* kernel/drivers/input/pointer.c — the one pointer that every mouse moves (DDR-1235 P3).
 *
 * The state was part of virtio_input.c until a second driver needed it. */
#include "pointer.h"
#include "display.h"
#include "virtio_gpu.h"
#include "irq.h"                         /* g_ticks */

extern uint32_t sys_mouse_poll_count(void);        /* kernel/syscall/sys_input.c */

static volatile int g_there;
static volatile int g_seen;              /* the picture follows the pointer */
/* Across and down: 0 to 2^31 - 1 for the whole screen. It starts in the middle. */
static volatile uint32_t g_at[2] = { 1u << 30, 1u << 30 };
static volatile int      g_wheel;
static uint32_t          g_holders[3];   /* devices that hold left, right, middle (M3) */
static volatile uint32_t g_buttons;
/* DDR-1026: SYS_MOUSE_POLL reads the state now, it is no queue. A press that is
 * over before the next poll is kept here, so that one poll still sees it.
 * DDR-1245: with the place of the first: bits 0 to 2 buttons, then 29 bits of
 * each of g_at. One word, since the poll runs on any CPU. */
static volatile uint64_t g_presses;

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

static void show(void) {
    uint32_t size[2];
    screen(size);
    virtio_gpu_pointer_at(pixel(g_at[0], size[0]), pixel(g_at[1], size[1]));
}

void pointer_moved(void) {
    __atomic_store_n(&g_seen, 1, __ATOMIC_RELEASE);
    show();
}

void pointer_unseen(void) {
    __atomic_store_n(&g_seen, 0, __ATOMIC_RELEASE);
    virtio_gpu_pointer_gone();
}

void pointer_screen(void) {
    if (__atomic_load_n(&g_seen, __ATOMIC_ACQUIRE))
        show();
}

/* The pixel that `where` is on. Below a smaller output there is no picture. */
static void place(uint32_t at[2], const volatile uint32_t where[2], const uint32_t size[2]) {
    at[0] = pixel(where[0], size[0]);
    at[1] = pixel(where[1], size[1]);
    virtio_gpu_inside(at);
}

static uint32_t from_step(uint32_t step) {
    return (step < POINTER_STEPS ? step : POINTER_STEPS - 1) << 16;
}

void pointer_pixel(const uint32_t step[2], int px[2]) {
    uint32_t size[2];
    screen(size);
    for (int a = 0; a < 2; a++)
        px[a] = (int)pixel(from_step(step[a]), size[a]);
}

void pointer_start(int picture) {
    __atomic_store_n(&g_there, 1, __ATOMIC_RELEASE);
    if (picture)
        pointer_moved();
}

void pointer_to(int axis, uint32_t step) {
    g_at[axis] = from_step(step);
}

void pointer_by(int dx, int dy) {
    const int by[2] = { dx, dy };
    uint32_t size[2], at[2];
    screen(size);
    place(at, g_at, size);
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
    uint64_t had = __atomic_load_n(&g_presses, __ATOMIC_SEQ_CST), all;
    do
        all = had ? had | bit : bit | (uint64_t)(g_at[0] >> 2) << 3 | (uint64_t)(g_at[1] >> 2) << 32;
    while (!__atomic_compare_exchange_n(&g_presses, &had, all, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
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
    place(at, g_at, size);
    *x = (int)at[0];
    *y = (int)at[1];
    *buttons = g_buttons;
    return 0;
}

uint32_t pointer_take_presses(int *x, int *y) {
    uint64_t p = __atomic_exchange_n(&g_presses, 0, __ATOMIC_SEQ_CST);
    if (!p)
        return 0;
    const uint32_t was[2] = { (uint32_t)(p >> 3 & 0x1FFFFFFF) << 2, (uint32_t)(p >> 32) << 2 };
    uint32_t size[2], at[2];
    screen(size);
    place(at, was, size);
    *x = (int)at[0];
    *y = (int)at[1];
    return (uint32_t)p & 7;
}

int pointer_take_wheel(void) {
    return __atomic_exchange_n(&g_wheel, 0, __ATOMIC_SEQ_CST);
}

uint32_t pointer_edges(void)     { return __atomic_load_n(&g_edges, __ATOMIC_RELAXED); }
uint32_t pointer_hold_max(void)  { return __atomic_load_n(&g_hold_max, __ATOMIC_RELAXED); }
uint32_t pointer_polls_max(void) { return __atomic_load_n(&g_polls_max, __ATOMIC_RELAXED); }
