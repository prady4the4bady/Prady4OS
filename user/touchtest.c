/* user/touchtest.c -- DDR-1245 P1, gate smoke-touch. The gestures come from
 * tools/ci/touchcheck.py. This reads SYS_MOUSE_POLL and sums it up until the
 * checker presses q; s puts the machine to sleep for two seconds. */
#include "pradyos.h"
#include "../kernel/dispctl.h"
#include "../kernel/power/powerctl.h"

#define NONE (-999999)
#define STEPS 14
#define nsi pradyos_syscall

struct ts { long s, ns; };
struct part { const char *t; long v; };
struct mouse_state { int32_t x, y; uint32_t buttons; int32_t wheel; };
struct key_ev { uint8_t code, mods, down, ascii; };

/* "text value" parts, then " .", in one write. */
static void say(const struct part *p, int parts) {
    char buf[240];
    long n = 0;
    for (int k = 0; k < parts; k++) {
        for (const char *t = p[k].t; *t && n < 210; t++)
            buf[n++] = *t;
        if (p[k].v == NONE)
            continue;
        unsigned long u = p[k].v < 0 ? 0UL - (unsigned long)p[k].v : (unsigned long)p[k].v;
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (p[k].v < 0)
            buf[n++] = '-';
        while (nd)
            buf[n++] = d[--nd];
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}
#define SAY(...) do { const struct part p_[] = { __VA_ARGS__ }; \
                      say(p_, (int)(sizeof p_ / sizeof p_[0])); } while (0)

static void nap(long m) {
    struct ts t = { m / 1000, m % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}

/* The key that went down since the last call, or 0. */
static int key(void) {
    struct key_ev e;
    while (nsi(SYS_KEY_POLL, (long)&e, 1, 0) == 1)
        if (e.down)
            return e.code;
    return 0;
}

static void step(long n) {
    struct mouse_state m = { 0, 0, 0, 0 };
    long presses = 0, which = 0, x = -1, y = -1, ups = 0, wheel = 0, r = 0;
    uint32_t held = 0;
    int k;
    for (;;) {
        k = key();                      /* first, so that what came before it is counted */
        r = nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);
        if (r)
            break;
        if (m.buttons & ~held) {
            if (!presses++) {
                x = m.x;
                y = m.y;
            }
            which |= m.buttons & ~held;
        }
        ups += (held & ~m.buttons) != 0;
        held = m.buttons;
        wheel += m.wheel;
        if (k == 's') {
            long tries = 0;
            do {                        /* the start of the system may still write files */
                r = nsi(SYS_POWER, POWER_SLEEP, 2, 0);
            } while (r && ++tries < 10);
            SAY({ "PRADYOS_TCH_SLEEP r=", r });
        }
        if (k == 'q')
            break;
        nap(10);
    }
    nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);      /* a click that came just before the key ends here */
    ups += (held & ~m.buttons) != 0;
    SAY({ "PRADYOS_TCH_", n }, { " n=", presses }, { " b=", which }, { " at=", x }, { ",", y },
        { " up=", ups }, { " last=", m.x }, { ",", m.y }, { " held=", m.buttons }, { " wheel=", wheel });
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    char img[DISP_POINTER_BYTES];
    for (unsigned k = 0; k < sizeof img; k++)
        img[k] = (char)(k * 7 | 0x81);
    SAY({ "PRADYOS_TCH_READY picture=", nsi(SYS_DISPLAY, DISP_POINTER, (long)img, sizeof img) });
    for (long n = 1; n <= STEPS; n++)
        step(n);
    SAY({ "PRADYOS_TCH_DONE", NONE });
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
