/* user/ipp.h - the part of printing that needs no system call (DDR-1247): IPP
 * requests, the printer's answers, and text drawn as PWG raster. The host test
 * tools/ci/ipptest.c compiles it too. Nothing in an answer is trusted. */
#pragma once

#include <string.h>

#include "print_font.h"

typedef unsigned char u8;

/* ---- numbers of RFC 8010 and 8011 ---- */
enum {
    IPP_CREATE_JOB = 0x05, IPP_SEND_DOCUMENT = 0x06, IPP_CANCEL_JOB = 0x08,
    IPP_GET_JOB = 0x09, IPP_GET_PRINTER = 0x0B,

    IPP_OPERATION = 0x01, IPP_JOB = 0x02, IPP_END = 0x03,

    IPP_INTEGER = 0x21, IPP_BOOLEAN = 0x22, IPP_ENUM = 0x23, IPP_RESOLUTION = 0x32,
    IPP_NAME = 0x42, IPP_KEYWORD = 0x44, IPP_URI = 0x45, IPP_CHARSET = 0x47,
    IPP_LANGUAGE = 0x48, IPP_MIME = 0x49,

    IPP_NOT_POSSIBLE = 0x0404, IPP_NOT_FOUND = 0x0406,
};

/* ---- a request, built in memory ---- */
struct ipp_out { u8 b[2048]; unsigned n; };

static void ipp_put(struct ipp_out *o, const void *p, unsigned n) {
    if (n > sizeof o->b - o->n) n = 0;           /* the longest one needs 700 bytes */
    memcpy(o->b + o->n, p, n);
    o->n += n;
}

static void ipp_be(struct ipp_out *o, unsigned v, int bytes) {
    while (bytes--) {
        u8 c = (u8)(v >> 8 * bytes);
        ipp_put(o, &c, 1);
    }
}

/* name 0: one more value of the attribute before it. */
static void ipp_text(struct ipp_out *o, int tag, const char *name, const char *val) {
    ipp_be(o, (unsigned)tag, 1);
    ipp_be(o, name ? (unsigned)strlen(name) : 0, 2);
    if (name) ipp_put(o, name, (unsigned)strlen(name));
    ipp_be(o, (unsigned)strlen(val), 2);
    ipp_put(o, val, (unsigned)strlen(val));
}

static void ipp_number(struct ipp_out *o, int tag, const char *name, unsigned v) {
    ipp_be(o, (unsigned)tag, 1);
    ipp_be(o, (unsigned)strlen(name), 2);
    ipp_put(o, name, (unsigned)strlen(name));
    ipp_be(o, tag == IPP_BOOLEAN ? 1 : 4, 2);
    ipp_be(o, v, tag == IPP_BOOLEAN ? 1 : 4);
}

static void ipp_start(struct ipp_out *o, int op, unsigned id, const char *uri, unsigned job) {
    o->n = 0;
    ipp_be(o, 0x0200, 2);
    ipp_be(o, (unsigned)op, 2);
    ipp_be(o, id, 4);
    ipp_be(o, IPP_OPERATION, 1);
    ipp_text(o, IPP_CHARSET, "attributes-charset", "utf-8");
    ipp_text(o, IPP_LANGUAGE, "attributes-natural-language", "en");
    ipp_text(o, IPP_URI, "printer-uri", uri);
    if (job) ipp_number(o, IPP_INTEGER, "job-id", job);
    ipp_text(o, IPP_NAME, "requesting-user-name", "pradyos");
}

/* ---- the HTTP around an answer ---- */
struct http { int status; unsigned at, len; };

static int ipp_lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* Does the text at p, which ends at e, start with the small letters of w? */
static int ipp_word(const u8 *p, const u8 *e, const char *w) {
    while (*w)
        if (p == e || ipp_lower(*p++) != *w++) return 0;
    return 1;
}

/* The end of the line at p (its CR LF not included), or 0 if it is not all here. */
static const u8 *http_line(const u8 *p, const u8 *e) {
    for (; e - p >= 2; p++)
        if (p[0] == '\r' && p[1] == '\n') return p;
    return 0;
}

/* Chunks at p, up to e: their bytes go to `to` if it is not 0. 1, 0: not all here, -1. */
static int http_chunks(const u8 *p, const u8 *e, u8 *to, unsigned *len) {
    *len = 0;
    for (;;) {
        const u8 *eol = http_line(p, e);
        if (!eol) return 0;
        unsigned n = 0, digits = 0;
        for (; p < eol && *p != ';' && *p != ' '; p++, digits++) {
            int c = ipp_lower(*p);
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0 || digits == 6) return -1;
            n = n * 16 + (unsigned)d;
        }
        if (!digits) return -1;
        p = eol + 2;
        if (!n) {                                /* more headers may follow, then an empty line */
            while ((eol = http_line(p, e)) && eol != p) p = eol + 2;
            return eol != 0;
        }
        if ((unsigned long)(e - p) < (unsigned long)n + 2) return 0;
        if (p[n] != '\r' || p[n + 1] != '\n') return -1;
        if (to) memmove(to + *len, p, n);
        *len += n;
        p += n + 2;
    }
}

/* n bytes have come; `eof`: no more will. 1: h is filled in, and the body is at
 * h->at (chunks are joined there). 0: not complete. -1: no HTTP answer. */
static int http_answer(u8 *b, unsigned n, int eof, struct http *h) {
    const u8 *p = b, *e = b + n;
    for (;;) {
        const u8 *eol = http_line(p, e);
        if (!eol) return eof ? -1 : 0;
        if (eol - p < 12 || !ipp_word(p, eol, "http/1.") || p[8] != ' ') return -1;
        h->status = 0;
        for (int i = 9; i < 12; i++) {
            if (p[i] < '0' || p[i] > '9') return -1;
            h->status = h->status * 10 + p[i] - '0';
        }
        long len = -1;
        int chunked = 0;
        for (p = eol + 2;; p = eol + 2) {
            eol = http_line(p, e);
            if (!eol) return eof ? -1 : 0;
            if (eol == p) break;
            if (ipp_word(p, eol, "content-length:")) {
                for (p += 15; p < eol && *p == ' '; p++) {}
                if (p == eol) return -1;
                for (len = 0; p < eol && *p != ' '; p++) {
                    if (*p < '0' || *p > '9' || len > 99999999) return -1;
                    len = len * 10 + *p - '0';
                }
            } else if (ipp_word(p, eol, "transfer-encoding:")) {
                for (p += 18; p < eol && *p == ' '; p++) {}
                if (!ipp_word(p, eol, "chunked")) return -1;
                chunked = 1;
            }
        }
        p = eol + 2;
        if (h->status / 100 == 1) continue;      /* "100 Continue": the real one follows */
        h->at = (unsigned)(p - b);
        if (chunked) {
            int r = http_chunks(p, e, 0, &h->len);
            if (r == 1) (void)http_chunks(p, e, b + h->at, &h->len);
            return r == 0 && eof ? -1 : r;
        }
        h->len = n - h->at;
        if (len < 0) return eof;
        if (h->len < (unsigned long)len) return eof ? -1 : 0;
        h->len = (unsigned)len;
        return 1;
    }
}

/* ---- the IPP answer ---- */
struct ipp_in {
    const u8 *p, *end;
    int status, tag;
    const u8 *name, *val;
    unsigned name_len, len;
};

static unsigned ipp_get(const u8 *p, int bytes) {
    unsigned v = 0;
    while (bytes--) v = v << 8 | *p++;
    return v;
}

static int ipp_open(struct ipp_in *in, const u8 *p, unsigned n) {
    memset(in, 0, sizeof *in);
    if (n < 9 || p[0] < 1 || p[0] > 2) return -1;
    in->p = p + 8;
    in->end = p + n;
    in->status = (int)ipp_get(p + 2, 2);
    return 0;
}

/* The next value. 1, 0 at the end, -1 if a length does not fit. */
static int ipp_next(struct ipp_in *in) {
    for (;;) {
        if (in->p == in->end) return -1;
        in->tag = *in->p++;
        if (in->tag == IPP_END) return 0;
        if (in->tag >= 0x10) break;
        in->name = 0;                            /* a new group */
        in->name_len = 0;
    }
    for (int part = 0; part < 2; part++) {
        if (in->end - in->p < 2) return -1;
        unsigned n = ipp_get(in->p, 2);
        in->p += 2;
        if ((unsigned long)(in->end - in->p) < n) return -1;   /* PT10 */
        if (part) {
            in->val = in->p;
            in->len = n;
        } else if (n) {                          /* else: one more of the same name */
            in->name = in->p;
            in->name_len = n;
        }
        in->p += n;
    }
    return 1;
}

/* The library that programs are linked with has no memcmp. */
static int ipp_equal(const u8 *p, const void *q, unsigned n) {
    const u8 *b = q;
    while (n && *p == *b) { p++; b++; n--; }
    return !n;
}

static int ipp_same(const u8 *p, unsigned n, const char *s) {
    unsigned i = 0;
    while (i < n && s[i] && p[i] == (u8)s[i]) i++;
    return i == n && !s[i];
}

static int ipp_is(const struct ipp_in *in, const char *name) { return ipp_same(in->name, in->name_len, name); }
static int ipp_val(const struct ipp_in *in, const char *val) { return ipp_same(in->val, in->len, val); }

/* ---- what the printer can do ---- */
enum { DOC_TEXT, DOC_PWG, DOC_JPEG, DOC_PDF, DOC_NONE };
static const char *const doc_mime[] = { "image/pwg-raster", "image/pwg-raster", "image/jpeg", "application/pdf" };

struct printer {
    int busy;                                    /* it takes no jobs now */
    unsigned docs, gray, rgb, dpi;               /* bit per DOC_; the best dpi we can draw */
    unsigned w, h;                               /* the paper, 1/100 mm */
    char reason[48];
};

static void ipp_reason(char *to, unsigned max, const struct ipp_in *in) {
    unsigned n = in->len < max - 1 ? in->len : max - 1;
    for (unsigned i = 0; i < n; i++)             /* goes to the console: a keyword has no other letters */
        to[i] = in->val[i] > ' ' && in->val[i] < 0x7F ? (char)in->val[i] : '?';
    to[n] = 0;
}

/* One number of a paper's name, like 210 or 8.5: times 10,000. */
static const u8 *paper_number(const u8 *p, const u8 *e, unsigned long *v) {
    unsigned long unit = 0;
    unsigned digits = 0;
    *v = 0;
    for (; p < e && ((*p >= '0' && *p <= '9') || (*p == '.' && !unit)); p++) {
        if (*p == '.') { unit = 1000; continue; }
        if (unit) { *v += (unsigned long)(*p - '0') * unit; unit = unit > 1 ? unit / 10 : 0; if (!unit) return 0; }
        else { *v = *v * 10 + (unsigned long)(*p - '0') * 10000; if (++digits > 5) return 0; }
    }
    return digits ? p : 0;
}

/* "iso_a4_210x297mm" or "na_letter_8.5x11in" (PWG 5101.1). */
static int paper_size(const u8 *p, unsigned n, unsigned *w, unsigned *h) {
    const u8 *e = p + n, *s = e;
    unsigned long a, b;
    while (s > p && s[-1] != '_') s--;
    if (s == p || !(s = paper_number(s, e, &a)) || s == e || *s++ != 'x' ||
        !(s = paper_number(s, e, &b))) return 0;
    if (ipp_same(s, (unsigned)(e - s), "mm")) { *w = (unsigned)(a / 100); *h = (unsigned)(b / 100); }
    else if (ipp_same(s, (unsigned)(e - s), "in")) { *w = (unsigned)(a * 254 / 1000); *h = (unsigned)(b * 254 / 1000); }
    else return 0;
    return *w >= 7000 && *w <= 30480 && *h >= 7000 && *h <= 50000;
}

static int printer_read(struct ipp_in *in, struct printer *pr) {
    int r;
    memset(pr, 0, sizeof *pr);
    while ((r = ipp_next(in)) == 1) {
        if (ipp_is(in, "document-format-supported")) {
            for (int d = DOC_PWG; d <= DOC_PDF; d++)
                if (ipp_val(in, doc_mime[d])) pr->docs |= 1u << d;
        } else if (ipp_is(in, "pwg-raster-document-type-supported")) {
            if (ipp_val(in, "sgray_8")) pr->gray = 1;
            if (ipp_val(in, "srgb_8")) pr->rgb = 1;
        } else if (ipp_is(in, "pwg-raster-document-resolution-supported")) {
            if (in->tag == IPP_RESOLUTION && in->len == 9 && in->val[8] == 3) {
                unsigned x = ipp_get(in->val, 4), y = ipp_get(in->val + 4, 4);
                if (x == y && (x == 300 || x == 600 || x == 1200) && (!pr->dpi || x < pr->dpi)) pr->dpi = x;
            }
        } else if (ipp_is(in, "media-default")) {
            if (!paper_size(in->val, in->len, &pr->w, &pr->h)) pr->w = pr->h = 0;
        } else if (ipp_is(in, "printer-is-accepting-jobs")) {
            pr->busy = in->len != 1 || !in->val[0];
        } else if (ipp_is(in, "printer-state-reasons") && !pr->reason[0]) {
            ipp_reason(pr->reason, sizeof pr->reason, in);
        }
    }
    return r;
}

struct job { unsigned id, state; };              /* states: 3 to 6 not over, 7, 8 failed, 9 done */

static int job_read(struct ipp_in *in, struct job *j) {
    int r;
    j->id = j->state = 0;
    while ((r = ipp_next(in)) == 1) {
        if (in->len != 4) continue;
        if (ipp_is(in, "job-id")) j->id = ipp_get(in->val, 4);
        if (ipp_is(in, "job-state")) j->state = ipp_get(in->val, 4);
    }
    return r;
}

static int doc_kind(const u8 *p, unsigned n) {
    if (n >= 4 && ipp_equal(p, "RaS2", 4)) return DOC_PWG;
    if (n >= 3 && ipp_equal(p, "\xFF\xD8\xFF", 3)) return DOC_JPEG;
    if (n >= 5 && ipp_equal(p, "%PDF-", 5)) return DOC_PDF;
    for (unsigned i = 0; i < n; i++)
        if (!p[i]) return DOC_NONE;
    return DOC_TEXT;
}

/* ---- text as PWG raster (PWG 5102.4) ----
 * All is drawn at 300 dpi and enlarged: a dot becomes scale x scale dots. */
enum { PAGE_COLS = 80, PAGE_ROWS = 160, PAGE_W = 3600, PAGE_MARGIN = 150 };

struct page {
    void (*put)(void *, const void *, unsigned); /* 0: only count */
    void *arg;
    unsigned long bytes;
    unsigned pages, total;                       /* total: written into each page, 0 if not known */
    unsigned w, h, scale, dpi, bpp, cols, rows;
    unsigned pt_w, pt_h;

    unsigned row, col, more;                     /* `more`: bytes of a letter still to come */
    int open, any;
    u8 text[PAGE_ROWS][PAGE_COLS];

    unsigned same, n;                            /* a line not written yet, and how often it comes */
    u8 enc[PAGE_W * 4 + 64], last[PAGE_W * 4 + 64], dots[PAGE_W];
    unsigned last_n;
};

static int page_start(struct page *g, const struct printer *pr) {
    g->bytes = 0;
    g->pages = g->row = g->col = g->more = 0;
    g->open = g->any = 0;
    g->same = g->last_n = 0;
    if (!pr->dpi || (!pr->gray && !pr->rgb) || !pr->w) return -1;
    g->dpi = pr->dpi;
    g->scale = pr->dpi / 300;
    g->bpp = pr->gray ? 1 : 3;
    g->w = pr->w * pr->dpi / 2540;
    g->h = pr->h * pr->dpi / 2540;
    g->pt_w = (pr->w * 72 + 1270) / 2540;
    g->pt_h = (pr->h * 72 + 1270) / 2540;
    if (g->w / g->scale > PAGE_W) return -1;
    g->cols = (g->w / g->scale - 2 * PAGE_MARGIN) / PRINT_W;
    g->rows = (g->h / g->scale - 2 * PAGE_MARGIN) / PRINT_H;
    if (g->cols > PAGE_COLS) g->cols = PAGE_COLS;
    if (g->rows > PAGE_ROWS) g->rows = PAGE_ROWS;
    return 0;
}

static void page_put(struct page *g, const void *p, unsigned n) {
    if (g->put) g->put(g->arg, p, n);
    g->bytes += n;
}

static void page_flush(struct page *g) {
    while (g->same) {
        unsigned k = g->same > 256 ? 256 : g->same;
        u8 c = (u8)(k - 1);
        page_put(g, &c, 1);
        page_put(g, g->last, g->last_n);
        g->same -= k;
    }
}

/* The line in dots[], `times` times: runs of equal dots, at most 128 each. */
static void page_line(struct page *g, unsigned times) {
    unsigned n = 0, wide = g->w / g->scale, x = 0;
    while (x < wide) {
        unsigned from = x;
        u8 dot = g->dots[x], color = dot ? 0x00 : 0xFF;
        while (x < wide && g->dots[x] == dot) x++;
        unsigned run = (x - from) * g->scale;
        if (x == wide) run += g->w - wide * g->scale;    /* the right edge is white */
        while (run) {
            unsigned k = run > 128 ? 128 : run;
            g->enc[n++] = (u8)(k - 1);           /* PT2: k */
            for (unsigned b = 0; b < g->bpp; b++) g->enc[n++] = color;
            run -= k;
        }
    }
    if (n != g->last_n || !ipp_equal(g->enc, g->last, n)) {
        page_flush(g);
        memcpy(g->last, g->enc, n);
        g->last_n = n;
    }
    g->same += times;
}

static void page_header(struct page *g) {
    u8 h[1796];
    const struct { unsigned at, v; } f[] = {
        { 276, g->dpi }, { 280, g->dpi }, { 340, 1 }, { 352, g->pt_w }, { 356, g->pt_h },
        { 372, g->w }, { 376, g->h }, { 384, 8 }, { 388, 8 * g->bpp }, { 392, g->w * g->bpp },
        { 400, g->bpp == 1 ? 18 : 19 }, { 420, g->bpp }, { 452, g->total }, { 456, 1 }, { 460, 1 },
        { 472, g->w }, { 476, g->h },            /* the picture fills the page */
    };
    memset(h, 0, sizeof h);
    memcpy(h, "PwgRaster", 9);
    for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++)
        for (int b = 0; b < 4; b++) h[f[i].at + (unsigned)b] = (u8)(f[i].v >> (24 - 8 * b));
    page_put(g, h, sizeof h);
}

static void page_draw(struct page *g) {
    if (!g->pages++) page_put(g, "RaS2", 4);
    page_header(g);
    memset(g->dots, 0, sizeof g->dots);
    page_line(g, PAGE_MARGIN * g->scale);
    for (unsigned r = 0; r < g->rows; r++) {
        unsigned at[PAGE_COLS], bits[PAGE_COLS], used = 0;
        for (unsigned c = 0; c < g->cols; c++) {
            at[c] = print_font[g->text[r][c]].first;
            bits[c] = 0;
            if (g->text[r][c]) used = c + 1;
        }
        for (unsigned y = 0; y < PRINT_H; y++) {
            for (unsigned c = 0; c < used; c++) {
                if (print_font[g->text[r][c]].fresh >> y & 1) bits[c] = print_rows[at[c]++];
                for (unsigned x = 0; x < PRINT_W; x++)
                    g->dots[PAGE_MARGIN + c * PRINT_W + x] = (u8)(bits[c] >> x & 1);
            }
            page_line(g, g->scale);
        }
        memset(g->dots, 0, sizeof g->dots);
    }
    page_line(g, g->h - (PAGE_MARGIN + g->rows * PRINT_H) * g->scale);
    page_flush(g);
    g->last_n = 0;
}

static void page_end(struct page *g) {
    if (g->open) page_draw(g);
    g->open = 0;
}

/* The page and the line are there for the next letter. */
static void page_room(struct page *g) {
    if (g->open && g->row == g->rows) page_end(g);
    if (g->open) return;
    memset(g->text, 0, sizeof g->text);
    g->row = g->col = 0;
    g->open = g->any = 1;
}

static void page_letter(struct page *g, u8 letter) {
    page_room(g);
    if (g->col == g->cols) {
        g->row++;
        g->col = 0;
        page_room(g);
    }
    g->text[g->row][g->col++] = letter;
}

static void page_byte(struct page *g, u8 c) {
    if (c >= 0x80 && c < 0xC0 && g->more) { g->more--; return; }
    g->more = 0;
    if (c == '\n') {
        page_room(g);
        g->row++;
        g->col = 0;
    } else if (c == '\f') {
        if (!g->open) page_room(g);              /* not after a full page: that one ends here */
        page_end(g);
    } else if (c == '\t') {
        page_room(g);
        g->col = (g->col / 8 + 1) * 8;           /* PT1: g->col + 8 */
        if (g->col > g->cols) g->col = g->cols;
    } else if (c >= 0x80) {
        g->more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        page_letter(g, PRINT_BOX);
    } else if (c >= ' ' && c < 0x7F) {
        page_letter(g, (u8)(c - ' '));
    }
}

static void page_finish(struct page *g) {
    if (!g->any) page_room(g);                   /* an empty file is an empty page */
    page_end(g);
}
