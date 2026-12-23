/*
 * Focused RESIZE regression: geometry ranges, alignment, snapping and
 * mounted/unsupported filesystem decisions. Pure model; no image or device
 * writes are performed.
 */
#include "pm_ops.h"
#include "pm_image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "line %d: %s: %s\n", __LINE__, #x, err); \
		exit(1); \
	} \
} while (0)

static PmPartition *
add_part(PmDisk *disk, PmKind kind, const char *id, uint64_t start,
    uint64_t size, const char *fs, uint32_t ss)
{
	PmPartition *p = kind == PM_KIND_LABEL ?
	    pm_part_add_child(&disk->parts[0], kind) :
	    pm_disk_add_part(disk, kind);

	if (p == NULL)
		return NULL;
	snprintf(p->id, sizeof p->id, "%s", id);
	if (strcmp(fs, "OpenBSD") == 0) {
		snprintf(p->type, sizeof p->type, "%s", "OpenBSD");
		if (kind == PM_KIND_MBR)
			p->mbr_type = 0xA6;
	} else {
		snprintf(p->type, sizeof p->type, "%s",
		    kind == PM_KIND_LABEL ? "disklabel" : "Linux filesystem");
		snprintf(p->fs, sizeof p->fs, "%s", fs);
	}
	p->kind = kind;
	p->index = 0;
	p->start = start * ss;
	p->size = size * ss;
	p->sector_size = ss;
	p->start_known = p->size_known = 1;
	return p;
}

int
main(void)
{
	PmDisk disk;
	PmPartition *p, *q, *outer;
	PmBackendCaps caps;
	PmPlan plan;
	PmOperation op;
	char err[512] = "";
	char reason[768];
	uint64_t min, max, snapped;
	int shrink, grow;

	/* GPT 512 B: existing size is not 1 MiB aligned. */
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "sd9");
	snprintf(disk.dev, sizeof disk.dev, "/dev/sd9c");
	disk.scheme = PM_SCHEME_GPT;
	disk.sector_size = 512;
	disk.total_sectors = 300000;
	disk.size = (uint64_t)disk.total_sectors * 512;
	disk.size_known = 1;
	disk.first_usable_lba = 2048;
	disk.last_usable_lba = disk.total_sectors - 34;
	p = add_part(&disk, PM_KIND_GPT, "GPT 1", 2048, 100005, "ext4", 512);
	CHECK(p != NULL);
	p->ext_resize_ready = 1;
	q = add_part(&disk, PM_KIND_GPT, "GPT 2", 122048, 50000, "ntfs", 512);
	CHECK(q != NULL);
	CHECK(pm_partition_resize_alignment(&disk, p) == 2048);
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(min == 2048);
	CHECK(max == 118784);		/* (122048-2048) rounded down to 1 MiB */
	CHECK(shrink && grow);
	CHECK(pm_partition_resize_snap(&disk, p, 100006, min, max) == 100352);
	CHECK(pm_partition_resize_snap(&disk, p, 100005, min, max) == 100005);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_GPT;
	snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
	snprintf(op.fs, sizeof op.fs, "%s", p->fs);
	op.start_lba = pm_partition_start_lba(p);
	op.size_lba = 100006;
	pm_plan_init(&plan);
	CHECK(pm_plan_add(&plan, &op, err, sizeof err) == 0);
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	err[0] = '\0';
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0);
	CHECK(strstr(err, "wyr") != NULL && strstr(err, "100352") != NULL);
	plan.ops[0].size_lba = 100352;
	err[0] = '\0';
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0);
	pm_disk_free(&disk);

	/* 4 KiB sectors and FAT32/NTFS: both shrink and grow supported. */
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "sd8");
	disk.scheme = PM_SCHEME_MBR;
	disk.sector_size = 4096;
	disk.total_sectors = 40000;
	disk.size = (uint64_t)disk.total_sectors * 4096;
	disk.size_known = 1;
	disk.first_usable_lba = 256;
	disk.last_usable_lba = disk.total_sectors - 1;
	p = add_part(&disk, PM_KIND_MBR, "MBR 0", 256, 10000, "FAT32", 4096);
	CHECK(p != NULL);
	q = add_part(&disk, PM_KIND_MBR, "MBR 1", 20000, 5000, "OpenBSD", 4096);
	CHECK(q != NULL);
	CHECK(pm_partition_resize_alignment(&disk, p) == 256);
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(shrink && grow);
	CHECK(min == 256 && max == 19712);		/* (20000-256) rounded down to 1 MiB */
	snapped = pm_partition_resize_snap(&disk, p, 10001, min, max);
	CHECK(snapped == 10240 && snapped > 10000);
	snapped = pm_partition_resize_snap(&disk, p, 9999, min, max);
	CHECK(snapped == 9984 && snapped < 10000);
	pm_disk_free(&disk);

	/* Disklabel FFS: growfs growth, never shrink. */
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "sd7");
	disk.scheme = PM_SCHEME_GPT;
	disk.sector_size = 512;
	disk.total_sectors = 300000;
	disk.size = (uint64_t)disk.total_sectors * 512;
	disk.size_known = 1;
	disk.first_usable_lba = 2048;
	disk.last_usable_lba = disk.total_sectors - 34;
	outer = add_part(&disk, PM_KIND_GPT, "GPT 1", 2048, 200000,
	    "OpenBSD", 512);
	CHECK(outer != NULL);
	outer->has_label = 1;
	p = add_part(&disk, PM_KIND_LABEL, "a", 2112, 50000, "ffs", 512);
	CHECK(p != NULL);
	p->ffs_size_bytes = 24 * 1048576;
	p->ffs_group_bytes = 4 * 1048576;
	q = add_part(&disk, PM_KIND_LABEL, "b", 60000, 40000, "swap", 512);
	CHECK(q != NULL);
	CHECK(pm_partition_resize_alignment(&disk, p) == 1);
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(!shrink && grow);
	CHECK(min == 50000 && max == 57888);
	CHECK(strstr(reason, "growfs") != NULL);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
	snprintf(op.fs, sizeof op.fs, "%s", p->fs);
	op.start_lba = pm_partition_start_lba(p);
	op.size_lba = 57888;
	op.grow_fs = 1;
	pm_plan_init(&plan);
	CHECK(pm_plan_add(&plan, &op, err, sizeof err) == 0);
	pm_backend_caps_probe(&caps);
	caps.device_backend = caps.device_writable = 1;
	caps.growfs_available = 1;
	err[0] = '\0';
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0);
	/* A larger label alone may still be too small for another cylinder group. */
	plan.ops[0].size_lba = 50001;
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0);
	CHECK(strstr(err, "growfs") != NULL);
	plan.ops[0].size_lba = 57888;
	/* Retry GROWFS after a previous attempt enlarged only the disklabel. */
	p->size = 57888 * 512ULL;
	plan.ops[0].kind = PM_OP_GROWFS;
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0);
	p->ffs_size_bytes = 28 * 1048576;
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0);
	p->ffs_size_bytes = 24 * 1048576;
	p->size = 50000 * 512ULL;
	plan.ops[0].kind = PM_OP_RESIZE;
	/* Mounted FFS cannot be grown by growfs(8). */
	snprintf(p->mount, sizeof p->mount, "/");
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(!shrink && !grow);
	CHECK(strstr(reason, "zamontowany") != NULL ||
	    strstr(reason, "growfs") != NULL);
	err[0] = '\0';
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0);
	p->mount[0] = '\0';
	/* Shrinking FFS is not implemented. */
	plan.ops[0].size_lba = 40000;
	plan.ops[0].grow_fs = 0;
	err[0] = '\0';
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0);
	CHECK(strstr(err, "Zmniejszanie") != NULL ||
	    strstr(err, "minimum") != NULL);
	pm_disk_free(&disk);

	/* FAT at the end of the container: can shrink, cannot grow. */
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "sd6");
	disk.scheme = PM_SCHEME_MBR;
	disk.sector_size = 512;
	disk.total_sectors = 200000;
	disk.size = (uint64_t)disk.total_sectors * 512;
	disk.size_known = 1;
	disk.first_usable_lba = 2048;
	/* No usable sectors after the FAT partition. */
	disk.last_usable_lba = 2048 + 100000 - 1;
	p = add_part(&disk, PM_KIND_MBR, "MBR 0", 2048, 100000, "FAT", 512);
	CHECK(p != NULL);
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(shrink && !grow && min == 2048 && max == 100000);
	pm_disk_free(&disk);

	/* Unsupported FS (e.g. btrfs) at the end of container: neither shrink nor grow. */
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "sd5");
	disk.scheme = PM_SCHEME_MBR;
	disk.sector_size = 512;
	disk.total_sectors = 200000;
	disk.size = (uint64_t)disk.total_sectors * 512;
	disk.size_known = 1;
	disk.first_usable_lba = 2048;
	disk.last_usable_lba = 2048 + 100000 - 1;
	p = add_part(&disk, PM_KIND_MBR, "MBR 0", 2048, 100000, "btrfs", 512);
	CHECK(p != NULL);
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(!shrink && !grow && min == 100000 && max == 100000);
	pm_disk_free(&disk);

	/* Unconfirmed NTFS (NTFS?) at end of disk: shrink must be blocked in limits and validation. */
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "sd1");
	disk.scheme = PM_SCHEME_MBR;
	disk.sector_size = 512;
	disk.total_sectors = 976773168;
	disk.size = (uint64_t)disk.total_sectors * 512;
	disk.size_known = 1;
	disk.first_usable_lba = 2048;
	disk.last_usable_lba = disk.total_sectors - 1;
	p = add_part(&disk, PM_KIND_MBR, "MBR 3", 552962048, 423811072, "NTFS", 512);
	CHECK(p != NULL);
	p->fs_confirmed = 0;
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(!shrink && !grow && min == 423811072 && max == 423811072);
	CHECK(strstr(reason, "NTFS?") != NULL);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 3");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	op.start_lba = 552962048;
	op.size_lba = 223809536;
	CHECK(pm_plan_add(&plan, &op, err, sizeof err) == 0);
	memset(&caps, 0, sizeof caps);
	caps.image_backend = 1;
	err[0] = '\0';
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0);
	CHECK(strstr(err, "NTFS?") != NULL);

	/* Confirmed NTFS: shrink is allowed when ntfsresize is available. */
	p->fs_confirmed = 1;
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	if (pm_ntfs_resize_available()) {
		CHECK(shrink && !grow && min < 423811072);
		err[0] = '\0';
		CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0);
	}

	/* Confirmed FFS on MBR 3 (old FFS superblock): shrink stays strictly blocked. */
	snprintf(p->fs, sizeof p->fs, "ffs");
	p->fs_confirmed = 1;
	CHECK(pm_partition_resize_limits(&disk, p, &min, &max, &shrink, &grow,
	    reason, sizeof reason) == 0);
	CHECK(!shrink && !grow && min == 423811072);
	err[0] = '\0';
	CHECK(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0);
	CHECK(strstr(err, "Zmniejszanie ffs nie jest obsługiwane") != NULL);
	pm_disk_free(&disk);

	puts("RESIZE_LIMITS PASS: alignment, 4K sectors, FFS grow/growfs-only, "
	    "mounted refusal, FAT tool limitation, snapping, unconfirmed NTFS? block");
	return 0;
}
