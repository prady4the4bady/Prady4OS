/* user/usbfattest.c -- DDR-1235 P6: files on a USB stick, gate smoke-usbfat.
 *
 * argv[1] is the boot: A, B or C. The kernel starts four of these for boot A (argv[2] is
 * the number), because only a sovereign thread gets the names /usb0 to /usb3, and nothing
 * that a program starts is sovereign. With "P" it is the copy that lies on the sticks:
 * it only ends. usb_fat_image.py makes the sticks and knows what the lines must say.
 * The image is one read-only segment, so every buffer is on a stack or mapped. */
#include "pradyos.h"
#include "uline.h"

#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  0x40
#define O_TRUNC  0x200
#define WNOHANG  1
#define PAGE     4096
#define EXIT_P   7

#define LIST_MAX 65536
#define LINES    400

struct disk { char name[16]; uint64_t sectors; uint32_t flags, index; };
#define REMOVABLE 0x40

/* One line of LIST.TXT. */
struct line { const char *path; int len, seen; char kind; long size; unsigned long sum; };

/* Shared by the four programs of boot A, or by the threads of boot C. */
struct shared {
    volatile long ready, opened, ran;
    char first[4][64];
    volatile long pages, end, done, usb, fat, fd;
};

#define nsi pradyos_syscall

static long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

/* A line is: a name, " key=value" and so on, " .". */
static void begin(uline *u, const char *name) { ul_init(u); ul_s(u, name); }
static void val(uline *u, const char *key, long v) { ul_c(u, ' '); ul_s(u, key); ul_c(u, '='); ul_d(u, v); }
static void hex(uline *u, const char *key, unsigned long v) { ul_c(u, ' '); ul_s(u, key); ul_c(u, '='); ul_x(u, v); }
static void end(uline *u) {
    ul_s(u, " .\n");
    const char *s = ul_end(u);
    long n = 0;
    while (s[n]) n++;
    nsi(SYS_WRITE, 1, (long)s, n);
}

__attribute__((noreturn)) static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}
__attribute__((noreturn)) static void fail(const char *why, long v) {
    uline u;
    begin(&u, "USBFATTEST FAIL");
    val(&u, why, v);
    end(&u);
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}
static long now_ms(void) {
    long t[2] = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)t, 0);
    return t[0] * 1000 + t[1] / 1000000;
}

static void *map(long bytes, long flags, long fd) {
    long p = nsi6(SYS_MMAP, 0, bytes, 3, flags, fd, 0);
    if (p < 0) fail("mmap", p);
    return (void *)p;
}
#define ANON   0x22
#define COMMON 0x21                       /* shared with the children */

static int alike(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}
/* a, b and c behind each other. */
static const char *join(char out[256], const char *a, const char *b, const char *c, int n) {
    int k = 0;
    while (*a) out[k++] = *a++;
    while (*b) out[k++] = *b++;
    for (int i = 0; i < n && k < 255; i++) out[k++] = c[i];
    out[k] = 0;
    return out;
}
static const char *usb(char out[256], long n, const char *rest) {
    char p[] = "/usb0";
    p[4] = (char)('0' + n);
    return join(out, p, rest, "", 0);
}

static unsigned long fnv(unsigned long h, const char *b, long n) {
    for (long i = 0; i < n; i++)
        h = (h ^ (unsigned char)b[i]) * 0x100000001B3UL;
    return h;
}
#define FNV0 0xCBF29CE484222325UL

/* Everything from here to the end of the file: the number of bytes, or the error. */
static long whole(long fd, unsigned long *sum) {
    char b[3000];                         /* most reads cross into another page */
    long n = 0, r;
    unsigned long h = FNV0;
    while ((r = nsi(SYS_READ, fd, (long)b, sizeof b)) > 0) {
        h = fnv(h, b, r);
        n += r;
    }
    *sum = h;
    return r < 0 ? r : n;
}
static long file(const char *path, unsigned long *sum) {
    long fd = nsi(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0) return fd;
    long n = whole(fd, sum);
    nsi(SYS_CLOSE, fd, 0, 0);
    return n;
}
/* The result of an open: 0, or the error. */
static long opens(const char *path, long flags) {
    long fd = nsi(SYS_OPEN, (long)path, flags, 0644);
    if (fd < 0) return fd;
    nsi(SYS_CLOSE, fd, 0, 0);
    return 0;
}

static const char *number(const char *s, unsigned long *v, unsigned base) {
    *v = 0;
    for (;; s++) {
        unsigned d = *s >= '0' && *s <= '9' ? (unsigned)(*s - '0') : *s >= 'A' && *s <= 'F' ? (unsigned)(*s - 'A' + 10) : 99;
        if (d >= base) return s;
        *v = *v * base + d;
    }
}

static void odd(long *bad, const char *what, const char *path, int n, long v) {
    if (++*bad > 5) return;
    uline u;
    begin(&u, "[usbfat] ");
    ul_s(&u, what);
    ul_c(&u, ' ');
    for (int i = 0; i < n && i < 120; i++) ul_c(&u, path[i]);
    val(&u, "r", v);
    end(&u);
}

static int is_top(const struct line *d) { return d->len == 1 && d->path[0] == '.'; }

/* Is e the entry `nm` of directory d? */
static int is_in(const struct line *e, const struct line *d, const char *nm, int m) {
    int at = is_top(d) ? 0 : d->len + 1;
    return !is_top(e) && e->len == at + m && alike(e->path + at, nm, m) &&
           (!at || (alike(e->path, d->path, d->len) && e->path[d->len] == '/'));
}

/* Y1, Y5 and Y9: compare what is below `root` with its LIST.TXT, both ways. */
static void compare(const char *name, long number_, const char *root) {
    char path[256], nm[256];
    char *list = map(LIST_MAX, ANON, -1);
    struct line *l = map(LINES * (long)sizeof *l, ANON, -1);
    long n = 0, r, fd = nsi(SYS_OPEN, (long)join(path, root, "/LIST.TXT", "", 0), 0, 0), bad = 0, files = 0, dirs = 0;
    int lines = 0;
    if (fd < 0) fail("list", fd);
    while (n < LIST_MAX - 1 && (r = nsi(SYS_READ, fd, (long)list + n, LIST_MAX - 1 - n)) > 0)
        n += r;
    nsi(SYS_CLOSE, fd, 0, 0);
    unsigned long sum = fnv(FNV0, list, n);

    for (const char *s = list; *s && lines < LINES; lines++) {
        struct line *e = &l[lines];
        unsigned long v;
        e->kind = *s;
        s = number(s + 2, &v, 10) + 1;
        e->size = (long)v;
        s = number(s, &e->sum, 16) + 1;
        e->path = s;
        while (*s && *s != '\n') s++;
        e->len = (int)(s - e->path);
        s += *s != 0;
    }
    for (int i = 0; i < lines; i++) {
        struct line *e = &l[i];
        join(path, root, "/", e->path, is_top(e) ? 0 : e->len);
        if (e->kind == 'f') {
            unsigned long got;
            long size = file(path, &got);
            if (size != e->size || got != e->sum) odd(&bad, "file", e->path, e->len, size);
            files++;
        }
        if (e->kind != 'd') continue;
        dirs++;
        e->seen += is_top(e);
        long k = 0, m, dots = 0;
        for (; (m = nsi(SYS_GETDENTS, (long)path, k, (long)nm)) > 0 && k < 1000; k++) {
            int j = 0;
            if (nm[0] == '.' && (m == 1 || (m == 2 && nm[1] == '.'))) {
                dots++;
                continue;
            }
            while (j < lines && !is_in(&l[j], e, nm, (int)m)) j++;
            if (j == lines) odd(&bad, "not in the list:", nm, (int)m, k);
            else l[j].seen++;
        }
        if (m < 0 || dots != (is_top(e) ? 0 : 2) || k - dots != e->size) odd(&bad, "directory", e->path, e->len, m < 0 ? m : k);
    }
    for (int i = 0; i < lines; i++)
        if (l[i].seen != 1) odd(&bad, "seen", l[i].path, l[i].len, l[i].seen);
    uline u;
    begin(&u, name);
    val(&u, "usb", number_);
    hex(&u, "list", sum);
    val(&u, "files", files);
    val(&u, "dirs", dirs);
    val(&u, "bad", bad);
    end(&u);
}

/* Wait until the system has four removable disks. */
static void sticks(void) {
    struct disk d[16];
    for (int i = 0; i < 900; i++, nap(100)) {
        long n = nsi(SYS_DISK_LIST, (long)d, 16, 0), have = 0;
        for (long k = 0; k < n && k < 16; k++)
            have += (d[k].flags & REMOVABLE) != 0;
        if (have == 4) return;
    }
    fail("sticks", 0);
}

/* ---- boot A ---- */

/* Y4: all four at once. */
static void y4(struct shared *w, long me) {
    char p[256];
    __atomic_add_fetch(&w->ready, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&w->ready, __ATOMIC_ACQUIRE) < 4)
        nsi(SYS_YIELD, 0, 0, 0);
    long fd = nsi(SYS_OPEN, (long)usb(p, 0, "/README.TXT"), 0, 0);
    if (fd >= 0 && nsi(SYS_READ, fd, (long)w->first[me], 64) == 64)
        __atomic_add_fetch(&w->opened, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&w->ran, 1, __ATOMIC_ACQ_REL);
    if (fd >= 0) nsi(SYS_CLOSE, fd, 0, 0);
}

static void y2(void) {
    const char *old = "/usb0/README.TXT", *new = "/usb0/NEW.TXT", *here = "/UFHERE.TXT";
    unsigned long sum, sum2;
    if (opens(here, O_RDWR | O_CREAT) != 0) fail("here", 0);
    uline u;
    begin(&u, "PRADYOS_USBFAT_Y2");
    val(&u, "wo", opens(old, O_WRONLY));
    val(&u, "rw", opens(old, O_RDWR));
    val(&u, "trunc", opens(old, O_RDWR | O_TRUNC));
    val(&u, "new", opens(new, O_RDWR | O_CREAT));
    val(&u, "newro", opens(new, O_CREAT));
    val(&u, "rm", nsi(SYS_UNLINK, (long)old, 0, 0));
    val(&u, "mv", nsi(SYS_RENAME, (long)old, (long)new, 0));
    val(&u, "out", nsi(SYS_RENAME, (long)old, (long)"/UFOUT.TXT", 0));
    val(&u, "in", nsi(SYS_RENAME, (long)here, (long)new, 0));
    val(&u, "ln", nsi(SYS_LINK, (long)old, (long)new, 0));
    val(&u, "dir", nsi(SYS_MKDIR, (long)new, 0755, 0));
    long fd = nsi(SYS_OPEN, (long)old, O_CREAT, 0644), n = whole(fd, &sum);
    val(&u, "mode", nsi(SYS_FCHMOD, fd, 0600, 0));
    val(&u, "own", nsi(SYS_FCHOWN, fd, 5, 5));
    end(&u);
    begin(&u, "PRADYOS_USBFAT_Y2S");
    val(&u, "old", n);
    val(&u, "same", file(old, &sum2) == n && sum == sum2);
    val(&u, "new", opens(new, 0));
    val(&u, "here", opens(here, 0));
    val(&u, "sync", nsi(SYS_SYNC, 0, 0, 0));
    end(&u);
}

/* What the copy of this program at `path` ends with. */
static long run(const char *path) {
    long pid = nsi(SYS_FORK, 0, 0, 0);
    if (pid < 0) fail("fork", pid);
    if (pid == 0) {
        const char *argv[] = { path, "P", 0 };
        quit(-nsi(SYS_EXECVE, (long)path, (long)argv, 0));
    }
    int st = 0;
    while (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) == -11) nap(10);
    return st;
}

static long map_x(long fd) {
    long m = nsi6(SYS_MMAP, 0, PAGE, 5, 2, fd, 0);
    return m > 0 ? 1 : m;
}
static long make_x(long fd) {
    long m = nsi6(SYS_MMAP, 0, PAGE, 1, 2, fd, 0);
    if (m <= 0) fail("mmap to read", m);
    return nsi(SYS_MPROTECT, m, PAGE, 5);
}

/* Y3. The copy on the system's disk shows that the file itself is a good program. */
static void y3(void) {
    const char *there = "/usb0/PROG.ELF", *here = "/UFPROG.ELF";
    char b[PAGE];
    long from = nsi(SYS_OPEN, (long)there, 0, 0), to = nsi(SYS_OPEN, (long)here, O_RDWR | O_CREAT | O_TRUNC, 0755), n;
    if (from < 0 || to < 0) fail("copy", from < 0 ? from : to);
    while ((n = nsi(SYS_READ, from, (long)b, sizeof b)) > 0)
        if (nsi(SYS_WRITE, to, (long)b, n) != n) fail("copy, write", n);
    nsi(SYS_CLOSE, to, 0, 0);
    long copy = run(here);
    to = nsi(SYS_OPEN, (long)here, 0, 0);
    const char *argv[] = { there, "P", 0 };
    uline u;
    begin(&u, "PRADYOS_USBFAT_Y3");
    val(&u, "copy", copy);
    val(&u, "cmap", map_x(to));
    val(&u, "cprot", make_x(to));
    val(&u, "map", map_x(from));
    val(&u, "prot", make_x(from));
    val(&u, "run", nsi(SYS_EXECVE, (long)there, (long)argv, 0));
    end(&u);
    nsi(SYS_CLOSE, from, 0, 0);
    nsi(SYS_CLOSE, to, 0, 0);
}

static void wait_for(long pid) {
    int st;
    while (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) == -11) nap(10);
}

/* Y5 needs a sovereign program for both: only for it is /usb0 a name at all. A view cannot
 * be left again, so this one is not the first program's. */
static void y5v(void) {
    uline u;
    begin(&u, "PRADYOS_USBFAT_Y5V");
    val(&u, "before", opens("/usb0/README.TXT", 0));
    val(&u, "view", nsi(SYS_MOUNTNS, (long)"/", 0, 0));
    val(&u, "usb", opens("/usb0/README.TXT", 0));
    val(&u, "fat", opens("/fat/HELLO.TXT", 0));
    end(&u);
}

static void y5(void) {
    struct shared *w = map(PAGE, COMMON, -1);
    long view = nsi(SYS_MOUNTNS, (long)"/usb0", 0, 0);
    compare("PRADYOS_USBFAT_Y5", 0, "");
    uline u;
    long pid = nsi(SYS_FORK, 0, 0, 0);    /* and an ordinary process */
    if (pid == 0) {
        w->usb = opens("/README.TXT", 0);
        w->fat = opens("/README.TXT", O_RDWR);
        quit(0);
    }
    wait_for(pid);
    const char *prog = "/PROG.ELF", *argv[] = { prog, "P", 0 };
    begin(&u, "PRADYOS_USBFAT_Y5R");
    val(&u, "view", view);
    val(&u, "usb", opens("/usb0/README.TXT", 0));
    val(&u, "fat", opens("/fat/HELLO.TXT", 0));
    val(&u, "up", opens("/../HELLO.TXT", 0));
    val(&u, "kid", w->usb);
    val(&u, "kidrw", w->fat);
    val(&u, "new", opens("/NEW.TXT", O_RDWR | O_CREAT));
    val(&u, "run", nsi(SYS_EXECVE, (long)prog, (long)argv, 0));
    end(&u);
}

/* One page that the four share: a file on the system's disk. It gets its name when it is
 * complete. */
static struct shared *common(long me) {
    const char *name = "/UFSHARE.BIN", *made = "/UFMAKE.BIN";
    long fd = -1, r;
    if (me == 0) {
        char b[PAGE];
        for (int i = 0; i < PAGE; i++) b[i] = 0;
        fd = nsi(SYS_OPEN, (long)made, O_RDWR | O_CREAT, 0644);
        r = fd < 0 ? fd : nsi(SYS_WRITE, fd, (long)b, PAGE);
        if (r != PAGE) fail("share", r);
        nsi(SYS_CLOSE, fd, 0, 0);
        if ((r = nsi(SYS_RENAME, (long)made, (long)name, 0)) != 0) fail("share, name", r);
    }
    for (int i = 0; i < 6000 && (fd = nsi(SYS_OPEN, (long)name, O_RDWR, 0)) < 0; i++) nap(10);
    if (fd < 0) fail("share, open", fd);
    struct shared *w = map(PAGE, 1, fd);
    nsi(SYS_CLOSE, fd, 0, 0);
    return w;
}

static void boot_a(long me) {
    struct shared *w = common(me);
    char p[256], q[256];
    uline u;
    sticks();
    nap(1000);                            /* Y4: nothing happens to a stick by itself */
    if (me == 0) {
        begin(&u, "PRADYOS_USBFAT_GO");
        end(&u);
    }
    y4(w, me);
    if (me == 1) y5v();
    if (me) quit(0);
    for (int i = 0; i < 6000 && w->ran < 4; i++) nap(10);
    begin(&u, "PRADYOS_USBFAT_Y4");
    val(&u, "opened", w->opened);
    val(&u, "same", alike(w->first[0], w->first[1], 64) && alike(w->first[0], w->first[2], 64) && alike(w->first[0], w->first[3], 64));
    end(&u);
    y2();
    y3();
    for (long n = 0; n < 3; n++)
        compare("PRADYOS_USBFAT_Y1", n, usb(p, n, ""));
    begin(&u, "PRADYOS_USBFAT_Y1N");
    val(&u, "open", opens(usb(p, 3, "/LIST.TXT"), 0));
    val(&u, "names", nsi(SYS_GETDENTS, (long)usb(p, 3, ""), 0, (long)q));
    end(&u);
    y5();
}

/* ---- boots B and C ---- */

static void none(long n) {                /* Y6 */
    char p[256], q[256];
    uline u;
    begin(&u, "PRADYOS_USBFAT_Y6");
    val(&u, "usb", n);
    val(&u, "r", opens(usb(p, n, "/LIST.TXT"), 0));
    val(&u, "again", opens(p, 0));
    val(&u, "names", nsi(SYS_GETDENTS, (long)usb(p, n, ""), 0, (long)q));
    end(&u);
}

/* Y8: pulled out after its first file has been read. */
static void y8(void) {
    unsigned long first, again;
    char c;
    long fd = nsi(SYS_OPEN, (long)"/usb0/FIRST.BIN", 0, 0), other = nsi(SYS_OPEN, (long)"/usb0/SECOND.BIN", 0, 0), r = 1;
    if (fd < 0 || other < 0) fail("open", fd < 0 ? fd : other);
    whole(fd, &first);
    uline u;
    begin(&u, "PRADYOS_USBFAT_PULL");
    end(&u);
    for (long at = 0; r == 1 && at < 600; at++, nap(100)) {     /* 60 s, a new page each time */
        nsi(SYS_LSEEK, other, at * PAGE, 0);
        r = nsi(SYS_READ, other, (long)&c, 1);
    }
    nsi(SYS_LSEEK, fd, 0, 0);
    if (whole(fd, &again) < 0) again = 0;
    begin(&u, "PRADYOS_USBFAT_Y8");
    hex(&u, "first", first);
    hex(&u, "again", again);
    val(&u, "other", r);
    end(&u);
}

__attribute__((noreturn, force_align_arg_pointer)) static void reader(long arg) {
    struct shared *w = (struct shared *)arg;
    char b[PAGE];
    long r;
    while ((r = nsi(SYS_READ, w->fd, (long)b, sizeof b)) > 0)
        __atomic_add_fetch(&w->pages, 1, __ATOMIC_ACQ_REL);
    w->end = r;
    __atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
    nsi(SYS_THREAD_EXIT, 0, 0, 0);
    for (;;) { }
}

/* Y7: a thread reads a file until the stick says nothing any more. What does that do to
 * the others? */
static void y7(void) {
    struct shared *w = map(PAGE, ANON, -1);
    char *stk = map(8 * PAGE, ANON, -1);
    w->fd = nsi(SYS_OPEN, (long)"/usb2/SLOW.BIN", 0, 0);
    if (w->fd < 0) fail("open", w->fd);
    long r = nsi6(SYS_THREAD_CREATE, (long)reader, (long)stk + 8 * PAGE, (long)w, 0, 0, 0);
    if (r < 0) fail("thread", r);
    long pages = 0;
    for (int still = 0; still < 200 && !w->done; nap(10)) {     /* no page for 2 s */
        still = w->pages == pages && pages ? still + 1 : 0;
        pages = w->pages;
    }
    long t0 = now_ms(), fd = nsi(SYS_OPEN, (long)"/UFSYNC.TXT", O_RDWR | O_CREAT, 0644);
    long wr = nsi(SYS_WRITE, fd, (long)"sync", 4), sync = nsi(SYS_SYNC, 0, 0, 0), waits = !w->done;
    long ms = now_ms() - t0;
    for (int i = 0; i < 12000 && !w->done; i++) nap(10);
    uline u;
    begin(&u, "[usbfat] Y7");
    val(&u, "pages", pages);
    val(&u, "ms", ms);
    end(&u);
    begin(&u, "PRADYOS_USBFAT_Y7");
    val(&u, "wr", wr);
    val(&u, "sync", sync);
    val(&u, "quick", ms <= 5000);
    val(&u, "waits", waits);
    val(&u, "r", w->done ? w->end : 1);
    end(&u);
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call usbfat_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void usbfat_main(long *sp) {
    char boot = sp[0] >= 2 ? *(const char *)sp[2] : 0;
    long me = sp[0] >= 3 ? *(const char *)sp[3] - '0' : 0;
    if (boot == 'P') quit(EXIT_P);
    if (boot == 'A') {
        boot_a(me);
    } else {
        sticks();
        if (boot == 'B') {
            for (long n = 0; n < 4; n++) none(n);
        } else {
            char p[256];
            none(1);
            compare("PRADYOS_USBFAT_Y9", 3, usb(p, 3, ""));
            y8();
            y7();
        }
    }
    uline u;
    begin(&u, "PRADYOS_USBFAT_DONE");
    val(&u, "root", opens(boot == 'A' ? "/README.TXT" : "/HELLO.TXT", 0));
    end(&u);
    quit(0);
}
