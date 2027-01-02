/* user/queuetest.c — the agents' action queue with several processors (DDR-1253),
 * for smoke-queue-race. The kernel starts it as an agent; its argument says
 * which part it is:
 *
 *   0..3  pin to that processor and, ROUNDS times, submit an action at the same
 *         moment as the other three and ask for the answer. They meet by the
 *         time stamp counter, so waiting costs no system call: an agent has 60
 *         of them a second.
 *   F     submit without asking until the queue is full, ask for the first
 *         action, fill the place that this gave back, end. What it leaves
 *         behind fills the queue.
 *   C     submit and ask once more, after F has ended.
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"

#define SYS_EXIT          4
#define SYS_WRITE         6
#define SYS_SUBMIT_ACTION 31
#define SYS_POLL_RESULT   32
#define SYS_SCHED_CPU     118
#define SYS_NANOSLEEP     121

#define ACTION_PRINT 2
#define AE_APPROVED  2

#define ROUNDS 200
#define STEP   (1ul << 27)      /* cycles between two meetings, about 50 ms */

static inline long nsi(long n, long a1, long a2, long a3) {
    register long r10 __asm__("r10") = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

static inline unsigned long now(void) {
    unsigned lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (unsigned long)hi << 32 | lo;
}

static long submit(void) { return nsi(SYS_SUBMIT_ACTION, ACTION_PRINT, (long)"queue", 5); }
static long answer(long id) { return id > 0 ? nsi(SYS_POLL_RESULT, id, 0, 0) : id; }

static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }

__attribute__((noreturn)) static void end(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call qmain\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void qmain(long *sp) {
    char part = ((const char *)sp[2])[0];
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_QUEUE_");
    if (part == 'F') {
        long first = submit(), r = first, n = 1;
        while (r > 0 && n < 400) {
            if (n % 40 == 0) {
                const long second[2] = { 1, 100000000 };
                nsi(SYS_NANOSLEEP, (long)second, 0, 0);
            }
            r = submit();
            n++;
        }
        ul_s(&u, "F");
        put(&u, " r=", r);
        put(&u, " first=", answer(first));
        while (submit() > 0) { }        /* or C would get that place */
        put(&u, " . n=", n);
        end(&u);
    }
    if (part == 'C') {
        ul_s(&u, "C");
        put(&u, " st=", answer(submit()));
        end(&u);
    }
    long pin = nsi(SYS_SCHED_CPU, 1, part - '0', 0), lost = 0, why = 0;
    int i = 0;
    for (; i < ROUNDS && pin == 0; i++) {
        unsigned long at = (now() | (STEP - 1)) + 1;
        while (now() < at)
            __asm__ volatile("pause");
        long st = answer(submit());
        if (st != AE_APPROVED && !lost++)
            why = st;
    }
    ul_s(&u, "R");
    put(&u, " cpu=", part - '0');
    put(&u, " rounds=", i);
    put(&u, " lost=", lost);
    put(&u, " . why=", why);
    end(&u);
}
