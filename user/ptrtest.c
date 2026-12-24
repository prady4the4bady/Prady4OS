/* user/ptrtest.c: what a program sees of the pointer, gate smoke-usbmouse
 * (DDR-1235 section 12.3).
 *
 * It waits for a pointer, then for the first sign of use, and reads on until
 * nothing has changed for 1 s. The program reports and the gate judges. QEMU
 * only, not verified on real hardware. */
#include <stdint.h>
#include "uline.h"

#define SYS_EXIT        4
#define SYS_WRITE       6
#define SYS_MOUSE_POLL 47
#define SYS_NANOSLEEP 121
#define ENODEV         19

struct mouse_state { int32_t x, y; uint32_t buttons; int32_t wheel; };

static long nsi(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return r;
}

static void emit(uline *u) {
    const char *l = ul_end(u);
    long n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    static const long nap[2] = { 0, 10000000 };          /* 10 ms */
    struct mouse_state m = { 0, 0, 0, 0 };
    int32_t x = 0, y = 0, wheel = 0;
    uint32_t held = 0, seen = 0;
    long r = -ENODEV;
    uline u;

    for (int i = 0, same = 0; i < 6000 && same < 100; i++) {     /* a minute at most */
        r = nsi(SYS_MOUSE_POLL, (long)&m, 0, 0);
        if (r == 0) {
            same = m.x == x && m.y == y && m.buttons == held && !m.wheel ? same + 1 : 0;
            x = m.x;
            y = m.y;
            held = m.buttons;
            seen |= m.buttons;
            wheel += m.wheel;
            if (x == 512 && y == 384 && !seen && !wheel)
                same = 0;                                /* not used yet */
        } else if (r != -ENODEV) {
            break;
        }
        nsi(SYS_NANOSLEEP, (long)nap, 0, 0);
    }
    ul_init(&u);
    if (r) {
        ul_s(&u, "PTRTEST FAIL: poll ");
        ul_d(&u, r);
    } else {
        ul_s(&u, "PRADYOS_PTR x="); ul_d(&u, x);
        ul_s(&u, " y=");            ul_d(&u, y);
        ul_s(&u, " seen=");         ul_d(&u, seen);
        ul_s(&u, " held=");         ul_d(&u, held);
        ul_s(&u, " wheel=");        ul_d(&u, wheel);
        ul_s(&u, " .");
    }
    ul_s(&u, "\n");
    emit(&u);
    nsi(SYS_EXIT, r != 0, 0, 0);
    for (;;) { }
}
