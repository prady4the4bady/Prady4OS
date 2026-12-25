/* tools/ci/hda_codec_test.c -- DDR-1241 §5.7: run hda_codec.c against made-up
 * codecs on the host, with the address and undefined-behaviour checkers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hda_codec.h"

struct node {
    uint32_t cap, pincap, cfg, in_amp, out_amp;
    unsigned nconn, wide;
    uint16_t conn[8];
    /* what the driver set */
    int sel, out, in[16], pin, eapd, power, stream, fmt;
};
static struct node N[256];
static unsigned first, count, asked, fail_at;

static void clear(unsigned f, unsigned n) {
    memset(N, 0, sizeof N);
    first = f; count = n; asked = fail_at = 0;
    for (unsigned i = 0; i < 256; i++) {
        N[i].sel = N[i].out = N[i].pin = N[i].eapd = N[i].power = N[i].stream = N[i].fmt = -1;
        for (unsigned k = 0; k < 16; k++)
            N[i].in[k] = -1;
    }
}

static int verb(void *ctx, uint8_t nid, uint32_t v, uint32_t *r) {
    struct node *n = &N[nid];
    unsigned id = v >> 8, p = v & 0xFF;
    (void)ctx;
    *r = 0;
    if (++asked == fail_at)
        return -1;
    if (v >> 20)
        exit((printf("FAIL: verb %x has more than 20 bits\n", v), 1));
    if (id == 0xF00) {
        if (nid == 0 && p == 4) *r = 1u << 16 | 1;
        else if (nid == 1 && p == 5) *r = 1;
        else if (nid == 1 && p == 4) *r = first << 16 | count;
        else if (p == 0x09) *r = n->cap;
        else if (p == 0x0C) *r = n->pincap;
        else if (p == 0x0D) *r = n->in_amp;
        else if (p == 0x0E) *r = n->nconn | (n->wide ? 0x80 : 0);
        else if (p == 0x12) *r = n->out_amp;
    } else if (id == 0xF02) {
        unsigned per = n->wide ? 2 : 4, bits = n->wide ? 16 : 8;
        for (unsigned k = 0; k < per && p + k < 8; k++)
            *r |= (uint32_t)n->conn[p + k] << (k * bits);
    } else if (id == 0xF1C) *r = n->cfg;
    else if (id == 0x701) n->sel = (int)p;
    else if (id == 0x705) n->power = (int)p;
    else if (id == 0x706) n->stream = (int)p;
    else if (id == 0x707) n->pin = (int)p;
    else if (id == 0x70C) n->eapd = (int)p;
    else if (v >> 16 == 2) n->fmt = (int)(v & 0xFFFF);
    else if (v >> 16 == 3) {
        if (v & 0x8000) n->out = (int)(v & 0xFF);
        if (v & 0x4000) n->in[(v >> 8) & 0xF] = (int)(v & 0xFF);
    }
    return 0;
}

#define DAC 0x00000001u
#define MIX 0x00200101u
#define SEL 0x00300101u
#define PIN 0x00400101u
#define OUTPIN (1u << 4)
#define SPEAKER 0x90100000u
#define PHONES  0x01200000u

static int bad;
static void check(const char *what, int ok) {
    if (!ok) { printf("FAIL: %s\n", what); bad = 1; }
}
static int run(void) { return hda_codec_setup(verb, 0, 1, 0x11); }

int main(void) {
    /* QEMU's: a converter with an amplifier, and a pin */
    clear(2, 2);
    N[2].cap = DAC | 4 | 8; N[2].out_amp = 0x80034A4A;
    N[3].cap = PIN; N[3].pincap = OUTPIN; N[3].nconn = 1; N[3].conn[0] = 2;
    check("qemu", run() == 1 && N[2].stream == 0x10 && N[2].fmt == 0x11 &&
                  N[2].out == 0x4A && N[3].pin == 0x40 && N[3].sel == -1 && N[1].power == 0);

    /* pin 9 -> selector 8 (its second input) -> mixer 7 (its third) -> converter 4;
     * pin 10, headphones -> converter 5, with an external amplifier. */
    clear(4, 7);
    N[1].in_amp = 0x17; N[1].out_amp = 0x2A;
    N[4].cap = DAC | 4 | 1u << 10; N[5].cap = DAC;
    N[6].cap = 0x00100001u;                                     /* an input converter */
    N[7].cap = MIX | 2; N[7].nconn = 3; N[7].conn[0] = 6; N[7].conn[1] = 9; N[7].conn[2] = 4;
    N[8].cap = SEL | 2; N[8].nconn = 2; N[8].conn[0] = 6; N[8].conn[1] = 7;
    N[9].cap = PIN | 4; N[9].pincap = OUTPIN; N[9].cfg = SPEAKER;
    N[9].nconn = 1; N[9].conn[0] = 8;
    N[10].cap = PIN; N[10].pincap = OUTPIN | 1u << 16; N[10].cfg = PHONES;
    N[10].nconn = 2; N[10].conn[0] = 6; N[10].conn[1] = 5;
    check("path", run() == 2 && N[4].stream == 0x10 && N[4].power == 0 && N[4].out == 0x2A &&
                  N[7].in[2] == 0x17 && N[7].sel == -1 && N[8].sel == 1 && N[8].in[1] == 0x17 &&
                  N[9].out == 0x2A && N[9].pin == 0x40 && N[9].eapd == -1);
    check("phones", N[5].stream == 0x10 && N[10].sel == 1 && N[10].pin == 0xC0 && N[10].eapd == 2);

    /* wide lists and a range: 2, then 3..5 */
    clear(2, 5);
    N[5].cap = DAC;
    N[6].cap = PIN; N[6].pincap = OUTPIN; N[6].wide = 1; N[6].nconn = 2;
    N[6].conn[0] = 2; N[6].conn[1] = 0x8005;
    N[2].cap = N[3].cap = N[4].cap = 0x00100001u;
    check("range", run() == 1 && N[6].sel == 3 && N[5].stream == 0x10);

    /* pins that must stay off: not connected, digital, an input, a microphone jack */
    clear(2, 5);
    N[2].cap = DAC;
    for (unsigned k = 3; k < 7; k++) {
        N[k].cap = PIN; N[k].pincap = OUTPIN; N[k].nconn = 1; N[k].conn[0] = 2;
    }
    N[3].cfg = 0x40000000u;
    N[4].cap |= 1u << 9;
    N[5].pincap = 1u << 5;
    N[6].cfg = 0x00A00000u;
    check("off", run() == 0 && N[2].stream == -1 && N[3].pin == -1 && N[4].pin == -1 &&
                 N[5].pin == -1 && N[6].pin == -1);

    /* two mixers that feed each other, and nothing else */
    clear(2, 3);
    N[2].cap = N[3].cap = MIX; N[2].nconn = N[3].nconn = 1; N[2].conn[0] = 3; N[3].conn[0] = 2;
    N[4].cap = PIN; N[4].pincap = OUTPIN; N[4].nconn = 1; N[4].conn[0] = 2;
    check("loop", run() == 0);

    /* inputs outside the function group */
    clear(2, 2);
    N[2].cap = DAC;
    N[3].cap = PIN; N[3].pincap = OUTPIN; N[3].nconn = 3;
    N[3].conn[0] = 0x7F; N[3].conn[1] = 1; N[3].conn[2] = 2;
    check("outside", run() == 1 && N[3].sel == 2);

    /* a verb without an answer, at each place */
    for (unsigned k = 1; k < 30; k++) {
        clear(2, 2);
        N[2].cap = DAC | 4;
        N[3].cap = PIN; N[3].pincap = OUTPIN; N[3].nconn = 1; N[3].conn[0] = 2;
        fail_at = k;
        int r = run();
        check("no answer", r == 0 || (r == 1 && asked < k));
    }

    /* random codecs: it ends, stays inside its tables and asks a bounded number */
    srand(1);
    for (unsigned t = 0; t < 20000; t++) {
        clear((unsigned)rand() % 256, (unsigned)rand() % 256);
        for (unsigned k = 2; k < 256; k++) {
            N[k].cap = (uint32_t)rand() % 5 << 20 | ((uint32_t)rand() & 0x7FF);
            N[k].pincap = (uint32_t)rand(); N[k].cfg = (uint32_t)rand() << 1;
            N[k].in_amp = (uint32_t)rand(); N[k].out_amp = (uint32_t)rand();
            N[k].nconn = (unsigned)rand() % 128; N[k].wide = (unsigned)rand() % 2;
            for (unsigned c = 0; c < 8; c++)
                N[k].conn[c] = (uint16_t)rand();
        }
        run();
        check("bounded", asked < 6000);
    }
    puts(bad ? "[hda_codec] FAIL" : "[hda_codec] PASS");
    return bad;
}
