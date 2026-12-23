#ifndef PM_FFS_H
#define PM_FFS_H
#include "pm_model.h"
/* Reads the primary OpenBSD FFS superblock, using sector-aligned I/O. */
int pm_ffs_version_fd(int fd, PmPartition *part);
int pm_ffs_probe_fd(int fd, PmPartition *part);
uint64_t pm_ffs_grow_size(const PmPartition *part, uint64_t partition_bytes);
#endif
