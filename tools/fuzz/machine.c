/* tools/fuzz/machine.c -- one QEMU, its memory and its log (DDR-1264 3.1). */
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "engine.h"

#define RAM (512ul << 20)
struct config g_cfg;
volatile int g_halt;
static pid_t g_pid;
static uint8_t *g_ram;
static struct fuzz_area *g_area;
static char g_logname[512], g_ramname[512];
static char *g_badline[256];
static int g_nbad;
static long g_read;                                         /* so much of the log was looked at */

static u64 now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000;
}

static int gone(void) {
    if (g_pid > 0 && waitpid(g_pid, 0, WNOHANG) == g_pid)
        g_pid = 0;
    return g_pid <= 0;
}

static void read_bad(void) {
    char l[256];
    FILE *f = fopen(g_cfg.bad, "r");
    if (!f) {
        perror(g_cfg.bad);
        exit(2);
    }
    while (fgets(l, sizeof l, f) && g_nbad < 256) {
        l[strcspn(l, "\n")] = 0;
        if (*l && !(g_badline[g_nbad++] = strdup(l)))
            exit(2);
    }
    fclose(f);
}

static void qemu(void) {
    char smp[8], mem[600], ser[600], pack[600], d[4][600];
    const char *img[] = { "pradyos.img", "fat.img", "sfs.img", "ext4.img" };
    const char *exe = getenv("QEMU") ? getenv("QEMU") : "qemu-system-x86_64";
    const char *av[64];
    int n = 0;
#define A(...) do { const char *x[] = { __VA_ARGS__ }; for (size_t i = 0; i < sizeof x / sizeof *x; i++) av[n++] = x[i]; } while (0)
    snprintf(smp, sizeof smp, "%d", g_cfg.cpus);
    snprintf(mem, sizeof mem, "memory-backend-file,id=m,size=512M,share=on,mem-path=%s", g_ramname);
    snprintf(ser, sizeof ser, "file:%s", g_logname);
    snprintf(pack, sizeof pack, "name=opt/org.pradyos/probepack,file=%s/probes.pack", g_cfg.build);
    A(exe, "-machine", "q35,memory-backend=m", "-m", "512", "-smp", smp, "-object", mem, "-display", "none", "-monitor",
      "none", "-no-reboot", "-serial", ser, "-netdev", "user,id=n,restrict=on", "-device", "virtio-net-pci,netdev=n",
      "-fw_cfg", "name=opt/org.pradyos/testdisks,string=1", "-fw_cfg", pack, "-fw_cfg",
      "name=opt/org.pradyos/probes,string=fuzzexec");
    for (int i = 0; i < 4; i++) {
        static char id[4][64];
        snprintf(d[i], sizeof d[i], "%s/%s", g_cfg.build, img[i]);
        if (access(d[i], R_OK) || (i == 3 && !g_cfg.ext4))
            continue;
        snprintf(d[i], sizeof d[i], "id=d%d,file=%s/%s,format=raw,if=none,snapshot=on", i, g_cfg.build, img[i]);
        snprintf(id[i], sizeof id[i], "virtio-blk-pci,drive=d%d%s", i, i ? "" : ",bootindex=0");
        A("-drive", d[i], "-device", id[i]);
    }
#undef A
    av[n] = 0;
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    prctl(PR_SET_PDEATHSIG, SIGKILL);                      /* it ends with this program, however that ends */
    execvp(exe, (char *const *)av);
    perror(exe);
    _exit(127);
}

void machine_stop(void) {
    if (g_pid > 0) {
        kill(g_pid, SIGKILL);
        waitpid(g_pid, 0, 0);
    }
    g_pid = 0;
    if (g_ram)
        munmap(g_ram, RAM);
    g_ram = 0;
    g_area = 0;
    if (*g_ramname)
        unlink(g_ramname);
}

int machine_start(void) {
    machine_stop();
    if (!g_nbad)
        read_bad();
    snprintf(g_logname, sizeof g_logname, "%s/serial.log", g_cfg.work);
    snprintf(g_ramname, sizeof g_ramname, "/dev/shm/pradyos-fuzz-%d", (int)getpid());
    unlink(g_logname);
    g_read = 0;
    int fd = open(g_ramname, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)RAM)) {
        perror(g_ramname);
        exit(2);
    }
    g_ram = mmap(0, RAM, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (g_ram == MAP_FAILED) {
        perror("mmap");
        exit(2);
    }
    if ((g_pid = fork()) == 0)
        qemu();
    for (u64 end = now_ms() + 180000; now_ms() < end && !gone(); usleep(100000)) {
        for (size_t at = 16ul << 20; at < RAM; at += 2ul << 20)
            if (!memcmp(g_ram + at, FUZZ_MARK, sizeof FUZZ_MARK)) {
                g_area = (struct fuzz_area *)(g_ram + at);
                if (g_area->slots != FUZZ_SLOTS || g_area->size != sizeof *g_area) {
                    fprintf(stderr, "the machine's fuzz.h is another one\n");
                    exit(2);
                }
                unlink(g_ramname);                         /* QEMU has it open; nothing stays behind */
                return 0;
            }
    }
    return -1;
}

int machine_run(int slot, const struct prog *p, int times, int ms, struct result *res) {
    struct fuzz_slot *s = &g_area->s[slot];
    struct fuzz_prog f;
    if (prog_pack(p, slot, &f)) {
        memset(res, 0, sizeof *res);
        return 0;
    }
    f.times = (u32)times;
    f.ms = (u32)ms;
    u32 st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
    if (st != FS_IDLE && st != FS_DONE)
        return 1;
    s->prog = f;
    s->nedges = s->lost = 0;
    s->seq = (s->seq + 1) & 0xffffff;
    __atomic_store_n(&s->state, FS_READY, __ATOMIC_RELEASE);
    u64 end = now_ms() + 30000 + (u64)times * (u64)ms;
    for (u32 i = 0; __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != FS_DONE; i++) {
        usleep(200);
        if (i % 64 == 63 && (gone() || now_ms() > end))
            return 1;
        if (g_halt)
            return 2;
    }
    res->r = s->res;
    res->n = s->nedges < FUZZ_EDGES ? s->nedges : FUZZ_EDGES;
    res->lost = s->lost;
    memcpy(res->edge, s->edge, res->n * sizeof *res->edge);
    return 0;
}

/* What the line says about the place: ip= of a sanitizer's report, else the exception and its rip. */
static void name_it(const char *line, const char *rest, char *what, int size) {
    const char *ip = strstr(line, " ip="), *kind = strstr(line, " kind="), *ex = strstr(rest, "exception: "),
               *rip = strstr(rest, "rip=");
    if (kind && ip)
        snprintf(what, (size_t)size, "%.*s at %.18s", (int)strcspn(kind + 6, " "), kind + 6, ip + 4);
    else if (ex && rip)
        snprintf(what, (size_t)size, "%.*s at %.18s", (int)strcspn(ex + 11, " \r\n"), ex + 11, rip + 4);
    else
        snprintf(what, (size_t)size, "%.*s", (int)strcspn(line, "\r\n"), line);
    what[strcspn(what, "\r\n")] = 0;
}

static char *slurp(long from) {
    FILE *f = fopen(g_logname, "r");
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f) - from;
    fseek(f, from, SEEK_SET);
    if (n < 0)
        n = 0;
    char *b = malloc((size_t)n + 1);
    if (b) {
        size_t got = fread(b, 1, (size_t)n, f);
        b[got] = 0;
        for (size_t i = 0; i < got; i++)
            if (!b[i])
                b[i] = '.';
    }
    fclose(f);
    return b;
}

int machine_bad(char *what, int size) {
    long from = g_read > 200 ? g_read - 200 : 0;           /* a line may have been half there */
    char *b = slurp(from), *first = 0;
    if (!b)
        return 0;
    for (int i = 0; i < g_nbad; i++) {
        char *at = strstr(b, g_badline[i]);
        if (at && (!first || at < first))
            first = at;
    }
    if (first) {
        usleep(500000);                                    /* the rest of a panic */
        long off = first - b;
        free(b);
        if (!(b = slurp(from)))
            return 1;
        name_it(b + off, b + off, what, size);
    } else {
        g_read = from + (long)strlen(b);
    }
    free(b);
    return first != 0;
}

void machine_log(FILE *to, int lines) {
    char *b = slurp(0);
    if (!b)
        return;
    char *p = b + strlen(b);
    while (p > b && lines)
        if (*--p == '\n')
            lines--;
    for (; *p; p++)
        if (*p != '\r')
            fputc(*p, to);
    free(b);
}
