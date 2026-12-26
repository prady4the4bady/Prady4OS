/* user/keyhelptest.c -- DDR-1245 P2, gate smoke-keyhelp. tools/ci/keyhelpcheck.py
 * presses the keys. This switches the helps for each step on and says what came until
 * the press of F12. s with Shift puts the machine to sleep for two seconds. */
#include "pradyos.h"
#include "../kernel/drivers/input/keyhelp.h"
#include "../kernel/power/powerctl.h"

#define nsi     pradyos_syscall
#define KEY_F12 0x8B
#define KEY_SHIFT 0xA0                  /* from here: modifiers */

struct ts { long s, ns; };
struct mouse_state { int32_t x, y; uint32_t buttons; int32_t wheel; };
struct key_ev { uint8_t code, mods, down, ascii; };
struct line { char t[300]; long n; };

static void ch(struct line *l, char c) {
    if (l->n < (long)sizeof l->t)
        l->t[l->n++] = c;
}
static void str(struct line *l, const char *s) {
    while (*s)
        ch(l, *s++);
}
static void num(struct line *l, const char *name, long v) {
    char d[20];
    int n = 0;
    unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
    str(l, name);
    if (v < 0)
        ch(l, '-');
    do { d[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (n)
        ch(l, d[--n]);
}
static void glyph(struct line *l, char c) {
    ch(l, c == '\n' ? 'N' : c > ' ' && c < 0x7F ? c : '?');
}
static void out(struct line *l) {
    str(l, " .\n");
    nsi(SYS_WRITE, 1, (long)l->t, l->n);
    l->n = 0;
}

static void nap(long m) {
    struct ts t = { m / 1000, m % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}
static long set(unsigned sticky, unsigned mouse, unsigned slow, unsigned bounce) {
    struct input_help h = { (uint8_t)sticky, (uint8_t)mouse, (uint16_t)slow, (uint16_t)bounce, 0, 0 };
    return nsi(SYS_INPUT_HELP, INPUT_HELP_SET, (long)&h, sizeof h);
}
static void take(struct line *text) {
    char c;
    while (nsi(SYS_INPUT_POLL, (long)&c, 1, 0) == 1)
        glyph(text, c);
}

/* What is switched on for step n: sticky, mouse, slow_ms, bounce_ms. 9: as it was left. */
static const uint16_t SETS[][4] = {
    { 1, 0, 0, 0 },                     /* 0: the USB keyboard */
    { 0, 0, 0, 0 }, { 1, 0, 0, 0 }, { 1, 0, 0, 0 }, { 1, 0, 0, 0 }, { 1, 0, 0, 0 },
    { 0, 0, 500, 0 }, { 0, 0, 0, 300 },
    { 0, 0, 0, 0 }, { 9, 0, 0, 0 }, { 0, 0, 0, 0 },
    { 0, 1, 0, 0 }, { 0, 1, 0, 0 }, { 0, 1, 0, 0 }, { 0, 1, 0, 0 }, { 9, 0, 0, 0 },
    { 1, 0, 500, 0 }, { 1, 1, 0, 0 },
};
#define STEPS (long)(sizeof SETS / sizeof SETS[0])

static void begin(long n) {
    const uint16_t *s = SETS[n];
    if (s[0] == 9)
        return;
    set(0, 0, 0, 0);
    nap(40);                            /* the timer lets go of what is held */
    set(s[0], s[1], s[2], s[3]);
    nap(40);
}

/* H10: from the screen, with sticky and slow keys on. */
static void screen(struct line *text) {
    struct line l;
    l.n = 0;
    long r = 0;
    static const uint8_t key[4][2] = { { KEY_SHIFT, 1 }, { KEY_SHIFT, 0 }, { 'a', 1 }, { 'a', 0 } };
    for (int i = 0; i < 4; i++)
        r |= nsi(SYS_INPUT_HELP, INPUT_HELP_KEY, key[i][0], key[i][1]);
    nap(100);
    take(text);
    num(&l, "PRADYOS_KH_SCREEN r=", r);
    num(&l, " early=", text->n);
    num(&l, " none=", nsi(SYS_INPUT_HELP, INPUT_HELP_KEY, 0xF0, 1));
    num(&l, " zero=", nsi(SYS_INPUT_HELP, INPUT_HELP_KEY, 0, 1));
    out(&l);
}

/* H11 */
static void ranges(void) {
    struct line l;
    l.n = 0;
    struct input_help h = { 0, 0, 0, 0, 0, 0 };
    set(1, 0, 2000, 1000);
    long bad[] = {
        set(2, 0, 0, 0), set(0, 2, 0, 0), set(0, 0, 99, 0), set(0, 0, 2001, 0),
        set(0, 0, 0, 49), set(0, 0, 0, 1001),
        nsi(SYS_INPUT_HELP, INPUT_HELP_SET, (long)&h, 4),
        nsi(SYS_INPUT_HELP, INPUT_HELP_GET, (long)&h, 4),
        nsi(SYS_INPUT_HELP, INPUT_HELP_KEY, 'a', 2), nsi(SYS_INPUT_HELP, 3, 0, 0),
    };
    long refused = 0;
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++)
        refused += bad[i] == -22;
    long r = nsi(SYS_INPUT_HELP, INPUT_HELP_GET, (long)&h, sizeof h);
    num(&l, "PRADYOS_KH_RANGE refused=", refused);
    num(&l, " get=", r);
    num(&l, " sticky=", h.sticky);
    num(&l, " slow=", h.slow_ms);
    num(&l, " bounce=", h.bounce_ms);
    num(&l, " kernel=", nsi(SYS_INPUT_HELP, INPUT_HELP_GET, -4096, sizeof h));
    num(&l, " least=", set(0, 0, 100, 50));
    out(&l);
}

static void step(long n) {
    struct line text, ev, l;            /* no initialiser: there is no memset here */
    struct mouse_state m = { 0, 0, 0, 0 };
    struct input_help h = { 0, 0, 0, 0, 0, 0 };
    struct key_ev e;
    long clicks = 0, which = 0;
    uint32_t held = 0;
    text.n = ev.n = l.n = 0;
    if (n == 16)
        screen(&text);
    nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);
    int32_t x = m.x, y = m.y;
    held = m.buttons;
    for (int end = 0; !end; nap(10)) {
        while (!end && nsi(SYS_KEY_POLL, (long)&e, 1, 0) == 1) {
            if (e.code == KEY_F12) {
                end = e.down;
            } else if (e.code < KEY_SHIFT && e.code != 's') {   /* s can be released in the sleep */
                ch(&ev, e.down ? '+' : '-');
                glyph(&ev, (char)e.code);
                if (e.mods & 15)
                    ch(&ev, (char)('0' + (e.mods & 15)));
            }
            if (e.code == 's' && e.down && (e.mods & 1)) {
                long r, tries = 0;
                do {                    /* the start of the system may still write files */
                    r = nsi(SYS_POWER, POWER_SLEEP, 2, 0);
                } while (r && ++tries < 10);
                num(&l, "PRADYOS_KH_SLEEP r=", r);
                out(&l);
            }
        }
        take(&text);
        nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);
        clicks += (m.buttons & ~held) != 0;
        which |= m.buttons & ~held;
        held = m.buttons;
    }
    nsi(SYS_INPUT_HELP, INPUT_HELP_GET, (long)&h, sizeof h);
    num(&l, "PRADYOS_KH_", n);
    str(&l, " text=");
    for (long i = 0; i < text.n; i++)
        ch(&l, text.t[i]);
    str(&l, " ev=");
    for (long i = 0; i < ev.n; i++)
        ch(&l, ev.t[i]);
    num(&l, " sticky=", h.sticky);
    num(&l, " wait=", h.waiting);
    num(&l, " stay=", h.staying);
    long dx = m.x - x, dy = m.y - y;
    num(&l, " by=", dx);
    if (dy > 60)                        /* a second of moving, not a count of pixels */
        str(&l, ",far");
    else
        num(&l, ",", dy);
    num(&l, " clicks=", clicks);
    num(&l, " b=", which);
    num(&l, " held=", held);
    if (n + 1 < STEPS)
        begin(n + 1);                   /* before the line: then the next keys come */
    out(&l);
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    struct line l;
    l.n = 0;
    ranges();
    begin(0);
    str(&l, "PRADYOS_KH_READY");
    out(&l);
    for (long n = 0; n < STEPS; n++)
        step(n);
    str(&l, "PRADYOS_KH_DONE");
    out(&l);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
