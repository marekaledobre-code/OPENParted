/* Private-vnd MOVE integration driver; never accepts physical device names. */
#include "pm_device.h"
#include "pm_image.h"
#include "pm_ops.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int
main(int argc, char **argv)
{
	PmDisk disk = {0};
	PmOperation op = {0};
	PmPlan plan;
	PmBackendCaps caps;
	PmPartition *p = NULL;
	char err[512] = "", *end;
	int rc = 1;
	size_t i;
	if (argc == 3 && strcmp(argv[1], "seed") == 0) {
		struct stat st;
		if (lstat(argv[2], &st) || !S_ISREG(st.st_mode)) return 2;
		if (pm_image_init(argv[2], PM_SCHEME_MBR, &disk, err, sizeof err)) goto done;
		op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
		op.start_lba = 2048; op.size_lba = 500 * 2048;
		snprintf(op.type, sizeof op.type, "OpenBSD");
		if (pm_op_apply_model(&disk, &op, err, sizeof err)) goto done;
		op.level = PM_KIND_LABEL;
		snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
		snprintf(op.type, sizeof op.type, "disklabel");
		for (i = 0; i < 3; i++) {
			op.start_lba = (i == 0 ? 16 : i == 1 ? 128 : 224) * 2048;
			op.size_lba = (i == 0 ? 64 : i == 1 ? 16 : 32) * 2048;
			snprintf(op.fs, sizeof op.fs, "%s", i == 1 ? "swap" : "ffs");
			if (pm_op_apply_model(&disk, &op, err, sizeof err)) goto done;
		}
		disk.parts[0].children[0].size += 512; /* Existing disklabels can have sector-sized tails. */
		rc = pm_image_write(argv[2], &disk, err, sizeof err); goto done;
	}
	if (argc < 3 || strncmp(argv[1], "vnd", 3) || !argv[1][3]) return 2;
	for (i = 3; argv[1][i]; i++) if (argv[1][i] < '0' || argv[1][i] > '9') return 2;
	if (pm_device_load(argv[1], &disk, err, sizeof err) || disk.part_count != 1) goto done;
	if (strcmp(argv[2], "verify") == 0) {
		assert(disk.parts[0].child_count >= 3);
		for (i = 0; i < disk.parts[0].child_count; i++) {
			p = &disk.parts[0].children[i];
			printf("%s %s start=%llu size=%llu fs=%llu\n", p->id, p->fs,
			    (unsigned long long)pm_partition_start_lba(p),
			    (unsigned long long)pm_partition_size_lba(p),
			    (unsigned long long)p->ffs_size_bytes);
			assert(strcmp(p->fs, "ffs") || p->ffs_size_bytes > 0);
		}
		rc = 0; goto done;
	}
	if (argc != 6) return 2;
	for (i = 0; i < disk.parts[0].child_count; i++)
		if (pm_label_letter(&disk.parts[0].children[i]) == argv[3][0]) p = &disk.parts[0].children[i];
	op.start_lba = strtoull(argv[4], &end, 10);
	if (*end || !op.start_lba) return 2;
	op.level = PM_KIND_LABEL;
	pm_plan_init(&plan);
	if (!strcmp(argv[2], "create")) {
		op.kind = PM_OP_CREATE; op.size_lba = 32 * 2048;
		snprintf(op.parent_id, sizeof op.parent_id, "%s", disk.parts[0].id);
		snprintf(op.type, sizeof op.type, "disklabel");
		snprintf(op.fs, sizeof op.fs, "ffs");
	} else {
		PmMoveOption opts[32];
		assert(p);
		assert(pm_move_options(&disk, p, opts, 32) > 0);
		op.kind = !strcmp(argv[2], "format") ? PM_OP_FORMAT : PM_OP_MOVE;
		snprintf(op.fs, sizeof op.fs, "%s", p->fs);
		snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
	}
	if (pm_plan_add(&plan, &op, err, sizeof err)) goto done;
	pm_backend_caps_probe(&caps); caps.device_backend = caps.device_writable = 1;
	if (pm_plan_validate(&disk, &plan, &caps, err, sizeof err)) goto done;
	rc = pm_plan_save(argv[5], argv[1], &disk, &plan, err, sizeof err);
 done:
	if (rc) fprintf(stderr, "disklabel MOVE: %s\n", err);
	pm_disk_free(&disk);
	return rc ? 1 : 0;
}
