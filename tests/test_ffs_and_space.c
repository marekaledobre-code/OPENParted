#include "pm_model.h"
#include "pm_priv.h"
#include "pm_image.h"
#include "pm_ops.h"
#include "pm_device.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
test_backup_dir_validation(void)
{
	PmDisk sd0, sd1;
	PmPartition p_sd0l, p_sd1a;
	uint64_t avail = 0;
	char err[256] = "";
	const char *home = getenv("HOME");

	memset(&sd0, 0, sizeof sd0);
	snprintf(sd0.name, sizeof sd0.name, "sd0");
	memset(&p_sd0l, 0, sizeof p_sd0l);
	p_sd0l.kind = PM_KIND_LABEL;
	snprintf(p_sd0l.id, sizeof p_sd0l.id, "l");

	memset(&sd1, 0, sizeof sd1);
	snprintf(sd1.name, sizeof sd1.name, "sd1");
	memset(&p_sd1a, 0, sizeof p_sd1a);
	p_sd1a.kind = PM_KIND_LABEL;
	snprintf(p_sd1a.id, sizeof p_sd1a.id, "a");

	chk(pm_backup_dir_validate("relative/path", &sd1, &p_sd1a, &avail, err, sizeof err) != 0,
	    "bdir: rejects relative path");
	chk(pm_backup_dir_validate("/tmp/../var", &sd1, &p_sd1a, &avail, err, sizeof err) != 0,
	    "bdir: rejects .. traversal");
	chk(pm_backup_dir_validate("/nonexistent_pm_dir_99999", &sd1, &p_sd1a, &avail, err, sizeof err) != 0,
	    "bdir: rejects nonexistent directory");
	chk(pm_backup_dir_validate("/etc/hosts", &sd1, &p_sd1a, &avail, err, sizeof err) != 0,
	    "bdir: rejects regular file");

	if (home != NULL && home[0] == '/') {
		chk(pm_backup_dir_validate(home, &sd1, &p_sd1a, &avail, err, sizeof err) == 0 &&
		    avail > 10ULL * 1024 * 1024 * 1024,
		    "bdir: accepts $HOME for sd1a with >10 GiB free");
		chk(pm_backup_dir_validate(home, &sd0, &p_sd0l, &avail, err, sizeof err) != 0,
		    "bdir: rejects $HOME when shrinking its own partition sd0l");
	}
	chk(pm_backup_dir_validate("/var/tmp", &sd1, &p_sd1a, &avail, err, sizeof err) != 0 &&
	    pm_backup_dir_validate("/var/tmp/sub", &sd1, &p_sd1a, &avail, err, sizeof err) != 0,
	    "bdir: rejects /var/tmp and /var/tmp/sub");
}

static void
test_sd1_ffs_shrink_plan_and_backend_unveil(void)
{
	PmDisk d, sim;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	PmDevicePlan loaded;
	const PmPartition *pa;
	char err[512] = "", desc[512] = "";
	char tdir[] = "/tmp/pm_ffs_plan_test.XXXXXX";
	char ppath[256];
	const char *home = getenv("HOME");
	const char *bdir = (home != NULL && home[0] == '/') ? home : "";
	pid_t pid;
	int st = -1;

	memset(&d, 0, sizeof d);
	snprintf(d.name, sizeof d.name, "sd1");
	d.sector_size = 512;
	chk(pm_priv_read("sd1", &d, err, sizeof err) == 0,
	    "sd1(RO): read live sd1 with FFS a:");
	pm_disk_finalize_geometry(&d);
	pa = find_p(&d, "sd1a"); if (pa == NULL) pa = find_p(&d, "a");
	chk(pa != NULL && pa->kind == PM_KIND_LABEL &&
	    strcasecmp(pa->fs, "ffs") == 0 && pa->fs_confirmed == 1,
	    "sd1(RO): found confirmed FFS partition a:");

	/* 1. Plan SHRINK FFS a: by 10 GiB with custom backup_dir ($HOME) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "%s", pa ? pa->id : "sd1a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = pm_partition_start_lba(pa);
	op.size_lba = pm_partition_size_lba(pa) - (10ULL * 2048 * 1024);
	snprintf(op.backup_dir, sizeof op.backup_dir, "%s", bdir);
	chk(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "sd1(RO): plan add SHRINK FFS a: with backup_dir");

	pm_op_describe(&op, desc, sizeof desc);
	chk(strstr(desc, bdir) != NULL,
	    "sd1(RO): pm_op_describe includes custom backup_dir");

	pm_backend_caps_probe(&caps);
	caps.device_backend = 1;
	caps.device_writable = 1;
	chk(pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0,
	    "sd1(RO): pm_plan_validate(SHRINK FFS with custom backup_dir) PASS");
	if (err[0]) fprintf(stderr, "  validate err: %s\n", err);

	/* 2. Plan save/load roundtrip preserves backup_dir */
	chk(mkdtemp(tdir) != NULL, "plan: created temp dir");
	snprintf(ppath, sizeof ppath, "%s/plan", tdir);
	chk(pm_plan_save(ppath, "sd1", &d, &plan, err, sizeof err) == 0,
	    "plan: pm_plan_save with backup_dir OK");
	memset(&loaded, 0, sizeof loaded);
	chk(pm_plan_load(ppath, &loaded, err, sizeof err) == 0 &&
	    loaded.plan.count == 1 &&
	    strcmp(loaded.plan.ops[0].backup_dir, bdir) == 0,
	    "plan: pm_plan_load roundtrip preserved backup_dir");
	if (err[0]) fprintf(stderr, "  load err: %s\n", err);

	/* 3. Run pm-device-backend --check (non-root precheck, verifies unveil + pledge!) */
	pid = fork();
	if (pid == 0) {
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
		execl("./bin/pm-device-backend", "pm-device-backend",
		    "--check", ppath, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) waitpid(pid, &st, 0);
	/* Non-root --check returns 3 (precheck without root) or 0, NEVER 1 (pledge/unveil crash) or signal */
	chk(pid > 0 && WIFEXITED(st) && (WEXITSTATUS(st) == 0 || WEXITSTATUS(st) == 3),
	    "backend: pm-device-backend --check unveils backup_dir without pledge/unveil failure");
	fprintf(stderr, "  backend st=%d exited=%d code=%d\n", st, WIFEXITED(st), WIFEXITED(st) ? WEXITSTATUS(st) : -1);

	/* 4. Simulate SHRINK then validate GROW FFS back to full container size */
	chk(pm_disk_clone(&sim, &d) == 0 &&
	    pm_op_apply_model(&sim, &op, err, sizeof err) == 0,
	    "sd1(RO): simulated SHRINK FFS a: succeeded");
	{
		PmPlan gplan;
		PmOperation gop;
		pm_plan_init(&gplan);
		memset(&gop, 0, sizeof gop);
		gop.kind = PM_OP_RESIZE;
		gop.level = PM_KIND_LABEL;
		snprintf(gop.target_id, sizeof gop.target_id, "%s", pa ? pa->id : "sd1a");
		snprintf(gop.fs, sizeof gop.fs, "ffs");
		gop.start_lba = pm_partition_start_lba(pa);
		gop.size_lba = pm_partition_size_lba(pa);
		gop.grow_fs = 1;
		(void)pm_plan_add(&gplan, &gop, err, sizeof err);
		err[0] = '\0';
		chk(pm_plan_validate(&sim, &gplan, &caps, err, sizeof err) == 0,
		    "sd1(RO): pm_plan_validate(GROW FFS a: with grow_fs=1) PASS");
		if (err[0]) fprintf(stderr, "  grow validate err: %s\n", err);
	}

	unlink(ppath);
	rmdir(tdir);
	pm_disk_free(&sim);
	pm_disk_free(&d);
}

static void
test_openbsd_container_grow_image(void)
{
	char path[] = "/tmp/pm_obsd_grow_test.img";
	int fd;
	PmDiskList list;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	const PmPartition *obsd, *pa = NULL;
	uint64_t rmin = 0, rmax = 0;
	int rsh = 0, rgr = 0;
	char err[512] = "";
	const uint64_t mib = 2048ULL;

	unlink(path);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	chk(fd >= 0 && ftruncate(fd, (off_t)(128ULL * 1024 * 1024)) == 0,
	    "obsd-grow: created 128 MiB image");
	if (fd >= 0) close(fd);

	memset(&d, 0, sizeof d);
	chk(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0,
	    "obsd-grow: initialized MBR");
	pm_disklist_init(&list);
	chk(pm_image_load(path, &list, err, sizeof err) == 0 && list.count == 1,
	    "obsd-grow: loaded blank MBR");
	pm_disk_free(&d);
	d = list.disks[0];
	memset(&list.disks[0], 0, sizeof list.disks[0]);
	list.count = 0;

	/* Create MBR 0 OpenBSD (48 MiB) + disklabel a: (40 MiB) + FORMAT ffs */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 1 * mib; op.size_lba = 48 * mib;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_LABEL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	snprintf(op.type, sizeof op.type, "disklabel");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = 2 * mib; op.size_lba = 40 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "obsd-grow: created OpenBSD MBR 0 (48M) + FFS a: (40M)");
	if (err[0]) fprintf(stderr, "  seed err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	obsd = find_p(&d, "MBR 0");
	chk(obsd != NULL &&
	    pm_partition_resize_limits(&d, obsd, &rmin, &rmax, &rsh, &rgr, err, sizeof err) == 0 &&
	    rgr == 1 && rsh == 0 && rmax >= 96 * mib,
	    "obsd-grow: OpenBSD container reports can_grow=1, can_shrink=0 into free space");

	/* GROW OpenBSD container MBR 0 from 48 MiB to 96 MiB */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	op.start_lba = 1 * mib; op.size_lba = 96 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "obsd-grow: GROW OpenBSD MBR 0 (48M -> 96M) succeeds & reloads");
	if (err[0]) fprintf(stderr, "  grow container err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	obsd = find_p(&d, "MBR 0");
	pa = find_p(&d, "sd1a"); if (pa == NULL) pa = find_p(&d, "a");
	chk(obsd != NULL && obsd->size == 96ULL * 1024 * 1024 &&
	    pa != NULL && strcasecmp(pa->fs, "ffs") == 0,
	    "obsd-grow: reloaded MBR 0 is 96M with intact FFS a:");

	/* Now GROW disklabel a: into the newly freed space inside MBR 0 (40M -> 80M) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = 2 * mib; op.size_lba = 80 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "obsd-grow: GROW disklabel a: (40M -> 80M) into expanded OpenBSD container");
	if (err[0]) fprintf(stderr, "  grow a err: %s\n", err);
	pa = find_p(&out, "a");
	chk(pa != NULL && pa->size == 80ULL * 1024 * 1024,
	    "obsd-grow: reloaded disklabel a: is 80M");

	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);
}

int
main(void)
{
	test_backup_dir_validation();
	test_sd1_ffs_shrink_plan_and_backend_unveil();
	test_openbsd_container_grow_image();
	printf("\nTOTAL: %d PASS, %d FAIL\n", pass_n, fail_n);
	return fail_n == 0 ? 0 : 1;
}
