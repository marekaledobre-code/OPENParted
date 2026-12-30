#ifndef PM_FFS_H
#define PM_FFS_H
#include "pm_model.h"
/* Reads the primary OpenBSD FFS superblock, using sector-aligned I/O. */
int pm_ffs_version_fd(int fd, PmPartition *part);
int pm_ffs_probe_fd(int fd, PmPartition *part);
uint64_t pm_ffs_grow_size(const PmPartition *part, uint64_t partition_bytes);
typedef struct {
	uint64_t fs_bytes;
	uint64_t fs_size;
	uint64_t fs_dsize;
	uint64_t used_frags;
	uint64_t used_inodes;
	uint64_t free_bytes;
	uint32_t fsize;
	uint32_t bsize;
	uint32_t frag;
	uint32_t fpg;
	uint32_t ipg;
	uint32_t dblkno;
	uint32_t ncg;
	uint32_t secsize;
} PmFfsv1Info;

/* Independent FFSv1 integrity check: primary SB, last backup SB, all CG headers & csum totals. */
int pm_ffsv1_check_fd(int fd, uint64_t max_bytes, uint32_t ss,
    PmFfsv1Info *out, char *err, size_t errlen);

#endif
