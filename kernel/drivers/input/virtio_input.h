/* kernel/drivers/input/virtio_input.h — virtio-input (DDR-705, DDR-1245).
 * Tablets and mice -> pointer.c, touch screens -> touch.c, by interrupt.
 * Dispatched from kmain's PCIe scan for vendor 0x1AF4 class 0x09. */
#pragma once
#include <stdint.h>

void virtio_input_init(uint8_t bus, uint8_t dev, uint8_t func);
