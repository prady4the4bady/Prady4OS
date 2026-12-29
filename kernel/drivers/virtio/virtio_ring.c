/* kernel/drivers/virtio/virtio_ring.c — the full barrier before a device is told (MMIO write) and before a
 * queue is looked at again. The indexes themselves are read with acquire and written with release order
 * (virtio.c, DDR-1262). */
#include "arch_ops.h"
#include "virtio_ring.h"

void virtio_mb(void) {
    arch_mb();
}
