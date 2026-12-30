
#include "pm_device.h"
#include "pm_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Test-only plan writer: refuses every physical disk name. */
int main(int argc, char **argv)
{
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;
	PmBackendCaps caps;
	char err[512] = "";
	size_t i;
	uint64_t mib, per;
	uint32_t ss;
	int rc = 1;
	if ((argc != 4 && argc != 5) || strncmp(argv[1], "vnd", 3) || !argv[1][3]) return 2;
	for (i = 3; argv[1][i]; i++) if (argv[1][i] < '0' || argv[1][i] > '9') return 2;
	memset(&disk, 0, sizeof disk);
	if (pm_device_load(argv[1], &disk, err, sizeof err) != 0 || disk.part_count == 0) goto done;
	p = disk.parts[0].child_count ? &disk.parts[0].children[0] : &disk.parts[0];
	ss = p->sector_size != 0 ? p->sector_size :
	    (disk.sector_size != 0 ? disk.sector_size : 512);
	per = 1048576ULL / ss;
	mib = strtoull(argv[3], NULL, 10);
	memset(&op, 0, sizeof op); op.kind = PM_OP_RESIZE;
	snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
	snprintf(op.fs, sizeof op.fs, "%s", p->fs);
	op.start_lba = pm_partition_start_lba(p);
	op.size_lba = per != 0 && mib <= UINT64_MAX / per ? mib * per : 0;
	op.grow_fs = op.size_lba > pm_partition_size_lba(p) &&
	    (p->ext_resize_ready || !strcasecmp(p->fs, "ffs"));
	if (argc == 5)
		snprintf(op.backup_dir, sizeof op.backup_dir, "%s", argv[4]);
	pm_plan_init(&plan); pm_plan_add(&plan, &op, err, sizeof err);
	pm_backend_caps_probe(&caps); caps.device_backend = caps.device_writable = 1;
	if (pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0) goto done;
	rc = pm_plan_save(argv[2], argv[1], &disk, &plan, err, sizeof err);
 done:
	if (rc) fprintf(stderr, "%s\n", err);
	pm_disk_free(&disk); return rc ? 1 : 0;
}
