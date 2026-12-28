/* user/textwin.h -- lines of text in a window (DDR-1027; out of term.c with DDR-1256 P8, for the
 * terminal and for the daemon's control window). One window per program.
 */
#ifndef PRADYOS_TEXTWIN_H
#define PRADYOS_TEXTWIN_H
#include "inter_font.h"

/* A fixed 9 px cell rather than Inter's proportional advance. Inter is not a
 * monospace face, so honouring adv would give a terminal whose columns do not
 * line up between rows -- and a shell's output is column-aligned by assumption
 * (`ls`, `ps`). The glyph is still drawn with its own xoff inside the cell. */
#define CELL_W   9
#define CELL_H  18
#define COLS    52
#define ROWS    16
#define TW_W  (COLS * CELL_W)          /* 468 */
#define TW_H  (ROWS * CELL_H)          /* 288 */

/* Terminal palette: near-black ground, warm off-white text. */
#define BG_B 0x18
#define BG_G 0x14
#define BG_R 0x12
#define FG_B 0xE0
#define FG_G 0xE8
#define FG_R 0xEC

static unsigned char *g_va;              /* surface BGRA buffer */
static char g_grid[ROWS][COLS];
static int  g_cx, g_cy;

static void px(int x, int y, unsigned a) {
    if (x < 0 || y < 0 || x >= TW_W || y >= TW_H)
        return;
    unsigned char *p = g_va + ((unsigned)y * TW_W + (unsigned)x) * 4u;
    /* Integer alpha blend against the terminal ground. No float: this runs per
     * glyph pixel on every redraw, and the compositor's float blend_px writes
     * the global framebuffer, not a surface, so it is not reusable here. */
    p[0] = (unsigned char)((FG_B * a + BG_B * (255u - a)) / 255u);
    p[1] = (unsigned char)((FG_G * a + BG_G * (255u - a)) / 255u);
    p[2] = (unsigned char)((FG_R * a + BG_R * (255u - a)) / 255u);
    p[3] = 0xFF;
}

static void draw_cell(char ch, int col, int row) {
    unsigned c = (unsigned char)ch;
    if (c < INTER_FIRST || c > INTER_LAST)
        return;
    const struct inter_glyph *gl = &inter_glyphs[c - INTER_FIRST];
    int ox = col * CELL_W;
    int oy = row * CELL_H;
    for (int gy = 0; gy < gl->h; gy++)
        for (int gx = 0; gx < gl->w; gx++) {
            unsigned char a = inter_pixels[gl->off + gy * gl->w + gx];
            if (a)
                px(ox + gl->xoff + gx, oy + INTER_ASCENT + gl->yoff + gy, a);
        }
}

static void tw_redraw(void) {
    for (unsigned i = 0; i < (unsigned)TW_W * TW_H; i++) {
        g_va[i * 4 + 0] = BG_B;
        g_va[i * 4 + 1] = BG_G;
        g_va[i * 4 + 2] = BG_R;
        g_va[i * 4 + 3] = 0xFF;
    }
    for (int r = 0; r < ROWS; r++)
        for (int c = 0; c < COLS; c++)
            if (g_grid[r][c])
                draw_cell(g_grid[r][c], c, r);
}

static void scroll_up(void) {
    for (int r = 0; r + 1 < ROWS; r++)
        for (int c = 0; c < COLS; c++)
            g_grid[r][c] = g_grid[r + 1][c];
    for (int c = 0; c < COLS; c++)
        g_grid[ROWS - 1][c] = 0;
}

static void newline(void) {
    g_cx = 0;
    if (++g_cy >= ROWS) { g_cy = ROWS - 1; scroll_up(); }
}

/* No ANSI, no cursor addressing (DDR-1027 §5). PRISM emits plain lines; a VT
 * parser is separate work this deliberately does not start. */
static void tw_put(char ch) {
    if (ch == '\n') { newline(); return; }
    if (ch == '\r') { g_cx = 0; return; }
    if (ch == '\b') { if (g_cx > 0) g_grid[g_cy][--g_cx] = 0; return; }
    if (ch == '\t') { g_cx = (g_cx + 8) & ~7; if (g_cx >= COLS) newline(); return; }
    if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7E)
        return;
    if (g_cx >= COLS) newline();
    g_grid[g_cy][g_cx++] = ch;
}

/* Draw into the mapped surface `va` from now on. */
static void tw_open(unsigned char *va) {
    g_va = va;
    tw_redraw();
}
#endif
