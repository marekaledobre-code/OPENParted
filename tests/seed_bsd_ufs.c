/*
 * Test fixture populator for NetBSD FFSv2, FreeBSD UFS1, and FreeBSD UFS2 images.
 * Populates a freshly formatted image with files (fragment, full-block,
 * indirect, sparse), directories, hardlinks (same-dir & cross-dir), fast &
 * block symlinks, special nodes (FIFO, char dev), UID/GID/modes/flags,
 * nanosecond timestamps, UFS2 birthtime, UFS2 di_extb extattrs/ACLs,
 * UFS1 .attribute ACL files, and superblock volname/flags.
 * Also supports --corrupt <dirty|snap|wapbl|quota2|suj|gjournal|indexdirs>.
 */

#define _BSD_SOURCE
#include <sys/types.h>
#include <sys/param.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ufs/ffs/fs.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ufs/dir.h>

#define NB_FS_UFS2EA_MAGIC  0x19012038U
#define NB_FS_DOWAPBL       0x00000100U
#define NB_FS_DOQUOTA2      0x00000200U

static uint32_t crc32c_tab[256];
static int crc32c_init_done = 0;

static uint32_t
calc_crc32c(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	if (!crc32c_init_done) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int j = 0; j < 8; j++)
				c = (c & 1U) ? (0x82F63B78U ^ (c >> 1)) : (c >> 1);
			crc32c_tab[i] = c;
		}
		crc32c_init_done = 1;
	}
	for (size_t i = 0; i < len; i++)
		crc = crc32c_tab[(crc ^ p[i]) & 0xffU] ^ (crc >> 8);
	return crc;
}

static void
die(const char *msg)
{
	fprintf(stderr, "seed_bsd_ufs: %s: %s\n", msg, strerror(errno));
	exit(1);
}

static void
pread_all(int fd, void *buf, size_t n, uint64_t off)
{
	uint8_t *p = (uint8_t *)buf;
	while (n > 0) {
		ssize_t r = pread(fd, p, n, (off_t)off);
		if (r <= 0)
			die("pread");
		p += r;
		off += (uint64_t)r;
		n -= (size_t)r;
	}
}

static void
pwrite_all(int fd, const void *buf, size_t n, uint64_t off)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (n > 0) {
		ssize_t w = pwrite(fd, p, n, (off_t)off);
		if (w <= 0)
			die("pwrite");
		p += w;
		off += (uint64_t)w;
		n -= (size_t)w;
	}
}

struct img {
	int fd;
	bool is_ufs2;
	bool is_netbsd;
	uint64_t part_ofs;
	uint64_t sb_ofs;
	uint8_t sb_buf[SBLOCKSIZE];
	struct fs *fs;
	struct csum *cs;
	uint8_t *cg_buf;
	int64_t cg_idx;
	bool cg_dirty;
};

static bool
fb_ck(const struct img *im, uint32_t bit)
{
	return !im->is_netbsd && (im->fs->fs_flags & FS_METACKHASH) &&
	    (im->fs->fs_metackhash & bit);
}

static uint64_t
foff(const struct img *im, int64_t frag)
{
	return im->part_ofs + (uint64_t)frag * (uint64_t)im->fs->fs_fsize;
}

static uint64_t
ioff(const struct img *im, uint32_t ino)
{
	size_t ds = im->is_ufs2 ? sizeof(struct ufs2_dinode) : sizeof(struct ufs1_dinode);
	return foff(im, ino_to_fsba(im->fs, ino)) + (uint64_t)ino_to_fsbo(im->fs, ino) * ds;
}

static bool bit_get(const uint8_t *b, int32_t i) { return (b[i >> 3] & (1U << (i & 7))) != 0; }
static void bit_set(uint8_t *b, int32_t i) { b[i >> 3] |= (uint8_t)(1U << (i & 7)); }
static void bit_clr(uint8_t *b, int32_t i) { b[i >> 3] &= (uint8_t)~(1U << (i & 7)); }

static void
cg_flush(struct img *im)
{
	if (!im->cg_dirty || im->cg_idx < 0)
		return;
	struct cg *cgp = (struct cg *)im->cg_buf;
	const struct fs *fs = im->fs;
	const uint8_t *bm = cg_blksfree(cgp);
	const uint8_t *inm = cg_inosused(cgp);
	int32_t frag = fs->fs_frag;
	int32_t nblks = (int32_t)cgp->cg_ndblk / frag;

	int32_t nifree = 0;
	for (uint32_t i = 0; i < fs->fs_ipg; i++)
		if (!bit_get(inm, (int32_t)i))
			nifree++;

	memset(cgp->cg_frsum, 0, sizeof(cgp->cg_frsum));
	int32_t nbfree = 0, nffree = 0, run = 0;
	uint8_t *cf = fs->fs_contigsumsize > 0 ? cg_clustersfree(cgp) : NULL;
	int32_t *csum = fs->fs_contigsumsize > 0 ? cg_clustersum(cgp) : NULL;
	if (cf) {
		memset(cf, 0, (size_t)((nblks + 7) / 8));
		for (int32_t i = 1; i <= fs->fs_contigsumsize; i++)
			csum[i] = 0;
	}
	for (int32_t b = 0; b < nblks; b++) {
		int32_t base = b * frag;
		bool all = true;
		for (int32_t f = 0; f < frag; f++)
			if (!bit_get(bm, base + f)) { all = false; break; }
		if (all) {
			nbfree++;
			if (cf) { bit_set(cf, b); run++; }
		} else {
			if (cf && run > 0) {
				csum[run > fs->fs_contigsumsize ? fs->fs_contigsumsize : run]++;
				run = 0;
			}
			for (int32_t f = 0; f < frag; ) {
				if (!bit_get(bm, base + f)) { f++; continue; }
				int32_t r = 0;
				while (f + r < frag && bit_get(bm, base + f + r)) r++;
				cgp->cg_frsum[r]++;
				nffree += r;
				f += r;
			}
		}
	}
	if (cf && run > 0)
		csum[run > fs->fs_contigsumsize ? fs->fs_contigsumsize : run]++;
	int32_t rem = nblks * frag;
	for (int32_t f = rem; f < (int32_t)cgp->cg_ndblk; ) {
		if (!bit_get(bm, f)) { f++; continue; }
		int32_t r = 0;
		while (f + r < (int32_t)cgp->cg_ndblk && bit_get(bm, f + r)) r++;
		if (r < MAXFRAG) cgp->cg_frsum[r]++;
		nffree += r;
		f += r;
	}
	cgp->cg_cs.cs_nifree = nifree;
	cgp->cg_cs.cs_nbfree = nbfree;
	cgp->cg_cs.cs_nffree = nffree;
	im->cs[cgp->cg_cgx] = cgp->cg_cs;

	if (fb_ck(im, CK_CYLGRP)) {
		cgp->cg_ckhash = 0;
		cgp->cg_ckhash = calc_crc32c(~0U, cgp, (size_t)fs->fs_cgsize);
	}
	pwrite_all(im->fd, im->cg_buf, (size_t)fs->fs_cgsize,
	    foff(im, cgtod(fs, im->cg_idx)));
	im->cg_dirty = false;
}

static void
cg_load(struct img *im, uint32_t cg)
{
	if (im->cg_idx == (int64_t)cg)
		return;
	cg_flush(im);
	pread_all(im->fd, im->cg_buf, (size_t)im->fs->fs_cgsize,
	    foff(im, cgtod(im->fs, cg)));
	im->cg_idx = (int64_t)cg;
	im->cg_dirty = false;
}

static void
img_open(struct img *im, const char *var, const char *path, uint64_t part_ofs)
{
	memset(im, 0, sizeof(*im));
	im->fd = open(path, O_RDWR);
	if (im->fd < 0)
		die("open");
	im->is_netbsd = (strcmp(var, "ffsv2") == 0);
	im->is_ufs2 = (strcmp(var, "ufs1") != 0);
	im->part_ofs = part_ofs;
	im->sb_ofs = im->is_ufs2 ? SBLOCK_UFS2 : SBLOCK_UFS1;
	im->cg_idx = -1;
	pread_all(im->fd, im->sb_buf, SBLOCKSIZE, part_ofs + im->sb_ofs);
	im->fs = (struct fs *)im->sb_buf;
	im->cs = calloc(1, (size_t)im->fs->fs_cssize);
	im->cg_buf = malloc((size_t)im->fs->fs_cgsize);
	if (!im->cs || !im->cg_buf)
		die("malloc");
	pread_all(im->fd, im->cs, (size_t)im->fs->fs_cssize, foff(im, im->fs->fs_csaddr));
}

static void
img_sync_sb(struct img *im, bool write_backups)
{
	cg_flush(im);
	struct fs *fs = im->fs;
	memset(&fs->fs_cstotal, 0, sizeof(fs->fs_cstotal));
	for (uint32_t c = 0; c < fs->fs_ncg; c++) {
		fs->fs_cstotal.cs_ndir += im->cs[c].cs_ndir;
		fs->fs_cstotal.cs_nbfree += im->cs[c].cs_nbfree;
		fs->fs_cstotal.cs_nifree += im->cs[c].cs_nifree;
		fs->fs_cstotal.cs_nffree += im->cs[c].cs_nffree;
	}
	if (!im->is_ufs2) {
		fs->fs_old_cstotal.cs_ndir = (int32_t)fs->fs_cstotal.cs_ndir;
		fs->fs_old_cstotal.cs_nbfree = (int32_t)fs->fs_cstotal.cs_nbfree;
		fs->fs_old_cstotal.cs_nifree = (int32_t)fs->fs_cstotal.cs_nifree;
		fs->fs_old_cstotal.cs_nffree = (int32_t)fs->fs_cstotal.cs_nffree;
	}
	pwrite_all(im->fd, im->cs, (size_t)fs->fs_cssize, foff(im, fs->fs_csaddr));
	fs->fs_si = NULL;
	if (fb_ck(im, CK_SUPERBLOCK)) {
		fs->fs_ckhash = 0;
		fs->fs_ckhash = calc_crc32c(~0U, im->sb_buf, (size_t)fs->fs_sbsize);
	}
	pwrite_all(im->fd, im->sb_buf, (size_t)fs->fs_sbsize, im->part_ofs + im->sb_ofs);
	if (write_backups) {
		for (uint32_t c = 0; c < fs->fs_ncg; c++)
			pwrite_all(im->fd, im->sb_buf, (size_t)fs->fs_sbsize,
			    foff(im, cgsblock(fs, c)));
	}
	fsync(im->fd);
}

static int64_t
alloc_frags_cg(struct img *im, uint32_t pref_cg, int32_t nf)
{
	const struct fs *fs = im->fs;
	int32_t frag = fs->fs_frag;
	for (uint32_t pass = 0; pass < fs->fs_ncg; pass++) {
		uint32_t cg = (pref_cg + pass) % fs->fs_ncg;
		cg_load(im, cg);
		struct cg *cgp = (struct cg *)im->cg_buf;
		uint8_t *bm = cg_blksfree(cgp);
		int32_t nblks = (int32_t)cgp->cg_ndblk / frag;
		for (int32_t b = 0; b < nblks; b++) {
			int32_t base = b * frag;
			bool all = true;
			for (int32_t f = 0; f < frag; f++)
				if (!bit_get(bm, base + f)) { all = false; break; }
			if (all) {
				for (int32_t f = 0; f < nf; f++)
					bit_clr(bm, base + f);
				im->cg_dirty = true;
				return cgbase(fs, cg) + base;
			}
		}
	}
	errno = ENOSPC;
	die("alloc_frags_cg");
	return -1;
}

static uint32_t
alloc_ino_cg(struct img *im, uint32_t pref_cg, bool is_dir)
{
	const struct fs *fs = im->fs;
	for (uint32_t pass = 0; pass < fs->fs_ncg; pass++) {
		uint32_t cg = (pref_cg + pass) % fs->fs_ncg;
		cg_load(im, cg);
		struct cg *cgp = (struct cg *)im->cg_buf;
		uint8_t *inm = cg_inosused(cgp);
		uint32_t start = (cg == 0) ? (uint32_t)UFS_ROOTINO + 1 : 0;
		for (uint32_t i = start; i < fs->fs_ipg; i++) {
			if (bit_get(inm, (int32_t)i))
				continue;
			if (im->is_ufs2 && i >= cgp->cg_initediblk) {
				uint32_t inopb = (uint32_t)INOPB(fs);
				uint32_t old_i = cgp->cg_initediblk;
				uint32_t new_i = ((i / inopb) + 1) * inopb;
				if (new_i > fs->fs_ipg) new_i = fs->fs_ipg;
				size_t zb = (size_t)(new_i - old_i) * sizeof(struct ufs2_dinode);
				uint8_t *z = calloc(1, zb);
				pwrite_all(im->fd, z, zb, ioff(im, cg * fs->fs_ipg + old_i));
				free(z);
				cgp->cg_initediblk = new_i;
			}
			bit_set(inm, (int32_t)i);
			if (is_dir)
				cgp->cg_cs.cs_ndir++;
			im->cg_dirty = true;
			return cg * fs->fs_ipg + i;
		}
	}
	errno = ENOSPC;
	die("alloc_ino_cg");
	return 0;
}

static void
write_dinode(struct img *im, uint32_t ino, const struct ufs2_dinode *u2)
{
	if (im->is_ufs2) {
		struct ufs2_dinode dp = *u2;
		dp.di_blksize = (uint32_t)im->fs->fs_bsize;
		if (dp.di_mode != 0 && fb_ck(im, CK_INODE)) {
			dp.di_ckhash = 0;
			dp.di_ckhash = calc_crc32c(~0U, &dp, sizeof(dp));
		}
		pwrite_all(im->fd, &dp, sizeof(dp), ioff(im, ino));
	} else {
		struct ufs1_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = u2->di_mode;
		dp.di_nlink = u2->di_nlink;
		dp.di_uid = u2->di_uid;
		dp.di_gid = u2->di_gid;
		dp.di_size = u2->di_size;
		dp.di_blocks = (int32_t)u2->di_blocks;
		dp.di_flags = u2->di_flags;
		dp.di_gen = u2->di_gen;
		dp.di_atime = (int32_t)u2->di_atime;
		dp.di_atimensec = u2->di_atimensec;
		dp.di_mtime = (int32_t)u2->di_mtime;
		dp.di_mtimensec = u2->di_mtimensec;
		dp.di_ctime = (int32_t)u2->di_ctime;
		dp.di_ctimensec = u2->di_ctimensec;
		if (S_ISLNK(u2->di_mode) && u2->di_blocks == 0 && u2->di_size <= 60) {
			memcpy(dp.di_shortlink, u2->di_shortlink, (size_t)u2->di_size);
		} else {
			for (int i = 0; i < UFS_NDADDR; i++)
				dp.di_db[i] = (int32_t)u2->di_db[i];
			for (int i = 0; i < UFS_NIADDR; i++)
				dp.di_ib[i] = (int32_t)u2->di_ib[i];
		}
		pwrite_all(im->fd, &dp, sizeof(dp), ioff(im, ino));
	}
}

static void
write_file_blocks(struct img *im, struct ufs2_dinode *dp, uint32_t pref_cg,
    const uint8_t *data, uint64_t len, uint64_t sparse_prefix_blks)
{
	const struct fs *fs = im->fs;
	uint64_t bsize = (uint64_t)fs->fs_bsize;
	uint64_t nindir = (uint64_t)NINDIR(fs);
	uint64_t total_size = sparse_prefix_blks * bsize + len;
	dp->di_size = total_size;
	uint64_t nblks = (len + bsize - 1) / bsize;
	uint8_t *pad = malloc(bsize);
	uint8_t *ibuf = NULL;
	int64_t ind0 = 0;

	for (uint64_t i = 0; i < nblks; i++) {
		uint64_t lbn = sparse_prefix_blks + i;
		size_t chunk = (size_t)((len - i * bsize < bsize) ? (len - i * bsize) : bsize);
		int32_t nf = fs->fs_frag;
		if (total_size < (uint64_t)UFS_NDADDR * bsize && i == nblks - 1) {
			nf = (int32_t)((chunk + (uint64_t)fs->fs_fsize - 1) /
			    (uint64_t)fs->fs_fsize);
		}
		int64_t f = alloc_frags_cg(im, pref_cg, nf);
		memset(pad, 0, bsize);
		memcpy(pad, data + i * bsize, chunk);
		pwrite_all(im->fd, pad, (size_t)nf * (size_t)fs->fs_fsize, foff(im, f));
		dp->di_blocks += (uint64_t)nf * (uint64_t)(fs->fs_fsize / 512);

		if (lbn < UFS_NDADDR) {
			dp->di_db[lbn] = f;
		} else {
			uint64_t idx = lbn - UFS_NDADDR;
			if (idx >= nindir)
				die("test file too large for single indirect");
			if (ind0 == 0) {
				ind0 = alloc_frags_cg(im, pref_cg, fs->fs_frag);
				ibuf = calloc(1, bsize);
				dp->di_ib[0] = ind0;
				dp->di_blocks += (uint64_t)fs->fs_frag * (uint64_t)(fs->fs_fsize / 512);
			}
			if (im->is_ufs2) {
				memcpy(ibuf + idx * 8, &f, 8);
			} else {
				uint32_t v = (uint32_t)f;
				memcpy(ibuf + idx * 4, &v, 4);
			}
		}
	}
	if (ind0 != 0) {
		pwrite_all(im->fd, ibuf, bsize, foff(im, ind0));
		free(ibuf);
	}
	free(pad);
}

struct dent_in { uint32_t ino; uint8_t type; const char *name; };

static void
write_dir_entries(struct img *im, struct ufs2_dinode *dp, uint32_t pref_cg,
    const struct dent_in *ents, size_t n)
{
	uint8_t buf[DIRBLKSIZ * 4];
	memset(buf, 0, sizeof(buf));
	size_t chunk = 0, pos = 0;
	struct direct *last = NULL;
	for (size_t i = 0; i < n; i++) {
		size_t nl = strlen(ents[i].name);
		size_t need = (8 + nl + 1 + 3) & ~(size_t)3;
		if (pos + need > DIRBLKSIZ) {
			last->d_reclen = (uint16_t)(last->d_reclen + (DIRBLKSIZ - pos));
			chunk++;
			pos = 0;
			last = NULL;
		}
		struct direct *d = (struct direct *)(buf + chunk * DIRBLKSIZ + pos);
		d->d_ino = ents[i].ino;
		d->d_reclen = (uint16_t)need;
		d->d_type = ents[i].type;
		d->d_namlen = (uint8_t)nl;
		memcpy(d->d_name, ents[i].name, nl + 1);
		last = d;
		pos += need;
	}
	if (last)
		last->d_reclen = (uint16_t)(last->d_reclen + (DIRBLKSIZ - pos));
	write_file_blocks(im, dp, pref_cg, buf, (chunk + 1) * DIRBLKSIZ, 0);
}

static void
attach_extattr(struct img *im, struct ufs2_dinode *dp, uint32_t pref_cg,
    const char *attrname, const char *val)
{
	if (!im->is_ufs2)
		return;
	/* Valid BSD UFS2 extattr record: [uint32_t len][uint8_t ns][uint8_t pad][uint8_t nlen][name][0-pad to 8][val][0-pad to 8] */
	uint8_t ebuf[512];
	memset(ebuf, 0, sizeof(ebuf));
	uint8_t nlen = (uint8_t)strlen(attrname);
	size_t vlen = strlen(val);
	size_t hdr = (7 + nlen + 7) & ~(size_t)7;
	size_t total = (hdr + vlen + 7) & ~(size_t)7;
	uint8_t pad = (uint8_t)(total - (hdr + vlen));
	uint32_t rlen = (uint32_t)total;
	memcpy(ebuf, &rlen, 4);
	ebuf[4] = 1; /* EXTATTR_NAMESPACE_USER */
	ebuf[5] = pad;
	ebuf[6] = nlen;
	memcpy(ebuf + 7, attrname, nlen);
	memcpy(ebuf + hdr, val, vlen);

	int32_t nf = 1;
	int64_t f = alloc_frags_cg(im, pref_cg, nf);
	uint8_t *fbuf = calloc(1, (size_t)im->fs->fs_fsize);
	memcpy(fbuf, ebuf, total);
	pwrite_all(im->fd, fbuf, (size_t)im->fs->fs_fsize, foff(im, f));
	free(fbuf);
	dp->di_extb[0] = f;
	dp->di_extsize = (uint32_t)total;
	dp->di_blocks += (uint64_t)(im->fs->fs_fsize / 512);
}

static void
fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
	uint32_t x = seed;
	for (size_t i = 0; i < len; i++) {
		x = x * 1664525U + 1013904223U;
		buf[i] = (uint8_t)(x >> 24);
	}
}

static void
cmd_corrupt(const char *var, const char *path, uint64_t part_ofs, const char *mode)
{
	struct img im;
	img_open(&im, var, path, part_ofs);
	if (strcmp(mode, "dirty") == 0) {
		im.fs->fs_clean = 0;
	} else if (strcmp(mode, "snap") == 0) {
		im.fs->fs_snapinum[0] = 4;
	} else if (strcmp(mode, "wapbl") == 0) {
		im.fs->fs_flags |= (int32_t)NB_FS_DOWAPBL;
	} else if (strcmp(mode, "quota2") == 0) {
		im.fs->fs_flags |= (int32_t)NB_FS_DOQUOTA2;
	} else if (strcmp(mode, "suj") == 0) {
		im.fs->fs_flags |= FS_SUJ;
	} else if (strcmp(mode, "gjournal") == 0) {
		im.fs->fs_flags |= FS_GJOURNAL;
	} else if (strcmp(mode, "indexdirs") == 0) {
		im.fs->fs_flags |= FS_INDEXDIRS;
	} else {
		fprintf(stderr, "unknown corrupt mode %s\n", mode);
		exit(1);
	}
	img_sync_sb(&im, true);
	close(im.fd);
}

int
main(int argc, char **argv)
{
	if (argc == 6 && strcmp(argv[1], "--corrupt") == 0) {
		cmd_corrupt(argv[2], argv[3], strtoull(argv[4], NULL, 10), argv[5]);
		return 0;
	}
	if (argc != 4) {
		fprintf(stderr, "usage: %s <ffsv2|ufs1|ufs2> <img_path> <part_ofs>\n", argv[0]);
		return 1;
	}

	struct img im;
	img_open(&im, argv[1], argv[2], strtoull(argv[3], NULL, 10));

	/* Put some files into the LAST CG so shrinking MUST relocate them! */
	uint32_t last_cg = im.fs->fs_ncg > 1 ? im.fs->fs_ncg - 1 : 0;

	/* Free root inode 2 initial blocks & any .snap inode 3 */
	cg_load(&im, 0);
	struct cg *cg0 = (struct cg *)im.cg_buf;
	uint8_t *inm0 = cg_inosused(cg0);
	uint8_t *bm0 = cg_blksfree(cg0);
	for (uint32_t i = (uint32_t)UFS_ROOTINO; i < im.fs->fs_ipg; i++) {
		if (!bit_get(inm0, (int32_t)i))
			continue;
		int64_t db0 = 0;
		uint16_t mode = 0;
		if (im.is_ufs2) {
			struct ufs2_dinode d;
			pread_all(im.fd, &d, sizeof(d), ioff(&im, i));
			db0 = d.di_db[0];
			mode = d.di_mode;
		} else {
			struct ufs1_dinode d;
			pread_all(im.fd, &d, sizeof(d), ioff(&im, i));
			db0 = (uint32_t)d.di_db[0];
			mode = d.di_mode;
		}
		if (db0 > 0)
			bit_set(bm0, (int32_t)(db0 % im.fs->fs_fpg));
		if (i > (uint32_t)UFS_ROOTINO) {
			if (S_ISDIR(mode) && cg0->cg_cs.cs_ndir > 0)
				cg0->cg_cs.cs_ndir--;
			bit_clr(inm0, (int32_t)i);
			struct ufs2_dinode z;
			memset(&z, 0, sizeof(z));
			write_dinode(&im, i, &z);
		}
		im.cg_dirty = true;
	}

	/* Set volume name, mount point, flags; for NetBSD FFSv2 enable UFS2EA for di_extb */
	memset(im.fs->fs_volname, 0, sizeof(im.fs->fs_volname));
	strlcpy((char *)im.fs->fs_volname, "OPENPARTED_TEST", sizeof(im.fs->fs_volname));
	memset(im.fs->fs_fsmnt, 0, sizeof(im.fs->fs_fsmnt));
	strlcpy((char *)im.fs->fs_fsmnt, "/mnt/bsdtest", sizeof(im.fs->fs_fsmnt));
	im.fs->fs_flags |= FS_ACLS;
	if (im.is_netbsd)
		im.fs->fs_magic = (int32_t)NB_FS_UFS2EA_MAGIC;

	/* 1. Subdirectory "sub" placed in last_cg */
	uint32_t sub_ino = alloc_ino_cg(&im, last_cg, true);
	/* 2. Small fragment file with hardlink (in / and /sub) + extattr/ACL + flags + nsec */
	uint32_t small_ino = alloc_ino_cg(&im, last_cg, false);
	/* 3. Indirect file (~600 KiB) placed in last_cg */
	uint32_t big_ino = alloc_ino_cg(&im, last_cg, false);
	/* 4. Sparse file (16 blocks sparse hole + 3 blocks data) */
	uint32_t sparse_ino = alloc_ino_cg(&im, last_cg, false);
	/* 5. Fast inline symlink */
	uint32_t fastlink_ino = alloc_ino_cg(&im, 0, false);
	/* 6. Long block symlink (> 128 bytes) */
	uint32_t longlink_ino = alloc_ino_cg(&im, last_cg, false);
	/* 7. FIFO + char device */
	uint32_t fifo_ino = alloc_ino_cg(&im, 0, false);
	uint32_t chr_ino = alloc_ino_cg(&im, last_cg, false);

	/* Populate small_ino (nlink = 2: /small.txt and /sub/small_hardlink.txt) */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = S_IFREG | 0640;
		dp.di_nlink = 2;
		dp.di_uid = 1001;
		dp.di_gid = 2002;
		dp.di_flags = 0x00000001; /* UF_NODUMP */
		dp.di_gen = 42;
		dp.di_atime = 1700000001; dp.di_atimensec = 111222333;
		dp.di_mtime = 1700000002; dp.di_mtimensec = 444555666;
		dp.di_ctime = 1700000003; dp.di_ctimensec = 777888999;
		dp.di_birthtime = 1699999999; dp.di_birthnsec = 123456789;
		const char *msg = "Hello BSD SHRINK fragment file with hardlink & extattr!\n";
		write_file_blocks(&im, &dp, last_cg, (const uint8_t *)msg, strlen(msg), 0);
		attach_extattr(&im, &dp, last_cg, "user.openparted.acl", "u::rw-,g::r--,o::---");
		write_dinode(&im, small_ino, &dp);
	}

	/* Populate big_ino (600 KiB pseudo-random data using indirect blocks) */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = S_IFREG | 04755; /* setuid */
		dp.di_nlink = 1;
		dp.di_uid = 0;
		dp.di_gid = 5;
		dp.di_gen = 99;
		dp.di_atime = 1710000000; dp.di_atimensec = 100;
		dp.di_mtime = 1710000100; dp.di_mtimensec = 200;
		dp.di_ctime = 1710000200; dp.di_ctimensec = 300;
		dp.di_birthtime = 1709999000; dp.di_birthnsec = 400;
		size_t blen = 600 * 1024 + 333;
		uint8_t *buf = malloc(blen);
		fill_pattern(buf, blen, 0x13579BDFU);
		write_file_blocks(&im, &dp, last_cg, buf, blen, 0);
		free(buf);
		write_dinode(&im, big_ino, &dp);
	}

	/* Populate sparse_ino (16 full blocks of hole + 40 KiB data) */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = S_IFREG | 0600;
		dp.di_nlink = 1;
		dp.di_uid = 500;
		dp.di_gid = 500;
		dp.di_gen = 77;
		dp.di_atime = 1720000001; dp.di_mtime = 1720000002; dp.di_ctime = 1720000003;
		dp.di_birthtime = 1720000000;
		size_t slen = 40960 + 17;
		uint8_t *buf = malloc(slen);
		fill_pattern(buf, slen, 0xCAFEBABEU);
		write_file_blocks(&im, &dp, last_cg, buf, slen, 16);
		free(buf);
		write_dinode(&im, sparse_ino, &dp);
	}

	/* Populate fastlink_ino */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		const char *tgt = "sub/small_hardlink.txt";
		dp.di_mode = S_IFLNK | 0777;
		dp.di_nlink = 1;
		dp.di_uid = 1001;
		dp.di_gid = 2002;
		dp.di_size = strlen(tgt);
		dp.di_blocks = 0;
		dp.di_gen = 11;
		dp.di_atime = 1701000000; dp.di_mtime = 1701000000; dp.di_ctime = 1701000000;
		memcpy(dp.di_shortlink, tgt, strlen(tgt));
		write_dinode(&im, fastlink_ino, &dp);
	}

	/* Populate longlink_ino (150 bytes -> forces block symlink even on UFS2) */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		char tgt[160];
		memset(tgt, 'a', 150);
		memcpy(tgt, "/very/long/symlink/target/", 26);
		tgt[150] = '\0';
		dp.di_mode = S_IFLNK | 0777;
		dp.di_nlink = 1;
		dp.di_uid = 1001;
		dp.di_gid = 2002;
		dp.di_gen = 12;
		dp.di_atime = 1702000000; dp.di_mtime = 1702000000; dp.di_ctime = 1702000000;
		write_file_blocks(&im, &dp, last_cg, (const uint8_t *)tgt, 150, 0);
		write_dinode(&im, longlink_ino, &dp);
	}

	/* Populate FIFO and char device */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = S_IFIFO | 0660;
		dp.di_nlink = 1;
		dp.di_uid = 10; dp.di_gid = 20; dp.di_gen = 13;
		write_dinode(&im, fifo_ino, &dp);

		memset(&dp, 0, sizeof(dp));
		dp.di_mode = S_IFCHR | 0600;
		dp.di_nlink = 1;
		dp.di_uid = 0; dp.di_gid = 0; dp.di_gen = 14;
		dp.di_db[0] = 0x00020003; /* rdev */
		write_dinode(&im, chr_ino, &dp);
	}

	/* Populate /sub directory (with extattr on UFS2 too!) */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = S_IFDIR | 01755; /* sticky dir */
		dp.di_nlink = 2;
		dp.di_uid = 1001; dp.di_gid = 2002; dp.di_gen = 55;
		dp.di_atime = 1705000000; dp.di_mtime = 1705000001; dp.di_ctime = 1705000002;
		dp.di_birthtime = 1704999999;
		struct dent_in sents[] = {
			{ sub_ino, DT_DIR, "." },
			{ (uint32_t)UFS_ROOTINO, DT_DIR, ".." },
			{ small_ino, DT_REG, "small_hardlink.txt" },
			{ big_ino, DT_REG, "big_indirect.bin" },
			{ sparse_ino, DT_REG, "sparse.bin" },
			{ longlink_ino, DT_LNK, "long_symlink" },
		};
		write_dir_entries(&im, &dp, last_cg, sents, sizeof(sents) / sizeof(sents[0]));
		attach_extattr(&im, &dp, last_cg, "system.posix1e.acl_default", "u::rwx,g::r-x,o::r-x");
		write_dinode(&im, sub_ino, &dp);
	}

	/* Populate root inode 2 */
	{
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = S_IFDIR | 0755;
		dp.di_nlink = 3; /* . + .. + sub/.. */
		dp.di_uid = 0; dp.di_gid = 0; dp.di_gen = 1;
		dp.di_atime = 1700000000; dp.di_mtime = 1700000000; dp.di_ctime = 1700000000;
		dp.di_birthtime = 1690000000;
		struct dent_in rents[] = {
			{ (uint32_t)UFS_ROOTINO, DT_DIR, "." },
			{ (uint32_t)UFS_ROOTINO, DT_DIR, ".." },
			{ sub_ino, DT_DIR, "sub" },
			{ small_ino, DT_REG, "small.txt" },
			{ fastlink_ino, DT_LNK, "fast_symlink" },
			{ fifo_ino, DT_FIFO, "my_fifo" },
			{ chr_ino, DT_CHR, "my_chr" },
		};
		write_dir_entries(&im, &dp, 0, rents, sizeof(rents) / sizeof(rents[0]));
		write_dinode(&im, (uint32_t)UFS_ROOTINO, &dp);
	}

	img_sync_sb(&im, true);
	close(im.fd);
	printf("SEEDED %s OK (ncg=%u last_cg=%u)\n", argv[1], im.fs->fs_ncg, last_cg);
	return 0;
}
