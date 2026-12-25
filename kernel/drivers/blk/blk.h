/* kernel/drivers/blk/blk.h — generic block device interface (Phase 3).
 *
 * Every storage driver (virtio-blk now; NVMe/ATA later) registers a blk_device.
 * Sectors are 512 bytes. Buffers passed to read/write must be physically
 * contiguous and identity-mapped (phys == virtual) for now.
 */
#pragma once
#include <stdint.h>

struct blk_device {
    const char *name;
    uint64_t    capacity_sectors;
    int (*read)(struct blk_device *bd, uint64_t lba, void *buf, uint32_t count);
    int (*write)(struct blk_device *bd, uint64_t lba, const void *buf, uint32_t count);
    /* DDR-1143 §10.2: make every write this device has ACKNOWLEDGED durable
     * before returning. 0 on success. Every in-tree driver sets it; a NULL op
     * is reported by blk_flush() as -ENOSYS, never as success, so a driver
     * that has a cache but forgot the op cannot look flushed. */
    int (*flush)(struct blk_device *bd);
    /* DDR-1219 §3.1: tell the device [lba, lba + count) holds no data. Optional
     * and advisory; NULL (every driver is static, so zeroed) means no discard,
     * which blk_discard() reports as -ENOSYS. */
    long (*discard)(struct blk_device *bd, uint64_t lba, uint32_t count);  /* sectors sent | -errno (§3.7) */
    void *drv;                 /* driver-private */
    uint8_t ro;                /* DDR-1235 U4: for reading only; the VFS refuses changes */
};

void               blk_register(struct blk_device *bd);
unsigned           blk_count(void);
struct blk_device *blk_get(unsigned i);

/* DDR-1235 S1: disks that can be pulled out, 8 to 11. blk_count() does not count them,
 * so whoever goes by position or by count never meets one. The calls below take both
 * kinds of number. No number is given out twice. */
#define BLK_REMOVABLE     8u
#define BLK_REMOVABLE_MAX 4u
int                blk_register_removable(struct blk_device *bd);   /* the number, or -ENOSPC */
unsigned           blk_removable_count(void);

int blk_read(unsigned dev, uint64_t lba, void *buf, uint32_t count);
int blk_write(unsigned dev, uint64_t lba, const void *buf, uint32_t count);
int blk_flush(unsigned dev);               /* -ENOSYS if the op is absent */
long blk_discard(unsigned dev, uint64_t lba, uint32_t count);  /* DDR-1219 */

/* DDR-1143 §4.1 — partitions (blk_part.c). */
struct mbr_part {
    uint8_t  index;        /* 0..3: slot in the on-disk table */
    uint8_t  type;
    uint8_t  boot;         /* 0x80 = active */
    uint32_t lba;
    uint32_t count;
};
/* Register a sub-device of `sectors` sectors starting at parent LBA `start`.
 * Returns its registry index, -EINVAL if it would not fit inside the parent,
 * -ENODEV for a bad parent, -ENOSPC if no slot is left. */
int  blk_part_create(unsigned parent, uint64_t start, uint64_t sectors);
/* DDR-1235 U4: sectors [start, start + sectors) of removable disk `n`, for reading only and
 * not registered. 0 if they do not lie on the disk. Each disk has one: the next call
 * changes it. */
struct blk_device *blk_part_ro(unsigned n, uint64_t start, uint64_t sectors);
/* Usable MBR entries (0..4) into out[], or -EINVAL without the 0x55AA mark. */
int  blk_mbr_parse(const uint8_t *sec0, uint64_t cap, struct mbr_part out[4]);
void blk_mbr_set(uint8_t *sec0, unsigned index, uint8_t type, uint8_t boot,
                 uint32_t lba, uint32_t count);
