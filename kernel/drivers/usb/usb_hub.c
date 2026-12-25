/* DDR-1235 P4: hub descriptors, and where a device is. See usb_hub.h. */
#include "usb_hub.h"
#include "usb_desc.h"

int usb_parse_hub(const uint8_t *b, uint32_t len, struct usb_hub *out) {
    if (len < 7 || b[0] < 7 || b[1] != 0x29 || !b[2])
        return -USB_BAD_HUB;
    out->ports = b[2] < USB_HUB_PORTS ? b[2] : USB_HUB_PORTS;
    out->think = (b[3] >> 5) & 3u;
    out->power_ms = (uint16_t)(2u * b[5]);
    return 0;
}

uint32_t usb_hub_speed(uint32_t status, uint32_t hub_speed) {
    if (status & HUB_LOW)
        return USB_LOW;
    if (!(status & HUB_HIGH))
        return USB_FULL;
    return hub_speed == USB_HIGH ? USB_HIGH : 0;
}

int usb_hub_allowed(const struct usb_place *p, uint32_t speed) {
    return (speed == USB_FULL || speed == USB_HIGH) && p->depth < USB_HUB_DEPTH;
}

struct usb_place usb_behind(const struct usb_place *hub, uint32_t port) {
    return (struct usb_place){ .route = hub->route | port << 4 * hub->depth,
                               .root = hub->root, .depth = (uint8_t)(hub->depth + 1) };
}

uint32_t usb_hub_port(const struct usb_place *p) {
    return p->depth ? p->route >> 4 * (p->depth - 1) & 15u : 0;
}

/* A high-speed hub speaks for the slow devices behind it. With full-speed hubs in
 * between it is still the high-speed one. */
void usb_translator(struct usb_place *p, uint32_t speed, const struct usb_place *hub,
                    uint32_t hub_speed, uint32_t hub_slot) {
    if (speed != USB_LOW && speed != USB_FULL)
        return;
    p->tt_slot = hub_speed == USB_HIGH ? (uint8_t)hub_slot : hub->tt_slot;
    p->tt_port = hub_speed == USB_HIGH ? (uint8_t)usb_hub_port(p) : hub->tt_port;
}

void usb_slot_words(const struct usb_place *p, uint32_t speed, const struct usb_hub *hub,
                    uint32_t last, uint32_t w[3]) {
    w[0] = p->route | speed << 20 | last << 27;
    w[1] = (uint32_t)p->root << 16;
    w[2] = p->tt_slot | (uint32_t)p->tt_port << 8;
    if (!hub->ports)
        return;
    w[0] |= 1u << 26;
    w[1] |= (uint32_t)hub->ports << 24;
    if (speed == USB_HIGH)
        w[2] |= (uint32_t)hub->think << 16;
}
