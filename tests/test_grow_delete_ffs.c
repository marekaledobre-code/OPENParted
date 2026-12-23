#include "pm_model.h"
#include "pm_priv.h"
#include "pm_image.h"
#include "pm_ops.h"
#include "pm_device.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int pass_n = 0;
static int fail_n = 0;

static void
chk(int cond, const char *msg)
{
	if (cond) {
		printf("PASS  %s\n", msg);
		pass_n++;
	} else {
		fprintf(stderr, "FAIL  %s\n", msg);
		fail_n++;
	}
}

static const PmPartition *
find_p(const PmDisk *d, const char *id)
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
test_image_grow_and_delete_disklabel(void)
{
	char path[] = "/tmp/pm_grow_del_ffs.img";
	int fd;
	PmDiskList list;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	const PmPartition *pa, *pb;
	uint64_t rmin = 0, rmax = 0;
	int rsh = 0, rgr = 0;
	char err[512] = "";
	const uint64_t mib = 2048ULL;

	unlink(path);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	chk(fd >= 0 && ftruncate(fd, (off_t)(128ULL * 1024 * 1024)) == 0,
	    "img: created 128 MiB test image");
	if (fd >= 0) close(fd);

	memset(&d, 0, sizeof d);
	chk(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0,
	    "img: initialized MBR");
	pm_disklist_init(&list);
	chk(pm_image_load(path, &list, err, sizeof err) == 0 && list.count == 1,
	    "img: loaded blank MBR");
	pm_disk_free(&d);
	d = list.disks[0];
	memset(&list.disks[0], 0, sizeof list.disks[0]);
	list.count = 0;

	/* OpenBSD container 100 MiB with FFS a: (24 MiB) + FFS b: (24 MiB) + ~50 MiB free */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 1 * mib; op.size_lba = 100 * mib;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_LABEL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	snprintf(op.type, sizeof op.type, "disklabel");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = 2 * mib; op.size_lba = 24 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* a: */
	op.start_lba = 26 * mib; op.size_lba = 24 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* b: */

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	snprintf(op.target_id, sizeof op.target_id, "b");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	memset(&out, 0, sizeof out);
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "img: seeded OpenBSD MBR 0 with FFS a: (24M) and FFS b: (24M)");
	if (err[0]) fprintf(stderr, "  seed err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	/* 1. GROW b: from 24 MiB to 56 MiB */
	pb = find_p(&d, "b");
	chk(pb != NULL &&
	    pm_partition_resize_limits(&d, pb, &rmin, &rmax, &rsh, &rgr, err, sizeof err) == 0 &&
	    rgr == 1 && rmax >= 56 * mib,
	    "img: b: reports can_grow=1 into free space");
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "b");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = 26 * mib; op.size_lba = 56 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "img: GROW disklabel b: (24M -> 56M) succeeds & reloads");
	if (err[0]) fprintf(stderr, "  grow b err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	pb = find_p(&d, "b");
	chk(pb != NULL && pb->size == 56ULL * 1024 * 1024 && strcasecmp(pb->fs, "ffs") == 0,
	    "img: reloaded b: is 56M with intact FFS");

	/* 2. DELETE disklabel b: */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE; op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "b");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "img: DELETE disklabel b: succeeds & reloads");
	if (err[0]) fprintf(stderr, "  del b err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	pa = find_p(&d, "a");
	pb = find_p(&d, "b");
	chk(pa != NULL && pb == NULL && strcasecmp(pa->fs, "ffs") == 0,
	    "img: after DELETE b:, a: FFS intact and b: removed");

	/* 3. GROW a: into space freed by deleting b: (24 MiB -> 64 MiB) */
	chk(pm_partition_resize_limits(&d, pa, &rmin, &rmax, &rsh, &rgr, err, sizeof err) == 0 &&
	    rgr == 1 && rmax >= 64 * mib,
	    "img: a: can now grow into space freed by DELETE b:");
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = 2 * mib; op.size_lba = 64 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "img: GROW disklabel a: (24M -> 64M) succeeds & reloads");
	if (err[0]) fprintf(stderr, "  grow a err: %s\n", err);
	pa = find_p(&out, "a");
	chk(pa != NULL && pa->size == 64ULL * 1024 * 1024 && strcasecmp(pa->fs, "ffs") == 0,
	    "img: reloaded a: is 64M with intact FFS");

	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);
}

static void
test_sd1_grow_and_delete_plans_readonly(void)
{
	PmDisk d;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	const PmPartition *pb;
	uint64_t rmin = 0, rmax = 0;
	int rsh = 0, rgr = 0, st = -1;
	char err[512] = "";
	char tdir[] = "/tmp/pm_grow_ffs_chk.XXXXXX";
	char ppath[256];
	pid_t pid;

	memset(&d, 0, sizeof d);
	snprintf(d.name, sizeof d.name, "sd1");
	d.sector_size = 512;
	chk(pm_priv_read("sd1", &d, err, sizeof err) == 0,
	    "sd1(RO): read live sd1");
	pm_disk_finalize_geometry(&d);
	pb = find_p(&d, "sd1b");
	if (pb == NULL) pb = find_p(&d, "b");
	chk(pb != NULL && pb->kind == PM_KIND_LABEL && strcasecmp(pb->fs, "ffs") == 0,
	    "sd1(RO): found FFS disklabel partition b:");
	chk(pb != NULL &&
	    pm_partition_resize_limits(&d, pb, &rmin, &rmax, &rsh, &rgr, err, sizeof err) == 0 &&
	    rgr == 1 && rmax > pm_partition_size_lba(pb),
	    "sd1(RO): b: reports can_grow=1 into ~70 GiB free space");

	pm_backend_caps_probe(&caps);
	caps.device_backend = 1;
	caps.device_writable = 1;

	/* Validate GROW b: (RESIZE + grow_fs=1) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "%s", pb->id);
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = pm_partition_start_lba(pb);
	op.size_lba = pm_partition_size_lba(pb) + (10ULL * 2048 * 1024);
	op.grow_fs = 1;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	chk(pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0,
	    "sd1(RO): pm_plan_validate(GROW FFS b: +10 GiB, grow_fs=1) PASS");
	if (err[0]) fprintf(stderr, "  grow err: %s\n", err);

	/* Precheck through real pm-device-backend --check */
	chk(mkdtemp(tdir) != NULL, "sd1(RO): created temp plan dir");
	snprintf(ppath, sizeof ppath, "%s/plan", tdir);
	chk(pm_plan_save(ppath, "sd1", &d, &plan, err, sizeof err) == 0,
	    "sd1(RO): saved GROW FFS plan");
	pid = fork();
	if (pid == 0) {
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
		execl("./bin/pm-device-backend", "pm-device-backend",
		    "--check", ppath, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) waitpid(pid, &st, 0);
	chk(pid > 0 && WIFEXITED(st) && (WEXITSTATUS(st) == 0 || WEXITSTATUS(st) == 3),
	    "sd1(RO): pm-device-backend --check accepts GROW FFS plan");
	unlink(ppath);
	rmdir(tdir);

	/* Validate DELETE b: independently */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE; op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "%s", pb->id);
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	err[0] = '\0';
	chk(pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0,
	    "sd1(RO): pm_plan_validate(DELETE disklabel b:) PASS");
	if (err[0]) fprintf(stderr, "  del err: %s\n", err);

	pm_disk_free(&d);
}

int
main(void)
{
	test_image_grow_and_delete_disklabel();
	test_sd1_grow_and_delete_plans_readonly();
	printf("\nTOTAL: %d PASS, %d FAIL\n", pass_n, fail_n);
	return fail_n == 0 ? 0 : 1;
}
