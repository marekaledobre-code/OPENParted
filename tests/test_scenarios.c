/*
 * test_scenarios.c - rzeczywiste scenariusze operacji na obrazach dysków.
 *
 * Każdy scenariusz wykonuje pełny przepływ: model -> walidacja -> zapis
 * przez pm_plan_execute_image() -> ponowny odczyt -> weryfikacja. Testy
 * nie otwierają żadnego urządzenia fizycznego; pracują wyłącznie na
 * plikach obrazów w prywatnym katalogu tymczasowym.
 */
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"
#include "pm_types.h"

#include <sys/types.h>
#include <sys/disklabel.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;
static int failures;
static char workdir[256];

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond) {
		printf("SCEN OK   %s\n", msg);
	} else {
		printf("SCEN FAIL %s\n", msg);
		failures++;
	}
}

static uint64_t
mib_lba(const PmDisk *disk)
{
	uint32_t ss = disk->sector_size != 0 ? disk->sector_size : 512;

	return 1048576ULL / ss;
}

static PmPartition *
find_part_by_id(PmDisk *disk, const char *id)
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
find_part_by_name(PmDisk *disk, const char *name)
{
	size_t i;

	for (i = 0; i < disk->part_count; i++) {
		if (strcmp(disk->parts[i].name, name) == 0)
			return &disk->parts[i];
	}
	return NULL;
}

static uint64_t
file_hash(const char *path)
{
	unsigned char buf[65536];
	uint64_t h = 1469598103934665603ULL;
	int fd;
	ssize_t n;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	while ((n = read(fd, buf, sizeof buf)) > 0) {
		ssize_t i;

		for (i = 0; i < n; i++) {
			h ^= buf[i];
			h *= 1099511628211ULL;
		}
	}
	close(fd);
	return h;
}

static uint16_t
sb_le16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
sb_le32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int
ext_super_ok(const char *path, const PmPartition *part, const char *want,
    uint64_t want_blocks, char *why, size_t whylen)
{
	unsigned char sb[1024];
	uint32_t magic, log_bs, blocks_lo, blocks_hi;
	uint32_t compat, incompat, rocompat;
	uint64_t blocks;
	const char *detected;
	int fd;

	why[0] = '\0';
	if (!part->start_known) {
		snprintf(why, whylen, "brak startu partycji");
		return 0;
	}
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		snprintf(why, whylen, "open: %s", strerror(errno));
		return 0;
	}
	if (pread(fd, sb, sizeof sb, (off_t)(part->start + 1024)) !=
	    (ssize_t)sizeof sb) {
		close(fd);
		snprintf(why, whylen, "nie można odczytać superbloku");
		return 0;
	}
	close(fd);
	magic = sb_le16(sb + 56);
	if (magic != 0xEF53) {
		snprintf(why, whylen, "brak magic ext");
		return 0;
	}
	log_bs = sb_le32(sb + 24);
	if ((1024ULL << log_bs) != 4096) {
		snprintf(why, whylen, "block size != 4096");
		return 0;
	}
	blocks_lo = sb_le32(sb + 4);
	blocks_hi = sb_le32(sb + 0x150);
	blocks = (uint64_t)blocks_lo | ((uint64_t)blocks_hi << 32);
	if (blocks != want_blocks) {
		snprintf(why, whylen, "block count %llu != %llu",
		    (unsigned long long)blocks,
		    (unsigned long long)want_blocks);
		return 0;
	}
	compat = sb_le32(sb + 92);
	incompat = sb_le32(sb + 96);
	rocompat = sb_le32(sb + 100);
	if ((incompat & (0x0040U | 0x0080U | 0x0200U | 0x0400U)) != 0 ||
	    (rocompat & 0x0400U) != 0)
		detected = "ext4";
	else if ((compat & 0x0004U) != 0)
		detected = "ext3";
	else
		detected = "ext2";
	if (strcmp(detected, want) != 0) {
		snprintf(why, whylen, "typ %s != %s", detected, want);
		return 0;
	}
	return 1;
}

static int
make_raw_image(const char *path, uint64_t size_mb, unsigned char fill)
{
	unsigned char buf[65536];
	uint64_t left = size_mb * 1024ULL * 1024ULL;
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	memset(buf, fill, sizeof buf);
	while (left > 0) {
		size_t chunk = left > sizeof buf ? sizeof buf : (size_t)left;
		ssize_t w = write(fd, buf, chunk);

		if (w <= 0) {
			close(fd);
			return -1;
		}
		left -= (uint64_t)w;
	}
	if (fsync(fd) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int
make_table_image(const char *path, uint64_t size_mb, PmScheme scheme,
    PmDisk *disk, char *err, size_t errlen)
{
	if (make_raw_image(path, size_mb, 0) != 0) {
		snprintf(err, errlen, "nie można utworzyć obrazu");
		return -1;
	}
	if (pm_image_init(path, scheme, disk, err, errlen) != 0)
		return -1;
	return 0;
}

static int
apply_plan(const char *path, PmDisk *disk, const PmPlan *plan, char *err,
    size_t errlen)
{
	PmDisk out;

	memset(&out, 0, sizeof out);
	if (pm_plan_execute_image(path, disk, plan, &out, err, errlen) != 0)
		return -1;
	pm_disk_free(disk);
	*disk = out;
	return 0;
}

static int
validate(const PmDisk *disk, const PmPlan *plan, char *err, size_t errlen)
{
	PmBackendCaps caps;

	memset(&caps, 0, sizeof caps);
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	return pm_plan_validate(disk, plan, &caps, err, errlen);
}

static void
op_create(PmOperation *op, PmKind level, const char *type, const char *name,
    uint64_t start, uint64_t size, const char *fs)
{
	memset(op, 0, sizeof *op);
	op->kind = PM_OP_CREATE;
	op->level = level;
	snprintf(op->type, sizeof op->type, "%s", type);
	snprintf(op->name, sizeof op->name, "%s", name);
	snprintf(op->fs, sizeof op->fs, "%s", fs != NULL ? fs : "");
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

static void
scenario_gpt_create_format_resize_delete(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmFreeRegion fr;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;
	uint64_t ms;

	snprintf(path, sizeof path, "%s/gpt.img", workdir);
	if (make_table_image(path, 128, PM_SCHEME_GPT, &disk, err,
	    sizeof err) != 0) {
		check(0, "GPT: utworzenie obrazu");
		return;
	}
	ms = mib_lba(&disk);
	check(pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) == 0,
	    "GPT: znaleziono wolne miejsce");

	/* CREATE + APPLY + ponowny odczyt. */
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_GPT, "EFI Sys", "scen1", fr.start_lba,
	    32 * ms, "FAT");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "GPT: dodano CREATE do planu");
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "GPT: walidacja CREATE");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "GPT: APPLY CREATE i ponowny odczyt");
	p = find_part_by_name(&disk, "scen1");
	check(p != NULL && p->start == fr.start_lba * 512 &&
	    p->size == 32 * ms * 512,
	    "GPT: nowa partycja ma właściwe granice");
	check(p != NULL && p->index == 1, "GPT: nowa partycja w slocie 1");

	/* RESIZE grow. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_RESIZE, p->id, NULL);
	op.size_lba = 48 * ms;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "GPT: dodano RESIZE grow");
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "GPT: walidacja RESIZE grow");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "GPT: APPLY RESIZE grow");
	p = find_part_by_name(&disk, "scen1");
	check(p != NULL && p->size == 48 * ms * 512 &&
	    p->start == fr.start_lba * 512,
	    "GPT: RESIZE zachował start i zmienił koniec");

	/* FORMAT FAT + APPLY + sprawdzenie systemu plików. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_FORMAT, p->id, "FAT");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "GPT: dodano FORMAT FAT");
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "GPT: walidacja FORMAT FAT");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "GPT: APPLY FORMAT FAT");
	p = find_part_by_name(&disk, "scen1");
	{
		char fsdet[32] = "";

		if (p != NULL)
			pm_image_probe_fs(path, p, fsdet, sizeof fsdet);
		check(p != NULL && strcmp(fsdet, "FAT") == 0,
		    "GPT: FAT obecny po ponownym odczycie");
	}

	/* Druga partycja + FORMAT ffs. */
	check(pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) == 0,
	    "GPT: wolne miejsce po pierwszej partycji");
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_GPT, "Linux", "scen2", fr.start_lba,
	    32 * ms, "ffs");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "GPT: dodano CREATE drugiej partycji");
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "GPT: walidacja drugiej partycji");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "GPT: APPLY CREATE drugiej partycji");
	p = find_part_by_name(&disk, "scen2");
	check(p != NULL && p->index == 2, "GPT: druga partycja w slocie 2");
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_FORMAT, p->id, "ffs");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "GPT: dodano FORMAT ffs");
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "GPT: walidacja FORMAT ffs");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "GPT: APPLY FORMAT ffs");
	p = find_part_by_name(&disk, "scen2");
	{
		char fsdet[32] = "";

		if (p != NULL)
			pm_image_probe_fs(path, p, fsdet, sizeof fsdet);
		check(p != NULL && strcmp(fsdet, "ffs") == 0,
		    "GPT: FFS obecny po ponownym odczycie");
	}
	{
		char err2[512];
		PmPartition *pp = find_part_by_name(&disk, "scen2");

		pm_plan_init(&plan);
		op_simple(&op, PM_OP_RESIZE, pp != NULL ? pp->id : "GPT 2",
		    NULL);
		op.size_lba = 16 * ms;
		(void)pm_plan_add(&plan, &op, err2, sizeof err2);
		check(validate(&disk, &plan, err2, sizeof err2) != 0 &&
		    (strstr(err2, "Zmniejszanie") != NULL ||
		    strstr(err2, "zmniejszanie") != NULL),
		    "GPT: odrzucono zmniejszanie partycji z FFS");
	}

	/* DELETE + APPLY + potwierdzenie usunięcia. */
	p = find_part_by_name(&disk, "scen1");
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, p->id, NULL);
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "GPT: dodano DELETE");
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "GPT: walidacja DELETE");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "GPT: APPLY DELETE");
	check(find_part_by_name(&disk, "scen1") == NULL &&
	    find_part_by_name(&disk, "scen2") != NULL,
	    "GPT: DELETE usunął właściwą partycję");
	pm_disk_free(&disk);
}

static void
scenario_mbr_sequence(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmFreeRegion fr;
	PmPlan plan;
	PmOperation op;
	PmPartition *p0, *p1, *pn;
	uint64_t ms, start0;

	snprintf(path, sizeof path, "%s/mbr.img", workdir);
	if (make_table_image(path, 128, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "MBR: utworzenie obrazu");
		return;
	}
	ms = mib_lba(&disk);
	check(pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) == 0,
	    "MBR: wolne miejsce");
	start0 = fr.start_lba;

	/* Dwie partycje, sloty 0 i 1. */
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_MBR, "FAT32", "old0", start0, 16 * ms, "");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_MBR, "FAT32", "old1", start0 + 32 * ms,
	    16 * ms, "");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "MBR: walidacja dwóch partycji");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "MBR: APPLY dwóch partycji");
	p0 = find_part_by_id(&disk, "MBR 0");
	p1 = find_part_by_id(&disk, "MBR 1");
	check(p0 != NULL && p0->index == 0 && p1 != NULL && p1->index == 1,
	    "MBR: sloty 0 i 1 zachowane");
	if (p0 == NULL || p1 == NULL) {
		pm_disk_free(&disk);
		return;
	}

	/* DELETE -> CREATE -> FORMAT w jednym planie. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, p0->id, NULL);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_MBR, "FAT32", "new0", start0, 24 * ms,
	    "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_FORMAT, "MBR 0", "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "MBR: walidacja DELETE->CREATE->FORMAT");
	{
		int arc = apply_plan(path, &disk, &plan, err, sizeof err);

		if (arc != 0)
			printf("SCEN INFO APPLY MBR: %s\n", err);
		check(arc == 0,
		    "MBR: APPLY sekwencji DELETE->CREATE->FORMAT");
	}
	pn = find_part_by_id(&disk, "MBR 0");
	p1 = find_part_by_id(&disk, "MBR 1");
	check(disk.part_count == 2 && pn != NULL &&
	    pn->start == start0 * 512 && pn->size == 24 * ms * 512,
	    "MBR: stara partycja usunięta i zastąpiona nową");
	check(pn != NULL && pn->index == 0,
	    "MBR: nowa partycja odzyskała slot 0");
	check(p1 != NULL && p1->index == 1,
	    "MBR: sąsiednia partycja zachowała slot 1");
	{
		char fsdet[32] = "";

		if (pn != NULL)
			pm_image_probe_fs(path, pn, fsdet, sizeof fsdet);
		check(pn != NULL && strcmp(fsdet, "FAT") == 0,
		    "MBR: FAT zapisany w sekwencji");
	}

	/* Bezpieczne zmniejszanie partycji bez FS. */
	pn = find_part_by_id(&disk, "MBR 0");
	if (pn == NULL) {
		check(0, "MBR: brak partycji do zmniejszenia");
		pm_disk_free(&disk);
		return;
	}
	snprintf(pn->fs, sizeof pn->fs, "swap");
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_RESIZE, pn->id, NULL);
	op.size_lba = 8 * ms;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "MBR: walidacja zmniejszenia partycji bez FS");
	{
		uint64_t before = file_hash(path);
		check(apply_plan(path, &disk, &plan, err, sizeof err) != 0,
		    "MBR: odmowa przycięcia FAT ukrytego przez pole swap");
		check(file_hash(path) == before,
		    "MBR: odrzucona operacja zachowała wszystkie bajty obrazu");
	}

	pm_disk_free(&disk);
}

static void
scenario_errors(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmFreeRegion fr;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;
	uint64_t ms, before;

	snprintf(path, sizeof path, "%s/errors.img", workdir);
	if (make_table_image(path, 128, PM_SCHEME_GPT, &disk, err,
	    sizeof err) != 0) {
		check(0, "ERR: utworzenie obrazu");
		return;
	}
	ms = mib_lba(&disk);
	(void)pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err);
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_GPT, "EFI Sys", "base", fr.start_lba,
	    16 * ms, "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	(void)apply_plan(path, &disk, &plan, err, sizeof err);
	p = find_part_by_name(&disk, "base");
	if (p == NULL) {
		check(0, "ERR: brak partycji bazowej");
		pm_disk_free(&disk);
		return;
	}
	before = file_hash(path);

	/* Nachodząca partycja. */
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_GPT, "EFI Sys", "overlap", fr.start_lba,
	    16 * ms, "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) != 0,
	    "ERR: odrzucono CREATE nachodzący na istniejący");
	check(file_hash(path) == before, "ERR: odrzucenie nie zmieniło obrazu");

	/* Niewyrównana partycja. */
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_GPT, "EFI Sys", "unaligned",
	    fr.start_lba + 1, 16 * ms, "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) != 0,
	    "ERR: odrzucono CREATE bez wyrównania");

	/* DELETE nieistniejącej. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, "GPT 99", NULL);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) != 0,
	    "ERR: odrzucono DELETE nieistniejącej partycji");

	/* Podwójny DELETE. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, p->id, NULL);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) != 0,
	    "ERR: odrzucono podwójny DELETE");

	/* Nieobsługiwany FS. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_FORMAT, p->id, "ZFS");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) != 0,
	    "ERR: odrzucono nieobsługiwany system plików");

	/* INIT na dysku z partycjami jest dozwolony (zastępuje model). */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_INIT_TABLE;
	op.level = PM_KIND_MBR;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "ERR: INIT na dysku z partycjami jest dozwolony");
	check(file_hash(path) == before, "ERR: brak zapisu po błędach");
	pm_disk_free(&disk);
}

static void
scenario_atomic_failure(void)
{
	char dir[512], path[512], err[512];
	char cwd[512];
	PmDisk disk;
	PmFreeRegion fr;
	PmPlan plan;
	PmOperation op;
	uint64_t before;
	mode_t oldmode;
	int rc;

	snprintf(dir, sizeof dir, "%s/atomic", workdir);
	if (mkdir(dir, 0700) != 0) {
		check(0, "ATOM: katalog roboczy");
		return;
	}
	snprintf(path, sizeof path, "%s/img", dir);
	if (make_table_image(path, 64, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "ATOM: obraz");
		return;
	}
	if (pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) != 0) {
		check(0, "ATOM: wolne miejsce");
		pm_disk_free(&disk);
		return;
	}
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_MBR, "FAT32", "atom", fr.start_lba,
	    16 * mib_lba(&disk), "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "ATOM: plan poprawny przed wymuszoną awarią");
	before = file_hash(path);
	oldmode = umask(0);
	(void)oldmode;
	check(chmod(dir, 0500) == 0, "ATOM: katalog tylko do odczytu");
	rc = apply_plan(path, &disk, &plan, err, sizeof err);
	(void)chmod(dir, 0700);
	check(rc != 0, "ATOM: zapis przerwany przy braku prawa zapisu");
	check(file_hash(path) == before,
	    "ATOM: obraz oryginalny niezmieniony po przerwaniu");
	(void)cwd;
	pm_disk_free(&disk);
}

static void
scenario_data_preservation(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmFreeRegion fr;
	PmPlan plan;
	PmOperation op;
	unsigned char sec[512];
	uint64_t off;
	int fd, ok;

	snprintf(path, sizeof path, "%s/data.img", workdir);
	if (make_raw_image(path, 64, 0x5A) != 0) {
		check(0, "DATA: obraz wypełniony wzorcem");
		return;
	}
	if (pm_image_init(path, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "DATA: inicjalizacja MBR");
		return;
	}
	(void)pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err);
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_MBR, "FAT32", "keep", fr.start_lba,
	    16 * mib_lba(&disk), "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "DATA: APPLY CREATE");
	fd = open(path, O_RDONLY);
	ok = 1;
	if (fd < 0) {
		ok = 0;
	} else {
		off = (fr.start_lba + 4096) * 512;
		if (pread(fd, sec, sizeof sec, (off_t)off) !=
		    (ssize_t)sizeof sec) {
			ok = 0;
		} else {
			size_t i;

			for (i = 0; i < sizeof sec; i++) {
				if (sec[i] != 0x5A) {
					ok = 0;
					break;
				}
			}
		}
		if (ok && pread(fd, sec, sizeof sec, 512) ==
		    (ssize_t)sizeof sec) {
			size_t i;

			for (i = 0; i < sizeof sec; i++) {
				if (sec[i] != 0x5A) {
					ok = 0;
					break;
				}
			}
		}
		close(fd);
	}
	check(ok, "DATA: bajty poza tablicą pozostały nietknięte");
	pm_disk_free(&disk);
}

static void
scenario_init_table(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmDisk out;

	snprintf(path, sizeof path, "%s/blank.img", workdir);
	if (make_raw_image(path, 64, 0) != 0) {
		check(0, "INIT: obraz bez tablicy");
		return;
	}
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "blank.img");
	disk.sector_size = 512;
	disk.total_sectors = 64 * 2048;
	disk.size = 64ULL * 1024 * 1024;
	disk.size_known = 1;
	disk.scheme = PM_SCHEME_NONE;
	disk.write_allowed = 1;
	pm_disk_finalize_geometry(&disk);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_INIT_TABLE;
	op.level = PM_KIND_GPT;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "INIT: walidacja utworzenia GPT na pustym obrazie");
	memset(&out, 0, sizeof out);
	if (pm_plan_execute_image(path, &disk, &plan, &out, err,
	    sizeof err) != 0) {
		check(0, "INIT: APPLY utworzenia GPT");
		pm_disk_free(&disk);
		return;
	}
	check(out.scheme == PM_SCHEME_GPT && out.part_count == 0,
	    "INIT: GPT utworzone i odczytane ponownie");
	pm_disk_free(&out);
	pm_disk_free(&disk);
}

static void
scenario_mbr_format(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmFreeRegion fr;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;

	snprintf(path, sizeof path, "%s/mbrfat.img", workdir);
	if (make_table_image(path, 64, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "MBRFAT: obraz");
		return;
	}
	(void)pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err);
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_MBR, "FAT32", "fat", fr.start_lba,
	    16 * mib_lba(&disk), "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "MBRFAT: APPLY CREATE");
	p = find_part_by_id(&disk, "MBR 0");
	if (p == NULL) {
		check(0, "MBRFAT: brak partycji po CREATE");
		pm_disk_free(&disk);
		return;
	}
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_FORMAT, p->id, "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "MBRFAT: walidacja FORMAT na partycji MBR");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "MBRFAT: APPLY FORMAT na partycji MBR");
	p = find_part_by_id(&disk, "MBR 0");
	{
		char fsdet[32] = "";

		if (p != NULL)
			pm_image_probe_fs(path, p, fsdet, sizeof fsdet);
		check(p != NULL && strcmp(fsdet, "FAT") == 0,
		    "MBRFAT: FAT zapisany na partycji MBR");
	}
	pm_disk_free(&disk);
}

/*
 * Zależna sekwencja na prawdziwym układzie GPT + disklabel:
 *   CREATE kontenera OpenBSD -> CREATE partycji a -> FORMAT w JEDNYM planie,
 *   potem DELETE a -> CREATE a -> FORMAT w jednym planie,
 *   potem CREATE b + FORMAT, a na końcu DELETE b -> RESIZE a -> FORMAT.
 * Sprawdza też, że dane poza obszarem zmian pozostają nietknięte.
 */
static void
scenario_dependent_chain(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmFreeRegion fr;
	PmPlan plan;
	PmOperation op;
	PmPartition *cont, *a, *b;
	uint64_t ms, cstart, csize, astart, asize, bstart, bsize;
	uint64_t marker_off = 0;
	unsigned char marker[64], readback[64];
	int fd, i;

	snprintf(path, sizeof path, "%s/dependent.img", workdir);
	if (make_table_image(path, 128, PM_SCHEME_GPT, &disk, err,
	    sizeof err) != 0) {
		check(0, "DEP: utworzenie obrazu GPT");
		return;
	}
	ms = mib_lba(&disk);
	if (pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) != 0 ||
	    fr.size_lba < 80 * ms) {
		check(0, "DEP: za mało wolnego miejsca");
		pm_disk_free(&disk);
		return;
	}
	cstart = fr.start_lba;
	csize = 64 * ms;
	astart = pm_align_up(cstart + 1, ms);
	asize = 32 * ms;
	bstart = astart + asize;
	bsize = 16 * ms;

	/* Marker daleko poza planowanymi partycjami (ostatnie 2 MiB). */
	marker_off = disk.size - 2 * 1048576ULL;
	for (i = 0; i < (int)sizeof marker; i++)
		marker[i] = (unsigned char)(0xA0 + (i & 0x0f));
	fd = open(path, O_RDWR);
	check(fd >= 0 && pwrite(fd, marker, sizeof marker,
	    (off_t)marker_off) == (ssize_t)sizeof marker,
	    "DEP: zapisano marker kontrolny poza obszarem zmian");
	if (fd >= 0)
		close(fd);

	/* JEDEN plan: kontener OpenBSD + partycja a + FORMAT ffs. */
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_GPT, "OpenBSD", "depcont", cstart, csize, "");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", astart, asize, "ffs");
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	op.start_lba = astart;
	op.size_lba = asize;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_FORMAT, "a", "ffs");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "DEP: walidacja CREATE kontenera + partycji a + FORMAT");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "DEP: APPLY całego łańcucha CREATE+FORMAT");
	cont = find_part_by_id(&disk, "GPT 1");
	a = find_part_by_id(&disk, "a");
	check(cont != NULL && cont->child_count == 1 && a != NULL,
	    "DEP: kontener i partycja a po ponownym odczycie");
	{
		char fsdet[32] = "";

		if (a != NULL)
			pm_image_probe_fs(path, a, fsdet, sizeof fsdet);
		check(a != NULL && strcmp(fsdet, "ffs") == 0,
		    "DEP: FFS zapisany w pierwszym łańcuchu");
	}
	{
		unsigned char lb[4];
		uint64_t off = pm_disklabel_offset_for(cont);

		fd = open(path, O_RDONLY);
		check(fd >= 0 && pread(fd, lb, sizeof lb, (off_t)off) ==
		    (ssize_t)sizeof lb && lb[0] == 0x57 && lb[1] == 0x45 &&
		    lb[2] == 0x56 && lb[3] == 0x82,
		    "DEP: binarny disklabel obecny w kontenerze");
		if (fd >= 0)
			close(fd);
	}

	/* DELETE a -> CREATE a -> FORMAT FAT w jednym planie. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, "a", NULL);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", astart, asize, "FAT");
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_FORMAT, "a", "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "DEP: walidacja DELETE->CREATE->FORMAT");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "DEP: APPLY DELETE->CREATE->FORMAT");
	a = find_part_by_id(&disk, "a");
	{
		char fsdet[32] = "";

		if (a != NULL)
			pm_image_probe_fs(path, a, fsdet, sizeof fsdet);
		check(a != NULL && strcmp(fsdet, "FAT") == 0,
		    "DEP: nowy FAT w miejsce usuniętej partycji");
	}

	/* CREATE b + FORMAT w jednym planie. */
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", bstart, bsize, "FAT");
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_FORMAT, "b", "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "DEP: walidacja CREATE b + FORMAT");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "DEP: APPLY CREATE b + FORMAT");
	b = find_part_by_id(&disk, "b");
	check(b != NULL && pm_partition_start_lba(b) == bstart &&
	    pm_partition_size_lba(b) == bsize,
	    "DEP: partycja b na właściwym miejscu");

	/* DELETE b -> RESIZE a do 48 MiB -> FORMAT a w jednym planie. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, "b", NULL);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_RESIZE, "a", NULL);
	op.size_lba = 48 * ms;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_FORMAT, "a", "ffs");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "DEP: walidacja DELETE->RESIZE->FORMAT");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "DEP: APPLY DELETE->RESIZE->FORMAT");
	a = find_part_by_id(&disk, "a");
	b = find_part_by_id(&disk, "b");
	check(a != NULL && pm_partition_size_lba(a) == 48 * ms &&
	    pm_partition_start_lba(a) == astart,
	    "DEP: partycja a powiększona do 48 MiB");
	check(b == NULL, "DEP: partycja b usunięta");
	{
		char fsdet[32] = "";

		if (a != NULL)
			pm_image_probe_fs(path, a, fsdet, sizeof fsdet);
		check(a != NULL && strcmp(fsdet, "ffs") == 0,
		    "DEP: FFS po końcowym RESIZE+FORMAT");
	}

	/* Dane poza planem bez zmian. */
	{
		int same = 0;

		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			same = pread(fd, readback, sizeof readback,
			    (off_t)marker_off) == (ssize_t)sizeof readback &&
			    memcmp(marker, readback, sizeof marker) == 0;
			close(fd);
		}
		check(same, "DEP: dane poza obszarem zmian nietknięte");
	}

	/* Błędny plan zależny: FORMAT nieistniejącej partycji. */
	{
		uint64_t before_hash = file_hash(path);

		pm_plan_init(&plan);
		op_simple(&op, PM_OP_DELETE, "a", NULL);
		(void)pm_plan_add(&plan, &op, err, sizeof err);
		op_simple(&op, PM_OP_FORMAT, "a", "FAT");
		(void)pm_plan_add(&plan, &op, err, sizeof err);
		check(validate(&disk, &plan, err, sizeof err) != 0,
		    "DEP: odrzucono FORMAT partycji usuniętej wcześniej");
		check(file_hash(path) == before_hash,
		    "DEP: obraz niezmieniony po błędnym planie");
	}
	pm_disk_free(&disk);
}

/*
 * Przykład A: zmniejszenie obsługiwanej partycji swap w disklablu ->
 * utworzenie nowej partycji w odzyskanym miejscu -> FORMAT, wszystko
 * w jednej kolejce. FFS/FAT nie są zmniejszane, bo OpenBSD nie ma
 * bezpiecznego narzędzia do shrinku tych systemów.
 */
static void
scenario_shrink_create(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmFreeRegion fr;
	PmPartition *cont, *swap, *newpart;
	uint64_t ms, cstart, csize, astart, bstart;

	snprintf(path, sizeof path, "%s/shrink.img", workdir);
	if (make_table_image(path, 128, PM_SCHEME_GPT, &disk, err,
	    sizeof err) != 0) {
		check(0, "SHRINK: utworzenie obrazu GPT");
		return;
	}
	ms = mib_lba(&disk);
	if (pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) != 0 ||
	    fr.size_lba < 80 * ms) {
		check(0, "SHRINK: za mało miejsca");
		pm_disk_free(&disk);
		return;
	}
	cstart = fr.start_lba;
	csize = 64 * ms;
	astart = pm_align_up(cstart + 1, ms);
	bstart = astart + 16 * ms;

	/* Kontener OpenBSD + partycja a (ffs) + partycja b (swap). */
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_GPT, "OpenBSD", "shrinkcont", cstart,
	    csize, "");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", astart, 16 * ms,
	    "ffs");
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", bstart, 16 * ms,
	    "swap");
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_FORMAT, "a", "ffs");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "SHRINK: walidacja kontenera z a=ffs i b=swap");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "SHRINK: APPLY kontenera z a=ffs i b=swap");
	cont = find_part_by_id(&disk, "GPT 1");
	swap = find_part_by_id(&disk, "b");
	check(cont != NULL && swap != NULL &&
	    pm_partition_size_lba(swap) == 16 * ms &&
	    strcmp(swap->fs, "swap") == 0,
	    "SHRINK: partycja b rozpoznana jako swap 16 MiB");

	/* RESIZE b 16 -> 8 MiB, nowa partycja c w odzyskanym miejscu. */
	pm_plan_init(&plan);
	op_simple(&op, PM_OP_RESIZE, "b", NULL);
	op.size_lba = 8 * ms;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", bstart + 8 * ms,
	    8 * ms, "FAT");
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_FORMAT, "d", "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	{
		int vrc = validate(&disk, &plan, err, sizeof err);

		if (vrc != 0)
			printf("SCEN INFO SHRINK validate: %s\n", err);
		check(vrc == 0,
		    "SHRINK: walidacja RESIZE swap->CREATE->FORMAT");
	}
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "SHRINK: APPLY RESIZE swap->CREATE->FORMAT");
	swap = find_part_by_id(&disk, "b");
	newpart = find_part_by_id(&disk, "d");
	check(swap != NULL && pm_partition_size_lba(swap) == 8 * ms,
	    "SHRINK: swap zmniejszony do 8 MiB");
	check(newpart != NULL &&
	    pm_partition_start_lba(newpart) == bstart + 8 * ms &&
	    pm_partition_size_lba(newpart) == 8 * ms,
	    "SHRINK: nowa partycja w odzyskanym miejscu");
	{
		char fsdet[32] = "";

		if (newpart != NULL)
			pm_image_probe_fs(path, newpart, fsdet,
			    sizeof fsdet);
		check(newpart != NULL && strcmp(fsdet, "FAT") == 0,
		    "SHRINK: FAT zapisany na nowej partycji");
	}
	pm_disk_free(&disk);
}

/* CREATE trzech partycji i FORMAT każdej w jednej kolejce. */
static void
scenario_multi_create(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmFreeRegion fr;
	uint64_t ms, start;
	int i;
	const char *names[] = { "multi0", "multi1", "multi2" };

	snprintf(path, sizeof path, "%s/multi.img", workdir);
	if (make_table_image(path, 96, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "MULTI: utworzenie obrazu MBR");
		return;
	}
	ms = mib_lba(&disk);
	if (pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) != 0 ||
	    fr.size_lba < 36 * ms) {
		check(0, "MULTI: za mało miejsca");
		pm_disk_free(&disk);
		return;
	}
	start = fr.start_lba;
	pm_plan_init(&plan);
	for (i = 0; i < 3; i++) {
		op_create(&op, PM_KIND_MBR, "FAT32", names[i],
		    start + (uint64_t)i * 12 * ms, 8 * ms, "FAT");
		(void)pm_plan_add(&plan, &op, err, sizeof err);
		snprintf(op.target_id, sizeof op.target_id, "MBR %d", i);
		op.kind = PM_OP_FORMAT;
		op.level = PM_KIND_MBR;
		snprintf(op.fs, sizeof op.fs, "FAT");
		(void)pm_plan_add(&plan, &op, err, sizeof err);
	}
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "MULTI: walidacja trzech CREATE+FORMAT");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "MULTI: APPLY trzech CREATE+FORMAT w jednej kolejce");
	check(disk.part_count == 3, "MULTI: trzy partycje po odczycie");
	for (i = 0; i < 3; i++) {
		char id[PM_NAME_LEN];
		PmPartition *p;
		char fsdet[32] = "";

		snprintf(id, sizeof id, "MBR %d", i);
		p = find_part_by_id(&disk, id);
		if (p != NULL)
			pm_image_probe_fs(path, p, fsdet, sizeof fsdet);
		check(p != NULL && strcmp(fsdet, "FAT") == 0,
		    "MULTI: FAT na każdej z trzech partycji");
	}
	pm_disk_free(&disk);
}

/*
 * Usunięcie ostatnich partycji a-p musi nadpisać sektor disklabel pustą
 * etykietą. Wcześniej model zerował has_label, zapis pomijał etykietę,
 * a jądro nadal widziało usunięte wpisy.
 */
static void
scenario_delete_last_label(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmPartition *cont;
	struct disklabel dl;
	uint64_t ms, cstart, csize, astart, asize, bstart, bsize;
	int fd;

	snprintf(path, sizeof path, "%s/lastlabel.img", workdir);
	if (make_table_image(path, 64, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "LASTLABEL: utworzenie obrazu MBR");
		return;
	}
	ms = mib_lba(&disk);
	cstart = 2048;
	csize = 16 * ms;
	astart = pm_align_up(cstart + 2, ms);
	asize = 4 * ms;
	bstart = astart + asize;
	bsize = 4 * ms;

	pm_plan_init(&plan);
	op_create(&op, PM_KIND_MBR, "OpenBSD", "", cstart, csize, "");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", astart, asize, "ffs");
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_create(&op, PM_KIND_LABEL, "disklabel", "", bstart, bsize, "ffs");
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	for (uint64_t sector = 0; sector < 2; sector++) {
		plan.ops[1].start_lba = cstart + sector;
		check(validate(&disk, &plan, err, sizeof err) != 0,
		    "LASTLABEL: odrzucono zajęcie sektora startowego lub disklabel");
	}
	plan.ops[1].start_lba = astart;
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "LASTLABEL: walidacja kontenera z dwiema partycjami");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "LASTLABEL: APPLY kontenera z dwiema partycjami");
	cont = find_part_by_id(&disk, "MBR 0");
	check(cont != NULL && cont->child_count == 2 &&
	    find_part_by_id(&disk, "a") != NULL &&
	    find_part_by_id(&disk, "b") != NULL,
	    "LASTLABEL: obie partycje a i b po odczycie");

	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, "a", NULL);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	op_simple(&op, PM_OP_DELETE, "b", NULL);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "LASTLABEL: walidacja DELETE obu partycji");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "LASTLABEL: APPLY DELETE obu partycji");
	cont = find_part_by_id(&disk, "MBR 0");
	check(cont != NULL && cont->child_count == 0 &&
	    find_part_by_id(&disk, "a") == NULL &&
	    find_part_by_id(&disk, "b") == NULL,
	    "LASTLABEL: po odczycie nie ma usuniętych partycji");
	check(cont != NULL && cont->has_label == 1,
	    "LASTLABEL: kontener nadal ma pustą etykietę");

	if (cont != NULL) {
		uint64_t off = pm_disklabel_offset_for(cont);

		memset(&dl, 0, sizeof dl);
		fd = open(path, O_RDONLY);
		check(fd >= 0 && pread(fd, &dl, sizeof dl,
		    (off_t)off) == (ssize_t)sizeof dl,
		    "LASTLABEL: odczyt sektora etykiety");
		if (fd >= 0)
			close(fd);
		check(dl.d_magic == DISKMAGIC &&
		    dl.d_magic2 == DISKMAGIC,
		    "LASTLABEL: etykieta ma poprawny magic");
		check(dl.d_partitions[0].p_size == 0 &&
		    dl.d_partitions[1].p_size == 0 &&
		    dl.d_partitions[0].p_fstype == FS_UNUSED &&
		    dl.d_partitions[1].p_fstype == FS_UNUSED,
		    "LASTLABEL: stare wpisy a/b wyzerowane na nośniku");
	}
	pm_disk_free(&disk);
}

/*
 * INIT nowej tablicy na dysku, który już ma partycje, musi działać w
 * jednej kolejce i zastąpić cały model.
 */
static void
scenario_init_existing_table(void)
{
	char path[512], err[512];
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmFreeRegion fr;
	uint64_t ms;

	snprintf(path, sizeof path, "%s/init-existing.img", workdir);
	if (make_table_image(path, 128, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "INITEX: utworzenie obrazu MBR");
		return;
	}
	ms = mib_lba(&disk);
	if (pm_plan_largest_free(&disk, NULL, &fr, err, sizeof err) != 0) {
		check(0, "INITEX: brak wolnego miejsca");
		pm_disk_free(&disk);
		return;
	}
	pm_plan_init(&plan);
	op_create(&op, PM_KIND_MBR, "FAT32", "init", fr.start_lba,
	    8 * ms, "FAT");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0 &&
	    disk.part_count == 1,
	    "INITEX: obraz ma partycję przed INIT");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_INIT_TABLE;
	op.level = PM_KIND_GPT;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "INITEX: walidacja INIT GPT na istniejącej tablicy");
	check(apply_plan(path, &disk, &plan, err, sizeof err) == 0,
	    "INITEX: APPLY INIT GPT");
	check(disk.scheme == PM_SCHEME_GPT && disk.part_count == 0,
	    "INITEX: po odczycie nowa pusta tablica GPT");
	pm_disk_free(&disk);
}

/*
 * Linux ext2/ext3/ext4 na obrazie: CREATE kilku partycji i FORMAT w jednej
 * kolejce. Sprawdza sygnaturę, typ i dokładną geometrię superbloku.
 */
static void
scenario_linux_ext(void)
{
	char path[512], err[512], why[256];
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;
	uint64_t starts[3] = { 2048, 1050624, 1181696 };
	uint64_t sizes[3] = { 1048576, 131072, 131072 };
	const char *fs[3] = { "ext4", "ext2", "ext3" };
	uint64_t blocks[3] = { 131072, 16384, 16384 };
	char fsdet[32];
	int i;

	if (!pm_fs_available("ext2", 1) || !pm_fs_available("ext3", 1) ||
	    !pm_fs_available("ext4", 1)) {
		check(0, "LINUX-EXT: brak narzędzi mkfs.extN");
		return;
	}
	snprintf(path, sizeof path, "%s/linux-ext.img", workdir);
	if (make_table_image(path, 768, PM_SCHEME_MBR, &disk, err,
	    sizeof err) != 0) {
		check(0, "LINUX-EXT: utworzenie obrazu MBR");
		return;
	}
	pm_plan_init(&plan);
	for (i = 0; i < 3; i++) {
		op_create(&op, PM_KIND_MBR, "Linux filesystem", "",
		    starts[i], sizes[i], fs[i]);
		(void)pm_plan_add(&plan, &op, err, sizeof err);
		op_simple(&op, PM_OP_FORMAT, i == 0 ? "MBR 0" :
		    i == 1 ? "MBR 1" : "MBR 2", fs[i]);
		(void)pm_plan_add(&plan, &op, err, sizeof err);
	}
	check(validate(&disk, &plan, err, sizeof err) == 0,
	    "LINUX-EXT: walidacja CREATE+FORMAT ext2/ext3/ext4");
	{
		int arc = apply_plan(path, &disk, &plan, err, sizeof err);

		if (arc != 0)
			printf("SCEN INFO   LINUX-EXT apply: %s\n", err);
		check(arc == 0, "LINUX-EXT: APPLY trzech systemów ext");
	}
	check(disk.part_count == 3, "LINUX-EXT: trzy partycje po odczycie");
	for (i = 0; i < 3; i++) {
		char id[16];
		char msg[128];

		snprintf(id, sizeof id, "MBR %d", i);
		p = find_part_by_id(&disk, id);
		check(p != NULL && p->mbr_type == 0x83 &&
		    pm_partition_start_lba(p) == starts[i] &&
		    pm_partition_size_lba(p) == sizes[i],
		    i == 0 ? "LINUX-EXT: MBR 0 Linux 512 MiB" :
		    i == 1 ? "LINUX-EXT: MBR 1 Linux 64 MiB" :
		    "LINUX-EXT: MBR 2 Linux 64 MiB");
		fsdet[0] = '\0';
		if (p != NULL)
			pm_image_probe_fs(path, p, fsdet, sizeof fsdet);
		snprintf(msg, sizeof msg, "LINUX-EXT: %s rozpoznany", fs[i]);
		check(p != NULL && strcmp(fsdet, fs[i]) == 0, msg);
		why[0] = '\0';
		snprintf(msg, sizeof msg,
		    "LINUX-EXT: %s superblock i geometria", fs[i]);
		if (p != NULL && ext_super_ok(path, p, fs[i], blocks[i],
		    why, sizeof why))
			check(1, msg);
		else {
			printf("SCEN INFO   %s: %s\n", msg, why);
			check(0, msg);
		}
	}
	pm_disk_free(&disk);
}

int
main(void)
{
	char tmpl[] = "/tmp/pm-scen.XXXXXX";

	if (mkdtemp(tmpl) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(workdir, sizeof workdir, "%s", tmpl);

	scenario_gpt_create_format_resize_delete();
	scenario_mbr_sequence();
	scenario_errors();
	scenario_atomic_failure();
	scenario_data_preservation();
	scenario_init_table();
	scenario_mbr_format();
	scenario_dependent_chain();
	scenario_shrink_create();
	scenario_multi_create();
	scenario_delete_last_label();
	scenario_init_existing_table();
	scenario_linux_ext();

	/* Sprzątanie. */
	{
		char cmd[512];

		snprintf(cmd, sizeof cmd, "rm -rf '%s'", workdir);
		(void)system(cmd);
	}
	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_SCENARIOS FAIL\n");
		return 1;
	}
	printf("TEST_SCENARIOS PASS\n");
	return 0;
}
