#include "pm_device.h"
#include "pm_image.h"
#include "pm_ops.h"
#include "pm_ffs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	PmDisk disk = {0};
	PmPlan plan;
	PmOperation op = {0};
	PmPartition *p;
	PmBackendCaps caps;
	char err[512] = "";
	int rc = 1;
	uint64_t target;
	size_t i;
	if ((argc == 3 || argc == 4) && strcmp(argv[1], "seed") == 0) {
		struct stat st;
		if (lstat(argv[2], &st) != 0 || !S_ISREG(st.st_mode)) return 2;
		if (pm_image_init(argv[2], PM_SCHEME_MBR, &disk, err, sizeof err) != 0) goto done;
		op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
		op.start_lba = 2048; op.size_lba = argc == 4 ? 127 * 2048 : 500 * 2048;
		snprintf(op.type, sizeof op.type, "OpenBSD");
		if (pm_op_apply_model(&disk, &op, err, sizeof err) != 0) goto done;
		if (argc == 4) disk.parts[0].size += 512;
		op.level = PM_KIND_LABEL;
		op.start_lba = argc == 4 && !strcmp(argv[3], "left") ? 64 * 2048 : 4096;
		op.size_lba = 64 * 2048;
		snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
		snprintf(op.type, sizeof op.type, "disklabel");
		snprintf(op.fs, sizeof op.fs, "ffs");
		if (pm_op_apply_model(&disk, &op, err, sizeof err) != 0) goto done;
		if (argc == 4) {
			disk.parts[0].children[0].size += 512;
			if (strcmp(argv[3], "left") && strcmp(argv[3], "right")) return 2;
			op.start_lba = !strcmp(argv[3], "left") ? 4096 : 112 * 2048;
			op.size_lba = 16 * 2048;
			snprintf(op.fs, sizeof op.fs, "swap");
			if (pm_op_apply_model(&disk, &op, err, sizeof err) != 0) goto done;
		}
		rc = pm_image_write(argv[2], &disk, err, sizeof err); goto done;
	}
	if (argc < 3 || strncmp(argv[1], "vnd", 3) || !argv[1][3]) return 2;
	for (i = 3; argv[1][i]; i++) if (argv[1][i] < '0' || argv[1][i] > '9') return 2;
	if (pm_device_load(argv[1], &disk, err, sizeof err) != 0 || disk.part_count != 1 ||
	    disk.parts[0].child_count < 1) goto done;
	p = &disk.parts[0].children[0];
	if (p->ffs_size_bytes == 0 || p->ffs_group_bytes == 0) goto done;
	printf("FFS %s partition=%llu fs=%llu group=%llu\n", p->id,
	    (unsigned long long)p->size, (unsigned long long)p->ffs_size_bytes,
	    (unsigned long long)p->ffs_group_bytes);
	if (strcmp(argv[2], "verify") == 0) {
		rc = p->ffs_size_bytes == pm_ffs_grow_size(p, p->size) ? 0 : 1;
		goto done;
	}
	if (argc != 4) return 2;
	target = (p->ffs_size_bytes / p->ffs_group_bytes + 2) * p->ffs_group_bytes;
	op.kind = strcmp(argv[2], "grow") == 0 ? PM_OP_GROWFS : PM_OP_RESIZE;
	op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = pm_partition_start_lba(p);
	op.size_lba = (target + p->ffs_group_bytes / 2) / p->sector_size;
	op.grow_fs = strcmp(argv[2], "resize") == 0;
	pm_plan_init(&plan);
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0) goto done;
	pm_backend_caps_probe(&caps); caps.device_backend = caps.device_writable = 1;
	if (pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0) goto done;
	rc = pm_plan_save(argv[3], argv[1], &disk, &plan, err, sizeof err);
 done:
	if (rc) fprintf(stderr, "FFS plan: %s\n", err);
	pm_disk_free(&disk); return rc ? 1 : 0;
}
