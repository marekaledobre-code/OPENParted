/* Real detection entry points with a read-only helper double.
 * No device I/O or privilege escalation is performed by the double. */
#include "pm_detect.h"
#include "pm_priv.h"
#include "pm_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *fixture_fs = "ext2";
static _Atomic int helper_calls;
static int fixture_ready = 1;

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s: %s\n", __LINE__, #x, err); exit(1); } } while (0)

/* Make successful direct table reads reproducible without root. This
 * replacement is linked only into the detection regression executable. */
int pm_resize_test_execv(const char *, char *const []);
int
pm_resize_test_execv(const char *path, char *const argv[])
{
	(void)argv;
	if (!strcmp(path, "/sbin/disklabel"))
		dprintf(STDOUT_FILENO, "type: SCSI\nduid: 7331c0fc5f14df0c\n"
		    "bytes/sector: 512\ntotal sectors: 262144\n16 partitions:\n"
		    " c: 262144 0 unused\n");
	else if (!strcmp(path, "/sbin/fdisk"))
		dprintf(STDOUT_FILENO, "Disk: vnd3 Usable LBA: 34 to 262110 [262144 Sectors]\n"
		    " 0: Linux files* [ 2048: 98304 ]\n");
	else if (!strcmp(path, "/sbin/sysctl"))
		dprintf(STDOUT_FILENO, "vnd3:\n");
	else
		_exit(127);
	_exit(0);
}

int
pm_priv_read(const char *device, PmDisk *disk, char *err, size_t errlen)
{
	const char *gpt =
	    "Disk: vnd3 Usable LBA: 34 to 262110 [262144 Sectors]\n"
	    " #: type [ start: size ]\n"
	    " 0: Linux files* [ 2048: 98304 ]\n";
	const char *label =
	    "type: SCSI\nlabel: fixture\n"
	    "duid: 7331c0fc5f14df0c\nbytes/sector: 512\n"
	    "total sectors: 262144\nboundstart: 34\nboundend: 262111\n"
	    "16 partitions:\n"
	    " c: 262144 0 unused\n";
	char name[PM_NAME_LEN];
	snprintf(name, sizeof name, "%s", device);
	helper_calls++;
	pm_disk_free(disk);
	snprintf(disk->name, sizeof disk->name, "%s", name);
	disk->sector_size = 512;
	CHECK(pm_parse_fdisk(gpt, disk, err, errlen) == 1);
	CHECK(pm_parse_disklabel(label, disk, err, errlen) >= 0);
	(void)pm_attach_disklabel(disk);
	CHECK(disk->part_count == 1);
	snprintf(disk->parts[0].fs, sizeof disk->parts[0].fs, "%s", fixture_fs);
	disk->parts[0].fs_confirmed = 1;
	disk->parts[0].ext_resize_ready = fixture_ready;
	disk->write_allowed = 1;
	return 0;
}

int main(void)
{
	PmDiskList list;
	PmDisk *disk;
	PmPartition *p;
	PmBackendCaps caps;
	PmPlan plan;
	PmOperation op;
	char err[512] = "";
	uint64_t min, max;
	int shrink, grow, calls;
	const char *types[] = { "ext2", "ext3", "ext4" };
	size_t i;
	pm_disklist_init(&list);
	for (i = 0; i < sizeof types / sizeof types[0]; i++) {
		fixture_fs = types[i];
		calls = helper_calls;
		CHECK(pm_detect_device("vnd3", &list, err, sizeof err) == 1);
		CHECK(helper_calls == calls + 1);
		disk = &list.disks[0];
		CHECK(disk->write_allowed && disk->part_count == 1);
		p = &disk->parts[0];
		CHECK(!strcmp(p->fs, types[i]) && p->fs_confirmed && p->ext_resize_ready);
		CHECK(pm_partition_resize_limits(disk, p, &min, &max, &shrink, &grow, err, sizeof err) == 0);
		CHECK(shrink && grow && min <= 16 * 2048 && max >= 64 * 2048);
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_RESIZE;
		snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
		snprintf(op.fs, sizeof op.fs, "%s", p->fs);
		op.start_lba = pm_partition_start_lba(p);
		op.size_lba = 16 * 2048;
		pm_plan_init(&plan);
		CHECK(pm_plan_add(&plan, &op, err, sizeof err) == 0);
		pm_backend_caps_probe(&caps);
		caps.device_backend = caps.device_writable = 1;
		CHECK(pm_plan_validate(disk, &plan, &caps, err, sizeof err) == 0);
		plan.ops[0].size_lba = 64 * 2048;
		plan.ops[0].grow_fs = 1;
		CHECK(pm_plan_validate(disk, &plan, &caps, err, sizeof err) == 0);
		fixture_ready = 0;
		CHECK(pm_detect_device("vnd3", &list, err, sizeof err) == 1);
		disk = &list.disks[0];
		p = &disk->parts[0];
		CHECK(pm_partition_resize_limits(disk, p, &min, &max, &shrink, &grow, err, sizeof err) == 0);
		CHECK(!shrink && min == pm_partition_size_lba(p));
		CHECK(pm_plan_validate(disk, &plan, &caps, err, sizeof err) != 0);
		fixture_ready = 1;
	}
	calls = helper_calls;
	CHECK(pm_detect_real(&list, err, sizeof err) >= 1);
	CHECK(helper_calls - calls == (int)list.count);
	pm_disklist_clear(&list);
	puts("RESIZE_DETECTION PASS: both discovery paths, EXT2/3/4, ranges, queue validation, fail closed");
	return 0;
}
