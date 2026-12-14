/* kernel/probe/probepack.h — DDR-1215: gate-only probe ELFs, out of kernel.bin.
 *
 * Test builds pass a probe pack over fw_cfg (DDR-1215 Amendment 1). The kernel
 * trusts only its own pins (length and SHA-256, generated at build time from the
 * same ELFs, compiled into kernel.bin); the pack's own table is untrusted input.
 * A mismatch is refused, fail closed. Installed systems have no pack: every
 * fetch reports `skip` and the probe does not run (operator, #45 7682196520).
 *
 * Nothing here may load the pack as trusted product code. If the pack ever
 * becomes a signed or verified-boot artifact, that is a C3.3 decision for the
 * operator, not a change to this file.
 */
#pragma once
#include <stdint.h>

/* Fetch probe `name` (a pin name, e.g. "hkdftest").
 *   0        *img and *len hold the verified ELF until probe_put(*pg, *order).
 *   -ENOENT  no pack: `[probe] skip NAME` was printed.
 *   -EACCES  refused: `[probe] REFUSED NAME why=...` was printed.
 *   -ENOMEM  no pages for the read buffer. Nothing printed; the caller reports.
 * Boot thread only (fw_cfg has one data port and no lock). */
int  probe_get(const char *name, const void **img, uint64_t *len,
               uint64_t *pg, unsigned *order);
void probe_put(uint64_t pg, unsigned order);
