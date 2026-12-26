/* user/screenkeys.h -- the compositor's keyboard on the screen (DDR-1245 section 6).
 * Included by compositor.c once, after what it paints with. */
#pragma once

#define OSK_ROWS   6
#define OSK_CELL_H 40
#define OSK_UNITS  60                            /* of each row */
#define OSK_H      (OSK_ROWS * OSK_CELL_H)

/* The cells of row 0. No key has these codes. */
enum { OSK_STICKY = 1, OSK_SLOW, OSK_BOUNCE, OSK_MOUSE, OSK_HIDE };

#define K(c) { c, 4, 0 }
static const struct osk_cell {
    unsigned char code, units;                   /* as in key_ev; units 0: the row's end */
    const char *name;                            /* 0: the sign that it types */
} osk_cells[OSK_ROWS][16] = {
    { { OSK_STICKY, 12, "Sticky" }, { OSK_SLOW, 12, "Slow" }, { OSK_BOUNCE, 12, "Bounce" },
      { OSK_MOUSE, 12, "Mouse" }, { OSK_HIDE, 12, "Hide" } },
    { K('`'), K('1'), K('2'), K('3'), K('4'), K('5'), K('6'), K('7'), K('8'), K('9'), K('0'),
      K('-'), K('='), { 0x08, 8, "Back" } },
    { { 0x09, 6, "Tab" }, K('q'), K('w'), K('e'), K('r'), K('t'), K('y'), K('u'), K('i'), K('o'),
      K('p'), K('['), K(']'), { '\\', 6, 0 } },
    { { 0x1B, 7, "Esc" }, K('a'), K('s'), K('d'), K('f'), K('g'), K('h'), K('j'), K('k'), K('l'),
      K(';'), K('\''), { 0x0A, 9, "Enter" } },
    { { 0xA0, 9, "Shift" }, K('z'), K('x'), K('c'), K('v'), K('b'), K('n'), K('m'), K(','), K('.'),
      K('/'), { 0x90, 4, "Up" }, { 0x99, 7, "Del" } },
    { { 0xA1, 6, "Ctrl" }, { 0xA3, 6, "Super" }, { 0xA2, 6, "Alt" }, { ' ', 30, "" },
      { 0x92, 4, "Lt" }, { 0x91, 4, "Dn" }, { 0x93, 4, "Rt" } },
};
#undef K

static int osk_open;
static unsigned osk_marks;                       /* KMOD_*, for the next key */
static unsigned osk_held, osk_took;              /* a key that is down, and what went with it */
static struct input_help osk_help;               /* what is painted */

static int osk_same(const void *a, const void *b, unsigned n) {
    const unsigned char *p = a, *q = b;
    while (n && *p == *q) n--, p++, q++;
    return !n;
}
static int osk_fits(void)  { return g_top.w >= 600 && g_top.h >= 300; }
static int osk_shown(void) { return osk_open && osk_fits(); }
static unsigned osk_mod(unsigned code) { return code >= 0xA0 && code <= 0xA3 ? 1u << (code - 0xA0) : 0; }
static unsigned osk_active(void) { return (osk_marks | osk_help.waiting | osk_help.staying) & 0x0F; }

static char osk_sign(unsigned char c) {
    static const char low[] = "`1234567890-=[]\\;',./", up[] = "~!@#$%^&*()_+{}|:\"<>?";
    if (!(osk_active() & 1)) return (char)c;
    if (c >= 'a' && c <= 'z') return (char)(c - 32);
    for (int i = 0; low[i]; i++)
        if (low[i] == (char)c) return up[i];
    return (char)c;
}

static struct disp_rect osk_panel(void) {
    return (struct disp_rect){ g_top.x, g_top.h - OSK_H, g_top.w, OSK_H };
}
static struct disp_rect osk_place(int mode) {    /* of the sign that opens it */
    if (mode) return (struct disp_rect){ g_top.x + g_top.w - 210, 24, 44, 40 };
    return (struct disp_rect){ g_top.x + g_top.w - 60, g_top.h - MANUAL_TASKBAR_H, 60, MANUAL_TASKBAR_H };
}
static int osk_in(struct disp_rect r, int x, int y) {
    return x >= (int)r.x && x < (int)(r.x + r.w) && y >= (int)r.y && y < (int)(r.y + r.h);
}

static void osk_fill(struct disp_rect r, int on) {
    if (on) fill_rect(r.x, r.y, r.w, r.h, g_ac[2], g_ac[1], g_ac[0]);
    else    fill_rect(r.x, r.y, r.w, r.h, 0x60, 0x58, 0x58);
}
static void osk_text(const char *s, struct disp_rect r, int on) {
    int n = 0, dark = on && 3 * g_ac[0] + 6 * g_ac[1] + g_ac[2] > 1400;
    unsigned char c = dark ? 0x10 : 0xF0;
    while (s[n]) n++;
    draw_str_inter(s, (int)(r.x + r.w / 2) - n * 9 / 2, (int)(r.y + r.h / 2) - 9, c, c, c);
}

static int osk_is_on(unsigned code) {
    switch (code) {
    case OSK_STICKY: return osk_help.sticky;
    case OSK_SLOW:   return osk_help.slow_ms != 0;
    case OSK_BOUNCE: return osk_help.bounce_ms != 0;
    case OSK_MOUSE:  return osk_help.mouse;
    }
    return (osk_active() & osk_mod(code)) != 0;
}

static void osk_paint_panel(void) {
    struct disp_rect p = osk_panel();
    fill_rect(p.x, p.y, p.w, p.h, 0x28, 0x20, 0x20);
    for (int r = 0; r < OSK_ROWS; r++)
        for (unsigned i = 0, u = 0; osk_cells[r][i].units; u += osk_cells[r][i++].units) {
            const struct osk_cell *k = &osk_cells[r][i];
            unsigned x0 = p.x + u * p.w / OSK_UNITS, x1 = p.x + (u + k->units) * p.w / OSK_UNITS;
            struct disp_rect c = { x0 + 1, p.y + (unsigned)r * OSK_CELL_H + 1, x1 - x0 - 2, OSK_CELL_H - 2 };
            char one[2] = { osk_sign(k->code), 0 };
            int on = osk_is_on(k->code);
            osk_fill(c, on);
            osk_text(k->name ? k->name : one, c, on);
        }
}

/* present() calls this: the last thing that is painted. */
static void osk_paint(void) {
    if (!osk_fits()) return;
    struct disp_rect s = osk_place((int)nsi(SYS_GET_MODE, 0, 0, 0));
    fill_rect(s.x, s.y, s.w, s.h, 0x28, 0x20, 0x20);
    for (unsigned r = 0; r < 3; r++)
        for (unsigned c = 0; c < 7; c++)
            fill_rect(s.x + 5 + c * (s.w - 10) / 7, s.y + 4 + r * (s.h - 8) / 4, 3, 3, 0xE0, 0xE0, 0xE0);
    fill_rect(s.x + 12, s.y + 4 + 3 * (s.h - 8) / 4, s.w - 24, 3, 0xE0, 0xE0, 0xE0);
    for (unsigned m = 0; m < 4; m++) {           /* what sticky keys hold */
        char name[2] = { "SCAW"[m], 0 };
        struct disp_rect b = { s.x - 84 + m * 20, s.y + s.h / 2 - 9, 18, 18 };
        struct disp_rect in = { b.x + 2, b.y + 2, 14, 14 };
        int stays = osk_help.staying >> m & 1;
        if (!stays && !(osk_help.waiting >> m & 1)) continue;
        osk_fill(b, 1);
        if (!stays) osk_fill(in, 0);
        osk_text(name, b, stays);
    }
    if (osk_open) osk_paint_panel();
}

/* A gate asks where they are; said once for each place. */
static void osk_say(void) {
    static struct disp_rect was[2];
    struct disp_rect now[2] = { { 0, 0, 0, 0 }, { 0, 0, 0, 0 } };
    if (osk_fits()) now[0] = osk_place((int)nsi(SYS_GET_MODE, 0, 0, 0));
    if (osk_shown()) now[1] = osk_panel();
    if (osk_same(was, now, sizeof was)) return;
    memcpy(was, now, sizeof was);
    printf("PRADYOS_OSK sign=%u,%u,%u,%u panel=%u,%u,%u,%u .\n", now[0].x, now[0].y, now[0].w, now[0].h,
           now[1].x, now[1].y, now[1].w, now[1].h);
    fflush(stdout);
}

/* The decoder takes them with the next tick; 64 may wait. */
static void osk_type(unsigned code, int down) {
    unsigned long long since = vdso_ns();
    while (nsi(SYS_INPUT_HELP, INPUT_HELP_KEY, (long)code, down) == -EAGAIN &&
           vdso_ns() - since < 200000000ull)
        nsi(SYS_YIELD, 0, 0, 0);
}
static void osk_release(void) {
    if (!osk_held) return;
    osk_type(osk_held, 0);
    for (unsigned m = 0; m < 4; m++)
        if (osk_took >> m & 1) osk_type(0xA0 + m, 0);
    osk_held = osk_took = 0;
}

/* Paint and show the panel alone, with the pointer there if a tap was. */
static void osk_show(int x, int y) {
    if (!osk_shown()) return;
    osk_paint_panel();
    if (x >= 0) draw_cursor(x, y);
    present_part(osk_panel());
}

static void osk_switch(unsigned code) {
    struct input_help h;
    if (nsi(SYS_INPUT_HELP, INPUT_HELP_GET, (long)&h, sizeof h)) return;
    if (code == OSK_STICKY) h.sticky = !h.sticky;
    if (code == OSK_SLOW)   h.slow_ms = h.slow_ms ? 0 : 500;
    if (code == OSK_BOUNCE) h.bounce_ms = h.bounce_ms ? 0 : 300;
    if (code == OSK_MOUSE)  h.mouse = !h.mouse;
    nsi(SYS_INPUT_HELP, INPUT_HELP_SET, (long)&h, sizeof h);
}                                                /* osk_look shows what came of it */

/* The kernel's state, if it differs from what is painted. */
static void osk_look(void) {
    static unsigned long long asked;
    struct input_help h;
    int bar;
    if (vdso_ns() - asked < 50000000ull) return;
    asked = vdso_ns();
    if (nsi(SYS_INPUT_HELP, INPUT_HELP_GET, (long)&h, sizeof h) || osk_same(&h, &osk_help, sizeof h))
        return;
    bar = h.waiting != osk_help.waiting || h.staying != osk_help.staying;
    osk_help = h;
    if (bar) recompose_scene();
    else osk_show(-1, -1);
}

/* The button went down. 1: here. */
static int osk_tap(int x, int y) {
    if (!osk_fits()) return 0;
    if (osk_in(osk_place((int)nsi(SYS_GET_MODE, 0, 0, 0)), x, y) &&
        !(osk_open && osk_in(osk_panel(), x, y))) {
        osk_open = !osk_open;
        recompose_scene();
        return 1;
    }
    struct disp_rect p = osk_panel();
    if (!osk_open || !osk_in(p, x, y)) return 0;
    const struct osk_cell *k = osk_cells[(y - (int)p.y) / OSK_CELL_H];
    for (unsigned end = k->units; x - (int)p.x >= (int)(end * p.w / OSK_UNITS); end += k->units) k++;
    if (k->code == OSK_HIDE) {
        osk_open = 0;
        recompose_scene();
    } else if (k->code < OSK_HIDE) {
        osk_switch(k->code);
    } else if (osk_mod(k->code)) {
        osk_marks ^= osk_mod(k->code);
        osk_show(x, y);
    } else {
        osk_release();
        for (unsigned m = 0; m < 4; m++)
            if (osk_marks >> m & 1) osk_type(0xA0 + m, 1);
        osk_type(k->code, 1);
        osk_held = k->code;
        osk_took = osk_marks;
        osk_marks = 0;
        if (osk_took) osk_show(x, y);
    }
    return 1;
}
