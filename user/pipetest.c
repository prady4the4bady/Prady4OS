/* user/pipetest.c — a pipe used from several processors at once (DDR-1255), for
 * smoke-pipe-race. Every process pins itself to a processor of its own.
 *
 *   D  one writer, one reader: every byte is the right one
 *   W  two writers, one reader: no byte is lost
 *   R  one writer, two readers: every byte is read once, and the end of the
 *      input is not reported while there is a writer
 *   C  two processes duplicate and close the write end: the count of open ends
 *      is right afterwards. Asked with poll, so a wrong count cannot hang.
 *
 * NO WRITABLE GLOBALS (DDR-826).
 */
#include "uline.h"

#define SYS_EXIT       4
#define SYS_READ       5
#define SYS_WRITE      6
#define SYS_CLOSE      8
#define SYS_FORK      15
#define SYS_WAIT4     16
#define SYS_PIPE      17
#define SYS_DUP2      18
#define SYS_POLL     102
#define SYS_SCHED_CPU 118

#define POLLIN   0x001
#define POLLHUP  0x010

#define D_BYTES (4l << 20)
#define W_BYTES (1l << 20)
#define C_TURNS 20000

struct pollfd { int fd; short events, revents; };

static inline long nsi(long n, long a1, long a2, long a3) {
    register long r10 __asm__("r10") = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }

static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}

__attribute__((noreturn)) static void quit(void) {
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}

static void on_cpu(int cpu) { nsi(SYS_SCHED_CPU, 1, cpu, 0); }

/* a letter: `left` bytes of it; 0: the pattern of arm D */
static void writer(int fd, char letter, long left) {
    char b[256];
    unsigned at = 0;
    while (left > 0) {
        long n = left < (long)sizeof b ? left : (long)sizeof b;
        for (long i = 0; i < n; i++) {
            b[i] = letter ? letter : (char)at;
            at = (at + 1) % 251;
        }
        for (long done = 0; done < n; ) {
            long w = nsi(SYS_WRITE, fd, (long)(b + done), n - done);
            if (w <= 0)
                quit();
            done += w;
        }
        left -= n;
    }
}

static void data(void) {
    int p[2];
    char b[256];
    long n = 0, bad = 0, r;
    unsigned at = 0;
    nsi(SYS_PIPE, (long)p, 0, 0);
    if (nsi(SYS_FORK, 0, 0, 0) == 0) {
        on_cpu(1);
        nsi(SYS_CLOSE, p[0], 0, 0);
        writer(p[1], 0, D_BYTES);
        quit();
    }
    on_cpu(2);
    nsi(SYS_CLOSE, p[1], 0, 0);
    while (n < 2 * D_BYTES && (r = nsi(SYS_READ, p[0], (long)b, sizeof b)) > 0)
        for (long i = 0; i < r; i++, n++) {
            bad += b[i] != (char)at;
            at = (at + 1) % 251;
        }
    nsi(SYS_CLOSE, p[0], 0, 0);
    nsi(SYS_WAIT4, -1, 0, 0);
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_PIPE_D n=", n);
    put(&u, " bad=", bad);
    say(&u);
}

static void writers(void) {
    int p[2];
    char b[256];
    long a = 0, z = 0, other = 0, r;
    nsi(SYS_PIPE, (long)p, 0, 0);
    for (int i = 0; i < 2; i++)
        if (nsi(SYS_FORK, 0, 0, 0) == 0) {
            on_cpu(i ? 3 : 1);
            nsi(SYS_CLOSE, p[0], 0, 0);
            writer(p[1], i ? 'b' : 'a', W_BYTES);
            quit();
        }
    nsi(SYS_CLOSE, p[1], 0, 0);
    while (a + z + other < 4 * W_BYTES && (r = nsi(SYS_READ, p[0], (long)b, sizeof b)) > 0)
        for (long i = 0; i < r; i++) {
            if (b[i] == 'a')      a++;
            else if (b[i] == 'b') z++;
            else                  other++;
        }
    nsi(SYS_CLOSE, p[0], 0, 0);
    nsi(SYS_WAIT4, -1, 0, 0);
    nsi(SYS_WAIT4, -1, 0, 0);
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_PIPE_W a=", a);
    put(&u, " b=", z);
    put(&u, " other=", other);
    say(&u);
}

static int ended(int fd) {
    struct pollfd f = { fd, POLLIN, 0 };
    nsi(SYS_POLL, (long)&f, 1, 0);
    return (f.revents & POLLHUP) != 0;
}

static void readers(void) {
    int p[2], back[2];
    long sum = 0, early = 0;
    nsi(SYS_PIPE, (long)p, 0, 0);
    nsi(SYS_PIPE, (long)back, 0, 0);
    for (int i = 0; i < 2; i++)
        if (nsi(SYS_FORK, 0, 0, 0) == 0) {
            char b[256];
            long r, got[2] = { 0, 0 };
            on_cpu(i ? 3 : 1);
            nsi(SYS_CLOSE, p[1], 0, 0);
            while (got[0] < 2 * W_BYTES && (r = nsi(SYS_READ, p[0], (long)b, sizeof b)) > 0)
                got[0] += r;
            got[1] = !ended(p[0]);
            nsi(SYS_WRITE, back[1], (long)got, sizeof got);
            quit();
        }
    nsi(SYS_CLOSE, p[0], 0, 0);
    writer(p[1], 'r', W_BYTES);
    nsi(SYS_CLOSE, p[1], 0, 0);
    for (int i = 0; i < 2; i++) {
        long got[2] = { 0, 0 };
        nsi(SYS_READ, back[0], (long)got, sizeof got);
        sum += got[0];
        early += got[1];
    }
    nsi(SYS_CLOSE, back[0], 0, 0);
    nsi(SYS_CLOSE, back[1], 0, 0);
    nsi(SYS_WAIT4, -1, 0, 0);
    nsi(SYS_WAIT4, -1, 0, 0);
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_PIPE_R sum=", sum);
    put(&u, " early=", early);
    say(&u);
}

static void counts(void) {
    int p[2];
    nsi(SYS_PIPE, (long)p, 0, 0);
    for (int i = 0; i < 2; i++)
        if (nsi(SYS_FORK, 0, 0, 0) == 0) {
            on_cpu(i ? 3 : 1);
            for (int k = 0; k < C_TURNS; k++) {
                nsi(SYS_DUP2, p[1], 20, 0);
                nsi(SYS_CLOSE, 20, 0, 0);
            }
            quit();
        }
    nsi(SYS_WAIT4, -1, 0, 0);
    nsi(SYS_WAIT4, -1, 0, 0);
    uline u;
    ul_init(&u);
    put(&u, "PRADYOS_PIPE_C open=", ended(p[0]));
    nsi(SYS_CLOSE, p[1], 0, 0);
    put(&u, " closed=", ended(p[0]));
    say(&u);
}

__attribute__((noreturn, force_align_arg_pointer))
void _start(void) {
    data();
    writers();
    readers();
    counts();
    quit();
}
