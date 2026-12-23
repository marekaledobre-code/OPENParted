/*
 * test_ntfs_ebr_ffs.c - Real functional integration tests for:
 *   Priority 1: NTFS format, shrink, grow, reload & boot-sector verification
 *   Priority 2: Free space, MBR primary/extended/EBR logical CRUD + format + grow, GPT create/grow
 *   Priority 3: Native OpenBSD FFS grow & safe data-preserving shrink validation
 */
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"
#include "pm_types.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int pass_count = 0;
static int fail_count = 0;

static void
check(int cond, const char *msg)
{
	if (cond) {
		pass_count++;
		printf("PASS  %s\n", msg);
	} else {
		fail_count++;
		fprintf(stderr, "FAIL  %s\n", msg);
	}
}

static int
make_blank(const char *path, uint64_t bytes)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)bytes) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static uint16_t
rd16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint64_t
rd64(const unsigned char *p)
{
	uint64_t v = 0;
	int i;
	for (i = 7; i >= 0; i--)
		v = (v << 8) | p[i];
	return v;
}

static int
verify_ntfs_at(const char *path, uint64_t start_bytes, uint64_t expected_bytes)
{
	unsigned char boot[512];
	uint16_t bps;
	uint64_t tsec, vol;
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	if (pread(fd, boot, sizeof boot, (off_t)start_bytes) != (ssize_t)sizeof boot) {
		close(fd);
		return 0;
	}
	close(fd);
	if (memcmp(boot + 3, "NTFS    ", 8) != 0 || rd16(boot + 510) != 0xAA55U)
		return 0;
	bps = rd16(boot + 11);
	tsec = rd64(boot + 40);
	if (bps < 512 || bps > 4096 || tsec == 0)
		return 0;
	vol = tsec * (uint64_t)bps;
	return vol > 0 && vol <= expected_bytes && expected_bytes - vol <= 65536ULL;
}

static PmPartition *
find_by_id(PmDisk *d, const char *id)
{
	size_t i, j;
	for (i = 0; i < d->part_count; i++) {
		if (strcmp(d->parts[i].id, id) == 0)
			return &d->parts[i];
		for (j = 0; j < d->parts[i].child_count; j++) {
			if (strcmp(d->parts[i].children[j].id, id) == 0)
				return &d->parts[i].children[j];
		}
	}
	return NULL;
}

static void
test_priority1_ntfs(void)
{
	char path[] = "/tmp/pm-test-p1-ntfs.XXXXXX";
	int fd;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;
	char err[512] = "";
	const uint64_t mib = 2048ULL; /* 512-byte sectors per MiB */

	fd = mkstemp(path);
	check(fd >= 0, "P1: created temp NTFS image path");
	if (fd >= 0) close(fd);
	check(make_blank(path, 96ULL * 1024 * 1024) == 0, "P1: created 96 MiB blank image");
	memset(&d, 0, sizeof d);
	check(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0, "P1: init MBR");

	/* CREATE + FORMAT NTFS 64 MiB */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	op.start_lba = 2048;
	op.size_lba = 64 * mib;
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	op.mbr_type = 0x07;
	snprintf(op.fs, sizeof op.fs, "NTFS");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P1: queue CREATE NTFS 64 MiB");

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P1: queue FORMAT NTFS");

	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "P1: execute CREATE + FORMAT NTFS");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	p = find_by_id(&out, "MBR 0");
	check(p != NULL && strcasecmp(p->fs, "NTFS") == 0 && p->fs_confirmed == 1,
	    "P1: reload confirms NTFS (fs_confirmed == 1)");
	check(p != NULL && verify_ntfs_at(path, p->start, 64ULL * 1024 * 1024),
	    "P1: NTFS boot sector volume size matches 64 MiB");

	/* SHRINK NTFS 64 MiB -> 40 MiB */
	pm_disk_free(&d);
	d = out;
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	op.start_lba = 2048;
	op.size_lba = 40 * mib;
	op.grow_fs = 0;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P1: queue SHRINK NTFS 64->40 MiB");
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "P1: execute SHRINK NTFS 64->40 MiB");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	p = find_by_id(&out, "MBR 0");
	check(p != NULL && p->size == 40ULL * 1024 * 1024 && p->fs_confirmed == 1 &&
	    strcasecmp(p->fs, "NTFS") == 0,
	    "P1: reload confirms shrunk 40 MiB NTFS");
	check(p != NULL && verify_ntfs_at(path, p->start, 40ULL * 1024 * 1024),
	    "P1: NTFS boot sector volume size matches 40 MiB after shrink");

	/* GROW NTFS 40 MiB -> 72 MiB */
	pm_disk_free(&d);
	d = out;
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	op.start_lba = 2048;
	op.size_lba = 72 * mib;
	op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P1: queue GROW NTFS 40->72 MiB");
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "P1: execute GROW NTFS 40->72 MiB");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	p = find_by_id(&out, "MBR 0");
	check(p != NULL && p->size == 72ULL * 1024 * 1024 && p->fs_confirmed == 1 &&
	    strcasecmp(p->fs, "NTFS") == 0,
	    "P1: reload confirms grown 72 MiB NTFS");
	check(p != NULL && verify_ntfs_at(path, p->start, 72ULL * 1024 * 1024),
	    "P1: NTFS boot sector volume size matches 72 MiB after grow");

	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);
}

static void
test_priority2_freespace_ebr_gpt(void)
{
	char path[] = "/tmp/pm-test-p2-ebr.XXXXXX";
	char gpath[] = "/tmp/pm-test-p2-gpt.XXXXXX";
	int fd;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	PmFreeRegion regs[16];
	PmPartition *ext, *p;
	PmBackendCaps caps;
	char err[512] = "";
	const uint64_t mib = 2048ULL;
	int n;

	/* MBR: 3 primary + 1 Extended + 3 logical (FAT32, ext4, NTFS) */
	fd = mkstemp(path);
	if (fd >= 0) close(fd);
	check(make_blank(path, 128ULL * 1024 * 1024) == 0, "P2: created 128 MiB MBR image");
	memset(&d, 0, sizeof d);
	check(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0, "P2: init MBR");
	n = pm_disk_free_regions(&d, regs, 16, err, sizeof err);
	check(n == 1 && regs[0].size_lba >= 126 * mib, "P2: full MBR disk free region detected");

	pm_plan_init(&plan);
	/* MBR 0: FAT32 16 MiB */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 2048; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "FAT32");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue MBR 0 primary");
	/* MBR 1: Linux 16 MiB */
	op.start_lba = 2048 + 16 * mib; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue MBR 1 primary");
	/* MBR 2: NTFS 16 MiB */
	op.start_lba = 2048 + 32 * mib; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue MBR 2 primary");
	/* MBR 3: Extended 64 MiB */
	op.start_lba = 2048 + 48 * mib; op.size_lba = 64 * mib;
	snprintf(op.type, sizeof op.type, "Extended");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue MBR 3 Extended (0x0F)");

	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "P2: execute 3 primary + 1 Extended MBR");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	ext = find_by_id(&d, "MBR 3");
	check(ext != NULL && pm_is_mbr_extended(ext), "P2: MBR 3 reloaded as Extended");

	/* 5th primary MBR slot must be refused (no overwriting existing partitions) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 2048 + 112 * mib; op.size_lba = 8 * mib;
	snprintf(op.type, sizeof op.type, "FAT32");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	check(pm_plan_validate(&d, &plan, &caps, err, sizeof err) != 0,
	    "P2: 5th primary MBR refused without overwriting existing slots");

	/* Free space inside Extended MBR 3 */
	n = pm_partition_free_regions(&d, ext, regs, 16, err, sizeof err);
	check(n == 1 && regs[0].start_lba == pm_partition_start_lba(ext) + mib,
	    "P2: free region inside Extended reserves 1 MiB for EBR");

	/* Create + Format 3 logical partitions inside Extended MBR 3:
	 * MBR 4 (FAT32 16 MiB), MBR 5 (ext4 16 MiB), MBR 6 (NTFS 16 MiB) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_LOGICAL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 3");
	op.start_lba = regs[0].start_lba; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "FAT32");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue logical MBR 4 FAT32");

	op.start_lba = regs[0].start_lba + 17 * mib; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue logical MBR 5 ext4");

	op.start_lba = regs[0].start_lba + 34 * mib; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue logical MBR 6 NTFS");

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT; op.level = PM_KIND_LOGICAL;
	snprintf(op.target_id, sizeof op.target_id, "MBR 4");
	snprintf(op.fs, sizeof op.fs, "FAT16");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue FORMAT logical MBR 4 FAT16");

	snprintf(op.target_id, sizeof op.target_id, "MBR 5");
	snprintf(op.fs, sizeof op.fs, "ext4");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue FORMAT logical MBR 5 ext4");

	snprintf(op.target_id, sizeof op.target_id, "MBR 6");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue FORMAT logical MBR 6 NTFS");

	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "P2: execute 3 logical CREATE + FORMAT (EBR chain)");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	ext = find_by_id(&d, "MBR 3");
	check(ext != NULL && ext->child_count == 3, "P2: reload finds 3 logical children in Extended");
	p = find_by_id(&d, "MBR 4");
	check(p != NULL && p->kind == PM_KIND_LOGICAL && pm_fs_is_fat(p->fs) && p->fs_confirmed,
	    "P2: MBR 4 confirmed FAT");
	p = find_by_id(&d, "MBR 5");
	check(p != NULL && p->kind == PM_KIND_LOGICAL && strcasecmp(p->fs, "ext4") == 0 && p->fs_confirmed,
	    "P2: MBR 5 confirmed ext4");
	p = find_by_id(&d, "MBR 6");
	check(p != NULL && p->kind == PM_KIND_LOGICAL && strcasecmp(p->fs, "NTFS") == 0 && p->fs_confirmed,
	    "P2: MBR 6 confirmed NTFS");

	/* DELETE middle logical MBR 5 -> EBR chain relinks cleanly */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE; op.level = PM_KIND_LOGICAL;
	snprintf(op.target_id, sizeof op.target_id, "MBR 5");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue DELETE logical MBR 5");
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "P2: execute DELETE logical MBR 5");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	ext = find_by_id(&d, "MBR 3");
	check(ext != NULL && ext->child_count == 2,
	    "P2: reload after DELETE logical has 2 surviving logical partitions");

	/* GROW first logical partition into newly freed adjacent space */
	p = &ext->children[0];
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_LOGICAL;
	snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
	snprintf(op.fs, sizeof op.fs, "%s", p->fs);
	op.start_lba = pm_partition_start_lba(p);
	op.size_lba = 24 * mib;
	op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2: queue GROW logical FAT16 16->24 MiB");
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "P2: execute GROW logical FAT16 into adjacent free space");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	ext = find_by_id(&out, "MBR 3");
	check(ext != NULL && ext->child_count == 2 &&
	    ext->children[0].size == 24ULL * 1024 * 1024 && ext->children[0].fs_confirmed,
	    "P2: reload confirms grown logical FAT16 (24 MiB)");

	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);

	/* GPT: CREATE from free space + GROW into adjacent free space */
	fd = mkstemp(gpath);
	if (fd >= 0) close(fd);
	check(make_blank(gpath, 64ULL * 1024 * 1024) == 0, "P2-GPT: created 64 MiB GPT image");
	memset(&d, 0, sizeof d);
	check(pm_image_init(gpath, PM_SCHEME_GPT, &d, err, sizeof err) == 0, "P2-GPT: init GPT");
	n = pm_disk_free_regions(&d, regs, 16, err, sizeof err);
	check(n == 1 && regs[0].size_lba >= 60 * mib, "P2-GPT: free space region found");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_GPT;
	op.start_lba = regs[0].start_lba; op.size_lba = 20 * mib;
	snprintf(op.type, sizeof op.type, "FAT32");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2-GPT: queue CREATE GPT 1 20 MiB");
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT; op.level = PM_KIND_GPT;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	snprintf(op.fs, sizeof op.fs, "FAT16");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2-GPT: queue FORMAT GPT 1 FAT16");
	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(gpath, &d, &plan, &out, err, sizeof err) == 0,
	    "P2-GPT: execute CREATE + FORMAT GPT 1");
	pm_disk_free(&d);
	d = out;

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_GPT;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	snprintf(op.fs, sizeof op.fs, "FAT");
	op.start_lba = regs[0].start_lba; op.size_lba = 40 * mib;
	op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "P2-GPT: queue GROW GPT 1 20->40 MiB");
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(gpath, &d, &plan, &out, err, sizeof err) == 0,
	    "P2-GPT: execute GROW GPT 1 into adjacent free space");
	p = find_by_id(&out, "GPT 1");
	check(p != NULL && p->size == 40ULL * 1024 * 1024 && p->fs_confirmed,
	    "P2-GPT: reload confirms GPT 1 grown to 40 MiB");

	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(gpath);
}

static void
test_priority3_ffs(void)
{
	PmDisk d;
	PmPartition *outer, *ffs_p;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	uint64_t min_lba = 0, max_lba = 0;
	int can_shrink = 0, can_grow = 0;
	char reason[512] = "", err[512] = "";
	const uint64_t mib = 2048ULL;

	check(pm_ffs_shrink_available() == 1,
	    "P3: OpenBSD FFS shrink tools (/sbin/dump, restore, newfs, fsck_ffs, mount, umount) available");

	memset(&d, 0, sizeof d);
	snprintf(d.name, sizeof d.name, "sd9");
	d.scheme = PM_SCHEME_GPT;
	d.sector_size = 512;
	d.total_sectors = 200 * mib;
	d.size = d.total_sectors * 512;
	d.size_known = 1;
	d.first_usable_lba = mib;
	d.last_usable_lba = d.total_sectors - 34;
	d.image_backed = 0;

	outer = pm_disk_add_part(&d, PM_KIND_GPT);
	snprintf(outer->id, sizeof outer->id, "GPT 1");
	snprintf(outer->type, sizeof outer->type, "OpenBSD");
	outer->index = 1; outer->sector_size = 512;
	outer->start = mib * 512; outer->size = 128 * mib * 512;
	outer->start_known = outer->size_known = 1; outer->has_label = 1;

	ffs_p = pm_part_add_child(outer, PM_KIND_LABEL);
	snprintf(ffs_p->id, sizeof ffs_p->id, "a");
	snprintf(ffs_p->type, sizeof ffs_p->type, "disklabel");
	snprintf(ffs_p->fs, sizeof ffs_p->fs, "ffs");
	ffs_p->index = 0; ffs_p->sector_size = 512;
	ffs_p->start = 2 * mib * 512; ffs_p->size = 48 * mib * 512;
	ffs_p->start_known = ffs_p->size_known = 1;
	ffs_p->fs_confirmed = 1;

	/* Confirmed FFS on device disklabel: both GROW and SHRINK allowed */
	check(pm_partition_resize_limits(&d, ffs_p, &min_lba, &max_lba,
	    &can_shrink, &can_grow, reason, sizeof reason) == 0,
	    "P3: resize_limits succeeds for confirmed device FFS");
	check(can_grow == 1 && max_lba > 48 * mib,
	    "P3: GROW FFS enabled into adjacent disklabel free space");
	check(can_shrink == 1 && min_lba < 48 * mib,
	    "P3: SHRINK FFS enabled on confirmed device disklabel");

	pm_backend_caps_probe(&caps);
	caps.device_backend = caps.device_writable = 1;
	caps.growfs_available = 1;

	/* Validate GROW FFS plan */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = 2 * mib; op.size_lba = 64 * mib; op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
	    pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0,
	    "P3: GROW FFS plan validates cleanly on device");

	/* Validate SHRINK FFS plan (48 -> 24 MiB) */
	pm_plan_init(&plan);
	op.size_lba = 24 * mib; op.grow_fs = 0;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
	    pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0,
	    "P3: SHRINK FFS plan (dump->newfs->restore) validates cleanly on device");

	/* Refuse SHRINK FFS below 8 MiB */
	pm_plan_init(&plan);
	op.size_lba = 4 * mib; op.grow_fs = 0;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&d, &plan, &caps, err, sizeof err) != 0,
	    "P3: SHRINK FFS < 8 MiB refused");

	/* Refuse SHRINK FFS on image backend (never destructive substitute) */
	d.image_backed = 1;
	check(pm_partition_resize_limits(&d, ffs_p, &min_lba, &max_lba,
	    &can_shrink, &can_grow, reason, sizeof reason) == 0 && !can_shrink,
	    "P3: SHRINK FFS honestly disabled on image backend");

	pm_disk_free(&d);
}

int
main(void)
{
	test_priority1_ntfs();
	test_priority2_freespace_ebr_gpt();
	test_priority3_ffs();
	printf("\nTOTAL: %d PASS, %d FAIL\n", pass_count, fail_count);
	return fail_count == 0 ? 0 : 1;
}
