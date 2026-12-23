/*
 * linux_ext_plan.c - plan testowy ext2/ext3/ext4 dla wolnego vnd.
 *
 * Użycie (jako root, bo odczytuje urządzenie):
 *   linux_ext_plan <dysk> <plan> build
 *   linux_ext_plan <dysk> <plan> reformat
 *
 * build:
 *   DELETE MBR 0 -> CREATE Linux ext4 512 MiB -> FORMAT ext4
 *                  -> CREATE Linux ext2  64 MiB -> FORMAT ext2
 *                  -> CREATE Linux ext3  64 MiB -> FORMAT ext3
 * reformat:
 *   FORMAT istniejącej MBR 1 jako ext4 (sąsiednie partycje bez zmian)
 *
 * Narzędzie tylko odczytuje urządzenie i zapisuje plan; nie wykonuje
 * żadnego zapisu na nośniku.
 */
#include "pm_device.h"
#include "pm_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXT4_START	2048ULL
#define EXT4_SIZE	1048576ULL	/* 512 MiB */
#define EXT2_START	1050624ULL
#define EXT2_SIZE	131072ULL	/* 64 MiB */
#define EXT3_START	1181696ULL
#define EXT3_SIZE	131072ULL	/* 64 MiB */

static void
op_create(PmOperation *op, uint64_t start, uint64_t size, const char *fs)
{
	memset(op, 0, sizeof *op);
	op->kind = PM_OP_CREATE;
	op->level = PM_KIND_MBR;
	snprintf(op->type, sizeof op->type, "Linux filesystem");
	snprintf(op->fs, sizeof op->fs, "%s", fs);
	op->start_lba = start;
	op->size_lba = size;
}

static void
op_format(PmOperation *op, const char *target, const char *fs)
{
	memset(op, 0, sizeof *op);
	op->kind = PM_OP_FORMAT;
	snprintf(op->target_id, sizeof op->target_id, "%s", target);
	snprintf(op->fs, sizeof op->fs, "%s", fs);
}

static int
add(PmPlan *plan, const PmOperation *op, char *err, size_t errlen)
{
	return pm_plan_add(plan, op, err, errlen);
}

int
main(int argc, char **argv)
{
	const char *device, *planpath, *mode;
	char err[512] = "";
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	size_t i;

	if (argc != 4) {
		fprintf(stderr, "usage: %s <dysk> <plan> build|reformat\n",
		    argv[0]);
		return 2;
	}
	device = argv[1];
	planpath = argv[2];
	mode = argv[3];
	memset(&disk, 0, sizeof disk);

	if (pm_device_load(device, &disk, err, sizeof err) != 0) {
		fprintf(stderr, "odczyt %s: %s\n", device, err);
		return 1;
	}
	printf("linux-plan: %s MBR partycji=%zu\n", device,
	    disk.part_count);
	for (i = 0; i < disk.part_count; i++) {
		printf("linux-plan:   %s type=0x%02x start=%llu size=%llu "
		    "letter=%c\n", disk.parts[i].id, disk.parts[i].mbr_type,
		    (unsigned long long)pm_partition_start_lba(
		    &disk.parts[i]),
		    (unsigned long long)pm_partition_size_lba(
		    &disk.parts[i]),
		    pm_partition_device_letter(&disk.parts[i]) != '\0' ?
		    pm_partition_device_letter(&disk.parts[i]) : '-');
	}

	pm_plan_init(&plan);
	if (strcmp(mode, "build") == 0) {
		if (disk.scheme != PM_SCHEME_MBR || disk.part_count != 1 ||
		    strcmp(disk.parts[0].id, "MBR 0") != 0) {
			fprintf(stderr,
			    "build wymaga obrazu z jedną partycją MBR 0\n");
			goto fail;
		}
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_DELETE;
		snprintf(op.target_id, sizeof op.target_id, "MBR 0");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
		op_create(&op, EXT4_START, EXT4_SIZE, "ext4");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
		op_format(&op, "MBR 0", "ext4");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
		op_create(&op, EXT2_START, EXT2_SIZE, "ext2");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
		op_format(&op, "MBR 1", "ext2");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
		op_create(&op, EXT3_START, EXT3_SIZE, "ext3");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
		op_format(&op, "MBR 2", "ext3");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
	} else if (strcmp(mode, "reformat") == 0) {
		const PmPartition *target = NULL;

		for (i = 0; i < disk.part_count; i++) {
			if (pm_partition_start_lba(&disk.parts[i]) ==
			    EXT2_START) {
				target = &disk.parts[i];
				break;
			}
		}
		if (target == NULL) {
			fprintf(stderr,
			    "reformat: brak partycji pod offsetem %llu\n",
			    (unsigned long long)EXT2_START);
			goto fail;
		}
		op_format(&op, target->id, "ext4");
		if (add(&plan, &op, err, sizeof err) != 0)
			goto fail;
	} else {
		fprintf(stderr, "nieznany tryb: %s\n", mode);
		goto fail;
	}

	pm_backend_caps_probe(&caps);
	caps.device_backend = 1;
	caps.device_writable = 1;
	caps.image_backend = 0;
	if (pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0) {
		fprintf(stderr, "walidacja planu: %s\n", err);
		goto fail;
	}
	if (pm_plan_save(planpath, device, &disk, &plan, err,
	    sizeof err) != 0) {
		fprintf(stderr, "zapis planu: %s\n", err);
		goto fail;
	}
	for (i = 0; i < plan.count; i++)
		printf("linux-plan: op %zu kind=%d target=%s fs=%s\n",
		    i + 1, (int)plan.ops[i].kind,
		    plan.ops[i].target_id[0] ? plan.ops[i].target_id : "-",
		    plan.ops[i].fs[0] ? plan.ops[i].fs : "-");
	pm_disk_free(&disk);
	return 0;

fail:
	pm_disk_free(&disk);
	return 1;
}
