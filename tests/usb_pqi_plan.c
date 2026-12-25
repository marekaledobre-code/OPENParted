/*
 * usb_pqi_plan.c - zapisuje plan urządzenia dla testu vnd (PQI).
 *
 * Użycie (jako root, bo odczytuje surowe urządzenie):
 *   usb_pqi_plan <dysk> <plik-planu>
 *
 * Wczytuje aktualny stan dysku przez pm_device_load(), buduje tę samą
 * kolejjkę co test obrazu (DELETE -> OpenBSD+a+FFS -> FAT32+FORMAT)
 * i zapisuje plan przez pm_plan_save() wraz z odciskiem tablicy.
 * Nie wykonuje żadnego zapisu na urządzeniu.
 */
#include "pm_device.h"
#include "pm_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONT_START	2048ULL
#define CONT_SIZE	1048576ULL
#define A_START		4096ULL		/* 1 MiB after the container start */
#define A_SIZE		(CONT_START + CONT_SIZE - A_START)
#define FAT_START	1050624ULL
#define FAT_SIZE	2897920ULL

static void
op_create(PmOperation *op, PmKind level, const char *type,
    uint64_t start, uint64_t size, const char *fs, const char *parent)
{
	memset(op, 0, sizeof *op);
	op->kind = PM_OP_CREATE;
	op->level = level;
	snprintf(op->type, sizeof op->type, "%s", type);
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

int
main(int argc, char **argv)
{
	const char *device, *planpath;
	char err[512] = "";
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	size_t i;

	if (argc != 3) {
		fprintf(stderr, "usage: %s <dysk> <plan>\n", argv[0]);
		return 2;
	}
	device = argv[1];
	planpath = argv[2];
	memset(&disk, 0, sizeof disk);

	if (pm_device_load(device, &disk, err, sizeof err) != 0) {
		fprintf(stderr, "odczyt %s: %s\n", device, err);
		return 1;
	}
	if (disk.scheme != PM_SCHEME_MBR || disk.part_count != 1 ||
	    strcmp(disk.parts[0].id, "MBR 0") != 0) {
		fprintf(stderr, "nieoczekiwany stan %s (scheme=%d, części=%zu)\n",
		    device, (int)disk.scheme, disk.part_count);
		pm_disk_free(&disk);
		return 1;
	}
	printf("plan: %s MBR 0 type=0x%02x start=%llu size=%llu\n",
	    device, disk.parts[0].mbr_type,
	    (unsigned long long)pm_partition_start_lba(&disk.parts[0]),
	    (unsigned long long)pm_partition_size_lba(&disk.parts[0]));

	pm_plan_init(&plan);
	op_simple(&op, PM_OP_DELETE, "MBR 0", NULL);
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0)
		goto fail;
	op_create(&op, PM_KIND_MBR, "OpenBSD", CONT_START, CONT_SIZE, "ffs",
	    NULL);
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0)
		goto fail;
	op_create(&op, PM_KIND_LABEL, "disklabel", A_START, A_SIZE,
	    "ffs", "MBR 0");
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0)
		goto fail;
	op_simple(&op, PM_OP_FORMAT, "a", "ffs");
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0)
		goto fail;
	op_create(&op, PM_KIND_MBR, "FAT32", FAT_START, FAT_SIZE, "FAT32",
	    NULL);
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0)
		goto fail;
	op_simple(&op, PM_OP_FORMAT, "MBR 1", "FAT32");
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0)
		goto fail;

	{
		PmBackendCaps caps;

		pm_backend_caps_probe(&caps);
		caps.device_backend = 1;
		caps.device_writable = 1;
		caps.image_backend = 0;
		if (pm_plan_validate(&disk, &plan, &caps, err,
		    sizeof err) != 0) {
			fprintf(stderr, "walidacja planu: %s\n", err);
			goto fail;
		}
	}
	if (pm_plan_save(planpath, device, &disk, &plan, err,
	    sizeof err) != 0) {
		fprintf(stderr, "zapis planu: %s\n", err);
		goto fail;
	}
	for (i = 0; i < plan.count; i++)
		printf("plan: op %zu kind=%d poziom=%d cel=%s\n", i + 1,
		    (int)plan.ops[i].kind, (int)plan.ops[i].level,
		    plan.ops[i].target_id[0] ? plan.ops[i].target_id : "-");
	pm_disk_free(&disk);
	return 0;

fail:
	pm_disk_free(&disk);
	return 1;
}
