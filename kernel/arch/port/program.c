/* kernel/arch/port/program.c: the shared scheduler, and the first programs (DDR-1260 P4 6.4, P5 7.3). */
#include "arch_ops.h"
#include "arch_port.h"
#include "console.h"
#include "elf.h"
#include "metric_page.h"
#include "port.h"
#include "sched.h"
#include "string.h"
#include "syscall.h"
#include "trap.h"
#include "vdso_page.h"

extern const unsigned char porttest_elf[], porttest_elf_end[];

/* Start a program. Returns its number, or 0. `sovereign`: with the rights of the operator's own
 * services; only the test program, and only if the machine was started for a test. */
int port_run(const char *name, const void *image, uint64_t len, const char *arg, int sovereign) {
    char blob[48];
    struct exec_args a = { blob, 0, 1, 0 };
    struct tcb *t = 0;
    uint32_t n = (uint32_t)strlen(name) + 1, m = arg ? (uint32_t)strlen(arg) + 1 : 0;
    if (n + m > sizeof blob)
        return 0;
    memcpy(blob, name, n);
    if (arg)
        memcpy(blob + n, arg, m);
    a.blob_len = n + m;
    a.argc = arg ? 2 : 1;
    if (elf_load_args(image, len, name, &a, &t) != ELF_OK || !t)
        return 0;
    int pid = (int)t->pid;
    t->is_sovereign = sovereign != 0;
    sched_unblock(t);
    return pid;
}

int port_option(const char *word) {
    uint64_t n = strlen(word);
    for (const char *p = g_bootargs; *p; ) {
        if (strncmp(p, word, n) == 0 && (p[n] == 0 || p[n] == ' '))
            return 1;
        while (*p && *p != ' ')
            p++;
        while (*p == ' ')
            p++;
    }
    return 0;
}

/* In the order of kmain and sched_demo in kernel/main.c. The caller becomes the idle thread. */
void program_start(void) {
    syscall_init();
    console_rx_init();                                    /* the shell reads the serial line */
    vdso_init();
    metric_page_init();
    vdso_time_init(timer_rate());
    sched_init();
    arch_irq_off();                                       /* nothing starts before all is ready */
    sched_start_reaper();
    if (port_option("porttest")) {                        /* the gate's arms S1 to S12 */
        if (!port_run("porttest", porttest_elf, (uint64_t)(porttest_elf_end - porttest_elf), 0, 0))
            port_stop("the test program does not load");
    } else {
        disks_start();
    }
    arch_irq_on();
}
