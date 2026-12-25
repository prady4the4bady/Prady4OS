/* DDR-1235 P4: the part of the hub driver that is only arithmetic. The kernel and
 * the host test (tools/ci/usb_hub_test.c) compile the same file. The rules are W1,
 * W2, W4 and W5 in section 13. */
#ifndef USB_HUB_H
#define USB_HUB_H
#include <stdint.h>

#define USB_HUB_PORTS 15u            /* what one digit of a route can name */
#define USB_HUB_DEPTH 5u             /* hubs between a device and its root port */
#define USB_HUB_DESC  71u            /* bytes: the descriptor of a hub with 255 ports */
#define USB_BAD_HUB   27             /* a reason, after usb_desc.h's 1 to 10 */

/* GET_STATUS for a port, USB 2.0 tables 11-21 and 11-22. The upper half says what
 * has changed. */
#define HUB_CONNECTED (1u << 0)
#define HUB_ENABLED   (1u << 1)
#define HUB_LOW       (1u << 9)
#define HUB_HIGH      (1u << 10)
#define HUB_WAS_RESET (1u << 20)

struct usb_hub {
    uint8_t  ports;                  /* 0: not a hub */
    uint8_t  think;                  /* the time its translator needs, 0 to 3 */
    uint16_t power_ms;               /* from power on to power good */
};

struct usb_place {
    uint32_t route;                  /* a digit for each hub on the way, the first lowest */
    uint8_t  root;                   /* the root port; 0: nowhere */
    uint8_t  depth;                  /* hubs on the way */
    uint8_t  tt_slot, tt_port;       /* the hub that translates and its port; 0: none */
};

/* 0, or -USB_BAD_HUB with nothing usable in *out. */
int usb_parse_hub(const uint8_t *b, uint32_t len, struct usb_hub *out);
/* The speed of the device on a port, or 0 if the hub cannot have such a one. */
uint32_t usb_hub_speed(uint32_t status, uint32_t hub_speed);
/* Whether a device here, at this speed, may be used as a hub. */
int usb_hub_allowed(const struct usb_place *p, uint32_t speed);
/* The place of what is on a port of a hub that is allowed; port 1 to 15. */
struct usb_place usb_behind(const struct usb_place *hub, uint32_t port);
/* The port of the nearest hub, or 0. */
uint32_t usb_hub_port(const struct usb_place *p);
/* Fills in who translates for a device behind this hub, once its speed is known. */
void usb_translator(struct usb_place *p, uint32_t speed, const struct usb_place *hub,
                    uint32_t hub_speed, uint32_t hub_slot);
/* The first three words of the slot context (xHCI 6.2.2). `last` is the number of
 * the last endpoint context in use. */
void usb_slot_words(const struct usb_place *p, uint32_t speed, const struct usb_hub *hub,
                    uint32_t last, uint32_t w[3]);

#endif
