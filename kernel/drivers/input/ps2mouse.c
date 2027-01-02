/* kernel/drivers/input/ps2mouse.c -- a mouse on the PS/2 port (DDR-1281 P2).
 *
 * It shares the keyboard's controller. ps2kbd_isr gives each byte to the one it
 * belongs to, for both interrupts; ps2mouse_take puts reports together. */
#include "ps2mouse.h"
#include "ps2kbd.h"
#include "pointer.h"
#include "console.h"
#include "irq.h"
#include "io.h"
#include "fwcfg.h"
#include "arch_ops.h"

#define STATUS    0x64
#define DATA      0x60
#define FULL      0x01u                 /* status: a byte waits for us */
#define BUSY      0x02u                 /* status: it has not read our last one */
#define MOUSE     0x20u                 /* status: the byte is the mouse's */
#define M_IRQ12   0x02u                 /* mode: the mouse may interrupt */
#define M_NO_KBD  0x10u
#define M_NO_AUX  0x20u
#define OLD       20u                   /* ticks: what came before is no part of this report */

static struct ps2mouse_bytes g_in;
static uint32_t g_held;

static int ready(uint8_t mask, uint8_t want) {
    for (int i = 0; i < 100000; i++)
        if ((inb(STATUS) & mask) == want)
            return 1;
    return 0;
}
static int control(uint8_t c) {
    if (!ready(BUSY, 0))
        return 0;
    outb(STATUS, c);
    return 1;
}
/* The next byte; -1: none came. */
static int answer(void) {
    return ready(FULL, FULL) ? inb(DATA) : -1;
}
static int mouse(uint8_t c) {           /* 1: it understood */
    if (!control(0xD4) || !ready(BUSY, 0))
        return 0;
    outb(DATA, c);
    return answer() == 0xFA;
}
static int mode(uint8_t m) {
    if (!control(0x60) || !ready(BUSY, 0))
        return 0;
    outb(DATA, m);
    return 1;
}

/* Interrupts off. Bytes in a report, or 0: no mouse. */
static unsigned start(void) {
    static const uint8_t knock[] = { 0xF6, 0xF3, 200, 0xF3, 100, 0xF3, 80, 0xF2 };
    g_in.len = g_in.n = 0;
    if (inb(STATUS) == 0xFF || !control(0xAD))
        return 0;
    for (int i = 0; i < 64 && (inb(STATUS) & FULL); i++)
        ps2kbd_isr();                   /* keys; from here on the keyboard keeps them */
    int ok = control(0xA8) && control(0x20), m = ok ? answer() : -1;
    ok = m >= 0;
    for (unsigned i = 0; ok && i < sizeof knock; i++)
        ok = mouse(knock[i]);
    int id = ok ? answer() : -1;
    ok = id >= 0 && mouse(0xF4);
    if (m >= 0)
        mode((uint8_t)((m | (ok ? M_IRQ12 : M_NO_AUX)) & ~(M_NO_KBD | (ok ? M_NO_AUX : M_IRQ12))));
    control(0xAE);
    return g_in.len = !ok ? 0 : id == 3 || id == 4 ? 4 : 3;
}

int ps2mouse_take(struct ps2mouse_bytes *in, uint8_t b, uint64_t now, struct ps2mouse_report *r) {
    if (in->n && now - in->when > OLD)
        in->n = 0;
    in->when = now;
    if (!in->n && !(b & 8))             /* no first byte looks like this */
        return 0;
    in->b[in->n++] = b;
    if (in->n < in->len)
        return 0;
    in->n = 0;
    int lost = in->b[0] & 0xC0;         /* it moved further than it can say */
    r->dx = lost ? 0 : in->b[1] - (in->b[0] << 4 & 0x100);
    r->dy = lost ? 0 : (in->b[0] << 3 & 0x100) - in->b[2];
    r->wheel = in->len == 4 ? -(((in->b[3] & 15) ^ 8) - 8) : 0;
    r->buttons = in->b[0] & 7;
    return 1;
}

void ps2mouse_feed(uint8_t b) {
    struct ps2mouse_report r;
    if (!g_in.len || !ps2mouse_take(&g_in, b, g_ticks, &r))
        return;
    pointer_by(r.dx, r.dy);
    if (r.wheel)
        pointer_wheel(r.wheel);
    pointer_buttons(g_held, r.buttons);
    g_held = r.buttons;
    pointer_moved();
}

void ps2mouse_wake(void) {
    if (!g_in.len)
        return;
    pointer_buttons(g_held, 0);         /* releases during the sleep were not seen */
    g_held = 0;
    start();
}

/* The rules for a stream that lost a byte (DDR-1281 3.3). 0, or the step that failed. */
static int selftest(void) {
    static const struct { uint8_t b; uint8_t later; int8_t done, dx, dy, wheel; uint8_t buttons; } step[] = {
        { 0x09, 0, 0, 0, 0, 0, 0 }, { 5, 0, 0, 0, 0, 0, 0 }, { 3, 0, 0, 0, 0, 0, 0 }, { 0, 0, 1, 5, -3, 0, 1 },
        { 0x3A, 0, 0, 0, 0, 0, 0 }, { 0xF6, 0, 0, 0, 0, 0, 0 }, { 0xF8, 0, 0, 0, 0, 0, 0 }, { 0x0F, 0, 1, -10, 8, 1, 2 },
        { 0x07, 0, 0, 0, 0, 0, 0 },                 /* no first byte: dropped */
        { 0x08, 0, 0, 0, 0, 0, 0 }, { 1, 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0, 0 }, { 1, 0, 1, 1, 0, -1, 0 },
        { 0x08, 0, 0, 0, 0, 0, 0 }, { 9, 0, 0, 0, 0, 0, 0 },         /* and then nothing more */
        { 0x0C, 30, 0, 0, 0, 0, 0 }, { 2, 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0, 0 }, { 0, 0, 1, 2, 0, 0, 4 },
        { 0x49, 0, 0, 0, 0, 0, 0 }, { 200, 0, 0, 0, 0, 0, 0 }, { 7, 0, 0, 0, 0, 0, 0 }, { 0, 0, 1, 0, 0, 0, 1 },
    };
    struct ps2mouse_bytes in = { .len = 4 };
    uint64_t now = 1000;
    for (unsigned i = 0; i < sizeof step / sizeof step[0]; i++) {
        struct ps2mouse_report r = { 0, 0, 0, 0 };
        now += step[i].later;
        if (ps2mouse_take(&in, step[i].b, now, &r) != step[i].done || r.dx != step[i].dx ||
            r.dy != step[i].dy || r.wheel != step[i].wheel || r.buttons != step[i].buttons)
            return (int)i + 1;
    }
    return 0;
}

void ps2mouse_init(void) {
    kline k;
    kline_init(&k);
    if (probe_enabled("ps2mouse")) {
        kline_s(&k, "[ps2] reports bad=");
        kline_d(&k, (uint64_t)selftest());
        kline_s(&k, " .\r\n");
        kline_emit(&k);
        kline_init(&k);
    }
    uint64_t fl;
    arch_irq_save(fl);
    unsigned len = start();
    arch_irq_restore(fl);
    if (!len) {
        kputs("[ps2] no mouse\r\n");
        return;
    }
    pointer_start(1);
    irq_register(12, ps2kbd_isr);       /* one routine for the controller */
    pic_unmask(12);
    kline_s(&k, "[ps2] mouse wheel=");
    kline_d(&k, len == 4);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}
