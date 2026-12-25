/*
 * test_usb_pqi.c - pełny test przygotowawczy dla pendrive'a PQI (sd1).
 *
 * Obraz wejściowy odtwarza AKTUALNY stan nośnika odczytany 2026-11-15
 * przez pm-priv-helper (tylko odczyt): 3948544 sektory 512 B, MBR 0 =
 * OpenBSD 0xA6 od LBA 2048 na 524288 sektorów (256 MiB), etykieta
 * istnieje, ale nie ma w niej partycji a-p; reszta nośnika jest
 * nieprzydzielona.
 *
 * Test wykonuje w JEDNEJ kolejce:
 *
 *   DELETE MBR 0
 *   CREATE MBR 0  OpenBSD   2048 / 1048576  (512 MiB)
 *   CREATE disklabel a      4096 / 1046528  ffs
 *   FORMAT a                ffs
 *   CREATE MBR 1  FAT32   1050624 / 2897920 (1415 MiB)
 *   FORMAT MBR 1            FAT32
 *
 * Następnie ponownie odczytuje obraz i sprawdza geometrię, brak nakładania,
 * systemy plików oraz binarny disklabel (wpis a = FFS, wpis i = alias MSDOS
 * dla partycji FAT32, bez którego jądro nie utworzy /dev/sd1i).
 *
 * Walidacja jest dodatkowo uruchamiana w trybie backendu urządzeń
 * (device_backend=1), bo tam plan był wcześniej odrzucany przed zapisem.
 * Test nie otwiera żadnego urządzenia fizycznego.
 */
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"

#include <sys/param.h>
#include <sys/types.h>
#include <sys/disklabel.h>
#include <sys/stat.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TOTAL_SECTORS	3948544ULL
#define CONT_START	2048ULL
#define CONT_SIZE	1048576ULL		/* 512 MiB */
#define A_START		4096ULL		/* 1 MiB after the container start */
#define A_SIZE		(CONT_START + CONT_SIZE - A_START)
#define FAT_START	1050624ULL
#define FAT_SIZE	2897920ULL		/* 1415 MiB */

static int checks;
static int failures;

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond)
		printf("PQI OK   %s\n", msg);
	else {
		printf("PQI FAIL %s\n", msg);
		failures++;
	}
}

static PmPartition *
find_id(PmDisk *disk, const char *id)
{
	size_t i, j;

	for (i = 0; i < disk->part_count; i++) {
		if (strcmp(disk->parts[i].id, id) == 0)
			return &disk->parts[i];
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (strcmp(disk->parts[i].children[j].id, id) == 0)
				return &disk->parts[i].children[j];
		}
	}
	return NULL;
}

static PmPartition *
find_letter(PmDisk *disk, char letter)
{
	size_t i, j;

	for (i = 0; i < disk->part_count; i++) {
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (pm_label_letter(&disk->parts[i].children[j]) ==
			    letter)
				return &disk->parts[i].children[j];
		}
	}
	return NULL;
}

static int
overlap(uint64_t a_start, uint64_t a_size, uint64_t b_start, uint64_t b_size)
{
	return a_start < b_start + b_size && b_start < a_start + a_size;
}

static void
op_create(PmOperation *op, PmKind level, const char *type, const char *name,
    uint64_t start, uint64_t size, const char *fs, const char *parent)
{
	memset(op, 0, sizeof *op);
	op->kind = PM_OP_CREATE;
	op->level = level;
	snprintf(op->type, sizeof op->type, "%s", type);
	snprintf(op->name, sizeof op->name, "%s", name != NULL ? name : "");
	snprintf(op->fs, sizeof op->fs, "%s", fs != NULL ? fs : "");
	if (parent != NULL)
		snprintf(op->parent_id, sizeof op->parent_id, "%s", parent);
	op->start_lba = start;
	op->size_lba = size;
}

static void
op_simple(PmOperation *op, PmOpKind kind, const char *target, const char *fs)
{
	memset(op, 0, sizeof *op);
	op->kind = kind;
	snprintf(op->target_id, sizeof op->target_id, "%s", target);
	if (fs != NULL)
		snprintf(op->fs, sizeof op->fs, "%s", fs);
}

static int
build_plan(PmPlan *plan, PmDisk *disk, char *err, size_t errlen)
{
	PmOperation op;
	PmPartition *p;

	pm_plan_init(plan);
	p = find_id(disk, "MBR 0");
	if (p == NULL) {
		snprintf(err, errlen, "brak MBR 0 w obrazie wejściowym");
		return -1;
	}
	op_simple(&op, PM_OP_DELETE, p->id, NULL);
	if (pm_plan_add(plan, &op, err, errlen) != 0)
		return -1;

	op_create(&op, PM_KIND_MBR, "OpenBSD", "", CONT_START, CONT_SIZE,
	    "ffs", NULL);
	if (pm_plan_add(plan, &op, err, errlen) != 0)
		return -1;

	/* Po DELETE nowy kontener dostaje slot 0 -> id "MBR 0". */
	op_create(&op, PM_KIND_LABEL, "disklabel", "", A_START, A_SIZE,
	    "ffs", "MBR 0");
	if (pm_plan_add(plan, &op, err, errlen) != 0)
		return -1;

	op_simple(&op, PM_OP_FORMAT, "a", "ffs");
	if (pm_plan_add(plan, &op, err, errlen) != 0)
		return -1;

	op_create(&op, PM_KIND_MBR, "FAT32", "", FAT_START, FAT_SIZE,
	    "FAT32", NULL);
	if (pm_plan_add(plan, &op, err, errlen) != 0)
		return -1;

	op_simple(&op, PM_OP_FORMAT, "MBR 1", "FAT32");
	if (pm_plan_add(plan, &op, err, errlen) != 0)
		return -1;
	return 0;
}

static int
raw_mbr(const char *path, unsigned char sec[512])
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = pread(fd, sec, 512, 0);
	close(fd);
	return n == 512 ? 0 : -1;
}

static uint32_t
le32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t
label_checksum(const struct disklabel *dl)
{
	const uint16_t *p = (const uint16_t *)dl;
	const uint16_t *end = (const uint16_t *)
	    &dl->d_partitions[dl->d_npartitions];
	uint16_t sum = 0;

	while (p < end)
		sum ^= *p++;
	return sum;
}

int
main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "tests/out/usb-pqi.img";
	char err[512] = "";
	PmDiskList list;
	PmDisk disk, out;
	PmPlan plan;
	PmPartition *cont, *a, *fat;
	PmBackendCaps caps;
	unsigned char before[512], after[512], labelbuf[512];
	struct disklabel dl;
	uint32_t mbr;
	int fd;

	pm_disklist_init(&list);
	memset(&disk, 0, sizeof disk);
	memset(&out, 0, sizeof out);

	if (pm_image_load(path, &list, err, sizeof err) != 0 || list.count != 1) {
		printf("PQI FAIL odczyt obrazu: %s\n", err);
		return 1;
	}
	disk = list.disks[0];
	/* Przejmujemy własność struktur: lista nie może ich zwolnić. */
	memset(&list.disks[0], 0, sizeof list.disks[0]);
	list.count = 0;
	printf("PQI INFO obraz=%s sektory=%llu rozmiar=%llu B\n", path,
	    (unsigned long long)disk.total_sectors,
	    (unsigned long long)disk.size);

	/* --- stan wejściowy: wierne odtworzenie pendrive'a --- */
	check(disk.scheme == PM_SCHEME_MBR, "stan: MBR");
	check(disk.sector_size == 512, "stan: sektor logiczny 512 B");
	check(disk.total_sectors == TOTAL_SECTORS && disk.size ==
	    TOTAL_SECTORS * 512, "stan: 3948544 sektory / 1928 MiB");
	check(disk.part_count == 1 && strcmp(disk.parts[0].id, "MBR 0") == 0,
	    "stan: jedna partycja MBR 0");
	check(disk.part_count == 1 && disk.parts[0].mbr_type == 0xa6 &&
	    pm_partition_start_lba(&disk.parts[0]) == 2048 &&
	    pm_partition_size_lba(&disk.parts[0]) == 524288,
	    "stan: OpenBSD 0xa6 od LBA 2048, 524288 sektorów (256 MiB)");
	check(disk.part_count == 1 && disk.parts[0].has_label == 1 &&
	    disk.parts[0].child_count == 0,
	    "stan: etykieta istnieje, ale brak partycji a-p");
	check(disk.first_usable_lba <= 2048 &&
	    disk.last_usable_lba == TOTAL_SECTORS - 1,
	    "stan: LBA 2048..3948543 w obszarze użytecznym");

	if (raw_mbr(path, before) != 0) {
		printf("PQI FAIL odczyt MBR obrazu\n");
		return 1;
	}

	/* --- plan w jednej kolejce --- */
	if (build_plan(&plan, &disk, err, sizeof err) != 0) {
		printf("PQI FAIL budowa planu: %s\n", err);
		return 1;
	}
	check(plan.count == 6, "plan: 6 operacji w jednej kolejce");

	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	err[0] = '\0';
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "plan: walidacja backendu obrazu");
	if (err[0] != '\0')
		printf("PQI INFO obraz: %s\n", err);

	pm_backend_caps_probe(&caps);
	caps.image_backend = 0;
	caps.device_writable = 1;
	caps.device_backend = 1;
	err[0] = '\0';
	if (pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0) {
		check(1, "plan: walidacja backendu urządzeń (jedna kolejka)");
	} else {
		printf("PQI INFO urządzenie: %s\n", err);
		check(0, "plan: walidacja backendu urządzeń (jedna kolejka)");
	}

	/* --- APPLY na obrazie --- */
	err[0] = '\0';
	if (pm_plan_execute_image(path, &disk, &plan, &out, err,
	    sizeof err) != 0) {
		printf("PQI FAIL APPLY obrazu: %s\n", err);
		pm_disk_free(&disk);
		return 1;
	}
	check(1, "apply: DELETE->CREATE->FORMAT->APPLY na obrazie");
	pm_disk_free(&out);
	pm_disklist_clear(&list);

	/* --- ponowny odczyt --- */
	pm_disklist_init(&list);
	if (pm_image_load(path, &list, err, sizeof err) != 0 || list.count != 1) {
		printf("PQI FAIL ponowny odczyt: %s\n", err);
		pm_disk_free(&disk);
		return 1;
	}
	cont = find_id(&list.disks[0], "MBR 0");
	fat = find_id(&list.disks[0], "MBR 1");
	a = find_letter(&list.disks[0], 'a');

	check(cont != NULL && cont->mbr_type == 0xa6 &&
	    pm_partition_start_lba(cont) == CONT_START &&
	    pm_partition_size_lba(cont) == CONT_SIZE,
	    "odczyt: MBR 0 = OpenBSD 0xa6, LBA 2048+1048576 (512 MiB)");
	check(a != NULL && pm_partition_start_lba(a) == A_START &&
	    pm_partition_size_lba(a) == A_SIZE &&
	    strcmp(a->fs, "ffs") == 0,
	    "odczyt: disklabel a = ffs, LBA 4096+1046528");
	check(fat != NULL && fat->mbr_type == 0x0c &&
	    pm_partition_start_lba(fat) == FAT_START &&
	    pm_partition_size_lba(fat) == FAT_SIZE,
	    "odczyt: MBR 1 = FAT32 0x0c, LBA 1050624+2897920 (1415 MiB)");
	check(fat != NULL && pm_partition_device_letter(fat) == 'i',
	    "odczyt: FAT32 ma literę urządzenia i (wpis disklabel)");
	check(cont != NULL && cont->child_count == 1,
	    "odczyt: kontener ma dokładnie jedną partycję disklabel");
	check(cont != NULL && fat != NULL &&
	    !overlap(CONT_START, CONT_SIZE, FAT_START, FAT_SIZE),
	    "geometria: partycje nie nakładają się");
	check(cont != NULL && fat != NULL &&
	    CONT_START + CONT_SIZE == FAT_START &&
	    FAT_START + FAT_SIZE == TOTAL_SECTORS,
	    "geometria: brak luk i wyjście dokładnie na końcu nośnika");
	check(cont != NULL && a != NULL &&
	    pm_partition_start_lba(a) >= pm_partition_start_lba(cont) &&
	    pm_partition_start_lba(a) + pm_partition_size_lba(a) <=
	    pm_partition_start_lba(cont) + pm_partition_size_lba(cont),
	    "geometria: partycja a zawiera się w kontenerze OpenBSD");

	{
		char fsdet[32] = "";

		if (a != NULL)
			pm_image_probe_fs(path, a, fsdet, sizeof fsdet);
		check(strcmp(fsdet, "ffs") == 0, "system plików: FFS na a");
		fsdet[0] = '\0';
		if (fat != NULL)
			pm_image_probe_fs(path, fat, fsdet, sizeof fsdet);
		check(strcmp(fsdet, "FAT") == 0,
		    "system plików: FAT32 na MBR 1");
	}

	/* --- binarny MBR i disklabel --- */
	if (raw_mbr(path, after) != 0) {
		printf("PQI FAIL odczyt MBR po zapisie\n");
		return 1;
	}
	mbr = (uint32_t)after[510] | ((uint32_t)after[511] << 8);
	check(mbr == 0xaa55, "MBR: sygnatura 0xAA55");
	check(memcmp(before, after, 446) == 0,
	    "MBR: boot code (446 B) nietknięty");
	check(after[446 + 4] == 0xa6 && le32(after + 446 + 8) == CONT_START &&
	    le32(after + 446 + 12) == CONT_SIZE,
	    "MBR: wpis 0 = 0xa6 OpenBSD 2048+1048576");
	check(after[446 + 16 + 4] == 0x0c &&
	    le32(after + 446 + 16 + 8) == FAT_START &&
	    le32(after + 446 + 16 + 12) == FAT_SIZE,
	    "MBR: wpis 1 = 0x0c FAT32 1050624+2897920");
	check(after[446 + 32 + 4] == 0 && after[446 + 48 + 4] == 0,
	    "MBR: wpisy 2 i 3 puste");

	fd = open(path, O_RDONLY);
	if (fd < 0 || pread(fd, labelbuf, sizeof labelbuf,
	    (off_t)(CONT_START * 512 + 512)) != (ssize_t)sizeof labelbuf) {
		check(0, "disklabel: odczyt sektora etykiety");
		if (fd >= 0)
			close(fd);
	} else {
		close(fd);
		memset(&dl, 0, sizeof dl);
		memcpy(&dl, labelbuf, sizeof labelbuf);
		check(dl.d_magic == DISKMAGIC && dl.d_magic2 == DISKMAGIC,
		    "disklabel: magic w sektorze 2048+1");
		check(dl.d_checksum != 0 && label_checksum(&dl) == 0,
		    "disklabel: suma kontrolna poprawna");
		check(dl.d_secsize == 512, "disklabel: d_secsize 512");
		check(dl.d_npartitions == MAXPARTITIONS,
		    "disklabel: 16 partycji");
		check((dl.d_secperunit | ((uint64_t)dl.d_secperunith << 32)) ==
		    TOTAL_SECTORS, "disklabel: d_secperunit 3948544");
		check(DL_GETBSTART(&dl) == CONT_START &&
		    DL_GETBEND(&dl) == CONT_START + CONT_SIZE,
		    "disklabel: boundstart/boundend kontenera OpenBSD");
		check(DL_GETPOFFSET(&dl.d_partitions[0]) == A_START &&
		    DL_GETPSIZE(&dl.d_partitions[0]) == A_SIZE &&
		    dl.d_partitions[0].p_fstype == FS_BSDFFS,
		    "disklabel: a = 4.2BSD 4096+1046528");
		check(DL_GETPOFFSET(&dl.d_partitions[8]) == FAT_START &&
		    DL_GETPSIZE(&dl.d_partitions[8]) == FAT_SIZE &&
		    dl.d_partitions[8].p_fstype == FS_MSDOS,
		    "disklabel: i = MSDOS 1050624+2897920 (alias FAT32)");
		check(dl.d_partitions[2].p_offset == 0 &&
		    DL_GETPSIZE(&dl.d_partitions[2]) == TOTAL_SECTORS,
		    "disklabel: c = cały nośnik 3948544");
	}

	/* Sektory 1..31 (GRUB core.img) nie należą do żadnej nowej partycji. */
	{
		unsigned char core[512];

		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			check(pread(fd, core, sizeof core, 512) ==
			    (ssize_t)sizeof core, "odczyt: sektor 1 (GRUB)");
			close(fd);
		}
	}

	printf("PQI INFO wynik: %d/%d sprawdzeń OK\n", checks - failures,
	    checks);
	pm_disk_free(&disk);
	pm_disklist_clear(&list);
	if (failures != 0) {
		printf("TEST_USB_PQI FAIL\n");
		return 1;
	}
	printf("TEST_USB_PQI PASS\n");
	return 0;
}
