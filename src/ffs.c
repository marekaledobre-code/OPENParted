#include "pm_ffs.h"
#include <sys/param.h>
#include <ufs/ffs/fs.h>
#include <string.h>
#include <unistd.h>

int
pm_ffs_probe_fd(int fd, PmPartition *part)
{
	return pm_ffs_version_fd(fd, part) < 0 ? -1 : 0;
}

int
pm_ffs_version_fd(int fd, PmPartition *part)
{
	const uint64_t offsets[] = { SBLOCK_UFS2, SBLOCK_UFS1 };
	unsigned char buf[SBSIZE];
	struct fs sb;
	uint64_t fragments;
	size_t i;
	uint32_t ss = part->sector_size != 0 ? part->sector_size : 512;

	part->ffs_size_bytes = part->ffs_group_bytes = 0;
	if (ss < 512 || ss > sizeof buf || (ss & (ss - 1)) != 0 ||
	    part->start % ss != 0 || part->start > INT64_MAX ||
	    part->size > INT64_MAX - part->start)
		return -1;
	for (i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
		if (offsets[i] > part->size || sizeof buf > part->size - offsets[i] ||
		    pread(fd, buf, sizeof buf, (off_t)(part->start + offsets[i])) != sizeof buf)
			continue;
		memcpy(&sb, buf, sizeof sb);
		if (sb.fs_magic != FS_UFS1_MAGIC && sb.fs_magic != FS_UFS2_MAGIC)
			continue;
		if (sb.fs_magic == FS_UFS2_MAGIC && sb.fs_sblockloc != (int64_t)offsets[i])
			continue;
		if (sb.fs_fsize < 512 || sb.fs_fsize > 65536 ||
		    (sb.fs_fsize & (sb.fs_fsize - 1)) != 0 ||
		    sb.fs_frag < 1 || sb.fs_frag > 8 ||
		    (sb.fs_frag & (sb.fs_frag - 1)) != 0 ||
		    sb.fs_bsize != sb.fs_fsize * sb.fs_frag || sb.fs_fpg <= 0 ||
		    sb.fs_fpg % sb.fs_frag != 0)
			continue;
		fragments = sb.fs_magic == FS_UFS1_MAGIC ? (uint32_t)sb.fs_ffs1_size :
		    (sb.fs_size > 0 ? (uint64_t)sb.fs_size : 0);
		if (fragments == 0 || fragments > part->size / (uint64_t)sb.fs_fsize)
			continue;
		part->ffs_size_bytes = fragments * (uint64_t)sb.fs_fsize;
		part->ffs_group_bytes = (uint64_t)sb.fs_fpg * (uint64_t)sb.fs_fsize;
		return sb.fs_magic == FS_UFS1_MAGIC ? 1 : 2;
	}
	return -1;
}

uint64_t
pm_ffs_grow_size(const PmPartition *part, uint64_t partition_bytes)
{
	/* OpenBSD growfs discards the trailing incomplete cylinder group. */
	return part->ffs_group_bytes != 0 ?
	    partition_bytes / part->ffs_group_bytes * part->ffs_group_bytes : 0;
}
