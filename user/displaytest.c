/* user/displaytest.c -- DDR-1242 (C4.5). "d": what SYS_FB_FLUSH sends and who
 * waits for it, gate smoke-display. "p": the device's pointer, smoke-pointer.
 * "m": sizes and several outputs, smoke-monitors. It draws and prints SHOT lines;
 * tools/ci/dispcheck.py takes a screenshot at each, compares it with the same
 * areas and patterns, and answers with a click. Keep AREA and the pattern equal
 * there. The image is one read-only segment, so every buffer is on the stack. */
#include "pradyos.h"
#include "../kernel/dispctl.h"

#define NONE (-999999)
#define SYS_MEMINFO 74
#define nsi pradyos_syscall

struct ts { long s, ns; };
struct procinfo { unsigned pid, ppid, state, flags; char name[16]; unsigned long run, disp; };
struct part { const char *t; long v; };
struct mouse { int x, y; unsigned buttons; int wheel; };
struct fb_info { unsigned width, height, stride, bpp; };

/* "text value" parts, then " .", in one write. */
static void say(const struct part *p, int parts) {
    char buf[200];
    long n = 0;
    for (int k = 0; k < parts; k++) {
        for (const char *t = p[k].t; *t && n < 170; t++)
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

/* CLOCK_MONOTONIC in ticks of 10 ms. */
static long ticks(void) {
    struct ts t = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)&t, 0);
    return t.s * 100 + t.ns / 10000000;
}
static void nap(long ms) {
    struct ts t = { ms / 1000, ms % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}
/* This process's CPU time in ticks. */
static long cpu(void) {
    struct procinfo pi;
    long me = nsi(SYS_GETPID, 0, 0, 0);
    for (long i = 0; i < 4096 && nsi(SYS_GETPROCS, i, (long)&pi, 0) == 1; i++)
        if ((long)pi.pid == me)
            return (long)pi.run;
    return -1;
}
static long child_code(long pid) {
    int st = -1;
    return nsi(SYS_WAIT4, pid, (long)&st, 0) == pid ? st : -1;     /* the raw exit code */
}

/* A and B of G2, C of G3, six of G4, five of G6, G7's, three of G8. */
static const struct disp_rect AREA[18] = {
    { 100, 100, 64, 48 }, { 900, 700, 80, 40 }, { 300, 650, 50, 50 },
    { 10, 10, 20, 20 }, { 160, 10, 20, 20 }, { 310, 10, 20, 20 },
    { 460, 10, 20, 20 }, { 610, 10, 20, 20 }, { 760, 10, 20, 20 },
    { 0, 300, 40, 40 }, { 100, 300, 40, 40 }, { 200, 300, 40, 40 },
    { 300, 300, 40, 40 }, { 400, 300, 40, 40 },
    { 500, 400, 70, 30 },
    { 600, 500, 33, 17 }, { 700, 500, 33, 17 }, { 800, 500, 33, 17 },
};
#define SEED(k) ((k) + 2)               /* 1 is the whole screen of G1 */

struct screen { unsigned char *at; struct fb_info i; };

static void draw(const struct screen *s, struct disp_rect r, unsigned seed) {
    for (unsigned y = r.y; y < r.y + r.h; y++) {
        unsigned char *p = s->at + (unsigned long)y * s->i.stride + r.x * 4UL;
        for (unsigned x = r.x; x < r.x + r.w; x++, p += 4) {
            p[0] = (unsigned char)((x ^ y) + (x >> 8) * 41 + seed * 17);   /* an output may start at 256 * k */
            p[1] = (unsigned char)(y * 5 + seed * 53);
            p[2] = (unsigned char)(x * 3 + seed * 29);
            p[3] = 0xFF;
        }
    }
}
static long flush(const struct disp_rect *r, long n) {
    return nsi(SYS_FB_FLUSH, (long)r, n, 0);
}
static struct disp_info info(void) {
    struct disp_info i;
    if (nsi(SYS_DISPLAY, DISP_INFO, (long)&i, sizeof i))
        i.frames = i.waiting = 0;
    return i;
}
/* Let the checker look, and wait for its click. */
static void shot(long n) {
    struct mouse m;
    SAY({ "PRADYOS_DSP_SHOT n=", n });
    while (nsi(SYS_MOUSE_POLL, (long)&m, 0, 0) || !(m.buttons & 1))
        nap(10);
    while (!nsi(SYS_MOUSE_POLL, (long)&m, 0, 0) && (m.buttons & 1))
        nap(10);
}

/* A child that shows area k and says when it was let go: 0 refused, 100 it did
 * not sleep, else 1 + how many frames had ended since `base`. */
static long flusher(int k, unsigned long base) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid)
        return pid;
    long c = cpu(), r = flush(&AREA[k], 1);
    unsigned long f = info().frames - base;
    nsi(SYS_EXIT, r ? 0 : cpu() - c > 5 ? 100 : 1 + (f > 50 ? 50 : (long)f), 0, 0);
    __builtin_unreachable();
}
static void waiting(unsigned n) {
    for (int k = 0; k < 300 && info().waiting < n; k++)
        nap(10);
}

static void together(const struct screen *s) {
    unsigned long base = info().frames;
    long pid[5], ok = 0, early = 0, slept = 0;
    nsi(SYS_DISPLAY, DISP_HOLD, 1, 0);
    draw(s, AREA[9], SEED(9));
    pid[0] = flusher(9, base);
    waiting(1);
    for (int k = 1; k < 5; k++)
        draw(s, AREA[9 + k], SEED(9 + k));
    for (int k = 1; k < 5; k++)
        pid[k] = flusher(9 + k, base);
    waiting(5);
    nap(300);
    nsi(SYS_DISPLAY, DISP_HOLD, 0, 0);
    for (int k = 0; k < 5; k++) {
        long c = child_code(pid[k]);
        ok += c > 0;
        slept += c > 0 && c < 100;
        early += k && c != 3;
    }
    SAY({ "PRADYOS_DSP_G6 ok=", ok }, { " frames=", (long)(info().frames - base) },
        { " early=", early }, { " slept=", slept });
}

static void checks(void) {
    struct disp_rect r[17];
    for (int k = 0; k < 17; k++)
        r[k] = AREA[0];
    long many = flush(r, 17);
    r[0] = (struct disp_rect){ 5, 5, 0, 5 };
    long none = flush(r, 1);
    r[0] = (struct disp_rect){ 1000, 0, 25, 5 };
    long wide = flush(r, 1);
    r[0] = (struct disp_rect){ 8, 0, 0xFFFFFFFCu, 5 };
    long over = flush(r, 1);
    long ptr = flush((const struct disp_rect *)0x10, 1);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (!pid) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        nsi(SYS_EXIT, flush(&AREA[0], 1) == -1 && nsi(SYS_DISPLAY, DISP_INFO, 0, 0) == -1, 0, 0);
    }
    SAY({ "PRADYOS_DSP_G9 many=", many }, { " none=", none }, { " wide=", wide },
        { " over=", over }, { " ptr=", ptr }, { " plain=", child_code(pid) });
}

static long pointer(const unsigned char *img, long len) {
    return nsi(SYS_DISPLAY, DISP_POINTER, (long)img, len);
}
/* The same as image() in dispcheck.py. */
static long show_image(unsigned char *img, unsigned seed) {
    for (unsigned k = 0; k < DISP_POINTER_BYTES; k++)
        img[k] = (unsigned char)(k * 7 + (k >> 8) * 31 + seed);
    return pointer(img, DISP_POINTER_BYTES);
}

static void pointer_part(void) {
    unsigned char img[DISP_POINTER_BYTES];
    shot(10);                                   /* the checker connects first */
    long r = show_image(img, 1);
    SAY({ "PRADYOS_PTR_C1 r=", r });
    shot(11);
    unsigned long f = info().frames;
    shot(12);
    SAY({ "PRADYOS_PTR_C2 frames=", (long)(info().frames - f) });
    nsi(SYS_DISPLAY, DISP_HOLD, 1, 0);
    shot(13);
    nsi(SYS_DISPLAY, DISP_HOLD, 0, 0);
    shot(14);
    long len = pointer(img, DISP_POINTER_BYTES - 4);
    long ptr = pointer((const unsigned char *)0x10, DISP_POINTER_BYTES);
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (!pid) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        nsi(SYS_EXIT, pointer(img, DISP_POINTER_BYTES) == -1 && pointer(0, 0) == -1, 0, 0);
    }
    SAY({ "PRADYOS_PTR_C6 len=", len }, { " ptr=", ptr }, { " plain=", child_code(pid) });
    shot(15);
    r = show_image(img, 2);
    SAY({ "PRADYOS_PTR_C4 r=", r });
    shot(16);
    r = pointer(0, 0);
    shot(17);
    SAY({ "PRADYOS_PTR_C5 hide=", r }, { " show=", show_image(img, 3) });
    shot(18);
    SAY({ "PRADYOS_PTR_DONE", NONE });
}

/* ---- "m": the outputs. The checker changes them before it clicks. ---- */
struct meminfo { unsigned long total, free, used; unsigned page, pad; };

static long free_pages(void) {
    struct meminfo m = { 0, 0, 0, 0, 0 };
    nsi(SYS_MEMINFO, (long)&m, 0, 0);
    return (long)m.free;
}
/* Free pages, and those that the framebuffer has. */
static long with_screen(const struct screen *s) {
    return free_pages() + (long)(s->i.stride * (unsigned long)s->i.height / 4096);
}
static void map(struct screen *s) {
    nsi(SYS_FB_INFO, (long)&s->i, 0, 0);
    s->at = (unsigned char *)nsi(SYS_FB_MAP, 0, 0, 0);
}
/* Both host resources get everything. */
static long show_all(const struct screen *s, unsigned seed) {
    const struct disp_rect one = { 0, 0, 1, 1 };
    draw(s, (struct disp_rect){ 0, 0, s->i.width, s->i.height }, seed);
    return flush(0, 0) | flush(&one, 1);
}
/* Wait until the device has reported something new, then switch to it. */
static long follow(struct screen *s, unsigned long *seen) {
    for (int k = 0; k < 500 && info().changes == *seen; k++)
        nap(10);
    *seen = info().changes;
    long r = nsi(SYS_DISPLAY, DISP_SWITCH, 0, 0);
    map(s);
    return r;
}
static struct disp_rect where(int k) {
    struct disp_rect o[DISP_OUTPUTS];
    if (nsi(SYS_DISPLAY, DISP_WHERE, (long)o, sizeof o))
        return (struct disp_rect){ 9, 9, 9, 9 };
    return o[k];
}
#define RECT(r) { " ", (r).x }, { ",", (r).y }, { ",", (r).w }, { ",", (r).h }

/* Draws into the framebuffer that it has mapped after there is another one. */
static long old_drawer(unsigned width) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid)
        return pid;
    struct screen s;
    map(&s);
    struct fb_info now = s.i;
    if (now.width != width)
        nsi(SYS_EXIT, 1, 0, 0);
    while (now.width == width) {
        nap(10);
        nsi(SYS_FB_INFO, (long)&now, 0, 0);
    }
    draw(&s, (struct disp_rect){ 0, 0, s.i.width, s.i.height }, 9);
    nsi(SYS_EXIT, 7, 0, 0);
    __builtin_unreachable();
}
/* Flushes until the last of the four switches. */
static long busy_one(unsigned long last) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid)
        return pid;
    const struct disp_rect r = { 0, 0, 16, 16 };
    struct fb_info i = { 0, 0, 0, 0 };
    long bad = 0, n = 0;
    while (info().changes < last || i.width != 1024) {
        bad += flush(&r, 1) != 0;
        n++;
        nsi(SYS_FB_INFO, (long)&i, 0, 0);
    }
    nsi(SYS_EXIT, bad ? 2 : n < 20 ? 3 : 1, 0, 0);
    __builtin_unreachable();
}

static void monitors_part(struct screen *s) {
    unsigned char img[DISP_POINTER_BYTES];
    struct mouse m;
    long r = show_all(s, 1);
    unsigned long seen = info().changes;
    SAY({ "PRADYOS_MON_H1 r=", r }, RECT(where(0)), RECT(where(1)));
    shot(20);                                           /* 0: 1280x800 */
    for (int k = 0; k < 500 && info().changes == seen; k++)
        nap(10);
    long up = info().changes != seen;
    nsi(SYS_FB_INFO, (long)&s->i, 0, 0);
    long was = s->i.width;
    r = follow(s, &seen);
    r |= show_all(s, 2);
    SAY({ "PRADYOS_MON_H2 up=", up }, { " was=", was }, { " r=", r }, RECT(where(0)), RECT(where(1)));

    shot(21);                                           /* 1: 800x600 */
    r = follow(s, &seen);
    r |= show_all(s, 3);
    SAY({ "PRADYOS_MON_H3 r=", r }, { " w=", s->i.width }, { " h=", s->i.height },
        RECT(where(0)), RECT(where(1)));
    shot(22);
    const struct disp_rect over = { 1200, 100, 160, 50 };
    draw(s, over, 4);
    draw(s, (struct disp_rect){ 1300, 300, 50, 50 }, 5);
    r = flush(&over, 1);
    SAY({ "PRADYOS_MON_H4 r=", r });
    show_image(img, 1);
    shot(23);                                           /* the pointer; 1: gone */
    nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);
    SAY({ "PRADYOS_MON_H6 x=", m.x }, { " y=", m.y });

    long pid = old_drawer(2080);
    shot(24);
    r = follow(s, &seen);
    r |= show_all(s, 6);
    SAY({ "PRADYOS_MON_H7 r=", r }, RECT(where(0)), RECT(where(1)));
    SAY({ "PRADYOS_MON_H5 code=", child_code(pid) });
    shot(25);

    const struct disp_rect gone = { 1300, 10, 20, 20 };
    unsigned long f = info().frames;
    long out = flush(&gone, 1), again = nsi(SYS_DISPLAY, DISP_SWITCH, 0, 0);
    f = info().frames - f;
    pid = nsi(SYS_FORK, 0, 0, 0);
    if (!pid) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        nsi(SYS_EXIT, nsi(SYS_DISPLAY, DISP_SWITCH, 0, 0) == -1, 0, 0);
    }
    SAY({ "PRADYOS_MON_H8 out=", out }, { " again=", again }, { " frames=", (long)f },
        { " plain=", child_code(pid) });

    /* Other programs of this boot may still start or end: until a second passes
     * without a change. */
    long mem = 0, who[4], ok = 0, sw = 0;
    for (int k = 0, same = 0; k < 300 && same < 10; k++) {
        long now = with_screen(s);
        same = now == mem ? same + 1 : 0;
        mem = now;
        nap(100);
    }
    for (int k = 0; k < 4; k++)
        who[k] = busy_one(seen + 4);
    for (int k = 0; k < 4; k++) {                       /* the last one: 0: 1024x768 */
        shot(26 + k);
        sw += follow(s, &seen) == 0;
    }
    for (int k = 0; k < 4; k++)
        ok += child_code(who[k]) == 1;
    SAY({ "PRADYOS_MON_H9 ok=", ok }, { " switched=", sw }, { " w=", s->i.width });
    r = show_all(s, 7);
    long less = 0;
    for (int k = 0; k < 500 && (less = mem - with_screen(s)) >= 64; k++)
        nap(10);
    SAY({ "PRADYOS_MON_H10 r=", r }, { " kept=", less < 64 ? 0 : less });
    shot(30);
    long took = nsi(SYS_DISPLAY, DISP_SLOT, 1, 0);
    r = flush(0, 0);
    SAY({ "PRADYOS_MON_H11 took=", took }, { " r=", r },
        { " same=", nsi(SYS_DISPLAY, DISP_SLOT, 0, 0) });
    SAY({ "PRADYOS_MON_DONE", NONE });
}

__attribute__((noreturn, force_align_arg_pointer, used)) void display_main(const char *arg) {
    struct screen s = { 0, { 0, 0, 0, 0 } };
    long r = nsi(SYS_FB_INFO, (long)&s.i, 0, 0);
    s.at = (unsigned char *)nsi(SYS_FB_MAP, 0, 0, 0);
    SAY({ "PRADYOS_DSP_G0 r=", r }, { " w=", s.i.width }, { " h=", s.i.height });
    if (r || (long)s.at < 0)
        nsi(SYS_EXIT, 1, 0, 0);

    struct disp_info a = info();
    draw(&s, (struct disp_rect){ 0, 0, s.i.width, s.i.height }, 1);
    if (*arg == 'p') {
        flush(0, 0);
        pointer_part();
        nsi(SYS_EXIT, 0, 0, 0);
    }
    if (*arg == 'm') {
        monitors_part(&s);
        nsi(SYS_EXIT, 0, 0, 0);
    }
    /* The second flush brings the other host resource level: after a flush of
     * everything it still lacks everything. */
    long g1 = flush(0, 0) | flush(&AREA[0], 1);
    shot(1);
    draw(&s, AREA[0], SEED(0));
    draw(&s, AREA[1], SEED(1));
    long g2 = flush(&AREA[0], 1);
    shot(2);
    draw(&s, AREA[2], SEED(2));
    long g3 = flush(&AREA[2], 1);
    shot(3);
    for (int k = 3; k < 9; k++)
        draw(&s, AREA[k], SEED(k));
    long g4 = flush(&AREA[3], 6);
    struct disp_info b = info();
    shot(4);
    SAY({ "PRADYOS_DSP_G5 r=", g1 | g2 | g3 | g4 }, { " frames=", (long)(b.frames - a.frames) },
        { " kicks=", (long)(b.kicks - a.kicks) }, { " irq=", (long)(b.by_irq - a.by_irq) },
        { " hand=", (long)(b.by_hand - a.by_hand) });

    together(&s);
    shot(6);

    nsi(SYS_DISPLAY, DISP_IRQ, 0, 0);
    a = info();
    draw(&s, AREA[14], SEED(14));
    long t = ticks();
    r = flush(&AREA[14], 1);
    t = ticks() - t;
    b = info();
    nsi(SYS_DISPLAY, DISP_IRQ, 1, 0);
    SAY({ "PRADYOS_DSP_G7 r=", r }, { " hand=", (long)(b.by_hand - a.by_hand) },
        { " second=", t >= 90 && t <= 400 });

    /* The refused transfer was the only one that carried area 15 to its host
     * resource, and that resource is filled again two frames later. */
    long g8[3];
    for (int k = 0; k < 3; k++) {
        draw(&s, AREA[15 + k], SEED(15 + k));
        if (!k)
            nsi(SYS_DISPLAY, DISP_SPOIL, 0, 0);
        g8[k] = flush(&AREA[15 + k], 1);
    }
    SAY({ "PRADYOS_DSP_G8 r=", g8[0] }, { ",", g8[1] }, { ",", g8[2] });
    shot(8);

    checks();
    SAY({ "PRADYOS_DSP_DONE", NONE });
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov 16(%rsp), %rdi\n"        /* argv[1] */
        "  and $-16, %rsp\n"
        "  call display_main\n"
        "  ud2\n");
