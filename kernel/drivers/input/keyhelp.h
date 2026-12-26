/* kernel/drivers/input/keyhelp.h -- sticky, slow, bounce and mouse keys (DDR-1245
 * section 5). SYS_INPUT_HELP's ops and structure, for the kernel and programs. */
#pragma once
#include <stdint.h>

#define INPUT_HELP_GET  0       /* (struct input_help *, size) */
#define INPUT_HELP_SET  1       /* the same */
#define INPUT_HELP_KEY  2       /* (key_ev code, down): a key from the screen */

struct input_help {
    uint8_t  sticky, mouse;     /* 0 or 1 */
    uint16_t slow_ms;           /* 0, or 100 to 2000 */
    uint16_t bounce_ms;         /* 0, or 50 to 1000 */
    uint8_t  waiting, staying;  /* KMOD_*, only read */
};
_Static_assert(sizeof(struct input_help) == 8, "input_help is part of the ABI");

/* The kernel's. The boot CPU only, with interrupts off, like the decoder. */
void keyhelp_edge(uint8_t key, int down);       /* a key of a keyboard, see ps2kbd_key */
void keyhelp_tick(void);
void keyhelp_forget(void);                      /* over a suspend */

/* Any CPU. */
void keyhelp_get(struct input_help *h);
int  keyhelp_set(const struct input_help *h);
int  keyhelp_type(unsigned code, int down);
