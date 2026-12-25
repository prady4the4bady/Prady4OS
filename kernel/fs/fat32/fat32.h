/* kernel/fs/fat32/fat32.h — FAT32 driver, reading and writing. */
#pragma once

/* Register the FAT32 driver with the VFS (probes a disk on vfs_mount). */
void fat32_register(void);
