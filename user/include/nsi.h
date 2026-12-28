/* user/include/nsi.h: the system call for init and the shell, on every architecture (DDR-1260 P5). */
#pragma once

static inline long nsi(long n, long a1, long a2, long a3) {
#if defined(__x86_64__)
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    return x0;
#elif defined(__riscv)
    register long a7 __asm__("a7") = n;
    register long r0 __asm__("a0") = a1;
    register long r1 __asm__("a1") = a2;
    register long r2 __asm__("a2") = a3;
    __asm__ volatile("ecall" : "+r"(r0) : "r"(a7), "r"(r1), "r"(r2) : "memory");
    return r0;
#else
#error "no system call for this architecture"
#endif
}
