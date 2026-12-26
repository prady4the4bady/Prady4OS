/* kernel/drivers/usb/usb_kbd.c — a USB boot keyboard's reports as set-1 codes. */
#include "usb_kbd.h"
#include "../input/ps2kbd.h"

/* DDR-1167 §3: HID boot-protocol usage -> set-1 make code. 0 = unmapped.
 * Bit 0x100 marks an E0-prefixed (extended) key. */
static const uint16_t g_usage_sc[0x64] = {
    [4]=0x1E,[5]=0x30,[6]=0x2E,[7]=0x20,[8]=0x12,[9]=0x21,[10]=0x22,[11]=0x23,
    [12]=0x17,[13]=0x24,[14]=0x25,[15]=0x26,[16]=0x32,[17]=0x31,[18]=0x18,
    [19]=0x19,[20]=0x10,[21]=0x13,[22]=0x1F,[23]=0x14,[24]=0x16,[25]=0x2F,
    [26]=0x11,[27]=0x2D,[28]=0x15,[29]=0x2C,
    [30]=0x02,[31]=0x03,[32]=0x04,[33]=0x05,[34]=0x06,[35]=0x07,[36]=0x08,
    [37]=0x09,[38]=0x0A,[39]=0x0B,
    [40]=0x1C,[41]=0x01,[42]=0x0E,[43]=0x0F,[44]=0x39,[45]=0x0C,[46]=0x0D,
    [47]=0x1A,[48]=0x1B,[49]=0x2B,[51]=0x27,[52]=0x28,[53]=0x29,[54]=0x33,
    [55]=0x34,[56]=0x35,[57]=0x3A,
    [58]=0x3B,[59]=0x3C,[60]=0x3D,[61]=0x3E,[62]=0x3F,[63]=0x40,[64]=0x41,
    [65]=0x42,[66]=0x43,[67]=0x44,[68]=0x57,[69]=0x58,
    [73]=0x152,[74]=0x147,[75]=0x149,[76]=0x153,[77]=0x14F,[78]=0x151,
    [79]=0x14D,[80]=0x14B,[81]=0x150,[82]=0x148,
    /* the keypad (DDR-1245): / * - + Enter 1 to 9 0 . */
    [84]=0x135,[85]=0x37,[86]=0x4A,[87]=0x4E,[88]=0x11C,[89]=0x4F,[90]=0x50,
    [91]=0x51,[92]=0x4B,[93]=0x4C,[94]=0x4D,[95]=0x47,[96]=0x48,[97]=0x49,
    [98]=0x52,[99]=0x53,
};
static const uint16_t g_mod_sc[8] = {
    0x1D, 0x2A, 0x38, 0x15B, 0x11D, 0x36, 0x138, 0x15C,
};

static void emit(uint16_t code, int brk) {
    if (!code) return;
    if (code & 0x100) ps2kbd_feed(0xE0);
    ps2kbd_feed((uint8_t)((code & 0xFF) | (brk ? 0x80 : 0)));
}

static int has(const uint8_t *r, uint8_t u) {
    for (int i = 2; i < 8; i++) if (r[i] == u) return 1;
    return 0;
}

unsigned usb_kbd_report(struct usb_kbd *k, const uint8_t *r) {
    const uint8_t n = sizeof g_usage_sc / sizeof g_usage_sc[0];
    unsigned gone = 0;
    for (int i = 2; i < 8; i++)
        if (r[i] == 1) return 0;            /* ErrorRollOver: no key state */
    uint8_t dm = r[0] ^ k->prev[0];
    for (int b = 0; b < 8; b++) {
        if (!(dm & (1u << b))) continue;
        int brk = !(r[0] & (1u << b));
        emit(g_mod_sc[b], brk);
        gone += (unsigned)brk;
    }
    for (int i = 2; i < 8; i++) {
        uint8_t u = k->prev[i];
        if (u && u < n && !has(r, u)) {
            emit(g_usage_sc[u], 1);
            gone++;
        }
    }
    for (int i = 2; i < 8; i++) {
        uint8_t u = r[i];
        if (u && u < n && !has(k->prev, u))
            emit(g_usage_sc[u], 0);
    }
    for (int i = 0; i < 8; i++) k->prev[i] = r[i];
    return gone;
}

unsigned usb_kbd_release(struct usb_kbd *k) {
    static const uint8_t none[8];
    return usb_kbd_report(k, none);
}
