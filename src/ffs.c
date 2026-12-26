#include "pm_ffs.h"
#include <sys/param.h>
#include <ufs/ffs/fs.h>
#include <string.h>
#include <stdio.h>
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
		if (sb.fs_magic != FS_UFS1_MAGIC && sb.fs_magic != FS_UFS2_MAGIC &&
		    (uint32_t)sb.fs_magic != 0x19012038U)
			continue;
		if ((sb.fs_magic == FS_UFS2_MAGIC || (uint32_t)sb.fs_magic == 0x19012038U) &&
		    sb.fs_sblockloc != (int64_t)offsets[i])
			continue;
		if (sb.fs_fsize < 512 || sb.fs_fsize > 65536 ||
		    (sb.fs_fsize & (sb.fs_fsize - 1)) != 0 ||
		    sb.fs_frag < 1 || sb.fs_frag > 8 ||
		    (sb.fs_frag & (sb.fs_frag - 1)) != 0 ||
		    sb.fs_bsize != sb.fs_fsize * sb.fs_frag || sb.fs_fpg <= 0 ||
		    sb.fs_fpg % sb.fs_frag != 0)
			continue;
		fragments = (sb.fs_magic == FS_UFS1_MAGIC &&
		    (sb.fs_ffs1_flags & FS_FLAGS_UPDATED) == 0) ?
		    (uint32_t)sb.fs_ffs1_size :
		    (sb.fs_size > 0 ? (uint64_t)sb.fs_size :
		    (sb.fs_magic == FS_UFS1_MAGIC ? (uint32_t)sb.fs_ffs1_size : 0));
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

static uint64_t
ffsv1_sb_size(const struct fs *sb)
{
	if ((sb->fs_ffs1_flags & FS_FLAGS_UPDATED) != 0 && sb->fs_size > 0)
		return (uint64_t)sb->fs_size;
	return sb->fs_ffs1_size > 0 ? (uint64_t)(uint32_t)sb->fs_ffs1_size : 0;
}

static uint64_t
ffsv1_sb_dsize(const struct fs *sb)
{
	if ((sb->fs_ffs1_flags & FS_FLAGS_UPDATED) != 0 && sb->fs_dsize > 0)
		return (uint64_t)sb->fs_dsize;
	return sb->fs_ffs1_dsize > 0 ? (uint64_t)(uint32_t)sb->fs_ffs1_dsize : 0;
}

int
pm_ffsv1_check_fd(int fd, uint64_t max_bytes, uint32_t ss,
    PmFfsv1Info *out, char *err, size_t errlen)
{
	unsigned char buf[SBSIZE], bbuf[SBSIZE], cgbuf[SBSIZE];
	struct fs sb, bsb;
	struct cg cg;
	uint64_t fs_size, fs_dsize, b_size, ncg_calc, sb_off, cg_off;
	uint64_t sum_bfree = 0, sum_ffree = 0, sum_ifree = 0, sum_ndir = 0;
	uint64_t sb_bfree, sb_ffree, sb_ifree, sb_ndir, free_frags, total_inodes;
	uint32_t i, secsize;

	if (ss == 0)
		ss = 512;
	if (fd < 0 || max_bytes < SBLOCK_UFS1 + SBSIZE ||
	    pread(fd, buf, sizeof buf, SBLOCK_UFS1) != sizeof buf) {
		snprintf(err, errlen, "FFSv1: nie można odczytać superbloku głównego");
		return -1;
	}
	memcpy(&sb, buf, sizeof sb);
	if (sb.fs_magic != FS_UFS1_MAGIC) {
		snprintf(err, errlen, "FFSv1: nieprawidłowa sygnatura superbloku (0x%x)",
		    (unsigned)sb.fs_magic);
		return -1;
	}
	if (sb.fs_fsize < 512 || sb.fs_fsize > 65536 ||
	    (sb.fs_fsize & (sb.fs_fsize - 1)) != 0 ||
	    sb.fs_frag < 1 || sb.fs_frag > 8 ||
	    (sb.fs_frag & (sb.fs_frag - 1)) != 0 ||
	    sb.fs_bsize != sb.fs_fsize * sb.fs_frag ||
	    sb.fs_fsbtodb < 0 || sb.fs_fsbtodb > 7 ||
	    sb.fs_ncg <= 0 || sb.fs_ncg > 1048576 ||
	    sb.fs_fpg <= 0 || sb.fs_fpg % sb.fs_frag != 0 ||
	    sb.fs_ipg <= 0 || sb.fs_inopb <= 0 || sb.fs_ipg % sb.fs_inopb != 0 ||
	    sb.fs_dblkno <= 0 || sb.fs_dblkno >= sb.fs_fpg) {
		snprintf(err, errlen, "FFSv1: niespójna geometria superbloku");
		return -1;
	}
	secsize = (uint32_t)sb.fs_fsize >> sb.fs_fsbtodb;
	if (secsize != ss) {
		snprintf(err, errlen,
		    "FFSv1: niezgodny rozmiar sektora FS (%u B) z dyskiem (%u B)",
		    secsize, ss);
		return -1;
	}
	fs_size = ffsv1_sb_size(&sb);
	fs_dsize = ffsv1_sb_dsize(&sb);
	if (fs_size == 0 || fs_size > max_bytes / (uint64_t)sb.fs_fsize ||
	    fs_dsize == 0 || fs_dsize > fs_size) {
		snprintf(err, errlen,
		    "FFSv1: rozmiar FS (%llu frags) wykracza poza granice (%llu B)",
		    (unsigned long long)fs_size, (unsigned long long)max_bytes);
		return -1;
	}
	ncg_calc = (fs_size + (uint64_t)sb.fs_fpg - 1) / (uint64_t)sb.fs_fpg;
	if (ncg_calc != (uint64_t)sb.fs_ncg) {
		snprintf(err, errlen,
		    "FFSv1: niezgodna liczba grup cylindrów (%d vs %llu)",
		    sb.fs_ncg, (unsigned long long)ncg_calc);
		return -1;
	}
	/* Verify backup superblock in the last cylinder group. */
	sb_off = (uint64_t)cgsblock(&sb, sb.fs_ncg - 1) * (uint64_t)sb.fs_fsize;
	if (sb_off > max_bytes - SBSIZE ||
	    pread(fd, bbuf, sizeof bbuf, (off_t)sb_off) != sizeof bbuf) {
		snprintf(err, errlen, "FFSv1: nie można odczytać zapasowego superbloku");
		return -1;
	}
	memcpy(&bsb, bbuf, sizeof bsb);
	b_size = ffsv1_sb_size(&bsb);
	if (bsb.fs_magic != FS_UFS1_MAGIC || bsb.fs_bsize != sb.fs_bsize ||
	    bsb.fs_fsize != sb.fs_fsize || bsb.fs_fpg != sb.fs_fpg ||
	    bsb.fs_ipg != sb.fs_ipg || bsb.fs_ncg != sb.fs_ncg ||
	    b_size != fs_size) {
		snprintf(err, errlen, "FFSv1: zapasowy superblok niezgodny z głównym");
		return -1;
	}
	/* Verify every cylinder group header and aggregate free counts. */
	for (i = 0; i < (uint32_t)sb.fs_ncg; i++) {
		cg_off = (uint64_t)cgtod(&sb, i) * (uint64_t)sb.fs_fsize;
		if (cg_off > max_bytes - sizeof cg ||
		    pread(fd, cgbuf, sizeof cg, (off_t)cg_off) != (ssize_t)sizeof cg) {
			snprintf(err, errlen,
			    "FFSv1: nie można odczytać grupy cylindrów %u", i);
			return -1;
		}
		memcpy(&cg, cgbuf, sizeof cg);
		if (cg.cg_magic != CG_MAGIC || cg.cg_cgx != i ||
		    ((uint32_t)(uint16_t)cg.cg_niblk != (uint32_t)sb.fs_ipg && cg.cg_ffs2_niblk != (uint32_t)sb.fs_ipg)) {
			snprintf(err, errlen,
			    "FFSv1: uszkodzony nagłówek grupy cylindrów %u", i);
			return -1;
		}
		sum_bfree += (uint64_t)(uint32_t)cg.cg_cs.cs_nbfree;
		sum_ffree += (uint64_t)(uint32_t)cg.cg_cs.cs_nffree;
		sum_ifree += (uint64_t)(uint32_t)cg.cg_cs.cs_nifree;
		sum_ndir  += (uint64_t)(uint32_t)cg.cg_cs.cs_ndir;
	}
	if ((sb.fs_ffs1_flags & FS_FLAGS_UPDATED) != 0) {
		sb_bfree = sb.fs_cstotal.cs_nbfree >= 0 ? (uint64_t)sb.fs_cstotal.cs_nbfree : 0;
		sb_ffree = sb.fs_cstotal.cs_nffree >= 0 ? (uint64_t)sb.fs_cstotal.cs_nffree : 0;
		sb_ifree = sb.fs_cstotal.cs_nifree >= 0 ? (uint64_t)sb.fs_cstotal.cs_nifree : 0;
		sb_ndir  = sb.fs_cstotal.cs_ndir   >= 0 ? (uint64_t)sb.fs_cstotal.cs_ndir   : 0;
	} else {
		sb_bfree = (uint64_t)(uint32_t)sb.fs_ffs1_cstotal.cs_nbfree;
		sb_ffree = (uint64_t)(uint32_t)sb.fs_ffs1_cstotal.cs_nffree;
		sb_ifree = (uint64_t)(uint32_t)sb.fs_ffs1_cstotal.cs_nifree;
		sb_ndir  = (uint64_t)(uint32_t)sb.fs_ffs1_cstotal.cs_ndir;
	}
	if (sum_bfree != sb_bfree || sum_ffree != sb_ffree ||
	    sum_ifree != sb_ifree || sum_ndir != sb_ndir) {
		snprintf(err, errlen,
		    "FFSv1: niespójne podsumowanie grup cylindrów (csum)");
		return -1;
	}
	free_frags = sum_bfree * (uint64_t)sb.fs_frag + sum_ffree;
	if (free_frags > fs_dsize) {
		snprintf(err, errlen, "FFSv1: niespójna liczba wolnych bloków");
		return -1;
	}
	total_inodes = (uint64_t)sb.fs_ncg * (uint64_t)sb.fs_ipg;
	if (sum_ifree > total_inodes) {
		snprintf(err, errlen, "FFSv1: niespójna liczba wolnych i-węzłów");
		return -1;
	}
	if (out != NULL) {
		memset(out, 0, sizeof *out);
		out->fs_bytes = fs_size * (uint64_t)sb.fs_fsize;
		out->fs_size = fs_size;
		out->fs_dsize = fs_dsize;
		out->used_frags = fs_dsize - free_frags;
		out->used_inodes = total_inodes - sum_ifree;
		out->free_bytes = free_frags * (uint64_t)sb.fs_fsize;
		out->fsize = (uint32_t)sb.fs_fsize;
		out->bsize = (uint32_t)sb.fs_bsize;
		out->frag = (uint32_t)sb.fs_frag;
		out->fpg = (uint32_t)sb.fs_fpg;
		out->ipg = (uint32_t)sb.fs_ipg;
		out->dblkno = (uint32_t)sb.fs_dblkno;
		out->ncg = (uint32_t)sb.fs_ncg;
		out->secsize = secsize;
	}
	return 0;
}
