/* user/cmusl.c — PROC-D step 3: the first ring-3 C program on PRADYOS.
 *
 * Linked statically against the minimal musl subset (build/musl/lib/libc.a +
 * crt1.o) with user/user_c.ld. crt1.o -> __libc_start_main sets up the thread
 * pointer (via the overlay __set_thread_area -> SYS_SET_TLS) and stdio; printf
 * formats into the stdout buffer and flushes it to fd 1 with SYS_WRITEV, which
 * the kernel writes to the serial console. smoke-user greps PRADYOS_MUSL_OK. */
#include <stdio.h>
#include <limits.h>

int main(void)
{
    printf("PRADYOS_MUSL_OK 2026\n");
    /* DDR-1273: a width that cannot be negated is refused, and %m takes its precision from a numbered argument. */
    int w = printf("%*s", INT_MIN, "x");
    int m = printf("%.*1$m", 5);
    printf(" PRADYOS_MUSL_P ok=%d w=%d m=%d\n", w == -1 && m == 5, w, m);
    return 0;
}
