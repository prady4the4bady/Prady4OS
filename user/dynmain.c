/* user/dynmain.c — DDR-1189 Amendment 5 (C1.6 P3b), arms D and E.
 *
 * A dynamically linked musl program: PT_INTERP /lib/ld-musl-x86_64.so.1 (the
 * kernel maps it, P3a), DT_NEEDED libtest.so and libc.so. Every symbol below
 * is bound by musl's ld.so, and printf runs from libc.so. Compiled -fPIC so
 * lib_var is read through the GOT, not a copy relocation. dyntest (the
 * driver) checks that it exits 0; the gate greps the two lines.
 * QEMU only, not verified on real hardware. */
#include <stdio.h>
#include <errno.h>
#include <glob.h>
#include <iconv.h>
#include <limits.h>
#include <string.h>

extern int lib_var;
extern int lib_answer(void);
extern int (*lib_fp)(void);

/* DDR-1273: holes of musl 1.2.5 that are known by name. */
static void known_holes(void) {
    char in[4], out[16], *i, *o, b[64];
    size_t il, ol, r;
    int moved = 0, right, n;
    iconv_t d = iconv_open("UTF-8", "EUC-KR");

    for (int x = 0x81; x < 0xff; x++)
        for (int y = 0x41; y < 0xff; y++) {
            in[0] = (char)x; in[1] = (char)y; i = in; o = out; il = 2; ol = sizeof out;
            (void)iconv(d, &i, &il, &o, &ol);
            moved += o < out || o > out + 4;
            (void)iconv(d, 0, 0, 0, 0);
        }
    in[0] = (char)0xb0; in[1] = (char)0xa1; i = in; o = out; il = 2; ol = sizeof out;   /* U+AC00 */
    r = iconv(d, &i, &il, &o, &ol);
    right = r == 0 && o == out + 3 && !memcmp(out, "\xea\xb0\x80", 3);
    printf("PRADYOS_DYN_V1 ok=%d moved=%d right=%d\n", !moved && right, moved, right);

    errno = 0;
    n = snprintf(b, sizeof b, "%*s", INT_MIN, "x");
    right = n == -1 && errno == EOVERFLOW && snprintf(b, sizeof b, "%*s", -3, "x") == 3;
    printf("PRADYOS_DYN_V2 ok=%d r=%d\n", right, n);

    errno = ENOENT;
    n = snprintf(b, sizeof b, "%.*1$m", 5);
    printf("PRADYOS_DYN_V3 ok=%d r=%d\n", n == 5, n);

    d = iconv_open("UTF-8", "GB18030");
    memcpy(in, "\x84\x30\x81\x30", 4);
    i = in; o = out; il = 4; ol = sizeof out;                                            /* U+F8FF */
    r = iconv(d, &i, &il, &o, &ol);
    right = r == 0 && o == out + 3 && !memcmp(out, "\xef\xa3\xbf", 3);
    printf("PRADYOS_DYN_V4 ok=%d\n", right);
    fflush(stdout);

    glob_t g = { .gl_offs = (size_t)-1 / 8 + 1 };
    n = glob("/none", GLOB_DOOFFS | GLOB_NOCHECK, 0, &g);
    printf("PRADYOS_DYN_V5 ok=%d r=%d\n", n == GLOB_NOSPACE, n);
}

int main(void) {
    printf("PRADYOS_DYN_D answer=%d libc=1\n", lib_answer());
    printf("PRADYOS_DYN_E var=%d fp=%d\n", lib_var, lib_fp());
    known_holes();
    return 0;
}
