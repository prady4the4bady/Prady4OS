/* kernel/arch/port/bus.c: PCI without firmware (DDR-1260 P5, 7.2). The shared pcie.c finds the
 * devices; this gives their windows addresses and names their interrupt lines. */
#include "arch_port.h"
#include "acpi.h"
#include "console.h"
#include "pcie.h"
#include "port.h"
#include "string.h"

/* The one table that pcie.c asks ACPI for: where configuration space is. */
static const struct {
    struct acpi_sdt_header h;
    uint64_t reserved, base;
    uint16_t segment;
    uint8_t  first, last;
    uint32_t reserved2;
} __attribute__((packed)) g_mcfg = {
    .h = { .signature = { 'M', 'C', 'F', 'G' }, .length = sizeof g_mcfg },
    .base = PORT_ECAM, .last = 0xFF,
};

const struct acpi_sdt_header *acpi_find_table(const char sig[4]) {
    return strncmp(sig, "MCFG", 4) == 0 ? &g_mcfg.h : 0;
}

static void assign(const struct pcie_device *d, uint64_t *next) {
    uint32_t cmd = pcie_read32(d->bus, d->dev, d->func, 0x04) & 0xFFFFu;
    pcie_write32(d->bus, d->dev, d->func, 0x04, cmd & ~3u);          /* silent while we measure */
    for (uint16_t at = 0x10; at < 0x28; at += 4) {
        pcie_write32(d->bus, d->dev, d->func, at, ~0u);
        uint32_t lo = pcie_read32(d->bus, d->dev, d->func, at), hi = ~0u;
        int wide = (lo & 7) == 4;                                    /* takes two registers */
        if (wide) {
            pcie_write32(d->bus, d->dev, d->func, (uint16_t)(at + 4), ~0u);
            hi = pcie_read32(d->bus, d->dev, d->func, (uint16_t)(at + 4));
        }
        uint64_t to = 0;
        if (lo && !(lo & 1)) {                                       /* memory, not ports */
            uint64_t size = ~((uint64_t)hi << 32 | (lo & ~0xFu)) + 1;
            uint64_t a = (*next + size - 1) & ~(size - 1);
            if (a >= *next && a < PORT_PCI_HI && size <= PORT_PCI_HI - a) {
                to = a;
                *next = a + size;
            } else {
                kputs("[bus] no room for a window\r\n");             /* stays at 0: no driver finds it */
            }
        }
        pcie_write32(d->bus, d->dev, d->func, at, (uint32_t)to);
        if (wide) {
            at += 4;
            pcie_write32(d->bus, d->dev, d->func, at, (uint32_t)(to >> 32));
        }
    }
    uint32_t pin = pcie_read32(d->bus, d->dev, d->func, 0x3C) >> 8 & 0xFF;
    if (pin)
        pcie_write32(d->bus, d->dev, d->func, 0x3C, PORT_PCI_IRQ + (d->dev + pin - 1) % 4);
    pcie_write32(d->bus, d->dev, d->func, 0x04, cmd);
}

void bus_start(void) {
    uint64_t next = PORT_PCI_LO;
    pcie_init();
    for (unsigned i = 0; i < pcie_device_count(); i++) {
        const struct pcie_device *d = pcie_device_get(i);
        if ((pcie_read32(d->bus, d->dev, d->func, 0x0C) >> 16 & 0x7F) == 0)
            assign(d, &next);                                        /* bridges stay as they are */
    }
}
