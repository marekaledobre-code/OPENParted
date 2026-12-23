#include "pm_model.h"
#include "pm_priv.h"
#include "pm_image.h"
#include "pm_ops.h"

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

static const PmPartition *
find_created_child_sim(const PmDisk *d, const char *parent_id,
    uint64_t start_lba, uint64_t size_lba)
{
	size_t i, j;
	for (i = 0; i < d->part_count; i++) {
		if (strcmp(d->parts[i].id, parent_id) != 0)
			continue;
		for (j = 0; j < d->parts[i].child_count; j++) {
			const PmPartition *c = &d->parts[i].children[j];
			if (pm_partition_start_lba(c) == start_lba &&
			    pm_partition_size_lba(c) == size_lba)
				return c;
		}
	}
	return NULL;
}

static int
run_e2fsck_slice(const char *img, const PmPartition *p)
{
	char tmp[] = "/tmp/pm_e2fsck_cfl.XXXXXX";
	int fd = mkstemp(tmp), sfd = -1, st = -1;
	pid_t pid;
	unsigned char buf[65536];
	uint64_t done = 0;

	if (fd < 0) return -1;
	sfd = open(img, O_RDONLY);
	if (sfd < 0) { close(fd); unlink(tmp); return -1; }
	while (done < p->size) {
		size_t chunk = (p->size - done) > sizeof buf ? sizeof buf : (size_t)(p->size - done);
		ssize_t r = pread(sfd, buf, chunk, (off_t)(p->start + done));
		if (r <= 0 || write(fd, buf, (size_t)r) != r) {
			close(sfd); close(fd); unlink(tmp); return -1;
		}
		done += (uint64_t)r;
	}
	close(sfd);
	close(fd);
	pid = fork();
	if (pid == 0) {
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
		execl("/usr/local/sbin/e2fsck", "e2fsck", "-fn", tmp, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) waitpid(pid, &st, 0);
	unlink(tmp);
	return (pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static void
seed_sd1_like_image(const char *path, PmDisk *out_disk)
{
	int fd;
	PmDiskList list;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	char err[512] = "";
	const uint64_t mib = 2048ULL;

	unlink(path);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	chk(fd >= 0 && ftruncate(fd, (off_t)(220ULL * 1024 * 1024)) == 0,
	    "seed: created 220 MiB image");
	if (fd >= 0) close(fd);
	memset(&d, 0, sizeof d);
	chk(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0,
	    "seed: initialized MBR");
	pm_disklist_init(&list);
	chk(pm_image_load(path, &list, err, sizeof err) == 0 && list.count == 1,
	    "seed: loaded blank MBR");
	pm_disk_free(&d);
	d = list.disks[0];
	memset(&list.disks[0], 0, sizeof list.disks[0]);
	list.count = 0;

	/* MBR 0 Extended (100M), MBR 1 Linux (24M), MBR 2 OpenBSD (24M), MBR 3 NTFS (24M)
	 * Inside MBR 0: MBR 4 (NTFS 20M) + MBR 5 (Linux swap 16M) + ~60M free space */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 25 * mib; op.size_lba = 100 * mib;
	snprintf(op.type, sizeof op.type, "Extended");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 0 */
	op.start_lba = 1 * mib; op.size_lba = 24 * mib;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 1 */
	op.start_lba = 125 * mib; op.size_lba = 24 * mib;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 2 */
	op.start_lba = 149 * mib; op.size_lba = 24 * mib;
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 3 */

	/* OpenBSD disklabel a: inside MBR 2 */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_LABEL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 2");
	snprintf(op.type, sizeof op.type, "disklabel");
	snprintf(op.fs, sizeof op.fs, "ffs");
	op.start_lba = 126 * mib; op.size_lba = 22 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	/* Logical MBR 4 (NTFS) + Logical MBR 5 (Linux swap) inside MBR 0 */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_LOGICAL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	op.start_lba = 26 * mib; op.size_lba = 20 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 4 */
	snprintf(op.type, sizeof op.type, "Linux swap");
	op.start_lba = 47 * mib; op.size_lba = 16 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 5 */

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "MBR 4");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	memset(&out, 0, sizeof out);
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "seed: created Extended MBR 0 with MBR 4 (NTFS) + MBR 5 (swap) + OpenBSD label");
	if (err[0]) fprintf(stderr, "  seed err: %s\n", err);
	pm_disk_free(&d);
	*out_disk = out;
}

static void
test_image_create_format_fs(const char *tag, const char *part_type,
    const char *fs_name, const char *expect_fs, uint64_t size_mib, int check_ext)
{
	char path[128];
	PmDisk d, sim, out;
	PmPlan plan;
	PmOperation cr, fm;
	PmFreeRegion regs[16];
	PmBackendCaps caps;
	const PmPartition *ext, *created, *p4, *p5, *p6;
	char err[512] = "", msg[256];
	int nfree;
	const uint64_t mib = 2048ULL;

	snprintf(path, sizeof path, "/tmp/pm_cfl_%s.img", tag);
	seed_sd1_like_image(path, &d);

	ext = find_p(&d, "MBR 0");
	nfree = pm_partition_free_regions(&d, ext, regs, 16, err, sizeof err);
	snprintf(msg, sizeof msg, "%s: free space inside Extended after MBR 4 & MBR 5", tag);
	chk(nfree == 1 && regs[0].size_lba >= size_mib * mib, msg);

	/* Mirror exact GUI app_queue_create flow: apply CREATE to preview clone,
	 * find created child in parent, then queue CREATE + FORMAT. */
	memset(&cr, 0, sizeof cr);
	cr.kind = PM_OP_CREATE;
	cr.level = PM_KIND_LOGICAL;
	snprintf(cr.parent_id, sizeof cr.parent_id, "MBR 0");
	snprintf(cr.type, sizeof cr.type, "%s", part_type);
	snprintf(cr.fs, sizeof cr.fs, "%s", fs_name);
	cr.start_lba = regs[0].start_lba;
	cr.size_lba = size_mib * mib;

	chk(pm_disk_clone(&sim, &d) == 0 &&
	    pm_op_apply_model(&sim, &cr, err, sizeof err) == 0,
	    "preview: CREATE LOGICAL applied to preview model");
	created = find_created_child_sim(&sim, cr.parent_id, cr.start_lba, cr.size_lba);
	snprintf(msg, sizeof msg, "%s: preview found newly created logical child (%s)",
	    tag, created ? created->id : "NULL");
	chk(created != NULL && strcmp(created->id, "MBR 6") == 0, msg);

	pm_plan_init(&plan);
	(void)pm_plan_add(&plan, &cr, err, sizeof err);
	memset(&fm, 0, sizeof fm);
	fm.kind = PM_OP_FORMAT;
	snprintf(fm.target_id, sizeof fm.target_id, "%s", created ? created->id : "");
	snprintf(fm.fs, sizeof fm.fs, "%s", fs_name);
	(void)pm_plan_add(&plan, &fm, err, sizeof err);
	pm_disk_free(&sim);

	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	snprintf(msg, sizeof msg, "%s: pm_plan_validate(CREATE+FORMAT MBR 6) passes", tag);
	chk(pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0, msg);
	if (err[0]) fprintf(stderr, "  validate err: %s\n", err);

	memset(&out, 0, sizeof out);
	err[0] = '\0';
	snprintf(msg, sizeof msg, "%s: APPLY CREATE+FORMAT MBR 6 (%s) succeeds & reloads", tag, fs_name);
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0, msg);
	if (err[0]) fprintf(stderr, "  exec err: %s\n", err);

	ext = find_p(&out, "MBR 0");
	p4 = find_p(&out, "MBR 4");
	p5 = find_p(&out, "MBR 5");
	p6 = find_p(&out, "MBR 6");
	snprintf(msg, sizeof msg, "%s: reload confirms Extended has MBR 4, MBR 5, MBR 6 (%s confirmed)",
	    tag, expect_fs);
	chk(ext != NULL && ext->child_count == 3 &&
	    p4 != NULL && p5 != NULL && p6 != NULL &&
	    p6->kind == PM_KIND_LOGICAL &&
	    strcasecmp(p6->fs, expect_fs) == 0 && p6->fs_confirmed == 1, msg);
	if (check_ext && p6 != NULL) {
		chk(run_e2fsck_slice(path, p6) == 0,
		    "ext4: e2fsck -fn passes on newly created logical MBR 6");
	}
	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);
}

static void
test_real_sd1_plan_readonly(void)
{
	PmDisk d, sim;
	char err[512] = "";
	const PmPartition *ext, *created;
	PmFreeRegion regs[16];
	int nfree, k;
	const char *types[3] = { "Linux filesystem", "FAT32", "Microsoft Basic Data" };
	const char *fss[3]   = { "ext4", "FAT32", "NTFS" };
	const uint64_t mib = 2048ULL;

	memset(&d, 0, sizeof d);
	snprintf(d.name, sizeof d.name, "sd1");
	d.sector_size = 512;
	chk(pm_priv_read("sd1", &d, err, sizeof err) == 0,
	    "sd1(RO): read live sd1 with MBR 4 + MBR 5");
	ext = find_p(&d, "MBR 0");
	chk(ext != NULL && ext->child_count == 2,
	    "sd1(RO): Extended MBR 0 has 2 logical children (MBR 4, MBR 5)");
	nfree = pm_partition_free_regions(&d, ext, regs, 16, err, sizeof err);
	chk(nfree == 1 && regs[0].size_lba >= 64 * mib,
	    "sd1(RO): ~42 GiB free space inside Extended available");

	for (k = 0; k < 3; k++) {
		PmPlan plan;
		PmOperation cr, fm;
		PmBackendCaps caps;
		char msg[256];

		memset(&cr, 0, sizeof cr);
		cr.kind = PM_OP_CREATE;
		cr.level = PM_KIND_LOGICAL;
		snprintf(cr.parent_id, sizeof cr.parent_id, "MBR 0");
		snprintf(cr.type, sizeof cr.type, "%s", types[k]);
		snprintf(cr.fs, sizeof cr.fs, "%s", fss[k]);
		cr.start_lba = regs[0].start_lba;
		cr.size_lba = 64 * mib;

		chk(pm_disk_clone(&sim, &d) == 0 &&
		    pm_op_apply_model(&sim, &cr, err, sizeof err) == 0,
		    "sd1(RO): preview CREATE LOGICAL OK");
		created = find_created_child_sim(&sim, cr.parent_id, cr.start_lba, cr.size_lba);
		snprintf(msg, sizeof msg, "sd1(RO): preview found %s for %s",
		    created ? created->id : "NULL", fss[k]);
		chk(created != NULL && strcmp(created->id, "MBR 6") == 0, msg);

		pm_plan_init(&plan);
		(void)pm_plan_add(&plan, &cr, err, sizeof err);
		memset(&fm, 0, sizeof fm);
		fm.kind = PM_OP_FORMAT;
		snprintf(fm.target_id, sizeof fm.target_id, "%s", created ? created->id : "");
		snprintf(fm.fs, sizeof fm.fs, "%s", fss[k]);
		(void)pm_plan_add(&plan, &fm, err, sizeof err);
		pm_disk_free(&sim);

		pm_backend_caps_probe(&caps);
		caps.device_backend = 1;
		caps.device_writable = 1;
		err[0] = '\0';
		snprintf(msg, sizeof msg, "sd1(RO): device plan validate CREATE+FORMAT MBR 6 (%s)", fss[k]);
		chk(pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0, msg);
		if (err[0]) fprintf(stderr, "  sd1 validate err: %s\n", err);
	}
	pm_disk_free(&d);
}

int
main(void)
{
	test_image_create_format_fs("ext4",  "Linux filesystem",     "ext4",  "ext4", 32, 1);
	test_image_create_format_fs("fat32", "FAT32",                "FAT32", "FAT",  40, 0);
	test_image_create_format_fs("ntfs",  "Microsoft Basic Data", "NTFS",  "NTFS", 32, 0);
	test_real_sd1_plan_readonly();
	printf("\nTOTAL: %d PASS, %d FAIL\n", pass_n, fail_n);
	return fail_n == 0 ? 0 : 1;
}
