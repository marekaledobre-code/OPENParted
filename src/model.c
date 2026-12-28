/*
 * model.c - implementacja modelu danych i parserów.
 *
 * Zasady: żadnych zależności od GTK, żadnych operacji zapisu, parsery nigdy
 * nie zakładają poprawności danych wejściowych.
 */
#include "pm_model.h"
#include "pm_types.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* pomocnicze                                                         */
/* ------------------------------------------------------------------ */

static void
copy_str(char *dst, size_t dstlen, const char *src)
{
	if (dstlen == 0)
		return;
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	strlcpy(dst, src, dstlen);
}

static char *
dup_str(const char *src)
{
	size_t len;
	char *out;

	if (src == NULL)
		return NULL;
	len = strlen(src) + 1;
	out = malloc(len);
	if (out != NULL)
		memcpy(out, src, len);
	return out;
}

static char *
trim_ws(char *s)
{
	char *end;

	while (*s != '\0' && isspace((unsigned char)*s))
		s++;
	end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

static int
parse_u64(const char **pp, uint64_t *out)
{
	const char *p = *pp;
	char *end;
	unsigned long long val;

	while (*p == ' ' || *p == '\t')
		p++;
	if (!isdigit((unsigned char)*p))
		return 0;
	errno = 0;
	val = strtoull(p, &end, 10);
	if (end == p || errno == ERANGE)
		return 0;
	*out = (uint64_t)val;
	*pp = end;
	return 1;
}

static int
mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
	if (a != 0 && b > UINT64_MAX / a)
		return 0;
	*out = a * b;
	return 1;
}

static int
valid_disk_name(const char *name)
{
	size_t i, len;

	if (name == NULL)
		return 0;
	len = strlen(name);
	if (len < 2 || len >= PM_NAME_LEN)
		return 0;
	if (!isalpha((unsigned char)name[0]))
		return 0;
	for (i = 0; i < len; i++) {
		if (!isalnum((unsigned char)name[i]))
			return 0;
	}
	return 1;
}

static void
classify_disk(PmDisk *disk)
{
	if (strncmp(disk->name, "vnd", 3) == 0) {
		disk->virtual_disk = 1;
		copy_str(disk->bus, sizeof disk->bus, "wirtualny (vnd)");
	} else if (strncmp(disk->name, "cd", 2) == 0 ||
	    strncmp(disk->name, "sr", 2) == 0) {
		copy_str(disk->bus, sizeof disk->bus, "CD/DVD");
	} else if (strncmp(disk->name, "sd", 2) == 0) {
		copy_str(disk->bus, sizeof disk->bus, "SCSI/SATA");
	} else if (strncmp(disk->name, "wd", 2) == 0) {
		copy_str(disk->bus, sizeof disk->bus, "ATA/IDE");
	} else if (strncmp(disk->name, "rd", 2) == 0) {
		copy_str(disk->bus, sizeof disk->bus, "RAM");
	} else {
		copy_str(disk->bus, sizeof disk->bus, "nieznany");
	}
}

/* ------------------------------------------------------------------ */
/* cykl życia                                                         */
/* ------------------------------------------------------------------ */

void
pm_disklist_init(PmDiskList *list)
{
	if (list == NULL)
		return;
	memset(list, 0, sizeof *list);
}

static void
partition_free(PmPartition *part)
{
	size_t i;

	for (i = 0; i < part->child_count; i++)
		partition_free(&part->children[i]);
	free(part->children);
	part->children = NULL;
	part->child_count = 0;
	part->child_cap = 0;
}

void
pm_disklist_clear(PmDiskList *list)
{
	size_t i, j;

	if (list == NULL)
		return;
	for (i = 0; i < list->count; i++) {
		PmDisk *disk = &list->disks[i];
		for (j = 0; j < disk->part_count; j++)
			partition_free(&disk->parts[j]);
		free(disk->parts);
		disk->parts = NULL;
		disk->part_count = 0;
		disk->part_cap = 0;
	}
	memset(list, 0, sizeof *list);
}

PmDisk *
pm_disklist_add(PmDiskList *list)
{
	PmDisk *disk;

	if (list == NULL || list->count >= PM_MAX_DISKS)
		return NULL;
	disk = &list->disks[list->count++];
	memset(disk, 0, sizeof *disk);
	disk->sector_size = 512;
	disk->scheme = PM_SCHEME_UNKNOWN;
	return disk;
}

PmDisk *
pm_disklist_add_named(PmDiskList *list, const char *name)
{
	PmDisk *disk;

	if (list == NULL || name == NULL || !valid_disk_name(name))
		return NULL;
	disk = pm_disklist_find(list, name);
	if (disk != NULL)
		return disk;
	disk = pm_disklist_add(list);
	if (disk == NULL)
		return NULL;
	copy_str(disk->name, sizeof disk->name, name);
	snprintf(disk->dev, sizeof disk->dev, "/dev/%sc", name);
	classify_disk(disk);
	return disk;
}

PmDisk *
pm_disklist_find(PmDiskList *list, const char *name)
{
	size_t i;

	if (list == NULL || name == NULL)
		return NULL;
	for (i = 0; i < list->count; i++) {
		if (strcmp(list->disks[i].name, name) == 0)
			return &list->disks[i];
	}
	return NULL;
}

PmPartition *
pm_disk_add_part(PmDisk *disk, PmKind kind)
{
	PmPartition *grown;
	size_t cap;

	if (disk == NULL)
		return NULL;
	if (disk->part_count == disk->part_cap) {
		cap = disk->part_cap == 0 ? 8 : disk->part_cap * 2;
		grown = reallocarray(disk->parts, cap, sizeof *grown);
		if (grown == NULL)
			return NULL;
		disk->parts = grown;
		disk->part_cap = cap;
	}
	memset(&disk->parts[disk->part_count], 0, sizeof disk->parts[0]);
	disk->parts[disk->part_count].kind = kind;
	disk->parts[disk->part_count].sector_size = disk->sector_size;
	return &disk->parts[disk->part_count++];
}

PmPartition *
pm_part_add_child(PmPartition *parent, PmKind kind)
{
	PmPartition *grown;
	size_t cap;

	if (parent == NULL)
		return NULL;
	if (parent->child_count == parent->child_cap) {
		cap = parent->child_cap == 0 ? 8 : parent->child_cap * 2;
		grown = reallocarray(parent->children, cap, sizeof *grown);
		if (grown == NULL)
			return NULL;
		parent->children = grown;
		parent->child_cap = cap;
	}
	memset(&parent->children[parent->child_count], 0,
	    sizeof parent->children[0]);
	parent->children[parent->child_count].kind = kind;
	parent->children[parent->child_count].sector_size = parent->sector_size;
	return &parent->children[parent->child_count++];
}

size_t
pm_partition_total(const PmDisk *disk)
{
	size_t i, total = 0;

	if (disk == NULL)
		return 0;
	for (i = 0; i < disk->part_count; i++)
		total += 1 + disk->parts[i].child_count;
	return total;
}

/* ------------------------------------------------------------------ */
/* formatowanie                                                       */
/* ------------------------------------------------------------------ */

void
pm_human_size(uint64_t bytes, char *out, size_t outlen)
{
	static const char *units[] = { "B", "kB", "MB", "GB", "TB", "PB", "EB" };
	double value;
	int unit = 0;

	if (out == NULL || outlen == 0)
		return;
	if (bytes == 0) {
		snprintf(out, outlen, "0 B");
		return;
	}
	value = (double)bytes;
	while (value >= 1024.0 && unit < 6) {
		value /= 1024.0;
		unit++;
	}
	if (unit == 0)
		snprintf(out, outlen, "%llu B", (unsigned long long)bytes);
	else if (value < 10.0)
		snprintf(out, outlen, "%.2f %s", value, units[unit]);
	else if (value < 100.0)
		snprintf(out, outlen, "%.1f %s", value, units[unit]);
	else
		snprintf(out, outlen, "%.0f %s", value, units[unit]);
}

const char *
pm_scheme_name(PmScheme scheme)
{
	switch (scheme) {
	case PM_SCHEME_GPT:
		return "GPT";
	case PM_SCHEME_MBR:
		return "MBR";
	case PM_SCHEME_NONE:
		return "brak tablicy";
	case PM_SCHEME_UNKNOWN:
	default:
		return "nieznany";
	}
}

const char *
pm_kind_name(PmKind kind)
{
	switch (kind) {
	case PM_KIND_GPT:
		return "GPT";
	case PM_KIND_MBR:
		return "MBR";
	case PM_KIND_LABEL:
	default:
		return "disklabel";
	}
}

const char *
pm_fs_display(const char *raw_fs)
{
	if (raw_fs == NULL || raw_fs[0] == '\0')
		return "—";
	if (strcasecmp(raw_fs, "4.2BSD") == 0 || strcasecmp(raw_fs, "UFS") == 0 ||
	    strcasecmp(raw_fs, "FFS") == 0)
		return "ffs";
	if (strcasecmp(raw_fs, "unused") == 0)
		return "—";
	if (strcasecmp(raw_fs, "MSDOS") == 0 || strcasecmp(raw_fs, "FAT") == 0 ||
	    strcasecmp(raw_fs, "FAT32") == 0)
		return "FAT";
	if (strcasecmp(raw_fs, "ISO9660") == 0)
		return "cd9660";
	/*
	 * OpenBSD disklabel ma jeden typ FS_EXT2FS dla ext2, ext3 i ext4.
	 * Nie wolno zgadywać "ext2": prawdziwy typ wynika wyłącznie z
	 * superbloku. Do czasu potwierdzenia pokazujemy typ niepewny (W-03).
	 */
	if (strcasecmp(raw_fs, "Ext2FS") == 0 ||
	    strcasecmp(raw_fs, "ext2fs") == 0 ||
	    strcasecmp(raw_fs, "ext?") == 0)
		return "ext?";
	if (strcasecmp(raw_fs, "ext2") == 0 ||
	    strcasecmp(raw_fs, "ext3") == 0 ||
	    strcasecmp(raw_fs, "ext4") == 0)
		return raw_fs;
	if (strcasecmp(raw_fs, "FAT12") == 0 ||
	    strcasecmp(raw_fs, "FAT16") == 0 ||
	    strcasecmp(raw_fs, "FAT32") == 0 ||
	    strcasecmp(raw_fs, "NTFS") == 0)
		return raw_fs;
	return raw_fs;
}

/* Czy typ wymaga potwierdzenia superblokiem (wspólny FS_EXT2FS)? */
int
pm_fs_ext_ambiguous(const char *fs)
{
	if (fs == NULL || fs[0] == '\0')
		return 0;
	return strcasecmp(fs, "ext?") == 0 ||
	    strcasecmp(fs, "ext2fs") == 0 ||
	    strcasecmp(fs, "ext2") == 0 ||
	    strcasecmp(fs, "ext3") == 0 ||
	    strcasecmp(fs, "ext4") == 0;
}

const char *
pm_partition_fs_display(const PmPartition *part)
{
	if (part == NULL)
		return "—";
	if (part->fs[0] == '\0')
		return "—";
	if (strcasecmp(part->fs, "swap") == 0 ||
	    strcasecmp(part->fs, "disklabel") == 0)
		return pm_fs_display(part->fs);
	/*
	 * Dopóki odczyt z nośnika nie potwierdził superbloku/sektora startowego,
	 * GUI musi odróżniać niepotwierdzoną deklarację z tablicy/disklabel od
	 * rzeczywistego systemu plików.
	 */
	if (!part->fs_confirmed) {
		if (pm_fs_ext_ambiguous(part->fs))
			return "ext2/3/4?";
		if (strcasecmp(part->fs, "NTFS") == 0)
			return "NTFS?";
		if (strcasecmp(part->fs, "FAT12") == 0)
			return "FAT12?";
		if (strcasecmp(part->fs, "FAT16") == 0)
			return "FAT16?";
		if (strcasecmp(part->fs, "FAT32") == 0)
			return "FAT32?";
		if (pm_fs_is_fat(part->fs))
			return "FAT?";
		if (strcasecmp(part->fs, "ffs") == 0)
			return "ffs?";
		return "niepotw.";
	}
	return pm_fs_display(part->fs);
}

void
pm_mbr_type_name(unsigned int id, char *out, size_t outlen)
{
	const char *name;

	name = pm_type_name_for_mbr(id);
	if (name != NULL && strncmp(name, "0x", 2) != 0) {
		snprintf(out, outlen, "%s", name);
		return;
	}
	switch (id) {
	case 0x00:
		name = "unused";
		break;
	case 0x05:
	case 0x0F:
		name = "MBR rozszerzona";
		break;
	case 0x85:
		name = "Linux ext";
		break;
	case 0xAB:
		name = "macOS boot";
		break;
	case 0xEE:
		name = "EFI GPT (ochronna)";
		break;
	default:
		name = NULL;
		break;
	}
	if (name != NULL)
		snprintf(out, outlen, "%s", name);
	else
		snprintf(out, outlen, "0x%02X", id);
}

/* ------------------------------------------------------------------ */
/* parser: hw.disknames                                               */
/* ------------------------------------------------------------------ */

int
pm_parse_disknames(const char *text, PmDiskList *list)
{
	char *copy, *save, *token;
	int added = 0;

	if (text == NULL || list == NULL)
		return -1;
	copy = dup_str(text);
	if (copy == NULL)
		return -1;
	save = copy;
	while ((token = strsep(&save, ",")) != NULL) {
		char *name, *duid = NULL, *colon;
		PmDisk *disk;

		name = trim_ws(token);
		if (*name == '\0')
			continue;
		colon = strchr(name, ':');
		if (colon != NULL) {
			*colon = '\0';
			duid = trim_ws(colon + 1);
		}
		name = trim_ws(name);
		if (!valid_disk_name(name))
			continue;
		if (pm_disklist_find(list, name) != NULL)
			continue;
		disk = pm_disklist_add(list);
		if (disk == NULL)
			break;
		copy_str(disk->name, sizeof disk->name, name);
		snprintf(disk->dev, sizeof disk->dev, "/dev/%sc", name);
		if (duid != NULL)
			copy_str(disk->duid, sizeof disk->duid, duid);
		classify_disk(disk);
		added++;
	}
	free(copy);
	return added;
}

/* ------------------------------------------------------------------ */
/* parser: kern.msgbuf / dmesg                                        */
/* ------------------------------------------------------------------ */

/* "sd0 at scsibus1 targ 0 lun 0: <ATA, Apacer AS340 240, H190> ..." */
static int
match_attach_line(const char *line, char *name, size_t namelen,
    const char **model_start)
{
	const char *sp, *lt, *gt;
	size_t len;

	sp = strchr(line, ' ');
	if (sp == NULL || strncmp(sp, " at ", 4) != 0)
		return 0;
	len = (size_t)(sp - line);
	if (len == 0 || len >= namelen)
		return 0;
	memcpy(name, line, len);
	name[len] = '\0';
	if (!valid_disk_name(name))
		return 0;
	lt = strchr(sp, '<');
	if (lt == NULL)
		return 0;
	gt = strchr(lt + 1, '>');
	if (gt == NULL || gt <= lt + 1)
		return 0;
	*model_start = lt + 1;
	return (int)(gt - lt - 1);
}

/* "sd0: 228936MB, 512 bytes/sector, 468862128 sectors, thin" */
static int
match_size_line(const char *line, char *name, size_t namelen, uint64_t *mb,
    uint32_t *sector, uint64_t *sectors)
{
	const char *colon, *p;
	size_t len, i;
	char *end;
	unsigned long long value;
	unsigned int ssize;
	unsigned long long secs;

	colon = strchr(line, ':');
	if (colon == NULL || colon == line)
		return 0;
	len = (size_t)(colon - line);
	if (len == 0 || len >= namelen)
		return 0;
	for (i = 0; i < len; i++) {
		if (!isalnum((unsigned char)line[i]))
			return 0;
	}
	memcpy(name, line, len);
	name[len] = '\0';
	if (!valid_disk_name(name))
		return 0;

	p = colon + 1;
	while (*p == ' ')
		p++;
	if (!isdigit((unsigned char)*p))
		return 0;
	errno = 0;
	value = strtoull(p, &end, 10);
	if (end == p || errno == ERANGE)
		return 0;
	p = end;
	if (strncasecmp(p, "MB", 2) == 0) {
		*mb = (uint64_t)value;
		p += 2;
	} else if (strncasecmp(p, "GB", 2) == 0) {
		if (!mul_u64((uint64_t)value, 1024, mb))
			return 0;
		p += 2;
	} else {
		return 0;
	}
	ssize = 0;
	secs = 0;
	if (sscanf(p, ", %u bytes/sector, %llu sectors", &ssize, &secs) != 2) {
		ssize = 0;
		secs = 0;
	}
	*sector = (ssize >= 128 && ssize <= 65536) ? ssize : 512;
	*sectors = (uint64_t)secs;
	return 1;
}

int
pm_parse_dmesg(const char *text, PmDiskList *list)
{
	char *copy, *save, *line;
	int updates = 0;

	if (text == NULL || list == NULL)
		return -1;
	copy = dup_str(text);
	if (copy == NULL)
		return -1;
	save = copy;
	while ((line = strsep(&save, "\n")) != NULL) {
		char name[PM_NAME_LEN];
		const char *model_start = NULL;
		int model_len;
		PmDisk *disk;
		uint64_t mb = 0, sectors = 0, size;
		uint32_t sector = 0;

		model_len = match_attach_line(line, name, sizeof name,
		    &model_start);
		if (model_len > 0) {
			disk = pm_disklist_find(list, name);
			if (disk == NULL)
				disk = pm_disklist_add_named(list, name);
			if (disk != NULL) {
				char inner[PM_TEXT_LEN];
				char *fields[4] = { NULL };
				char *q, *field;
				int nf = 0;
				size_t chunk = (size_t)model_len;

				if (chunk >= sizeof inner)
					chunk = sizeof inner - 1;
				memcpy(inner, model_start, chunk);
				inner[chunk] = '\0';
				q = inner;
				while (nf < 4 && (field = strsep(&q, ",")) != NULL)
					fields[nf++] = trim_ws(field);
				if (nf >= 2 && fields[1][0] != '\0')
					copy_str(disk->model, sizeof disk->model,
					    fields[1]);
				else if (nf >= 1 && fields[0][0] != '\0')
					copy_str(disk->model, sizeof disk->model,
					    fields[0]);
				updates++;
			}
			continue;
		}
		if (!match_size_line(line, name, sizeof name, &mb, &sector,
		    &sectors))
			continue;
		disk = pm_disklist_find(list, name);
		if (disk == NULL)
			disk = pm_disklist_add_named(list, name);
		if (disk == NULL)
			continue;
		if (sectors != 0 && sector != 0 &&
		    mul_u64(sectors, sector, &size)) {
			disk->size = size;
			disk->size_known = 1;
		} else if (mul_u64(mb, 1024 * 1024, &size)) {
			disk->size = size;
			disk->size_known = 1;
		} else {
			continue;
		}
		disk->sector_size = sector;
		updates++;
	}
	free(copy);
	return updates;
}

/* ------------------------------------------------------------------ */
/* parser: fdisk                                                      */
/* ------------------------------------------------------------------ */

static void
parse_total_sectors(const char *line, uint64_t *out)
{
	const char *sec, *open;

	sec = strstr(line, "Sectors");
	if (sec == NULL)
		return;
	open = sec;
	while (open > line && *open != '[')
		open--;
	if (*open != '[')
		return;
	open++;
	(void)parse_u64(&open, out);
}

/* GPT: "  1: EFI Sys                  [     64:       960 ]" */
static int
parse_gpt_prefix(const char *prefix, char *type, size_t typelen, int *is_mbr,
    unsigned int *mbr_id)
{
	unsigned int a, b, c, d, e, f;
	char idbuf[16];
	size_t i;

	/* MBR: "A6  26108  1  1 - 121600 254 63" */
	if (sscanf(prefix, "%x %u %u %u - %u %u %u", &a, &b, &c, &d, &e, &f,
	    &a) >= 7) {
		*is_mbr = 1;
		*mbr_id = 0;
		i = 0;
		while (i < sizeof idbuf - 1 && prefix[i] != '\0' &&
		    !isspace((unsigned char)prefix[i])) {
			idbuf[i] = prefix[i];
			i++;
		}
		idbuf[i] = '\0';
		*mbr_id = (unsigned int)strtoul(idbuf, NULL, 16);
		return 1;
	}
	/* GPT: typ tekstowy, np. "EFI Sys", "OpenBSD" */
	if (prefix[0] == '\0')
		return 0;
	copy_str(type, typelen, prefix);
	*is_mbr = 0;
	*mbr_id = 0;
	return 1;
}

int
pm_parse_fdisk(const char *text, PmDisk *disk, char *err, size_t errlen)
{
	char *copy, *save, *line, *p, *bracket;
	int seen_gpt = 0, seen_mbr = 0, added = 0, in_ebr = 0;
	uint64_t total_sectors = 0, next_logical_idx = 4;

	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (text == NULL || disk == NULL) {
		if (err != NULL)
			snprintf(err, errlen, "brak danych wejściowych");
		return -1;
	}
	copy = dup_str(text);
	if (copy == NULL)
		return -1;
	save = copy;
	while ((line = strsep(&save, "\n")) != NULL) {
		char prefix[PM_TYPE_LEN + 1];
		char type[PM_TYPE_LEN];
		size_t plen, i;
		int bootable = 0;
		int is_mbr = 0;
		unsigned int mbr_id = 0;
		uint64_t index = 0, start_s = 0, size_s = 0;
		PmPartition *part;

		if (strstr(line, "Usable LBA:") != NULL ||
		    strstr(line, "Primary GPT:") != NULL ||
		    strstr(line, "Secondary GPT:") != NULL)
			seen_gpt = 1;
		if (strstr(line, "Signature: 0xAA55") != NULL ||
		    strstr(line, "geometry:") != NULL)
			seen_mbr = 1;
		{
			const char *offp = strstr(line, "Offset:");
			if (offp != NULL) {
				const char *op = offp + 7;
				uint64_t off_val = 0;
				if (parse_u64(&op, &off_val))
					in_ebr = (off_val != 0);
			}
		}
		parse_total_sectors(line, &total_sectors);

		p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '*') {
			bootable = 1;
			p++;
		}
		if (!isdigit((unsigned char)*p))
			continue;
		if (!parse_u64((const char **)&p, &index))
			continue;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p != ':')
			continue;
		p++;
		bracket = strchr(p, '[');
		if (bracket == NULL)
			continue;
		plen = (size_t)(bracket - p);
		if (plen >= sizeof prefix)
			plen = sizeof prefix - 1;
		for (i = 0; i < plen; i++)
			prefix[i] = p[i];
		prefix[plen] = '\0';
		{
			char *trimmed = trim_ws(prefix);
			memmove(prefix, trimmed, strlen(trimmed) + 1);
		}
		if (!parse_gpt_prefix(prefix, type, sizeof type, &is_mbr,
		    &mbr_id))
			continue;
		p = bracket + 1;
		if (!parse_u64((const char **)&p, &start_s))
			continue;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p != ':')
			continue;
		p++;
		if (!parse_u64((const char **)&p, &size_s))
			continue;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == ']')
			p++;
		if (is_mbr)
			seen_mbr = 1;
		else
			seen_gpt = 1;
		if (size_s == 0)
			continue;
		if (!is_mbr &&
		    (strcasecmp(type, "unused") == 0 ||
		    strcasecmp(type, "Free") == 0 ||
		    strcasecmp(type, "Free space") == 0))
			continue;
		if (is_mbr && mbr_id == 0x00)
			continue;

		if (is_mbr && in_ebr) {
			PmPartition *ext = NULL;
			uint64_t ss = disk->sector_size != 0 ? disk->sector_size : 512;
			uint64_t lstart_b = 0, lsize_b = 0;
			size_t ei;

			/* Wpis 0x05/0x0F/0x85 w EBR to łącze do kolejnego EBR, nie partycja. */
			if (mbr_id == 0x05 || mbr_id == 0x0F || mbr_id == 0x85)
				continue;
			if (!mul_u64(start_s, ss, &lstart_b) ||
			    !mul_u64(size_s, ss, &lsize_b))
				continue;
			for (ei = 0; ei < disk->part_count; ei++) {
				PmPartition *cand = &disk->parts[ei];

				if (!pm_is_mbr_extended(cand) ||
				    !cand->start_known || !cand->size_known)
					continue;
				if (lstart_b >= cand->start &&
				    lsize_b <= UINT64_MAX - lstart_b &&
				    lstart_b + lsize_b <= cand->start + cand->size) {
					ext = cand;
					break;
				}
			}
			if (ext == NULL)
				continue;
			part = pm_part_add_child(ext, PM_KIND_LOGICAL);
			if (part == NULL)
				break;
			part->index = next_logical_idx++;
			part->sector_size = (uint32_t)ss;
			part->bootable = bootable;
			part->mbr_type = mbr_id;
			part->has_label = 0;
			{
				char mapped[PM_TYPE_LEN];
				const char *tail = p;

				while (*tail == ' ' || *tail == '\t')
					tail++;
				tail = trim_ws((char *)tail);
				pm_mbr_type_name(mbr_id, mapped, sizeof mapped);
				if (tail[0] != '\0' && strcasecmp(tail, "unused") != 0)
					copy_str(part->type, sizeof part->type, tail);
				else
					copy_str(part->type, sizeof part->type, mapped);
				snprintf(part->id, sizeof part->id, "MBR %llu",
				    (unsigned long long)part->index);
			}
			part->start = lstart_b;
			part->start_known = 1;
			part->size = lsize_b;
			part->size_known = 1;
			added++;
			continue;
		}

		/* fdisk counts GPT entries from zero; the model and writer from one. */
		if (!is_mbr) {
			if (index >= 4096) {
				free(copy);
				snprintf(err, errlen, "GPT: nieprawidłowy numer wpisu");
				return -1;
			}
			index++;
		}
		part = pm_disk_add_part(disk, is_mbr ? PM_KIND_MBR : PM_KIND_GPT);
		if (part == NULL)
			break;
		part->index = index;
		part->sector_size = disk->sector_size;
		part->bootable = bootable;
		if (is_mbr) {
			part->mbr_type = mbr_id;
			char mapped[PM_TYPE_LEN];
			const char *tail = p;

			while (*tail == ' ' || *tail == '\t')
				tail++;
			tail = trim_ws((char *)tail);
			pm_mbr_type_name(mbr_id, mapped, sizeof mapped);
			if (tail[0] != '\0' && strcasecmp(tail, "unused") != 0)
				copy_str(part->type, sizeof part->type, tail);
			else
				copy_str(part->type, sizeof part->type, mapped);
			snprintf(part->id, sizeof part->id, "MBR %llu",
			    (unsigned long long)index);
			part->has_label = (mbr_id == 0xA6 ||
			    strcasecmp(part->type, "OpenBSD") == 0);
		} else {
			const char *name = type;

			/* fdisk prints short names for known types and GUIDs for others. */
			if (pm_type_guid_valid(type)) {
				const PmPartitionType *pt = pm_type_by_guid(type);

				copy_str(part->type_guid, sizeof part->type_guid, type);
				if (pt)
					name = pt->name;
			} else if (strcasecmp(type, "FreeBSD") != 0) {
				/* Bare FreeBSD denotes a slice, not FreeBSD UFS. */
				if (!strcasecmp(type, "Linux files*"))
					name = "Linux filesystem";
				else if (!strcasecmp(type, "MacOS X HFS+"))
					name = "Apple HFS+";
				(void)pm_type_guid_for(name, NULL, part->type_guid,
				    sizeof part->type_guid);
			}
			copy_str(part->type, sizeof part->type, name);
			snprintf(part->id, sizeof part->id, "GPT %llu",
			    (unsigned long long)index);
			part->has_label = (strcasecmp(name, "OpenBSD") == 0);
		}
		if (!mul_u64(start_s, disk->sector_size, &part->start))
			part->start = 0;
		else
			part->start_known = 1;
		if (!mul_u64(size_s, disk->sector_size, &part->size))
			part->size = 0;
		else
			part->size_known = 1;
		added++;
	}
	free(copy);

	if (seen_gpt)
		disk->scheme = PM_SCHEME_GPT;
	else if (seen_mbr)
		disk->scheme = PM_SCHEME_MBR;
	else
		disk->scheme = PM_SCHEME_UNKNOWN;

	if (total_sectors != 0 && disk->sector_size != 0) {
		uint64_t size;

		if (mul_u64(total_sectors, disk->sector_size, &size)) {
			disk->size = size;
			disk->size_known = 1;
		}
	}
	if (disk->scheme == PM_SCHEME_UNKNOWN && added == 0) {
		if (err != NULL)
			snprintf(err, errlen,
			    "nie rozpoznano tablicy GPT/MBR w wyniku fdisk");
		return -1;
	}
	return added;
}

/* ------------------------------------------------------------------ */
/* parser: disklabel                                                  */
/* ------------------------------------------------------------------ */

#define PM_LABEL_ROWS 24

typedef struct {
	char letter;
	uint64_t size_sectors;
	uint64_t offset_sectors;
	char fstype[PM_TYPE_LEN];
	char mount[PM_TEXT_LEN];
} LabelRow;

int
pm_parse_disklabel(const char *text, PmDisk *disk, char *err, size_t errlen)
{
	char *copy, *save, *line;
	LabelRow rows[PM_LABEL_ROWS];
	size_t nrows = 0;
	uint64_t total_sectors = 0, whole_disk_sectors = 0;
	uint32_t sector_size = 0;
	int added = 0;

	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (text == NULL || disk == NULL) {
		if (err != NULL)
			snprintf(err, errlen, "brak danych wejściowych");
		return -1;
	}
	memset(rows, 0, sizeof rows);
	copy = dup_str(text);
	if (copy == NULL)
		return -1;
	save = copy;
	while ((line = strsep(&save, "\n")) != NULL) {
		char *p = line;
		char letter;

		while (*p == ' ' || *p == '\t')
			p++;
		if (strncmp(p, "bytes/sector:", 13) == 0) {
			const char *q = p + 13;
			uint64_t v;

			while (*q == ' ' || *q == '\t')
				q++;
			if (parse_u64(&q, &v) && v >= 128 && v <= 65536)
				sector_size = (uint32_t)v;
			continue;
		}
		if (strncmp(p, "total sectors:", 14) == 0) {
			const char *q = p + 14;

			while (*q == ' ' || *q == '\t')
				q++;
			(void)parse_u64(&q, &total_sectors);
			continue;
		}
		if (strncmp(p, "duid:", 5) == 0) {
			char *q = trim_ws(p + 5);

			if (*q != '\0' && disk->duid[0] == '\0')
				copy_str(disk->duid, sizeof disk->duid, q);
			continue;
		}
		if (strncmp(p, "label:", 6) == 0) {
			char *q = trim_ws(p + 6);

			if (*q != '\0')
				copy_str(disk->label, sizeof disk->label, q);
			continue;
		}
		if (strncmp(p, "disk:", 5) == 0) {
			char *q = trim_ws(p + 5);

			if (*q != '\0' && disk->model[0] == '\0')
				copy_str(disk->model, sizeof disk->model, q);
			continue;
		}
		/* wiersz partycji: "  a: 2097152 64 4.2BSD 2048 16384 1 # /" */
		if (*p < 'a' || *p > 'p')
			continue;
		if (p[1] != ':')
			continue;
		letter = *p;
		p += 2;
		{
			uint64_t size_s = 0, off_s = 0;
			char fstype[PM_TYPE_LEN] = "";
			size_t i = 0;
			char *hash, *comment = NULL;

			while (*p == ' ' || *p == '\t')
				p++;
			if (!parse_u64((const char **)&p, &size_s))
				continue;
			while (*p == ' ' || *p == '\t')
				p++;
			if (!parse_u64((const char **)&p, &off_s))
				continue;
			while (*p == ' ' || *p == '\t')
				p++;
			while (*p != '\0' && *p != ' ' && *p != '\t' &&
			    i < sizeof fstype - 1)
				fstype[i++] = *p++;
			fstype[i] = '\0';
			hash = strchr(p, '#');
			if (hash != NULL) {
				comment = trim_ws(hash + 1);
				if (comment[0] == '\0')
					comment = NULL;
			}
			if (letter == 'c') {
				whole_disk_sectors = size_s;
				continue;
			}
			if (size_s == 0)
				continue;
			if (nrows >= PM_LABEL_ROWS)
				continue;
			rows[nrows].letter = letter;
			rows[nrows].size_sectors = size_s;
			rows[nrows].offset_sectors = off_s;
			copy_str(rows[nrows].fstype, sizeof rows[nrows].fstype,
			    fstype);
			if (comment != NULL && comment[0] == '/')
				copy_str(rows[nrows].mount,
				    sizeof rows[nrows].mount, comment);
			nrows++;
		}
	}
	free(copy);

	if (sector_size == 0)
		sector_size = disk->sector_size != 0 ? disk->sector_size : 512;
	disk->sector_size = sector_size;
	disk->has_disklabel = 1;
	if (total_sectors == 0)
		total_sectors = whole_disk_sectors;
	if (total_sectors != 0) {
		uint64_t size;

		if (mul_u64(total_sectors, sector_size, &size)) {
			disk->size = size;
			disk->size_known = 1;
		}
	}
	for (size_t r = 0; r < nrows; r++) {
		PmPartition *part;

		part = pm_disk_add_part(disk, PM_KIND_LABEL);
		if (part == NULL)
			break;
		snprintf(part->id, sizeof part->id, "%s%c", disk->name,
		    rows[r].letter);
		copy_str(part->type, sizeof part->type, "Partycja OpenBSD");
		copy_str(part->fs, sizeof part->fs,
		    pm_fs_display(rows[r].fstype));
		/* Sam wpis disklabel nie potwierdza jeszcze systemu plików na nośniku. */
		part->fs_confirmed = 0;
		copy_str(part->mount, sizeof part->mount, rows[r].mount);
		part->index = (rows[r].letter >= 'a' && rows[r].letter <= 'p') ?
		    (uint64_t)(rows[r].letter - 'a') : 255ULL;
		part->sector_size = sector_size;
		if (mul_u64(rows[r].offset_sectors, sector_size, &part->start))
			part->start_known = 1;
		if (mul_u64(rows[r].size_sectors, sector_size, &part->size))
			part->size_known = 1;
		added++;
	}
	if (nrows == 0 && total_sectors == 0) {
		if (err != NULL)
			snprintf(err, errlen, "nie rozpoznano etykiety disklabel");
		return -1;
	}
	return added;
}

/* ------------------------------------------------------------------ */
/* przypisanie partycji disklabel do partycji GPT/MBR                  */
/* ------------------------------------------------------------------ */

static int
contains(const PmPartition *outer, const PmPartition *inner)
{
	uint64_t oend, iend;

	if (outer == inner || !outer->start_known || !outer->size_known ||
	    !inner->start_known || !inner->size_known)
		return 0;
	if (!mul_u64(outer->start, 1, &oend))
		return 0;
	if (outer->size > UINT64_MAX - outer->start)
		return 0;
	oend = outer->start + outer->size;
	if (inner->size > UINT64_MAX - inner->start)
		return 0;
	iend = inner->start + inner->size;
	return inner->start >= outer->start && iend <= oend;
}

int
pm_is_mbr_extended(const PmPartition *part)
{
	if (part == NULL || part->kind != PM_KIND_MBR)
		return 0;
	return part->mbr_type == 0x05 || part->mbr_type == 0x0F ||
	    part->mbr_type == 0x85;
}

int
pm_is_openbsd_container(const PmPartition *part)
{
	if (part == NULL)
		return 0;
	if (part->kind == PM_KIND_MBR) {
		return part->mbr_type == 0xA6 ||
		    strcasecmp(part->type, "OpenBSD") == 0;
	}
	if (part->kind == PM_KIND_GPT) {
		return strcasecmp(part->type_guid,
		    "824CC7A0-36A8-11E3-890A-952519AD3F61") == 0 ||
		    strcasecmp(part->type, "OpenBSD") == 0;
	}
	return 0;
}

int
pm_disk_has_openbsd_label(const PmDisk *disk)
{
	size_t i;

	if (disk == NULL)
		return 0;
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];

		if ((p->kind == PM_KIND_GPT || p->kind == PM_KIND_MBR) &&
		    pm_is_openbsd_container(p))
			return 1;
	}
	return 0;
}

char
pm_label_letter(const PmPartition *part)
{
	size_t len;
	char c;

	if (part == NULL || part->kind != PM_KIND_LABEL)
		return '\0';
	len = strlen(part->id);
	if (len == 1) {
		c = part->id[0];
		if (c >= 'a' && c <= 'p' && c != 'c')
			return c;
	} else if (len >= 3) {
		char dname[PM_NAME_LEN], lbuf[4];

		if (pm_dev_to_disk(part->id, dname, sizeof dname,
		    lbuf, sizeof lbuf) == 0 &&
		    lbuf[0] >= 'a' && lbuf[0] <= 'p' &&
		    lbuf[0] != 'c' && lbuf[1] == '\0')
			return lbuf[0];
	}
	if (part->index < 16 && part->index != 2)
		return (char)('a' + (int)part->index);
	return '\0';
}

char
pm_partition_device_letter(const PmPartition *part)
{
	char c;

	if (part == NULL)
		return '\0';
	if (part->kind == PM_KIND_LABEL)
		return pm_label_letter(part);
	c = part->dev_letter;
	if (c >= 'a' && c <= 'p' && c != 'c')
		return c;
	return '\0';
}

/*
 * Lista mountów w modelu ma postać "a:/, d:/tmp, c:/mnt/iso".
 * Zwracamy 1 i punkt montowania dla podanej litery. Parser jest celowo
 * prosty: litery są pojedyncze, a każdy wpis kończy przecinek.
 */
static int
mount_letter_path(const char *mounts, char letter, char *where, size_t wherelen)
{
	const char *p = mounts;

	if (where != NULL && wherelen > 0)
		where[0] = '\0';
	if (mounts == NULL)
		return 0;
	while (*p != '\0') {
		const char *end, *path;
		size_t len;

		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;
		if (*p == '\0')
			break;
		end = strchr(p, ',');
		if (end == NULL)
			end = p + strlen(p);
		if (p[1] == ':' && p[0] == letter) {
			path = p + 2;
			while (path < end && (*path == ' ' || *path == '\t'))
				path++;
			len = (size_t)(end - path);
			while (len > 0 && (path[len - 1] == ' ' ||
			    path[len - 1] == '\t'))
				len--;
			if (where != NULL && wherelen > 0) {
				if (len >= wherelen)
					len = wherelen - 1;
				memcpy(where, path, len);
				where[len] = '\0';
			}
			return 1;
		}
		p = end;
	}
	return 0;
}

static int
model_has_letter(const PmPartition *parts, size_t count, char letter)
{
	size_t i, j;

	for (i = 0; i < count; i++) {
		if (pm_partition_device_letter(&parts[i]) == letter)
			return 1;
		for (j = 0; j < parts[i].child_count; j++) {
			if (pm_partition_device_letter(&parts[i].children[j]) ==
			    letter)
				return 1;
		}
	}
	return 0;
}

int
pm_disk_has_mounts(const PmDisk *disk)
{
	size_t i, j;

	if (disk == NULL)
		return 0;
	if (disk->mounts[0] != '\0')
		return 1;
	for (i = 0; i < disk->part_count; i++) {
		if (disk->parts[i].mount[0] != '\0' ||
		    disk->parts[i].from_mount)
			return 1;
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (disk->parts[i].children[j].mount[0] != '\0' ||
			    disk->parts[i].children[j].from_mount)
				return 1;
		}
	}
	return 0;
}

int
pm_partition_mounted(const PmDisk *disk, const PmPartition *part,
    char *where, size_t wherelen)
{
	char letter;

	if (where != NULL && wherelen > 0)
		where[0] = '\0';
	if (part == NULL)
		return 0;
	if (part->mount[0] != '\0') {
		if (where != NULL)
			(void)strlcpy(where, part->mount, wherelen);
		return 1;
	}
	if (part->from_mount)
		return 1;
	if (disk == NULL)
		return 0;
	letter = pm_partition_device_letter(part);
	if (letter != '\0')
		return mount_letter_path(disk->mounts, letter, where,
		    wherelen);
	return 0;
}

int
pm_partition_has_mounted_child(const PmDisk *disk, const PmPartition *part,
    char *where, size_t wherelen)
{
	size_t i;

	if (where != NULL && wherelen > 0)
		where[0] = '\0';
	if (disk == NULL || part == NULL)
		return 0;
	for (i = 0; i < part->child_count; i++) {
		if (pm_partition_mounted(disk, &part->children[i], where,
		    wherelen))
			return 1;
	}
	return 0;
}

int
pm_disk_mounts_unresolved(const PmDisk *disk)
{
	const char *p;

	if (disk == NULL || disk->mounts[0] == '\0')
		return 0;
	p = disk->mounts;
	while (*p != '\0') {
		const char *end;

		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;
		if (*p == '\0')
			break;
		end = strchr(p, ',');
		if (end == NULL)
			end = p + strlen(p);
		if (p[1] != ':' || p[0] < 'a' || p[0] > 'p' ||
		    !model_has_letter(disk->parts, disk->part_count, p[0]))
			return 1;
		p = end;
	}
	return 0;
}

int
pm_disk_whole_mounted(const PmDisk *disk)
{
	size_t i, j;

	if (disk == NULL)
		return 0;
	if (mount_letter_path(disk->mounts, 'c', NULL, 0))
		return 1;
	for (i = 0; i < disk->part_count; i++) {
		if ((disk->parts[i].mount[0] != '\0' ||
		    disk->parts[i].from_mount) &&
		    (disk->parts[i].dev_letter == 'c' ||
		    (strlen(disk->parts[i].id) > 0 &&
		    disk->parts[i].id[strlen(disk->parts[i].id) - 1] == 'c')))
			return 1;
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if ((disk->parts[i].children[j].mount[0] != '\0' ||
			    disk->parts[i].children[j].from_mount) &&
			    pm_label_letter(&disk->parts[i].children[j]) == 'c')
				return 1;
		}
	}
	return 0;
}

int
pm_attach_disklabel(PmDisk *disk)
{
	size_t i = 0;
	int attached = 0;

	if (disk == NULL)
		return 0;
	while (i < disk->part_count) {
		PmPartition *inner = &disk->parts[i];
		PmPartition *outer = NULL, *alias_outer = NULL, *child;
		size_t j, candidates = 0;

		if (inner->kind != PM_KIND_LABEL) {
			i++;
			continue;
		}
		for (j = 0; j < disk->part_count; j++) {
			PmPartition *cand = &disk->parts[j];

			if (cand->kind == PM_KIND_LABEL)
				continue;
			if (!contains(cand, inner))
				continue;
			if (pm_is_mbr_extended(cand)) {
				size_t lc;

				for (lc = 0; lc < cand->child_count; lc++) {
					PmPartition *lpart = &cand->children[lc];

					if (lpart->kind != PM_KIND_LOGICAL ||
					    !contains(lpart, inner))
						continue;
					if (alias_outer == NULL ||
					    (lpart->size_known && alias_outer->size_known &&
					    lpart->size < alias_outer->size))
						alias_outer = lpart;
				}
				continue;
			}
			if (!pm_is_openbsd_container(cand)) {
				if (alias_outer == NULL ||
				    (cand->size_known && alias_outer->size_known &&
				    cand->size < alias_outer->size))
					alias_outer = cand;
				continue;
			}
			if (outer == NULL ||
			    (cand->size_known && outer->size_known &&
			    cand->size < outer->size))
				outer = cand;
		}
		if (outer == NULL && !inner->start_known) {
			/*
			 * Awaryjnie tylko dla wpisĂłw bez znanego poĹ‚oĹĽenia
			 * (odtworzonych z mountĂłw): jedyna partycja OpenBSD
			 * na dysku jest ich pojemnikiem.
			 */
			for (j = 0; j < disk->part_count; j++) {
				PmPartition *cand = &disk->parts[j];

				if (cand->kind == PM_KIND_LABEL)
					continue;
				if (!pm_is_openbsd_container(cand))
					continue;
				candidates++;
				outer = cand;
			}
			if (candidates != 1)
				outer = NULL;
		}
		if (outer == NULL) {
			/*
			 * Wpis disklabel leĹĽÄ…cy wewnÄ…trz partycji niebÄ™dÄ…cej
			 * kontenerem OpenBSD (np. sd1i syntetyzowane przez
			 * jÄ…dro dla FAT32) jest wyĹ‚Ä…cznie aliasem systemowym:
			 * nie podpinamy go jako disklabel i nie zapisujemy.
			 */
			if (alias_outer != NULL &&
			    (disk->scheme == PM_SCHEME_MBR ||
			    disk->scheme == PM_SCHEME_GPT)) {
				char alias_letter = pm_label_letter(inner);

				if (alias_letter != '\0')
					alias_outer->dev_letter = alias_letter;
				if (alias_outer->fs[0] == '\0' &&
				    inner->fs[0] != '\0') {
					copy_str(alias_outer->fs,
					    sizeof alias_outer->fs, inner->fs);
					alias_outer->fs_confirmed = 0;
				}
				free(inner->children);
				inner->children = NULL;
				if (i + 1 < disk->part_count) {
					memmove(&disk->parts[i],
					    &disk->parts[i + 1],
					    (disk->part_count - i - 1) *
					    sizeof disk->parts[0]);
				}
				disk->part_count--;
				continue;
			}
			i++;
			continue;
		}
		child = pm_part_add_child(outer, PM_KIND_LABEL);
		if (child == NULL) {
			i++;
			continue;
		}
		*child = *inner;
		inner->children = NULL;
		inner->child_count = 0;
		inner->child_cap = 0;
		outer->has_label = 1;
		if (i + 1 < disk->part_count) {
			memmove(&disk->parts[i], &disk->parts[i + 1],
			    (disk->part_count - i - 1) * sizeof disk->parts[0]);
		}
		disk->part_count--;
		attached++;
		/* nie zwiÄ™kszamy i - na tym miejscu jest kolejny element */
	}
	return attached;
}

/*
 * Po odczycie etykiety binarnej z obrazu wpisy spoza kontenera (aliasy
 * i-p dla FAT32/NTFS) są dziećmi kontenera. Przenosimy je na partycję
 * MBR/GPT, której geometrycznie dotyczą, i zapisujemy jako jej literę
 * urządzenia - tak samo, jak pm_attach_disklabel robi to dla etykiety
 * tekstowej z urządzenia. Dzięki temu model po zapisie i po ponownym
 * odczycie ma identyczną strukturę.
 */
int
pm_adopt_foreign_label_entries(PmDisk *disk)
{
	size_t i, pos;
	int adopted = 0;

	if (disk == NULL)
		return 0;
	for (i = 0; i < disk->part_count; i++) {
		PmPartition *outer = &disk->parts[i];
		uint64_t ostart, oend;

		if (!pm_is_openbsd_container(outer))
			continue;
		if (!outer->start_known || !outer->size_known)
			continue;
		ostart = pm_partition_start_lba(outer);
		oend = ostart + pm_partition_size_lba(outer);
		pos = 0;
		while (pos < outer->child_count) {
			PmPartition *ch = &outer->children[pos];
			PmPartition *host = NULL;
			uint64_t cstart, cend;
			size_t k;

			if (ch->kind != PM_KIND_LABEL || !ch->start_known ||
			    !ch->size_known) {
				pos++;
				continue;
			}
			cstart = pm_partition_start_lba(ch);
			cend = cstart + pm_partition_size_lba(ch);
			if (cstart >= ostart && cend <= oend) {
				pos++;
				continue;
			}
			for (k = 0; k < disk->part_count; k++) {
				PmPartition *cand = &disk->parts[k];
				uint64_t s, e;

				if (cand == outer || !cand->start_known ||
				    !cand->size_known)
					continue;
				if (cand->kind != PM_KIND_MBR &&
				    cand->kind != PM_KIND_GPT)
					continue;
				if (pm_is_openbsd_container(cand))
					continue;
				if (pm_is_mbr_extended(cand)) {
					size_t m;

					for (m = 0; m < cand->child_count; m++) {
						PmPartition *lc = &cand->children[m];
						uint64_t ls, le;

						if (lc->kind != PM_KIND_LOGICAL ||
						    !lc->start_known || !lc->size_known)
							continue;
						ls = pm_partition_start_lba(lc);
						le = ls + pm_partition_size_lba(lc);
						if (cstart >= ls && cend <= le) {
							host = lc;
							break;
						}
					}
					if (host != NULL)
						break;
					continue;
				}
				s = pm_partition_start_lba(cand);
				e = s + pm_partition_size_lba(cand);
				if (cstart >= s && cend <= e) {
					host = cand;
					break;
				}
			}
			if (host == NULL) {
				pos++;
				continue;
			}
			{
				char letter = pm_label_letter(ch);

				if (letter != '\0')
					host->dev_letter = letter;
				if (host->fs[0] == '\0' && ch->fs[0] != '\0')
					copy_str(host->fs, sizeof host->fs,
					    ch->fs);
			}
			free(ch->children);
			ch->children = NULL;
			if (pos + 1 < outer->child_count) {
				memmove(&outer->children[pos],
				    &outer->children[pos + 1],
				    (outer->child_count - pos - 1) *
				    sizeof outer->children[0]);
			}
			outer->child_count--;
			adopted++;
		}
	}
	return adopted;
}

/* ------------------------------------------------------------------ */
/* mounty                                                             */
/* ------------------------------------------------------------------ */

static PmPartition *
find_by_id(PmPartition *parts, size_t count, const char *id)
{
	size_t i;

	for (i = 0; i < count; i++) {
		PmPartition *found;

		if (strcmp(parts[i].id, id) == 0)
			return &parts[i];
		found = find_by_id(parts[i].children, parts[i].child_count, id);
		if (found != NULL)
			return found;
	}
	return NULL;
}

int
pm_same_label_part(const PmPartition *a, const PmPartition *b)
{
	char la, lb;

	if (a == NULL || b == NULL)
		return 0;
	if (a->kind == PM_KIND_LABEL || b->kind == PM_KIND_LABEL) {
		la = pm_label_letter(a);
		lb = pm_label_letter(b);
		return la != '\0' && la == lb;
	}
	return strcmp(a->id, b->id) == 0;
}

int
pm_dev_to_disk(const char *dev, char *disk_name, size_t disk_len,
    char *letter, size_t letter_len)
{
	const char *base;
	char buf[PM_TEXT_LEN];
	size_t len;
	char last;

	if (disk_name != NULL && disk_len > 0)
		disk_name[0] = '\0';
	if (letter != NULL && letter_len > 0)
		letter[0] = '\0';
	if (dev == NULL)
		return -1;
	base = dev;
	if (strncmp(base, "/dev/", 5) == 0)
		base += 5;
	/* urządzenia surowe: rsd0a, rwd0a, rcd0a */
	if (base[0] == 'r' && strlen(base) > 2) {
		const char *rest = base + 1;

		if (strncmp(rest, "sd", 2) == 0 || strncmp(rest, "wd", 2) == 0 ||
		    strncmp(rest, "cd", 2) == 0 || strncmp(rest, "vnd", 3) == 0)
			base = rest;
	}
	copy_str(buf, sizeof buf, base);
	len = strlen(buf);
	if (len == 0)
		return -1;
	last = buf[len - 1];
	if (last >= 'a' && last <= 'p') {
		buf[len - 1] = '\0';
		if (letter != NULL && letter_len > 0) {
			letter[0] = last;
			letter[1] = '\0';
		}
		len--;
	}
	if (len == 0 || !valid_disk_name(buf))
		return -1;
	if (disk_name != NULL && disk_len > 0)
		copy_str(disk_name, disk_len, buf);
	return 0;
}

int
pm_apply_mount(PmDisk *disk, const char *device, const char *fstype,
    const char *mountpoint, uint64_t size)
{
	char disk_name[PM_NAME_LEN], letter[4], id[PM_NAME_LEN];
	PmPartition *part;

	if (disk == NULL || device == NULL)
		return 0;
	if (pm_dev_to_disk(device, disk_name, sizeof disk_name, letter,
	    sizeof letter) != 0)
		return 0;
	if (strcmp(disk_name, disk->name) != 0)
		return 0;
	snprintf(id, sizeof id, "%s%s", disk_name, letter);
	part = find_by_id(disk->parts, disk->part_count, id);
	/* Partycje disklabel w modelu binarnego/tekstowego odczytu mają id
	 * równe samej literze ("a"), a mount podaje "sd0a". */
	if (part == NULL && letter[0] != 'c')
		part = find_by_id(disk->parts, disk->part_count, letter);
	if (part != NULL) {
		if (fstype != NULL && fstype[0] != '\0')
			copy_str(part->fs, sizeof part->fs,
			    pm_fs_display(fstype));
		if (mountpoint != NULL)
			copy_str(part->mount, sizeof part->mount, mountpoint);
		if (!part->size_known && size != 0) {
			part->size = size;
			part->size_known = 1;
		}
		if (letter[0] == 'c' && size != 0 && !disk->size_known) {
			/* partycja 'c' obejmuje cały nośnik */
			disk->size = size;
			disk->size_known = 1;
		}
		return 1;
	}
	part = pm_disk_add_part(disk, PM_KIND_LABEL);
	if (part == NULL)
		return 0;
	copy_str(part->id, sizeof part->id, id);
	if (letter[0] == 'c') {
		copy_str(part->type, sizeof part->type,
		    "Cały nośnik (brak tablicy partycji)");
	} else {
		copy_str(part->type, sizeof part->type,
		    "Partycja OpenBSD (z mountu)");
	}
	part->from_mount = 1;
	part->index = (uint64_t)(unsigned char)letter[0];
	part->sector_size = disk->sector_size;
	if (letter[0] == 'c') {
		/* 'c' to cały nośnik: znamy offset 0 i (z mountu) rozmiar */
		part->start = 0;
		part->start_known = 1;
		if (size != 0) {
			disk->size = size;
			disk->size_known = 1;
		}
	}
	if (fstype != NULL && fstype[0] != '\0')
		copy_str(part->fs, sizeof part->fs, pm_fs_display(fstype));
	if (mountpoint != NULL)
		copy_str(part->mount, sizeof part->mount, mountpoint);
	if (size != 0) {
		part->size = size;
		part->size_known = 1;
	}
	return 1;
}

static int
mount_list_contains(const char *list, const char *item)
{
	const char *p = list;
	size_t ilen;

	if (list == NULL || item == NULL || item[0] == '\0')
		return 0;
	ilen = strlen(item);
	while (*p != '\0') {
		const char *end;
		size_t len;

		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;
		if (*p == '\0')
			break;
		end = strchr(p, ',');
		if (end == NULL)
			end = p + strlen(p);
		len = (size_t)(end - p);
		while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t'))
			len--;
		if (len == ilen && memcmp(p, item, ilen) == 0)
			return 1;
		p = end;
	}
	return 0;
}

static void
mount_list_append(char *dst, size_t dstlen, const char *item)
{
	size_t used;

	if (dst == NULL || dstlen == 0 || item == NULL || item[0] == '\0')
		return;
	if (mount_list_contains(dst, item))
		return;
	used = strlen(dst);
	if (used != 0 && used + 2 < dstlen)
		strlcat(dst, ", ", dstlen);
	strlcat(dst, item, dstlen);
}

static PmPartition *
find_mount_target(PmDisk *disk, char letter)
{
	size_t i, j;

	if (disk == NULL || letter < 'a' || letter > 'p')
		return NULL;
	if (letter == 'c') {
		char whole[PM_NAME_LEN];

		snprintf(whole, sizeof whole, "%sc", disk->name);
		for (i = 0; i < disk->part_count; i++) {
			PmPartition *p = &disk->parts[i];

			if (p->has_label || p->child_count > 0 ||
			    pm_is_openbsd_container(p) ||
			    pm_is_mbr_extended(p))
				continue;
			if (p->dev_letter == 'c' ||
			    strcmp(p->id, whole) == 0 ||
			    strcmp(p->id, "c") == 0)
				return p;
		}
		return NULL;
	}
	/* Najpierw rzeczywiste partycje OpenBSD disklabel (zagnieżdżone i główne). */
	for (i = 0; i < disk->part_count; i++) {
		PmPartition *p = &disk->parts[i];

		if (p->kind == PM_KIND_LABEL &&
		    pm_partition_device_letter(p) == letter)
			return p;
		for (j = 0; j < p->child_count; j++) {
			PmPartition *c = &p->children[j];

			if (c->kind == PM_KIND_LABEL &&
			    pm_partition_device_letter(c) == letter)
				return c;
		}
	}
	/* Następnie partycje GPT/MBR/logiczne z aliasem litery (nigdy kontener). */
	for (i = 0; i < disk->part_count; i++) {
		PmPartition *p = &disk->parts[i];

		if (pm_is_mbr_extended(p)) {
			for (j = 0; j < p->child_count; j++) {
				PmPartition *c = &p->children[j];

				if (c->kind == PM_KIND_LOGICAL &&
				    pm_partition_device_letter(c) == letter)
					return c;
			}
			continue;
		}
		if (p->has_label || p->child_count > 0 ||
		    pm_is_openbsd_container(p))
			continue;
		if (pm_partition_device_letter(p) == letter)
			return p;
	}
	return NULL;
}

void
pm_disk_clear_mounts(PmDisk *disk)
{
	size_t i, j;

	if (disk == NULL)
		return;
	disk->mounts[0] = '\0';
	for (i = 0; i < disk->part_count; i++) {
		disk->parts[i].mount[0] = '\0';
		for (j = 0; j < disk->parts[i].child_count; j++)
			disk->parts[i].children[j].mount[0] = '\0';
	}
}

int
pm_apply_mount_info(PmDisk *disk, const char *device, const char *fstype,
    const char *mountpoint, uint64_t size)
{
	char dname[PM_NAME_LEN], letter[4];
	char entry[PM_TEXT_LEN];

	(void)fstype;
	if (disk == NULL || device == NULL)
		return 0;
	if (pm_dev_to_disk(device, dname, sizeof dname, letter,
	    sizeof letter) != 0 || strcmp(dname, disk->name) != 0)
		return 0;
	if (letter[0] == '\0')
		return 0;
	if (letter[0] == 'c' && size != 0) {
		disk->size = size;
		disk->size_known = 1;
	}
	if (mountpoint != NULL && mountpoint[0] != '\0') {
		PmPartition *target;

		snprintf(entry, sizeof entry, "%s:%s", letter, mountpoint);
		mount_list_append(disk->mounts, sizeof disk->mounts, entry);
		target = find_mount_target(disk, letter[0]);
		if (target != NULL)
			mount_list_append(target->mount, sizeof target->mount,
			    mountpoint);
	}
	return 1;
}

/* ------------------------------------------------------------------ */
/* walidacja                                                          */
/* ------------------------------------------------------------------ */

static int
check_overlap(const PmPartition *parts, size_t count, const char *label,
    char *err, size_t errlen)
{
	size_t i, j;

	for (i = 0; i < count; i++) {
		uint64_t iend;

		if (!parts[i].start_known || !parts[i].size_known)
			continue;
		if (parts[i].size > UINT64_MAX - parts[i].start) {
			if (err != NULL)
				snprintf(err, errlen,
				    "%s %s: przepełnienie zakresu", label,
				    parts[i].id);
			return -1;
		}
		iend = parts[i].start + parts[i].size;
		for (j = i + 1; j < count; j++) {
			uint64_t jstart, jend;

			if (!parts[j].start_known || !parts[j].size_known)
				continue;
			jstart = parts[j].start;
			if (parts[j].size > UINT64_MAX - jstart)
				continue;
			jend = jstart + parts[j].size;
			if (parts[i].start < jend && jstart < iend) {
				if (err != NULL)
					snprintf(err, errlen,
					    "%s: partycje %s i %s nakładają się",
					    label, parts[i].id, parts[j].id);
				return -1;
			}
		}
	}
	return 0;
}

int
pm_disk_validate(const PmDisk *disk, char *err, size_t errlen)
{
	size_t i;

	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (disk == NULL) {
		if (err != NULL)
			snprintf(err, errlen, "brak dysku");
		return -1;
	}
	if (check_overlap(disk->parts, disk->part_count, disk->name, err,
	    errlen) != 0)
		return -1;
	if (disk->size_known) {
		for (i = 0; i < disk->part_count; i++) {
			const PmPartition *p = &disk->parts[i];

			if (!p->start_known || !p->size_known)
				continue;
			if (p->size > UINT64_MAX - p->start)
				continue;
			if (p->start + p->size > disk->size) {
				if (err != NULL)
					snprintf(err, errlen,
					    "%s: partycja %s wykracza poza dysk",
					    disk->name, p->id);
				return -1;
			}
		}
	}
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		size_t j;
		uint8_t seen_letters[16];

		for (j = i + 1; j < disk->part_count; j++) {
			const PmPartition *q = &disk->parts[j];

			if (p->id[0] != '\0' && strcmp(p->id, q->id) == 0) {
				if (err != NULL)
					snprintf(err, errlen,
					    "%s: zduplikowany identyfikator partycji %s",
					    disk->name, p->id);
				return -1;
			}
			if (p->kind == q->kind && p->index == q->index &&
			    ((p->kind == PM_KIND_GPT && p->index > 0) ||
			    (p->kind == PM_KIND_MBR && p->index > 0))) {
				if (err != NULL)
					snprintf(err, errlen,
					    "%s: zduplikowany slot tablicy (%llu)",
					    disk->name, (unsigned long long)p->index);
				return -1;
			}
		}
		if ((p->kind == PM_KIND_MBR || p->kind == PM_KIND_GPT) &&
		    !pm_is_openbsd_container(p) &&
		    (p->has_label || (p->child_count > 0 && !pm_is_mbr_extended(p)))) {
			if (err != NULL)
				snprintf(err, errlen,
				    "%s: partycja %s nie jest kontenerem OpenBSD i nie moĹĽe zawieraÄ‡ disklabel",
				    disk->name, p->id);
			return -1;
		}
		if (p->child_count == 0)
			continue;
		if (pm_is_mbr_extended(p)) {
			size_t k;

			for (j = 0; j < p->child_count; j++) {
				if (p->children[j].kind != PM_KIND_LOGICAL) {
					if (err != NULL)
						snprintf(err, errlen,
						    "%s: partycja rozszerzona %s może zawierać tylko partycje logiczne",
						    disk->name, p->id);
					return -1;
				}
				for (k = j + 1; k < p->child_count; k++) {
					if (p->children[j].id[0] != '\0' &&
					    strcmp(p->children[j].id, p->children[k].id) == 0) {
						if (err != NULL)
							snprintf(err, errlen,
							    "%s: zduplikowany identyfikator partycji %s",
							    p->id, p->children[j].id);
						return -1;
					}
				}
			}
		} else {
		memset(seen_letters, 0, sizeof seen_letters);
		for (j = 0; j < p->child_count; j++) {
			const PmPartition *c = &p->children[j];
			char letter = pm_label_letter(c);

			if (c->kind != PM_KIND_LABEL || letter == '\0') {
				if (err != NULL)
					snprintf(err, errlen,
					    "%s: nieprawidĹ‚owa litera disklabel dla %s",
					    disk->name, c->id);
				return -1;
			}
			if (seen_letters[letter - 'a']) {
				if (err != NULL)
					snprintf(err, errlen,
					    "%s: zduplikowana litera disklabel '%c'",
					    disk->name, letter);
				return -1;
			}
			seen_letters[letter - 'a'] = 1;
		}
		}
		if (check_overlap(p->children, p->child_count, p->id, err,
		    errlen) != 0)
			return -1;
		if (p->start_known && p->size_known) {
			for (j = 0; j < p->child_count; j++) {
				const PmPartition *c = &p->children[j];

				if (!c->start_known || !c->size_known)
					continue;
				if (c->start < p->start ||
				    c->size > UINT64_MAX - c->start ||
				    c->start + c->size > p->start + p->size) {
					if (err != NULL)
						snprintf(err, errlen,
						    "%s: partycja %s wykracza poza %s",
						    disk->name, c->id, p->id);
					return -1;
				}
			}
		}
	}
	return 0;
}

/* --- geometria, sektory, wolne obszary (0.2) ------------------------- */

uint64_t
pm_partition_start_lba(const PmPartition *part)
{
	uint32_t ss;

	if (part == NULL)
		return 0;
	ss = part->sector_size != 0 ? part->sector_size : 512;
	return part->start / ss;
}

uint64_t
pm_partition_size_lba(const PmPartition *part)
{
	uint32_t ss;

	if (part == NULL)
		return 0;
	ss = part->sector_size != 0 ? part->sector_size : 512;
	return part->size / ss;
}

uint64_t
pm_align_up(uint64_t value, uint64_t alignment)
{
	uint64_t rem;

	if (alignment == 0)
		return value;
	rem = value % alignment;
	if (rem == 0)
		return value;
	if (value > UINT64_MAX - (alignment - rem))
		return UINT64_MAX;
	return value + (alignment - rem);
}

uint64_t
pm_align_down(uint64_t value, uint64_t alignment)
{
	if (alignment == 0)
		return value;
	return value - (value % alignment);
}

uint64_t
pm_disk_alignment_lba(const PmDisk *disk)
{
	uint32_t ss;
	uint64_t align;

	ss = disk != NULL && disk->sector_size != 0 ? disk->sector_size : 512;
	align = 1048576ULL / ss;
	return align != 0 ? align : 1;
}

void
pm_disk_finalize_geometry(PmDisk *disk)
{
	uint64_t total;

	if (disk == NULL)
		return;
	total = disk->total_sectors;
	if (total == 0 && disk->size_known && disk->sector_size != 0)
		total = disk->size / disk->sector_size;
	if (total == 0)
		return;
	disk->total_sectors = total;
	if (disk->scheme == PM_SCHEME_GPT) {
		if (disk->first_usable_lba == 0)
			disk->first_usable_lba = 34;
		if (disk->last_usable_lba == 0 && total > 34)
			disk->last_usable_lba = total - 34;
	} else {
		uint64_t align = pm_disk_alignment_lba(disk);

		if (disk->first_usable_lba == 0)
			disk->first_usable_lba = align;
		if (disk->last_usable_lba == 0 && total > 0)
			disk->last_usable_lba = total - 1;
	}
}

static int
region_cmp(const void *a, const void *b)
{
	const PmFreeRegion *ra = a;
	const PmFreeRegion *rb = b;

	if (ra->start_lba < rb->start_lba)
		return -1;
	if (ra->start_lba > rb->start_lba)
		return 1;
	return 0;
}

static int
collect_gaps(const PmPartition *parts, size_t count, uint64_t lower,
    uint64_t upper_exclusive, uint64_t align, uint32_t sector_size,
    PmFreeRegion *regions, size_t max_regions)
{
	PmFreeRegion used[256];
	size_t used_count = 0, i, out = 0;
	uint64_t cursor, gap_start, gap_end;
	uint32_t ss = sector_size != 0 ? sector_size : 512;

	if (count > sizeof used / sizeof used[0])
		count = sizeof used / sizeof used[0];
	for (i = 0; i < count; i++) {
		if (!parts[i].start_known || !parts[i].size_known ||
		    parts[i].size == 0)
			continue;
		used[used_count].start_lba = pm_partition_start_lba(&parts[i]);
		used[used_count].size_lba = pm_partition_size_lba(&parts[i]);
		used_count++;
	}
	qsort(used, used_count, sizeof used[0], region_cmp);

	cursor = lower;
	for (i = 0; i < used_count; i++) {
		gap_start = pm_align_up(cursor, align);
		gap_end = pm_align_down(used[i].start_lba, align);
		if (gap_end > gap_start && out < max_regions) {
			regions[out].start_lba = gap_start;
			regions[out].size_lba = gap_end - gap_start;
			regions[out].start_bytes = gap_start * ss;
			regions[out].size_bytes = (gap_end - gap_start) * ss;
			out++;
		}
		if (used[i].start_lba + used[i].size_lba > cursor)
			cursor = used[i].start_lba + used[i].size_lba;
	}
	gap_start = pm_align_up(cursor, align);
	gap_end = pm_align_down(upper_exclusive, align);
	if (gap_end > gap_start && out < max_regions) {
		regions[out].start_lba = gap_start;
		regions[out].size_lba = gap_end - gap_start;
		regions[out].start_bytes = gap_start * ss;
		regions[out].size_bytes = (gap_end - gap_start) * ss;
		out++;
	}
	return (int)out;
}

int
pm_disk_free_regions(const PmDisk *disk, PmFreeRegion *regions,
    size_t max_regions, char *err, size_t errlen)
{
	uint64_t total, lower, upper, align;

	if (disk == NULL || regions == NULL)
		return -1;
	total = disk->total_sectors;
	if (total == 0 && disk->size_known && disk->sector_size != 0)
		total = disk->size / disk->sector_size;
	if (total == 0) {
		if (err != NULL)
			snprintf(err, errlen,
			    "nieznana liczba sektorów dysku %s", disk->name);
		return -1;
	}
	align = pm_disk_alignment_lba(disk);
	lower = disk->first_usable_lba != 0 ? disk->first_usable_lba : align;
	upper = disk->last_usable_lba != 0 ? disk->last_usable_lba + 1 : total;
	if (upper > total)
		upper = total;
	return collect_gaps(disk->parts, disk->part_count, lower, upper,
	    align, disk->sector_size, regions, max_regions);
}

int
pm_partition_free_regions(const PmDisk *disk, const PmPartition *container,
    PmFreeRegion *regions, size_t max_regions, char *err, size_t errlen)
{
	uint64_t lower, upper, align;

	if (disk == NULL || container == NULL || regions == NULL)
		return -1;
	if (!container->start_known || !container->size_known) {
		if (err != NULL)
			snprintf(err, errlen,
			    "położenie partycji %s jest nieznane", container->id);
		return -1;
	}
	align = pm_disk_alignment_lba(disk);
	lower = pm_align_up(pm_partition_start_lba(container) + 1, align);
	upper = pm_align_down(pm_partition_start_lba(container) +
	    pm_partition_size_lba(container), align);
	if (pm_is_openbsd_container(container)) {
		uint32_t ss = disk->sector_size != 0 ? disk->sector_size : 512;

		/* Disklabel MOVE/RESIZE and the map must share exact sector gaps. */
		align = 1;
		lower = pm_partition_start_lba(container) +
		    (2 * PM_LABEL_SECTOR_BYTES + ss - 1) / ss;
		upper = pm_partition_start_lba(container) + pm_partition_size_lba(container);
	}
	if (pm_is_mbr_extended(container)) {
		/* Wewnątrz partycji rozszerzonej każda partycja logiczna
		 * potrzebuje sektora EBR (wyrównanego odstępu `align`) przed
		 * jej początkiem. Przesuwamy start każdej przerwy o `align`
		 * (z wyjątkiem pierwszej, gdy `lower` już ma odstęp >= align
		 * od początku kontenera) i pomijamy przerwy za małe na EBR+dane. */
		PmFreeRegion raw[128];
		uint64_t cstart = pm_partition_start_lba(container);
		uint32_t ss = disk->sector_size != 0 ? disk->sector_size : 512;
		int n, i;
		size_t out = 0;

		n = collect_gaps(container->children, container->child_count,
		    cstart, upper, align, ss, raw,
		    sizeof raw / sizeof raw[0]);
		if (n <= 0)
			return n;
		for (i = 0; i < n && out < max_regions; i++) {
			uint64_t gs = raw[i].start_lba;
			uint64_t ge = raw[i].start_lba + raw[i].size_lba;
			uint64_t usable_start = gs + align;
			/* Przed kolejną partycją logiczną też potrzebny jest EBR. */
			if (ge < upper)
				ge = ge > align ? ge - align : 0;
			if (usable_start >= ge)
				continue;
			regions[out].start_lba = usable_start;
			regions[out].size_lba = ge - usable_start;
			regions[out].start_bytes = usable_start * ss;
			regions[out].size_bytes = (ge - usable_start) * ss;
			out++;
		}
		return (int)out;
	}
	return collect_gaps(container->children, container->child_count,
	    lower, upper, align, disk->sector_size, regions, max_regions);
}

void
pm_human_iec(uint64_t bytes, char *out, size_t outlen)
{
	static const char *units[] = { "B", "KiB", "MiB", "GiB", "TiB", "PiB" };
	double value;
	size_t unit = 0;

	if (out == NULL || outlen == 0)
		return;
	value = (double)bytes;
	while (value >= 1024.0 && unit + 1 < sizeof units / sizeof units[0]) {
		value /= 1024.0;
		unit++;
	}
	if (unit == 0)
		snprintf(out, outlen, "%.0f %s", value, units[unit]);
	else
		snprintf(out, outlen, "%.1f %s", value, units[unit]);
}

void
pm_size_details(uint64_t bytes, uint32_t sector_size, char *out, size_t outlen)
{
	char human[32];
	uint32_t ss = sector_size != 0 ? sector_size : 512;

	if (out == NULL || outlen == 0)
		return;
	pm_human_iec(bytes, human, sizeof human);
	snprintf(out, outlen, "%s (%llu B, %llu sektorów)", human,
	    (unsigned long long)bytes,
	    (unsigned long long)(bytes / ss));
}

int
pm_disk_clone(PmDisk *dst, const PmDisk *src)
{
	size_t i, j;

	if (dst == NULL || src == NULL)
		return -1;
	memset(dst, 0, sizeof *dst);
	*dst = *src;
	dst->parts = NULL;
	dst->part_count = dst->part_cap = 0;
	if (src->part_count == 0)
		return 0;
	dst->parts = calloc(src->part_count, sizeof *dst->parts);
	if (dst->parts == NULL)
		return -1;
	dst->part_cap = src->part_count;
	for (i = 0; i < src->part_count; i++) {
		dst->parts[i] = src->parts[i];
		dst->parts[i].children = NULL;
		dst->parts[i].child_count = dst->parts[i].child_cap = 0;
		dst->part_count++;
		if (src->parts[i].child_count == 0)
			continue;
		dst->parts[i].children = calloc(src->parts[i].child_count,
		    sizeof *dst->parts[i].children);
		if (dst->parts[i].children == NULL) {
			pm_disk_free(dst);
			return -1;
		}
		dst->parts[i].child_cap = src->parts[i].child_count;
		for (j = 0; j < src->parts[i].child_count; j++) {
			dst->parts[i].children[j] = src->parts[i].children[j];
			dst->parts[i].children[j].children = NULL;
			dst->parts[i].children[j].child_count = 0;
			dst->parts[i].children[j].child_cap = 0;
			dst->parts[i].child_count++;
		}
	}
	return 0;
}

void
pm_disk_free(PmDisk *disk)
{
	size_t i, j;

	if (disk == NULL)
		return;
	for (i = 0; i < disk->part_count; i++) {
		for (j = 0; j < disk->parts[i].child_count; j++)
			free(disk->parts[i].children[j].children);
		free(disk->parts[i].children);
	}
	free(disk->parts);
	memset(disk, 0, sizeof *disk);
}

uint64_t
pm_disklabel_offset_for(const PmPartition *outer)
{
	if (outer == NULL || !outer->start_known)
		return 0;
	/*
	 * OpenBSD readdoslabel() liczy partoff w jednostkach DEV_BSIZE
	 * i dodaje DOS_LABELSECTOR=1. Etykieta jest więc zawsze pod
	 * bajtem 512 od początku partycji, także na nośniku 4K.
	 */
	return outer->start + PM_LABEL_SECTOR_BYTES;
}
