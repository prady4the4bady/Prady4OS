/* tools/ci/ipptest.c - host test of user/ipp.h (DDR-1247 P12).
 *   ipptest                                  answers: good, cut short, damaged
 *   ipptest raster <w> <h> <dpi> gray|rgb    text on stdin, PWG raster on stdout */
#include <stdio.h>
#include <stdlib.h>

#include "../../user/ipp.h"

#define CHECK(c) do { if (!(c)) { printf("P12 line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static struct page pg, pg2;

static void out(void *arg, const void *p, unsigned n) { fwrite(p, 1, n, arg); }

/* A printer's answer, by the functions that write requests: the form is the same. */
static unsigned answer(u8 *b, int chunked) {
    static struct ipp_out o;
    static const u8 res[] = { 0, 0, 2, 88, 0, 0, 2, 88, 3 };
    o.n = 0;
    ipp_be(&o, 0x0200, 2); ipp_be(&o, 0, 2); ipp_be(&o, 7, 4);
    ipp_be(&o, IPP_OPERATION, 1);
    ipp_text(&o, IPP_CHARSET, "attributes-charset", "utf-8");
    ipp_be(&o, 4, 1);
    ipp_text(&o, IPP_MIME, "document-format-supported", "application/octet-stream");
    ipp_text(&o, IPP_MIME, 0, "image/pwg-raster");
    ipp_text(&o, IPP_MIME, 0, "image/jpeg");
    ipp_text(&o, IPP_KEYWORD, "pwg-raster-document-type-supported", "srgb_8");
    ipp_be(&o, IPP_RESOLUTION, 1); ipp_be(&o, 40, 2);
    ipp_put(&o, "pwg-raster-document-resolution-supported", 40);
    ipp_be(&o, 9, 2); ipp_put(&o, res, 9);
    ipp_text(&o, IPP_KEYWORD, "media-default", "na_letter_8.5x11in");
    ipp_number(&o, IPP_BOOLEAN, "printer-is-accepting-jobs", 1);
    ipp_text(&o, IPP_KEYWORD, "printer-state-reasons", "media-low");
    ipp_text(&o, IPP_KEYWORD, 0, "door-open");
    ipp_number(&o, IPP_INTEGER, "job-id", 42);
    ipp_number(&o, IPP_ENUM, "job-state", 9);
    ipp_be(&o, IPP_END, 1);
    unsigned n = (unsigned)sprintf((char *)b, "HTTP/1.1 200 OK\r\ncontent-LENGTH: %u\r\n\r\n", o.n);
    if (!chunked) {
        memcpy(b + n, o.b, o.n);
        return n + o.n;
    }
    n = (unsigned)sprintf((char *)b, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n"
                                   "Transfer-Encoding: chunked\r\nServer: x\r\n\r\n");
    for (unsigned at = 0, k = 1; at < o.n; at += k, k = k * 3 + 1) {
        if (k > o.n - at) k = o.n - at;
        n += (unsigned)sprintf((char *)b + n, "%x;ext=1\r\n", k);
        memcpy(b + n, o.b + at, k);
        n += k;
        n += (unsigned)sprintf((char *)b + n, "\r\n");
    }
    return n + (unsigned)sprintf((char *)b + n, "0\r\nTrailer: y\r\n\r\n");
}

/* Reads n bytes as the service does, from a block of exactly that size. */
static int read_all(const u8 *b, unsigned n, int eof, struct printer *pr, struct job *j) {
    u8 *c = malloc(n ? n : 1);
    struct http h;
    struct ipp_in in;
    memcpy(c, b, n);
    int r = http_answer(c, n, eof, &h);
    if (r == 1) {
        r = h.status != 200 || ipp_open(&in, c + h.at, h.len) < 0 || printer_read(&in, pr) < 0 ? -1 : 1;
        if (r == 1) r = ipp_open(&in, c + h.at, h.len) < 0 || job_read(&in, j) < 0 ? -1 : 1;
    }
    free(c);
    return r;
}

static int answers(void) {
    static u8 b[8192], d[8192];
    for (int chunked = 0; chunked < 2; chunked++) {
        struct printer pr;
        struct job j;
        unsigned n = answer(b, chunked);
        CHECK(read_all(b, n, 0, &pr, &j) == 1);
        CHECK(pr.docs == (1u << DOC_PWG | 1u << DOC_JPEG) && !pr.gray && pr.rgb && pr.dpi == 600);
        CHECK(pr.w == 21590 && pr.h == 27940 && !pr.busy && !strcmp(pr.reason, "media-low"));
        CHECK(j.id == 42 && j.state == 9);
        for (unsigned k = 0; k < n; k++) {       /* PT9 and PT10 are seen here */
            CHECK(read_all(b, k, 0, &pr, &j) == 0);
            CHECK(read_all(b, k, 1, &pr, &j) == -1);
        }
        srand(1247);
        for (int i = 0; i < 100000; i++) {
            memcpy(d, b, n);
            unsigned k = i % 4 ? n : (unsigned)rand() % n;
            for (int e = rand() % 5; e >= 0; e--) d[(unsigned)rand() % n] = (u8)rand();
            (void)read_all(d, k, i & 1, &pr, &j);
        }
        const u8 *body = (u8 *)strstr((char *)b, "\r\n\r\n") + 4;
        if (!chunked)                            /* the IPP part alone, cut anywhere */
            for (unsigned k = 0, all = (unsigned)(b + n - body); k < all; k++) {
                u8 *c = malloc(k ? k : 1);
                struct ipp_in in;
                memcpy(c, body, k);
                CHECK(ipp_open(&in, c, k) < 0 || printer_read(&in, &pr) < 0);
                free(c);
            }
    }
    static const char *const no[] = { "HTTP/1.1 20x OK\r\n\r\n", "SMTP hello, world\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nabc\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n" };
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) {
        struct http h;
        memcpy(b, no[i], strlen(no[i]));
        CHECK(http_answer(b, (unsigned)strlen(no[i]), 0, &h) == -1);
    }
    return 0;
}

static int papers(void) {
    static const struct { const char *name; unsigned w, h; } p[] = {
        { "iso_a4_210x297mm", 21000, 29700 }, { "na_letter_8.5x11in", 21590, 27940 },
        { "iso_a5_148x210mm", 14800, 21000 }, { "na_foolscap_8.5x13in", 21590, 33020 },
        { "custom_max_304.8x500mm", 30480, 50000 }, { "na_index-3x5_3x5in", 7620, 12700 },
        { "a4", 0, 0 }, { "iso_a4_210x297", 0, 0 }, { "iso_a4_210mm", 0, 0 }, { "iso_a4_x297mm", 0, 0 },
        { "iso_a4_210x297cm", 0, 0 }, { "iso_a0_841x1189mm", 0, 0 }, { "x_1x1mm", 0, 0 }, { "", 0, 0 },
        { "x_999999999999999x297mm", 0, 0 }, { "x_1.23456789x297mm", 0, 0 }, { "x_", 0, 0 } };
    for (unsigned i = 0; i < sizeof p / sizeof p[0]; i++) {
        unsigned w = 0, h = 0, n = (unsigned)strlen(p[i].name);
        u8 *c = malloc(n ? n : 1);
        memcpy(c, p[i].name, n);
        int r = paper_size(c, n, &w, &h);
        free(c);
        if (r != !!p[i].w || (r && (w != p[i].w || h != p[i].h))) {
            printf("P12 paper %s: %d %u x %u\n", p[i].name, r, w, h);
            return 1;
        }
    }
    CHECK(doc_kind((const u8 *)"", 0) == DOC_TEXT && doc_kind((const u8 *)"%PDF", 4) == DOC_TEXT);
    CHECK(doc_kind((const u8 *)"%PDF-1", 6) == DOC_PDF && doc_kind((const u8 *)"RaS2\0", 5) == DOC_PWG);
    CHECK(doc_kind((const u8 *)"\xFF\xD8\xFF\xE0\0", 5) == DOC_JPEG && doc_kind((const u8 *)"a\0b", 3) == DOC_NONE);
    return 0;
}

/* Any bytes on any paper: no page is written outside of, and both passes agree. */
static int pages(void) {
    static const unsigned size[][2] = { { 7000, 7000 }, { 30480, 50000 }, { 21000, 29700 }, { 10160, 15240 } };
    for (unsigned i = 0; i < 24; i++) {
        struct printer pr = { .dpi = 300u << i / 4 % 3, .gray = i / 12, .rgb = 1,
                              .w = size[i % 4][0], .h = size[i % 4][1] };
        CHECK(page_start(&pg, &pr) == 0 && page_start(&pg2, &pr) == 0);
        srand(i);
        for (int k = 0; k < 700; k++) page_byte(&pg, (u8)(rand() % 9 ? rand() % 256 : "\n\t\n\n\t\n\f\n"[rand() % 8]));
        page_finish(&pg);
        srand(i);
        for (int k = 0; k < 700; k++) page_byte(&pg2, (u8)(rand() % 9 ? rand() % 256 : "\n\t\n\n\t\n\f\n"[rand() % 8]));
        page_finish(&pg2);
        CHECK(pg.pages && pg.pages == pg2.pages && pg.bytes == pg2.bytes);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 6) {
        struct printer pr = { .w = (unsigned)atoi(argv[2]), .h = (unsigned)atoi(argv[3]),
                              .dpi = (unsigned)atoi(argv[4]), .gray = argv[5][0] == 'g', .rgb = 1 };
        if (page_start(&pg, &pr) < 0) return 1;
        pg.put = out;
        pg.arg = stdout;
        pg.total = 0;
        for (int c; (c = getchar()) != EOF;) page_byte(&pg, (u8)c);
        page_finish(&pg);
        return 0;
    }
    if (answers() || papers() || pages()) return 1;
    puts("P12 the answers and the pages: ok");
    return 0;
}
