/* kernel/arch/aarch64/program.c: the shared scheduler, and the first program (DDR-1260 P4, 6.4). */
#include "arch_ops.h"
#include "arch_arm.h"
#include "elf.h"
#include "metric_page.h"
#include "sched.h"
#include "syscall.h"
#include "vdso_page.h"

extern const unsigned char porttest_elf[], porttest_elf_end[];

/* In the order of kmain and sched_demo in kernel/main.c. The caller becomes the idle thread. */
void program_start(void) {
    syscall_init();
    vdso_init();
    metric_page_init();
    vdso_time_init(timer_rate());
    sched_init();
    arch_irq_off();                                       /* nothing starts before all is ready */
    sched_start_reaper();
    struct tcb *t = 0;
    int rc = elf_load(porttest_elf, (uint64_t)(porttest_elf_end - porttest_elf), "porttest", &t);
    if (rc != ELF_OK || !t)
        arm_stop("the test program does not load");
    sched_unblock(t);
    arch_irq_on();
}
