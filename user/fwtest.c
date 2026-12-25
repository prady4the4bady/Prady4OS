/* user/fwtest.c -- DDR-1240 P1 (C3.4): the firewall, gate smoke-firewall.
 * Started three times in turn, with its part as argv[1]:
 *   a  CAP_NET, not sovereign: may not touch the rules
 *   b  sovereign, in a network namespace of its own: neither
 *   c  sovereign: changes the rules. For each phase it sends one letter to
 *      tools/ci/wirepeer.py, which tries things from outside and answers when it
 *      is done. What came of them is in the peer's log; what only the kernel
 *      can know, its counters and refusals, is printed here.
 * The image is one read-only segment, so every buffer is on the stack. */
#include "pradyos.h"
#include "../kernel/fw.h"

#define NS_NET 4
#define NONE (-999999)
#define NET_CONNECT 4           /* kernel/aether/aether.h, pinned there */
#define FW_BLOCKED  33
#define FIREWALL    21
#define FW_SET      32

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

/* ::ffff:10.88.0.<last> */
static addr four(unsigned last) {
    addr a;
    for (int i = 0; i < 16; i++)
        a.b[i] = (unsigned char)(i == 10 || i == 11 ? 0xff : 0);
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


static long set(const struct fw_rule *r, long n) {
    return nsi(SYS_FIREWALL, FW_OP_SET, (long)r, n);
}

static struct fw_rule rule(int dir, int action, int proto, addr a, int prefix, int lo, int hi) {
    struct fw_rule r;
    r.dir = (unsigned char)dir;
    r.action = (unsigned char)action;
    r.proto = (unsigned char)proto;
    r.prefix = (unsigned char)prefix;
    for (int i = 0; i < 16; i++)
        r.addr[i] = a.b[i];
    r.port_lo = (unsigned short)lo;
    r.port_hi = (unsigned short)hi;
    r.rate = r.zero = 0;
    r.hits = 0;
    return r;
}

/* The peer does phase `c` and answers. 1, or 0 when it did not. */
static long phase(char c) {
    addr p = four(1);
    char b[4] = { c, 0, 0, 0 };
    long h = nsi(SYS_SOCK_CONNECT6, (long)&p, 7999, 0), n = -1;
    for (int i = 0; h >= 0 && i < 300 && n != 1; i++) {
        n = nsi(SYS_SOCK_WRITE, h, (long)b, 1);
        if (n != 1)
            nap(10);
    }
    long ok = 0;
    b[0] = 0;
    for (int i = 0; n == 1 && i < 30 && !ok; i++)
        ok = nsi4(SYS_SOCK_READ, h, (long)b, 1, 2000) == 1 && b[0] == c;
    if (h >= 0)
        nsi(SYS_SOCK_CLOSE, h, 0, 0);
    if (!ok)
        SAY({ "PRADYOS_FW_PHASE missing=", c });
    return ok;
}

static unsigned long dropped(int way) {
    unsigned long d[2] = { 0, 0 };
    nsi(SYS_FIREWALL, FW_OP_DROPS, (long)d, 0);
    return d[way];
}

struct record {                 /* what SYS_READ_AUDIT returns */
    unsigned long when; unsigned pid, action; unsigned long id; unsigned result, pad;
};

/* The newest record of that kind: its id, or -1. */
static long audited(unsigned action, unsigned result) {
    struct record r[64];
    long n = nsi(SYS_READ_AUDIT, (long)r, 64, 0), id = -1;
    for (long i = 0; i < n; i++)
        if (r[i].action == action && r[i].result == result)
            id = (long)r[i].id;
    return id;
}

/* Every list here has one good rule and one that is none. */
static void wrong(const struct fw_rule *old, long had) {
    struct fw_rule r[33], now[2];
    long v[6];
    for (int k = 0; k < 5; k++) {
        r[0] = rule(FW_IN, FW_DROP, FW_ANY, four(0), 0, 0, 65535);
        r[1] = r[0];
        if (k == 0) r[1].dir = 3;
        if (k == 1) r[1].prefix = 129;
        if (k == 2) r[1].port_lo = 9, r[1].port_hi = 8;
        if (k == 3) r[1].rate = 1;
        if (k == 4) r[1].action = 0;
        v[k] = set(r, 2);
    }
    for (int i = 0; i < 33; i++)
        r[i] = rule(FW_IN, FW_ALLOW, FW_ANY, four(0), 0, 0, 65535);
    v[5] = set(r, 33);
    SAY({ "PRADYOS_FW_F7 dir=", v[0] }, { " bits=", v[1] }, { " range=", v[2] },
        { " rate=", v[3] }, { " act=", v[4] }, { " many=", v[5] });
    long n = nsi(SYS_FIREWALL, FW_OP_GET, (long)now, 2), same = n == had;
    for (int i = 0; i < 2; i++)
        same &= now[i].proto == old[i].proto && now[i].action == old[i].action &&
                now[i].port_lo == old[i].port_lo;
    SAY({ "PRADYOS_FW_F7 kept=", same }, { " ptr=", nsi(SYS_FIREWALL, FW_OP_SET, 0x10, 1) },
        { " op=", nsi(SYS_FIREWALL, 9, 0, 0) });
}

/* DDR-1240 section 4: rates. The peer measures. */
static void rates(const struct fw_rule *old, long had) {
    struct fw_rule r[3];
    addr any = four(0);
    long v[5];
    static const unsigned bad[4] = { FW_RATE_MIN - 1, FW_RATE_MAX + 1, FW_RATE_MIN, FW_RATE_MIN };
    phase('a');
    r[0] = rule(FW_IN, FW_ALLOW, FW_TCP, four(1), 128, 8007, 8007);
    r[1] = rule(FW_IN, FW_ALLOW, FW_TCP, four(9), 128, 8007, 8007);
    r[2] = rule(FW_IN, FW_ALLOW, FW_ANY, any, 0, 0, 65535);
    r[0].rate = 16000;                           /* tools/ci/wirepeer.py: RATE */
    r[1].rate = 64000;
    v[0] = set(r, 3);
    phase('b');
    r[0].rate = FW_RATE_MIN;
    v[1] = set(r, 3);
    phase('c');
    unsigned long was = dropped(1);
    phase('d');
    SAY({ "PRADYOS_FW_R5 set=", v[0] }, { ",", v[1] }, { " full=", dropped(1) > was });
    set(r, 3);                                   /* a new list: full credit, nothing waits */
    phase('g');
    r[0] = rule(FW_IN, FW_DROP, FW_TCP, any, 0, 8007, 8007);
    set(&r[0], 1);
    phase('h');
    for (int i = 0; i < 4; i++) {
        r[0] = rule(FW_IN, i == 2 ? FW_DROP : FW_ALLOW, i == 3 ? FW_PING : FW_TCP, any, 0, 0, 65535);
        r[0].rate = bad[i];
        v[i] = set(r, 1);
    }
    r[0] = rule(FW_IN, FW_ALLOW, FW_TCP, any, 0, 0, 65535);
    r[0].rate = FW_RATE_MAX;
    v[4] = set(r, 1);
    SAY({ "PRADYOS_FW_R7 low=", v[0] }, { " high=", v[1] }, { " drop=", v[2] }, { " ping=", v[3] },
        { " most=", v[4] });
    set(old, had);
}

static void rules(void) {
    struct fw_rule old[4], r[3];
    long had = nsi(SYS_FIREWALL, FW_OP_GET, (long)old, 4);
    SAY({ "PRADYOS_FW_F0 n=", had }, { " ping=", old[0].proto == FW_PING },
        { " port=", old[1].port_lo });
    phase('1');                                  /* F1, and it leaves a connection open */

    SAY({ "PRADYOS_FW_F3 set=", set(r, 0) });
    phase('3');

    addr any = four(0);
    r[0] = rule(FW_IN, FW_ALLOW, FW_TCP, four(9), 128, 8007, 8007);
    r[1] = rule(FW_IN, FW_DROP, FW_TCP, any, 120, 8007, 8007);
    r[2] = rule(FW_IN, FW_ALLOW, FW_ANY, any, 0, 0, 65535);
    SAY({ "PRADYOS_FW_F2 set=", set(r, 3) }, { " aud=", audited(FIREWALL, FW_SET) });
    phase('2');
    long n = nsi(SYS_FIREWALL, FW_OP_GET, (long)r, 3);
    SAY({ "PRADYOS_FW_F8 n=", n }, { " allow=", r[0].hits > 0 }, { " drop=", r[1].hits > 0 },
        { " rest=", r[2].hits > 0 });

    set(old, had);
    wrong(old, had);
    phase('6');
    unsigned long was = dropped(0);
    phase('s');                                  /* five pings that claim to come from us */
    SAY({ "PRADYOS_FW_F6 self=", dropped(0) - was >= 5 });
    was = dropped(0);
    phase('u');                                  /* from now on a wrong answer comes first */
    char name[] = "six.test";
    addr got = any;
    long rc = nsi(SYS_DNS_RESOLVE6, (long)name, (long)&got, 0);
    SAY({ "PRADYOS_FW_F8 dns=", rc }, { " last=", got.b[15] }, { " wrong=", dropped(0) - was >= 1 });

    addr six = doc(0x88, 1);
    r[0] = rule(FW_OUT, FW_DROP, FW_TCP, six, 128, 7778, 7780);
    set(r, 1);
    long lo = talk(six, 7777), hi = talk(six, 7781), v4 = talk(four(1), 7778);
    SAY({ "PRADYOS_FW_F4 lo=", lo >= 0 }, { " first=", talk(six, 7778) },
        { " last=", talk(six, 7780) }, { " hi=", hi >= 0 }, { " four=", v4 >= 0 },
        { " aud=", audited(NET_CONNECT, FW_BLOCKED) });
    phase('4');                                  /* the peer counts from here */
    r[0].port_lo = 7777;
    set(r, 1);
    was = dropped(1);
    long w = nsi(SYS_SOCK_WRITE, lo, (long)name, 4);
    phase('5');
    SAY({ "PRADYOS_FW_F5 wrote=", w }, { " out=", dropped(1) - was >= 1 });
    set(old, had);
    rates(old, had);
    SAY({ "PRADYOS_FW_DONE r=", phase('e') });
}

__attribute__((noreturn, force_align_arg_pointer, used)) void fw_main(const char *arg) {
    char part = *arg;
    if (part == 'c') {
        rules();
        quit();
    }
    struct fw_rule r[1];
    unsigned long d[2];
    long ns = part == 'b' ? nsi(SYS_UNSHARE, NS_NET, 0, 0) : 0;
    long s = set(r, 0), g = nsi(SYS_FIREWALL, FW_OP_GET, (long)r, 1);
    SAY({ part == 'b' ? "PRADYOS_FW_F7 ns=" : "PRADYOS_FW_F7 plain=", ns }, { " set=", s },
        { " get=", g }, { " drops=", nsi(SYS_FIREWALL, FW_OP_DROPS, (long)d, 0) });
    quit();
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov 16(%rsp), %rdi\n"        /* argv[1] */
        "  and $-16, %rsp\n"
        "  call fw_main\n"
        "  ud2\n");
