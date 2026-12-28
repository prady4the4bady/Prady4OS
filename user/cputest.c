/* user/cputest.c: may a program read the kernel's table addresses? (DDR-1260 P1, F4)
 * One child per processor executes SIDT there. With UMIP it is stopped. */
#include <stdint.h>
#include "uline.h"

static long nsi(long n, long a1, long a2, long a3) {
    register long r10 __asm__("r10") = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10) : "rcx", "r11", "memory");
    return r;
}

void _start(void) __attribute__((noreturn, force_align_arg_pointer));
void _start(void) {
    int cpus = 0, stopped = 0, open = 0;
    for (long c = 0; c < 16; c++) {
        struct { uint16_t len; uint64_t at; } __attribute__((packed)) idt = { 0, 0 };
        int st = 0;
        long pid = nsi(15 /* FORK */, 0, 0, 0);
        if (pid == 0) {
            if (nsi(118 /* SCHED_CPU */, 1, c, 0) || nsi(118, 0, 0, 0) != c) nsi(4 /* EXIT */, 9, 0, 0);
            __asm__ volatile("sidt %0" : "=m"(idt));
            nsi(4, idt.at ? 8 : 7, 0, 0);
        }
        if (pid < 0) break;
        while (nsi(16 /* WAIT4 */, pid, (long)&st, 0) == -11) nsi(3 /* YIELD */, 0, 0, 0);
        if (st == 9) break;                 /* there is no such processor */
        cpus++;
        if (st == 8) open++;
        else if (st != 7) stopped++;
    }
    uline u;
    ul_init(&u);
    ul_s(&u, "PRADYOS_CPU_F4 cpus=");
    ul_d(&u, cpus);
    ul_s(&u, " stopped=");
    ul_d(&u, stopped);
    ul_s(&u, " open=");
    ul_d(&u, open);
    ul_s(&u, " .\n");
    ul_end(&u);
    nsi(6 /* WRITE */, 1, (long)u.b, u.n);
    for (;;) nsi(4, 0, 0, 0);
}
