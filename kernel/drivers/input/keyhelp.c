/* kernel/drivers/input/keyhelp.c -- keyboards for hands that need help (DDR-1245
 * section 5): between the keyboards and the decoder's ps2kbd_key.
 *
 * A key is its set-1 code, with 0x80 for one that has the prefix E0. */
#include "keyhelp.h"
#include "ps2kbd.h"
#include "pointer.h"
#include "spinlock.h"
#include "errno.h"
#include "irq.h"                         /* g_ticks */

/* The settings are one word, since any CPU may change them. */
#define STICKY      1ull
#define MOUSE       2ull
#define SLOW(w)     ((uint32_t)(w) >> 16)
#define BOUNCE(w)   ((uint32_t)((w) >> 32))
static volatile uint64_t g_set;
static volatile uint32_t g_shown;        /* KMOD_* that wait, << 8: that stay */

/* ---- all below on the boot CPU ------------------------------------------------ */

static uint64_t g_now;                   /* the settings that were last acted on */

enum { UP, WAITS, REFUSED, COUNTS, MOVES };     /* where the press went */
static uint8_t  g_key[256];
static uint64_t g_when[256];             /* the tick of the last press or release */
static unsigned g_waits;                 /* keys in WAITS */

/* Sticky keys: a bit for each key of g_mod. */
static const uint8_t g_mod[8] = { 0x2A, 0x36, 0x1D, 0x9D, 0x38, 0xB8, 0xDB, 0xDC };
static uint8_t g_wait, g_stay;
static uint8_t g_held;                   /* down on a keyboard, sticky keys being on */
static uint8_t g_alone;                  /* of those: nothing else was pressed since */
static int     g_user = -1;              /* the key that used what waits */
static int     g_lone, g_fives;          /* five times Shift */
static uint64_t g_first;

static uint8_t mod(uint8_t key) {
    for (int i = 0; i < 8; i++)
        if (g_mod[i] == key)
            return (uint8_t)(1u << i);
    return 0;
}

static void lift(uint8_t mods) {         /* those that nobody holds */
    for (int i = 0; i < 8; i++)
        if (mods & ~g_held & (1u << i))
            ps2kbd_key(g_mod[i], 0);
}

static void used(void) {
    if (g_user < 0)
        return;
    uint8_t w = g_wait;
    g_user = -1;
    g_wait = 0;
    lift(w);
}

static void unstick(void) {
    uint8_t w = g_wait | g_stay;
    g_wait = g_stay = 0;
    g_user = -1;
    lift(w);
    g_held = g_alone = 0;
}

static void sticky(uint8_t key, int down, int repeat) {
    uint8_t m = mod(key);
    if (!(g_now & STICKY)) {
        ps2kbd_key(key, down);
        return;
    }
    if (!m) {
        if (down && !repeat) {
            used();
            g_alone = 0;
            if (g_wait)
                g_user = key;
        }
        ps2kbd_key(key, down);
        if (!down && g_user == key)
            used();
        return;
    }
    if (repeat)
        return;
    if (down) {
        used();
        g_held |= m;
        g_alone |= m;
        if (!((g_wait | g_stay) & m))
            ps2kbd_key(key, 1);
        return;
    }
    g_held &= (uint8_t)~m;
    if (!(g_alone & m)) {
        if (!((g_wait | g_stay) & m))
            ps2kbd_key(key, 0);
        return;
    }
    g_alone &= (uint8_t)~m;
    if (g_stay & m) {
        g_stay &= (uint8_t)~m;
        ps2kbd_key(key, 0);
    } else if (g_wait & m) {
        g_wait &= (uint8_t)~m;
        g_stay |= m;
    } else {
        g_wait |= m;
    }
}

/* ---- mouse keys: 0x47 to 0x53, the keypad ------------------------------------- */

#define PAD0    0x47
#define PAD(k)  ((k) >= PAD0 && (k) <= 0x53 && (k) != 0x4A)
#define PAUSE   20                       /* ticks before the pointer goes on by itself */
#define FASTEST 10                       /* pixels per tick */
#define LEFT    1u
#define RIGHT   2u
static const int8_t g_dx[13] = { -1, 0, 1, 0, -1, 0, 1, 0, -1, 0, 1, 0, 0 };
static const int8_t g_dy[13] = { -1, -1, -1, 0, 0, 0, 0, 0, 1, 1, 1, 0, 0 };
static uint16_t g_dirs;
static uint64_t g_dirs_since;
static int      g_drag;

static void drag(int on) {
    if (on != g_drag)
        pointer_buttons(on ? 0 : LEFT, on ? LEFT : 0);
    g_drag = on;
}

static void by(int dx, int dy) {
    pointer_by(dx, dy);
    pointer_moved();
}

static void pad(uint8_t key, int down) {
    unsigned i = key - PAD0;
    if (g_dx[i] || g_dy[i]) {
        if (!down) {
            g_dirs &= (uint16_t)~(1u << i);
            return;
        }
        if (!g_dirs)
            g_dirs_since = g_ticks;
        g_dirs |= (uint16_t)(1u << i);
        by(g_dx[i], g_dy[i]);
    } else if (down) {
        if (key == 0x52 || key == 0x53) {
            drag(key == 0x52);
        } else {
            uint32_t b = key == 0x4C ? LEFT : RIGHT;
            pointer_buttons(0, b);
            pointer_buttons(b, 0);
        }
    }
}

static void pad_tick(void) {
    uint64_t t = g_ticks - g_dirs_since;
    if (!g_dirs || t < PAUSE)
        return;
    int dx = 0, dy = 0, fast = 1 + (int)((t - PAUSE) / 10);
    if (fast > FASTEST) fast = FASTEST;
    for (unsigned i = 0; i < 13; i++)
        if (g_dirs & (1u << i)) {
            dx += g_dx[i];
            dy += g_dy[i];
        }
    dx = (dx > 0) - (dx < 0);
    dy = (dy > 0) - (dy < 0);
    if (dx || dy)
        by(dx * fast, dy * fast);
}

/* ---- the way of a key --------------------------------------------------------- */

static void settle(void) {
    uint64_t s = __atomic_load_n(&g_set, __ATOMIC_ACQUIRE), was = g_now;
    g_now = s;
    if (was & ~s & STICKY)
        unstick();
    if (was & ~s & MOUSE) {
        g_dirs = 0;
        drag(0);
    }
    if (~was & s & MOUSE)
        pointer_start(1);
}

static void show(void) {
    static const uint8_t bit[8] = { KMOD_SHIFT, KMOD_SHIFT | KMOD_SHIFT_R, KMOD_CTRL, KMOD_CTRL | KMOD_CTRL_R,
                                    KMOD_ALT, KMOD_ALT | KMOD_ALT_R, KMOD_META, KMOD_META | KMOD_META_R };
    uint32_t v = 0;
    for (int i = 0; i < 8; i++) {
        if (g_wait >> i & 1) v |= bit[i];
        if (g_stay >> i & 1) v |= (uint32_t)bit[i] << 8;
    }
    __atomic_store_n(&g_shown, v, __ATOMIC_RELEASE);
}

static void count(uint8_t key) {
    int shift = key == 0x2A || key == 0x36;
    g_lone = shift;
    if (!shift)
        g_fives = 0;
    if ((g_now & MOUSE) && PAD(key)) {
        g_key[key] = MOVES;
        pad(key, 1);
    } else {
        g_key[key] = COUNTS;
        sticky(key, 1, 0);
    }
}

static void five_times(uint8_t key) {    /* a key that counted was released */
    if ((key != 0x2A && key != 0x36) || !g_lone)
        return;
    g_lone = 0;
    if (!g_fives || g_ticks - g_first > 500) {
        g_fives = 0;
        g_first = g_ticks;
    }
    if (++g_fives == 5) {
        g_fives = 0;
        __atomic_fetch_xor(&g_set, STICKY, __ATOMIC_ACQ_REL);
        settle();
    }
}

void keyhelp_edge(uint8_t key, int down) {
    uint8_t was = g_key[key];
    settle();
    if (down && was != UP) {
        if (was == COUNTS)
            sticky(key, 1, 1);           /* a repeat */
    } else if (down) {
        uint64_t since = g_ticks - g_when[key];
        g_when[key] = g_ticks;
        if (since * 10 < BOUNCE(g_now)) {
            g_key[key] = REFUSED;
        } else if (SLOW(g_now)) {
            g_key[key] = WAITS;
            g_waits++;
        } else {
            count(key);
        }
    } else {
        g_key[key] = UP;
        g_when[key] = g_ticks;
        if (was == WAITS) {
            g_waits--;
        } else if (was == MOVES) {
            pad(key, 0);
        } else if (was != REFUSED) {
            sticky(key, 0, 0);
            five_times(key);
        }
    }
    show();
}

/* ---- keys from the screen ----------------------------------------------------- */

#define RING 64u
static spinlock_t g_lock;                /* between those who type */
static uint16_t g_ring[RING];
static volatile uint32_t g_in, g_out;

void keyhelp_tick(void) {
    settle();
    if (g_waits)
        for (unsigned k = 0; k < 256; k++)
            if (g_key[k] == WAITS && (g_ticks - g_when[k]) * 10 >= SLOW(g_now)) {
                g_waits--;
                count((uint8_t)k);
            }
    pad_tick();
    while (g_out != __atomic_load_n(&g_in, __ATOMIC_ACQUIRE)) {
        uint16_t k = g_ring[g_out % RING];
        __atomic_store_n(&g_out, g_out + 1, __ATOMIC_RELEASE);
        sticky((uint8_t)k, k >> 8, 0);
    }
    show();
}

void keyhelp_forget(void) {              /* the decoder forgets its own part */
    for (unsigned k = 0; k < 256; k++)
        g_key[k] = UP;
    g_waits = 0;
    g_wait = g_stay = g_held = g_alone = 0;
    g_user = -1;
    g_lone = g_fives = 0;
    g_dirs = 0;
    drag(0);
    show();
}

/* ---- any CPU ------------------------------------------------------------------ */

void keyhelp_get(struct input_help *h) {
    uint64_t s = __atomic_load_n(&g_set, __ATOMIC_ACQUIRE);
    uint32_t v = __atomic_load_n(&g_shown, __ATOMIC_ACQUIRE);
    h->sticky = !!(s & STICKY);
    h->mouse = !!(s & MOUSE);
    h->slow_ms = (uint16_t)SLOW(s);
    h->bounce_ms = (uint16_t)BOUNCE(s);
    h->waiting = (uint8_t)v;
    h->staying = (uint8_t)(v >> 8);
}

int keyhelp_set(const struct input_help *h) {
    if (h->sticky > 1 || h->mouse > 1
        || (h->slow_ms && (h->slow_ms < 100 || h->slow_ms > 2000))
        || (h->bounce_ms && (h->bounce_ms < 50 || h->bounce_ms > 1000)))
        return -EINVAL;
    __atomic_store_n(&g_set, (h->sticky ? STICKY : 0) | (h->mouse ? MOUSE : 0)
                             | (uint64_t)h->slow_ms << 16 | (uint64_t)h->bounce_ms << 32, __ATOMIC_RELEASE);
    return 0;
}

int keyhelp_type(unsigned code, int down) {
    int key = ps2kbd_find(code), r = 0;
    if (key < 0)
        return -EINVAL;
    spin_lock(&g_lock);
    if (g_in - __atomic_load_n(&g_out, __ATOMIC_ACQUIRE) >= RING) {
        r = -EAGAIN;
    } else {
        g_ring[g_in % RING] = (uint16_t)(key | (down ? 0x100 : 0));
        __atomic_store_n(&g_in, g_in + 1, __ATOMIC_RELEASE);
    }
    spin_unlock(&g_lock);
    return r;
}
