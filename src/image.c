/*
 * image.c - backend obrazów dysków (0.2).
 *
 * Bezpośredni odczyt i zapis GPT, MBR oraz binarnego disklabel OpenBSD
 * w zwykłych plikach obrazów. Operacje zapisu są wykonywane wyłącznie na
 * plikach regularnych; warstwa urządzeń jest oddzielna.
 *
 * Formatowanie partycji odbywa się przez /usr/sbin/makefs z opcją -O offset,
 * dzięki czemu nie jest potrzebny root ani vnd(4).
 */
#include "pm_image.h"
#include "pm_ffs.h"
#include "pm_identity.h"
#include "pm_types.h"

#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/disklabel.h>
#include <machine/disklabel.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GPT_SIGNATURE		"EFI PART"
#define GPT_REVISION		0x00010000U
#define GPT_HEADER_SIZE		92U
#define GPT_DEFAULT_ENTRIES	128U
#define GPT_DEFAULT_ENTRY_SIZE	128U
#define GPT_MIN_TOTAL		67ULL
#define MBR_SIGNATURE		0xAA55U
#define FFS1_MAGIC		0x00011954U
#define FFS2_MAGIC		0x19540119U
#define SBLOCK_UFS1		8192ULL
#define SBLOCK_UFS2		65536ULL
#define FFS_MAGIC_OFFSET	1372ULL
#define PM_MAX_EBR_CHAIN	60

typedef struct {
	unsigned char b[16];
} PmGuid;

typedef struct {
	char signature[8];
	uint32_t revision;
	uint32_t header_size;
	uint32_t header_crc;
	uint32_t reserved;
	uint64_t my_lba;
	uint64_t alternate_lba;
	uint64_t first_usable;
	uint64_t last_usable;
	PmGuid disk_guid;
	uint64_t entries_lba;
	uint32_t entry_count;
	uint32_t entry_size;
	uint32_t entries_crc;
} __attribute__((packed)) GptHeader;

typedef struct {
	PmGuid type_guid;
	PmGuid unique_guid;
	uint64_t first_lba;
	uint64_t last_lba;
	uint64_t attrs;
	uint16_t name[36];
} __attribute__((packed)) GptEntry;

typedef struct {
	uint8_t status;
	uint8_t chs_start[3];
	uint8_t type;
	uint8_t chs_end[3];
	uint32_t lba_start;
	uint32_t sectors;
} __attribute__((packed)) MbrEntry;

typedef struct {
	uint64_t abs_start;
	uint32_t count;
	uint8_t type;
	uint8_t status;
} EbrLogical;

static uint16_t
rd16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
rd32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd64(const unsigned char *p)
{
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void
wr16(unsigned char *p, uint16_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
}

static void
wr32(unsigned char *p, uint32_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

static void
wr64(unsigned char *p, uint64_t v)
{
	wr32(p, (uint32_t)v);
	wr32(p + 4, (uint32_t)(v >> 32));
}

static int
is_ext_fs(const char *fs)
{
	return fs != NULL && (strcasecmp(fs, "ext2") == 0 ||
	    strcasecmp(fs, "ext3") == 0 || strcasecmp(fs, "ext4") == 0);
}

static int
buf_is_nonzero(const void *buf, size_t len)
{
	const unsigned char *p = buf;
	size_t i = 0;

	while (i + sizeof(uint64_t) <= len) {
		uint64_t w;

		memcpy(&w, p + i, sizeof w);
		if (w != 0)
			return 1;
		i += sizeof(uint64_t);
	}
	for (; i < len; i++) {
		if (p[i] != 0)
			return 1;
	}
	return 0;
}

static uint64_t
dl_part_off(const struct partition *pp)
{
	return (uint64_t)pp->p_offset | ((uint64_t)pp->p_offseth << 32);
}

static uint64_t
dl_part_size(const struct partition *pp)
{
	return (uint64_t)pp->p_size | ((uint64_t)pp->p_sizeh << 32);
}

static void
dl_part_set(struct partition *pp, uint64_t off, uint64_t size, uint8_t fstype)
{
	pp->p_offset = (uint32_t)off;
	pp->p_offseth = (uint16_t)(off >> 32);
	pp->p_size = (uint32_t)size;
	pp->p_sizeh = (uint16_t)(size >> 32);
	pp->p_fstype = fstype;
}

static int
ext_sb_ready(const unsigned char *sb)
{
	return rd16(sb + 56) == 0xef53 && rd32(sb + 24) == 2 &&
	    (rd32(sb + 96) & (0x4 | 0x8 | 0x10 | 0x10000)) == 0 &&
	    rd32(sb + 0xe4) == 0 && (rd32(sb + 100) & 0x200) == 0;
}

static uint64_t
ext_sb_blocks(const unsigned char *sb)
{
	uint64_t blocks = rd32(sb + 4);

	if (rd32(sb + 96) & 0x80)
		blocks |= (uint64_t)rd32(sb + 0x150) << 32;
	return blocks;
}

static int
pread_full(int fd, void *buf, size_t len, uint64_t off)
{
	unsigned char *p = buf;
	size_t done = 0;

	if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off) {
		errno = EINVAL;
		return -1;
	}
	while (done < len) {
		ssize_t n = pread(fd, p + done, len - done,
		    (off_t)(off + done));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int
pwrite_full(int fd, const void *buf, size_t len, uint64_t off)
{
	const unsigned char *p = buf;
	size_t done = 0;

	if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off) {
		errno = EINVAL;
		return -1;
	}
	while (done < len) {
		ssize_t n = pwrite(fd, p + done, len - done,
		    (off_t)(off + done));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int
pwrite_zero_range(int fd, uint64_t off, uint64_t len)
{
	unsigned char zero[4096];
	uint64_t done = 0;

	memset(zero, 0, sizeof zero);
	while (done < len) {
		size_t chunk = len - done > sizeof zero ?
		    sizeof zero : (size_t)(len - done);

		if (pwrite_full(fd, zero, chunk, off + done) != 0)
			return -1;
		done += chunk;
	}
	return 0;
}

static int
open_reg_image(const char *path, int flags, struct stat *st,
    const char *nonreg_msg, const char *open_prefix, char *err, size_t errlen)
{
	int fd, fl;

	fd = open(path, flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ELOOP || errno == EISDIR || errno == ENXIO)
			snprintf(err, errlen, "%s", nonreg_msg);
		else
			snprintf(err, errlen, "%s: %s", open_prefix,
			    strerror(errno));
		return -1;
	}
	if (fstat(fd, st) != 0 || !S_ISREG(st->st_mode)) {
		snprintf(err, errlen, "%s", nonreg_msg);
		close(fd);
		return -1;
	}
	fl = fcntl(fd, F_GETFL);
	if (fl >= 0 && (fl & O_NONBLOCK) != 0)
		(void)fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
	return fd;
}

static uint32_t
crc32_ieee(const void *data, size_t len)
{
	const unsigned char *p = data;
	uint32_t crc = 0xffffffffU;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= p[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
	}
	return crc ^ 0xffffffffU;
}

static void
guid_format(const PmGuid *g, char *out, size_t outlen)
{
	snprintf(out, outlen,
	    "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
	    g->b[3], g->b[2], g->b[1], g->b[0],
	    g->b[5], g->b[4], g->b[7], g->b[6],
	    g->b[8], g->b[9], g->b[10], g->b[11], g->b[12], g->b[13],
	    g->b[14], g->b[15]);
}

static int
guid_parse(const char *s, PmGuid *g)
{
	unsigned int a, b, c, d, e[6];

	if (s == NULL || sscanf(s, "%8x-%4x-%4x-%4x-%2x%2x%2x%2x%2x%2x",
	    &a, &b, &c, &d, &e[0], &e[1], &e[2], &e[3], &e[4], &e[5]) != 10)
		return -1;
	wr32(g->b, a);
	wr16(g->b + 4, (uint16_t)b);
	wr16(g->b + 6, (uint16_t)c);
	/* Data4 to dwa bajty w kolejności tekstowej (nie little-endian). */
	g->b[8] = (d >> 8) & 0xff;
	g->b[9] = d & 0xff;
	g->b[10] = e[0] & 0xff;
	g->b[11] = e[1] & 0xff;
	g->b[12] = e[2] & 0xff;
	g->b[13] = e[3] & 0xff;
	g->b[14] = e[4] & 0xff;
	g->b[15] = e[5] & 0xff;
	return 0;
}

static int
guid_is_zero(const PmGuid *g)
{
	return rd64(g->b) == 0 && rd64(g->b + 8) == 0;
}

static void
guid_generate(PmGuid *g)
{
	arc4random_buf(g->b, sizeof g->b);
	g->b[7] = (g->b[7] & 0x0f) | 0x40;
	g->b[8] = (g->b[8] & 0x3f) | 0x80;
}

const char *
pm_image_type_from_guid(const char *guid)
{
	return pm_type_name_for_guid(guid);
}

int
pm_image_guid_from_type(const char *type, char *out, size_t outlen)
{
	return pm_type_guid_for(type, NULL, out, outlen);
}

unsigned int
pm_image_mbr_type_from_name(const char *type)
{
	return pm_type_mbr_for(type, 0);
}

const char *
pm_image_name_from_mbr_type(unsigned int type)
{
	return pm_type_name_for_mbr(type);
}

static int
fs_to_fstype(const char *fs)
{
	if (fs == NULL)
		return FS_UNUSED;
	if (pm_fs_is_ffs(fs) || strcasecmp(fs, "4.2BSD") == 0)
		return FS_BSDFFS;
	if (strcasecmp(fs, "swap") == 0)
		return FS_SWAP;
	if (pm_fs_is_fat(fs) || strcasecmp(fs, "msdos") == 0)
		return FS_MSDOS;
	if (strcasecmp(fs, "cd9660") == 0 || strcasecmp(fs, "iso9660") == 0)
		return FS_ISO9660;
	if (is_ext_fs(fs))
		return FS_EXT2FS;
	if (strcasecmp(fs, "NTFS") == 0)
		return FS_NTFS;
	if (strcasecmp(fs, "hfs") == 0 || strcasecmp(fs, "hfsplus") == 0)
		return FS_HFS;
	if (strcasecmp(fs, "udf") == 0)
		return FS_UDF;
	if (pm_format_type(fs))
		return FS_OTHER;
	return FS_UNUSED;
}

/*
 * Typ wpisu disklabel dla partycji MBR/GPT spoza kontenera OpenBSD.
 * Jeśli system plików nie jest znany z modelu, używamy kodu typu MBR,
 * żeby wpis aliasu i-p nie pozostał pusty (jądro wymaga niezerowego
 * rozmiaru, a mount/fsck rozpoznaje system po zawartości).
 */
static int
foreign_fstype(const PmPartition *p)
{
	int fstype = fs_to_fstype(p->fs);

	if (fstype != FS_UNUSED)
		return fstype;
	switch (p->mbr_type) {
	case 0x01:	/* FAT12 */
	case 0x04:	/* FAT16 < 32M */
	case 0x06:	/* FAT16 */
	case 0x0b:	/* FAT32 CHS */
	case 0x0c:	/* FAT32 LBA */
	case 0x0e:	/* FAT16 LBA */
		return FS_MSDOS;
	case 0x07:	/* NTFS / exFAT */
		return FS_NTFS;
	default:
		return FS_UNUSED;
	}
}

static const char *
fstype_to_fs(int fstype)
{
	switch (fstype) {
	case FS_BSDFFS:
		return "ffs";
	case FS_SWAP:
		return "swap";
	case FS_MSDOS:
		return "FAT";
	case FS_ISO9660:
		return "cd9660";
	case FS_EXT2FS:
		/* Wspolny typ dla ext2/ext3/ext4 - potwierdza superblok. */
		return "ext?";
	case FS_NTFS:
		return "NTFS";
	default:
		return "—";
	}
}

static uint16_t
label_checksum(const struct disklabel *dl)
{
	uint16_t nparts = dl->d_npartitions > MAXPARTITIONS ?
	    MAXPARTITIONS : dl->d_npartitions;
	const uint16_t *p = (const uint16_t *)dl;
	const uint16_t *end = (const uint16_t *)
	    &dl->d_partitions[nparts];
	uint16_t sum = 0;

	while (p < end)
		sum ^= *p++;
	return sum;
}

static int
parse_label_buf(const unsigned char *buf, size_t buflen, PmDisk *disk,
    PmPartition *outer, char *err, size_t errlen)
{
	struct disklabel dl;
	size_t hdr, maxparts, copy;
	uint32_t secsize;
	uint16_t nparts;
	unsigned int i;

	hdr = offsetof(struct disklabel, d_partitions[0]);
	if (buflen < hdr || buflen < PM_LABEL_SECTOR_BYTES) {
		if (err != NULL)
			snprintf(err, errlen, "disklabel: bufor za mały");
		return -1;
	}
	memset(&dl, 0, sizeof dl);
	copy = buflen < sizeof dl ? buflen : sizeof dl;
	memcpy(&dl, buf, copy);
	if (dl.d_magic != DISKMAGIC || dl.d_magic2 != DISKMAGIC)
		return -1;
	if (dl.d_npartitions > MAXPARTITIONS) {
		if (err != NULL)
			snprintf(err, errlen,
			    "disklabel: nieprawidłowa liczba partycji");
		return -1;
	}
	secsize = (dl.d_secsize >= PM_LABEL_SECTOR_BYTES &&
	    dl.d_secsize <= 4096 &&
	    (dl.d_secsize & (dl.d_secsize - 1)) == 0) ?
	    dl.d_secsize : PM_LABEL_SECTOR_BYTES;
	if (outer == NULL && dl.d_secsize >= PM_LABEL_SECTOR_BYTES &&
	    dl.d_secsize <= 4096 && (dl.d_secsize & (dl.d_secsize - 1)) == 0) {
		disk->sector_size = secsize;
		if (disk->size_known)
			disk->total_sectors = disk->size / secsize;
	}
	maxparts = (buflen - hdr) / sizeof(struct partition);
	nparts = dl.d_npartitions;
	if ((size_t)nparts > maxparts)
		return -1;
	if ((dl.d_secperunit != 0 || dl.d_secperunith != 0) &&
	    !disk->size_known) {
		uint64_t total = (uint64_t)dl.d_secperunit |
		    ((uint64_t)dl.d_secperunith << 32);

		if (total <= UINT64_MAX / secsize) {
			disk->size = total * secsize;
			disk->size_known = 1;
			disk->total_sectors = total;
		}
	}
	if (dl.d_packname[0] != '\0' && disk->label[0] == '\0')
		snprintf(disk->label, sizeof disk->label, "%.*s",
		    (int)sizeof dl.d_packname, dl.d_packname);
	for (i = 0; i < nparts; i++) {
		uint64_t size_lba, start_lba;
		PmPartition *p;

		if (i == 2)
			continue;	/* partycja c = cały dysk */
		size_lba = dl_part_size(&dl.d_partitions[i]);
		if (size_lba == 0)
			continue;
		start_lba = dl_part_off(&dl.d_partitions[i]);
		if (start_lba > UINT64_MAX / secsize ||
		    size_lba > UINT64_MAX / secsize) {
			disk->write_allowed = 0;
			continue;
		}
		p = outer != NULL ? pm_part_add_child(outer, PM_KIND_LABEL) :
		    pm_disk_add_part(disk, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "%c", 'a' + (int)i);
		strlcpy(p->type, "disklabel", sizeof p->type);
		strlcpy(p->fs, fstype_to_fs(dl.d_partitions[i].p_fstype),
		    sizeof p->fs);
		p->fs_confirmed = 0;
		p->index = i;
		p->sector_size = secsize;
		p->start = start_lba * secsize;
		p->size = size_lba * secsize;
		p->start_known = 1;
		p->size_known = 1;
		p->kind = PM_KIND_LABEL;
	}
	disk->has_disklabel = 1;
	if (outer != NULL)
		outer->has_label = 1;
	return 1;
}

static void img_note_append(PmDisk *, const char *);

static int
read_label_at(int fd, uint64_t off, PmDisk *disk, PmPartition *outer,
    char *err, size_t errlen)
{
	unsigned char buf[PM_LABEL_SECTOR_BYTES];
	struct disklabel dl;
	size_t copy;
	uint16_t stored;

	if (pread_full(fd, buf, sizeof buf, off) != 0)
		return -1;
	memset(&dl, 0, sizeof dl);
	copy = sizeof buf < sizeof dl ? sizeof buf : sizeof dl;
	memcpy(&dl, buf, copy);
	if (dl.d_magic != DISKMAGIC || dl.d_magic2 != DISKMAGIC)
		return -1;
	if (dl.d_npartitions > MAXPARTITIONS) {
		img_note_append(disk,
		    "disklabel: nieprawidłowa liczba partycji - zapis "
		    "zablokowany");
		disk->write_allowed = 0;
		return -1;
	}
	stored = dl.d_checksum;
	dl.d_checksum = 0;
	if (label_checksum(&dl) != stored && disk->note[0] == '\0')
		strlcpy(disk->note,
		    "disklabel: suma kontrolna niezgodna (odczyt mimo to)",
		    sizeof disk->note);
	return parse_label_buf(buf, sizeof buf, disk, outer, err, errlen);
}

static int
part_cmp_start(const void *a, const void *b)
{
	const PmPartition *pa = a;
	const PmPartition *pb = b;

	if (pa->start < pb->start)
		return -1;
	if (pa->start > pb->start)
		return 1;
	return 0;
}

static void
sort_parts(PmDisk *disk)
{
	if (disk->part_count > 1)
		qsort(disk->parts, disk->part_count, sizeof *disk->parts,
		    part_cmp_start);
}

/*
 * Dopisuje komunikat o integralności, nie nadpisując wcześniejszej noty
 * (np. ostrzeżenia o sumie kontrolnej disklabel).
 */
static void
img_note_append(PmDisk *disk, const char *msg)
{
	if (disk == NULL || msg == NULL || msg[0] == '\0')
		return;
	if (disk->note[0] != '\0')
		strlcat(disk->note, " ", sizeof disk->note);
	strlcat(disk->note, msg, sizeof disk->note);
}

/*
 * Sprawdza pojedynczy nagłówek GPT: sygnaturę, wersję, rozmiar, pole
 * reserved oraz CRC nagłówka (z wyzerowanym polem CRC, zgodnie z UEFI).
 */
static int
gpt_header_ok(const unsigned char *buf, uint32_t ss, GptHeader *h,
    char *err, size_t errlen)
{
	unsigned char tmp[4096];

	if (ss > sizeof tmp) {
		snprintf(err, errlen, "GPT: nieobsługiwany rozmiar sektora");
		return -1;
	}
	if (memcmp(buf, GPT_SIGNATURE, 8) != 0) {
		snprintf(err, errlen, "GPT: brak sygnatury nagłówka");
		return -1;
	}
	memcpy(h, buf, sizeof *h);
	if (h->revision != GPT_REVISION) {
		snprintf(err, errlen, "GPT: nieznana wersja nagłówka 0x%08x",
		    h->revision);
		return -1;
	}
	if (h->header_size < GPT_HEADER_SIZE || h->header_size > ss) {
		snprintf(err, errlen, "GPT: nieprawidłowy rozmiar nagłówka");
		return -1;
	}
	if (h->reserved != 0) {
		snprintf(err, errlen, "GPT: pole reserved nagłówka niezerowe");
		return -1;
	}
	if (h->entry_count == 0 || h->entry_count > 4096 ||
	    h->entry_size < 128 || h->entry_size > 1024 ||
	    (h->entry_size % 8) != 0) {
		snprintf(err, errlen, "GPT: nieprawidłowa tablica wpisów");
		return -1;
	}
	memcpy(tmp, buf, h->header_size);
	wr32(tmp + 16, 0);
	if (crc32_ieee(tmp, h->header_size) != h->header_crc) {
		snprintf(err, errlen, "GPT: suma kontrolna nagłówka niezgodna");
		return -1;
	}
	return 0;
}

/*
 * Waliduje już odczytany główny nagłówek i wpisy GPT wraz z kopią zapasową
 * (bez ponownego odczytu nagłówka/wpisów głównych).
 */
static int
gpt_primary_bounds_ok(const GptHeader *h, uint64_t total, uint32_t ss,
    size_t *elen_out, char *err, size_t errlen)
{
	size_t elen;

	if (h->my_lba != 1) {
		snprintf(err, errlen, "GPT: główny nagłówek nie na LBA 1");
		return -1;
	}
	if (h->alternate_lba <= 1 || h->alternate_lba >= total) {
		snprintf(err, errlen, "GPT: kopia zapasowa poza nośnikiem");
		return -1;
	}
	if (h->first_usable > h->last_usable || h->last_usable >= total) {
		snprintf(err, errlen, "GPT: nieprawidłowe granice użyteczne");
		return -1;
	}
	if (h->entries_lba < 2 || h->entries_lba >= h->alternate_lba) {
		snprintf(err, errlen, "GPT: tablica wpisów poza obszarem");
		return -1;
	}
	elen = (size_t)h->entry_count * h->entry_size;
	if (elen == 0 || elen > 16U * 1024U * 1024U) {
		snprintf(err, errlen, "GPT: tablica wpisów ma zły rozmiar");
		return -1;
	}
	{
		uint64_t esecs = (elen + ss - 1) / ss;

		if (h->alternate_lba < esecs ||
		    h->entries_lba > h->alternate_lba - esecs) {
			snprintf(err, errlen,
			    "GPT: tablica wpisów nachodzi na kopię");
			return -1;
		}
	}
	if (elen_out != NULL)
		*elen_out = elen;
	return 0;
}

static int
validate_gpt_loaded_fd(int fd, uint64_t total_bytes, uint32_t ss,
    const unsigned char *hdrbuf, const unsigned char *entries, size_t elen,
    char *err, size_t errlen)
{
	unsigned char bhdrbuf[4096];
	unsigned char *bentries = NULL;
	GptHeader h, bh;
	uint64_t total = total_bytes / ss, bentries_lba;
	size_t want_elen;
	uint32_t i;

	if (total_bytes < (uint64_t)ss * 3 || ss > sizeof bhdrbuf) {
		snprintf(err, errlen, "GPT: nośnik za mały");
		return -1;
	}
	if (gpt_header_ok(hdrbuf, ss, &h, err, errlen) != 0 ||
	    gpt_primary_bounds_ok(&h, total, ss, &want_elen, err, errlen) != 0)
		return -1;
	if (elen != want_elen) {
		snprintf(err, errlen, "GPT: tablica wpisów ma zły rozmiar");
		return -1;
	}
	if (crc32_ieee(entries, elen) != h.entries_crc) {
		snprintf(err, errlen, "GPT: suma kontrolna wpisów niezgodna");
		return -1;
	}
	if (h.alternate_lba < (elen + ss - 1) / ss) {
		snprintf(err, errlen, "GPT: brak miejsca na kopię wpisów");
		return -1;
	}
	bentries_lba = h.alternate_lba - (elen + ss - 1) / ss;
	if (bentries_lba <= h.entries_lba) {
		snprintf(err, errlen, "GPT: brak miejsca na kopię wpisów");
		return -1;
	}
	if (pread_full(fd, bhdrbuf, ss, h.alternate_lba * ss) != 0 ||
	    gpt_header_ok(bhdrbuf, ss, &bh, err, errlen) != 0)
		return -1;
	if (bh.my_lba != h.alternate_lba || bh.alternate_lba != 1) {
		snprintf(err, errlen, "GPT: kopia wskazuje złe LBA");
		return -1;
	}
	if (bh.entries_lba != bentries_lba) {
		snprintf(err, errlen, "GPT: kopia tablicy w złym miejscu");
		return -1;
	}
	if (bh.entry_count != h.entry_count || bh.entry_size != h.entry_size ||
	    bh.first_usable != h.first_usable ||
	    bh.last_usable != h.last_usable ||
	    memcmp(bh.disk_guid.b, h.disk_guid.b, 16) != 0 ||
	    bh.entries_crc != h.entries_crc) {
		snprintf(err, errlen,
		    "GPT: kopia nagłówka niezgodna z głównym");
		return -1;
	}
	bentries = malloc(elen);
	if (bentries == NULL) {
		snprintf(err, errlen, "GPT: brak pamięci");
		return -1;
	}
	if (pread_full(fd, bentries, elen, bentries_lba * ss) != 0) {
		snprintf(err, errlen, "GPT: nie można odczytać kopii wpisów");
		free(bentries);
		return -1;
	}
	if (crc32_ieee(bentries, elen) != bh.entries_crc) {
		snprintf(err, errlen,
		    "GPT: suma kontrolna kopii wpisów niezgodna");
		free(bentries);
		return -1;
	}
	if (memcmp(entries, bentries, elen) != 0) {
		snprintf(err, errlen, "GPT: wpisy główne i zapasowe różnią się");
		free(bentries);
		return -1;
	}
	free(bentries);
	/* Wpisy muszą mieścić się w obszarze użytecznym. */
	for (i = 0; i < h.entry_count; i++) {
		GptEntry e;

		memcpy(&e, entries + (size_t)i * h.entry_size, sizeof e);
		if (guid_is_zero(&e.type_guid))
			continue;
		if (e.first_lba < h.first_usable ||
		    e.last_lba > h.last_usable || e.last_lba < e.first_lba) {
			snprintf(err, errlen,
			    "GPT: wpis %u poza obszarem użytecznym", i + 1);
			return -1;
		}
	}
	return 0;
}

/*
 * Pełna walidacja GPT na deskryptorze: oba nagłówki, obie tablice wpisów,
 * CRC, granice i wzajemna spójność kopii głównej z zapasową.
 * Zwraca 0 = spójny GPT, 1 = brak GPT, -1 = uszkodzony/niespójny.
 */
static int
validate_gpt_fd(int fd, uint64_t total_bytes, uint32_t ss, char *err,
    size_t errlen)
{
	unsigned char hdrbuf[4096];
	unsigned char *entries;
	GptHeader h;
	uint64_t total = total_bytes / ss;
	size_t elen;
	int rc;

	if (total_bytes < (uint64_t)ss * 3 || ss > sizeof hdrbuf) {
		snprintf(err, errlen, "GPT: nośnik za mały");
		return -1;
	}
	if (pread_full(fd, hdrbuf, ss, ss) != 0) {
		snprintf(err, errlen, "GPT: nie można odczytać nagłówka");
		return -1;
	}
	if (memcmp(hdrbuf, GPT_SIGNATURE, 8) != 0)
		return 1;
	if (gpt_header_ok(hdrbuf, ss, &h, err, errlen) != 0 ||
	    gpt_primary_bounds_ok(&h, total, ss, &elen, err, errlen) != 0)
		return -1;
	entries = malloc(elen);
	if (entries == NULL) {
		snprintf(err, errlen, "GPT: brak pamięci");
		return -1;
	}
	if (pread_full(fd, entries, elen, h.entries_lba * ss) != 0) {
		snprintf(err, errlen, "GPT: nie można odczytać wpisów");
		free(entries);
		return -1;
	}
	rc = validate_gpt_loaded_fd(fd, total_bytes, ss, hdrbuf, entries, elen,
	    err, errlen);
	free(entries);
	return rc;
}

static uint32_t
detect_gpt_sector_size(int fd)
{
	unsigned char probe[512];

	if (pread_full(fd, probe, sizeof probe, 4096) == 0 &&
	    memcmp(probe, GPT_SIGNATURE, 8) == 0)
		return 4096;
	if (pread_full(fd, probe, sizeof probe, 512) == 0 &&
	    memcmp(probe, GPT_SIGNATURE, 8) == 0)
		return 512;
	return 512;
}

/* Publiczna kontrola integralności dla backendu urządzeń (S-02). */
int
pm_image_integrity_fd(int fd, uint64_t total_bytes, char *err, size_t errlen)
{
	uint32_t ss;
	int rc;

	if (fd < 0 || total_bytes < 4096) {
		snprintf(err, errlen, "Nieprawidłowy nośnik do walidacji");
		return -1;
	}
	ss = detect_gpt_sector_size(fd);
	rc = validate_gpt_fd(fd, total_bytes, ss, err, errlen);
	if (rc == 1) {
		/* Brak GPT: sprawdź spójność protective MBR. */
		unsigned char sec[512];
		int i;

		if (pread_full(fd, sec, sizeof sec, 0) != 0) {
			snprintf(err, errlen, "Nie można odczytać sektora 0");
			return -1;
		}
		if (rd16(sec + 510) != MBR_SIGNATURE)
			return 1;	/* brak tablicy - dozwolony stan */
		for (i = 0; i < 4; i++) {
			if (sec[446 + i * 16 + 4] == 0xee) {
				snprintf(err, errlen,
				    "MBR ochronny wskazuje GPT, ale nagłówek "
				    "GPT jest nieczytelny lub uszkodzony");
				return -1;
			}
		}
		return 0;
	}
	return rc;
}

static int
load_gpt(int fd, PmDisk *disk, uint64_t file_size, uint32_t ss,
    int require_valid, char *err, size_t errlen)
{
	unsigned char hdrbuf[4096];
	GptHeader h;
	unsigned char *entries = NULL;
	char ierr[256] = "";
	size_t entries_len;
	uint64_t total = file_size / ss;
	uint32_t i;
	int integrity;

	if (ss > sizeof hdrbuf ||
	    pread_full(fd, hdrbuf, ss, (uint64_t)ss) != 0) {
		if (err != NULL)
			snprintf(err, errlen,
			    "GPT: nie można odczytać nagłówka");
		return -1;
	}
	if (memcmp(hdrbuf, GPT_SIGNATURE, 8) != 0)
		return -1;
	memcpy(&h, hdrbuf, sizeof h);
	if (h.entry_count == 0 || h.entry_count > 4096 ||
	    h.entry_size < 128 || h.entry_size > 1024 ||
	    (h.entry_size % 8) != 0) {
		img_note_append(disk,
		    "GPT: nieprawidłowa tablica wpisów - zapis zablokowany");
		disk->write_allowed = 0;
		if (err != NULL)
			snprintf(err, errlen,
			    "GPT: nieprawidłowa tablica wpisów");
		return -1;
	}
	entries_len = (size_t)h.entry_count * h.entry_size;
	if (h.entries_lba > file_size / ss ||
	    entries_len > file_size - h.entries_lba * ss) {
		if (err != NULL)
			snprintf(err, errlen, "GPT: nie można odczytać wpisów");
		return -1;
	}
	entries = malloc(entries_len);
	if (entries == NULL) {
		if (err != NULL)
			snprintf(err, errlen, "GPT: brak pamięci");
		return -1;
	}
	if (pread_full(fd, entries, entries_len, h.entries_lba * ss) != 0) {
		free(entries);
		if (err != NULL)
			snprintf(err, errlen, "GPT: nie można odczytać wpisów");
		return -1;
	}
	/*
	 * Integralnosc: CRC obu naglowkow i obu tablic, granice oraz
	 * zgodnosc kopii glownej z zapasowa. Kazda niespojnosc blokuje
	 * zapis, nawet jesli tekstowy fdisk potrafil odczytac wpisy.
	 */
	integrity = validate_gpt_loaded_fd(fd, file_size, ss, hdrbuf, entries,
	    entries_len, ierr, sizeof ierr);
	if (integrity != 0) {
		if (require_valid) {
			if (err != NULL)
				strlcpy(err, ierr[0] != '\0' ? ierr :
				    "GPT: niespojna kopia glowna/zapasowa",
				    errlen);
			free(entries);
			return -1;
		}
		img_note_append(disk, ierr[0] != '\0' ? ierr :
		    "GPT: niespojna kopia glowna/zapasowa");
		img_note_append(disk, "zapis zablokowany");
		disk->write_allowed = 0;
		disk->gpt_valid = 0;
	} else {
		disk->gpt_valid = 1;
	}

	disk->scheme = PM_SCHEME_GPT;
	disk->sector_size = ss;
	disk->total_sectors = total;
	disk->size = total * ss;
	disk->size_known = 1;
	disk->first_usable_lba = h.first_usable;
	disk->last_usable_lba = h.last_usable;
	disk->gpt_entries_lba = h.entries_lba;
	disk->gpt_backup_lba = h.alternate_lba;
	disk->gpt_entry_count = h.entry_count;
	disk->gpt_entry_size = h.entry_size;
	guid_format(&h.disk_guid, disk->gpt_disk_guid,
	    sizeof disk->gpt_disk_guid);

	for (i = 0; i < h.entry_count; i++) {
		GptEntry e;
		PmPartition *p;
		char guid[40];
		size_t j;

		memcpy(&e, entries + (size_t)i * h.entry_size, sizeof e);
		if (guid_is_zero(&e.type_guid))
			continue;
		p = pm_disk_add_part(disk, PM_KIND_GPT);
		if (p == NULL) {
			free(entries);
			return -1;
		}
		guid_format(&e.type_guid, guid, sizeof guid);
		snprintf(p->id, sizeof p->id, "GPT %u", i + 1);
		strlcpy(p->type_guid, guid, sizeof p->type_guid);
		guid_format(&e.unique_guid, p->unique_guid,
		    sizeof p->unique_guid);
		strlcpy(p->type, pm_image_type_from_guid(guid), sizeof p->type);
		strlcpy(p->fs,
		    strcasecmp(guid,
		    "C12A7328-F81F-11D2-BA4B-00A0C93EC93B") == 0 ? "FAT" : "",
		    sizeof p->fs);
		for (j = 0; j < 36; j++)
			p->name[j] = (char)(e.name[j] & 0xff);
		p->name[36] = '\0';
		p->index = i + 1;
		p->sector_size = ss;
		if (e.first_lba <= UINT64_MAX / ss) {
			p->start = e.first_lba * ss;
			p->start_known = 1;
		} else {
			p->start = 0;
			p->start_known = 0;
			disk->write_allowed = 0;
		}
		if (e.last_lba >= e.first_lba &&
		    e.last_lba - e.first_lba < UINT64_MAX / ss) {
			p->size = (e.last_lba - e.first_lba + 1) * ss;
			p->size_known = 1;
		} else {
			p->size = 0;
			p->size_known = 0;
			disk->write_allowed = 0;
		}
		p->bootable = (e.attrs & 4) != 0;
		p->has_label = strcmp(p->type, "OpenBSD") == 0;
	}
	free(entries);
	sort_parts(disk);
	return 0;
}

int
pm_image_gpt_metadata_fd(int fd, const PmDisk *before, PmDisk *after,
    char *err, size_t errlen)
{
	PmDisk raw;
	size_t i, j, k;
	int rc = -1;

	memset(&raw, 0, sizeof raw);
	if (before->scheme != PM_SCHEME_GPT ||
	    after->scheme != PM_SCHEME_GPT ||
	    (before->sector_size != 512 && before->sector_size != 4096))
		return -1;
	if (load_gpt(fd, &raw, before->size, before->sector_size, 1, err,
	    errlen) != 0 || !raw.gpt_valid)
		goto out;
	if (raw.part_count != before->part_count)
		goto mismatch;
	for (i = 0; i < before->part_count; i++) {
		const PmPartition *p = &before->parts[i], *match = NULL;
		size_t matches = 0;

		for (j = 0; j < raw.part_count; j++) {
			const PmPartition *q = &raw.parts[j];

			if (p->kind == PM_KIND_GPT && p->start_known &&
			    p->size_known && p->start == q->start &&
			    p->size == q->size) {
				match = q;
				matches++;
			}
		}
		if (matches != 1 || p->index != match->index ||
		    (p->type_guid[0] &&
		    strcasecmp(p->type_guid, match->type_guid) != 0) ||
		    (p->unique_guid[0] &&
		    strcasecmp(p->unique_guid, match->unique_guid) != 0))
			goto mismatch;
		for (k = 0; k < after->part_count; k++) {
			PmPartition *q = &after->parts[k];

			/* Deleted/replaced entries must not inherit identity. */
			if (q->kind != PM_KIND_GPT || strcmp(q->id, p->id) ||
			    q->start != p->start || strcmp(q->type, p->type))
				continue;
			strlcpy(q->type_guid, match->type_guid,
			    sizeof q->type_guid);
			strlcpy(q->unique_guid, match->unique_guid,
			    sizeof q->unique_guid);
			q->index = match->index; /* writer uses one-based slots */
		}
	}
	after->gpt_entries_lba = raw.gpt_entries_lba;
	after->gpt_backup_lba = raw.gpt_backup_lba;
	after->gpt_entry_count = raw.gpt_entry_count;
	after->gpt_entry_size = raw.gpt_entry_size;
	after->first_usable_lba = raw.first_usable_lba;
	after->last_usable_lba = raw.last_usable_lba;
	strlcpy(after->gpt_disk_guid, raw.gpt_disk_guid,
	    sizeof after->gpt_disk_guid);
	rc = 0;
	goto out;
mismatch:
	snprintf(err, errlen,
	    "GPT: unedited device model differs from raw table");
out:
	pm_disk_free(&raw);
	return rc;
}

static int
validate_ebr_chain_fd(int fd, uint64_t ext_start, uint64_t ext_size,
    uint64_t total_sectors, uint32_t ss, EbrLogical *recs, size_t *nrecs,
    char *err, size_t errlen)
{
	unsigned char ebr[512];
	uint64_t ebr_lba = ext_start;
	uint64_t ext_end;
	uint64_t prev_end = ext_start;
	int step;

	if (nrecs != NULL)
		*nrecs = 0;
	if (ss != 512 || ext_size == 0 || ext_start > total_sectors ||
	    ext_size > total_sectors - ext_start) {
		if (err != NULL)
			snprintf(err, errlen,
			    "EBR: partycja rozszerzona poza granicami dysku");
		return -1;
	}
	ext_end = ext_start + ext_size;
	for (step = 0; step < PM_MAX_EBR_CHAIN; step++) {
		const unsigned char *e0, *e1;
		uint32_t rel_start, count, next_rel, next_cnt;
		uint64_t abs_start, abs_end, next_lba;

		if (pread_full(fd, ebr, sizeof ebr, ebr_lba * 512ULL) != 0) {
			if (err != NULL)
				snprintf(err, errlen,
				    "EBR: błąd odczytu sektora LBA %llu",
				    (unsigned long long)ebr_lba);
			return -1;
		}
		if (step == 0 && (!buf_is_nonzero(ebr, sizeof ebr) ||
		    rd16(ebr + 510) != MBR_SIGNATURE))
			return 0; /* pusta partycja rozszerzona */
		if (rd16(ebr + 510) != MBR_SIGNATURE) {
			if (err != NULL)
				snprintf(err, errlen,
				    "EBR: brak sygnatury 0xAA55 w LBA %llu",
				    (unsigned long long)ebr_lba);
			return -1;
		}
		e0 = ebr + 446;
		e1 = ebr + 446 + 16;
		if (e0[4] != 0) {
			if (e0[4] == 0x05 || e0[4] == 0x0f || e0[4] == 0x85) {
				if (err != NULL)
					snprintf(err, errlen,
					    "EBR: zagnieżdżona partycja "
					    "rozszerzona w LBA %llu",
					    (unsigned long long)ebr_lba);
				return -1;
			}
			rel_start = rd32(e0 + 8);
			count = rd32(e0 + 12);
			if (rel_start == 0 || count == 0) {
				if (err != NULL)
					snprintf(err, errlen,
					    "EBR: zerowy wpis logiczny w "
					    "LBA %llu",
					    (unsigned long long)ebr_lba);
				return -1;
			}
			if (rel_start > ext_end - ebr_lba ||
			    count > ext_end - (ebr_lba + rel_start)) {
				if (err != NULL)
					snprintf(err, errlen,
					    "EBR: partycja logiczna poza "
					    "rozszerzoną lub nakładająca się");
				return -1;
			}
			abs_start = ebr_lba + rel_start;
			abs_end = abs_start + count;
			if (abs_start < prev_end || abs_end > ext_end) {
				if (err != NULL)
					snprintf(err, errlen,
					    "EBR: partycja logiczna poza "
					    "rozszerzoną lub nakładająca się");
				return -1;
			}
			if (recs != NULL && nrecs != NULL) {
				recs[*nrecs].abs_start = abs_start;
				recs[*nrecs].count = count;
				recs[*nrecs].type = e0[4];
				recs[*nrecs].status = e0[0];
				(*nrecs)++;
			}
			prev_end = abs_end;
		}
		if (e1[4] == 0)
			return 0;
		if (e1[4] != 0x05 && e1[4] != 0x0f && e1[4] != 0x85) {
			if (err != NULL)
				snprintf(err, errlen,
				    "EBR: nieprawidłowy typ łącza 0x%02x",
				    e1[4]);
			return -1;
		}
		next_rel = rd32(e1 + 8);
		next_cnt = rd32(e1 + 12);
		if (next_rel == 0 || next_cnt == 0 ||
		    next_rel >= ext_end - ext_start) {
			if (err != NULL)
				snprintf(err, errlen,
				    "EBR: pętla lub nieprawidłowe łącze w "
				    "LBA %llu", (unsigned long long)ebr_lba);
			return -1;
		}
		next_lba = ext_start + next_rel;
		if (next_lba <= ebr_lba || next_lba >= ext_end) {
			if (err != NULL)
				snprintf(err, errlen,
				    "EBR: pętla lub nieprawidłowe łącze w "
				    "LBA %llu", (unsigned long long)ebr_lba);
			return -1;
		}
		ebr_lba = next_lba;
	}
	if (err != NULL)
		snprintf(err, errlen,
		    "EBR: przekroczono maksymalną długość łańcucha");
	return -1;
}

int
pm_image_load_ebr_fd(int fd, PmDisk *disk, uint64_t file_size,
    uint32_t ss, char *err, size_t errlen)
{
	size_t i;
	uint64_t total, log_idx = 4;

	if (fd < 0 || disk == NULL || ss != 512)
		return 0;
	total = file_size / ss;
	for (i = 0; i < disk->part_count; i++) {
		PmPartition *ext = &disk->parts[i];
		EbrLogical recs[PM_MAX_EBR_CHAIN];
		size_t nrecs = 0, ci, r;

		if (!pm_is_mbr_extended(ext) || !ext->start_known ||
		    !ext->size_known)
			continue;
		if (validate_ebr_chain_fd(fd, pm_partition_start_lba(ext),
		    pm_partition_size_lba(ext), total, ss, recs, &nrecs, err,
		    errlen) != 0)
			return -1;
		for (ci = 0; ci < ext->child_count; ci++) {
			free(ext->children[ci].children);
			ext->children[ci].children = NULL;
		}
		ext->child_count = 0;
		for (r = 0; r < nrecs; r++) {
			PmPartition *lp = pm_part_add_child(ext,
			    PM_KIND_LOGICAL);

			if (lp == NULL)
				return -1;
			snprintf(lp->id, sizeof lp->id, "MBR %llu",
			    (unsigned long long)log_idx);
			strlcpy(lp->type,
			    pm_image_name_from_mbr_type(recs[r].type),
			    sizeof lp->type);
			lp->mbr_type = recs[r].type;
			lp->index = log_idx++;
			lp->sector_size = ss;
			lp->start = recs[r].abs_start * ss;
			lp->size = (uint64_t)recs[r].count * ss;
			lp->start_known = 1;
			lp->size_known = 1;
			lp->bootable = recs[r].status == 0x80;
			lp->has_label = 0;
		}
	}
	return 0;
}

static int
load_mbr(int fd, PmDisk *disk, uint64_t file_size, uint32_t ss, char *err,
    size_t errlen)
{
	unsigned char sec[512];
	uint64_t total = file_size / ss;
	uint32_t i;

	if (ss != 512 || pread_full(fd, sec, sizeof sec, 0) != 0)
		return -1;
	if (rd16(sec + 510) != MBR_SIGNATURE)
		return 0;
	for (i = 0; i < 4; i++) {
		if (sec[446 + i * 16 + 4] == 0xee) {
			disk->scheme = PM_SCHEME_UNKNOWN;
			disk->write_allowed = 0;
			strlcpy(disk->note,
			    "Tablica protective MBR wskazuje GPT, ale "
			    "nagłówek GPT jest nieczytelny", sizeof disk->note);
			return 0;
		}
	}
	disk->scheme = PM_SCHEME_MBR;
	disk->sector_size = ss;
	disk->total_sectors = total;
	disk->size = total * ss;
	disk->size_known = 1;
	disk->first_usable_lba = 0;
	disk->last_usable_lba = total > 0 ? total - 1 : 0;
	for (i = 0; i < 4; i++) {
		const unsigned char *e = sec + 446 + i * 16;
		uint32_t start = rd32(e + 8);
		uint32_t count = rd32(e + 12);
		PmPartition *p;

		if (e[4] == 0 || start == 0 || count == 0)
			continue;
		p = pm_disk_add_part(disk, PM_KIND_MBR);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "MBR %u", i);
		strlcpy(p->type, pm_image_name_from_mbr_type(e[4]),
		    sizeof p->type);
		p->mbr_type = e[4];
		p->index = i;
		p->sector_size = ss;
		p->start = (uint64_t)start * ss;
		p->size = (uint64_t)count * ss;
		p->start_known = 1;
		p->size_known = 1;
		p->bootable = e[0] == 0x80;
		p->has_label = (e[4] == 0xa6);
	}
	if (pm_image_load_ebr_fd(fd, disk, file_size, ss, err, errlen) != 0) {
		disk->write_allowed = 0;
		snprintf(disk->note, sizeof disk->note,
		    "Uszkodzony łańcuch EBR: %s",
		    err != NULL && err[0] ? err : "błąd integralności");
		sort_parts(disk);
		return 1;
	}
	sort_parts(disk);
	return 1;
}

static int ext_partition_ready_fd(int, const PmPartition *);

static void
probe_part_fs(int fd, PmPartition *p)
{
	if (strcasecmp(p->fs, "swap") == 0 || !p->start_known || !p->size_known)
		return;
	{
		char det[32] = "";

		pm_image_probe_fs_fd(fd, p, det, sizeof det);
		if (det[0] != '\0') {
			strlcpy(p->fs, det, sizeof p->fs);
			p->fs_confirmed = 1;
		} else {
			p->fs_confirmed = 0;
		}
	}
}

/*
 * Uzupełnia fs na podstawie sygnatur w już otwartym deskryptorze obrazu.
 * Dzięki temu zmniejszanie partycji nie jest dozwolone "w ciemno" tylko
 * dlatego, że parser tablicy nie znał systemu plików.
 */
static void
probe_fs_model(int fd, PmPartition *parts, size_t count)
{
	size_t i, j;

	for (i = 0; i < count; i++) {
		PmPartition *p = &parts[i];

		if (p->child_count == 0 && !p->has_label)
			probe_part_fs(fd, p);
		p->ext_resize_ready = ext_partition_ready_fd(fd, p);
		for (j = 0; j < p->child_count; j++) {
			PmPartition *c = &p->children[j];

			c->ext_resize_ready = ext_partition_ready_fd(fd, c);
			probe_part_fs(fd, c);
		}
	}
}

int
pm_image_load(const char *path, PmDiskList *list, char *err, size_t errlen)
{
	struct stat st;
	PmDisk *disk;
	const char *base;
	char iid[PM_IDENTITY_LEN], ierr[256] = "";
	uint32_t ss;
	int fd, rc;
	uint64_t file_size;
	size_t i;

	if (path == NULL || list == NULL)
		return -1;
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (err != NULL)
			snprintf(err, errlen, "Nie można otworzyć obrazu %s: %s",
			    path, strerror(errno));
		return -1;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		if (err != NULL)
			snprintf(err, errlen,
			    "%s nie jest zwykłym plikiem obrazu", path);
		close(fd);
		return -1;
	}
	file_size = (uint64_t)st.st_size;
	if (file_size < 4096) {
		if (err != NULL)
			snprintf(err, errlen, "Obraz %s jest za mały", path);
		close(fd);
		return -1;
	}
	ss = detect_gpt_sector_size(fd);

	disk = pm_disklist_add(list);
	if (disk == NULL) {
		close(fd);
		return -1;
	}
	disk->image_backed = 1;
	disk->write_allowed = 1;
	disk->virtual_disk = 1;
	strlcpy(disk->image_path, path, sizeof disk->image_path);
	strlcpy(disk->dev, path, sizeof disk->dev);
	strlcpy(disk->bus, "obraz pliku", sizeof disk->bus);
	strlcpy(disk->model, "Obraz dysku", sizeof disk->model);
	strlcpy(disk->note,
	    "Obraz pliku: zapis dozwolony wyłącznie przez backend obrazów",
	    sizeof disk->note);
	base = strrchr(path, '/');
	strlcpy(disk->name, base != NULL ? base + 1 : path, sizeof disk->name);

	disk->scheme = PM_SCHEME_NONE;
	disk->sector_size = ss;
	disk->total_sectors = file_size / ss;
	disk->size = file_size;
	disk->size_known = 1;
	disk->first_usable_lba = 0;
	disk->last_usable_lba = disk->total_sectors > 0 ?
	    disk->total_sectors - 1 : 0;

	rc = load_gpt(fd, disk, file_size, ss, 0, err, errlen);
	if (rc != 0 && disk->scheme == PM_SCHEME_NONE)
		rc = load_mbr(fd, disk, file_size, ss, err, errlen);
	if (rc < 0) {
		pm_disk_free(disk);
		memset(disk, 0, sizeof *disk);
		list->count--;
		close(fd);
		return -1;
	}

	/* Etykiety disklabel wewnątrz partycji OpenBSD. */
	for (i = 0; i < disk->part_count; i++) {
		PmPartition *p = &disk->parts[i];
		uint32_t pss = p->sector_size != 0 ? p->sector_size : 512;

		if (!p->has_label || !p->start_known ||
		    p->start > file_size || pss > file_size - p->start)
			continue;
		(void)read_label_at(fd, pm_disklabel_offset_for(p), disk, p,
		    NULL, 0);
		if (p->child_count > 0)
			strlcpy(p->fs, "disklabel", sizeof p->fs);
	}
	/* Etykieta całego nośnika (brak GPT/MBR). */
	if (disk->scheme == PM_SCHEME_NONE && disk->part_count == 0) {
		if (read_label_at(fd, PM_LABEL_SECTOR_BYTES, disk, NULL, NULL,
		    0) > 0) {
			disk->label_offset = PM_LABEL_SECTOR_BYTES;
			disk->first_usable_lba = 0;
			disk->last_usable_lba = disk->total_sectors > 0 ?
			    disk->total_sectors - 1 : 0;
		}
	}
	/*
	 * Wpisy aliasów i-p (FAT32/NTFS) leżą poza kontenerem OpenBSD.
	 * Przenosimy je na właściwe partycje MBR/GPT, żeby model po
	 * odczycie miał taką samą strukturę jak model przed zapisem.
	 */
	(void)pm_adopt_foreign_label_entries(disk);
	probe_fs_model(fd, disk->parts, disk->part_count);

	/*
	 * Tozsamosc nosnika (K-02): hash surowych sektorow tego samego
	 * deskryptora, ktory wlasnie odczytano.
	 */
	if (pm_identity_medium_fd(fd, file_size, ss, iid, sizeof iid,
	    ierr, sizeof ierr) == 0) {
		strlcpy(disk->identity, iid, sizeof disk->identity);
		strlcpy(disk->identity_source, PM_IDENTITY_SRC_RAW,
		    sizeof disk->identity_source);
	} else if (pm_identity_model(disk, iid, sizeof iid) == 0) {
		strlcpy(disk->identity, iid, sizeof disk->identity);
		strlcpy(disk->identity_source, PM_IDENTITY_SRC_MODEL,
		    sizeof disk->identity_source);
	} else {
		img_note_append(disk,
		    "Brak trwalej tozsamosci nosnika - zapis zablokowany");
		disk->write_allowed = 0;
	}

	if (pm_disk_validate(disk, NULL, 0) != 0) {
		disk->write_allowed = 0;
		if (disk->note[0] == '\0')
			strlcpy(disk->note,
			    "Model obrazu ma niespójną geometrię; operacje "
			    "zapisu zablokowane", sizeof disk->note);
	}
	if (disk->note[0] == '\0')
		strlcpy(disk->note,
		    "Obraz pliku: zapis przez backend obrazów (kopia atomowa)",
		    sizeof disk->note);
	close(fd);
	return 0;
}

/* --- zapis ------------------------------------------------------------ */

static int
write_gpt_header(int fd, unsigned char *hdr, uint32_t ss, uint64_t my_lba,
    uint64_t alt_lba, uint64_t first, uint64_t last, const PmGuid *disk_guid,
    uint64_t entries_lba, uint32_t count, uint32_t esize, uint32_t entries_crc)
{
	memset(hdr, 0, ss);
	memcpy(hdr, GPT_SIGNATURE, 8);
	wr32(hdr + 8, GPT_REVISION);
	wr32(hdr + 12, GPT_HEADER_SIZE);
	wr32(hdr + 16, 0);
	wr32(hdr + 20, 0);
	wr64(hdr + 24, my_lba);
	wr64(hdr + 32, alt_lba);
	wr64(hdr + 40, first);
	wr64(hdr + 48, last);
	memcpy(hdr + 56, disk_guid->b, 16);
	wr64(hdr + 72, entries_lba);
	wr32(hdr + 80, count);
	wr32(hdr + 84, esize);
	wr32(hdr + 88, entries_crc);
	wr32(hdr + 16, crc32_ieee(hdr, GPT_HEADER_SIZE));
	return pwrite_full(fd, hdr, ss, my_lba * ss);
}

static int
write_gpt(int fd, const PmDisk *disk, uint64_t file_size, char *err,
    size_t errlen)
{
	unsigned char *entries = NULL, *hdr = NULL, *old_entries = NULL;
	unsigned char old_hdr[512], mbr[512];
	uint32_t count, esize, old_count = 0, old_esize = 0, crc;
	uint64_t total, primary_lba, backup_lba, backup_entries_lba;
	uint64_t entries_bytes, array_sectors, first, last, old_entries_lba = 0;
	PmGuid disk_guid;
	size_t i;
	int rc = -1;

	total = file_size / disk->sector_size;
	count = disk->gpt_entry_count != 0 ? disk->gpt_entry_count :
	    GPT_DEFAULT_ENTRIES;
	esize = disk->gpt_entry_size != 0 ? disk->gpt_entry_size :
	    GPT_DEFAULT_ENTRY_SIZE;
	if (count == 0 || count > 4096 || esize < 128 || esize > 1024 ||
	    (esize % 8) != 0) {
		snprintf(err, errlen, "GPT: nieprawidłowe parametry tablicy");
		return -1;
	}
	primary_lba = disk->gpt_entries_lba != 0 ? disk->gpt_entries_lba : 2;
	backup_lba = disk->gpt_backup_lba != 0 ? disk->gpt_backup_lba :
	    total - 1;
	if (disk->part_count > count) {
		snprintf(err, errlen,
		    "GPT: %zu partycji nie mieści się w tablicy (%u wpisów)",
		    disk->part_count, count);
		return -1;
	}
	entries_bytes = (uint64_t)count * esize;
	array_sectors = (entries_bytes + disk->sector_size - 1) /
	    disk->sector_size;
	first = disk->first_usable_lba != 0 ? disk->first_usable_lba : 34;
	last = disk->last_usable_lba != 0 ? disk->last_usable_lba : total - 34;
	if (total < GPT_MIN_TOTAL || backup_lba <= primary_lba + array_sectors ||
	    backup_lba - array_sectors <= last) {
		snprintf(err, errlen, "GPT: zbyt mały obraz na tablicę i kopię");
		return -1;
	}
	backup_entries_lba = backup_lba - array_sectors;
	entries = calloc(1, (size_t)entries_bytes);
	hdr = calloc(1, disk->sector_size);
	if (entries == NULL || hdr == NULL) {
		snprintf(err, errlen, "GPT: brak pamięci");
		goto out;
	}
	/*
	 * Zachowaj GUID-y i nazwy istniejących wpisów. Model urządzenia
	 * pochodzi z fdisk (bez GUID-ów), więc bez tego każdy zapis nadawałby
	 * istniejącym partycjom nowe unique GUID.
	 */
	if (pread_full(fd, old_hdr, sizeof old_hdr, disk->sector_size) == 0 &&
	    memcmp(old_hdr, GPT_SIGNATURE, 8) == 0) {
		old_entries_lba = rd64(old_hdr + 72);
		old_count = rd32(old_hdr + 80);
		old_esize = rd32(old_hdr + 84);
		if (old_count > 0 && old_count <= 4096 &&
		    old_esize >= 128 && old_esize <= 1024 &&
		    (old_esize % 8) == 0 && old_entries_lba > 0 &&
		    old_entries_lba < total) {
			uint64_t bytes = (uint64_t)old_count * old_esize;

			old_entries = malloc((size_t)bytes);
			if (old_entries != NULL &&
			    pread_full(fd, old_entries, (size_t)bytes,
			    old_entries_lba * disk->sector_size) != 0) {
				free(old_entries);
				old_entries = NULL;
			}
		}
	}
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		GptEntry *e;
		PmGuid type_guid, unique;
		char type_guid_s[40];
		uint64_t first_lba, last_lba;
		uint32_t slot;
		size_t j;

		if (p->kind != PM_KIND_GPT || !p->size_known || p->size == 0)
			continue;
		if (p->index == 0 || p->index > count) {
			snprintf(err, errlen, "GPT: nieprawidłowy slot (%llu)",
			    (unsigned long long)p->index);
			goto out;
		}
		slot = (uint32_t)p->index - 1;
		e = (GptEntry *)(entries + (size_t)slot * esize);
		if (!guid_is_zero(&e->type_guid)) {
			snprintf(err, errlen,
			    "GPT: zduplikowany numer slotu (%u)", slot + 1);
			goto out;
		}
		first_lba = pm_partition_start_lba(p);
		last_lba = first_lba + pm_partition_size_lba(p) - 1;
		if (first_lba < first || last_lba > last ||
		    last_lba < first_lba) {
			snprintf(err, errlen,
			    "GPT: partycja %s poza obszarem użytecznym", p->id);
			goto out;
		}
		if (pm_type_guid_for(p->type, p->type_guid, type_guid_s,
		    sizeof type_guid_s) != 0 ||
		    guid_parse(type_guid_s, &type_guid) != 0 ||
		    guid_is_zero(&type_guid)) {
			snprintf(err, errlen,
			    "GPT: nieznany typ partycji %s (%s)",
			    p->id, p->type);
			goto out;
		}
		if (guid_parse(p->unique_guid, &unique) != 0 ||
		    guid_is_zero(&unique))
			guid_generate(&unique);
		e->attrs = p->bootable ? 4 : 0;
		/* MOVE changes geometry; DELETE + CREATE may reuse it. */
		if (old_entries != NULL && slot < old_count &&
		    old_esize == esize) {
			const unsigned char *old = old_entries +
			    (size_t)slot * esize;

			if (memcmp(old + 16, unique.b, 16) == 0)
				memcpy(e, old, esize);
		}
		e->type_guid = type_guid;
		e->unique_guid = unique;
		e->first_lba = first_lba;
		e->last_lba = last_lba;
		if (p->name[0] != '\0') {
			for (j = 0; j < 36; j++)
				e->name[j] = (uint16_t)(unsigned char)p->name[j];
		}
	}
	crc = crc32_ieee(entries, (size_t)entries_bytes);
	if (pwrite_full(fd, entries, (size_t)entries_bytes,
	    primary_lba * disk->sector_size) != 0 ||
	    pwrite_full(fd, entries, (size_t)entries_bytes,
	    backup_entries_lba * disk->sector_size) != 0) {
		snprintf(err, errlen, "GPT: zapis wpisów nie powiódł się: %s",
		    strerror(errno));
		goto out;
	}
	if (guid_parse(disk->gpt_disk_guid, &disk_guid) != 0 ||
	    guid_is_zero(&disk_guid))
		guid_generate(&disk_guid);
	if (write_gpt_header(fd, hdr, disk->sector_size, 1, backup_lba, first,
	    last, &disk_guid, primary_lba, count, esize, crc) != 0) {
		snprintf(err, errlen, "GPT: zapis nagłówka nie powiódł się: %s",
		    strerror(errno));
		goto out;
	}
	if (write_gpt_header(fd, hdr, disk->sector_size, backup_lba, 1, first,
	    last, &disk_guid, backup_entries_lba, count, esize, crc) != 0) {
		snprintf(err, errlen,
		    "GPT: zapis kopii nagłówka nie powiódł się");
		goto out;
	}

	if (pread_full(fd, mbr, sizeof mbr, 0) != 0)
		memset(mbr, 0, sizeof mbr);
	memset(mbr + 446, 0, 64);
	mbr[446 + 4] = 0xee;
	wr32(mbr + 446 + 8, 1);
	wr32(mbr + 446 + 12, total - 1 > 0xffffffffULL ?
	    0xffffffffU : (uint32_t)(total - 1));
	wr16(mbr + 510, MBR_SIGNATURE);
	if (pwrite_full(fd, mbr, sizeof mbr, 0) != 0) {
		snprintf(err, errlen,
		    "GPT: zapis protective MBR nie powiódł się");
		goto out;
	}
	rc = 0;
out:
	free(entries);
	free(hdr);
	free(old_entries);
	return rc;
}

static void
write_mbr_slot(unsigned char *e, int bootable, unsigned int type,
    uint32_t start, uint32_t size)
{
	e[0] = bootable ? 0x80 : 0x00;
	e[1] = 0xfe;
	e[2] = 0xff;
	e[3] = 0xff;
	e[4] = (unsigned char)type;
	e[5] = 0xfe;
	e[6] = 0xff;
	e[7] = 0xff;
	wr32(e + 8, start);
	wr32(e + 12, size);
}

static int
write_mbr(int fd, const PmDisk *disk, uint64_t file_size, char *err,
    size_t errlen)
{
	unsigned char sec[512];
	uint8_t slot_used[4] = { 0 };
	size_t i;

	if (disk->sector_size != 512) {
		snprintf(err, errlen,
		    "MBR: obsługiwany tylko rozmiar sektora 512");
		return -1;
	}
	if (disk->part_count > 4) {
		snprintf(err, errlen,
		    "MBR: model ma %zu partycje; obsługiwane są maksymalnie 4",
		    disk->part_count);
		return -1;
	}
	if (pread_full(fd, sec, sizeof sec, 0) != 0)
		memset(sec, 0, sizeof sec);
	memset(sec + 446, 0, 64);
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		unsigned int type;
		uint64_t start_lba, size_lba;
		size_t slot = 4;

		if (p->kind != PM_KIND_MBR || !p->size_known || p->size == 0)
			continue;
		if (p->index < 4) {
			if (slot_used[p->index]) {
				snprintf(err, errlen,
				    "MBR: zduplikowany slot %llu",
				    (unsigned long long)p->index);
				return -1;
			}
			slot = (size_t)p->index;
		} else {
			size_t k;

			for (k = 0; k < 4; k++) {
				if (!slot_used[k]) {
					slot = k;
					break;
				}
			}
		}
		if (slot >= 4) {
			snprintf(err, errlen, "MBR: zbyt wiele partycji");
			return -1;
		}
		slot_used[slot] = 1;
		type = p->mbr_type != 0 ? p->mbr_type :
		    pm_image_mbr_type_from_name(p->type);
		if (type == 0) {
			snprintf(err, errlen, "MBR: nieznany typ partycji %s",
			    p->type);
			return -1;
		}
		start_lba = pm_partition_start_lba(p);
		size_lba = pm_partition_size_lba(p);
		if (start_lba > 0xffffffffULL || size_lba > 0xffffffffULL ||
		    start_lba + size_lba > file_size / 512) {
			snprintf(err, errlen, "MBR: partycja %s poza dyskiem",
			    p->id);
			return -1;
		}
		write_mbr_slot(sec + 446 + slot * 16, p->bootable, type,
		    (uint32_t)start_lba, (uint32_t)size_lba);
	}
	wr16(sec + 510, MBR_SIGNATURE);
	if (pwrite_full(fd, sec, sizeof sec, 0) != 0) {
		snprintf(err, errlen, "MBR: zapis nie powiódł się: %s",
		    strerror(errno));
		return -1;
	}
	/* Zapis łańcucha EBR dla partycji rozszerzonej MBR (jeśli istnieje). */
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *ext = &disk->parts[i];
		const PmPartition *sorted[PM_MAX_EBR_CHAIN];
		uint64_t ebr_lbas[PM_MAX_EBR_CHAIN];
		size_t nlog = 0, j, k;
		uint64_t ext_start, ext_end;

		if (!pm_is_mbr_extended(ext))
			continue;
		ext_start = pm_partition_start_lba(ext);
		ext_end = ext_start + pm_partition_size_lba(ext);
		for (j = 0; j < ext->child_count; j++) {
			if (ext->children[j].kind != PM_KIND_LOGICAL ||
			    !ext->children[j].start_known ||
			    !ext->children[j].size_known ||
			    ext->children[j].size == 0)
				continue;
			if (nlog >= PM_MAX_EBR_CHAIN) {
				snprintf(err, errlen,
				    "MBR/EBR: zbyt wiele partycji logicznych");
				return -1;
			}
			sorted[nlog++] = &ext->children[j];
		}
		for (j = 0; j < nlog; j++) {
			for (k = j + 1; k < nlog; k++) {
				if (sorted[k]->start < sorted[j]->start) {
					const PmPartition *t = sorted[j];

					sorted[j] = sorted[k];
					sorted[k] = t;
				}
			}
		}
		if (nlog == 0) {
			unsigned char empty_ebr[512];

			memset(empty_ebr, 0, sizeof empty_ebr);
			wr16(empty_ebr + 510, MBR_SIGNATURE);
			if (pwrite_full(fd, empty_ebr, sizeof empty_ebr,
			    ext_start * 512ULL) != 0) {
				snprintf(err, errlen,
				    "MBR/EBR: zapis pustego EBR nie powiódł się");
				return -1;
			}
			continue;
		}
		for (j = 0; j < nlog; j++) {
			uint64_t lstart = pm_partition_start_lba(sorted[j]);

			if (j == 0) {
				if (lstart <= ext_start) {
					snprintf(err, errlen,
					    "MBR/EBR: pierwsza partycja logiczna "
					    "bez miejsca na EBR");
					return -1;
				}
				ebr_lbas[0] = ext_start;
			} else {
				uint64_t prev_end =
				    pm_partition_start_lba(sorted[j - 1]) +
				    pm_partition_size_lba(sorted[j - 1]);
				uint64_t gap;

				if (lstart <= prev_end) {
					snprintf(err, errlen,
					    "MBR/EBR: brak miejsca na sektor "
					    "EBR przed %s", sorted[j]->id);
					return -1;
				}
				gap = lstart - prev_end;
				if (gap > 2048)
					gap = 2048;
				ebr_lbas[j] = lstart - gap;
			}
		}
		for (j = 0; j < nlog; j++) {
			unsigned char ebr[512];
			unsigned int ltype = sorted[j]->mbr_type != 0 ?
			    sorted[j]->mbr_type :
			    pm_image_mbr_type_from_name(sorted[j]->type);
			uint64_t lstart = pm_partition_start_lba(sorted[j]);
			uint64_t lsize = pm_partition_size_lba(sorted[j]);

			if (ltype == 0 || ltype == 0x05 || ltype == 0x0f ||
			    ltype == 0x85 || lstart + lsize > ext_end) {
				snprintf(err, errlen,
				    "MBR/EBR: nieprawidłowa partycja logiczna "
				    "%s", sorted[j]->id);
				return -1;
			}
			memset(ebr, 0, sizeof ebr);
			/* Logical BPB offsets are relative to their rebuilt EBR. */
			if (pm_image_fix_hidden_fd(fd, lstart,
			    lstart - ebr_lbas[j], lsize, err, errlen) != 0)
				return -1;
			write_mbr_slot(ebr + 446, sorted[j]->bootable, ltype,
			    (uint32_t)(lstart - ebr_lbas[j]), (uint32_t)lsize);
			if (j + 1 < nlog) {
				uint64_t nstart =
				    pm_partition_start_lba(sorted[j + 1]);
				uint64_t nsize =
				    pm_partition_size_lba(sorted[j + 1]);
				uint64_t next_span = (nstart + nsize) -
				    ebr_lbas[j + 1];

				write_mbr_slot(ebr + 446 + 16, 0, 0x05,
				    (uint32_t)(ebr_lbas[j + 1] - ext_start),
				    (uint32_t)next_span);
			}
			wr16(ebr + 510, MBR_SIGNATURE);
			if (pwrite_full(fd, ebr, sizeof ebr,
			    ebr_lbas[j] * 512ULL) != 0) {
				snprintf(err, errlen,
				    "MBR/EBR: zapis EBR LBA %llu nie powiódł się",
				    (unsigned long long)ebr_lbas[j]);
				return -1;
			}
		}
	}
	return 0;
}

static int
assign_foreign_slot(struct disklabel *dl, const PmPartition *fp,
    uint8_t used[MAXPARTITIONS], unsigned int *next, int pass, int grow_nparts)
{
	uint64_t fstart, fsize;
	unsigned int slot;
	int fstype, has_letter;

	if (!fp->start_known || !fp->size_known)
		return 0;
	fstart = pm_partition_start_lba(fp);
	fsize = pm_partition_size_lba(fp);
	if (fsize == 0)
		return 0;
	fstype = foreign_fstype(fp);
	if (fstype == FS_UNUSED)
		return 0;
	has_letter = fp->dev_letter >= 'a' && fp->dev_letter <= 'p' &&
	    fp->dev_letter != 'c';
	if (pass == 0) {
		if (!has_letter || used[fp->dev_letter - 'a'])
			return 0;
		slot = (unsigned int)(fp->dev_letter - 'a');
	} else {
		if (has_letter)
			return 0;
		while (*next < MAXPARTITIONS && used[*next])
			(*next)++;
		if (*next >= MAXPARTITIONS)
			return -1;
		slot = (*next)++;
	}
	dl_part_set(&dl->d_partitions[slot], fstart, fsize, (uint8_t)fstype);
	used[slot] = 1;
	if (grow_nparts && slot + 1 > dl->d_npartitions)
		dl->d_npartitions = (uint16_t)(slot + 1);
	return 0;
}

static int
write_label_at(int fd, uint64_t off, const PmDisk *disk,
    const PmPartition *parts, size_t count, uint64_t area_start,
    uint64_t area_size, char *err, size_t errlen)
{
	struct disklabel dl;
	struct partition oldparts[MAXPARTITIONS];
	unsigned char *buf;
	unsigned char label[PM_LABEL_SECTOR_BYTES];
	uint8_t used[MAXPARTITIONS] = { 0 };
	size_t i, label_len, io_len, delta, k, lc;
	uint64_t io_off, total = disk->total_sectors;
	unsigned int next;
	int pass;

	if (total == 0) {
		if (disk->sector_size == 0)
			return -1;
		total = disk->size / disk->sector_size;
	}
	label_len = offsetof(struct disklabel, d_partitions[MAXPARTITIONS]);
	if (label_len > sizeof label) {
		snprintf(err, errlen,
		    "disklabel: struktura etykiety nie mieści się w sektorze");
		return -1;
	}
	/*
	 * Urządzenie 4K czyta etykietę z pełnego sektora 4096 B, pod
	 * offsetem +512. Zapisujemy więc cały sektor fizyczny, ale
	 * modyfikujemy wyłącznie 512-bajtowy sektor etykiety. Na nośniku
	 * 512 B jest to dokładnie jeden sektor etykiety.
	 */
	io_len = disk->sector_size >= PM_LABEL_SECTOR_BYTES ?
	    disk->sector_size : PM_LABEL_SECTOR_BYTES;
	if (io_len > 65536) {
		snprintf(err, errlen,
		    "disklabel: nieobsługiwany rozmiar sektora %zu", io_len);
		return -1;
	}
	io_off = off - (off % io_len);
	delta = (size_t)(off - io_off);
	if (delta + sizeof label > io_len) {
		snprintf(err, errlen,
		    "disklabel: etykieta nie mieści się w sektorze I/O");
		return -1;
	}
	buf = calloc(1, io_len);
	if (buf == NULL) {
		snprintf(err, errlen, "disklabel: brak pamięci");
		return -1;
	}
	memset(&dl, 0, sizeof dl);
	if (pread_full(fd, buf, io_len, io_off) == 0)
		memcpy(&dl, buf + delta, sizeof label);
	if (dl.d_magic != DISKMAGIC || dl.d_magic2 != DISKMAGIC) {
		memset(&dl, 0, sizeof dl);
		strlcpy(dl.d_typename, "OpenBSD", sizeof dl.d_typename);
		strlcpy(dl.d_packname, "pm0", sizeof dl.d_packname);
	}
	dl.d_magic = DISKMAGIC;
	dl.d_magic2 = DISKMAGIC;
	dl.d_secsize = disk->sector_size != 0 ? disk->sector_size : 512;
	dl.d_secperunit = (uint32_t)total;
	dl.d_secperunith = (uint16_t)(total >> 32);
	dl.d_version = 1;
	dl.d_npartitions = MAXPARTITIONS;
	dl.d_nsectors = 63;
	dl.d_ntracks = 255;
	dl.d_secpercyl = 63 * 255;
	dl.d_ncylinders = total / dl.d_secpercyl;
	dl.d_acylinders = 0;
	dl.d_bstart = (uint32_t)area_start;
	dl.d_bend = (uint32_t)(area_start + area_size);
	dl.d_bstarth = (uint16_t)(area_start >> 32);
	dl.d_bendh = (uint16_t)((area_start + area_size) >> 32);
	memcpy(oldparts, dl.d_partitions, sizeof oldparts);
	memset(dl.d_partitions, 0, sizeof dl.d_partitions);
	/* Partycja c obejmuje cały nośnik. */
	dl_part_set(&dl.d_partitions[2], 0, total, FS_UNUSED);
	used[2] = 1;
	for (i = 0; i < count && i < MAXPARTITIONS; i++) {
		const PmPartition *p = &parts[i];
		char letter;
		unsigned int idx;
		uint64_t pstart, psize;
		int pfstype;

		if (p->kind != PM_KIND_LABEL)
			continue;
		letter = pm_label_letter(p);
		if (letter < 'a' || letter > 'p' || letter == 'c') {
			snprintf(err, errlen,
			    "disklabel: niepoprawna litera partycji (%s)",
			    p->id);
			free(buf);
			return -1;
		}
		idx = (unsigned int)(letter - 'a');
		if (used[idx]) {
			snprintf(err, errlen,
			    "disklabel: zduplikowana litera partycji '%c'",
			    letter);
			free(buf);
			return -1;
		}
		used[idx] = 1;
		pstart = pm_partition_start_lba(p);
		psize = pm_partition_size_lba(p);
		pfstype = fs_to_fstype(p->fs);
		/* Moving a filesystem keeps its disklabel tuning parameters. */
		if (oldparts[idx].p_fstype == pfstype &&
		    DL_GETPSIZE(&oldparts[idx]) == psize) {
			dl.d_partitions[idx].p_fragblock =
			    oldparts[idx].p_fragblock;
			dl.d_partitions[idx].p_cpg = oldparts[idx].p_cpg;
		}
		dl_part_set(&dl.d_partitions[idx], pstart, psize,
		    (uint8_t)pfstype);
	}
	/*
	 * Aliasy i-p dla partycji MBR/GPT spoza kontenera (pass 0 zachowuje
	 * istniejące litery, pass 1 przydziela wolne i-p).
	 */
	next = (unsigned int)('i' - 'a');
	for (pass = 0; pass < 2; pass++) {
		for (k = 0; k < disk->part_count; k++) {
			const PmPartition *fp = &disk->parts[k];

			if ((fp->kind != PM_KIND_MBR &&
			    fp->kind != PM_KIND_GPT) ||
			    pm_is_openbsd_container(fp))
				continue;
			if (pm_is_mbr_extended(fp)) {
				for (lc = 0; lc < fp->child_count; lc++) {
					const PmPartition *lp =
					    &fp->children[lc];

					if (lp->kind != PM_KIND_LOGICAL)
						continue;
					if (assign_foreign_slot(&dl, lp, used,
					    &next, pass, 1) != 0)
						break;
				}
				continue;
			}
			if (assign_foreign_slot(&dl, fp, used, &next, pass,
			    0) != 0)
				break;
		}
	}
	dl.d_checksum = 0;
	dl.d_checksum = label_checksum(&dl);
	memset(label, 0, sizeof label);
	memcpy(label, &dl, label_len);
	memset(buf + delta, 0, sizeof label);
	memcpy(buf + delta, label, sizeof label);
	if (pwrite_full(fd, buf, io_len, io_off) != 0) {
		snprintf(err, errlen,
		    "disklabel: zapis %zu B pod offsetem %llu nie powiódł się: %s",
		    io_len, (unsigned long long)io_off, strerror(errno));
		free(buf);
		return -1;
	}
	free(buf);
	return 0;
}

int
pm_image_verify_label_fd(int fd, const PmPartition *outer,
    const PmPartition *children, size_t child_count, char *err, size_t errlen)
{
	unsigned char buf[PM_LABEL_SECTOR_BYTES];
	struct disklabel dl;
	uint64_t off, bstart, bend, csize, dsize;
	uint16_t stored;
	size_t i;

	if (fd < 0 || outer == NULL || !outer->start_known) {
		snprintf(err, errlen, "disklabel: brak partycji nadrzędnej");
		return -1;
	}
	off = pm_disklabel_offset_for(outer);
	if (pread_full(fd, buf, sizeof buf, off) != 0) {
		snprintf(err, errlen,
		    "disklabel: nie można odczytać sektora etykiety w LBA %llu",
		    (unsigned long long)(off / 512));
		return -1;
	}
	memset(&dl, 0, sizeof dl);
	memcpy(&dl, buf, sizeof buf);
	if (dl.d_magic != DISKMAGIC || dl.d_magic2 != DISKMAGIC) {
		snprintf(err, errlen,
		    "disklabel: brak magic w sektorze etykiety LBA %llu",
		    (unsigned long long)(off / 512));
		return -1;
	}
	if (dl.d_secsize == 0 || dl.d_secpercyl == 0 ||
	    dl.d_nsectors == 0 || dl.d_version == 0) {
		snprintf(err, errlen,
		    "disklabel: niepoprawna geometria lub wersja etykiety");
		return -1;
	}
	if (dl.d_npartitions < 3 || dl.d_npartitions > MAXPARTITIONS) {
		snprintf(err, errlen,
		    "disklabel: niepoprawna liczba partycji %u",
		    (unsigned int)dl.d_npartitions);
		return -1;
	}
	stored = dl.d_checksum;
	dl.d_checksum = 0;
	if (label_checksum(&dl) != stored) {
		snprintf(err, errlen,
		    "disklabel: suma kontrolna w sektorze etykiety jest "
		    "niezgodna");
		return -1;
	}
	bstart = (uint64_t)dl.d_bstart | ((uint64_t)dl.d_bstarth << 32);
	bend = (uint64_t)dl.d_bend | ((uint64_t)dl.d_bendh << 32);
	if (bstart != pm_partition_start_lba(outer) ||
	    bend != bstart + pm_partition_size_lba(outer)) {
		snprintf(err, errlen,
		    "disklabel: granice %llu..%llu nie odpowiadają %s",
		    (unsigned long long)bstart, (unsigned long long)bend,
		    outer->id);
		return -1;
	}
	csize = dl_part_size(&dl.d_partitions[2]);
	if (csize == 0) {
		snprintf(err, errlen, "disklabel: brak partycji c");
		return -1;
	}
	dsize = (uint64_t)dl.d_secperunit | ((uint64_t)dl.d_secperunith << 32);
	if (dsize != 0 && csize != dsize) {
		snprintf(err, errlen,
		    "disklabel: partycja c ma %llu sektorów, a nagłówek %llu",
		    (unsigned long long)csize, (unsigned long long)dsize);
		return -1;
	}
	for (i = 0; i < child_count; i++) {
		const PmPartition *p = &children[i];
		char letter;
		unsigned int idx;
		uint64_t actual_off, actual_size;

		if (p->kind != PM_KIND_LABEL)
			continue;
		letter = pm_label_letter(p);
		if (letter < 'a' || letter > 'p' || letter == 'c') {
			snprintf(err, errlen,
			    "disklabel: niepoprawna litera %s", p->id);
			return -1;
		}
		idx = (unsigned int)(letter - 'a');
		if (idx >= dl.d_npartitions) {
			snprintf(err, errlen,
			    "disklabel: partycja %c poza d_npartitions", letter);
			return -1;
		}
		actual_off = dl_part_off(&dl.d_partitions[idx]);
		actual_size = dl_part_size(&dl.d_partitions[idx]);
		if (actual_off != pm_partition_start_lba(p) ||
		    actual_size != pm_partition_size_lba(p)) {
			snprintf(err, errlen,
			    "disklabel: partycja %c ma offset/rozmiar "
			    "%llu/%llu, oczekiwano %llu/%llu", letter,
			    (unsigned long long)actual_off,
			    (unsigned long long)actual_size,
			    (unsigned long long)pm_partition_start_lba(p),
			    (unsigned long long)pm_partition_size_lba(p));
			return -1;
		}
		if (dl.d_partitions[idx].p_fstype !=
		    (uint8_t)fs_to_fstype(p->fs)) {
			snprintf(err, errlen,
			    "disklabel: partycja %c ma fstype %u, oczekiwano %u",
			    letter, (unsigned int)dl.d_partitions[idx].p_fstype,
			    (unsigned int)fs_to_fstype(p->fs));
			return -1;
		}
	}
	return 0;
}

/*
 * Weryfikuje, że każda partycja MBR/GPT spoza kontenera OpenBSD ma
 * w etykiecie wpis aliasu i-p o zgodnej geometrii i typie systemu plików.
 */
int
pm_image_verify_foreign_fd(int fd, const PmDisk *disk,
    const PmPartition *outer, char *err, size_t errlen)
{
	unsigned char buf[PM_LABEL_SECTOR_BYTES];
	struct disklabel dl;
	size_t i, avail_slots = 8, matched = 0, total_foreign = 0;
	const PmPartition *first_missing = NULL;
	unsigned int l;

	if (fd < 0 || disk == NULL || outer == NULL || !outer->start_known) {
		snprintf(err, errlen, "disklabel: brak kontekstu weryfikacji");
		return -1;
	}
	if (pread_full(fd, buf, sizeof buf,
	    pm_disklabel_offset_for(outer)) != 0) {
		snprintf(err, errlen,
		    "disklabel: nie można odczytać sektora etykiety");
		return -1;
	}
	memset(&dl, 0, sizeof dl);
	memcpy(&dl, buf, sizeof buf);
	if (dl.d_magic != DISKMAGIC || dl.d_magic2 != DISKMAGIC) {
		snprintf(err, errlen,
		    "disklabel: brak magic przy weryfikacji aliasów");
		return -1;
	}
	/* OpenBSD disklabel only has 8 foreign slots (i-p), minus any OpenBSD label slots in i-p. */
	for (i = 0; i < outer->child_count; i++) {
		char cl = pm_label_letter(&outer->children[i]);

		if (cl >= 'i' && cl <= 'p' && avail_slots > 0)
			avail_slots--;
	}
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		uint64_t want_off, want_size;
		int want_type, found = 0;

		if ((p->kind != PM_KIND_MBR && p->kind != PM_KIND_GPT) ||
		    pm_is_openbsd_container(p) || pm_is_mbr_extended(p) ||
		    !p->start_known || !p->size_known ||
		    pm_partition_size_lba(p) == 0)
			continue;
		want_type = foreign_fstype(p);
		if (want_type == FS_UNUSED)
			continue;
		total_foreign++;
		want_off = pm_partition_start_lba(p);
		want_size = pm_partition_size_lba(p);
		for (l = 'i'; l <= 'p'; l++) {
			unsigned int idx = l - 'a';

			if (dl_part_off(&dl.d_partitions[idx]) == want_off &&
			    dl_part_size(&dl.d_partitions[idx]) == want_size &&
			    dl.d_partitions[idx].p_fstype ==
			    (uint8_t)want_type) {
				found = 1;
				break;
			}
		}
		if (found)
			matched++;
		else if (first_missing == NULL)
			first_missing = p;
	}
	if (matched < (total_foreign < avail_slots ?
	    total_foreign : avail_slots) && first_missing != NULL) {
		snprintf(err, errlen,
		    "disklabel: brak wpisu aliasu i-p dla %s "
		    "(offset %llu, rozmiar %llu); jądro nie utworzy "
		    "urządzenia /dev/sdX%c", first_missing->id,
		    (unsigned long long)pm_partition_start_lba(first_missing),
		    (unsigned long long)pm_partition_size_lba(first_missing),
		    'i');
		return -1;
	}
	return 0;
}

int
pm_image_write_fd(int fd, const PmDisk *disk, uint64_t file_size, char *err,
    size_t errlen)
{
	size_t i;

	if (fd < 0 || disk == NULL || file_size == 0) {
		snprintf(err, errlen, "Nieprawidłowy deskryptor lub model");
		return -1;
	}
	if (pm_disk_validate(disk, err, errlen) != 0)
		return -1;
	switch (disk->scheme) {
	case PM_SCHEME_GPT:
		if (write_gpt(fd, disk, file_size, err, errlen) != 0)
			return -1;
		break;
	case PM_SCHEME_MBR:
		if (write_mbr(fd, disk, file_size, err, errlen) != 0)
			return -1;
		break;
	case PM_SCHEME_NONE:
		if (disk->has_disklabel) {
			uint64_t off = disk->label_offset != 0 ?
			    disk->label_offset : PM_LABEL_SECTOR_BYTES;

			if (write_label_at(fd, off, disk, disk->parts,
			    disk->part_count, 0, disk->total_sectors, err,
			    errlen) != 0)
				return -1;
		} else {
			snprintf(err, errlen,
			    "Dysk nie ma tablicy partycji (użyj inicjalizacji "
			    "GPT/MBR)");
			return -1;
		}
		break;
	default:
		snprintf(err, errlen,
		    "Nieobsługiwany lub uszkodzony układ tablicy partycji");
		return -1;
	}

	if (disk->scheme == PM_SCHEME_GPT || disk->scheme == PM_SCHEME_MBR) {
		for (i = 0; i < disk->part_count; i++) {
			const PmPartition *p = &disk->parts[i];

			if (!pm_is_openbsd_container(p)) {
				if (pm_is_mbr_extended(p) && !p->has_label)
					continue;
				if (p->child_count > 0 || p->has_label) {
					snprintf(err, errlen,
					    "Odmowa zapisu disklabel do "
					    "partycji %s (nie jest kontenerem "
					    "OpenBSD)", p->id);
					return -1;
				}
				continue;
			}
			if ((p->child_count == 0 && !p->has_label) ||
			    !p->start_known)
				continue;
			if (write_label_at(fd, pm_disklabel_offset_for(p), disk,
			    p->children, p->child_count,
			    pm_partition_start_lba(p),
			    pm_partition_size_lba(p), err, errlen) != 0)
				return -1;
		}
	}
	if (fsync(fd) != 0) {
		snprintf(err, errlen, "fsync nie powiódł się: %s",
		    strerror(errno));
		return -1;
	}
	return 0;
}

int
pm_image_write(const char *path, const PmDisk *disk, char *err, size_t errlen)
{
	struct stat st;
	int fd, rc;

	if (path == NULL || disk == NULL)
		return -1;
	fd = open_reg_image(path, O_RDWR, &st,
	    "Zapis dozwolony tylko dla zwykłego pliku obrazu",
	    "Nie można otworzyć obrazu do zapisu", err, errlen);
	if (fd < 0)
		return -1;
	rc = pm_image_write_fd(fd, disk, (uint64_t)st.st_size, err, errlen);
	close(fd);
	return rc;
}

int
pm_image_init(const char *path, PmScheme scheme, PmDisk *disk, char *err,
    size_t errlen)
{
	struct stat st;
	PmDiskList list;
	PmDisk tmp;
	int fd;
	uint64_t total;

	if (scheme != PM_SCHEME_GPT && scheme != PM_SCHEME_MBR) {
		snprintf(err, errlen, "Inicjalizacja obsługuje GPT lub MBR");
		return -1;
	}
	if (path == NULL) {
		snprintf(err, errlen,
		    "Inicjalizacja dozwolona tylko dla zwykłego pliku obrazu");
		return -1;
	}
	fd = open_reg_image(path, O_RDWR, &st,
	    "Inicjalizacja dozwolona tylko dla zwykłego pliku obrazu",
	    "Nie można otworzyć obrazu", err, errlen);
	if (fd < 0)
		return -1;
	total = (uint64_t)st.st_size / 512;
	if (scheme == PM_SCHEME_GPT) {
		PmGuid g;

		if (total < GPT_MIN_TOTAL) {
			snprintf(err, errlen, "Obraz za mały na GPT");
			close(fd);
			return -1;
		}
		if (pwrite_zero_range(fd, 0, 34 * 512) != 0 ||
		    pwrite_zero_range(fd, (total - 34) * 512, 34 * 512) != 0) {
			snprintf(err, errlen, "Nie można wyzerować tablicy GPT");
			close(fd);
			return -1;
		}
		memset(&tmp, 0, sizeof tmp);
		tmp.scheme = PM_SCHEME_GPT;
		tmp.sector_size = 512;
		tmp.total_sectors = total;
		tmp.size = total * 512;
		tmp.size_known = 1;
		tmp.first_usable_lba = 34;
		tmp.last_usable_lba = total - 34;
		tmp.gpt_entry_count = GPT_DEFAULT_ENTRIES;
		tmp.gpt_entry_size = GPT_DEFAULT_ENTRY_SIZE;
		tmp.gpt_entries_lba = 2;
		tmp.gpt_backup_lba = total - 1;
		guid_generate(&g);
		guid_format(&g, tmp.gpt_disk_guid, sizeof tmp.gpt_disk_guid);
		if (write_gpt(fd, &tmp, (uint64_t)st.st_size, err,
		    errlen) != 0) {
			close(fd);
			return -1;
		}
	} else {
		unsigned char sec[512];

		memset(sec, 0, sizeof sec);
		wr16(sec + 510, MBR_SIGNATURE);
		if (pwrite_full(fd, sec, sizeof sec, 0) != 0) {
			snprintf(err, errlen, "Nie można zainicjalizować MBR");
			close(fd);
			return -1;
		}
	}
	fsync(fd);
	close(fd);
	pm_disklist_init(&list);
	if (pm_image_load(path, &list, err, errlen) != 0)
		return -1;
	if (list.count != 1 || pm_disk_clone(disk, &list.disks[0]) != 0) {
		pm_disklist_clear(&list);
		snprintf(err, errlen, "Nie można ponownie wczytać obrazu");
		return -1;
	}
	pm_disklist_clear(&list);
	return 0;
}

/* --- formatowanie ----------------------------------------------------- */

static void
format_tail_snippet(const char *ring, size_t ring_cap, size_t pos, int wrapped,
    char *dst, size_t dstlen)
{
	char linear[2048];
	size_t len, i, start = 0, out = 0;
	int space = 1;

	if (dstlen == 0)
		return;
	dst[0] = '\0';
	if (ring_cap > sizeof linear)
		ring_cap = sizeof linear;
	if (wrapped) {
		size_t first = ring_cap - pos;

		memcpy(linear, ring + pos, first);
		memcpy(linear + first, ring, pos);
		len = ring_cap;
	} else {
		memcpy(linear, ring, pos);
		len = pos;
	}
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)linear[i];

		if (c == '\r' || c == '\n' || c == '\t' || c < 32 || c >= 127)
			linear[i] = ' ';
	}
	for (i = 0; i < len; i++) {
		if (linear[i] == ' ') {
			if (!space) {
				linear[out++] = ' ';
				space = 1;
			}
		} else {
			linear[out++] = linear[i];
			space = 0;
		}
	}
	while (out > 0 && linear[out - 1] == ' ')
		out--;
	if (out > dstlen - 1)
		start = out - (dstlen - 1);
	memcpy(dst, linear + start, out - start);
	dst[out - start] = '\0';
}

static int
image_tool_is_readonly(char *const argv[])
{
	const char *base;
	size_t i;

	if (argv == NULL || argv[0] == NULL)
		return 0;
	base = strrchr(argv[0], '/');
	base = base != NULL ? base + 1 : argv[0];
	if (strcmp(base, "e2fsck") == 0 || strcmp(base, "fsck_freebsd") == 0 ||
	    strcmp(base, "fsck_netbsd") == 0 || strcmp(base, "ntfsresize") == 0) {
		for (i = 1; argv[i] != NULL; i++) {
			if (strcmp(argv[i], "-n") == 0 ||
			    strcmp(argv[i], "-fn") == 0)
				return 1;
		}
	}
	return 0;
}

static _Thread_local PmToolHeartbeat tool_hb_cb;
static _Thread_local void *tool_hb_arg;

void
pm_tool_set_heartbeat(PmToolHeartbeat cb, void *arg)
{
	tool_hb_cb = cb;
	tool_hb_arg = arg;
}

static uint64_t
image_monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL +
	    (uint64_t)(ts.tv_nsec / 1000000L);
}

static int
run_tool_ex(char *const argv[], char *out, size_t outlen, char *err,
    size_t errlen)
{
	int pipefd[2], status = 0, timed_out = 0, wrapped = 0, reaped = 0;
	int readonly = image_tool_is_readonly(argv);
	int quiet_ticks = 0;
	pid_t pid;
	char ring[2048];
	size_t pos = 0;
	uint64_t start_ms, last_hb_ms;
	const char *tbase = (argv != NULL && argv[0] != NULL) ?
	    (strrchr(argv[0], '/') != NULL ? strrchr(argv[0], '/') + 1 : argv[0]) : "tool";

	if (pipe(pipefd) != 0) {
		snprintf(err, errlen, "pipe: %s", strerror(errno));
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		snprintf(err, errlen, "fork: %s", strerror(errno));
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
		char *const envp[] = {
			"PATH=/sbin:/usr/sbin:/bin:/usr/bin:/usr/local/sbin",
			"LC_ALL=C", NULL
		};

		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			close(devnull);
		}
		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		execve(argv[0], argv, envp);
		_exit(127);
	}
	close(pipefd[1]);
	start_ms = last_hb_ms = image_monotonic_ms();
	if (!readonly && tool_hb_cb != NULL)
		tool_hb_cb(0, tbase, tool_hb_arg);
	for (;;) {
		struct pollfd pfd = { pipefd[0], POLLIN, 0 };
		char chunk[4096];
		int pr = poll(&pfd, 1, 5000);
		ssize_t n;

		if (pr < 0 && errno == EINTR)
			continue;
		if (pr < 0)
			break;
		if (pr == 0) {
			if (waitpid(pid, &status, WNOHANG) == pid) {
				reaped = 1;
				break;
			}
			quiet_ticks++;
			/* Nie zabijaj aktywnych operacji zapisu/migracji przy ciszy stdout. */
			if (readonly && quiet_ticks >= 360) {
				timed_out = 1;
				break;
			}
			if (!readonly && tool_hb_cb != NULL) {
				uint64_t now_ms = image_monotonic_ms();
				last_hb_ms = now_ms;
				tool_hb_cb(now_ms >= start_ms ?
				    (now_ms - start_ms) / 1000ULL : 0,
				    tbase, tool_hb_arg);
			}
			continue;
		}
		quiet_ticks = 0;
		n = read(pipefd[0], chunk, sizeof chunk);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (!readonly && tool_hb_cb != NULL) {
			uint64_t now_ms = image_monotonic_ms();
			if (now_ms >= last_hb_ms + 5000ULL) {
				last_hb_ms = now_ms;
				tool_hb_cb(now_ms >= start_ms ?
				    (now_ms - start_ms) / 1000ULL : 0,
				    tbase, tool_hb_arg);
			}
		}
		if ((size_t)n >= sizeof ring) {
			memcpy(ring, chunk + ((size_t)n - sizeof ring),
			    sizeof ring);
			pos = 0;
			wrapped = 1;
		} else {
			size_t rem = sizeof ring - pos;

			if ((size_t)n <= rem) {
				memcpy(ring + pos, chunk, (size_t)n);
				pos += (size_t)n;
				if (pos == sizeof ring) {
					pos = 0;
					wrapped = 1;
				}
			} else {
				memcpy(ring + pos, chunk, rem);
				memcpy(ring, chunk + rem, (size_t)n - rem);
				pos = (size_t)n - rem;
				wrapped = 1;
			}
		}
	}
	close(pipefd[0]);
	if (timed_out && !reaped) {
		int k;

		kill(pid, SIGTERM);
		for (k = 0; k < 10; k++) {
			if (waitpid(pid, &status, WNOHANG) == pid) {
				reaped = 1;
				break;
			}
			(void)poll(NULL, 0, 50);
		}
		if (!reaped)
			kill(pid, SIGKILL);
		while (!reaped && waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		snprintf(err, errlen,
		    "Narzędzie przekroczyło limit czasu (operacja odczytu)");
		return -1;
	}
	while (!reaped && waitpid(pid, &status, 0) < 0) {
		if (errno == EINTR)
			continue;
		snprintf(err, errlen, "waitpid: %s", strerror(errno));
		return -1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		char tail[321];

		format_tail_snippet(ring, sizeof ring, pos, wrapped,
		    tail, sizeof tail);
		if (WIFSIGNALED(status)) {
			if (tail[0] != '\0')
				snprintf(err, errlen,
				    "Narzędzie przerwane sygnałem %d: %s",
				    WTERMSIG(status), tail);
			else
				snprintf(err, errlen,
				    "Narzędzie przerwane sygnałem %d",
				    WTERMSIG(status));
		} else if (WIFEXITED(status)) {
			if (tail[0] != '\0')
				snprintf(err, errlen,
				    "Narzędzie zakończyło się kodem %d: %s",
				    WEXITSTATUS(status), tail);
			else
				snprintf(err, errlen,
				    "Narzędzie zakończyło się kodem %d",
				    WEXITSTATUS(status));
		} else {
			snprintf(err, errlen,
			    "Narzędzie zakończyło się błędem: %.400s", tail);
		}
		return -1;
	}
	if (out != NULL && outlen > 0)
		format_tail_snippet(ring, sizeof ring, pos, wrapped, out,
		    outlen);
	return 0;
}

static int
run_tool(char *const argv[], char *err, size_t errlen)
{
	return run_tool_ex(argv, NULL, 0, err, errlen);
}

static _Thread_local PmFormatProgress format_cb;
static _Thread_local void *format_arg;

void
pm_format_set_progress(PmFormatProgress cb, void *arg)
{
	format_cb = cb;
	format_arg = arg;
}

void
pm_format_progress(unsigned stage, unsigned percent)
{
	if (format_cb)
		format_cb(stage, percent, format_arg);
}

typedef struct {
	int state;		/* 0 = nieinicjalizowany, 1 = gotowy, -1 = brak */
	uint64_t span;		/* XFS AG / UFS CG rozmiar w bajtach */
	uint64_t unit;		/* UFS fsize / NTFS rozmiar klastra */
	uint32_t cg_base;	/* UFS fs_cblkno */
	uint32_t cg_mask;	/* UFS fs_cgmask */
	uint32_t cg_delta;	/* UFS fs_cgoffset */
	uint64_t ntfs_count;	/* NTFS liczba klastrów */
	uint64_t ntfs_bm_cl;	/* NTFS początkowy klaster $Bitmap */
} GapCache;

/* Only skip whole groups of eight blocks marked free by the formatter.
 * A hole in the temporary file alone does not imply free space. */
static uint64_t
free_tail(int fd, uint64_t map, uint32_t blocks, unsigned char freebyte)
{
	unsigned char buf[8192];
	uint64_t end = ((uint64_t)blocks + 7) / 8;
	size_t n;

	while (end) {
		n = end < sizeof buf ? (size_t)end : sizeof buf;
		end -= n;
		if (pread_full(fd, buf, n, map + end))
			return blocks;
		while (n) {
			unsigned char b = buf[--n] ^ freebyte;

			if ((end + n) * 8 + 8 > blocks)
				b &= (1U << (blocks % 8)) - 1;
			if (b)
				return (end + n + 1) * 8;
		}
	}
	return 0;
}

/* Fresh XFS has a single leaf per AG. Keep the log, AG headers and
 * every block outside the largest explicitly free extent. */
static void
group_gap(int fd, const char *fs, uint64_t size, uint32_t ss, uint64_t pos,
    GapCache *gc, uint64_t *limit, uint64_t *start, uint64_t *end)
{
	unsigned char b[4096];
	uint64_t span, unit, cg, map;
	uint32_t n, i, blocks, off, len, best = 0;

	if (gc->state < 0)
		return;
	if (!strcasecmp(fs, "xfs")) {
		if (gc->state == 0) {
			if (pread_full(fd, b, 512, 0)) {
				gc->state = -1;
				return;
			}
			gc->span = (uint64_t)swap32(rd32(b + 84)) << 12;
			gc->state = gc->span != 0 ? 1 : -1;
			if (gc->state < 0)
				return;
		}
		span = gc->span;
		if (pos % span || pread_full(fd, b, 512, pos + ss) ||
		    memcmp(b, "XAGF", 4) || swap32(rd32(b + 8)) != pos / span ||
		    swap32(rd32(b + 28)) != 1)
			return;
		blocks = swap32(rd32(b + 12));
		off = swap32(rd32(b + 16));
		if (off >= blocks ||
		    pread_full(fd, b, sizeof b, pos + 4096ULL * off) ||
		    memcmp(b, "AB3B", 4) || rd16(b + 4))
			return;
		n = swap16(rd16(b + 6));
		if (n > (sizeof b - 56) / 8)
			return;
		for (i = 0; i < n; i++) {
			off = swap32(rd32(b + 56 + 8 * i));
			len = swap32(rd32(b + 60 + 8 * i));
			if (off >= blocks || len > blocks - off)
				return;
			if (len > best) {
				*start = pos + 4096ULL * off;
				*end = *start + 4096ULL * len;
				best = len;
			}
		}
	} else {
		/* UFS cylinder group free-fragment bitmap. */
		if (gc->state == 0) {
			if (pread_full(fd, b, 512,
			    fs[strlen(fs) - 1] == '1' ? SBLOCK_UFS1 :
			    SBLOCK_UFS2)) {
				gc->state = -1;
				return;
			}
			gc->unit = rd32(b + 52);
			gc->span = gc->unit * rd32(b + 188);
			if (!gc->span || gc->unit < ss || gc->unit > 65536) {
				gc->state = -1;
				return;
			}
			gc->cg_base = rd32(b + 12);
			gc->cg_mask = rd32(b + 28);
			gc->cg_delta = rd32(b + 24);
			gc->state = 1;
		}
		unit = gc->unit;
		span = gc->span;
		if (pos % span)
			return;
		cg = gc->cg_base +
		    ((pos / span) & ~gc->cg_mask) * gc->cg_delta;
		if (cg >= span / unit ||
		    pread_full(fd, b, 512, pos + cg * unit) ||
		    rd32(b + 4) != 0x090255 || rd32(b + 12) != pos / span)
			return;
		blocks = rd32(b + 20);
		off = rd32(b + 96);
		if (blocks > span / unit || off < 100 || off > 65536 ||
		    (uint64_t)off + (blocks + 7ULL) / 8 > rd32(b + 100))
			return;
		map = pos + cg * unit + off;
		*start = pos + free_tail(fd, map, blocks, 0xff) * unit;
		*end = pos + blocks * unit;
	}
	if (span < size - pos)
		*limit = pos + span;
	if (*start < pos || *end > *limit)
		*start = *end = *limit;
}

/* Single-device mkfs.btrfs, leaf chunk root, SINGLE or DUP stripes.
 * Keep every mapped chunk, including both copies of metadata. */
static uint64_t
btrfs_end(int fd, uint64_t size)
{
	unsigned char b[16384], *sys = b + 0x32b, *item, *c;
	uint64_t root, delta, phys, len, high = 0;
	uint32_t i, n, off, j, stripes;

	if (pread_full(fd, b, 4096, 65536) || rd64(b + 136) != 1 ||
	    rd32(b + 148) != sizeof b || rd32(b + 160) < 97 || sys[8] != 228)
		return size;
	root = rd64(b + 88);
	delta = root - rd64(sys + 9);
	phys = rd64(sys + 73);
	if (delta >= rd64(sys + 17) || phys >= size || delta >= size - phys ||
	    pread_full(fd, b, sizeof b, phys + delta) ||
	    rd64(b + 48) != root || rd64(b + 88) != 3 || b[100])
		return size;
	n = rd32(b + 96);
	if (n > (sizeof b - 101) / 25)
		return size;
	for (i = 0; i < n; i++) {
		item = b + 101 + i * 25;
		if (item[8] != 228)
			continue;
		off = rd32(item + 17);
		if (off > sizeof b - 101 - 48)
			return size;
		c = b + 101 + off;
		stripes = rd16(c + 44);
		len = rd64(c);
		if (!stripes || stripes > (sizeof b - 101 - off - 48) / 32)
			return size;
		for (j = 0; j < stripes; j++) {
			phys = rd64(c + 56 + 32 * j);
			if (phys >= size || len > size - phys)
				return size;
			if (phys + len > high)
				high = phys + len;
		}
	}
	return high ? high : size;
}

/* mkntfs -Q: accept only a single contiguous $Bitmap data run.
 * Stay within the first sector, before the update sequence fixup. */
static void
ntfs_gap(int fd, uint64_t size, uint32_t ss, uint64_t pos, GapCache *gc,
    uint64_t *limit, uint64_t *first, uint64_t *last)
{
	unsigned char b[512], bm[4096];
	uint64_t unit, count, index;
	unsigned len, i, best = 0, runlen = 0;

	if (gc->state < 0)
		return;
	if (gc->state == 0) {
		unsigned char *a, *run;
		uint64_t mft, record, cluster = 0, length = 0;
		unsigned off, r, l, k;

		gc->state = -1;
		if (pread_full(fd, b, sizeof b, 0) ||
		    memcmp(b + 3, "NTFS    ", 8) || rd16(b + 11) != ss ||
		    !b[13] || b[13] > 128 || (b[13] & (b[13] - 1)) != 0)
			return;
		unit = (uint64_t)ss * b[13];
		if (b[64] >= 240)
			record = 1ULL << (256 - b[64]);
		else if (b[64] >= 1 && b[64] <= 16)
			record = (uint64_t)b[64] * unit;
		else
			return;
		mft = rd64(b + 48);
		count = rd64(b + 40) / b[13];
		if (count > size / unit || count > UINT32_MAX ||
		    mft >= size / unit || record < sizeof b ||
		    record > 65536 || 6 * record > size - mft * unit ||
		    pread_full(fd, b, sizeof b, mft * unit + 6 * record) ||
		    memcmp(b, "FILE", 4))
			return;
		for (off = rd16(b + 20); off + 64 <= 510; off += len) {
			a = b + off;
			len = rd32(a + 4);
			if (len < 24 || len > 510 - off)
				break;
			if (rd32(a) != 0x80)
				continue;
			r = rd16(a + 32);
			if (!a[8] || a[9] || r < 64 || r >= len ||
			    rd64(a + 16))
				break;
			run = a + r;
			l = run[0] & 15;
			k = run[0] >> 4;
			if (!k || !l || k > 8 || l > 8 ||
			    r + k + l + 1 >= len || run[k + l + 1] ||
			    (run[k + l] & 128))
				break;
			for (i = 0; i < l; i++)
				length |= (uint64_t)run[1 + i] << (8 * i);
			for (i = 0; i < k; i++)
				cluster |= (uint64_t)run[1 + l + i] << (8 * i);
			if (cluster >= count || length > count - cluster ||
			    length > UINT64_MAX / unit ||
			    length * unit < (count + 7) / 8)
				break;
			gc->unit = unit;
			gc->ntfs_count = count;
			gc->ntfs_bm_cl = cluster;
			gc->state = 1;
			break;
		}
		if (gc->state < 0)
			return;
	}
	/* $MFTMirr can split the empty space in the middle. */
	unit = gc->unit;
	count = gc->ntfs_count;
	if (pos % (8 * unit) != 0)
		return;
	index = pos / (8 * unit);
	if (index >= count / 8)
		return;
	len = (unsigned)(count / 8 - index);
	if (len > sizeof bm)
		len = sizeof bm;
	if (pread_full(fd, bm, len, gc->ntfs_bm_cl * unit + index))
		return;
	*limit = pos + (uint64_t)len * 8 * unit;
	for (i = 0; i < len; i++) {
		runlen = bm[i] ? 0 : runlen + 1;
		if (runlen > best) {
			best = runlen;
			*last = pos + (uint64_t)(i + 1) * 8 * unit;
			*first = *last - (uint64_t)best * 8 * unit;
		}
	}
}

static void
format_gap(int fd, const char *fs, uint64_t size, uint32_t ss,
    uint64_t pos, GapCache *gc, uint64_t *limit, uint64_t *first,
    uint64_t *last)
{
	unsigned char b[512];
	uint64_t base, unit, map, start = size, end = size, vds;
	uint32_t blocks, i, root;
	unsigned char freebyte;

	if (pm_fs_foreign_ufs(fs) || !strcasecmp(fs, "xfs")) {
		group_gap(fd, fs, size, ss, pos, gc, limit, &start, &end);
	} else if (!strcasecmp(fs, "btrfs")) {
		start = btrfs_end(fd, size);
	} else if (!strcasecmp(fs, "ntfs")) {
		ntfs_gap(fd, size, ss, pos, gc, limit, &start, &end);
	} else if (!strcasecmp(fs, "linux-swap")) {
		start = 4096;
		end = size;
	} else if (!strcasecmp(fs, "nilfs2")) {
		/* mkfs.nilfs2 writes segment zero and erases both outer MiB. */
		if (pread_full(fd, b, sizeof b, 1024) || rd32(b + 20) > 6 ||
		    !rd32(b + 48) || size < 2 * 1048576)
			return;
		start = (uint64_t)rd32(b + 48) << (10 + rd32(b + 20));
		end = size - 1048576;
	} else if (!strcasecmp(fs, "f2fs")) {
		/* Keep all metadata and all six current segments of mkfs.f2fs. */
		if (pread_full(fd, b, sizeof b, 1024) || rd32(b + 20) != 9)
			return;
		base = (uint64_t)rd32(b + 92) << 12;
		blocks = rd32(b + 68);
		unit = 4096 * 512;
		if (blocks <= 6 || base >= size ||
		    blocks > (size - base) / unit ||
		    pread_full(fd, b, sizeof b, (uint64_t)rd32(b + 76) << 12) ||
		    rd32(b + 32) != blocks - 6)
			return;
		start = base;
		end = base + blocks * unit;
		for (i = 0; i < 6; i++) {
			uint32_t seg = rd32(b + (i < 3 ? 36 : 84) + i % 3 * 4);
			uint64_t off = base + seg * unit;

			if (seg >= blocks)
				return;
			if (seg < blocks / 2 && off + unit > start)
				start = off + unit;
			if (seg >= blocks / 2 && off < end)
				end = off;
		}
	} else {
		if (!strcasecmp(fs, "udf")) {
			/* UDF 1.02, physical partition, unallocated space bitmap. */
			if (pread_full(fd, b, sizeof b, 256ULL * ss) ||
			    rd16(b) != 2 || rd32(b + 16) < 16 * ss)
				return;
			vds = (uint64_t)rd32(b + 20) * ss;
			for (i = 0; i < 16; i++) {
				if (pread_full(fd, b, sizeof b, vds + i * ss))
					return;
				if (rd16(b) == 5)
					break;
			}
			if (i == 16 || rd32(b + 68) != 0)
				return;
			unit = ss;
			base = rd32(b + 188) * unit;
			blocks = rd32(b + 192);
			if (rd32(b + 64) < 24 + ((uint64_t)blocks + 7) / 8 ||
			    pread_full(fd, b, sizeof b, base) ||
			    rd16(b) != 264 || rd32(b + 16) != blocks ||
			    rd32(b + 20) != ((uint64_t)blocks + 7) / 8)
				return;
			map = base + 24;
			freebyte = 0xff;
		} else if (!strcasecmp(fs, "exfat")) {
			if (pread_full(fd, b, sizeof b, 0) || b[108] > 12 ||
			    (1U << b[108]) != ss || b[109] > 25 - b[108] ||
			    b[110] != 1)
				return;
			unit = (uint64_t)ss << b[109];
			base = (uint64_t)rd32(b + 88) * ss;
			blocks = rd32(b + 92);
			root = rd32(b + 96);
			if (root < 2 || root - 2 >= blocks ||
			    pread_full(fd, b, sizeof b,
			    base + (root - 2) * unit))
				return;
			/* mkexfatfs puts the contiguous bitmap at cluster 2. */
			for (i = 0; i < sizeof b && b[i] != 0x81; i += 32)
				;
			if (i == sizeof b || rd32(b + i + 20) != 2 ||
			    rd64(b + i + 24) < ((uint64_t)blocks + 7) / 8)
				return;
			map = base;
			freebyte = 0;
		} else if (!strcasecmp(fs, "hfs") ||
		    !strcasecmp(fs, "hfsplus")) {
			if (pread_full(fd, b, sizeof b, 1024))
				return;
			if (!strcasecmp(fs, "hfs")) {
				unit = swap32(rd32(b + 20));
				blocks = swap16(rd16(b + 18));
				base = 512ULL * swap16(rd16(b + 28));
				map = 512ULL * swap16(rd16(b + 14));
			} else {
				base = 0;
				unit = swap32(rd32(b + 40));
				blocks = swap32(rd32(b + 44));
				map = unit * swap32(rd32(b + 128));
				if (blocks < 16 ||
				    unit * swap32(rd32(b + 132)) <
				    ((uint64_t)blocks + 7) / 8)
					return;
				/* Exclude the reserved alternate volume header. */
				blocks -= 8;
			}
			if (unit < 512 || unit % 512 || map >= size)
				return;
			blocks &= ~7U;
			freebyte = 0;
		} else {
			return;
		}
		if (base >= size || blocks > (size - base) / unit)
			return;
		end = base + blocks * unit;
		start = base + free_tail(fd, map, blocks, freebyte) * unit;
	}
	/* Replace old boot records, superblocks and UDF anchors (up to 4K). */
	if (start < 257ULL * 4096)
		start = 257ULL * 4096;
	if (size > 257ULL * 4096 && end > size - 257ULL * 4096)
		end = size - 257ULL * 4096;
	start = (start + 4095) & ~4095ULL;
	end &= ~4095ULL;
	if (start < end && size > 514ULL * 4096) {
		*first = start;
		*last = end;
	}
}

static int
copy_temp_to_image_stage(const char *tmp, const char *path, uint64_t offset,
    uint64_t size, int sparse, int device, const char *fs, uint32_t ss,
    unsigned prog_stage, char *err, size_t errlen)
{
	static const uint64_t mirrors[] = { 64ULL << 20, 256ULL << 30 };
	GapCache gc = { 0 };
	uint64_t first = size, last = size, boundary = 0, limit, pos = 0;
	unsigned percent = 0, next;
	size_t m;
	unsigned char *buf;
	int in, out, rc = -1;
	struct stat st;

	in = open(tmp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	out = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	buf = malloc(1024 * 1024);
	if (in < 0 || out < 0 || buf == NULL || (device &&
	    (fstat(in, &st) || !S_ISREG(st.st_mode) ||
	    (uint64_t)st.st_size != size ||
	    fstat(out, &st) || !S_ISCHR(st.st_mode) ||
	    (offset == 0 ? DISKPART(st.st_rdev) == RAW_PART :
	    (DISKPART(st.st_rdev) != RAW_PART || offset % ss != 0))))) {
		snprintf(err, errlen,
		    "Niepoprawny plik tymczasowy lub cel FORMAT");
		goto done;
	}
	while (pos < size) {
		size_t want;
		ssize_t n;
		int nonzero = !sparse || fs != NULL || pos == 0;

		if (pos == boundary) {
			first = last = boundary = size;
			if (fs)
				format_gap(in, fs, size, ss, pos, &gc,
				    &boundary, &first, &last);
		}
		limit = pos < first && first < boundary ? first : boundary;
		if (pos >= first && pos < last) {
			/* Also overwrite old Btrfs superblock mirrors. */
			for (m = 0; m < 2; m++) {
				if (pos <= mirrors[m] &&
				    mirrors[m] + 4096 <= last)
					break;
			}
			if (m == 2) {
				pos = last;
				continue;
			}
			pos = mirrors[m];
			limit = pos + 4096;
		}
		want = limit - pos > 1024 * 1024 ?
		    1024 * 1024 : (size_t)(limit - pos);
		n = pread(in, buf, want, (off_t)pos);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			snprintf(err, errlen, "Odczyt FS tymczasowego: %s",
			    strerror(errno));
			goto done;
		}
		if (n == 0)
			break;
		if (!nonzero)
			nonzero = buf_is_nonzero(buf, (size_t)n);
		if (nonzero &&
		    pwrite_full(out, buf, (size_t)n, offset + pos) != 0) {
			snprintf(err, errlen, "Zapis FS do obrazu: %s",
			    strerror(errno));
			goto done;
		}
		next = prog_stage == PM_SHRINK_WRITE ?
		    74 + (unsigned)(12.0 * (pos + n) / size) :
		    20 + (unsigned)(65.0 * (pos + n) / size);
		if (fs && next != percent) {
			percent = next;
			pm_format_progress(prog_stage, percent);
		}
		pos += (uint64_t)n;
	}
	if (pos != size) {
		snprintf(err, errlen,
		    "Tymczasowy system plików ma nieoczekiwany rozmiar");
		goto done;
	}
	if (fs && device && prog_stage == PM_FMT_WRITE)
		pm_format_progress(PM_FMT_SYNC, 86);
	if (device && fsync(out) < 0) {
		snprintf(err, errlen, "FORMAT fsync: %s", strerror(errno));
		goto done;
	}
	rc = 0;
done:
	if (in >= 0)
		close(in);
	if (out >= 0)
		close(out);
	free(buf);
	return rc;
}

static int
copy_temp_to_image(const char *tmp, const char *path, uint64_t offset,
    uint64_t size, int sparse, int device, const char *fs, uint32_t ss,
    char *err, size_t errlen)
{
	return copy_temp_to_image_stage(tmp, path, offset, size, sparse, device,
	    fs, ss, PM_FMT_WRITE, err, errlen);
}

/* Linux swap v1, 4 KiB pages. The first page holds the header. */
static int
swap_header(int fd, uint64_t size)
{
	unsigned char page[4096] = { 0 };

	wr32(page + 1024, 1);
	wr32(page + 1028, (uint32_t)(size / sizeof page - 1));
	arc4random_buf(page + 1036, 16);
	page[1042] = (page[1042] & 15) | 0x40;
	page[1044] = (page[1044] & 63) | 0x80;
	memcpy(page + sizeof page - 10, "SWAPSPACE2", 10);
	return pwrite_full(fd, page, sizeof page, 0);
}

static void
build_fat_makefs_opt(const char *fs, uint64_t size, uint64_t offset,
    uint32_t ss, int include_offset, char *out, size_t outlen)
{
	char cluster[64] = "";

	if (strcasecmp(fs, "FAT32") == 0 && size / ss < 270 * 2048) {
		uint64_t sectors = size / ss;
		uint32_t entries = ss / 4;

		/* Two FATs, 32 reserved sectors and two reserved entries.
		 * makefs can underallocate the FAT at exact boundaries. */
		if (sectors > 32)
			snprintf(cluster, sizeof cluster,
			    ",sectors_per_cluster=1,sectors_per_fat=%llu",
			    (unsigned long long)((sectors - 30 + entries + 1) /
			    (entries + 2)));
	}
	/* makefs msdos with -O subtracts -O from the size in sectors. */
	snprintf(out, outlen,
	    "size=%llu,hidden_sectors=%llu,bytes_per_sector=%u%s%s%s",
	    (unsigned long long)((include_offset ? offset + size : size) / ss),
	    (unsigned long long)(offset / ss), ss,
	    fs[3] ? ",fat_type=" : "", fs + 3, cluster);
}

static int resize_tool_trusted(const char *);
static int verify_format(const char *, const PmPartition *, const char *,
    uint64_t, char *, size_t);

int
pm_format_staged(const char *path, const PmPartition *part, const char *fs,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	char tmpl[] = "/tmp/pm-makefs.XXXXXX", fs_tmp[PATH_MAX], empty[PATH_MAX];
	char ssbuf[16], sizebuf[32], blocksbuf[32], fatopt[160], startbuf[32];
	char *argv[16], det[32];
	PmPartition local;
	uint64_t offset = part->start, size = part->size;
	uint32_t ss = part->sector_size ? part->sector_size : 512;
	int rc = -1, has_empty = 0, tfd, n = 0;
	int ntfs = strcasecmp(fs, "NTFS") == 0;
	int swap = strcasecmp(fs, "linux-swap") == 0;
	int is_fat = pm_fs_is_fat(fs);
	int is_ext = is_ext_fs(fs);
	int is_staged_type = pm_format_type(fs) != NULL;
	const char *tool = pm_fs_tool_path(fs, is_fat ? 1 : !guard);
	int is_raw = guard && strlen(path) > 6 && path[strlen(path) - 1] == 'c';

	if (!part->size_known || !part->start_known || size > INT64_MAX ||
	    (!ntfs && !is_fat && !is_ext &&
	    (!is_staged_type || !pm_format_geometry(fs, size, ss))) ||
	    (is_ext && (size < 1024 * 1024 || size % 4096 != 0)) ||
	    (guard && !swap && (!tool || !resize_tool_trusted(tool)))) {
		snprintf(err, errlen,
		    "%s: niezgodna geometria lub niezaufany formatter", fs);
		return -1;
	}
	snprintf(ssbuf, sizeof ssbuf, "%u", ss);
	snprintf(sizebuf, sizeof sizebuf, "%llu", (unsigned long long)size);
	snprintf(blocksbuf, sizeof blocksbuf, "%llu",
	    (unsigned long long)(size / 4096));
	if (mkdtemp(tmpl) == NULL) {
		snprintf(err, errlen, "mkdtemp: %s", strerror(errno));
		return -1;
	}
	snprintf(fs_tmp, sizeof fs_tmp, "%s/fs", tmpl);
	snprintf(empty, sizeof empty, "%s/e", tmpl);
	if (!is_fat) {
		tfd = open(fs_tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
		    0600);
		if (tfd < 0 || ftruncate(tfd, (off_t)size) != 0 ||
		    (swap && swap_header(tfd, size) != 0)) {
			snprintf(err, errlen,
			    "Nie można utworzyć obrazu FS: %s",
			    strerror(errno));
			if (tfd >= 0) {
				close(tfd);
				unlink(fs_tmp);
			}
			rmdir(tmpl);
			return -1;
		}
		close(tfd);
	} else {
		if (mkdir(empty, 0700) != 0) {
			snprintf(err, errlen, "mkdir: %s", strerror(errno));
			rmdir(tmpl);
			return -1;
		}
		has_empty = 1;
	}
	snprintf(startbuf, sizeof startbuf, "%llu",
	    (unsigned long long)(offset / ss));
	argv[n++] = (char *)tool;
	if (ntfs) {
		argv[n++] = "-F";
		argv[n++] = "-q";
		argv[n++] = "-Q";
		argv[n++] = "-s";
		argv[n++] = ssbuf;
		argv[n++] = "-p";
		argv[n++] = startbuf;
		argv[n++] = "-H";
		argv[n++] = "255";
		argv[n++] = "-S";
		argv[n++] = "63";
	} else if (is_ext) {
		argv[n++] = "-F";
		argv[n++] = "-q";
		argv[n++] = "-b";
		argv[n++] = "4096";
	} else if (is_fat) {
		build_fat_makefs_opt(fs, size, offset, ss, 0, fatopt,
		    sizeof fatopt);
		argv[n++] = "-t";
		argv[n++] = "msdos";
		argv[n++] = "-S";
		argv[n++] = ssbuf;
		argv[n++] = "-s";
		argv[n++] = sizebuf;
		argv[n++] = "-o";
		argv[n++] = fatopt;
	} else if (pm_fs_foreign_ufs(fs)) {
		argv[n++] = fs[strlen(fs) - 1] == '1' ? "1" : "2";
		argv[n++] = ssbuf;
	} else if (!strcasecmp(fs, "xfs")) {
		argv[n++] = "-K";
		argv[n++] = "-s";
		argv[n++] = ss == 4096 ? "size=4096" : "size=512";
	} else if (strcasecmp(fs, "exFAT") == 0) {
		argv[n++] = "-p";
		argv[n++] = startbuf;
	} else if (strcasecmp(fs, "f2fs") == 0) {
		argv[n++] = "-w";
		argv[n++] = ssbuf;
		argv[n++] = "-t";
		argv[n++] = "0";
	} else if (strcasecmp(fs, "btrfs") == 0 ||
	    strcasecmp(fs, "nilfs2") == 0) {
		argv[n++] = "-K";
	} else if (strcasecmp(fs, "udf") == 0) {
		argv[n++] = ss == 4096 ? "--blocksize=4096" : "--blocksize=512";
		argv[n++] = "--media-type=hd";
		argv[n++] = "--udfrev=1.02";
	} else if (!swap) {
		argv[n++] = strcasecmp(fs, "hfs") == 0 ? "-l" : "-v";
		argv[n++] = "OPENPARTED";
	}
	argv[n++] = fs_tmp;
	if (is_ext)
		argv[n++] = blocksbuf;
	else if (is_fat)
		argv[n++] = empty;
	argv[n] = NULL;
	if (!swap && (!tool || run_tool(argv, err, errlen) != 0))
		goto done;
	local = *part;
	local.start = 0;
	if (is_staged_type &&
	    verify_format(fs_tmp, &local, fs, offset, det, sizeof det)) {
		snprintf(err, errlen, "%s: niepoprawny obraz tymczasowy", fs);
		goto done;
	}
	if (guard && guard(data, err, errlen))
		goto done;
	rc = copy_temp_to_image(fs_tmp, path, (!guard || is_raw) ? offset : 0,
	    size, is_ext || is_fat, guard != NULL,
	    (is_staged_type || ntfs) ? fs : NULL, ss, err, errlen);
done:
	unlink(fs_tmp);
	if (has_empty)
		rmdir(empty);
	rmdir(tmpl);
	return rc;
}

int
pm_image_format_partition(const char *path, const PmPartition *part,
    const char *fs, char *err, size_t errlen)
{
	char offbuf[32], sizebuf[32], blocksbuf[32], offopt[64];
	char tmpl[] = "/tmp/pm-makefs.XXXXXX", ssbuf[16], fatopt[160], det[32];
	char *argv[16];
	uint32_t ss;
	const char *tool, *type = NULL;
	struct stat st;
	uint64_t offset, size;
	int fd, is_ext = 0, is_temp = 0;

	if (path == NULL || part == NULL || fs == NULL || fs[0] == '\0')
		return -1;
	if (!part->start_known || !part->size_known || part->size == 0) {
		snprintf(err, errlen, "Partycja nie ma znanego położenia");
		return -1;
	}
	if (!pm_fs_is_known(fs) || !pm_fs_available(fs, 1)) {
		snprintf(err, errlen,
		    "Formatowanie %s nie jest dostępne dla obrazów", fs);
		return -1;
	}
	if (pm_fs_is_ffs(fs)) {
		type = "ffs";
	} else if (pm_fs_is_fat(fs)) {
		type = "msdos";
	} else if (is_ext_fs(fs)) {
		is_ext = 1;
	} else if (strcasecmp(fs, "NTFS") == 0 || pm_format_type(fs)) {
		is_temp = 1;
	} else {
		snprintf(err, errlen, "Nieobsługiwany system plików: %s", fs);
		return -1;
	}
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		snprintf(err, errlen,
		    "Formatowanie dozwolone tylko dla zwykłego pliku obrazu");
		if (fd >= 0)
			close(fd);
		return -1;
	}
	close(fd);
	offset = part->start;
	size = part->size;
	ss = part->sector_size != 0 ? part->sector_size : 512;
	if (ss < 512 || ss > 4096 || (ss & (ss - 1)) != 0 ||
	    offset % ss != 0 || size % ss != 0) {
		snprintf(err, errlen, "FORMAT: nieprawidłowa geometria partycji");
		return -1;
	}
	if (offset > (uint64_t)st.st_size ||
	    size > (uint64_t)st.st_size - offset) {
		snprintf(err, errlen, "Partycja wykracza poza plik obrazu");
		return -1;
	}
	snprintf(ssbuf, sizeof ssbuf, "%u", ss);
	snprintf(offbuf, sizeof offbuf, "%llu", (unsigned long long)offset);
	snprintf(sizebuf, sizeof sizebuf, "%llu", (unsigned long long)size);

	pm_format_progress(PM_FMT_CREATE, 10);
	if (!is_ext && !is_temp) {
		int n = 0;

		if (mkdtemp(tmpl) == NULL) {
			snprintf(err, errlen, "mkdtemp: %s", strerror(errno));
			return -1;
		}
		tool = pm_fs_tool_path(fs, 1);
		argv[n++] = (char *)(tool != NULL ? tool : "/usr/sbin/makefs");
		argv[n++] = "-t";
		argv[n++] = (char *)type;
		argv[n++] = "-S";
		argv[n++] = ssbuf;
		argv[n++] = "-O";
		argv[n++] = offbuf;
		argv[n++] = "-s";
		argv[n++] = sizebuf;
		if (pm_fs_is_ffs(fs) && fs[3] != '\0') {
			argv[n++] = "-o";
			argv[n++] = fs[3] == '1' ? "version=1" : "version=2";
		} else if (pm_fs_is_fat(fs)) {
			build_fat_makefs_opt(fs, size, offset, ss, 1, fatopt,
			    sizeof fatopt);
			argv[n++] = "-o";
			argv[n++] = fatopt;
		}
		argv[n++] = (char *)path;
		argv[n++] = tmpl;
		argv[n] = NULL;
		if (run_tool(argv, err, errlen) != 0) {
			rmdir(tmpl);
			return -1;
		}
		rmdir(tmpl);
	} else if (is_ext) {
		if (size < 1024 * 1024 || size % 4096 != 0) {
			snprintf(err, errlen,
			    "System plików %s wymaga rozmiaru >= 1 MiB "
			    "i wyrównania do 4096 B", fs);
			return -1;
		}
		snprintf(blocksbuf, sizeof blocksbuf, "%llu",
		    (unsigned long long)(size / 4096));
		snprintf(offopt, sizeof offopt, "offset=%llu",
		    (unsigned long long)offset);
		tool = pm_fs_tool_path(fs, 1);
		argv[0] = (char *)tool;
		argv[1] = "-F";
		argv[2] = "-q";
		argv[3] = "-b";
		argv[4] = "4096";
		argv[5] = "-E";
		argv[6] = offopt;
		argv[7] = (char *)path;
		argv[8] = blocksbuf;
		argv[9] = NULL;
		if (run_tool(argv, err, errlen) != 0)
			return -1;
	} else {
		if (pm_format_staged(path, part, fs, NULL, NULL, err, errlen))
			return -1;
	}

	pm_format_progress(PM_FMT_VERIFY, 90);
	if (pm_image_verify_format(path, part, fs, det, sizeof det) != 0) {
		snprintf(err, errlen,
		    "FORMAT FAILED: narzędzie zakończyło się, ale weryfikacja "
		    "na obrazie nie potwierdziła %s (wykryto %s)",
		    fs, det[0] != '\0' ? det : "brak");
		return -1;
	}
	return 0;
}

int
pm_image_extract_partition(const char *path, const PmPartition *part,
    const char *outpath, char *err, size_t errlen)
{
	unsigned char stack_buf[65536];
	unsigned char *buf;
	size_t bufsz = 262144;
	uint64_t pos = 0;
	struct stat st;
	int in = -1, out = -1, rc = -1;

	if (path == NULL || part == NULL || outpath == NULL ||
	    !part->start_known || !part->size_known) {
		snprintf(err, errlen, "Brak danych partycji do ekstrakcji");
		return -1;
	}
	in = open_reg_image(path, O_RDONLY, &st,
	    "Ekstrakcja dozwolona tylko z pliku obrazu",
	    "Nie można otworzyć obrazu", err, errlen);
	if (in < 0)
		return -1;
	if (part->start > (uint64_t)st.st_size ||
	    part->size > (uint64_t)st.st_size - part->start) {
		snprintf(err, errlen, "Odczyt partycji nie powiódł się");
		close(in);
		return -1;
	}
	out = open(outpath,
	    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (out < 0) {
		snprintf(err, errlen, "open %s: %s", outpath, strerror(errno));
		close(in);
		return -1;
	}
	buf = malloc(bufsz);
	if (buf == NULL) {
		buf = stack_buf;
		bufsz = sizeof stack_buf;
	}
	while (pos < part->size) {
		size_t chunk = part->size - pos > bufsz ?
		    bufsz : (size_t)(part->size - pos);

		if (pread_full(in, buf, chunk, part->start + pos) != 0) {
			snprintf(err, errlen,
			    "Odczyt partycji nie powiódł się");
			goto done;
		}
		if (buf_is_nonzero(buf, chunk) &&
		    pwrite_full(out, buf, chunk, pos) != 0) {
			snprintf(err, errlen,
			    "Zapis partycji nie powiódł się");
			goto done;
		}
		pos += chunk;
	}
	if (ftruncate(out, (off_t)part->size) != 0) {
		snprintf(err, errlen, "Zapis partycji nie powiódł się");
		goto done;
	}
	rc = 0;
done:
	if (buf != stack_buf)
		free(buf);
	close(in);
	close(out);
	return rc;
}

/* Odczyt sygnatur wyłącznie wewnątrz rozpoznanej partycji. */
static int
probe_read(int fd, const PmPartition *part, uint64_t off, void *buf,
    size_t len)
{
	uint64_t mask = part->sector_size == 4096 ? 4095 : 511;
	uint64_t abs_off, aligned_off, aligned_end;
	size_t delta, aligned_len;
	unsigned char stack_buf[4096];
	unsigned char *tmp;
	int rc;

	if (!part->size_known || off > part->size || len > part->size - off ||
	    part->start > (uint64_t)LLONG_MAX - off ||
	    len > (uint64_t)LLONG_MAX - part->start - off)
		return -1;
	abs_off = part->start + off;
	aligned_off = abs_off & ~mask;
	delta = (size_t)(abs_off - aligned_off);
	if (delta == 0 && (len & mask) == 0)
		return pread_full(fd, buf, len, abs_off);
	aligned_end = (abs_off + len + mask) & ~mask;
	aligned_len = (size_t)(aligned_end - aligned_off);
	tmp = aligned_len <= sizeof stack_buf ? stack_buf : malloc(aligned_len);
	if (tmp == NULL)
		return -1;
	rc = pread_full(fd, tmp, aligned_len, aligned_off);
	if (rc == 0)
		memcpy(buf, tmp + delta, len);
	if (tmp != stack_buf)
		free(tmp);
	return rc;
}

static int
ntfs_boot_sector_valid(const unsigned char *sb, uint64_t part_size)
{
	uint16_t bps;
	uint8_t spc;
	uint64_t total_sec;

	if (rd16(sb + 510) != MBR_SIGNATURE ||
	    memcmp(sb + 3, "NTFS    ", 8) != 0)
		return 0;
	bps = rd16(sb + 11);
	if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0)
		return 0;
	spc = sb[13];
	if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0)
		return 0;
	total_sec = rd64(sb + 40);
	if (total_sec == 0)
		return 0;
	if (part_size > 0 && total_sec > part_size / bps)
		return 0;
	return 1;
}

static int
fat_boot_sector_valid(const unsigned char *sb)
{
	uint16_t bps;
	uint8_t spc, nfats;
	uint32_t total_sec;

	if (rd16(sb + 510) != MBR_SIGNATURE)
		return 0;
	if (memcmp(sb + 54, "FAT", 3) != 0 &&
	    memcmp(sb + 82, "FAT", 3) != 0)
		return 0;
	bps = rd16(sb + 11);
	if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0)
		return 0;
	spc = sb[13];
	if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0)
		return 0;
	nfats = sb[16];
	if (nfats == 0)
		return 0;
	total_sec = rd16(sb + 19);
	if (total_sec == 0)
		total_sec = rd32(sb + 32);
	return total_sec != 0;
}

void
pm_image_probe_fs_fd(int fd, const PmPartition *part, char *out,
    size_t outlen)
{
	unsigned char sb[512], boot[512], iso[8];
	const PmPartitionType *ptype;
	int foreign_bsd, boot_ok, ext_ok = 0;

	if (out == NULL || outlen == 0)
		return;
	out[0] = '\0';
	if (fd < 0 || part == NULL || !part->start_known || !part->size_known)
		return;
	/*
	 * Sektor 0 z poprawnym sektorem rozruchowym NTFS lub FAT (BPB + 0xAA55)
	 * sprawdzamy przed UFS1/UFS2: szybkie formatowanie mkntfs -Q nie
	 * zeruje starych superbloków FFS pod offsetem +8192/+65536, natomiast
	 * newfs FFS zeruje sektor startowy.
	 */
	boot_ok = probe_read(fd, part, 0, boot, sizeof boot) == 0;
	if (boot_ok) {
		if (memcmp(boot + 3, "EXFAT   ", 8) == 0 &&
		    rd16(boot + 510) == MBR_SIGNATURE && boot[108] >= 9 &&
		    boot[108] <= 12 && rd32(boot + 92) > 0) {
			strlcpy(out, "exFAT", outlen);
			return;
		}
		if (ntfs_boot_sector_valid(boot, part->size)) {
			strlcpy(out, "NTFS", outlen);
			return;
		}
		if (fat_boot_sector_valid(boot)) {
			strlcpy(out, "FAT", outlen);
			return;
		}
	}
	/* Wspólny magic UFS/FFS nie identyfikuje FreeBSD ani NetBSD. */
	ptype = pm_type_by_name(part->type);
	if (ptype == NULL)
		ptype = pm_type_by_guid(part->type_guid);
	if (ptype == NULL && part->mbr_type != 0)
		ptype = pm_type_by_mbr(part->mbr_type);
	foreign_bsd = ptype != NULL &&
	    (strcmp(ptype->name, "FreeBSD UFS") == 0 ||
	    strcmp(ptype->name, "FreeBSD") == 0 ||
	    strcmp(ptype->name, "NetBSD FFS") == 0 ||
	    strcmp(ptype->name, "NetBSD") == 0);
	if (foreign_bsd) {
		PmPartition measured = *part;
		int v = pm_ffs_version_fd(fd, &measured);

		if (v > 0 && measured.ffs_size_bytes > 0 &&
		    measured.ffs_size_bytes <= part->size) {
			snprintf(out, outlen, "%s%d",
			    ptype->mbr_type == 0xa5 ? "ufs" : "ffsv", v);
			return;
		}
	}
	if (!foreign_bsd && probe_read(fd, part,
	    SBLOCK_UFS1 + FFS_MAGIC_OFFSET, sb, 4) == 0) {
		uint32_t magic = rd32(sb);

		if (magic == FFS1_MAGIC || magic == FFS2_MAGIC)
			strlcpy(out, "ffs", outlen);
	}
	if (!foreign_bsd && out[0] == '\0' && probe_read(fd, part,
	    SBLOCK_UFS2 + FFS_MAGIC_OFFSET, sb, 4) == 0) {
		uint32_t magic = rd32(sb);

		if (magic == FFS1_MAGIC || magic == FFS2_MAGIC)
			strlcpy(out, "ffs", outlen);
	}
	if (out[0] == '\0' &&
	    probe_read(fd, part, 16 * 2048 + 1, iso, 5) == 0 &&
	    memcmp(iso, "CD001", 5) == 0)
		strlcpy(out, "cd9660", outlen);
	if (out[0] == '\0')
		ext_ok = probe_read(fd, part, 1024, sb, sizeof sb) == 0;
	if (ext_ok && rd16(sb + 56) == 0xef53)
		strlcpy(out, pm_fs_classify_ext(rd32(sb + 92), rd32(sb + 96),
		    rd32(sb + 100)), outlen);
	if (out[0] == '\0' && boot_ok) {
		if (memcmp(boot, "XFSB", 4) == 0) {
			uint32_t bs = swap32(rd32(boot + 4));

			if (bs >= 512 && bs <= 65536 && (bs & (bs - 1)) == 0)
				strlcpy(out, "xfs", outlen);
		} else if (memcmp(boot + 32, "NXSB", 4) == 0) {
			uint32_t bs = rd32(boot + 36);

			if (bs >= 4096 && bs <= 65536 && (bs & (bs - 1)) == 0)
				strlcpy(out, "apfs", outlen);
		}
	}
	if (out[0] == '\0' && ext_ok) {
		if (sb[0] == 'H' && sb[1] == '+' && sb[2] == 0 && sb[3] == 4)
			strlcpy(out, "hfsplus", outlen);
		else if (memcmp(sb, "BD", 2) == 0 && sb[36] <= 27)
			strlcpy(out, "hfs", outlen);
		else if (rd32(sb) == 0xf2f52010 && rd32(sb + 16) == 12)
			strlcpy(out, "f2fs", outlen);
		else if (rd16(sb + 6) == 0x3434 && rd32(sb) == 2)
			strlcpy(out, "nilfs2", outlen);
		else if (rd32(sb) == 1 && rd32(sb + 4) > 0 &&
		    probe_read(fd, part, 4086, sb, 10) == 0 &&
		    memcmp(sb, "SWAPSPACE2", 10) == 0)
			strlcpy(out, "linux-swap", outlen);
	}
	if (out[0] == '\0' && probe_read(fd, part,
	    32769 + (part->sector_size == 4096 ? 4096 : 2048), sb, 5) == 0 &&
	    (memcmp(sb, "NSR02", 5) == 0 || memcmp(sb, "NSR03", 5) == 0))
		strlcpy(out, "udf", outlen);
	if (out[0] == '\0' &&
	    probe_read(fd, part, 0x10040, sb, 8) == 0 &&
	    memcmp(sb, "_BHRfS_M", 8) == 0)
		strlcpy(out, "btrfs", outlen);
}

void
pm_image_probe_fs(const char *path, const PmPartition *part, char *out,
    size_t outlen)
{
	int fd;

	if (out == NULL || outlen == 0)
		return;
	out[0] = '\0';
	if (path == NULL || part == NULL || !part->start_known ||
	    !part->size_known)
		return;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	pm_image_probe_fs_fd(fd, part, out, outlen);
	close(fd);
}

/* FORMAT must distinguish variants even when the model uses a family name. */
/* Check the geometry and alternate metadata of the freshly written FS. */
static int
image_format_valid(int fd, const PmPartition *p, const char *fs, uint64_t start)
{
	unsigned char a[512], b[512];
	uint64_t size = p->size;
	uint32_t ss = p->sector_size ? p->sector_size : 512;

	if (size < 40960)
		return 0;
	if (pm_fs_foreign_ufs(fs)) {
		uint64_t off = fs[strlen(fs) - 1] == '1' ?
		    SBLOCK_UFS1 : SBLOCK_UFS2;
		uint32_t frag, backup;

		if (probe_read(fd, p, off, a, sizeof a))
			return 0;
		frag = rd32(a + 52);
		backup = rd32(a + 8);
		return frag >= ss && backup && (uint64_t)backup * frag > off &&
		    !probe_read(fd, p, (uint64_t)backup * frag, b, sizeof b) &&
		    !memcmp(a + 44, b + 44, 16) && !memcmp(a + 184, b + 184, 8);
	}
	if (!strcmp(fs, "xfs")) {
		uint64_t ag;

		if (probe_read(fd, p, 0, a, sizeof a) ||
		    swap32(rd32(a + 4)) != 4096 ||
		    swap64(rd64(a + 8)) != size / 4096 ||
		    swap16(rd16(a + 102)) != ss || swap32(rd32(a + 88)) < 2)
			return 0;
		ag = (uint64_t)swap32(rd32(a + 84)) * 4096;
		return ag && !probe_read(fd, p, ag, b, sizeof b) &&
		    !memcmp(a, b, 48) && !probe_read(fd, p, ss, b, sizeof b) &&
		    !memcmp(b, "XAGF", 4);
	}
	if (!strcmp(fs, "exFAT"))
		return probe_read(fd, p, 0, a, sizeof a) == 0 &&
		    a[108] == 9 && rd64(a + 64) == start / 512 &&
		    rd64(a + 72) == size / 512 &&
		    probe_read(fd, p, 12 * 512, b, sizeof b) == 0 &&
		    !memcmp(a, b, sizeof a);
	if (!strcmp(fs, "btrfs"))
		return probe_read(fd, p, 65536, a, sizeof a) == 0 &&
		    rd64(a + 48) == 65536 && rd64(a + 112) == size &&
		    probe_read(fd, p, 1ULL << 26, b, sizeof b) == 0 &&
		    rd64(b + 48) == (1ULL << 26) &&
		    !memcmp(a + 32, b + 32, 16) && !memcmp(a + 64, b + 64, 56);
	if (!strcmp(fs, "udf"))
		return probe_read(fd, p, 256 * ss, a, sizeof a) == 0 &&
		    probe_read(fd, p, size - ss, b, sizeof b) == 0 &&
		    rd16(a) == 2 && rd16(b) == 2 && rd32(a + 12) == 256 &&
		    rd32(b + 12) == size / ss - 1 && rd32(a + 16) > 0 &&
		    !memcmp(a + 16, b + 16, 16);
	if (probe_read(fd, p, 1024, a, sizeof a) != 0)
		return 0;
	if (!strcmp(fs, "linux-swap"))
		return rd32(a + 4) == size / 4096 - 1 && rd32(a + 8) == 0;
	if (!strcmp(fs, "nilfs2"))
		return rd64(a + 32) == size && rd64(a + 24) > 0 &&
		    probe_read(fd, p, size - 4096, b, sizeof b) == 0 &&
		    !memcmp(a, b, sizeof a);
	if (!strcmp(fs, "f2fs"))
		return rd32(a + 8) == (ss == 4096 ? 12U : 9U) &&
		    rd64(a + 36) == size / 4096 &&
		    probe_read(fd, p, 5120, b, sizeof b) == 0 &&
		    !memcmp(a, b, sizeof a);
	if (probe_read(fd, p, size - 1024, b, sizeof b) != 0)
		return 0;
	if (!strcmp(fs, "hfsplus"))
		return (uint64_t)swap32(rd32(a + 40)) *
		    swap32(rd32(a + 44)) == size && !memcmp(a, b, 48);
	if (!strcmp(fs, "hfs")) {
		uint32_t block = swap32(rd32(a + 20));
		uint64_t end = (uint64_t)block * swap16(rd16(a + 18)) +
		    512ULL * swap16(rd16(a + 28)) + 1024;

		return block >= 512 && end <= size && size - end < block &&
		    !memcmp(a, b, 30);
	}
	return 0;
}

int
pm_image_verify_format(const char *path, const PmPartition *part,
    const char *fs, char *det, size_t len)
{
	return verify_format(path, part, fs, part->start, det, len);
}

static int
verify_format(const char *path, const PmPartition *part, const char *fs,
    uint64_t start, char *det, size_t len)
{
	unsigned char sb[512];
	int fd, rc = -1;

	det[0] = '\0';
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	pm_image_probe_fs_fd(fd, part, det, len);
	if (strcmp(det, "ffs") == 0 && pm_fs_is_ffs(fs)) {
		PmPartition measured = *part;
		int version = pm_ffs_version_fd(fd, &measured);

		if (version < 0)
			goto out;
		snprintf(det, len, "FFS%d", version);
		if (fs[3] == '\0' || strcasecmp(fs, det) == 0)
			rc = 0;
	} else if (strcmp(det, "FAT") == 0 && pm_fs_is_fat(fs)) {
		uint64_t total, overhead, fatsz, clusters;
		uint32_t bps, roots, bits;

		if (probe_read(fd, part, 0, sb, sizeof sb) != 0 ||
		    !fat_boot_sector_valid(sb))
			goto out;
		bps = rd16(sb + 11);
		roots = rd16(sb + 17);
		total = rd16(sb + 19);
		if (total == 0)
			total = rd32(sb + 32);
		fatsz = rd16(sb + 22);
		if (fatsz == 0)
			fatsz = rd32(sb + 36);
		overhead = rd16(sb + 14) + sb[16] * fatsz +
		    (roots * 32 + bps - 1) / bps;
		if (total * bps != part->size || total <= overhead ||
		    fatsz == 0 || rd16(sb + 14) == 0)
			goto out;
		clusters = (total - overhead) / sb[13];
		if (clusters == 0 || (clusters >= 65525) != (rd16(sb + 22) == 0) ||
		    (clusters >= 65525) != (roots == 0))
			goto out;
		bits = clusters < 4085 ? 12 : clusters < 65525 ? 16 : 32;
		if ((clusters + 2) * bits > fatsz * bps * 8)
			goto out;
		snprintf(det, len, "FAT%u", bits);
		if (strcasecmp(fs, "FAT") == 0 || strcasecmp(det, fs) == 0)
			rc = 0;
	} else if (strcasecmp(det, fs) == 0 && strcmp(det, "NTFS") == 0) {
		if (probe_read(fd, part, 0, sb, sizeof sb) == 0 &&
		    ntfs_boot_sector_valid(sb, part->size) &&
		    rd64(sb + 40) + 1 == part->size / rd16(sb + 11))
			rc = 0;
	} else if (strcasecmp(det, fs) == 0 && strncmp(det, "ext", 3) == 0) {
		if (probe_read(fd, part, 1024, sb, sizeof sb) != 0)
			goto out;
		if (rd32(sb + 24) == 2 && ext_sb_blocks(sb) == part->size / 4096)
			rc = 0;
	} else if (strcasecmp(det, fs) == 0 && pm_format_type(fs) &&
	    image_format_valid(fd, part, det, start)) {
		rc = 0;
	}
out:
	close(fd);
	return rc;
}

int
pm_partition_zero_fd(int fd, const PmPartition *part, char *err, size_t errlen)
{
	unsigned char stack_buf[65536];
	unsigned char *buf;
	size_t bufsz = 262144, n;
	uint64_t off;
	int rc = 0;

	if (fd < 0 || part == NULL || !part->start_known ||
	    !part->size_known || part->size == 0 ||
	    part->size > (uint64_t)LLONG_MAX ||
	    part->start > (uint64_t)LLONG_MAX - part->size) {
		snprintf(err, errlen, "Nieznana geometria pustej partycji");
		return -1;
	}
	buf = malloc(bufsz);
	if (buf == NULL) {
		buf = stack_buf;
		bufsz = sizeof stack_buf;
	}
	for (off = 0; off < part->size; off += n) {
		n = part->size - off > bufsz ? bufsz :
		    (size_t)(part->size - off);
		if (pread_full(fd, buf, n, part->start + off) != 0) {
			snprintf(err, errlen,
			    "Nie można potwierdzić pustej partycji: błąd odczytu");
			rc = -1;
			break;
		}
		if (buf_is_nonzero(buf, n)) {
			snprintf(err, errlen,
			    "Partycja %s zawiera dane; brak rozpoznanego FS "
			    "nie oznacza pustej partycji", part->id);
			rc = -1;
			break;
		}
	}
	if (buf != stack_buf)
		free(buf);
	return rc;
}

/* Pin only the directories needed by the trust check before unveil hides
 * their pathnames. CLOEXEC keeps these handles out of external tools.
 * fstat below still checks their CURRENT ownership and permissions. */
static const char *resize_dirs[] = {
	"/usr", "/usr/local", "/usr/local/sbin"
};
static int resize_dir_fds[] = { -1, -1, -1 };

void
pm_ext_resize_prepare(void)
{
	size_t i;

	for (i = 0; i < sizeof resize_dirs / sizeof resize_dirs[0]; i++) {
		if (resize_dir_fds[i] < 0)
			resize_dir_fds[i] = open(resize_dirs[i],
			    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	}
}

static int
resize_tool_trusted(const char *path)
{
	struct stat st;
	size_t i;

	for (i = 0; i < sizeof resize_dirs / sizeof resize_dirs[0]; i++) {
		int rc = resize_dir_fds[i] >= 0 ?
		    fstat(resize_dir_fds[i], &st) : lstat(resize_dirs[i], &st);

		if (rc != 0 || !S_ISDIR(st.st_mode) ||
		    st.st_uid != 0 || (st.st_mode & 022) != 0)
			return 0;
	}
	return lstat(path, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_uid == 0 && (st.st_mode & 022) == 0 &&
	    access(path, X_OK) == 0;
}

int
pm_ext_resize_available(void)
{
	return resize_tool_trusted("/usr/local/sbin/e2fsck") &&
	    resize_tool_trusted("/usr/local/sbin/resize2fs");
}

/* e2fsprogs updates individual superblock fields with byte writes.
 * OpenBSD raw disk physio requires 512-byte-aligned OFFSETS; the block
 * alias performs the required buffered read/modify/write. Confirm that
 * the alias is the same partition, never fall back after a failed resize. */
static int
block_alias(const char *path, const struct stat *raw_st,
    const unsigned char *signature, size_t siglen, off_t offset,
    const char *failure, char *out, size_t outlen, char *err, size_t errlen)
{
	struct stat st;
	unsigned char sb[1024];
	size_t i, len = strlen(path);
	int fd, ok;

	if (strncmp(path, "/dev/r", 6) != 0 || len < 9 ||
	    path[len - 1] < 'a' || path[len - 1] > 'p' ||
	    path[len - 1] == 'c')
		goto bad;
	for (i = 6; i < len; i++) {
		if (!((path[i] >= 'a' && path[i] <= 'z') ||
		    (path[i] >= '0' && path[i] <= '9')))
			goto bad;
	}
	if (snprintf(out, outlen, "/dev/%s", path + 6) >= (int)outlen)
		goto bad;
	fd = open(out, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		goto bad;
	ok = fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) &&
	    minor(st.st_rdev) == minor(raw_st->st_rdev) &&
	    pread_full(fd, sb, siglen, (uint64_t)offset) == 0 &&
	    memcmp(sb, signature, siglen) == 0;
	close(fd);
	if (ok)
		return 0;
bad:
	snprintf(err, errlen, failure, path);
	return -1;
}

/* Deliberately limited to verified 4 KiB ext with an internal journal.
 * e2fsck -fn must return exactly zero; no automatic repair or force resize. */
int
pm_ext_resize_guarded(const char *path, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	unsigned char sb[1024];
	struct stat st;
	char blockpath[PATH_MAX], blocks[32];
	uint64_t old_blocks, want;
	char *check[] = { "/usr/local/sbin/e2fsck", "-fn", (char *)path, NULL };
	char *resize[] = {
		"/usr/local/sbin/resize2fs", (char *)path, blocks, NULL
	};
	int fd;

	if (!pm_ext_resize_available() || new_bytes > (uint64_t)LLONG_MAX ||
	    new_bytes < 1048576 || new_bytes % 4096 != 0) {
		snprintf(err, errlen,
		    "RESIZE ext wymaga zaufanych e2fsck/resize2fs i rozmiaru "
		    "wyrównanego do 4096 B");
		return -1;
	}
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 ||
	    pread_full(fd, sb, sizeof sb, 1024) != 0) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen, "Nie można odczytać superbloku ext");
		return -1;
	}
	close(fd);
	if (S_ISCHR(st.st_mode)) {
		if (block_alias(path, &st, sb, sizeof sb, 1024,
		    "RESIZE ext: brak zgodnego blokowego urzadzenia partycji "
		    "dla %s", blockpath, sizeof blockpath, err, errlen) != 0)
			return -1;
		check[2] = blockpath;
		resize[1] = blockpath;
	} else if (!S_ISREG(st.st_mode)) {
		snprintf(err, errlen, "RESIZE ext: nieobslugiwany typ celu");
		return -1;
	}
	old_blocks = ext_sb_blocks(sb);
	want = new_bytes / 4096;
	if (!ext_sb_ready(sb) || old_blocks == 0) {
		snprintf(err, errlen,
		    "Nieobsługiwany RESIZE ext: wymagany blok 4096 B, "
		    "wewnętrzny journal, bez szyfrowania/metablockgroups");
		return -1;
	}
	if ((guard != NULL && guard(data, err, errlen) != 0) ||
	    run_tool(check, err, errlen) != 0)
		return -1;
	if (guard != NULL && guard(data, err, errlen) != 0)
		return -1;
	snprintf(blocks, sizeof blocks, "%llu", (unsigned long long)want);
	if (run_tool(resize, err, errlen) != 0 ||
	    (guard != NULL && guard(data, err, errlen) != 0) ||
	    run_tool(check, err, errlen) != 0)
		return -1;
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || pread_full(fd, sb, sizeof sb, 1024) != 0) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen, "Brak odczytu superbloku po RESIZE");
		return -1;
	}
	close(fd);
	if (rd16(sb + 56) != 0xef53 || rd32(sb + 24) != 2 ||
	    ext_sb_blocks(sb) != want) {
		snprintf(err, errlen,
		    "Niezależna weryfikacja rozmiaru ext po RESIZE nie "
		    "powiodła się");
		return -1;
	}
	return 0;
}

static int
fat_resize(const char *path, uint64_t new_bytes, int scratch,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen);

int
pm_image_resize_partition(const char *path, const PmPartition *part,
    uint64_t new_bytes, char *err, size_t errlen)
{
	char dir[] = "/tmp/pm-resize.XXXXXXXX", tmp[128];
	int rc = -1, fd, native_shrink;
	struct stat st;

	if (path == NULL || part == NULL || !part->start_known) {
		snprintf(err, errlen, "RESIZE wymaga poprawnych granic obrazu");
		return -1;
	}
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    part->start > (uint64_t)st.st_size ||
	    new_bytes > (uint64_t)st.st_size - part->start ||
	    part->size > (uint64_t)st.st_size - part->start) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen, "RESIZE wymaga poprawnych granic obrazu");
		return -1;
	}
	close(fd);
	if (mkdtemp(dir) == NULL) {
		snprintf(err, errlen, "Nie można utworzyć prywatnej kopii FS");
		return -1;
	}
	snprintf(tmp, sizeof tmp, "%s/fs", dir);
	if (pm_image_extract_partition(path, part, tmp, err, errlen) != 0)
		goto done;
	/* Enlarge only the scratch file, never truncate a live filesystem. */
	if (new_bytes > part->size) {
		fd = open(tmp, O_RDWR | O_CLOEXEC);
		if (fd < 0 || ftruncate(fd, (off_t)new_bytes) != 0) {
			if (fd >= 0)
				close(fd);
			snprintf(err, errlen,
			    "Brak miejsca na powiększenie kopii FS");
			goto done;
		}
		close(fd);
	}
	native_shrink = new_bytes < part->size &&
	    pm_fs_can_shrink_native(part->fs, 1);
	if (strcasecmp(part->fs, "NTFS") == 0) {
		if (pm_ntfs_resize_guarded(tmp, new_bytes, NULL, NULL, err,
		    errlen) != 0)
			goto done;
	} else if (pm_fs_is_fat(part->fs)) {
		if (fat_resize(tmp, new_bytes, 1, NULL, NULL, err, errlen) != 0)
			goto done;
	} else if (strcasecmp(part->fs, "linux-swap") == 0) {
		if (pm_swap_grow_guarded(tmp, 0, new_bytes, NULL, NULL, err,
		    errlen) != 0)
			goto done;
	} else if (strcasecmp(part->fs, "exFAT") == 0) {
		if (pm_exfat_grow_guarded(tmp, 0, new_bytes, NULL, NULL, err,
		    errlen) != 0)
			goto done;
	} else if (native_shrink) {
		if (pm_ffsv1_shrink_guarded(tmp, part->size, new_bytes,
		    part->sector_size ? part->sector_size : 512, 1,
		    NULL, NULL, err, errlen) != 0)
			goto done;
	} else if (new_bytes > part->size &&
	    pm_grow_tool_path(part->fs, 1) != NULL) {
		if (pm_external_grow_guarded(tmp, part->fs, new_bytes,
		    part->sector_size ? part->sector_size : 512, 1,
		    NULL, NULL, err, errlen) != 0)
			goto done;
	} else {
		if (pm_ext_resize_path(tmp, new_bytes, err, errlen) != 0)
			goto done;
	}
	if (copy_temp_to_image(tmp, path, part->start, new_bytes,
	    !native_shrink, 0, NULL, 0, err, errlen) != 0)
		goto done;
	rc = 0;
done:
	unlink(tmp);
	rmdir(dir);
	return rc;
}

int
pm_ntfs_resize_available(void)
{
	return resize_tool_trusted("/usr/local/sbin/ntfsresize");
}

int
pm_ntfs_resize_guarded(const char *path, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	unsigned char boot[512];
	struct stat st;
	char blockpath[PATH_MAX], sizebuf[32];
	const char *target = path;
	uint16_t bps;
	uint64_t total_sec, vol_bytes;
	int fd;

	if (!pm_ntfs_resize_available() || new_bytes > (uint64_t)LLONG_MAX ||
	    new_bytes < 2 * 1048576ULL || new_bytes % 4096 != 0) {
		snprintf(err, errlen,
		    "RESIZE NTFS wymaga zaufanego /usr/local/sbin/ntfsresize "
		    "i rozmiaru wyrównanego do 4096 B");
		return -1;
	}
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 ||
	    pread_full(fd, boot, sizeof boot, 0) != 0) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen,
		    "Nie można odczytać sektora startowego NTFS");
		return -1;
	}
	close(fd);
	if (memcmp(boot + 3, "NTFS    ", 8) != 0 ||
	    rd16(boot + 510) != MBR_SIGNATURE) {
		snprintf(err, errlen,
		    "Brak poprawnej sygnatury NTFS w sektorze rozruchowym");
		return -1;
	}
	bps = rd16(boot + 11);
	if (bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) {
		snprintf(err, errlen,
		    "Nieobsługiwany rozmiar sektora NTFS: %u",
		    (unsigned int)bps);
		return -1;
	}
	if (S_ISCHR(st.st_mode)) {
		if (block_alias(path, &st, boot, sizeof boot, 0,
		    "RESIZE NTFS: brak zgodnego blokowego urządzenia partycji "
		    "dla %s", blockpath, sizeof blockpath, err, errlen) != 0)
			return -1;
		target = blockpath;
	} else if (!S_ISREG(st.st_mode)) {
		snprintf(err, errlen, "RESIZE NTFS: nieobsługiwany typ celu");
		return -1;
	}
	snprintf(sizebuf, sizeof sizebuf, "%llu", (unsigned long long)new_bytes);
	{
		char *check_argv[] = {
			"/usr/local/sbin/ntfsresize", "-f", "-P", "-n", "-s",
			sizebuf, (char *)target, NULL
		};
		char *resize_argv[] = {
			"/usr/local/sbin/ntfsresize", "-f", "-P", "-s",
			sizebuf, (char *)target, NULL
		};

		if ((guard != NULL && guard(data, err, errlen) != 0) ||
		    run_tool(check_argv, err, errlen) != 0)
			return -1;
		if ((guard != NULL && guard(data, err, errlen) != 0) ||
		    run_tool(resize_argv, err, errlen) != 0)
			return -1;
	}
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || pread_full(fd, boot, sizeof boot, 0) != 0) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen, "Brak odczytu sektora NTFS po RESIZE");
		return -1;
	}
	close(fd);
	bps = rd16(boot + 11);
	total_sec = rd64(boot + 40);
	vol_bytes = total_sec * (uint64_t)bps;
	if (memcmp(boot + 3, "NTFS    ", 8) != 0 || vol_bytes == 0 ||
	    vol_bytes > new_bytes || new_bytes - vol_bytes > 65536ULL) {
		snprintf(err, errlen,
		    "Niezależna weryfikacja rozmiaru NTFS po RESIZE nie "
		    "powiodła się (%llu B wobec %llu B)",
		    (unsigned long long)vol_bytes,
		    (unsigned long long)new_bytes);
		return -1;
	}
	return 0;
}

int
pm_fat_resize_available(void)
{
	return 1;
}

static int
sbin_tool_trusted(const char *path)
{
	struct stat st;

	return lstat(path, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_uid == 0 && (st.st_mode & 022) == 0 &&
	    access(path, X_OK) == 0;
}

#define PM_MOVE_CHUNK (8U * 1024U * 1024U)

static uint64_t
hash_words64(const unsigned char *buf, size_t n)
{
	uint64_t h = 1469598103934665603ULL, word;
	size_t i;

	for (i = 0; i + sizeof word <= n; i += sizeof word) {
		memcpy(&word, buf + i, sizeof word);
		h ^= word;
		h *= 1099511628211ULL;
	}
	for (; i < n; i++) {
		h ^= buf[i];
		h *= 1099511628211ULL;
	}
	return h;
}

int
pm_image_move_range_fd(int fd, uint64_t src_off, uint64_t dst_off,
    uint64_t len, PmMoveProgress progress, void *progress_ctx,
    char *err, size_t errlen)
{
	unsigned char *buf;
	uint64_t *hashes, nchunks, k, done = 0;
	int backward, rc = -1;

	if (fd < 0 || len == 0 || len % 512 != 0 || src_off % 512 != 0 ||
	    dst_off % 512 != 0) {
		snprintf(err, errlen, "MOVE: niewyrównany zakres kopiowania");
		return -1;
	}
	if (src_off == dst_off)
		return 0;
	backward = dst_off > src_off && dst_off - src_off < len;
	nchunks = 1 + (len - 1) / PM_MOVE_CHUNK;
	buf = malloc(PM_MOVE_CHUNK);
	/* Per-block hashes allow a sequential reread even after a backward move. */
	hashes = calloc(nchunks, sizeof *hashes);
	if (buf == NULL || hashes == NULL) {
		snprintf(err, errlen, "MOVE: brak pamięci na bufor");
		goto out;
	}
	if (progress != NULL)
		progress(PM_MOVE_COPY, 0, len, progress_ctx);
	for (k = 0; k < nchunks; k++) {
		uint64_t idx = backward ? nchunks - 1 - k : k;
		uint64_t off = idx * PM_MOVE_CHUNK;
		size_t n = len - off > PM_MOVE_CHUNK ? PM_MOVE_CHUNK :
		    (size_t)(len - off);

		if (pread_full(fd, buf, n, src_off + off) != 0 ||
		    pwrite_full(fd, buf, n, dst_off + off) != 0) {
			snprintf(err, errlen,
			    "MOVE: błąd kopiowania bloku %llu: %s",
			    (unsigned long long)idx, strerror(errno));
			goto out;
		}
		hashes[idx] = hash_words64(buf, n);
		done += n;
		if (progress != NULL)
			progress(PM_MOVE_COPY, done, len, progress_ctx);
	}
	if (progress != NULL)
		progress(PM_MOVE_SYNC, len, len, progress_ctx);
	if (fsync(fd) != 0) {
		snprintf(err, errlen, "MOVE: fsync: %s", strerror(errno));
		goto out;
	}
	if (progress != NULL)
		progress(PM_MOVE_VERIFY, 0, len, progress_ctx);
	for (k = 0; k < nchunks; k++) {
		uint64_t off = k * PM_MOVE_CHUNK;
		size_t n = len - off > PM_MOVE_CHUNK ? PM_MOVE_CHUNK :
		    (size_t)(len - off);

		if (pread_full(fd, buf, n, dst_off + off) != 0 ||
		    hashes[k] != hash_words64(buf, n)) {
			snprintf(err, errlen,
			    "MOVE: błąd weryfikacji bloku %llu",
			    (unsigned long long)k);
			goto out;
		}
		if (progress != NULL)
			progress(PM_MOVE_VERIFY, off + n, len, progress_ctx);
	}
	rc = 0;
out:
	free(hashes);
	free(buf);
	return rc;
}

static int
patch_hidden_sector(int fd, uint64_t sec_lba, uint32_t hidden, int need_ntfs,
    int need_fat)
{
	unsigned char s[512];

	if (pread_full(fd, s, sizeof s, sec_lba * 512ULL) != 0)
		return -1;
	if (rd16(s + 510) != MBR_SIGNATURE)
		return 0;
	if (!((need_ntfs && memcmp(s + 3, "NTFS    ", 8) == 0) ||
	    (need_fat && (memcmp(s + 54, "FAT", 3) == 0 ||
	    memcmp(s + 82, "FAT", 3) == 0))))
		return 0;
	wr32(s + 28, hidden);
	return pwrite_full(fd, s, sizeof s, sec_lba * 512ULL);
}

int
pm_image_fix_hidden_fd(int fd, uint64_t part_start_lba, uint64_t hidden,
    uint64_t size_lba, char *err, size_t errlen)
{
	unsigned char s[512];
	uint32_t h;

	if (hidden > 0xffffffffULL)
		return 0;
	h = (uint32_t)hidden;
	if (pread_full(fd, s, sizeof s, part_start_lba * 512ULL) != 0) {
		snprintf(err, errlen,
		    "MOVE: nie można odczytać sektora rozruchowego");
		return -1;
	}
	if (rd16(s + 510) != MBR_SIGNATURE)
		return 0;
	if (memcmp(s + 3, "NTFS    ", 8) == 0) {
		uint64_t total = rd64(s + 40);

		wr32(s + 28, h);
		if (pwrite_full(fd, s, sizeof s, part_start_lba * 512ULL) != 0 ||
		    (total < size_lba && patch_hidden_sector(fd,
		    part_start_lba + total, h, 1, 0) != 0)) {
			snprintf(err, errlen,
			    "MOVE: zapis pola hidden sectors NTFS nie powiódł się");
			return -1;
		}
	} else if (memcmp(s + 54, "FAT", 3) == 0 ||
	    memcmp(s + 82, "FAT", 3) == 0) {
		uint16_t bk = memcmp(s + 82, "FAT32", 5) == 0 ?
		    rd16(s + 50) : 0;

		wr32(s + 28, h);
		if (pwrite_full(fd, s, sizeof s, part_start_lba * 512ULL) != 0 ||
		    (bk > 0 && bk < size_lba && patch_hidden_sector(fd,
		    part_start_lba + bk, h, 0, 1) != 0)) {
			snprintf(err, errlen,
			    "MOVE: zapis pola hidden sectors FAT nie powiódł się");
			return -1;
		}
	}
	return 0;
}

int
pm_ffs_shrink_available(void)
{
	return sbin_tool_trusted("/sbin/dump") &&
	    sbin_tool_trusted("/sbin/restore") &&
	    sbin_tool_trusted("/sbin/newfs") &&
	    sbin_tool_trusted("/sbin/fsck_ffs") &&
	    sbin_tool_trusted("/sbin/mount") &&
	    sbin_tool_trusted("/sbin/umount");
}

int
pm_fat_resize_guarded(const char *path, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	return fat_resize(path, new_bytes, 0, guard, data, err, errlen);
}

static int
fat_resize(const char *path, uint64_t new_bytes, int scratch,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	unsigned char bpb[512], fsinfo[512];
	unsigned char *fatbuf = NULL;
	struct stat st;
	char blockpath[PATH_MAX];
	const char *target = path;
	uint16_t bps, rsvd, root_ent, tot16, fatsz16, fsinfo_sec, bkboot_sec;
	uint8_t spc, nfats;
	uint32_t tot32, fatsz32, fat_secs, root_dir_secs, old_tot, data_secs;
	uint32_t old_clusters, new_tot_sec, new_data_secs, new_clusters;
	uint32_t max_possible_clusters, cl, extra = 0;
	uint64_t fat_bytes, fat_off;
	int is_fat12, is_fat32, fd = -1, rc = -1;

	if (new_bytes > (uint64_t)LLONG_MAX || new_bytes < 1048576ULL ||
	    new_bytes % 512 != 0) {
		snprintf(err, errlen,
		    "RESIZE FAT wymaga rozmiaru >= 1 MiB wyrównanego do "
		    "sektora");
		return -1;
	}
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 ||
	    pread_full(fd, bpb, sizeof bpb, 0) != 0) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen, "Nie można odczytać sektora BPB FAT");
		return -1;
	}
	close(fd);
	fd = -1;
	if (rd16(bpb + 510) != MBR_SIGNATURE ||
	    (memcmp(bpb + 54, "FAT", 3) != 0 &&
	    memcmp(bpb + 82, "FAT", 3) != 0)) {
		snprintf(err, errlen,
		    "Brak poprawnej sygnatury FAT16/FAT32 w BPB");
		return -1;
	}
	if (S_ISCHR(st.st_mode)) {
		if (block_alias(path, &st, bpb, sizeof bpb, 0,
		    "RESIZE FAT: brak zgodnego blokowego urządzenia partycji "
		    "dla %s", blockpath, sizeof blockpath, err, errlen) != 0)
			return -1;
		target = blockpath;
	} else if (!S_ISREG(st.st_mode)) {
		snprintf(err, errlen, "RESIZE FAT: nieobsługiwany typ celu");
		return -1;
	}
	bps = rd16(bpb + 11);
	spc = bpb[13];
	rsvd = rd16(bpb + 14);
	nfats = bpb[16];
	root_ent = rd16(bpb + 17);
	tot16 = rd16(bpb + 19);
	fatsz16 = rd16(bpb + 22);
	tot32 = rd32(bpb + 32);
	fatsz32 = rd32(bpb + 36);
	if ((bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) ||
	    spc == 0 || (spc & (spc - 1)) != 0 || rsvd == 0 ||
	    nfats == 0 || nfats > 4) {
		snprintf(err, errlen, "Nieprawidłowe parametry BPB FAT");
		return -1;
	}
	fat_secs = fatsz16 != 0 ? (uint32_t)fatsz16 : fatsz32;
	old_tot = tot16 != 0 ? (uint32_t)tot16 : tot32;
	root_dir_secs = ((uint32_t)root_ent * 32U + (bps - 1U)) / bps;
	if (new_bytes % bps != 0 ||
	    (uint64_t)nfats * fat_secs + rsvd + root_dir_secs >= old_tot ||
	    fat_secs == 0) {
		snprintf(err, errlen, "Niespójna geometria sektorów FAT");
		return -1;
	}
	data_secs = old_tot -
	    ((uint32_t)rsvd + (uint32_t)nfats * fat_secs + root_dir_secs);
	old_clusters = data_secs / spc;
	is_fat12 = old_clusters < 4085;
	is_fat32 = old_clusters >= 65525 || (fatsz16 == 0 && fatsz32 != 0);
	if (new_bytes / bps > 0xFFFFFFFFULL) {
		snprintf(err, errlen,
		    "Docelowy rozmiar przekracza limit 32-bitowych sektorów FAT");
		return -1;
	}
	new_tot_sec = (uint32_t)(new_bytes / bps);
	if (new_tot_sec <=
	    (uint32_t)rsvd + (uint32_t)nfats * fat_secs + root_dir_secs) {
		snprintf(err, errlen,
		    "Docelowy rozmiar jest zbyt mały na metadane FAT");
		return -1;
	}
	new_data_secs = new_tot_sec -
	    ((uint32_t)rsvd + (uint32_t)nfats * fat_secs + root_dir_secs);
	new_clusters = new_data_secs / spc;
	if (is_fat12) {
		if (new_clusters < old_clusters) {
			snprintf(err, errlen,
			    "Zmniejszanie FAT12 nie jest obsługiwane "
			    "(obsługiwane powiększanie FAT12)");
			return -1;
		}
		if (new_clusters >= 4085) {
			snprintf(err, errlen,
			    "Docelowy rozmiar przekracza limit klastrów FAT12 "
			    "(%u >= 4085)", new_clusters);
			return -1;
		}
		max_possible_clusters =
		    (uint32_t)(((uint64_t)fat_secs * bps * 2U) / 3U);
	} else if (is_fat32) {
		if (new_clusters < 65525) {
			snprintf(err, errlen,
			    "Docelowy rozmiar FAT32 ma zbyt mało klastrów "
			    "(%u < 65525)", new_clusters);
			return -1;
		}
		max_possible_clusters =
		    (uint32_t)(((uint64_t)fat_secs * bps) / 4U);
	} else {
		if (new_clusters < 4085 || new_clusters >= 65525) {
			snprintf(err, errlen,
			    "Docelowy rozmiar FAT16 wykracza poza zakres "
			    "klastrów FAT16 (%u; wymagane 4085..65524)",
			    new_clusters);
			return -1;
		}
		max_possible_clusters =
		    (uint32_t)(((uint64_t)fat_secs * bps) / 2U);
	}
	if (max_possible_clusters <= 2 ||
	    old_clusters > max_possible_clusters - 2) {
		snprintf(err, errlen, "FAT: invalid source capacity");
		return -1;
	}
	/* Only the disposable image copy can safely change the data offset. */
	if (scratch && S_ISREG(st.st_mode) && !is_fat32 && !is_fat12 &&
	    new_clusters > max_possible_clusters - 2) {
		uint32_t entries = bps / 2U;
		uint32_t sectors = (new_clusters + 2 + entries - 1) / entries;

		extra = (sectors - fat_secs) * nfats;
		if (st.st_size != (off_t)new_bytes ||
		    new_tot_sec - old_tot < extra || root_ent == 0) {
			snprintf(err, errlen, "FAT16: invalid image geometry");
			return -1;
		}
		new_clusters = (new_data_secs - extra) / spc;
		max_possible_clusters = sectors * entries;
		wr16(bpb + 22, (uint16_t)sectors);
	}
	if (new_clusters > max_possible_clusters - 2) {
		snprintf(err, errlen,
		    "Tablica alokacji FAT (%u sektorów) mieści maksymalnie %u "
		    "klastrów (żądano %u)", fat_secs,
		    max_possible_clusters > 2 ? max_possible_clusters - 2 : 0,
		    new_clusters);
		return -1;
	}
	if (guard != NULL && guard(data, err, errlen) != 0)
		return -1;
	fat_bytes = (uint64_t)fat_secs * bps;
	if (fat_bytes > 256ULL * 1024 * 1024) {
		snprintf(err, errlen,
		    "Tablica FAT przekracza bezpieczny limit pamięci");
		return -1;
	}
	fatbuf = malloc((size_t)fat_bytes);
	if (fatbuf == NULL) {
		snprintf(err, errlen,
		    "Brak pamięci na weryfikację tablicy FAT");
		return -1;
	}
	fat_off = (uint64_t)rsvd * bps;
	fd = open(target, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || pread_full(fd, fatbuf, (size_t)fat_bytes, fat_off) != 0) {
		snprintf(err, errlen,
		    "Nie można odczytać tablicy alokacji FAT");
		goto out;
	}
	if (extra != 0) {
		size_t bytes = (size_t)rd16(bpb + 22) * bps;
		uint64_t root = fat_off + nfats * fat_bytes;
		unsigned char *expanded = malloc(bytes);
		unsigned int i;

		if (expanded == NULL) {
			snprintf(err, errlen, "FAT16: out of memory");
			goto out;
		}
		for (i = 1; i < nfats; i++) {
			if (pread_full(fd, expanded, (size_t)fat_bytes,
			    fat_off + i * fat_bytes) != 0 ||
			    memcmp(expanded, fatbuf, (size_t)fat_bytes) != 0) {
				free(expanded);
				snprintf(err, errlen,
				    "FAT16: inconsistent copies");
				goto out;
			}
		}
		memcpy(expanded, fatbuf, (old_clusters + 2) * 2U);
		memset(expanded + (old_clusters + 2) * 2U, 0,
		    bytes - (old_clusters + 2) * 2U);
		free(fatbuf);
		fatbuf = expanded;
		if (pm_image_move_range_fd(fd, root,
		    root + (uint64_t)extra * bps,
		    (uint64_t)old_tot * bps - root, NULL, NULL, err,
		    errlen) != 0)
			goto out;
		for (i = 0; i < nfats; i++) {
			if (pwrite_full(fd, fatbuf, bytes,
			    fat_off + i * bytes) != 0) {
				snprintf(err, errlen,
				    "FAT16: cannot write expanded table");
				goto out;
			}
		}
	}
	if (new_clusters < old_clusters) {
		for (cl = new_clusters + 2; cl < old_clusters + 2; cl++) {
			uint32_t val = is_fat32 ?
			    (rd32(fatbuf + (size_t)cl * 4) & 0x0FFFFFFFU) :
			    rd16(fatbuf + (size_t)cl * 2);

			if (val != 0) {
				snprintf(err, errlen,
				    "Nie można zmniejszyć FAT: klaster %u "
				    "powyżej nowej granicy jest zajęty", cl);
				goto out;
			}
		}
	}
	if (!is_fat32 && new_tot_sec <= 65535U) {
		wr16(bpb + 19, (uint16_t)new_tot_sec);
		wr32(bpb + 32, 0);
	} else {
		wr16(bpb + 19, 0);
		wr32(bpb + 32, new_tot_sec);
	}
	if (guard != NULL && guard(data, err, errlen) != 0)
		goto out;
	if (pwrite_full(fd, bpb, sizeof bpb, 0) != 0) {
		snprintf(err, errlen,
		    "Nie można zapisać zaktualizowanego BPB FAT");
		goto out;
	}
	if (is_fat32) {
		fsinfo_sec = rd16(bpb + 48);
		bkboot_sec = rd16(bpb + 50);
		if (bkboot_sec > 0 && bkboot_sec < rsvd)
			(void)pwrite_full(fd, bpb, sizeof bpb,
			    (uint64_t)bkboot_sec * bps);
		if (fsinfo_sec > 0 && fsinfo_sec < rsvd &&
		    pread_full(fd, fsinfo, sizeof fsinfo,
		    (uint64_t)fsinfo_sec * bps) == 0 &&
		    rd32(fsinfo) == 0x41615252U &&
		    rd32(fsinfo + 484) == 0x61417272U) {
			uint32_t free_cl = 0;

			for (cl = 2; cl < new_clusters + 2; cl++) {
				if ((rd32(fatbuf + (size_t)cl * 4) &
				    0x0FFFFFFFU) == 0)
					free_cl++;
			}
			wr32(fsinfo + 488, free_cl);
			wr32(fsinfo + 492, 0xFFFFFFFFU);
			(void)pwrite_full(fd, fsinfo, sizeof fsinfo,
			    (uint64_t)fsinfo_sec * bps);
			if (bkboot_sec > 0 &&
			    (uint32_t)bkboot_sec + fsinfo_sec < rsvd)
				(void)pwrite_full(fd, fsinfo, sizeof fsinfo,
				    (uint64_t)(bkboot_sec + fsinfo_sec) * bps);
		}
	}
	if (fsync(fd) != 0) {
		snprintf(err, errlen, "fsync FAT po RESIZE nie powiódł się");
		goto out;
	}
	close(fd);
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || pread_full(fd, bpb, sizeof bpb, 0) != 0) {
		snprintf(err, errlen, "Brak odczytu BPB FAT po RESIZE");
		goto out;
	}
	old_tot = rd16(bpb + 19) != 0 ?
	    (uint32_t)rd16(bpb + 19) : rd32(bpb + 32);
	if (old_tot != new_tot_sec) {
		snprintf(err, errlen,
		    "Niezależna weryfikacja sektorów FAT po RESIZE nie "
		    "powiodła się");
		goto out;
	}
	rc = 0;
out:
	if (fd >= 0)
		close(fd);
	free(fatbuf);
	return rc;
}

static int
ext_partition_ready_fd(int fd, const PmPartition *part)
{
	unsigned char sb[1024];

	return fd >= 0 && part != NULL &&
	    probe_read(fd, part, 1024, sb, sizeof sb) == 0 &&
	    ext_sb_ready(sb);
}

int
pm_ext_partition_ready(const char *path, const PmPartition *part)
{
	int fd, ok;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return 0;
	ok = ext_partition_ready_fd(fd, part);
	close(fd);
	return ok;
}

int
pm_ext_resize_path(const char *path, uint64_t new_bytes, char *err,
    size_t errlen)
{
	return pm_ext_resize_guarded(path, new_bytes, NULL, NULL, err, errlen);
}

int
pm_swap_grow_guarded(const char *path, uint64_t offset, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	unsigned char page[4096], check[4096];
	uint64_t pages;
	int fd;

	if (path == NULL || new_bytes < 40960ULL ||
	    new_bytes > UINT32_MAX * 4096ULL) {
		snprintf(err, errlen,
		    "GROW linux-swap: nieprawidłowy rozmiar docelowy");
		return -1;
	}
	pages = new_bytes / 4096ULL - 1ULL;
	fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || pread_full(fd, page, sizeof page, offset) != 0) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen,
		    "GROW linux-swap: błąd odczytu nagłówka");
		return -1;
	}
	if (rd32(page + 1024) != 1U ||
	    memcmp(page + sizeof page - 10, "SWAPSPACE2", 10) != 0) {
		close(fd);
		snprintf(err, errlen,
		    "GROW linux-swap: brak poprawnej sygnatury SWAPSPACE2 v1");
		return -1;
	}
	if (guard != NULL && guard(data, err, errlen) != 0) {
		close(fd);
		return -1;
	}
	wr32(page + 1028, (uint32_t)pages);
	if (pwrite_full(fd, page, sizeof page, offset) != 0 || fsync(fd) != 0 ||
	    pread_full(fd, check, sizeof check, offset) != 0 ||
	    rd32(check + 1028) != (uint32_t)pages) {
		close(fd);
		snprintf(err, errlen,
		    "GROW linux-swap: błąd zapisu lub weryfikacji nagłówka");
		return -1;
	}
	close(fd);
	return 0;
}

static uint32_t
exfat_boot_checksum(const unsigned char *sectors, size_t len)
{
	uint32_t sum = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		if (i == 106 || i == 107 || i == 112)
			continue;
		sum = ((sum & 1U) ? 0x80000000U : 0U) + (sum >> 1) +
		    (uint32_t)sectors[i];
	}
	return sum;
}

int
pm_exfat_grow_guarded(const char *path, uint64_t offset, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	unsigned char vbr[512], *boot = NULL, *dir = NULL, *bm = NULL;
	uint32_t bps, spc, cluster_bytes, fat_off, fat_len, heap_off;
	uint32_t old_cl, new_cl, root_cl, bm_cl = 0, csum;
	uint64_t old_vol, new_vol, old_bm_len = 0, new_bm_len, alloc_bm_bytes;
	uint64_t root_off, bm_off;
	size_t i, boot_bytes, found_bm = 0, bm_entry_off = 0;
	int fd = -1, rc = -1;

	fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || pread_full(fd, vbr, sizeof vbr, offset) != 0) {
		snprintf(err, errlen,
		    "GROW exFAT: nie można odczytać sektora rozruchowego");
		goto done;
	}
	if (memcmp(vbr + 3, "EXFAT   ", 8) != 0 ||
	    rd16(vbr + 510) != MBR_SIGNATURE ||
	    vbr[108] < 9 || vbr[108] > 12 || vbr[109] > 25 - vbr[108]) {
		snprintf(err, errlen,
		    "GROW exFAT: brak poprawnego nagłówka exFAT");
		goto done;
	}
	bps = 1U << vbr[108];
	spc = 1U << vbr[109];
	cluster_bytes = bps * spc;
	old_vol = rd64(vbr + 72);
	fat_off = rd32(vbr + 80);
	fat_len = rd32(vbr + 84);
	heap_off = rd32(vbr + 88);
	old_cl = rd32(vbr + 92);
	root_cl = rd32(vbr + 96);
	if (new_bytes % bps != 0 || new_bytes / bps <= old_vol ||
	    heap_off < fat_off + fat_len || root_cl < 2 ||
	    root_cl >= old_cl + 2) {
		snprintf(err, errlen,
		    "GROW exFAT: nieprawidłowa geometria wolumenu");
		goto done;
	}
	new_vol = new_bytes / bps;
	if ((new_vol - heap_off) / spc > 0xFFFFFFF5ULL) {
		snprintf(err, errlen,
		    "GROW exFAT: przekroczony maksymalny limit klastrów");
		goto done;
	}
	new_cl = (uint32_t)((new_vol - heap_off) / spc);
	if (new_cl <= old_cl) {
		snprintf(err, errlen,
		    "GROW exFAT: docelowy rozmiar nie zwiększa liczby klastrów");
		goto done;
	}
	if ((uint64_t)(new_cl + 2ULL) * 4ULL > (uint64_t)fat_len * bps) {
		snprintf(err, errlen,
		    "GROW exFAT: nowa liczba klastrów (%u) przekracza "
		    "pojemność istniejącej tablicy FAT", new_cl);
		goto done;
	}
	/* Read root directory cluster to locate Allocation Bitmap entry (0x81). */
	dir = malloc(cluster_bytes);
	boot_bytes = (size_t)bps * 12U;
	boot = malloc(boot_bytes);
	if (dir == NULL || boot == NULL) {
		snprintf(err, errlen, "GROW exFAT: brak pamięci");
		goto done;
	}
	root_off = offset + (uint64_t)heap_off * bps +
	    (uint64_t)(root_cl - 2U) * cluster_bytes;
	if (pread_full(fd, dir, cluster_bytes, root_off) != 0 ||
	    pread_full(fd, boot, boot_bytes, offset) != 0) {
		snprintf(err, errlen,
		    "GROW exFAT: błąd odczytu katalogu głównego lub Boot Region");
		goto done;
	}
	for (i = 0; i + 32 <= cluster_bytes; i += 32) {
		if (dir[i] == 0x00)
			break;
		if (dir[i] == 0x81 && (dir[i + 1] & 1U) == 0) {
			bm_cl = rd32(dir + i + 20);
			old_bm_len = rd64(dir + i + 24);
			bm_entry_off = i;
			found_bm = 1;
			break;
		}
	}
	if (!found_bm || bm_cl < 2 || bm_cl >= old_cl + 2 ||
	    old_bm_len < (old_cl + 7ULL) / 8ULL) {
		snprintf(err, errlen,
		    "GROW exFAT: nie znaleziono poprawnej Allocation Bitmap");
		goto done;
	}
	new_bm_len = ((uint64_t)new_cl + 7ULL) / 8ULL;
	alloc_bm_bytes =
	    ((old_bm_len + cluster_bytes - 1ULL) / cluster_bytes) *
	    cluster_bytes;
	if (new_bm_len > alloc_bm_bytes ||
	    alloc_bm_bytes > 16ULL * 1024 * 1024) {
		snprintf(err, errlen,
		    "GROW exFAT: nowa bitmapa alokacji (%llu B) przekracza "
		    "przydzielony obszar (%llu B)",
		    (unsigned long long)new_bm_len,
		    (unsigned long long)alloc_bm_bytes);
		goto done;
	}
	bm = malloc((size_t)alloc_bm_bytes);
	if (bm == NULL) {
		snprintf(err, errlen, "GROW exFAT: brak pamięci na bitmapę");
		goto done;
	}
	bm_off = offset + (uint64_t)heap_off * bps +
	    (uint64_t)(bm_cl - 2U) * cluster_bytes;
	if (pread_full(fd, bm, (size_t)alloc_bm_bytes, bm_off) != 0) {
		snprintf(err, errlen,
		    "GROW exFAT: błąd odczytu Allocation Bitmap");
		goto done;
	}
	if (guard != NULL && guard(data, err, errlen) != 0)
		goto done;
	/* Clear newly added cluster bits (mark new clusters as free). */
	if ((old_cl % 8U) != 0)
		bm[old_cl / 8U] &= (unsigned char)((1U << (old_cl % 8U)) - 1U);
	if (new_bm_len > (old_cl + 7ULL) / 8ULL)
		memset(bm + (old_cl + 7ULL) / 8ULL, 0,
		    (size_t)(new_bm_len - (old_cl + 7ULL) / 8ULL));
	wr64(dir + bm_entry_off + 24, new_bm_len);
	wr64(boot + 72, new_vol);
	wr32(boot + 92, new_cl);
	csum = exfat_boot_checksum(boot, (size_t)bps * 11U);
	for (i = 0; i < bps; i += 4)
		wr32(boot + (size_t)bps * 11U + i, csum);
	if (pwrite_full(fd, bm, (size_t)alloc_bm_bytes, bm_off) != 0 ||
	    pwrite_full(fd, dir, cluster_bytes, root_off) != 0 ||
	    pwrite_full(fd, boot, boot_bytes, offset) != 0 ||
	    pwrite_full(fd, boot, boot_bytes, offset + boot_bytes) != 0 ||
	    fsync(fd) != 0) {
		snprintf(err, errlen,
		    "GROW exFAT: błąd zapisu metadanych: %s", strerror(errno));
		goto done;
	}
	rc = 0;
done:
	free(bm);
	free(dir);
	free(boot);
	if (fd >= 0)
		close(fd);
	return rc;
}

int
pm_external_grow_check(const char *path, const char *fs, uint64_t new_bytes,
    int image_backend, char *err, size_t errlen)
{
	const char *tool = pm_grow_tool_path(fs, image_backend);
	char sizebuf[32];
	char *argv[8];
	int n = 0;

	if (fs == NULL ||
	    (strcasecmp(fs, "ufs1") != 0 && strcasecmp(fs, "ufs2") != 0))
		return 0;
	if (tool == NULL || (!image_backend && !resize_tool_trusted(tool))) {
		snprintf(err, errlen, "GROW %s: brak zaufanego narzędzia", fs);
		return -1;
	}
	snprintf(sizebuf, sizeof sizebuf, "%llu",
	    (unsigned long long)(new_bytes / 512ULL));
	argv[n++] = (char *)tool;
	argv[n++] = "-N";
	argv[n++] = "-s";
	argv[n++] = sizebuf;
	argv[n++] = (char *)path;
	argv[n] = NULL;
	return run_tool(argv, err, errlen);
}

int
pm_external_grow_guarded(const char *path, const char *fs, uint64_t new_bytes,
    uint32_t ss, int image_backend, int (*guard)(void *, char *, size_t),
    void *data, char *err, size_t errlen)
{
	const char *tool = pm_grow_tool_path(fs, image_backend);
	char blockpath[PATH_MAX], sizebuf[32];
	const char *target = path;
	char *argv[8];
	struct stat st;
	int n = 0;

	if (tool == NULL || (!image_backend && !resize_tool_trusted(tool))) {
		snprintf(err, errlen, "GROW %s: brak zaufanego narzędzia",
		    fs ? fs : "?");
		return -1;
	}
	if (ss == 0)
		ss = 512;
	if (stat(path, &st) != 0) {
		snprintf(err, errlen, "GROW %s: brak dostępu do %s", fs, path);
		return -1;
	}
	if (S_ISCHR(st.st_mode) && strcasecmp(fs, "f2fs") == 0) {
		unsigned char sig[4] = { 0x10, 0x20, 0xf5, 0xf2 };

		if (block_alias(path, &st, sig, sizeof sig, 1024,
		    "GROW f2fs: brak zgodnego urządzenia blokowego dla %s",
		    blockpath, sizeof blockpath, err, errlen) != 0)
			return -1;
		target = blockpath;
	}
	if (guard != NULL && guard(data, err, errlen) != 0)
		return -1;
	argv[n++] = (char *)tool;
	if (strcasecmp(fs, "f2fs") == 0) {
		snprintf(sizebuf, sizeof sizebuf, "%llu",
		    (unsigned long long)(new_bytes / ss));
		argv[n++] = "-t";
		argv[n++] = sizebuf;
	} else if (strcasecmp(fs, "ufs1") == 0 || strcasecmp(fs, "ufs2") == 0) {
		snprintf(sizebuf, sizeof sizebuf, "%llu",
		    (unsigned long long)(new_bytes / 512ULL));
		argv[n++] = "-y";
		argv[n++] = "-s";
		argv[n++] = sizebuf;
	} else if (strcasecmp(fs, "ffsv1") == 0 ||
	    strcasecmp(fs, "ffsv2") == 0) {
		snprintf(sizebuf, sizeof sizebuf, "%llu",
		    (unsigned long long)(new_bytes / ss));
		argv[n++] = "-y";
		argv[n++] = "-s";
		argv[n++] = sizebuf;
	} else {
		snprintf(err, errlen, "GROW %s: nieobsługiwany typ", fs);
		return -1;
	}
	argv[n++] = (char *)target;
	argv[n] = NULL;
	return run_tool(argv, err, errlen);
}

int
pm_ffsv1_shrink_guarded(const char *path, uint64_t old_bytes,
    uint64_t new_bytes, uint32_t ss, int image_backend,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	const char *tool = pm_shrink_tool_path("ffsv1", image_backend);
	PmFfsv1Info before, after;
	char sizebuf[32], tool_err[512];
	char *argv[8];
	uint64_t new_frags, new_ncg, last_frags, css_frags;
	uint64_t target_dsize, target_inodes;
	struct stat st;
	int fd, n;

	if (tool == NULL || (!image_backend && !resize_tool_trusted(tool))) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: brak zaufanego narzędzia resize_netbsd");
		return -1;
	}
	if (ss == 0)
		ss = 512;
	if (new_bytes < (8ULL << 20) || new_bytes % 4096 != 0 ||
	    new_bytes % ss != 0 || new_bytes >= old_bytes) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: nieprawidłowy docelowy rozmiar (%llu B)",
		    (unsigned long long)new_bytes);
		return -1;
	}
	if (stat(path, &st) != 0) {
		snprintf(err, errlen, "SHRINK ffsv1: brak dostępu do %s", path);
		return -1;
	}
	if (guard != NULL && guard(data, err, errlen) != 0)
		return -1;

	/* Stage 1: integrity and available space check before any writes. */
	pm_format_progress(PM_SHRINK_CHECK, 10);
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		snprintf(err, errlen, "SHRINK ffsv1: open %s: %s", path,
		    strerror(errno));
		return -1;
	}
	if (pm_ffsv1_check_fd(fd, old_bytes, ss, &before, err, errlen) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	if (new_bytes >= before.fs_bytes) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: cel (%llu B) nie zmniejsza systemu plików "
		    "(%llu B)", (unsigned long long)new_bytes,
		    (unsigned long long)before.fs_bytes);
		return -1;
	}
	new_frags = new_bytes / before.fsize;
	new_ncg = (new_frags + before.fpg - 1) / before.fpg;
	last_frags = new_frags - (new_ncg - 1) * before.fpg;
	if (last_frags < before.dblkno) {
		new_ncg--;
		new_frags = new_ncg * before.fpg;
	}
	if (new_ncg < 1 || new_frags <= before.dblkno) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: cel (%llu B) zbyt mały (brak pełnej grupy "
		    "cylindrów)", (unsigned long long)new_bytes);
		return -1;
	}
	css_frags = (new_ncg * 16ULL + before.fsize - 1) / before.fsize;
	if (new_frags <= new_ncg * (uint64_t)before.dblkno + css_frags) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: cel (%llu B) nie mieści metadanych systemu "
		    "plików", (unsigned long long)new_bytes);
		return -1;
	}
	target_dsize = new_frags - new_ncg * (uint64_t)before.dblkno -
	    css_frags;
	if (before.used_frags >= target_dsize) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: brak miejsca na dane po zmniejszeniu "
		    "(zajęte %llu B, pojemność celu %llu B)",
		    (unsigned long long)(before.used_frags * before.fsize),
		    (unsigned long long)(target_dsize * before.fsize));
		return -1;
	}
	target_inodes = new_ncg * (uint64_t)before.ipg;
	if (before.used_inodes >= target_inodes) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: brak wolnych i-węzłów po zmniejszeniu "
		    "(użyte %llu, docelowo %llu)",
		    (unsigned long long)before.used_inodes,
		    (unsigned long long)target_inodes);
		return -1;
	}
	snprintf(sizebuf, sizeof sizebuf, "%llu",
	    (unsigned long long)(new_bytes / ss));
	n = 0;
	argv[n++] = (char *)tool;
	argv[n++] = "-c";
	argv[n++] = "-y";
	argv[n++] = "-s";
	argv[n++] = sizebuf;
	argv[n++] = (char *)path;
	argv[n] = NULL;
	if (run_tool(argv, tool_err, sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: kontrola wstępna nie powiodła się: %s",
		    tool_err);
		return -1;
	}

	/* Stage 2: relocate data/inodes and shrink filesystem. */
	if (guard != NULL && guard(data, err, errlen) != 0)
		return -1;
	pm_format_progress(PM_SHRINK_RELOC, 35);
	n = 0;
	argv[n++] = (char *)tool;
	argv[n++] = "-y";
	argv[n++] = "-s";
	argv[n++] = sizebuf;
	argv[n++] = (char *)path;
	argv[n] = NULL;
	if (run_tool(argv, tool_err, sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: relokacja/zmniejszanie FS nie powiodło się: %s",
		    tool_err);
		return -1;
	}

	/* Stage 3: verify post-shrink integrity and resulting size. */
	pm_format_progress(PM_SHRINK_VERIFY, 75);
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: ponowne otwarcie po zmniejszeniu: %s",
		    strerror(errno));
		return -1;
	}
	if (pm_ffsv1_check_fd(fd, new_bytes, ss, &after, tool_err,
	    sizeof tool_err) != 0) {
		close(fd);
		snprintf(err, errlen,
		    "SHRINK ffsv1: weryfikacja integralności po zmniejszeniu "
		    "nie powiodła się: %s", tool_err);
		return -1;
	}
	close(fd);
	if (after.fs_bytes == 0 || after.fs_bytes > new_bytes ||
	    after.fs_bytes >= before.fs_bytes) {
		snprintf(err, errlen,
		    "SHRINK ffsv1: nieprawidłowy rozmiar FS po zmniejszeniu "
		    "(%llu B, cel %llu B)",
		    (unsigned long long)after.fs_bytes,
		    (unsigned long long)new_bytes);
		return -1;
	}
	return 0;
}

static int
run_bsd_fsck(const char *fsck_tool, const char *fs, const char *path,
    uint64_t offset, char *err, size_t errlen)
{
	char ofsbuf[32];
	char *argv[9];
	int n = 0;

	argv[n++] = (char *)fsck_tool;
	if (strcasecmp(fs, "ffsv1") == 0 || strcasecmp(fs, "ffsv2") == 0)
		argv[n++] = "-F";
	argv[n++] = "-f";
	argv[n++] = "-n";
	if (offset != 0) {
		snprintf(ofsbuf, sizeof ofsbuf, "%llu",
		    (unsigned long long)offset);
		argv[n++] = "-O";
		argv[n++] = ofsbuf;
	}
	argv[n++] = (char *)path;
	argv[n] = NULL;
	return run_tool(argv, err, errlen);
}

static void
bsd_shrink_write_error(int image_backend, const char *var, const char *stage_dev,
    const char *stage_img, const char *tool_err, const char *tmp_img,
    int *keep_recovery, char *recovery_out, size_t recovery_len,
    char *err, size_t errlen)
{
	if (!image_backend) {
		*keep_recovery = 1;
		if (recovery_out != NULL && recovery_len > 0)
			strlcpy(recovery_out, tmp_img, recovery_len);
		snprintf(err, errlen,
		    "SHRINK %s: %s (%s); zweryfikowany obraz zachowano do "
		    "odzyskania w %s", var, stage_dev, tool_err, tmp_img);
	} else {
		snprintf(err, errlen, "SHRINK %s: %s: %s", var, stage_img,
		    tool_err);
	}
}

int
pm_bsd_migrate_shrink_guarded(const char *src_path, uint64_t part_ofs,
    uint64_t old_bytes, uint64_t new_bytes, const char *fs, uint32_t ss,
    int image_backend, const char *dst_path, uint64_t dst_ofs,
    const char *work_dir, char *recovery_out, size_t recovery_len,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen)
{
	const char *newfs_tool, *fsck_tool, *mig_tool, *var, *ver, *wdir, *uptr;
	char ofsbuf[32], oldbuf[32], newbuf[32], ssbuf[16];
	char outbuf[512], tool_err[512], dir[PATH_MAX], tmp_img[PATH_MAX];
	char *argv[10];
	struct statfs sfs;
	uint64_t used_bytes = 0, avail_bytes = 0, need_work;
	int fd, n, rc = -1, keep_recovery = 0;

	if (recovery_out != NULL && recovery_len > 0)
		recovery_out[0] = '\0';
	if (fs == NULL || !pm_fs_can_shrink_offline(fs, image_backend)) {
		snprintf(err, errlen,
		    "SHRINK %s: brak zaufanych narzędzi migracji offline",
		    fs ? fs : "?");
		return -1;
	}
	if (strcasecmp(fs, "ffsv2") == 0) {
		var = "ffsv2";
		ver = "2";
	} else if (strcasecmp(fs, "ufs1") == 0) {
		var = "ufs1";
		ver = "1";
	} else if (strcasecmp(fs, "ufs2") == 0) {
		var = "ufs2";
		ver = "2";
	} else {
		snprintf(err, errlen,
		    "SHRINK %s: nieobsługiwany wariant BSD", fs);
		return -1;
	}
	newfs_tool = pm_fs_tool_path(fs, image_backend);
	fsck_tool = pm_fsck_tool_path(fs, image_backend);
	mig_tool = pm_migrate_tool_path(image_backend);
	if (newfs_tool == NULL || fsck_tool == NULL || mig_tool == NULL ||
	    (!image_backend && (!resize_tool_trusted(newfs_tool) ||
	    !resize_tool_trusted(fsck_tool) ||
	    !resize_tool_trusted(mig_tool)))) {
		snprintf(err, errlen,
		    "SHRINK %s: brak zaufanych narzędzi "
		    "newfs/fsck/migrate_bsd_ufs", var);
		return -1;
	}
	if (ss == 0)
		ss = 512;
	if (new_bytes < (8ULL << 20) || new_bytes % 4096 != 0 ||
	    new_bytes % ss != 0 || new_bytes >= old_bytes) {
		snprintf(err, errlen,
		    "SHRINK %s: nieprawidłowy docelowy rozmiar (%llu B)",
		    var, (unsigned long long)new_bytes);
		return -1;
	}
	if (guard != NULL && guard(data, err, errlen) != 0)
		return -1;

	/* Stage 1: independent source fsck, metadata/feature check & workspace space check. */
	pm_format_progress(PM_SHRINK_CHECK, 10);
	if (run_bsd_fsck(fsck_tool, var, src_path, part_ofs, tool_err,
	    sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK %s: źródłowy system plików nie przeszedł kontroli "
		    "fsck: %s", var, tool_err);
		return -1;
	}
	snprintf(ofsbuf, sizeof ofsbuf, "%llu", (unsigned long long)part_ofs);
	snprintf(oldbuf, sizeof oldbuf, "%llu", (unsigned long long)old_bytes);
	snprintf(newbuf, sizeof newbuf, "%llu", (unsigned long long)new_bytes);
	snprintf(ssbuf, sizeof ssbuf, "%u", ss);

	n = 0;
	argv[n++] = (char *)mig_tool;
	argv[n++] = "--check";
	argv[n++] = (char *)var;
	argv[n++] = (char *)src_path;
	argv[n++] = ofsbuf;
	argv[n++] = oldbuf;
	argv[n++] = newbuf;
	argv[n] = NULL;
	outbuf[0] = '\0';
	if (run_tool_ex(argv, outbuf, sizeof outbuf, tool_err,
	    sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK %s: kontrola źródłowego FS nie powiodła się: %s",
		    var, tool_err);
		return -1;
	}
	uptr = strstr(outbuf, "used_bytes=");
	if (uptr != NULL)
		used_bytes = strtoull(uptr + 11, NULL, 10);

	wdir = (work_dir != NULL && work_dir[0] != '\0') ?
	    work_dir : getenv("TMPDIR");
	if (wdir == NULL || wdir[0] == '\0')
		wdir = "/tmp";
	if (statfs(wdir, &sfs) != 0) {
		snprintf(err, errlen,
		    "SHRINK %s: nie można sprawdzić wolnego miejsca w %s: %s",
		    var, wdir, strerror(errno));
		return -1;
	}
	avail_bytes = sfs.f_bavail > 0 ?
	    (uint64_t)sfs.f_bavail * (uint64_t)sfs.f_bsize : 0;
	need_work = used_bytes + (used_bytes / 4) +
	    (strcasecmp(var, "ufs1") == 0 ?
	    (new_bytes / 128) : (new_bytes / 1024)) + (32ULL << 20);
	if (avail_bytes < need_work) {
		snprintf(err, errlen,
		    "SHRINK %s: za mało wolnego miejsca roboczego w %s "
		    "(%llu B dostępne, wymagane >= %llu B)",
		    var, wdir, (unsigned long long)avail_bytes,
		    (unsigned long long)need_work);
		return -1;
	}
	if (snprintf(dir, sizeof dir, "%s/openparted-bsdshrink-XXXXXX", wdir) >=
	    (int)sizeof dir || mkdtemp(dir) == NULL) {
		snprintf(err, errlen,
		    "SHRINK %s: nie można utworzyć katalogu roboczego w %s: %s",
		    var, wdir, strerror(errno));
		return -1;
	}
	if (snprintf(tmp_img, sizeof tmp_img, "%s/target.img", dir) >=
	    (int)sizeof tmp_img) {
		rmdir(dir);
		snprintf(err, errlen, "SHRINK %s: ścieżka robocza zbyt długa",
		    var);
		return -1;
	}
	fd = open(tmp_img, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	    0600);
	if (fd < 0) {
		rmdir(dir);
		snprintf(err, errlen,
		    "SHRINK %s: nie można utworzyć pliku roboczego: %s",
		    var, strerror(errno));
		return -1;
	}
	close(fd);

	/* Stage 2: create smaller target FS (O(1) sparse) and migrate data + metadata. */
	pm_format_progress(PM_SHRINK_RELOC, 28);
	n = 0;
	argv[n++] = (char *)newfs_tool;
	argv[n++] = (char *)ver;
	argv[n++] = ssbuf;
	argv[n++] = tmp_img;
	argv[n++] = newbuf;
	argv[n] = NULL;
	if (run_tool(argv, tool_err, sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK %s: tworzenie mniejszego FS nie powiodło się: %s",
		    var, tool_err);
		goto done;
	}

	pm_format_progress(PM_SHRINK_RELOC, 42);
	n = 0;
	argv[n++] = (char *)mig_tool;
	argv[n++] = "--migrate";
	argv[n++] = (char *)var;
	argv[n++] = (char *)src_path;
	argv[n++] = ofsbuf;
	argv[n++] = oldbuf;
	argv[n++] = tmp_img;
	argv[n] = NULL;
	if (run_tool(argv, tool_err, sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK %s: migracja danych nie powiodła się: %s",
		    var, tool_err);
		goto done;
	}

	/* Stage 3: independent fsck + full SHA-256/metadata/ACL verification BEFORE any write. */
	pm_format_progress(PM_SHRINK_VERIFY, 60);
	if (run_bsd_fsck(fsck_tool, var, tmp_img, 0, tool_err,
	    sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK %s: weryfikacja fsck obrazu docelowego nie "
		    "powiodła się: %s", var, tool_err);
		goto done;
	}

	pm_format_progress(PM_SHRINK_VERIFY, 68);
	n = 0;
	argv[n++] = (char *)mig_tool;
	argv[n++] = "--verify";
	argv[n++] = (char *)var;
	argv[n++] = (char *)src_path;
	argv[n++] = ofsbuf;
	argv[n++] = oldbuf;
	argv[n++] = tmp_img;
	argv[n] = NULL;
	if (run_tool(argv, tool_err, sizeof tool_err) != 0) {
		snprintf(err, errlen,
		    "SHRINK %s: weryfikacja SHA-256 i metadanych nie powiodła "
		    "się: %s", var, tool_err);
		goto done;
	}

	/* Stage 4: write verified target FS to destination (skipping empty CG tails). */
	if (guard != NULL && guard(data, err, errlen) != 0)
		goto done;
	pm_format_progress(PM_SHRINK_WRITE, 74);
	if (copy_temp_to_image_stage(tmp_img, dst_path, dst_ofs, new_bytes, 0,
	    !image_backend, var, ss, PM_SHRINK_WRITE, tool_err,
	    sizeof tool_err) != 0) {
		bsd_shrink_write_error(image_backend, var,
		    "zapis zweryfikowanego FS nie powiódł się",
		    "zapis zweryfikowanego FS do kopii roboczej nie powiódł się",
		    tool_err, tmp_img, &keep_recovery, recovery_out,
		    recovery_len, err, errlen);
		goto done;
	}

	/* Post-write independent fsck on destination before shrinking partition boundaries. */
	if (run_bsd_fsck(fsck_tool, var, dst_path, dst_ofs, tool_err,
	    sizeof tool_err) != 0) {
		bsd_shrink_write_error(image_backend, var,
		    "kontrola fsck po zapisie nie powiodła się",
		    "kontrola fsck po zapisie do kopii nie powiodła się",
		    tool_err, tmp_img, &keep_recovery, recovery_out,
		    recovery_len, err, errlen);
		goto done;
	}

	rc = 0;
done:
	if (!keep_recovery) {
		unlink(tmp_img);
		rmdir(dir);
	}
	return rc;
}
