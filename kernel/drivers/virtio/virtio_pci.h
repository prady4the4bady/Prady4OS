/* kernel/drivers/virtio/virtio_pci.h — modern (1.0) virtio-over-PCIe transport. */
#pragma once
#include <stdint.h>
#include "virtio.h"

struct virtio_pci_dev {
    uint8_t  bus, dev, func;
    uint8_t  irq;                          /* INTx line (PCI config 0x3C) */
    volatile uint8_t *common;              /* common config structure   */
    volatile uint8_t *notify;              /* notify region base         */
    volatile uint8_t *isr;                 /* ISR status byte            */
    volatile uint8_t *devcfg;              /* device-specific config     */
    volatile uint8_t *bar_virt[6];         /* per-device BAR mappings    */
    uint32_t notify_mult;                  /* notify_off_multiplier      */
    /* DDR-1243: what virtio_pci_restart() sets again. */
    uint64_t features;                     /* accepted by both sides     */
    uint32_t msix_apic;
    uint16_t msix_queues;                  /* 0: no MSI-X                */
    uint8_t  msix_vector;
    uint8_t  msix_changes;                 /* msix_config() succeeded    */
};

/* Locate the virtio PCI capabilities, map their BARs. 0 on success. */
int      virtio_pci_attach(struct virtio_pci_dev *d, uint8_t bus, uint8_t dev, uint8_t func);
/* RESET→ACK→DRIVER→negotiate(features & wanted)→FEATURES_OK. Returns the
 * accepted feature bits, or 0 on failure (FEATURES_OK rejected). */
uint64_t virtio_pci_negotiate(struct virtio_pci_dev *d, uint64_t wanted);
/* Allocate + program virtqueue `qidx`. 0 on success. */
int      virtio_pci_setup_queue(struct virtio_pci_dev *d, struct virtq *vq, uint16_t qidx);
void     virtio_pci_driver_ok(struct virtio_pci_dev *d);
void     virtio_pci_notify(struct virtio_pci_dev *d, struct virtq *vq, uint16_t qidx);
uint8_t  virtio_pci_isr_ack(struct virtio_pci_dev *d);   /* read ISR (read-to-clear) */
/* DDR-714C1/C2: route queues 0..nqueues-1 to MSI-X `vector` at LAPIC `apic_id`
 * (all on table entry 0 — one vector per device); -1 = no MSI-X / rejected —
 * caller keeps INTx. Call after setup_queue(s), before driver_ok. */
int      virtio_pci_msix_setup(struct virtio_pci_dev *d, uint8_t vector, uint32_t apic_id,
                               uint16_t nqueues);
/* After msix_setup: configuration changes come on the same vector. -1: refused. */
int      virtio_pci_msix_config(struct virtio_pci_dev *d);

/* DDR-1243, around a suspend. stop: reset the device, so that it no longer
 * touches memory. restart: features, the `n` queues, emptied, in the memory that
 * they have, and the interrupts, as before the stop. The caller then arms its
 * buffers and calls driver_ok. -1: the device does not take them. */
void     virtio_pci_stop(struct virtio_pci_dev *d);
int      virtio_pci_restart(struct virtio_pci_dev *d, struct virtq *const *vq, uint16_t n);
