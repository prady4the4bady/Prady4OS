/* user/printd.c - the print service (DDR-1247).
 *
 * The kernel starts it with CAP_NET, and only if /PRINTER.CFG exists. It takes
 * the files /SPOOL/<name>.JOB in the order of their names, sends each to the one
 * printer of /PRINTER.CFG and removes it when the printer has finished. The
 * printer must be on the allowlist like every other host. */
#include <arpa/inet.h>

#include "ipp.h"
#include "pradyos.h"

enum { DONE, BAD, WAIT };                        /* what became of a job */
enum { NAME = 40, ANSWER = 65536, PATIENCE = 60000 };
#define E_PERM (-1L)
#define E_BADF (-9L)
#define CFG    "/PRINTER.CFG"
#define SPOOL  "/SPOOL/"

static struct { u8 addr[16]; unsigned port; char host[64], uri[200], path[128]; } g_cfg;
static u8 g_answer[ANSWER];
static struct ipp_in g_in;
static struct ipp_out g_req;
static struct printer g_printer;
static struct page g_page;
static const char *g_why;                        /* for WAIT and BAD */
static char g_line[200], g_said[200];
static unsigned g_id, g_cancel;                  /* a job of ours that must not print */
static char g_cancel_name[NAME];

static long nsi4(long n, long a1, long a2, long a3, long a4) {
    long r;
    register long r10 __asm__("r10") = a4;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

static unsigned long now_ms(void) {
    long t[2] = { 0, 0 };
    pradyos_syscall(SYS_CLOCK_GETTIME, 1, (long)t, 0);
    return (unsigned long)t[0] * 1000 + (unsigned long)t[1] / 1000000;
}

static void nap(unsigned ms) {
    long t[2] = { ms / 1000, (long)(ms % 1000) * 1000000 };
    pradyos_syscall(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* ---- lines on the console ---- */
static void add(const char *s) {
    unsigned n = (unsigned)strlen(g_line), k = (unsigned)strlen(s);
    if (n + k < sizeof g_line - 2) memcpy(g_line + n, s, k + 1);
}

static const char *number(unsigned long v, unsigned base) {
    static char b[24];
    char *p = b + sizeof b - 1;
    do *--p = "0123456789ABCDEF"[v % base]; while (v /= base);
    return p;
}

static void line(const char *job, const char *word) {
    strcpy(g_line, "PRADYOS_PRINT ");
    add(job);
    add(" ");
    add(word);
}

/* Written once, however often it is true. */
static void say(void) {
    if (!strcmp(g_line, g_said)) return;
    strcpy(g_said, g_line);
    unsigned n = (unsigned)strlen(g_line);
    g_line[n] = '\n';
    pradyos_syscall(SYS_WRITE, 1, (long)g_line, n + 1);
}

/* ---- /PRINTER.CFG: printer=ipp://<address>[:port]/<path> ---- */
static int cfg_read(void) {
    char b[512], *p = b, *e;
    long fd = pradyos_syscall(SYS_OPEN, (long)CFG, 0, 0);
    long n = fd < 0 ? -1 : pradyos_syscall(SYS_READ, fd, (long)b, sizeof b - 1);
    if (fd >= 0) pradyos_syscall(SYS_CLOSE, fd, 0, 0);
    if (n <= 0) return -1;
    b[n] = 0;
    while (strncmp(p, "printer=ipp://", 14)) {
        if (!(p = strchr(p, '\n'))) return -1;
        p++;
    }
    p += 8;
    for (e = p; *e > ' '; e++) {}
    *e = 0;
    if (e - p >= (long)sizeof g_cfg.uri) return -1;
    strcpy(g_cfg.uri, p);
    p += 6;
    char *path = strchr(p, '/');
    if (strlen(path ? path : "/") >= sizeof g_cfg.path) return -1;
    strcpy(g_cfg.path, path ? path : "/");
    if (path) *path = 0;
    if (strlen(p) >= sizeof g_cfg.host) return -1;
    strcpy(g_cfg.host, p);                       /* with its port, for "Host:" */
    int six = *p == '[';
    char *end = strchr(p, six ? ']' : ':');
    if (six && !end) return -1;
    g_cfg.port = 631;
    if (end) {
        char *d = six ? end + 1 : end;
        if (*d) {
            if (*d++ != ':' || !*d) return -1;
            for (g_cfg.port = 0; *d; d++) {
                if (*d < '0' || *d > '9' || g_cfg.port > 6553) return -1;
                g_cfg.port = g_cfg.port * 10 + (unsigned)(*d - '0');
            }
        }
        *end = 0;
    }
    memset(g_cfg.addr, 0, 10);
    g_cfg.addr[10] = g_cfg.addr[11] = 0xFF;
    return inet_pton(six ? AF_INET6 : AF_INET, p + six, six ? g_cfg.addr : g_cfg.addr + 12) == 1 &&
           g_cfg.port - 1 < 65535 ? 0 : -1;
}

/* ---- one connection ---- */
struct conn { long h; int open, broken; unsigned n; u8 b[2048]; };
static struct conn g_c;

static void conn_flush(struct conn *c) {
    unsigned at = 0;
    unsigned long last = now_ms();
    while (at < c->n && !c->broken) {
        long r = pradyos_syscall(SYS_SOCK_WRITE, c->h, (long)(c->b + at), c->n - at);
        if (r > 0) {
            at += (unsigned)r;
            c->open = 1;
            last = now_ms();
        } else if (r == E_BADF && c->open) {
            c->broken = 1;
        } else if (now_ms() - last > (c->open ? PATIENCE : 10000)) {
            c->broken = 1;
        } else if (r == E_BADF) {                /* not connected yet, or refused */
            if (nsi4(SYS_SOCK_READ, c->h, (long)g_answer, 1, 50)) c->broken = 1;
        } else if (r == 0 || r == -5) {          /* no room now */
            nap(10);
        } else {
            c->broken = 1;
        }
    }
    c->n = 0;
}

static void conn_put(void *arg, const void *p, unsigned n) {
    struct conn *c = arg;
    const u8 *q = p;
    while (n) {
        unsigned k = sizeof c->b - c->n < n ? (unsigned)sizeof c->b - c->n : n;
        memcpy(c->b + c->n, q, k);
        c->n += k;
        q += k;
        n -= k;
        if (c->n == sizeof c->b) conn_flush(c);
    }
}

static void conn_text(struct conn *c, const char *s) { conn_put(c, s, (unsigned)strlen(s)); }

/* The whole answer. 0, or -1 with g_why. */
static int conn_answer(struct conn *c) {
    struct http h;
    unsigned n = 0;
    unsigned long last = now_ms();
    for (;;) {
        unsigned long t = now_ms();
        long r = n == ANSWER ? -1 : nsi4(SYS_SOCK_READ, c->h, (long)(g_answer + n), ANSWER - n, 500);
        int eof = r < 0 || (r == 0 && now_ms() - t < 250);   /* 0 at once: no more will come */
        if (r > 0) {
            n += (unsigned)r;
            last = now_ms();
        }
        int k = n ? http_answer(g_answer, n, eof, &h) : 0;
        if (k == 1) break;
        g_why = k < 0 ? "its answer makes no sense" : "it does not answer";
        if (k < 0 || eof || now_ms() - last > PATIENCE) return -1;
    }
    if (h.status != 200) {
        g_why = h.status == 401 ? "it wants a password" : h.status == 426 ? "it wants encryption"
              : h.status == 404 ? "it does not know that path" : "it answers with an HTTP error";
        return -1;
    }
    g_why = "its answer makes no sense";
    return ipp_open(&g_in, g_answer + h.at, h.len);
}

/* Sends g_req and then `len` bytes from doc(). The printer's status, or -1. */
static int call(unsigned long len, void (*doc)(struct conn *, void *), void *arg) {
    struct conn *c = &g_c;
    c->h = pradyos_syscall(SYS_SOCK_CONNECT6, (long)g_cfg.addr, g_cfg.port, 0);
    if (c->h < 0) {
        g_why = c->h == E_PERM ? "the network rules do not allow this printer" : "no connection is free";
        return -1;
    }
    c->open = c->broken = 0;
    c->n = 0;
    conn_text(c, "POST ");
    conn_text(c, g_cfg.path);
    conn_text(c, " HTTP/1.1\r\nHost: ");
    conn_text(c, g_cfg.host);
    conn_text(c, "\r\nContent-Type: application/ipp\r\nConnection: close\r\nContent-Length: ");
    conn_text(c, number(g_req.n + len, 10));
    conn_text(c, "\r\n\r\n");
    conn_put(c, g_req.b, g_req.n);
    if (doc) doc(c, arg);
    conn_flush(c);
    int r = -1;
    if (c->broken && !c->open) g_why = "it is not reachable";
    else if (conn_answer(c) == 0) r = g_in.status;       /* also after a break: it may say why */
    pradyos_syscall(SYS_SOCK_CLOSE, c->h, 0, 0);
    return r;
}

static void request(int op, unsigned job) { ipp_start(&g_req, op, ++g_id, g_cfg.uri, job); }

static int refused(int status, const char *what) {
    static char b[80];
    strcpy(b, "it refuses ");
    strcpy(b + strlen(b), what);
    strcpy(b + strlen(b), " with 0x");
    strcpy(b + strlen(b), number((unsigned)status, 16));
    g_why = b;
    return status >= 0x500 ? WAIT : BAD;         /* 5xx: the printer's trouble, 4xx: ours */
}

/* ---- the document ---- */
struct doc { long fd; int kind; };

static void doc_send(struct conn *c, void *arg) {
    struct doc *d = arg;
    static u8 b[2048];
    long n;
    pradyos_syscall(SYS_LSEEK, d->fd, 0, 0);
    while ((!c || !c->broken) && (n = pradyos_syscall(SYS_READ, d->fd, (long)b, sizeof b)) > 0) {
        if (d->kind != DOC_TEXT) conn_put(c, b, (unsigned)n);
        else for (long i = 0; i < n; i++) page_byte(&g_page, b[i]);
    }
    if (d->kind == DOC_TEXT) page_finish(&g_page);
}

static void doc_text(struct conn *c, void *arg) {
    (void)page_start(&g_page, &g_printer);
    g_page.put = c ? conn_put : 0;
    g_page.arg = c;
    doc_send(c, arg);
}

/* ---- one job ---- */
static int job_state(unsigned id, struct job *j) {
    request(IPP_GET_JOB, id);
    ipp_text(&g_req, IPP_KEYWORD, "requested-attributes", "job-state");
    ipp_be(&g_req, IPP_END, 1);
    int st = call(0, 0, 0);
    if (st >= 0 && st < 0x100 && job_read(&g_in, j) < 0) st = -1;
    return st;
}

static int ask_printer(void) {
    static const char *const want[] = {
        "document-format-supported", "pwg-raster-document-type-supported",
        "pwg-raster-document-resolution-supported", "media-default",
        "printer-is-accepting-jobs", "printer-state-reasons",
    };
    request(IPP_GET_PRINTER, 0);
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++)
        ipp_text(&g_req, IPP_KEYWORD, i ? 0 : "requested-attributes", want[i]);
    ipp_be(&g_req, IPP_END, 1);
    int st = call(0, 0, 0);
    if (st >= 0x100) { (void)refused(st, "to describe itself"); return -1; }
    return st < 0 || printer_read(&g_in, &g_printer) < 0 ? -1 : 0;
}

static int cancel(unsigned id) {
    request(IPP_CANCEL_JOB, id);
    ipp_be(&g_req, IPP_END, 1);
    return call(0, 0, 0);
}

static int follow(const char *name, unsigned id) {
    for (;; nap(2000)) {
        struct job j;
        int st = job_state(id, &j);
        if (st == IPP_NOT_FOUND) return DONE;    /* finished long enough ago to be forgotten */
        if (st < 0 || st >= 0x100 || !j.state) {
            if (st >= 0x100) (void)refused(st, "to tell the state");
            line(name, "wait: ");
            add(g_why);
            say();
            nap(3000);
            continue;
        }
        if (j.state == 9) return DONE;
        g_why = "the printer gave it up";
        if (j.state > 6) return BAD;
        const char *reason = ask_printer() == 0 && g_printer.reason[0] ? g_printer.reason : "none";
        line(name, "state=");
        add(number(j.state, 10));
        add(" ");
        add(reason);
        say();
    }
}

static int print_open(const char *name, struct doc *d) {
    static u8 head[4096];
    long n = 0, r, size = pradyos_syscall(SYS_LSEEK, d->fd, 0, 2);
    pradyos_syscall(SYS_LSEEK, d->fd, 0, 0);
    while (n < (long)sizeof head && (r = pradyos_syscall(SYS_READ, d->fd, (long)head + n, (long)sizeof head - n)) > 0)
        n += r;
    d->kind = doc_kind(head, (unsigned)n);
    g_why = "it is no text, JPEG, PDF or PWG raster file";
    if (d->kind == DOC_NONE) return BAD;
    if (ask_printer() < 0) return WAIT;
    g_why = "the printer takes no jobs now";
    if (g_printer.busy) return WAIT;
    g_why = "the printer does not take this kind of file";
    if (!(g_printer.docs & (d->kind == DOC_TEXT ? 1u << DOC_PWG : 1u << d->kind))) return BAD;   /* PT6 */
    unsigned long bytes = (unsigned long)size;
    if (d->kind == DOC_TEXT) {
        g_why = "the printer has no paper size, resolution or color that can be drawn";
        if (page_start(&g_page, &g_printer) < 0) return BAD;
        g_page.total = 0;
        doc_text(0, d);
        bytes = g_page.bytes;
        g_page.total = g_page.pages;
    }

    request(IPP_CREATE_JOB, 0);
    ipp_text(&g_req, IPP_NAME, "job-name", name);
    ipp_be(&g_req, IPP_END, 1);
    struct job j;
    int st = call(0, 0, 0);
    if (st < 0) return WAIT;
    if (st >= 0x100) return refused(st, "the job");
    g_why = "its answer makes no sense";
    if (job_read(&g_in, &j) < 0 || !j.id) return WAIT;

    request(IPP_SEND_DOCUMENT, j.id);
    ipp_text(&g_req, IPP_MIME, "document-format", doc_mime[d->kind]);        /* PT5 */
    ipp_number(&g_req, IPP_BOOLEAN, "last-document", 1);
    ipp_be(&g_req, IPP_END, 1);
    st = call(bytes, d->kind == DOC_TEXT ? doc_text : doc_send, d);
    if (st < 0) {                                /* it may have part of it, or all */
        g_cancel = j.id;                         /* PT8 */
        strcpy(g_cancel_name, name);
        return WAIT;
    }
    if (st >= 0x100) {
        (void)cancel(j.id);
        return refused(st, "the document");
    }
    line(name, "sent pages=");
    add(number(d->kind == DOC_TEXT ? g_page.pages : 0, 10));
    add(" bytes=");
    add(number(bytes, 10));
    say();
    return follow(name, j.id);
}

static int print_job(const char *name, const char *path) {
    g_why = "no line printer=ipp://<address>/<path> in " CFG;
    if (cfg_read() < 0) return WAIT;
    if (g_cancel) {
        struct job j = { 0, 0 };
        int st = cancel(g_cancel);
        if (st < 0) return WAIT;
        if (st == IPP_NOT_POSSIBLE && !strcmp(name, g_cancel_name)) {
            st = job_state(g_cancel, &j);        /* over already: did it print? */
            if (st < 0) return WAIT;
        }
        g_cancel = 0;
        if (j.state == 9) return DONE;
    }
    struct doc d = { pradyos_syscall(SYS_OPEN, (long)path, 0, 0), 0 };
    g_why = "the file cannot be read";
    if (d.fd < 0) return BAD;
    int r = print_open(name, &d);
    pradyos_syscall(SYS_CLOSE, d.fd, 0, 0);
    return r;
}

/* The first name that ends in .JOB. */
static int next_job(char *name) {
    char b[256];
    *name = 0;
    for (long i = 0;; i++) {
        long n = pradyos_syscall(SYS_GETDENTS, (long)"/SPOOL", i, (long)b);
        if (n <= 0) return *name != 0;
        if (n >= NAME || n < 5) continue;
        b[n] = 0;
        if (!ipp_word((u8 *)b + n - 4, (u8 *)b + n, ".job")) continue;
        if (!*name || strcmp(b, name) < 0) strcpy(name, b);     /* PT12: > 0 */
    }
}

int main(void) {
    char name[NAME], path[sizeof SPOOL + NAME], bad[sizeof path];
    line("-", "ready .");
    say();
    for (;;) {
        if (!next_job(name)) {
            nap(1000);
            continue;
        }
        strcpy(path, SPOOL);
        strcpy(path + strlen(path), name);
        int r = print_job(name, path);
        line(name, r == DONE ? "done ." : r == BAD ? "bad: " : "wait: ");
        if (r != DONE) add(g_why);
        if (r == DONE) {
            pradyos_syscall(SYS_UNLINK, (long)path, 0, 0);
        } else if (r == BAD) {
            strcpy(bad, path);
            strcpy(bad + strlen(bad) - 3, "BAD");
            pradyos_syscall(SYS_UNLINK, (long)bad, 0, 0);
            pradyos_syscall(SYS_RENAME, (long)path, (long)bad, 0);
        }
        say();
        if (r == WAIT) nap(5000);
    }
}
