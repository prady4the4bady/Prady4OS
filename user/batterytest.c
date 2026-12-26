/* user/batterytest.c -- DDR-1244: SYS_POWER's op 2, gate smoke-battery. The values
 * come from tools/ci/battcheck.py, which changes them when it reads a STEP line.
 * The design capacity is 5000 + the step, so that this sees when they are there.
 * An ordinary program: it has no rights. */
#include "pradyos.h"
#include "../kernel/power/powerctl.h"

#define NONE (-999999)
#define nsi pradyos_syscall

struct ts { long s, ns; };
struct part { const char *t; long v; };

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

static long ms(void) {
    struct ts t = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)&t, 0);
    return t.s * 1000 + t.ns / 1000000;
}
static void nap(long m) {
    struct ts t = { m / 1000, m % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)&t, 0, 0);
}
static long nsi4(long n, long a, long b, long c, long d) {
    long r;
    register long r10 __asm__("r10") = d;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}
static long battery(long n, struct battery_info *b, long size) {
    return nsi4(SYS_POWER, POWER_BATTERY, n, (long)b, size);
}

/* Tells the checker the step and waits, at most 20 s, for `want`: -EIO, or 0 and the
 * values of this step; in step 3 the battery is out. Returns the last answer; *slowest: the longest call in ms. */
static long step(long n, long want, struct battery_info *b, long *slowest) {
    long r = NONE, end = ms() + 20000, longest = 0;
    SAY({ "PRADYOS_BAT_STEP n=", n });
    while (ms() < end) {
        long t = ms();
        r = battery(0, b, sizeof *b);
        t = ms() - t;
        longest = t > longest ? t : longest;
        if (r == want && (r || (n == 3 ? !b->present : b->present && b->design == 5000 + n)))
            break;
        r = r == want ? NONE : r;                   /* still the values of the last step */
        nap(100);
    }
    if (slowest)
        *slowest = longest;
    return r;
}

static void show(const char *name, long r, const struct battery_info *b) {
    SAY({ name, NONE }, { " r=", r }, { " present=", b->present }, { " mains=", b->mains },
        { " state=", b->state }, { " percent=", b->percent }, { " minutes=", (int)b->minutes },
        { " unit=", b->unit }, { " rate=", (int)b->rate }, { " left=", (int)b->left },
        { " full=", (int)b->full }, { " mv=", (int)b->millivolt });
}

/* B10, with the right to suspend the machine. Then the desktop has the screen, and
 * the checker looks at that. */
__attribute__((noreturn)) static void asleep(void) {
    struct battery_info b;
    long before = battery(0, &b, sizeof b), r = nsi(SYS_POWER, POWER_SLEEP, 2, 0);
    long after = battery(0, &b, sizeof b);
    SAY({ "PRADYOS_BAT_B10 before=", before }, { " r=", r }, { " after=", after },
        { " percent=", b.percent });
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call battery_main\n"
        "  ud2\n");
__attribute__((noreturn, force_align_arg_pointer, used)) void battery_main(const long *sp) {
    struct battery_info b;
    if (sp[0] == 2)
        asleep();
    long r = battery(0, &b, sizeof b), slowest = 0;
    if (r == -19) {
        SAY({ "PRADYOS_BAT_B0 r=", r });
        nsi(SYS_EXIT, 0, 0, 0);
    }
    show("PRADYOS_BAT_B1", step(1, 0, &b, 0), &b);
    r = battery(1, &b, sizeof b);
    show("PRADYOS_BAT_B1B", r, &b);
    show("PRADYOS_BAT_B2", step(2, 0, &b, 0), &b);
    r = step(3, 0, &b, 0);
    long out = b.present, mains = b.mains, back = step(4, 0, &b, 0);
    SAY({ "PRADYOS_BAT_B3 r=", r }, { " present=", out }, { " mains=", mains },
        { " again=", back }, { " present=", b.present });
    r = step(5, -5, &b, &slowest);
    back = step(6, 0, &b, 0);
    SAY({ "PRADYOS_BAT_B4 r=", r }, { " fast=", slowest < 5000 }, { " again=", back },
        { " percent=", b.percent });
    static const char *const what[] = { "PRADYOS_BAT_B5 loop=", "PRADYOS_BAT_B6 memory=",
        "PRADYOS_BAT_B7 deep=", "PRADYOS_BAT_B7 big=", "PRADYOS_BAT_B7 index=" };
    for (int i = 0; i < 5; i++) {
        r = step(7 + 2 * i, -5, &b, &slowest);
        back = step(8 + 2 * i, 0, &b, 0);
        SAY({ what[i], r }, { " fast=", slowest < 10000 }, { " again=", back });
    }
    r = battery(2, &b, sizeof b);
    SAY({ "PRADYOS_BAT_B8 r=", r }, { " right=", b.rate }, { " wrong=", b.left });
    SAY({ "PRADYOS_BAT_B9 size=", battery(0, &b, sizeof b - 1) }, { " big=", battery(0, &b, sizeof b + 8) },
        { " null=", battery(0, 0, sizeof b) }, { " kernel=", nsi4(SYS_POWER, POWER_BATTERY, 0, -4096, sizeof b) },
        { " none=", battery(3, &b, sizeof b) }, { " far=", battery(1L << 40, &b, sizeof b) },
        { " minus=", battery(-1, &b, sizeof b) });
    SAY({ "PRADYOS_BAT_DONE", NONE });
    nsi(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
