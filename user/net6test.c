/* user/net6test.c -- DDR-1239 P3 (C4.2): IPv6 for programs, gate smoke-ipv6.
 * Started five times in turn, with its part as argv[1]:
 *   a  sovereign: installs the rules
 *   b  CAP_NET, not sovereign: P1 to P5, P8
 *   c  neither: P9
 *   d  sovereign with CAP_NET: privacy mode P6, then an own network namespace P7
 *   e  sovereign: tells tools/ci/wirepeer.py that all is done
 * The peer has servers on ports 7777 and 7999 only. It counts every attempt on
 * another port, so a refusal that let a packet out is seen there. The image is one
 * read-only segment, so every buffer is on the stack. */
#include "pradyos.h"

#define NS_NET 4
#define ECHO   7777
#define NONE (-999999)
#define NET_ADDR6_HI 19         /* kernel/aether/aether.h, pinned there */
#define NET_ADDR6_LO 20

#define nsi pradyos_syscall

typedef struct { unsigned char b[16]; } addr;

/* 2001:db8:<net>::<last> */
static addr doc(unsigned net, unsigned last) {
    addr a;
    for (int i = 0; i < 16; i++)
        a.b[i] = 0;
    a.b[0] = 0x20; a.b[1] = 0x01; a.b[2] = 0x0d; a.b[3] = 0xb8;
    a.b[5] = (unsigned char)net;
    a.b[15] = (unsigned char)last;
    return a;
}

/* ::10.88.0.<last>, or ::ffff:10.88.0.<last> */
static addr four(int mapped, unsigned last) {
    addr a;
    for (int i = 0; i < 16; i++)
        a.b[i] = (unsigned char)((i == 10 || i == 11) && mapped ? 0xff : 0);
    a.b[12] = 10; a.b[13] = 88;
    a.b[15] = (unsigned char)last;
    return a;
}

static inline long nsi4(long n, long a1, long a2, long a3, long a4) {
    long r;
    register long r10 __asm__("r10") = a4;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

struct part { const char *t; long v; };

/* "text value" parts, then " .", in one write. */
static void say(const struct part *p, int parts) {
    char buf[200];
    long n = 0;
    for (int k = 0; k < parts; k++) {
        for (const char *t = p[k].t; *t && n < 170; t++)
            buf[n++] = *t;
        if (p[k].v == NONE)
            continue;
        unsigned long u = p[k].v < 0 ? 0UL - (unsigned long)p[k].v : (unsigned long)p[k].v;
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (p[k].v < 0)
            buf[n++] = '-';
        while (nd)
            buf[n++] = d[--nd];
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}
#define SAY(...) do { const struct part p_[] = { __VA_ARGS__ }; \
                      say(p_, (int)(sizeof p_ / sizeof p_[0])); } while (0)

__attribute__((noreturn)) static void quit(void) {
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* 1 when a connection may be opened, or the error. It is closed again. */
static long may(addr a, long port) {
    long h = nsi(SYS_SOCK_CONNECT6, (long)&a, port, 0);
    if (h < 0)
        return h;
    nsi(SYS_SOCK_CLOSE, h, 0, 0);
    return 1;
}

/* An open connection whose server has answered, or an error, or -99. The
 * machine's own address is ready some seconds after the start. */
static long talk(addr a, long port) {
    char b[4];
    for (int tries = 0; tries < 30; tries++) {
        long h = nsi(SYS_SOCK_CONNECT6, (long)&a, port, 0);
        if (h == -1 || h == -22)
            return h;
        long n = -1;
        for (int i = 0; h >= 0 && i < 100 && n != 4; i++) {
            b[0] = 's'; b[1] = 'i'; b[2] = 'x'; b[3] = '!';
            n = nsi(SYS_SOCK_WRITE, h, (long)b, 4);
            if (n != 4)
                nap(10);
        }
        b[0] = b[1] = b[2] = b[3] = 0;
        if (n == 4 && nsi4(SYS_SOCK_READ, h, (long)b, 4, 2000) == 4 &&
            b[0] == 's' && b[1] == 'i' && b[2] == 'x' && b[3] == '!')
            return h;
        if (h >= 0)
            nsi(SYS_SOCK_CLOSE, h, 0, 0);
        nap(500);
    }
    return -99;
}

static long echo(addr a, long port) {
    long h = talk(a, port);
    if (h < 0)
        return h;
    nsi(SYS_SOCK_CLOSE, h, 0, 0);
    return 1;
}

struct record {                 /* what SYS_READ_AUDIT returns */
    unsigned long when; unsigned pid, action; unsigned long id; unsigned result, pad;
};

/* P5: a refused attempt on a port of its own; its three records, in order. */
static void audit(addr a) {
    struct record r[64];
    unsigned long half[2] = { 0, 0 };
    long hi = 0, lo = 0, port = 0;
    for (int i = 0; i < 16; i++)
        half[i / 8] = half[i / 8] << 8 | a.b[i];
    may(a, 7779);
    long n = nsi(SYS_READ_AUDIT, (long)r, 64, 0);
    for (long i = 0; i < n; i++) {
        if (r[i].id != 7779)
            continue;
        port = 1;
        lo = i >= 1 && r[i - 1].action == NET_ADDR6_LO && r[i - 1].id == half[1] &&
             r[i - 1].pid == r[i].pid && r[i - 1].result == r[i].result;
        hi = i >= 2 && r[i - 2].action == NET_ADDR6_HI && r[i - 2].id == half[0] &&
             r[i - 2].pid == r[i].pid && r[i - 2].result == r[i].result;
    }
    SAY({ "PRADYOS_NET6_P5 hi=", hi }, { " lo=", lo }, { " port=", port });
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov 16(%rsp), %rdi\n"        /* argv[1] */
        "  and $-16, %rsp\n"
        "  call net6_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void net6_main(const char *part) {
    addr peer = doc(0x88, 1);

    if (*part == 'a') {
        addr v4 = four(1, 1);
        long r1 = nsi(SYS_NET_ALLOW6, (long)&peer, ECHO, 0);
        long r2 = nsi(SYS_NET_ALLOW6, (long)&v4, ECHO, 0);
        long r3 = nsi(SYS_NET_ALLOW, 0x0A580001L, 53, 0);
        SAY({ "PRADYOS_NET6_P0 six=", r1 }, { " four=", r2 }, { " dns=", r3 });
    } else if (*part == 'b') {
        addr none = four(0, 1), multi = doc(0x88, 1), link = doc(0, 1);
        long old = may(none, ECHO);
        for (int i = 12; i < 16; i++)
            none.b[i] = 0;
        multi.b[0] = 0xff; multi.b[1] = 0x02;
        link.b[0] = 0xfe; link.b[1] = 0x80;
        SAY({ "PRADYOS_NET6_P1 ok=", echo(peer, ECHO) });
        SAY({ "PRADYOS_NET6_P2 port=", may(peer, 7778) }, { " addr=", may(doc(0x99, 1), ECHO) });
        SAY({ "PRADYOS_NET6_P3 off=", may(four(1, 2), ECHO) }, { " on=", echo(four(1, 1), ECHO) });
        SAY({ "PRADYOS_NET6_P4 none=", may(none, ECHO) }, { " multi=", may(multi, ECHO) },
            { " link=", may(link, ECHO) }, { " old=", old });
        audit(doc(0x99, 7));
        addr got = doc(0, 0);
        unsigned host = 0;
        long r = nsi(SYS_DNS_RESOLVE6, (long)"six.test", (long)&got, 0);
        long same = 1;
        for (int i = 0; i < 16; i++)
            same &= got.b[i] == peer.b[i];
        long r4 = nsi(SYS_DNS_RESOLVE, (long)"six.test", (long)&host, 0);
        SAY({ "PRADYOS_NET6_P8 r=", r }, { " same=", same }, { " four=", r4 ? r4 : host == 0x0A580001u });
    } else if (*part == 'c') {
        SAY({ "PRADYOS_NET6_P9 r=", may(peer, ECHO) });
    } else if (*part == 'd') {
        long h = talk(peer, ECHO);
        nsi(SYS_SET_MODE, 2, 0, 0);              /* privacy on */
        addr got;
        long c = may(peer, 7780), w = nsi(SYS_SOCK_WRITE, h, (long)"six!", 4);
        long d = nsi(SYS_DNS_RESOLVE6, (long)"no.test", (long)&got, 0);
        nsi(SYS_SET_MODE, 3, 0, 0);              /* and off */
        nsi(SYS_SOCK_CLOSE, h, 0, 0);
        SAY({ "PRADYOS_NET6_P6 live=", h >= 0 }, { " connect=", c }, { " write=", w }, { " dns=", d });
        long u = nsi(SYS_UNSHARE, NS_NET, 0, 0);
        SAY({ "PRADYOS_NET6_P7 own=", u }, { " r=", may(peer, 7781) });
    } else {
        SAY({ "PRADYOS_NET6_DONE r=", echo(peer, 7999) });
    }
    quit();
}
