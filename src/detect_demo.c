/*
 * detect_demo.c - dane demonstracyjne trybu --demo.
 *
 * Dane są przykładowe, ale odwzorowują realne układy OpenBSD:
 *   sd0 - GPT + disklabel (typowa instalacja systemu),
 *   sd1 - MBR + disklabel (dysk magazynujący),
 *   cd0 - nośnik ISO9660 bez tablicy partycji.
 *
 * Partycje disklabel są dziećmi partycji GPT/MBR, tak jak w rzeczywistym
 * modelu - dzięki temu GUI pokazuje zagnieżdżenie, a nie płaską listę.
 */
#include "pm_detect.h"

#include <stdio.h>
#include <string.h>

#define SECTOR 512ULL

static PmPartition *
add_part(PmDisk *disk, PmKind kind, const char *id, const char *type,
    const char *fs, const char *mount, uint64_t start_sector,
    uint64_t size_sector)
{
	PmPartition *part;

	part = pm_disk_add_part(disk, kind);
	if (part == NULL)
		return NULL;
	snprintf(part->id, sizeof part->id, "%s", id);
	snprintf(part->type, sizeof part->type, "%s", type);
	if (fs != NULL)
		snprintf(part->fs, sizeof part->fs, "%s", fs);
	if (mount != NULL)
		snprintf(part->mount, sizeof part->mount, "%s", mount);
	part->sector_size = disk->sector_size;
	part->start = start_sector * SECTOR;
	part->size = size_sector * SECTOR;
	part->start_known = 1;
	part->size_known = 1;
	part->index = (uint64_t)(unsigned char)id[strlen(id) - 1];
	return part;
}

int
pm_detect_demo(PmDiskList *list)
{
	PmDisk *disk;
	PmPartition *outer;

	if (list == NULL)
		return -1;
	pm_disklist_clear(list);
	snprintf(list->note, sizeof list->note,
	    "Tryb demonstracyjny — dane przykładowe, nie pochodzą z tego komputera.");

	/* ---- sd0: 500 GB SSD, GPT + disklabel --------------------------- */
	disk = pm_disklist_add(list);
	if (disk == NULL)
		return -1;
	snprintf(disk->name, sizeof disk->name, "sd0");
	snprintf(disk->dev, sizeof disk->dev, "/dev/sd0c");
	snprintf(disk->model, sizeof disk->model, "Samsung SSD 860 EVO 500GB");
	snprintf(disk->bus, sizeof disk->bus, "SCSI/SATA");
	snprintf(disk->label, sizeof disk->label, "OpenBSD root");
	snprintf(disk->duid, sizeof disk->duid, "7331c0fc5f14df0c");
	disk->size = 976773168ULL * SECTOR;
	disk->size_known = 1;
	disk->sector_size = (uint32_t)SECTOR;
	disk->scheme = PM_SCHEME_GPT;
	disk->has_disklabel = 1;
	snprintf(disk->note, sizeof disk->note,
	    "Dane demonstracyjne — układ zbliżony do typowej instalacji OpenBSD z GPT.");

	outer = add_part(disk, PM_KIND_GPT, "GPT 1", "EFI Sys", "FAT", NULL,
	    2048, 532480);
	if (outer == NULL)
		return -1;
	outer = add_part(disk, PM_KIND_GPT, "GPT 2", "OpenBSD", "—", NULL,
	    534528, 976238606);
	if (outer == NULL)
		return -1;
	outer->has_label = 1;
	{
		PmPartition *p;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0a");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/");
		p->start = 534592ULL * SECTOR;
		p->size = 2097152ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0b");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "swap");
		p->start = 2631744ULL * SECTOR;
		p->size = 16777216ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0d");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/tmp");
		p->start = 19408960ULL * SECTOR;
		p->size = 8388608ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0e");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/var");
		p->start = 27797568ULL * SECTOR;
		p->size = 37748736ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0f");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/usr");
		p->start = 65546304ULL * SECTOR;
		p->size = 46137344ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0g");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/usr/X11R6");
		p->start = 111683648ULL * SECTOR;
		p->size = 2097152ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0h");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/usr/local");
		p->start = 113780800ULL * SECTOR;
		p->size = 41943040ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0j");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/usr/src");
		p->start = 155723840ULL * SECTOR;
		p->size = 6291456ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0k");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/usr/obj");
		p->start = 162015296ULL * SECTOR;
		p->size = 12582912ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd0l");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/home");
		p->start = 174598208ULL * SECTOR;
		p->size = 287436800ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;
	}

	/* ---- sd1: 2 TB HDD, MBR + disklabel ----------------------------- */
	disk = pm_disklist_add(list);
	if (disk == NULL)
		return -1;
	snprintf(disk->name, sizeof disk->name, "sd1");
	snprintf(disk->dev, sizeof disk->dev, "/dev/sd1c");
	snprintf(disk->model, sizeof disk->model, "WDC WD20EZAZ-00GGJB0");
	snprintf(disk->bus, sizeof disk->bus, "SCSI/SATA");
	snprintf(disk->label, sizeof disk->label, "Dane");
	disk->size = 3907029168ULL * SECTOR;
	disk->size_known = 1;
	disk->sector_size = (uint32_t)SECTOR;
	disk->scheme = PM_SCHEME_MBR;
	disk->has_disklabel = 1;
	snprintf(disk->note, sizeof disk->note,
	    "Dane demonstracyjne — dysk magazynujący z tablicą MBR "
	    "i partycją OpenBSD.");

	outer = add_part(disk, PM_KIND_MBR, "MBR 0", "FAT32", "FAT", "/mnt/backup",
	    63, 781250000);
	if (outer == NULL)
		return -1;
	outer = add_part(disk, PM_KIND_MBR, "MBR 3", "OpenBSD", "—", NULL,
	    781250063, 3125779042);
	if (outer == NULL)
		return -1;
	outer->bootable = 1;
	outer->has_label = 1;
	{
		PmPartition *p;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd1a");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "ffs");
		snprintf(p->mount, sizeof p->mount, "/data");
		p->start = 781250127ULL * SECTOR;
		p->size = 3117390370ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;

		p = pm_part_add_child(outer, PM_KIND_LABEL);
		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "sd1b");
		snprintf(p->type, sizeof p->type, "Partycja OpenBSD");
		snprintf(p->fs, sizeof p->fs, "swap");
		p->start = 3898640497ULL * SECTOR;
		p->size = 8388608ULL * SECTOR;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = (uint32_t)SECTOR;
	}

	/* ---- cd0: ISO9660 bez tablicy partycji -------------------------- */
	disk = pm_disklist_add(list);
	if (disk == NULL)
		return -1;
	snprintf(disk->name, sizeof disk->name, "cd0");
	snprintf(disk->dev, sizeof disk->dev, "/dev/cd0c");
	snprintf(disk->model, sizeof disk->model, "QEMU DVD-ROM");
	snprintf(disk->bus, sizeof disk->bus, "CD/DVD");
	snprintf(disk->label, sizeof disk->label, "DEBIAN_13_AMD64");
	disk->size = 1500ULL * 1024 * 1024;
	disk->size_known = 1;
	disk->sector_size = 2048;
	disk->scheme = PM_SCHEME_NONE;
	snprintf(disk->note, sizeof disk->note,
	    "Nośnik tylko do odczytu — brak tablicy partycji (ISO9660).");
	{
		PmPartition *p = pm_disk_add_part(disk, PM_KIND_LABEL);

		if (p == NULL)
			return -1;
		snprintf(p->id, sizeof p->id, "cd0c");
		snprintf(p->type, sizeof p->type,
		    "Cały nośnik (brak tablicy partycji)");
		snprintf(p->fs, sizeof p->fs, "cd9660");
		snprintf(p->mount, sizeof p->mount, "/mnt/debian-iso");
		p->start = 0;
		p->size = disk->size;
		p->start_known = 1;
		p->size_known = 1;
		p->sector_size = 2048;
	}

	for (size_t i = 0; i < list->count; i++) {
		char err[PM_NOTE_LEN];

		if (pm_disk_validate(&list->disks[i], err, sizeof err) != 0) {
			snprintf(list->disks[i].note,
			    sizeof list->disks[i].note,
			    "Dane demonstracyjne niespójne: %s", err);
		}
	}
	return (int)list->count;
}
