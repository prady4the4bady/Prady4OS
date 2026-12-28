/* kernel/arch/port/disks.c: the disks, their file systems, and the programs on them
 * (DDR-1260 P5, 7.3). What kmain and fs_test_thread do on x86-64, without their self-tests. */
#include "arch_ops.h"
#include "arch_port.h"
#include "blk.h"
#include "cap.h"
#include "console.h"
#include "ext4.h"
#include "fat32.h"
#include "kheap.h"
#include "pcie.h"
#include "pdrive.h"
#include "port.h"
#include "sched.h"
#include "sfs.h"
#include "string.h"
#include "vdso_page.h"
#include "vfs.h"
#include "virtio_blk.h"

extern const unsigned char porttest_elf[], porttest_elf_end[];
#define IMAGE_MAX (256u * 1024u)                          /* EXEC_MAX in sys_exec.c */

/* From the root disk. The number of the new process, or 0. */
static int run_file(cap_t cap, int mnt, const char *path, const char *name) {
    struct vfs_file f;
    int pid = 0;
    if (vfs_open(cap, mnt, path, &f) != 0 || !f.size || f.size > IMAGE_MAX)
        return 0;
    void *buf = kmalloc(f.size);
    if (buf && vfs_read(cap, &f, 0, buf, (uint32_t)f.size) == (int)f.size)
        pid = port_run(name, buf, f.size, 0, 0);
    kfree(buf);
    return pid;
}

/* T4: a finished read wakes the thread that waits for it. Without the interrupt every read would
 * last until the driver's own time limit. */
static void time_reads(unsigned disk) {
    static uint8_t sector[512] __attribute__((aligned(512)));
    uint64_t irqs = 0, t0 = ktime_mono_ns();
    int bad = 0;
    for (unsigned n = 0; n < 4; n++)
        irqs -= port_irqs(PORT_PCI_IRQ + n);
    for (uint64_t i = 0; i < 200 && !bad; i++)
        bad = blk_read(disk, i, sector, 1) != 0;
    for (unsigned n = 0; n < 4; n++)
        irqs += port_irqs(PORT_PCI_IRQ + n);
    uint64_t ms = (ktime_mono_ns() - t0) / 1000000;
    kline k;
    kline_init(&k);
    kline_s(&k, "[port] T4 irq ok=");
    kline_d(&k, !bad && irqs >= 200 && ms < 400);
    kline_s(&k, " . irqs=");
    kline_d(&k, irqs);
    kline_s(&k, " ms=");
    kline_d(&k, ms);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

static void disk_thread(void *arg) {
    cap_t cap = (cap_t)(uintptr_t)arg;
    int root = -1;
    unsigned rootdisk = 0;
    bus_start();
    for (unsigned i = 0; i < pcie_device_count(); i++) {
        const struct pcie_device *d = pcie_device_get(i);
        if (d->vendor_id == 0x1AF4 && d->class_code == 0x01)
            virtio_blk_init(d->bus, d->dev, d->func);
    }
    fat32_register();
    sfs_register();
    pdrive_register();
    ext4_register();
    for (unsigned i = 0; i < blk_count(); i++) {
        int m = vfs_mount(i);
        if (m < 0)
            continue;
        const char *fs = vfs_fs_name(m);
        kline k;
        kline_init(&k);
        kline_s(&k, "[port] disk ");
        kline_d(&k, i);
        kline_s(&k, " has ");
        kline_s(&k, fs);
        kline_s(&k, "\r\n");
        kline_emit(&k);
        if (strcmp(fs, "sfs") == 0 && root < 0) {         /* the first one is the root */
            root = m;
            rootdisk = i;
            vfs_set_default_mnt(m);
        } else if (strcmp(fs, "fat32") == 0) {
            vfs_mount_point("fat", i);
        } else if (strcmp(fs, "ext4") == 0) {
            vfs_mount_point("ext4", i);
        }
    }
    if (root < 0) {
        kputs("[port] no root disk\r\n");
        return;
    }
    int test = port_option("disktest");                   /* tools/ci/portcheck.py */
    if (test)
        time_reads(rootdisk);
    int init = run_file(cap, root, "/INIT.ELF", "INIT.ELF");
    if (init)
        sched_set_init_pid((uint32_t)init);
    if (test && !port_run("porttest", porttest_elf, (uint64_t)(porttest_elf_end - porttest_elf), "disk", 1))
        kputs("[port] the test program does not start\r\n");
    if (!run_file(cap, root, "/PRISM.ELF", "PRISM.ELF"))
        kputs("[port] no shell: /PRISM.ELF does not start\r\n");
}

void disks_start(void) {
    struct tcb *t = sched_create_blocked(disk_thread, 0, "disks");
    cap_t c = t ? cap_create(t->caps, RES_FILE, FS_RES_ID,
                             CAP_FS_READ | CAP_FS_WRITE | CAP_FS_SFS_READ | CAP_FS_SFS_ADMIN) : CAP_NULL;
    if (c == CAP_NULL)
        port_stop("no thread for the disks");
    t->arg = (void *)(uintptr_t)c;
    sched_unblock(t);
}
