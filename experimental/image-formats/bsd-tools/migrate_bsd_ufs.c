/*
 * Offline BSD UFS1/UFS2/FFSv2 migration and verification tool for OPENParted.
 * Preserves full file data (including sparse holes), directory hierarchy,
 * hardlinks, symlinks, device nodes, permissions, UID/GID, flags, timestamps
 * (including nanosecond precision and UFS2 birthtime), UFS2 extended
 * attributes / ACLs (di_extb), superblock metadata, and FreeBSD CRC32C
 * metadata check-hashes. Fail-closed on dirty FS, snapshots, journals,
 * quotas, or unsupported flags.
 */

#define _BSD_SOURCE

#include <sys/types.h>
#include <sys/param.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <sha2.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ufs/ffs/fs.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ufs/dir.h>

#ifndef S_IFWHT
#define S_IFWHT 0160000
#endif
#ifndef MAXNAMLEN
#define MAXNAMLEN 255
#endif
#define NB_FS_UFS2EA_MAGIC  0x19012038U
#define NB_FS_DOWAPBL       0x00000100U
#define NB_FS_DOQUOTA2      0x00000200U
#define NB_FS_NFS4ACLS      0x00000800U
#define UFS_SF_SNAPSHOT     0x00200000U

#define NB_ALLOWED_FLAGS \
	(FS_DOSOFTDEP | FS_ACLS | FS_MULTILABEL | FS_FLAGS_UPDATED | \
	 FS_TRIM | NB_FS_NFS4ACLS)

#define FB_ALLOWED_FLAGS \
	(FS_DOSOFTDEP | FS_ACLS | FS_MULTILABEL | FS_FLAGS_UPDATED | \
	 FS_NFS4ACLS | FS_METACKHASH | FS_TRIM)

enum ufs_variant {
	VAR_FFSV2 = 0,
	VAR_UFS1 = 1,
	VAR_UFS2 = 2
};

struct ufs_ctx {
	int fd;
	bool rw;
	enum ufs_variant var;
	uint64_t part_ofs;
	uint64_t part_bytes;
	bool is_ufs2;
	uint64_t sb_ofs;
	uint8_t sb_buf[SBLOCKSIZE];
	struct fs *fs;
	struct csum *cs;
	size_t cs_bytes;
	int64_t cg_idx;
	uint8_t *cg_buf;
	bool cg_dirty;
	uint32_t alloc_cg_hint;
};

struct ufs_meta {
	uint16_t mode;
	int16_t nlink;
	uint32_t uid;
	uint32_t gid;
	uint64_t size;
	uint64_t blocks;
	uint32_t flags;
	uint32_t gen;
	int64_t atime;
	int32_t atimensec;
	int64_t mtime;
	int32_t mtimensec;
	int64_t ctime;
	int32_t ctimensec;
	int64_t birthtime;
	int32_t birthnsec;
	uint32_t extsize;
	int64_t db[UFS_NDADDR];
	int64_t ib[UFS_NIADDR];
	int64_t extb[UFS_NXADDR];
	uint8_t fastlink[120];
	bool has_fastlink;
};

struct dir_ent {
	uint32_t ino;
	uint8_t type;
	uint8_t namlen;
	char name[MAXNAMLEN + 1];
};

struct dir_list {
	struct dir_ent *items;
	size_t count;
	size_t cap;
};

struct ino_map_slot {
	uint64_t key;
	uint64_t val;
	bool used;
};

struct ino_map {
	struct ino_map_slot *slots;
	size_t cap;
	size_t count;
};

struct dir_work {
	uint32_t src_ino;
	uint32_t dst_ino;
	uint32_t dst_parent;
};

struct dir_queue {
	struct dir_work *items;
	size_t head;
	size_t tail;
	size_t cap;
};

struct verify_work {
	uint32_t src_ino;
	uint32_t dst_ino;
	char *path;
};

struct verify_queue {
	struct verify_work *items;
	size_t head;
	size_t tail;
	size_t cap;
};

/* ---------- Castagnoli CRC32C (matches FreeBSD calculate_crc32c) ---------- */

static uint32_t crc32c_tab[256];
static bool crc32c_ready = false;

static void
crc32c_init(void)
{
	if (crc32c_ready)
		return;
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int j = 0; j < 8; j++)
			c = (c & 1U) ? (0x82F63B78U ^ (c >> 1)) : (c >> 1);
		crc32c_tab[i] = c;
	}
	crc32c_ready = true;
}

static uint32_t
calc_crc32c(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	crc32c_init();
	for (size_t i = 0; i < len; i++)
		crc = crc32c_tab[(crc ^ p[i]) & 0xffU] ^ (crc >> 8);
	return crc;
}

/* ---------- Low-level I/O helpers ---------- */

static int
pread_aligned_bounce(int fd, void *buf, size_t len, uint64_t off)
{
	const uint64_t align = 4096;
	uint64_t aoff = off & ~(align - 1);
	size_t head = (size_t)(off - aoff);
	size_t alen = (size_t)(((uint64_t)head + len + align - 1) & ~(align - 1));
	uint8_t *tmp = malloc(alen);
	size_t done = 0;

	if (!tmp)
		return -1;
	while (done < alen) {
		ssize_t r = pread(fd, tmp + done, alen - done, (off_t)(aoff + done));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			free(tmp);
			return -1;
		}
		if (r == 0) {
			errno = EIO;
			free(tmp);
			return -1;
		}
		done += (size_t)r;
	}
	memcpy(buf, tmp + head, len);
	free(tmp);
	return 0;
}

static int
pread_full(int fd, void *buf, size_t len, uint64_t off)
{
	uint8_t *p = (uint8_t *)buf;
	while (len > 0) {
		ssize_t r = pread(fd, p, len, (off_t)off);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EINVAL && ((off & 4095ULL) != 0 || (len & 4095U) != 0))
				return pread_aligned_bounce(fd, p, len, off);
			return -1;
		}
		if (r == 0) {
			errno = EIO;
			return -1;
		}
		p += (size_t)r;
		off += (uint64_t)r;
		len -= (size_t)r;
	}
	return 0;
}

static int
pwrite_full(int fd, const void *buf, size_t len, uint64_t off)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t w = pwrite(fd, p, len, (off_t)off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += (size_t)w;
		off += (uint64_t)w;
		len -= (size_t)w;
	}
	return 0;
}

static uint64_t
frag_byte_off(const struct ufs_ctx *ctx, int64_t fragno)
{
	return ctx->part_ofs + (uint64_t)fragno * (uint64_t)ctx->fs->fs_fsize;
}

static uint64_t
frags_to_db(const struct fs *fs, uint64_t nfrags)
{
	return nfrags * (uint64_t)(fs->fs_fsize / 512);
}

static bool
is_fb_ckhash(const struct ufs_ctx *ctx, uint32_t bit)
{
	if (ctx->var == VAR_FFSV2)
		return false;
	if ((ctx->fs->fs_flags & FS_METACKHASH) == 0)
		return false;
	return (ctx->fs->fs_metackhash & bit) != 0;
}

static uint32_t
compute_sb_ckhash(const struct ufs_ctx *ctx)
{
	uint8_t tmp[SBLOCKSIZE];
	struct fs *tfs = (struct fs *)tmp;
	size_t sbsize = (size_t)ctx->fs->fs_sbsize;
	memcpy(tmp, ctx->sb_buf, sbsize);
	tfs->fs_si = NULL;
	tfs->fs_ckhash = 0;
	return calc_crc32c(~0U, tmp, sbsize);
}

static uint32_t
compute_cg_ckhash(const struct fs *fs, const void *cg_buf)
{
	uint8_t *tmp = malloc((size_t)fs->fs_cgsize);
	if (!tmp)
		return 0;
	memcpy(tmp, cg_buf, (size_t)fs->fs_cgsize);
	((struct cg *)tmp)->cg_ckhash = 0;
	uint32_t h = calc_crc32c(~0U, tmp, (size_t)fs->fs_cgsize);
	free(tmp);
	return h;
}

static uint32_t
compute_dinode2_ckhash(const struct ufs2_dinode *dp)
{
	struct ufs2_dinode tmp = *dp;
	tmp.di_ckhash = 0;
	return calc_crc32c(~0U, &tmp, sizeof(tmp));
}

/* ---------- Hash map & queues ---------- */

static int
ino_map_grow(struct ino_map *m, size_t new_cap)
{
	struct ino_map_slot *ns = calloc(new_cap, sizeof(*ns));
	if (!ns)
		return -1;
	for (size_t i = 0; i < m->cap; i++) {
		if (!m->slots[i].used)
			continue;
		size_t idx = (size_t)((m->slots[i].key * 11400714819323198485ULL) >> 32) &
		    (new_cap - 1);
		while (ns[idx].used)
			idx = (idx + 1) & (new_cap - 1);
		ns[idx] = m->slots[i];
	}
	free(m->slots);
	m->slots = ns;
	m->cap = new_cap;
	return 0;
}

static void
ino_map_free(struct ino_map *m)
{
	free(m->slots);
	memset(m, 0, sizeof(*m));
}

static bool
ino_map_get(const struct ino_map *m, uint64_t key, uint64_t *val_out)
{
	if (m->cap == 0)
		return false;
	size_t idx = (size_t)((key * 11400714819323198485ULL) >> 32) & (m->cap - 1);
	while (m->slots[idx].used) {
		if (m->slots[idx].key == key) {
			if (val_out)
				*val_out = m->slots[idx].val;
			return true;
		}
		idx = (idx + 1) & (m->cap - 1);
	}
	return false;
}

static int
ino_map_put(struct ino_map *m, uint64_t key, uint64_t val)
{
	if (m->cap == 0 || (m->count + 1) * 10 >= m->cap * 7) {
		size_t nc = m->cap ? m->cap * 2 : 1024;
		if (ino_map_grow(m, nc) < 0)
			return -1;
	}
	size_t idx = (size_t)((key * 11400714819323198485ULL) >> 32) & (m->cap - 1);
	while (m->slots[idx].used) {
		if (m->slots[idx].key == key) {
			m->slots[idx].val = val;
			return 0;
		}
		idx = (idx + 1) & (m->cap - 1);
	}
	m->slots[idx].key = key;
	m->slots[idx].val = val;
	m->slots[idx].used = true;
	m->count++;
	return 0;
}

static int
dir_queue_push(struct dir_queue *q, struct dir_work w)
{
	if (q->tail == q->cap) {
		size_t nc = q->cap ? q->cap * 2 : 256;
		struct dir_work *ni = realloc(q->items, nc * sizeof(*ni));
		if (!ni)
			return -1;
		q->items = ni;
		q->cap = nc;
	}
	q->items[q->tail++] = w;
	return 0;
}

static int
verify_queue_push(struct verify_queue *q, uint32_t src_ino, uint32_t dst_ino,
    const char *path)
{
	if (q->tail == q->cap) {
		size_t nc = q->cap ? q->cap * 2 : 256;
		struct verify_work *ni = realloc(q->items, nc * sizeof(*ni));
		if (!ni)
			return -1;
		q->items = ni;
		q->cap = nc;
	}
	char *dup = strdup(path);
	if (!dup)
		return -1;
	q->items[q->tail].src_ino = src_ino;
	q->items[q->tail].dst_ino = dst_ino;
	q->items[q->tail].path = dup;
	q->tail++;
	return 0;
}

static void
verify_queue_free(struct verify_queue *q)
{
	for (size_t i = 0; i < q->tail; i++)
		free(q->items[i].path);
	free(q->items);
	memset(q, 0, sizeof(*q));
}

/* ---------- Context open / validation / close ---------- */

static bool
magic_matches_variant(enum ufs_variant var, uint32_t magic)
{
	if (var == VAR_UFS1)
		return magic == FS_UFS1_MAGIC;
	if (var == VAR_UFS2)
		return magic == FS_UFS2_MAGIC;
	return magic == FS_UFS2_MAGIC || magic == NB_FS_UFS2EA_MAGIC;
}

static int
ufs_open(struct ufs_ctx *ctx, enum ufs_variant var, const char *path,
    uint64_t part_ofs, uint64_t part_bytes, bool rw)
{
	static const uint64_t sboffs_ufs2[] = { SBLOCK_UFS2, SBLOCK_PIGGY };
	static const uint64_t sboffs_ufs1[] = { SBLOCK_UFS1, SBLOCK_FLOPPY };

	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = open(path, rw ? O_RDWR : O_RDONLY);
	if (ctx->fd < 0) {
		fprintf(stderr, "open %s failed: %s\n", path, strerror(errno));
		return -1;
	}
	ctx->rw = rw;
	ctx->var = var;
	ctx->part_ofs = part_ofs;
	ctx->cg_idx = -1;

	struct stat st;
	if (fstat(ctx->fd, &st) < 0) {
		fprintf(stderr, "fstat %s failed: %s\n", path, strerror(errno));
		close(ctx->fd);
		return -1;
	}
	if (part_bytes == 0) {
		if ((uint64_t)st.st_size < part_ofs) {
			fprintf(stderr, "partition offset exceeds file size\n");
			close(ctx->fd);
			return -1;
		}
		part_bytes = (uint64_t)st.st_size - part_ofs;
	}
	ctx->part_bytes = part_bytes;

	const uint64_t *offs = (var == VAR_UFS1) ? sboffs_ufs1 : sboffs_ufs2;
	size_t noffs = (var == VAR_UFS1) ? 2 : 2;
	bool found = false;

	for (size_t i = 0; i < noffs; i++) {
		if (offs[i] + SBLOCKSIZE > part_bytes)
			continue;
		if (pread_full(ctx->fd, ctx->sb_buf, SBLOCKSIZE, part_ofs + offs[i]) < 0)
			continue;
		struct fs *fs = (struct fs *)ctx->sb_buf;
		uint32_t magic = (uint32_t)fs->fs_magic;
		if (!magic_matches_variant(var, magic))
			continue;
		if (fs->fs_bsize < 4096 || fs->fs_bsize > 65536 ||
		    (fs->fs_bsize & (fs->fs_bsize - 1)) != 0)
			continue;
		if (fs->fs_fsize < 512 || fs->fs_fsize > fs->fs_bsize ||
		    (fs->fs_fsize & (fs->fs_fsize - 1)) != 0)
			continue;
		if (fs->fs_frag != fs->fs_bsize / fs->fs_fsize ||
		    fs->fs_frag < 1 || fs->fs_frag > MAXFRAG)
			continue;
		if (fs->fs_sbsize < (int32_t)sizeof(struct fs) ||
		    fs->fs_sbsize > SBLOCKSIZE)
			continue;
		if (fs->fs_cgsize <= (int32_t)sizeof(struct cg) ||
		    fs->fs_cgsize > fs->fs_bsize)
			continue;
		if (fs->fs_ncg == 0 || fs->fs_ipg == 0 || fs->fs_fpg <= 0 ||
		    fs->fs_size <= 0)
			continue;
		if ((uint64_t)fs->fs_size * (uint64_t)fs->fs_fsize > part_bytes)
			continue;
		if (var == VAR_UFS1 && fs->fs_sblockloc != 0 &&
		    (uint64_t)fs->fs_sblockloc != offs[i])
			continue;
		if (var != VAR_UFS1 && (uint64_t)fs->fs_sblockloc != offs[i])
			continue;

		ctx->sb_ofs = offs[i];
		ctx->fs = fs;
		ctx->is_ufs2 = (var != VAR_UFS1);
		found = true;
		break;
	}

	if (!found) {
		fprintf(stderr, "valid superblock not found for requested variant\n");
		close(ctx->fd);
		return -1;
	}

	/* Verify FreeBSD superblock check-hash if active */
	if (is_fb_ckhash(ctx, CK_SUPERBLOCK)) {
		uint32_t expect = compute_sb_ckhash(ctx);
		if (ctx->fs->fs_ckhash != expect) {
			fprintf(stderr, "superblock check-hash mismatch (0x%08x != 0x%08x)\n",
			    ctx->fs->fs_ckhash, expect);
			close(ctx->fd);
			return -1;
		}
	}

	/* Load cylinder group summary array */
	size_t min_cs = (size_t)ctx->fs->fs_ncg * sizeof(struct csum);
	if (ctx->fs->fs_cssize < (int32_t)min_cs || ctx->fs->fs_csaddr <= 0) {
		fprintf(stderr, "invalid cylinder group summary geometry\n");
		close(ctx->fd);
		return -1;
	}
	ctx->cs_bytes = (size_t)ctx->fs->fs_cssize;
	ctx->cs = calloc(1, ctx->cs_bytes);
	ctx->cg_buf = malloc((size_t)ctx->fs->fs_cgsize);
	if (!ctx->cs || !ctx->cg_buf) {
		fprintf(stderr, "out of memory\n");
		free(ctx->cs);
		free(ctx->cg_buf);
		close(ctx->fd);
		return -1;
	}
	if (pread_full(ctx->fd, ctx->cs, ctx->cs_bytes,
	    frag_byte_off(ctx, ctx->fs->fs_csaddr)) < 0) {
		fprintf(stderr, "failed reading cylinder group summaries\n");
		free(ctx->cs);
		free(ctx->cg_buf);
		close(ctx->fd);
		return -1;
	}
	return 0;
}

static int
validate_source_sb(const struct ufs_ctx *ctx)
{
	const struct fs *fs = ctx->fs;
	uint32_t flags = (uint32_t)fs->fs_flags;

	if ((fs->fs_clean & 1) == 0) {
		fprintf(stderr, "source filesystem is not marked clean (fs_clean=%d)\n",
		    fs->fs_clean);
		return -1;
	}
	if ((flags & FS_UNCLEAN) != 0 || (flags & FS_NEEDSFSCK) != 0) {
		fprintf(stderr, "source filesystem requires fsck (fs_flags=0x%x)\n", flags);
		return -1;
	}
	for (int i = 0; i < FSMAXSNAP; i++) {
		if (fs->fs_snapinum[i] != 0) {
			fprintf(stderr, "source filesystem has active snapshots (inode %u)\n",
			    fs->fs_snapinum[i]);
			return -1;
		}
	}
	if (ctx->is_ufs2 && (fs->fs_pendingblocks != 0 || fs->fs_pendinginodes != 0)) {
		fprintf(stderr, "source filesystem has pending blocks/inodes\n");
		return -1;
	}

	if (ctx->var == VAR_FFSV2) {
		if ((flags & NB_FS_DOWAPBL) != 0) {
			fprintf(stderr, "unsupported NetBSD WAPBL journal (FS_DOWAPBL)\n");
			return -1;
		}
		if ((flags & NB_FS_DOQUOTA2) != 0) {
			fprintf(stderr, "unsupported NetBSD in-FS quotas (FS_DOQUOTA2)\n");
			return -1;
		}
		if ((flags & ~NB_ALLOWED_FLAGS) != 0) {
			fprintf(stderr, "unsupported NetBSD filesystem flags: 0x%x\n",
			    flags & ~NB_ALLOWED_FLAGS);
			return -1;
		}
	} else {
		if ((flags & FS_SUJ) != 0) {
			fprintf(stderr, "unsupported FreeBSD SU+J journal (FS_SUJ)\n");
			return -1;
		}
		if ((flags & FS_GJOURNAL) != 0) {
			fprintf(stderr, "unsupported FreeBSD gjournal (FS_GJOURNAL)\n");
			return -1;
		}
		if ((flags & FS_INDEXDIRS) != 0) {
			fprintf(stderr, "unsupported FreeBSD indexed directories (FS_INDEXDIRS)\n");
			return -1;
		}
		if ((flags & ~FB_ALLOWED_FLAGS) != 0) {
			fprintf(stderr, "unsupported FreeBSD filesystem flags: 0x%x\n",
			    flags & ~FB_ALLOWED_FLAGS);
			return -1;
		}
		if ((flags & FS_METACKHASH) != 0 &&
		    (fs->fs_metackhash & ~CK_SUPPORTED) != 0) {
			fprintf(stderr, "unsupported FreeBSD metackhash bits: 0x%x\n",
			    fs->fs_metackhash);
			return -1;
		}
	}
	return 0;
}

/* ---------- Cylinder group cache & bitmap rebuild ---------- */

static inline bool
bit_isset(const uint8_t *bm, int32_t bit)
{
	return (bm[bit >> 3] & (1U << (bit & 7))) != 0;
}

static inline void
bit_set(uint8_t *bm, int32_t bit)
{
	bm[bit >> 3] |= (uint8_t)(1U << (bit & 7));
}

static inline void
bit_clr(uint8_t *bm, int32_t bit)
{
	bm[bit >> 3] &= (uint8_t)~(1U << (bit & 7));
}

static void
cg_recompute_summaries(struct ufs_ctx *ctx, struct cg *cgp)
{
	const struct fs *fs = ctx->fs;
	const uint8_t *blksfree = cg_blksfree(cgp);
	const uint8_t *inosused = cg_inosused(cgp);
	int32_t frag = fs->fs_frag;
	int32_t ndblk = cgp->cg_ndblk;
	int32_t nblks = ndblk / frag;

	int32_t nifree = 0;
	for (uint32_t i = 0; i < fs->fs_ipg; i++) {
		if (!bit_isset(inosused, (int32_t)i))
			nifree++;
	}

	memset(cgp->cg_frsum, 0, sizeof(cgp->cg_frsum));
	int32_t nbfree = 0;
	int32_t nffree = 0;

	uint8_t *cfree = NULL;
	int32_t *csum = NULL;
	if (fs->fs_contigsumsize > 0) {
		cfree = cg_clustersfree(cgp);
		csum = cg_clustersum(cgp);
		memset(cfree, 0, (size_t)((nblks + 7) / 8));
		for (int32_t i = 1; i <= fs->fs_contigsumsize; i++)
			csum[i] = 0;
	}

	int32_t run_clusters = 0;
	for (int32_t b = 0; b < nblks; b++) {
		int32_t base = b * frag;
		bool all_free = true;
		for (int32_t f = 0; f < frag; f++) {
			if (!bit_isset(blksfree, base + f)) {
				all_free = false;
				break;
			}
		}
		if (all_free) {
			nbfree++;
			if (cfree) {
				bit_set(cfree, b);
				run_clusters++;
			}
		} else {
			if (cfree && run_clusters > 0) {
				int32_t bucket = run_clusters > fs->fs_contigsumsize ?
				    fs->fs_contigsumsize : run_clusters;
				csum[bucket]++;
				run_clusters = 0;
			}
			int32_t f = 0;
			while (f < frag) {
				if (!bit_isset(blksfree, base + f)) {
					f++;
					continue;
				}
				int32_t r = 0;
				while (f + r < frag && bit_isset(blksfree, base + f + r))
					r++;
				cgp->cg_frsum[r]++;
				nffree += r;
				f += r;
			}
		}
	}
	if (cfree && run_clusters > 0) {
		int32_t bucket = run_clusters > fs->fs_contigsumsize ?
		    fs->fs_contigsumsize : run_clusters;
		csum[bucket]++;
	}
	/* Trailing partial block at end of last CG, if any */
	int32_t rem_start = nblks * frag;
	if (rem_start < ndblk) {
		int32_t f = rem_start;
		while (f < ndblk) {
			if (!bit_isset(blksfree, f)) {
				f++;
				continue;
			}
			int32_t r = 0;
			while (f + r < ndblk && bit_isset(blksfree, f + r))
				r++;
			if (r < MAXFRAG)
				cgp->cg_frsum[r]++;
			nffree += r;
			f += r;
		}
	}

	cgp->cg_cs.cs_nifree = nifree;
	cgp->cg_cs.cs_nbfree = nbfree;
	cgp->cg_cs.cs_nffree = nffree;
	ctx->cs[cgp->cg_cgx] = cgp->cg_cs;
}

static int
cg_flush(struct ufs_ctx *ctx)
{
	if (!ctx->cg_dirty || ctx->cg_idx < 0)
		return 0;
	struct cg *cgp = (struct cg *)ctx->cg_buf;
	cg_recompute_summaries(ctx, cgp);
	if (is_fb_ckhash(ctx, CK_CYLGRP))
		cgp->cg_ckhash = compute_cg_ckhash(ctx->fs, cgp);
	uint64_t off = frag_byte_off(ctx, cgtod(ctx->fs, ctx->cg_idx));
	if (pwrite_full(ctx->fd, ctx->cg_buf, (size_t)ctx->fs->fs_cgsize, off) < 0) {
		fprintf(stderr, "failed writing cg %" PRId64 ": %s\n", ctx->cg_idx, strerror(errno));
		return -1;
	}
	ctx->cg_dirty = false;
	return 0;
}

static int
cg_load(struct ufs_ctx *ctx, uint32_t cg)
{
	if (cg >= ctx->fs->fs_ncg) {
		fprintf(stderr, "cg index out of range: %u\n", cg);
		return -1;
	}
	if (ctx->cg_idx == (int64_t)cg)
		return 0;
	if (cg_flush(ctx) < 0)
		return -1;
	uint64_t off = frag_byte_off(ctx, cgtod(ctx->fs, cg));
	if (pread_full(ctx->fd, ctx->cg_buf, (size_t)ctx->fs->fs_cgsize, off) < 0) {
		fprintf(stderr, "failed reading cg %u: %s\n", cg, strerror(errno));
		return -1;
	}
	struct cg *cgp = (struct cg *)ctx->cg_buf;
	if (cgp->cg_magic != CG_MAGIC || cgp->cg_cgx != cg) {
		fprintf(stderr, "corrupt cylinder group %u (magic=0x%x cgx=%u)\n",
		    cg, cgp->cg_magic, cgp->cg_cgx);
		return -1;
	}
	if (is_fb_ckhash(ctx, CK_CYLGRP)) {
		uint32_t expect = compute_cg_ckhash(ctx->fs, cgp);
		if (cgp->cg_ckhash != expect) {
			fprintf(stderr, "cg %u check-hash mismatch (0x%08x != 0x%08x)\n",
			    cg, cgp->cg_ckhash, expect);
			return -1;
		}
	}
	ctx->cg_idx = cg;
	ctx->cg_dirty = false;
	return 0;
}

static void
ufs_close(struct ufs_ctx *ctx)
{
	if (ctx->fd >= 0)
		close(ctx->fd);
	free(ctx->cs);
	free(ctx->cg_buf);
	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = -1;
}

/* ---------- Dinode read / write ---------- */

static uint64_t
inode_byte_off(const struct ufs_ctx *ctx, uint32_t ino)
{
	const struct fs *fs = ctx->fs;
	int64_t fsba = ino_to_fsba(fs, ino);
	int64_t fsbo = ino_to_fsbo(fs, ino);
	size_t dsz = ctx->is_ufs2 ? sizeof(struct ufs2_dinode) : sizeof(struct ufs1_dinode);
	return frag_byte_off(ctx, fsba) + (uint64_t)fsbo * dsz;
}

static int
read_inode(const struct ufs_ctx *ctx, uint32_t ino, struct ufs_meta *m)
{
	const struct fs *fs = ctx->fs;
	if (ino < UFS_ROOTINO || ino >= (uint64_t)fs->fs_ncg * (uint64_t)fs->fs_ipg) {
		fprintf(stderr, "inode %u out of range\n", ino);
		return -1;
	}
	memset(m, 0, sizeof(*m));
	uint64_t off = inode_byte_off(ctx, ino);

	if (ctx->is_ufs2) {
		struct ufs2_dinode dp;
		if (pread_full(ctx->fd, &dp, sizeof(dp), off) < 0)
			return -1;
		if (dp.di_mode != 0 && is_fb_ckhash(ctx, CK_INODE)) {
			uint32_t expect = compute_dinode2_ckhash(&dp);
			if (dp.di_ckhash != expect) {
				fprintf(stderr, "inode %u check-hash mismatch\n", ino);
				return -1;
			}
		}
		m->mode = dp.di_mode;
		m->nlink = dp.di_nlink;
		m->uid = dp.di_uid;
		m->gid = dp.di_gid;
		m->size = dp.di_size;
		m->blocks = dp.di_blocks;
		m->flags = dp.di_flags;
		m->gen = dp.di_gen;
		m->atime = dp.di_atime;
		m->atimensec = dp.di_atimensec;
		m->mtime = dp.di_mtime;
		m->mtimensec = dp.di_mtimensec;
		m->ctime = dp.di_ctime;
		m->ctimensec = dp.di_ctimensec;
		m->birthtime = dp.di_birthtime;
		m->birthnsec = dp.di_birthnsec;
		m->extsize = dp.di_extsize;
		for (int i = 0; i < UFS_NDADDR; i++)
			m->db[i] = dp.di_db[i];
		for (int i = 0; i < UFS_NIADDR; i++)
			m->ib[i] = dp.di_ib[i];
		for (int i = 0; i < UFS_NXADDR; i++)
			m->extb[i] = dp.di_extb[i];
		if (S_ISLNK(m->mode) && m->blocks == 0 &&
		    m->size <= (uint64_t)fs->fs_maxsymlinklen && m->size <= sizeof(m->fastlink)) {
			memcpy(m->fastlink, dp.di_shortlink, (size_t)m->size);
			m->has_fastlink = true;
		}
	} else {
		struct ufs1_dinode dp;
		if (pread_full(ctx->fd, &dp, sizeof(dp), off) < 0)
			return -1;
		m->mode = dp.di_mode;
		m->nlink = dp.di_nlink;
		m->uid = dp.di_uid;
		m->gid = dp.di_gid;
		m->size = dp.di_size;
		m->blocks = (uint32_t)dp.di_blocks;
		m->flags = dp.di_flags;
		m->gen = dp.di_gen;
		m->atime = dp.di_atime;
		m->atimensec = dp.di_atimensec;
		m->mtime = dp.di_mtime;
		m->mtimensec = dp.di_mtimensec;
		m->ctime = dp.di_ctime;
		m->ctimensec = dp.di_ctimensec;
		for (int i = 0; i < UFS_NDADDR; i++)
			m->db[i] = (uint32_t)dp.di_db[i];
		for (int i = 0; i < UFS_NIADDR; i++)
			m->ib[i] = (uint32_t)dp.di_ib[i];
		if (S_ISLNK(m->mode) && m->blocks == 0 &&
		    m->size <= (uint64_t)fs->fs_maxsymlinklen && m->size <= 60) {
			memcpy(m->fastlink, dp.di_shortlink, (size_t)m->size);
			m->has_fastlink = true;
		}
	}
	return 0;
}

static int
write_inode(const struct ufs_ctx *ctx, uint32_t ino, const struct ufs_meta *m)
{
	uint64_t off = inode_byte_off(ctx, ino);
	if (ctx->is_ufs2) {
		struct ufs2_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = m->mode;
		dp.di_nlink = m->nlink;
		dp.di_uid = m->uid;
		dp.di_gid = m->gid;
		dp.di_blksize = (uint32_t)ctx->fs->fs_bsize;
		dp.di_size = m->size;
		dp.di_blocks = m->blocks;
		dp.di_flags = m->flags;
		dp.di_gen = m->gen;
		dp.di_atime = m->atime;
		dp.di_atimensec = m->atimensec;
		dp.di_mtime = m->mtime;
		dp.di_mtimensec = m->mtimensec;
		dp.di_ctime = m->ctime;
		dp.di_ctimensec = m->ctimensec;
		dp.di_birthtime = m->birthtime;
		dp.di_birthnsec = m->birthnsec;
		dp.di_extsize = m->extsize;
		if (m->has_fastlink) {
			memcpy(dp.di_shortlink, m->fastlink, (size_t)m->size);
		} else {
			for (int i = 0; i < UFS_NDADDR; i++)
				dp.di_db[i] = m->db[i];
			for (int i = 0; i < UFS_NIADDR; i++)
				dp.di_ib[i] = m->ib[i];
		}
		for (int i = 0; i < UFS_NXADDR; i++)
			dp.di_extb[i] = m->extb[i];
		if (dp.di_mode != 0 && is_fb_ckhash(ctx, CK_INODE))
			dp.di_ckhash = compute_dinode2_ckhash(&dp);
		return pwrite_full(ctx->fd, &dp, sizeof(dp), off);
	} else {
		struct ufs1_dinode dp;
		memset(&dp, 0, sizeof(dp));
		dp.di_mode = m->mode;
		dp.di_nlink = m->nlink;
		dp.di_uid = m->uid;
		dp.di_gid = m->gid;
		dp.di_size = m->size;
		dp.di_blocks = (int32_t)m->blocks;
		dp.di_flags = m->flags;
		dp.di_gen = m->gen;
		dp.di_atime = (int32_t)m->atime;
		dp.di_atimensec = m->atimensec;
		dp.di_mtime = (int32_t)m->mtime;
		dp.di_mtimensec = m->mtimensec;
		dp.di_ctime = (int32_t)m->ctime;
		dp.di_ctimensec = m->ctimensec;
		if (m->has_fastlink) {
			memcpy(dp.di_shortlink, m->fastlink, (size_t)m->size);
		} else {
			for (int i = 0; i < UFS_NDADDR; i++)
				dp.di_db[i] = (int32_t)m->db[i];
			for (int i = 0; i < UFS_NIADDR; i++)
				dp.di_ib[i] = (int32_t)m->ib[i];
		}
		return pwrite_full(ctx->fd, &dp, sizeof(dp), off);
	}
}

/* ---------- Block & inode allocator / deallocator ---------- */

static int
free_frags(struct ufs_ctx *ctx, int64_t fragno, int32_t nfrags)
{
	const struct fs *fs = ctx->fs;
	if (fragno <= 0 || nfrags <= 0 || nfrags > fs->fs_frag)
		return -1;
	uint32_t cg = (uint32_t)(fragno / fs->fs_fpg);
	int32_t foff = (int32_t)(fragno % fs->fs_fpg);
	if (cg_load(ctx, cg) < 0)
		return -1;
	struct cg *cgp = (struct cg *)ctx->cg_buf;
	uint8_t *bm = cg_blksfree(cgp);
	for (int32_t i = 0; i < nfrags; i++)
		bit_set(bm, foff + i);
	ctx->cg_dirty = true;
	return 0;
}

static int64_t
alloc_frags(struct ufs_ctx *ctx, int32_t nfrags)
{
	const struct fs *fs = ctx->fs;
	int32_t frag = fs->fs_frag;
	if (nfrags <= 0 || nfrags > frag)
		return -1;

	for (uint32_t pass = 0; pass < fs->fs_ncg; pass++) {
		uint32_t cg = (ctx->alloc_cg_hint + pass) % fs->fs_ncg;
		/* Quick skip using summary when not currently loaded */
		if ((int64_t)cg != ctx->cg_idx) {
			if (nfrags == frag && ctx->cs[cg].cs_nbfree <= 0)
				continue;
			if (nfrags < frag &&
			    ctx->cs[cg].cs_nbfree <= 0 && ctx->cs[cg].cs_nffree < nfrags)
				continue;
		}
		if (cg_load(ctx, cg) < 0)
			return -1;
		struct cg *cgp = (struct cg *)ctx->cg_buf;
		uint8_t *bm = cg_blksfree(cgp);
		int32_t nblks = cgp->cg_ndblk / frag;

		if (nfrags < frag) {
			/* Prefer an existing partial block with a free run >= nfrags */
			int32_t best_pos = -1;
			int32_t best_run = frag + 1;
			for (int32_t b = 0; b < nblks; b++) {
				int32_t base = b * frag;
				int32_t cnt = 0;
				for (int32_t f = 0; f < frag; f++)
					if (bit_isset(bm, base + f))
						cnt++;
				if (cnt == 0 || cnt == frag || cnt < nfrags)
					continue;
				int32_t f = 0;
				while (f < frag) {
					if (!bit_isset(bm, base + f)) {
						f++;
						continue;
					}
					int32_t r = 0;
					while (f + r < frag && bit_isset(bm, base + f + r))
						r++;
					if (r >= nfrags && r < best_run) {
						best_run = r;
						best_pos = base + f;
						if (r == nfrags)
							break;
					}
					f += r;
				}
				if (best_run == nfrags)
					break;
			}
			if (best_pos >= 0) {
				for (int32_t i = 0; i < nfrags; i++)
					bit_clr(bm, best_pos + i);
				ctx->cg_dirty = true;
				ctx->alloc_cg_hint = cg;
				return cgbase(fs, cg) + best_pos;
			}
		}

		/* Allocate a full block (or split a full block for nfrags < frag) */
		for (int32_t b = 0; b < nblks; b++) {
			int32_t base = b * frag;
			bool all_free = true;
			for (int32_t f = 0; f < frag; f++) {
				if (!bit_isset(bm, base + f)) {
					all_free = false;
					break;
				}
			}
			if (all_free) {
				for (int32_t i = 0; i < nfrags; i++)
					bit_clr(bm, base + i);
				ctx->cg_dirty = true;
				ctx->alloc_cg_hint = cg;
				return cgbase(fs, cg) + base;
			}
		}
	}
	errno = ENOSPC;
	return -1;
}

static int64_t
alloc_inode(struct ufs_ctx *ctx, bool is_dir)
{
	const struct fs *fs = ctx->fs;
	for (uint32_t pass = 0; pass < fs->fs_ncg; pass++) {
		uint32_t cg = (ctx->alloc_cg_hint + pass) % fs->fs_ncg;
		if ((int64_t)cg != ctx->cg_idx && ctx->cs[cg].cs_nifree <= 0)
			continue;
		if (cg_load(ctx, cg) < 0)
			return -1;
		struct cg *cgp = (struct cg *)ctx->cg_buf;
		uint8_t *im = cg_inosused(cgp);
		uint32_t start = (cg == 0) ? (uint32_t)UFS_ROOTINO + 1 : 0;
		for (uint32_t i = start; i < fs->fs_ipg; i++) {
			if (bit_isset(im, (int32_t)i))
				continue;
			if (ctx->is_ufs2 && i >= cgp->cg_initediblk) {
				uint32_t inopb = (uint32_t)INOPB(fs);
				uint32_t old_init = cgp->cg_initediblk;
				uint32_t new_init = ((i / inopb) + 1) * inopb;
				if (new_init > fs->fs_ipg)
					new_init = fs->fs_ipg;
				size_t zbytes = (size_t)(new_init - old_init) *
				    sizeof(struct ufs2_dinode);
				uint8_t *zbuf = calloc(1, zbytes);
				if (!zbuf)
					return -1;
				uint64_t zoff = inode_byte_off(ctx,
				    (uint32_t)cg * (uint32_t)fs->fs_ipg + (uint32_t)old_init);
				int rc = pwrite_full(ctx->fd, zbuf, zbytes, zoff);
				free(zbuf);
				if (rc < 0)
					return -1;
				cgp->cg_initediblk = new_init;
			}
			bit_set(im, (int32_t)i);
			if (is_dir)
				cgp->cg_cs.cs_ndir++;
			ctx->cg_dirty = true;
			ctx->alloc_cg_hint = cg;
			return (int64_t)cg * (int64_t)fs->fs_ipg + i;
		}
	}
	errno = ENOSPC;
	return -1;
}

static int
reset_fresh_dst(struct ufs_ctx *ctx)
{
	const struct fs *fs = ctx->fs;
	if (cg_load(ctx, 0) < 0)
		return -1;
	struct cg *cgp = (struct cg *)ctx->cg_buf;
	uint8_t *im = cg_inosused(cgp);

	/* Free root inode 2's initial data blocks and any extra newfs inodes (e.g. .snap) */
	for (uint32_t i = (uint32_t)UFS_ROOTINO; i < fs->fs_ipg; i++) {
		if (!bit_isset(im, i))
			continue;
		struct ufs_meta m;
		if (read_inode(ctx, (uint32_t)i, &m) < 0)
			return -1;
		for (int d = 0; d < UFS_NDADDR; d++) {
			if (m.db[d] == 0)
				continue;
			int32_t nf = fs->fs_frag;
			if (m.size < (uint64_t)UFS_NDADDR * (uint64_t)fs->fs_bsize &&
			    (uint64_t)d == (m.size > 0 ? (m.size - 1) / (uint64_t)fs->fs_bsize : 0)) {
				uint64_t rem = m.size - (uint64_t)d * (uint64_t)fs->fs_bsize;
				nf = (int32_t)((rem + (uint64_t)fs->fs_fsize - 1) /
				    (uint64_t)fs->fs_fsize);
				if (nf < 1)
					nf = 1;
			}
			if (free_frags(ctx, m.db[d], nf) < 0)
				return -1;
		}
		if (i > (uint32_t)UFS_ROOTINO) {
			if (S_ISDIR(m.mode) && cgp->cg_cs.cs_ndir > 0)
				cgp->cg_cs.cs_ndir--;
			bit_clr(im, (int32_t)i);
			struct ufs_meta z;
			memset(&z, 0, sizeof(z));
			if (write_inode(ctx, (uint32_t)i, &z) < 0)
				return -1;
			ctx->cg_dirty = true;
		}
	}
	return 0;
}

/* ---------- Block tree read & write (direct + 1/2/3 indirect) ---------- */

static int64_t
indir_entry_get(const struct ufs_ctx *ctx, const uint8_t *buf, uint64_t idx)
{
	if (ctx->is_ufs2) {
		int64_t v;
		memcpy(&v, buf + idx * 8, 8);
		return v;
	} else {
		uint32_t v;
		memcpy(&v, buf + idx * 4, 4);
		return (int64_t)v;
	}
}

static void
indir_entry_set(const struct ufs_ctx *ctx, uint8_t *buf, uint64_t idx, int64_t val)
{
	if (ctx->is_ufs2) {
		memcpy(buf + idx * 8, &val, 8);
	} else {
		uint32_t v = (uint32_t)val;
		memcpy(buf + idx * 4, &v, 4);
	}
}

static int
resolve_lbn_read(const struct ufs_ctx *ctx, const struct ufs_meta *m,
    uint64_t lbn, int64_t *frag_out, int32_t *nfrags_out, uint64_t *skip_out)
{
	const struct fs *fs = ctx->fs;
	uint64_t bsize = (uint64_t)fs->fs_bsize;
	uint64_t nindir = (uint64_t)NINDIR(fs);

	*frag_out = 0;
	*nfrags_out = fs->fs_frag;
	if (skip_out)
		*skip_out = 1;

	if (lbn < UFS_NDADDR) {
		*frag_out = m->db[lbn];
		if (m->size < (uint64_t)UFS_NDADDR * bsize && m->size > 0 &&
		    lbn == (m->size - 1) / bsize) {
			uint64_t rem = m->size - lbn * bsize;
			*nfrags_out = (int32_t)((rem + (uint64_t)fs->fs_fsize - 1) /
			    (uint64_t)fs->fs_fsize);
		}
		return 0;
	}

	uint64_t rel = lbn - UFS_NDADDR;
	int level;
	uint64_t span[3];
	span[0] = nindir;
	span[1] = nindir * nindir;
	span[2] = span[1] * nindir;

	if (rel < span[0]) {
		level = 0;
	} else if (rel < span[0] + span[1]) {
		level = 1;
		rel -= span[0];
	} else if (rel < span[0] + span[1] + span[2]) {
		level = 2;
		rel -= span[0] + span[1];
	} else {
		fprintf(stderr, "logical block %" PRIu64 " exceeds triple indirect limit\n", lbn);
		return -1;
	}

	int64_t cur = m->ib[level];
	if (cur == 0) {
		if (skip_out) {
			uint64_t sub = (level == 0) ? span[0] : (level == 1) ? span[1] : span[2];
			*skip_out = sub - rel;
		}
		return 0;
	}

	uint8_t *ibuf = malloc(bsize);
	if (!ibuf)
		return -1;

	uint64_t stride = (level == 0) ? 1 : (level == 1) ? nindir : span[1];
	for (int depth = level; depth >= 0; depth--) {
		if (pread_full(ctx->fd, ibuf, bsize, frag_byte_off(ctx, cur)) < 0) {
			free(ibuf);
			return -1;
		}
		uint64_t idx = rel / stride;
		rel %= stride;
		cur = indir_entry_get(ctx, ibuf, idx);
		if (cur == 0) {
			if (skip_out)
				*skip_out = stride - rel;
			free(ibuf);
			return 0;
		}
		if (depth > 0)
			stride /= nindir;
	}

	free(ibuf);
	*frag_out = cur;
	return 0;
}

static int
read_logical_range(const struct ufs_ctx *ctx, const struct ufs_meta *m,
    uint64_t off, uint8_t *dst_buf, size_t len, bool *all_hole_out)
{
	const struct fs *fs = ctx->fs;
	uint64_t bsize = (uint64_t)fs->fs_bsize;
	uint8_t *blk = NULL;
	bool all_hole = true;

	memset(dst_buf, 0, len);
	while (len > 0) {
		uint64_t lbn = off / bsize;
		uint64_t boff = off % bsize;
		size_t chunk = (size_t)((bsize - boff < len) ? (bsize - boff) : len);

		int64_t fragno = 0;
		int32_t nfrags = 0;
		if (resolve_lbn_read(ctx, m, lbn, &fragno, &nfrags, NULL) < 0) {
			free(blk);
			return -1;
		}
		if (fragno != 0) {
			all_hole = false;
			if (!blk) {
				blk = malloc(bsize);
				if (!blk)
					return -1;
			}
			size_t rbytes = (size_t)nfrags * (size_t)fs->fs_fsize;
			if (rbytes < bsize)
				memset(blk + rbytes, 0, bsize - rbytes);
			if (pread_full(ctx->fd, blk, rbytes, frag_byte_off(ctx, fragno)) < 0) {
				free(blk);
				return -1;
			}
			memcpy(dst_buf, blk + boff, chunk);
		}
		off += chunk;
		dst_buf += chunk;
		len -= chunk;
	}
	free(blk);
	if (all_hole_out)
		*all_hole_out = all_hole;
	return 0;
}

static int
write_lbn_data(struct ufs_ctx *ctx, struct ufs_meta *m, uint64_t lbn,
    const uint8_t *data, int32_t nfrags)
{
	const struct fs *fs = ctx->fs;
	uint64_t bsize = (uint64_t)fs->fs_bsize;
	uint64_t nindir = (uint64_t)NINDIR(fs);

	int64_t dfrag = alloc_frags(ctx, nfrags);
	if (dfrag < 0)
		return -1;
	size_t wbytes = (size_t)nfrags * (size_t)fs->fs_fsize;
	if (pwrite_full(ctx->fd, data, wbytes, frag_byte_off(ctx, dfrag)) < 0)
		return -1;
	m->blocks += frags_to_db(fs, (uint64_t)nfrags);

	if (lbn < UFS_NDADDR) {
		m->db[lbn] = dfrag;
		return 0;
	}

	uint64_t rel = lbn - UFS_NDADDR;
	uint64_t span0 = nindir;
	uint64_t span1 = nindir * nindir;
	uint64_t span2 = span1 * nindir;
	int level;

	if (rel < span0) {
		level = 0;
	} else if (rel < span0 + span1) {
		level = 1;
		rel -= span0;
	} else if (rel < span0 + span1 + span2) {
		level = 2;
		rel -= span0 + span1;
	} else {
		fprintf(stderr, "target logical block %" PRIu64 " exceeds limit\n", lbn);
		return -1;
	}

	uint8_t *ibuf = malloc(bsize);
	if (!ibuf)
		return -1;

	if (m->ib[level] == 0) {
		int64_t nf = alloc_frags(ctx, fs->fs_frag);
		if (nf < 0) {
			free(ibuf);
			return -1;
		}
		memset(ibuf, 0, bsize);
		if (pwrite_full(ctx->fd, ibuf, bsize, frag_byte_off(ctx, nf)) < 0) {
			free(ibuf);
			return -1;
		}
		m->ib[level] = nf;
		m->blocks += frags_to_db(fs, (uint64_t)fs->fs_frag);
	}

	int64_t cur = m->ib[level];
	uint64_t stride = (level == 0) ? 1 : (level == 1) ? nindir : span1;
	for (int depth = level; depth >= 0; depth--) {
		if (pread_full(ctx->fd, ibuf, bsize, frag_byte_off(ctx, cur)) < 0) {
			free(ibuf);
			return -1;
		}
		uint64_t idx = rel / stride;
		rel %= stride;
		if (depth == 0) {
			indir_entry_set(ctx, ibuf, idx, dfrag);
			if (pwrite_full(ctx->fd, ibuf, bsize, frag_byte_off(ctx, cur)) < 0) {
				free(ibuf);
				return -1;
			}
		} else {
			int64_t nxt = indir_entry_get(ctx, ibuf, idx);
			if (nxt == 0) {
				nxt = alloc_frags(ctx, fs->fs_frag);
				if (nxt < 0) {
					free(ibuf);
					return -1;
				}
				uint8_t *zbuf = calloc(1, bsize);
				if (!zbuf) {
					free(ibuf);
					return -1;
				}
				int rc = pwrite_full(ctx->fd, zbuf, bsize,
				    frag_byte_off(ctx, nxt));
				free(zbuf);
				if (rc < 0) {
					free(ibuf);
					return -1;
				}
				m->blocks += frags_to_db(fs, (uint64_t)fs->fs_frag);
				indir_entry_set(ctx, ibuf, idx, nxt);
				if (pwrite_full(ctx->fd, ibuf, bsize,
				    frag_byte_off(ctx, cur)) < 0) {
					free(ibuf);
					return -1;
				}
			}
			cur = nxt;
			stride /= nindir;
		}
	}

	free(ibuf);
	return 0;
}

static int
write_buffer_as_data(struct ufs_ctx *ctx, struct ufs_meta *m,
    const uint8_t *buf, uint64_t size)
{
	const struct fs *fs = ctx->fs;
	uint64_t bsize = (uint64_t)fs->fs_bsize;
	uint64_t nblks = (size + bsize - 1) / bsize;
	uint8_t *pad = malloc(bsize);
	if (!pad)
		return -1;

	for (uint64_t lbn = 0; lbn < nblks; lbn++) {
		uint64_t off = lbn * bsize;
		size_t chunk = (size_t)((size - off < bsize) ? (size - off) : bsize);
		int32_t nf = fs->fs_frag;
		if (size < (uint64_t)UFS_NDADDR * bsize && lbn == nblks - 1) {
			nf = (int32_t)((chunk + (uint64_t)fs->fs_fsize - 1) /
			    (uint64_t)fs->fs_fsize);
		}
		memset(pad, 0, bsize);
		memcpy(pad, buf + off, chunk);
		if (write_lbn_data(ctx, m, lbn, pad, nf) < 0) {
			free(pad);
			return -1;
		}
	}
	free(pad);
	return 0;
}

/* ---------- Extended attributes / ACLs (di_extb) ---------- */

static int
read_extattrs(const struct ufs_ctx *ctx, const struct ufs_meta *m,
    uint8_t **buf_out)
{
	*buf_out = NULL;
	if (!ctx->is_ufs2 || m->extsize == 0)
		return 0;
	const struct fs *fs = ctx->fs;
	uint64_t bsize = (uint64_t)fs->fs_bsize;
	uint64_t max_ext = (uint64_t)UFS_NXADDR * bsize;
	if (m->extsize > max_ext) {
		fprintf(stderr, "invalid di_extsize %u > %" PRIu64 "\n", m->extsize, max_ext);
		return -1;
	}
	uint8_t *buf = calloc(1, m->extsize);
	if (!buf)
		return -1;

	uint64_t rem = m->extsize;
	uint64_t off = 0;
	for (int i = 0; i < UFS_NXADDR && rem > 0; i++) {
		size_t chunk = (size_t)(rem < bsize ? rem : bsize);
		if (m->extb[i] != 0) {
			if (pread_full(ctx->fd, buf + off, chunk,
			    frag_byte_off(ctx, m->extb[i])) < 0) {
				free(buf);
				return -1;
			}
		}
		off += chunk;
		rem -= chunk;
	}
	*buf_out = buf;
	return 0;
}

static int
copy_extattrs(const struct ufs_ctx *src, const struct ufs_meta *sm,
    struct ufs_ctx *dst, struct ufs_meta *dm)
{
	if (!src->is_ufs2 || sm->extsize == 0)
		return 0;
	if (!dst->is_ufs2) {
		fprintf(stderr, "cannot copy UFS2 extended attributes to UFS1\n");
		return -1;
	}
	const struct fs *dfs = dst->fs;
	uint64_t dbsize = (uint64_t)dfs->fs_bsize;
	if (sm->extsize > (uint64_t)UFS_NXADDR * dbsize) {
		fprintf(stderr, "extattr size %u exceeds target limit %" PRIu64 "\n",
		    sm->extsize, (uint64_t)UFS_NXADDR * dbsize);
		return -1;
	}
	uint8_t *ebuf = NULL;
	if (read_extattrs(src, sm, &ebuf) < 0)
		return -1;

	uint8_t *pad = malloc(dbsize);
	if (!pad) {
		free(ebuf);
		return -1;
	}

	uint64_t rem = sm->extsize;
	uint64_t off = 0;
	for (int i = 0; i < UFS_NXADDR && rem > 0; i++) {
		size_t chunk = (size_t)(rem < dbsize ? rem : dbsize);
		int32_t nf = (rem < dbsize) ?
		    (int32_t)((rem + (uint64_t)dfs->fs_fsize - 1) / (uint64_t)dfs->fs_fsize) :
		    dfs->fs_frag;
		int64_t frag = alloc_frags(dst, nf);
		if (frag < 0) {
			free(pad);
			free(ebuf);
			return -1;
		}
		memset(pad, 0, dbsize);
		memcpy(pad, ebuf + off, chunk);
		size_t wbytes = (size_t)nf * (size_t)dfs->fs_fsize;
		if (pwrite_full(dst->fd, pad, wbytes, frag_byte_off(dst, frag)) < 0) {
			free(pad);
			free(ebuf);
			return -1;
		}
		dm->extb[i] = frag;
		dm->blocks += frags_to_db(dfs, (uint64_t)nf);
		off += chunk;
		rem -= chunk;
	}
	dm->extsize = sm->extsize;
	free(pad);
	free(ebuf);
	return 0;
}

/* ---------- Directory reading & packing ---------- */

static int
read_directory(const struct ufs_ctx *ctx, const struct ufs_meta *m,
    struct dir_list *out)
{
	memset(out, 0, sizeof(*out));
	if (!S_ISDIR(m->mode)) {
		fprintf(stderr, "expected directory inode\n");
		return -1;
	}
	if (m->size == 0 || (m->size % DIRBLKSIZ) != 0) {
		fprintf(stderr, "invalid directory size %" PRIu64 "\n", m->size);
		return -1;
	}
	uint8_t *buf = malloc((size_t)m->size);
	if (!buf)
		return -1;
	if (read_logical_range(ctx, m, 0, buf, (size_t)m->size, NULL) < 0) {
		free(buf);
		return -1;
	}

	for (uint64_t blk = 0; blk < m->size; blk += DIRBLKSIZ) {
		size_t pos = 0;
		while (pos < DIRBLKSIZ) {
			if (DIRBLKSIZ - pos < 8) {
				fprintf(stderr, "truncated directory entry\n");
				free(buf);
				free(out->items);
				return -1;
			}
			const struct direct *dp = (const struct direct *)(buf + blk + pos);
			if (dp->d_reclen < 8 || (dp->d_reclen & 3) != 0 ||
			    pos + dp->d_reclen > DIRBLKSIZ) {
				fprintf(stderr, "corrupt directory reclen %u\n", dp->d_reclen);
				free(buf);
				free(out->items);
				return -1;
			}
			if (dp->d_ino != 0) {
				if (dp->d_namlen == 0 ||
				    (size_t)8 + dp->d_namlen + 1 > dp->d_reclen) {
					fprintf(stderr, "corrupt directory namlen %u\n", dp->d_namlen);
					free(buf);
					free(out->items);
					return -1;
				}
				if (out->count == out->cap) {
					size_t nc = out->cap ? out->cap * 2 : 32;
					struct dir_ent *ni = realloc(out->items, nc * sizeof(*ni));
					if (!ni) {
						free(buf);
						free(out->items);
						return -1;
					}
					out->items = ni;
					out->cap = nc;
				}
				struct dir_ent *e = &out->items[out->count++];
				e->ino = dp->d_ino;
				e->type = dp->d_type;
				e->namlen = dp->d_namlen;
				memcpy(e->name, dp->d_name, dp->d_namlen);
				e->name[dp->d_namlen] = '\0';
			}
			pos += dp->d_reclen;
		}
	}
	free(buf);
	return 0;
}

static size_t
dirent_recsize(uint8_t namlen)
{
	return ((size_t)8 + (size_t)namlen + 1 + 3) & ~(size_t)3;
}

static int
pack_directory(const struct dir_list *dl, uint8_t **buf_out, uint64_t *size_out)
{
	size_t nchunks = 1;
	size_t used = 0;
	for (size_t i = 0; i < dl->count; i++) {
		size_t need = dirent_recsize(dl->items[i].namlen);
		if (used + need > DIRBLKSIZ) {
			nchunks++;
			used = 0;
		}
		used += need;
	}
	uint64_t total = (uint64_t)nchunks * DIRBLKSIZ;
	uint8_t *buf = calloc(1, (size_t)total);
	if (!buf)
		return -1;

	size_t chunk = 0;
	size_t pos = 0;
	struct direct *last = NULL;
	for (size_t i = 0; i < dl->count; i++) {
		size_t need = dirent_recsize(dl->items[i].namlen);
		if (pos + need > DIRBLKSIZ) {
			if (last)
				last->d_reclen = (uint16_t)(last->d_reclen + (DIRBLKSIZ - pos));
			chunk++;
			pos = 0;
			last = NULL;
		}
		struct direct *dp = (struct direct *)(buf + chunk * DIRBLKSIZ + pos);
		dp->d_ino = dl->items[i].ino;
		dp->d_reclen = (uint16_t)need;
		dp->d_type = dl->items[i].type;
		dp->d_namlen = dl->items[i].namlen;
		memcpy(dp->d_name, dl->items[i].name, dl->items[i].namlen + 1);
		last = dp;
		pos += need;
	}
	if (last)
		last->d_reclen = (uint16_t)(last->d_reclen + (DIRBLKSIZ - pos));
	*buf_out = buf;
	*size_out = total;
	return 0;
}

/* ---------- Regular file data migration (sparse-aware) ---------- */

static int
copy_regular_file_data(const struct ufs_ctx *src, const struct ufs_meta *sm,
    struct ufs_ctx *dst, struct ufs_meta *dm)
{
	if (sm->size == 0)
		return 0;
	const struct fs *sfs = src->fs;
	const struct fs *dfs = dst->fs;
	uint64_t sbsize = (uint64_t)sfs->fs_bsize;
	uint64_t dbsize = (uint64_t)dfs->fs_bsize;
	uint64_t dst_nblks = (sm->size + dbsize - 1) / dbsize;

	uint8_t *buf = malloc(dbsize);
	if (!buf)
		return -1;

	uint64_t dlbn = 0;
	while (dlbn < dst_nblks) {
		uint64_t off = dlbn * dbsize;
		size_t chunk = (size_t)((sm->size - off < dbsize) ? (sm->size - off) : dbsize);

		/* Fast-skip large sparse holes when block sizes match or align */
		if (sbsize == dbsize) {
			int64_t sfrag = 0;
			int32_t snf = 0;
			uint64_t skip = 1;
			if (resolve_lbn_read(src, sm, dlbn, &sfrag, &snf, &skip) < 0) {
				free(buf);
				return -1;
			}
			if (sfrag == 0) {
				dlbn += skip;
				continue;
			}
			memset(buf, 0, dbsize);
			size_t rbytes = (size_t)snf * (size_t)sfs->fs_fsize;
			if (pread_full(src->fd, buf, rbytes, frag_byte_off(src, sfrag)) < 0) {
				free(buf);
				return -1;
			}
		} else {
			/* Check if first overlapping src block starts a huge hole */
			uint64_t slbn0 = off / sbsize;
			int64_t sfrag = 0;
			int32_t snf = 0;
			uint64_t sskip = 1;
			if (resolve_lbn_read(src, sm, slbn0, &sfrag, &snf, &sskip) < 0) {
				free(buf);
				return -1;
			}
			if (sfrag == 0 && (slbn0 + sskip) * sbsize >= off + dbsize) {
				uint64_t hole_end = (slbn0 + sskip) * sbsize;
				uint64_t next_dlbn = hole_end / dbsize;
				dlbn = (next_dlbn > dlbn) ? next_dlbn : (dlbn + 1);
				continue;
			}
			bool all_hole = false;
			if (read_logical_range(src, sm, off, buf, chunk, &all_hole) < 0) {
				free(buf);
				return -1;
			}
			if (all_hole) {
				dlbn++;
				continue;
			}
			if (chunk < dbsize)
				memset(buf + chunk, 0, dbsize - chunk);
		}

		int32_t dnf = dfs->fs_frag;
		if (sm->size < (uint64_t)UFS_NDADDR * dbsize && dlbn == dst_nblks - 1) {
			dnf = (int32_t)((chunk + (uint64_t)dfs->fs_fsize - 1) /
			    (uint64_t)dfs->fs_fsize);
		}
		if (write_lbn_data(dst, dm, dlbn, buf, dnf) < 0) {
			free(buf);
			return -1;
		}
		dlbn++;
	}

	free(buf);
	return 0;
}

static int
copy_non_dir_inode(const struct ufs_ctx *src, uint32_t src_ino,
    struct ufs_ctx *dst, uint32_t dst_ino)
{
	struct ufs_meta sm, dm;
	if (read_inode(src, src_ino, &sm) < 0)
		return -1;
	if ((sm.flags & UFS_SF_SNAPSHOT) != 0) {
		fprintf(stderr, "inode %u has SF_SNAPSHOT flag\n", src_ino);
		return -1;
	}

	dm = sm;
	dm.blocks = 0;
	dm.extsize = 0;
	dm.has_fastlink = false;
	memset(dm.db, 0, sizeof(dm.db));
	memset(dm.ib, 0, sizeof(dm.ib));
	memset(dm.extb, 0, sizeof(dm.extb));

	uint16_t ft = sm.mode & S_IFMT;
	if (ft == S_IFREG) {
		if (copy_regular_file_data(src, &sm, dst, &dm) < 0)
			return -1;
	} else if (ft == S_IFLNK) {
		uint8_t *tbuf = NULL;
		if (sm.size > 0) {
			tbuf = malloc((size_t)sm.size);
			if (!tbuf)
				return -1;
			if (sm.has_fastlink) {
				memcpy(tbuf, sm.fastlink, (size_t)sm.size);
			} else if (read_logical_range(src, &sm, 0, tbuf,
			    (size_t)sm.size, NULL) < 0) {
				free(tbuf);
				return -1;
			}
		}
		if (sm.size < (uint64_t)dst->fs->fs_maxsymlinklen &&
		    sm.size <= sizeof(dm.fastlink)) {
			dm.has_fastlink = true;
			if (sm.size > 0)
				memcpy(dm.fastlink, tbuf, (size_t)sm.size);
		} else if (sm.size > 0) {
			if (write_buffer_as_data(dst, &dm, tbuf, sm.size) < 0) {
				free(tbuf);
				return -1;
			}
		}
		free(tbuf);
	} else if (ft == S_IFCHR || ft == S_IFBLK) {
		dm.db[0] = sm.db[0];
	} else if (ft == S_IFIFO || ft == S_IFSOCK || ft == S_IFWHT) {
		/* No data blocks */
	} else {
		fprintf(stderr, "unsupported inode %u file type 0%o\n", src_ino, ft);
		return -1;
	}

	if (copy_extattrs(src, &sm, dst, &dm) < 0)
		return -1;

	return write_inode(dst, dst_ino, &dm);
}

/* ---------- Command: --check ---------- */

static int
cmd_check(enum ufs_variant var, const char *src_path, uint64_t part_ofs,
    uint64_t part_bytes, uint64_t new_bytes)
{
	struct ufs_ctx src;
	if (ufs_open(&src, var, src_path, part_ofs, part_bytes, false) < 0)
		return 1;
	if (validate_source_sb(&src) < 0) {
		ufs_close(&src);
		return 1;
	}

	struct ino_map seen = {0};
	struct dir_queue dq = {0};
	if (ino_map_put(&seen, UFS_ROOTINO, 1) < 0 ||
	    dir_queue_push(&dq, (struct dir_work){ UFS_ROOTINO, 0, 0 }) < 0) {
		fprintf(stderr, "out of memory\n");
		ino_map_free(&seen);
		free(dq.items);
		ufs_close(&src);
		return 1;
	}

	uint64_t used_data_bytes = 0;
	uint64_t used_inodes = 0;
	int rc = 0;

	while (dq.head < dq.tail) {
		uint32_t ino = dq.items[dq.head++].src_ino;
		struct ufs_meta m;
		if (read_inode(&src, ino, &m) < 0) {
			rc = 1;
			break;
		}
		if ((m.flags & UFS_SF_SNAPSHOT) != 0) {
			fprintf(stderr, "inode %u has SF_SNAPSHOT flag\n", ino);
			rc = 1;
			break;
		}
		used_inodes++;
		used_data_bytes += m.blocks * 512ULL;

		struct dir_list dl;
		if (read_directory(&src, &m, &dl) < 0) {
			rc = 1;
			break;
		}
		for (size_t i = 0; i < dl.count; i++) {
			if (strcmp(dl.items[i].name, ".") == 0 ||
			    strcmp(dl.items[i].name, "..") == 0)
				continue;
			uint32_t cino = dl.items[i].ino;
			if (ino_map_get(&seen, cino, NULL))
				continue;
			if (ino_map_put(&seen, cino, 1) < 0) {
				rc = 1;
				break;
			}
			struct ufs_meta cm;
			if (read_inode(&src, cino, &cm) < 0) {
				rc = 1;
				break;
			}
			if ((cm.flags & UFS_SF_SNAPSHOT) != 0) {
				fprintf(stderr, "inode %u has SF_SNAPSHOT flag\n", cino);
				rc = 1;
				break;
			}
			if (S_ISDIR(cm.mode)) {
				if (dir_queue_push(&dq, (struct dir_work){ cino, 0, 0 }) < 0) {
					rc = 1;
					break;
				}
			} else {
				uint16_t ft = cm.mode & S_IFMT;
				if (ft != S_IFREG && ft != S_IFLNK && ft != S_IFCHR &&
				    ft != S_IFBLK && ft != S_IFIFO && ft != S_IFSOCK &&
				    ft != S_IFWHT) {
					fprintf(stderr, "unsupported inode %u mode 0%o\n", cino, cm.mode);
					rc = 1;
					break;
				}
				used_inodes++;
				used_data_bytes += cm.blocks * 512ULL;
			}
		}
		free(dl.items);
		if (rc != 0)
			break;
	}

	/* Conservative minimum target estimate:
	 * data + 12% FS metadata/inode overhead + 2 MiB fixed superblock/CG headroom */
	uint64_t min_target = used_data_bytes + (used_data_bytes / 8) +
	    used_inodes * 512ULL + (2ULL * 1024ULL * 1024ULL);
	if (rc == 0 && new_bytes > 0 && new_bytes < min_target) {
		fprintf(stderr,
		    "target size %" PRIu64 " bytes is too small for %" PRIu64
		    " bytes of data (need at least ~%" PRIu64 " bytes)\n",
		    new_bytes, used_data_bytes, min_target);
		rc = 2;
	}

	if (rc == 0) {
		printf("OK used_bytes=%" PRIu64 " used_inodes=%" PRIu64
		    " fs_bsize=%d fs_fsize=%d\n",
		    used_data_bytes, used_inodes, src.fs->fs_bsize, src.fs->fs_fsize);
	}

	ino_map_free(&seen);
	free(dq.items);
	ufs_close(&src);
	return rc;
}

/* ---------- Command: --migrate ---------- */

static int
finalize_dst_superblock(const struct ufs_ctx *src, struct ufs_ctx *dst)
{
	if (cg_flush(dst) < 0)
		return -1;

	struct fs *sfs = src->fs;
	struct fs *dfs = dst->fs;

	/* Recompute fs_cstotal from dst->cs[] */
	memset(&dfs->fs_cstotal, 0, sizeof(dfs->fs_cstotal));
	for (uint32_t c = 0; c < dfs->fs_ncg; c++) {
		dfs->fs_cstotal.cs_ndir += dst->cs[c].cs_ndir;
		dfs->fs_cstotal.cs_nbfree += dst->cs[c].cs_nbfree;
		dfs->fs_cstotal.cs_nifree += dst->cs[c].cs_nifree;
		dfs->fs_cstotal.cs_nffree += dst->cs[c].cs_nffree;
	}
	if (!dst->is_ufs2) {
		dfs->fs_old_cstotal.cs_ndir = (int32_t)dfs->fs_cstotal.cs_ndir;
		dfs->fs_old_cstotal.cs_nbfree = (int32_t)dfs->fs_cstotal.cs_nbfree;
		dfs->fs_old_cstotal.cs_nifree = (int32_t)dfs->fs_cstotal.cs_nifree;
		dfs->fs_old_cstotal.cs_nffree = (int32_t)dfs->fs_cstotal.cs_nffree;
	}

	/* Write CG summary table */
	if (pwrite_full(dst->fd, dst->cs, dst->cs_bytes,
	    frag_byte_off(dst, dfs->fs_csaddr)) < 0) {
		fprintf(stderr, "failed writing cg summary table\n");
		return -1;
	}

	/* Preserve superblock metadata from source */
	bool static_changed = false;
	if (src->var == VAR_FFSV2 && (uint32_t)sfs->fs_magic == NB_FS_UFS2EA_MAGIC &&
	    (uint32_t)dfs->fs_magic != NB_FS_UFS2EA_MAGIC) {
		dfs->fs_magic = (int32_t)NB_FS_UFS2EA_MAGIC;
		static_changed = true;
	}

	uint32_t new_flags;
	if (src->var == VAR_FFSV2) {
		new_flags = ((uint32_t)sfs->fs_flags) & NB_ALLOWED_FLAGS;
	} else {
		new_flags = ((uint32_t)sfs->fs_flags) & FB_ALLOWED_FLAGS;
		/* Keep target's FS_METACKHASH bit consistent with target's fs_metackhash */
		if ((dfs->fs_flags & FS_METACKHASH) != 0)
			new_flags |= FS_METACKHASH;
		else
			new_flags &= ~(uint32_t)FS_METACKHASH;
	}
	if ((uint32_t)dfs->fs_flags != new_flags) {
		dfs->fs_flags = (int32_t)new_flags;
		static_changed = true;
	}
	if (memcmp(dfs->fs_volname, sfs->fs_volname, sizeof(dfs->fs_volname)) != 0) {
		memcpy(dfs->fs_volname, sfs->fs_volname, sizeof(dfs->fs_volname));
		static_changed = true;
	}
	if (memcmp(dfs->fs_fsmnt, sfs->fs_fsmnt, sizeof(dfs->fs_fsmnt)) != 0) {
		memcpy(dfs->fs_fsmnt, sfs->fs_fsmnt, sizeof(dfs->fs_fsmnt));
		static_changed = true;
	}
	if (dfs->fs_id[0] != sfs->fs_id[0] || dfs->fs_id[1] != sfs->fs_id[1]) {
		dfs->fs_id[0] = sfs->fs_id[0];
		dfs->fs_id[1] = sfs->fs_id[1];
		static_changed = true;
	}
	if (dfs->fs_minfree != sfs->fs_minfree) {
		dfs->fs_minfree = sfs->fs_minfree;
		static_changed = true;
	}
	if (dfs->fs_optim != sfs->fs_optim) {
		dfs->fs_optim = sfs->fs_optim;
		static_changed = true;
	}
	dfs->fs_maxcontig = sfs->fs_maxcontig;
	dfs->fs_maxbpg = sfs->fs_maxbpg;
	dfs->fs_avgfilesize = sfs->fs_avgfilesize;
	dfs->fs_avgfpdir = sfs->fs_avgfpdir;
	dfs->fs_time = sfs->fs_time;
	dfs->fs_old_time = sfs->fs_old_time;
	dfs->fs_clean = 1;
	dfs->fs_fmod = 0;
	dfs->fs_ronly = 0;
	dfs->fs_pendingblocks = 0;
	dfs->fs_pendinginodes = 0;
	dfs->fs_si = NULL;

	if (is_fb_ckhash(dst, CK_SUPERBLOCK))
		dfs->fs_ckhash = compute_sb_ckhash(dst);

	/* Write primary superblock */
	if (pwrite_full(dst->fd, dst->sb_buf, (size_t)dfs->fs_sbsize,
	    dst->part_ofs + dst->sb_ofs) < 0) {
		fprintf(stderr, "failed writing primary superblock\n");
		return -1;
	}

	/* Update backup superblocks if static metadata (magic/volname/flags/id) changed */
	if (static_changed) {
		for (uint32_t c = 0; c < dfs->fs_ncg; c++) {
			uint64_t boff = frag_byte_off(dst, cgsblock(dfs, c));
			if (pwrite_full(dst->fd, dst->sb_buf, (size_t)dfs->fs_sbsize, boff) < 0) {
				fprintf(stderr, "failed writing backup superblock in cg %u\n", c);
				return -1;
			}
		}
	}

	if (fsync(dst->fd) < 0) {
		fprintf(stderr, "fsync target failed: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

static int
cmd_migrate(enum ufs_variant var, const char *src_path, uint64_t part_ofs,
    uint64_t part_bytes, const char *dst_path)
{
	struct ufs_ctx src, dst;
	if (ufs_open(&src, var, src_path, part_ofs, part_bytes, false) < 0)
		return 1;
	if (validate_source_sb(&src) < 0) {
		ufs_close(&src);
		return 1;
	}
	if (ufs_open(&dst, var, dst_path, 0, 0, true) < 0) {
		ufs_close(&src);
		return 1;
	}

	if (reset_fresh_dst(&dst) < 0) {
		fprintf(stderr, "failed initializing target filesystem\n");
		ufs_close(&dst);
		ufs_close(&src);
		return 1;
	}

	struct ino_map map = {0};
	struct dir_queue dq = {0};
	int rc = 0;

	if (ino_map_put(&map, UFS_ROOTINO, UFS_ROOTINO) < 0 ||
	    dir_queue_push(&dq, (struct dir_work){ UFS_ROOTINO, UFS_ROOTINO, UFS_ROOTINO }) < 0) {
		rc = 1;
	}

	uint64_t copied_inodes = 0;
	while (rc == 0 && dq.head < dq.tail) {
		struct dir_work w = dq.items[dq.head++];
		struct ufs_meta sm;
		if (read_inode(&src, w.src_ino, &sm) < 0) {
			rc = 1;
			break;
		}
		if ((sm.flags & UFS_SF_SNAPSHOT) != 0) {
			fprintf(stderr, "directory inode %u has SF_SNAPSHOT\n", w.src_ino);
			rc = 1;
			break;
		}

		struct dir_list sdl = {0};
		if (read_directory(&src, &sm, &sdl) < 0) {
			rc = 1;
			break;
		}

		struct dir_list ddl = {0};
		ddl.cap = sdl.count + 2;
		ddl.items = calloc(ddl.cap, sizeof(*ddl.items));
		if (!ddl.items) {
			free(sdl.items);
			rc = 1;
			break;
		}

		/* Always emit "." and ".." first */
		ddl.items[ddl.count++] = (struct dir_ent){ w.dst_ino, DT_DIR, 1, "." };
		ddl.items[ddl.count++] = (struct dir_ent){ w.dst_parent, DT_DIR, 2, ".." };

		for (size_t i = 0; i < sdl.count; i++) {
			if (strcmp(sdl.items[i].name, ".") == 0 ||
			    strcmp(sdl.items[i].name, "..") == 0)
				continue;

			uint32_t c_src = sdl.items[i].ino;
			uint64_t c_dst_u64 = 0;
			if (!ino_map_get(&map, c_src, &c_dst_u64)) {
				struct ufs_meta cm;
				if (read_inode(&src, c_src, &cm) < 0) {
					rc = 1;
					break;
				}
				bool is_dir = S_ISDIR(cm.mode);
				int64_t nino = alloc_inode(&dst, is_dir);
				if (nino < 0) {
					fprintf(stderr, "out of target inodes (ENOSPC)\n");
					rc = 2;
					break;
				}
				c_dst_u64 = (uint64_t)nino;
				if (ino_map_put(&map, c_src, c_dst_u64) < 0) {
					rc = 1;
					break;
				}
				if (is_dir) {
					if (dir_queue_push(&dq, (struct dir_work){
					    c_src, (uint32_t)c_dst_u64, w.dst_ino }) < 0) {
						rc = 1;
						break;
					}
				} else {
					if (copy_non_dir_inode(&src, c_src, &dst,
					    (uint32_t)c_dst_u64) < 0) {
						rc = (errno == ENOSPC) ? 2 : 1;
						break;
					}
					copied_inodes++;
				}
			}

			struct dir_ent de = sdl.items[i];
			de.ino = (uint32_t)c_dst_u64;
			ddl.items[ddl.count++] = de;
		}
		free(sdl.items);

		if (rc == 0) {
			uint8_t *dbuf = NULL;
			uint64_t dsize = 0;
			if (pack_directory(&ddl, &dbuf, &dsize) < 0) {
				rc = 1;
			} else {
				struct ufs_meta dm = sm;
				dm.size = dsize;
				dm.blocks = 0;
				dm.extsize = 0;
				dm.has_fastlink = false;
				memset(dm.db, 0, sizeof(dm.db));
				memset(dm.ib, 0, sizeof(dm.ib));
				memset(dm.extb, 0, sizeof(dm.extb));

				if (write_buffer_as_data(&dst, &dm, dbuf, dsize) < 0)
					rc = (errno == ENOSPC) ? 2 : 1;
				else if (copy_extattrs(&src, &sm, &dst, &dm) < 0)
					rc = (errno == ENOSPC) ? 2 : 1;
				else if (write_inode(&dst, w.dst_ino, &dm) < 0)
					rc = 1;
				else
					copied_inodes++;
				free(dbuf);
			}
		}
		free(ddl.items);
	}

	if (rc == 0) {
		if (finalize_dst_superblock(&src, &dst) < 0)
			rc = 1;
		else
			printf("OK migrated_inodes=%" PRIu64 "\n", copied_inodes);
	}

	ino_map_free(&map);
	free(dq.items);
	ufs_close(&dst);
	ufs_close(&src);
	return rc;
}

/* ---------- Command: --verify (full SHA-256 + metadata + ACL/extattr) ---------- */

static int
dir_ent_cmp(const void *a, const void *b)
{
	const struct dir_ent *da = (const struct dir_ent *)a;
	const struct dir_ent *db = (const struct dir_ent *)b;
	return strcmp(da->name, db->name);
}

static int
sha256_file_content(const struct ufs_ctx *ctx, const struct ufs_meta *m,
    uint8_t digest[SHA256_DIGEST_LENGTH])
{
	static const uint8_t zeros[65536] = {0};
	SHA2_CTX sc;
	SHA256Init(&sc);

	if (m->size == 0) {
		SHA256Final(digest, &sc);
		return 0;
	}

	uint64_t bsize = (uint64_t)ctx->fs->fs_bsize;
	uint64_t nblks = (m->size + bsize - 1) / bsize;
	uint8_t *blk = malloc(bsize);
	if (!blk)
		return -1;

	uint64_t lbn = 0;
	while (lbn < nblks) {
		int64_t frag = 0;
		int32_t nf = 0;
		uint64_t skip = 1;
		if (resolve_lbn_read(ctx, m, lbn, &frag, &nf, &skip) < 0) {
			free(blk);
			return -1;
		}
		if (frag == 0) {
			uint64_t end_lbn = lbn + skip;
			if (end_lbn > nblks)
				end_lbn = nblks;
			uint64_t start_off = lbn * bsize;
			uint64_t end_off = end_lbn * bsize;
			if (end_off > m->size)
				end_off = m->size;
			uint64_t rem = end_off - start_off;
			while (rem > 0) {
				size_t zc = (size_t)(rem < sizeof(zeros) ? rem : sizeof(zeros));
				SHA256Update(&sc, zeros, zc);
				rem -= zc;
			}
			lbn = end_lbn;
			continue;
		}
		size_t rbytes = (size_t)nf * (size_t)ctx->fs->fs_fsize;
		if (pread_full(ctx->fd, blk, rbytes, frag_byte_off(ctx, frag)) < 0) {
			free(blk);
			return -1;
		}
		uint64_t off = lbn * bsize;
		size_t chunk = (size_t)((m->size - off < bsize) ? (m->size - off) : bsize);
		if (chunk > rbytes)
			memset(blk + rbytes, 0, chunk - rbytes);
		SHA256Update(&sc, blk, chunk);
		lbn++;
	}

	free(blk);
	SHA256Final(digest, &sc);
	return 0;
}

static int
verify_inode_equal(const struct ufs_ctx *src, uint32_t sino,
    const struct ufs_ctx *dst, uint32_t dino, const char *path,
    uint64_t *v_files, uint64_t *v_bytes)
{
	struct ufs_meta sm, dm;
	if (read_inode(src, sino, &sm) < 0 || read_inode(dst, dino, &dm) < 0) {
		fprintf(stderr, "verify: failed reading inode for %s\n", path);
		return -1;
	}
	if (sm.mode != dm.mode || sm.nlink != dm.nlink ||
	    sm.uid != dm.uid || sm.gid != dm.gid ||
	    sm.flags != dm.flags || sm.gen != dm.gen ||
	    sm.atime != dm.atime || sm.atimensec != dm.atimensec ||
	    sm.mtime != dm.mtime || sm.mtimensec != dm.mtimensec ||
	    sm.ctime != dm.ctime || sm.ctimensec != dm.ctimensec) {
		fprintf(stderr, "verify: metadata mismatch on %s\n", path);
		return -1;
	}
	if (src->is_ufs2) {
		if (sm.birthtime != dm.birthtime || sm.birthnsec != dm.birthnsec ||
		    sm.extsize != dm.extsize) {
			fprintf(stderr, "verify: UFS2 birthtime/extsize mismatch on %s\n", path);
			return -1;
		}
		if (sm.extsize > 0) {
			uint8_t *se = NULL, *de = NULL;
			if (read_extattrs(src, &sm, &se) < 0 || read_extattrs(dst, &dm, &de) < 0) {
				free(se);
				free(de);
				return -1;
			}
			int diff = memcmp(se, de, sm.extsize);
			free(se);
			free(de);
			if (diff != 0) {
				fprintf(stderr, "verify: extattr/ACL content mismatch on %s\n", path);
				return -1;
			}
		}
	}

	uint16_t ft = sm.mode & S_IFMT;
	if (ft == S_IFREG) {
		if (sm.size != dm.size) {
			fprintf(stderr, "verify: size mismatch on %s\n", path);
			return -1;
		}
		uint8_t hs[SHA256_DIGEST_LENGTH], hd[SHA256_DIGEST_LENGTH];
		if (sha256_file_content(src, &sm, hs) < 0 ||
		    sha256_file_content(dst, &dm, hd) < 0)
			return -1;
		if (memcmp(hs, hd, SHA256_DIGEST_LENGTH) != 0) {
			fprintf(stderr, "verify: SHA-256 content mismatch on %s\n", path);
			return -1;
		}
		(*v_files)++;
		*v_bytes += sm.size;
	} else if (ft == S_IFLNK) {
		if (sm.size != dm.size) {
			fprintf(stderr, "verify: symlink length mismatch on %s\n", path);
			return -1;
		}
		if (sm.size > 0) {
			uint8_t *sb = malloc((size_t)sm.size);
			uint8_t *db = malloc((size_t)dm.size);
			if (!sb || !db) {
				free(sb);
				free(db);
				return -1;
			}
			int r1 = sm.has_fastlink ? (memcpy(sb, sm.fastlink, (size_t)sm.size), 0) :
			    read_logical_range(src, &sm, 0, sb, (size_t)sm.size, NULL);
			int r2 = dm.has_fastlink ? (memcpy(db, dm.fastlink, (size_t)dm.size), 0) :
			    read_logical_range(dst, &dm, 0, db, (size_t)dm.size, NULL);
			int diff = (r1 == 0 && r2 == 0) ? memcmp(sb, db, (size_t)sm.size) : 1;
			free(sb);
			free(db);
			if (diff != 0) {
				fprintf(stderr, "verify: symlink target mismatch on %s\n", path);
				return -1;
			}
		}
	} else if (ft == S_IFCHR || ft == S_IFBLK) {
		if (sm.db[0] != dm.db[0]) {
			fprintf(stderr, "verify: device rdev mismatch on %s\n", path);
			return -1;
		}
	}
	return 0;
}

static int
cmd_verify(enum ufs_variant var, const char *src_path, uint64_t part_ofs,
    uint64_t part_bytes, const char *dst_path, bool ignore_fsmnt)
{
	struct ufs_ctx src, dst;
	if (ufs_open(&src, var, src_path, part_ofs, part_bytes, false) < 0)
		return 1;
	if (ufs_open(&dst, var, dst_path, 0, 0, false) < 0) {
		ufs_close(&src);
		return 1;
	}

	/* Verify preserved superblock metadata */
	if ((dst.fs->fs_clean & 1) == 0 ||
	    (uint32_t)src.fs->fs_magic != (uint32_t)dst.fs->fs_magic ||
	    memcmp(src.fs->fs_volname, dst.fs->fs_volname, sizeof(src.fs->fs_volname)) != 0 ||
	    (!ignore_fsmnt && memcmp(src.fs->fs_fsmnt, dst.fs->fs_fsmnt, sizeof(src.fs->fs_fsmnt)) != 0) ||
	    src.fs->fs_id[0] != dst.fs->fs_id[0] || src.fs->fs_id[1] != dst.fs->fs_id[1] ||
	    src.fs->fs_minfree != dst.fs->fs_minfree ||
	    src.fs->fs_optim != dst.fs->fs_optim) {
		fprintf(stderr, "verify: superblock metadata mismatch\n");
		ufs_close(&dst);
		ufs_close(&src);
		return 1;
	}

	struct ino_map s2d = {0}, d2s = {0};
	struct verify_queue vq = {0};
	int rc = 0;
	uint64_t v_inodes = 0, v_files = 0, v_bytes = 0;

	if (ino_map_put(&s2d, UFS_ROOTINO, UFS_ROOTINO) < 0 ||
	    ino_map_put(&d2s, UFS_ROOTINO, UFS_ROOTINO) < 0 ||
	    verify_queue_push(&vq, UFS_ROOTINO, UFS_ROOTINO, "/") < 0)
		rc = 1;

	while (rc == 0 && vq.head < vq.tail) {
		struct verify_work w = vq.items[vq.head++];
		if (verify_inode_equal(&src, w.src_ino, &dst, w.dst_ino, w.path,
		    &v_files, &v_bytes) < 0) {
			rc = 1;
			break;
		}
		v_inodes++;

		struct ufs_meta sm, dm;
		if (read_inode(&src, w.src_ino, &sm) < 0 ||
		    read_inode(&dst, w.dst_ino, &dm) < 0) {
			rc = 1;
			break;
		}
		struct dir_list sdl = {0}, ddl = {0};
		if (read_directory(&src, &sm, &sdl) < 0 ||
		    read_directory(&dst, &dm, &ddl) < 0) {
			free(sdl.items);
			free(ddl.items);
			rc = 1;
			break;
		}
		if (sdl.count != ddl.count) {
			fprintf(stderr, "verify: dir entry count mismatch on %s (%zu != %zu)\n",
			    w.path, sdl.count, ddl.count);
			free(sdl.items);
			free(ddl.items);
			rc = 1;
			break;
		}
		qsort(sdl.items, sdl.count, sizeof(*sdl.items), dir_ent_cmp);
		qsort(ddl.items, ddl.count, sizeof(*ddl.items), dir_ent_cmp);

		for (size_t i = 0; i < sdl.count; i++) {
			if (strcmp(sdl.items[i].name, ddl.items[i].name) != 0 ||
			    sdl.items[i].type != ddl.items[i].type) {
				fprintf(stderr, "verify: dir entry mismatch in %s (%s vs %s)\n",
				    w.path, sdl.items[i].name, ddl.items[i].name);
				rc = 1;
				break;
			}
			if (strcmp(sdl.items[i].name, ".") == 0 ||
			    strcmp(sdl.items[i].name, "..") == 0)
				continue;

			uint32_t cs = sdl.items[i].ino;
			uint32_t cd = ddl.items[i].ino;
			uint64_t mapped_d = 0, mapped_s = 0;
			bool has_s = ino_map_get(&s2d, cs, &mapped_d);
			bool has_d = ino_map_get(&d2s, cd, &mapped_s);
			if (has_s != has_d || (has_s && (mapped_d != cd || mapped_s != cs))) {
				fprintf(stderr, "verify: hardlink topology mismatch on %s/%s\n",
				    w.path, sdl.items[i].name);
				rc = 1;
				break;
			}
			if (!has_s) {
				if (ino_map_put(&s2d, cs, cd) < 0 ||
				    ino_map_put(&d2s, cd, cs) < 0) {
					rc = 1;
					break;
				}
				size_t plen = strlen(w.path) + strlen(sdl.items[i].name) + 2;
				char *cpath = malloc(plen);
				if (!cpath) {
					rc = 1;
					break;
				}
				snprintf(cpath, plen, "%s%s%s", w.path,
				    strcmp(w.path, "/") == 0 ? "" : "/", sdl.items[i].name);

				struct ufs_meta csm;
				if (read_inode(&src, cs, &csm) < 0) {
					free(cpath);
					rc = 1;
					break;
				}
				if (S_ISDIR(csm.mode)) {
					if (verify_queue_push(&vq, cs, cd, cpath) < 0) {
						free(cpath);
						rc = 1;
						break;
					}
				} else {
					if (verify_inode_equal(&src, cs, &dst, cd, cpath,
					    &v_files, &v_bytes) < 0) {
						free(cpath);
						rc = 1;
						break;
					}
					v_inodes++;
				}
				free(cpath);
			}
		}
		free(sdl.items);
		free(ddl.items);
	}

	/* Verify target has no orphan/leaked inodes (total allocated == v_inodes + reserved 0,1) */
	if (rc == 0) {
		uint64_t total_ino = (uint64_t)dst.fs->fs_ncg * (uint64_t)dst.fs->fs_ipg;
		uint64_t used_ino = total_ino - (uint64_t)dst.fs->fs_cstotal.cs_nifree;
		if (used_ino != v_inodes + 2) {
			fprintf(stderr, "verify: target allocated inode count %" PRIu64
			    " != expected %" PRIu64 "\n", used_ino, v_inodes + 2);
			rc = 1;
		}
	}

	if (rc == 0) {
		printf("OK verified_inodes=%" PRIu64 " verified_files=%" PRIu64
		    " verified_bytes=%" PRIu64 "\n", v_inodes, v_files, v_bytes);
	}

	ino_map_free(&s2d);
	ino_map_free(&d2s);
	verify_queue_free(&vq);
	ufs_close(&dst);
	ufs_close(&src);
	return rc;
}

/* ---------- CLI ---------- */

static int
parse_variant(const char *s, enum ufs_variant *out)
{
	if (strcmp(s, "ffsv2") == 0) {
		*out = VAR_FFSV2;
		return 0;
	}
	if (strcmp(s, "ufs1") == 0) {
		*out = VAR_UFS1;
		return 0;
	}
	if (strcmp(s, "ufs2") == 0) {
		*out = VAR_UFS2;
		return 0;
	}
	fprintf(stderr, "unknown variant '%s' (expected ffsv2|ufs1|ufs2)\n", s);
	return -1;
}

static int
parse_u64(const char *s, uint64_t *out)
{
	char *end = NULL;
	errno = 0;
	unsigned long long v = strtoull(s, &end, 10);
	if (errno != 0 || !end || *end != '\0' || s[0] == '\0' || s[0] == '-')
		return -1;
	*out = (uint64_t)v;
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr,
		    "usage:\n"
		    "  %s --check <ffsv2|ufs1|ufs2> <src> <src_ofs> <src_bytes> <new_bytes>\n"
		    "  %s --migrate <ffsv2|ufs1|ufs2> <src> <src_ofs> <src_bytes> <dst>\n"
		    "  %s --verify <ffsv2|ufs1|ufs2> <src> <src_ofs> <src_bytes> <dst>\n",
		    argv[0], argv[0], argv[0]);
		return 1;
	}

	enum ufs_variant var;
	uint64_t ofs = 0, bytes = 0;

	if (strcmp(argv[1], "--check") == 0 && argc == 7) {
		uint64_t new_bytes = 0;
		if (parse_variant(argv[2], &var) < 0 ||
		    parse_u64(argv[4], &ofs) < 0 ||
		    parse_u64(argv[5], &bytes) < 0 ||
		    parse_u64(argv[6], &new_bytes) < 0)
			return 1;
		return cmd_check(var, argv[3], ofs, bytes, new_bytes);
	}
	if (strcmp(argv[1], "--migrate") == 0 && argc == 7) {
		if (parse_variant(argv[2], &var) < 0 ||
		    parse_u64(argv[4], &ofs) < 0 ||
		    parse_u64(argv[5], &bytes) < 0)
			return 1;
		return cmd_migrate(var, argv[3], ofs, bytes, argv[6]);
	}
	if (strcmp(argv[1], "--verify") == 0 && (argc == 7 || (argc == 8 && strcmp(argv[7], "--ignore-fsmnt") == 0))) {
		if (parse_variant(argv[2], &var) < 0 ||
		    parse_u64(argv[4], &ofs) < 0 ||
		    parse_u64(argv[5], &bytes) < 0)
			return 1;
		return cmd_verify(var, argv[3], ofs, bytes, argv[6], argc == 8);
	}

	fprintf(stderr, "invalid arguments\n");
	return 1;
}
