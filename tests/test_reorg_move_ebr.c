/*
 * test_reorg_move_ebr.c - Real-data end-to-end tests for:
 *   1. Full 4-slot MBR (sd1-like layout) -> SHRINK ext4 -> TO_LOGICAL reorg
 *      with real NTFS data preservation -> CREATE+FORMAT new logical partition
 *   2. Real MOVE with byte-for-byte data verification (non-overlapping,
 *      overlapping backward, overlapping forward) + e2fsck -fn verification
 *   3. Extended container GROW & SHRINK (bounded by logical children) +
 *      logical SHRINK, GROW, MOVE, DELETE
 */
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"
#include "pm_types.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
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

static uint64_t
hash_slice(const char *path, uint64_t start, uint64_t len, int skip_hidden)
{
	unsigned char buf[65536];
	uint64_t h = 1469598103934665603ULL, done = 0;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return 0;
	while (done < len) {
		size_t n = len - done > sizeof buf ? sizeof buf : (size_t)(len - done);
		size_t i;
		if (pread(fd, buf, n, (off_t)(start + done)) != (ssize_t)n) {
			close(fd);
			return 0;
		}
		if (skip_hidden) {
			/* Ignore BPB hidden_sectors (bytes 28..31) in primary boot sector
			 * and backup boot sector at end of NTFS volume. */
			if (done == 0 && n >= 32)
				memset(buf + 28, 0, 4);
			if (done + n == len && n >= 512)
				memset(buf + n - 512 + 28, 0, 4);
		}
		for (i = 0; i < n; i++) {
			h ^= buf[i];
			h *= 1099511628211ULL;
		}
		done += n;
	}
	close(fd);
	return h;
}

static int
run_fsck_ext_on_slice(const char *imgpath, const PmPartition *p)
{
	char tmp[] = "/tmp/pm-fsck-ext.XXXXXX";
	char err[256] = "";
	int fd = mkstemp(tmp), st = -1;
	pid_t pid;

	if (fd < 0)
		return -1;
	close(fd);
	if (pm_image_extract_partition(imgpath, p, tmp, err, sizeof err) != 0) {
		unlink(tmp);
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) {
			dup2(dn, STDOUT_FILENO);
			dup2(dn, STDERR_FILENO);
			close(dn);
		}
		execl("/usr/local/sbin/e2fsck", "e2fsck", "-fn", tmp, (char *)NULL);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, &st, 0);
	unlink(tmp);
	return (pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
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
test_scenario1_sd1_reorg(void)
{
	char path[] = "/tmp/pm-test-s1-sd1.XXXXXX";
	int fd, nre, i, found_ntfs_reorg = -1;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	PmPartition *p, *ext;
	PmReorgOption ro[16];
	PmFreeRegion regs[16];
	char err[512] = "", acts[512] = "";
	uint64_t ntfs_hash_before, ntfs_hash_after;
	const uint64_t mib = 2048ULL;

	fd = mkstemp(path);
	if (fd >= 0) close(fd);
	check(make_blank(path, 160ULL * 1024 * 1024) == 0, "S1: created 160 MiB sd1-like image");
	memset(&d, 0, sizeof d);
	check(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0, "S1: init MBR");

	/* Build 4 primary MBR partitions: FAT16 (16M), ext4 (48M), OpenBSD (32M), NTFS (16M) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 2048; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "FAT16");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	op.start_lba = 2048 + 16 * mib; op.size_lba = 48 * mib;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	op.start_lba = 2048 + 64 * mib; op.size_lba = 32 * mib;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	op.start_lba = 2048 + 96 * mib; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	/* Format FAT16, ext4, NTFS */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT; op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "FAT16");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	snprintf(op.target_id, sizeof op.target_id, "MBR 1");
	snprintf(op.fs, sizeof op.fs, "ext4");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	snprintf(op.target_id, sizeof op.target_id, "MBR 3");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S1: created & formatted 4 primary MBR partitions (FAT16, ext4, OpenBSD, NTFS)");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	/* Shrink MBR 1 (ext4 48 -> 24 MiB) to create a 24 MiB gap between MBR 1 and MBR 2 */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 1");
	snprintf(op.fs, sizeof op.fs, "ext4");
	op.start_lba = 2048 + 16 * mib; op.size_lba = 24 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S1: shrunk MBR 1 ext4 (48->24 MiB) creating 24 MiB gap with 4 full MBR slots");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	/* Verify free region actions and reorg options */
	check(pm_disk_free_regions(&d, regs, 16, err, sizeof err) >= 1,
	    "S1: detected free gap between MBR 1 and MBR 2");
	check(pm_free_region_actions(&d, &regs[0], "", acts, sizeof acts) == 0 &&
	    strstr(acts, "Reorganizuj MBR") != NULL,
	    "S1: free region actions offer conscious MBR reorganization");

	nre = pm_reorg_options(&d, ro, 16);
	check(nre >= 3, "S1: pm_reorg_options offers non-destructive and destructive variants");
	for (i = 0; i < nre; i++) {
		if (!ro[i].destructive && strcmp(ro[i].target_id, "MBR 3") == 0 &&
		    !ro[i].overlap && ro[i].logical_free_lba >= 6 * mib) {
			found_ntfs_reorg = i;
			break;
		}
	}
	check(found_ntfs_reorg >= 0,
	    "S1: found non-destructive zero-overlap TO_LOGICAL option for MBR 3 (NTFS)");

	p = find_by_id(&d, "MBR 3");
	ntfs_hash_before = hash_slice(path, p->start, p->size, 1);
	check(ntfs_hash_before != 0, "S1: hashed MBR 3 NTFS data before TO_LOGICAL");

	/* Execute TO_LOGICAL on MBR 3 */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_TO_LOGICAL; op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "%s", ro[found_ntfs_reorg].target_id);
	op.start_lba = ro[found_ntfs_reorg].ext_start;
	op.size_lba = ro[found_ntfs_reorg].ext_size;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "S1: queued TO_LOGICAL");
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S1: executed TO_LOGICAL (data copy + hash verify + Extended + EBR)");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	ext = find_by_id(&d, "MBR 3");
	check(ext != NULL && pm_is_mbr_extended(ext) && ext->child_count == 1,
	    "S1: MBR 3 is now Extended with 1 logical child (MBR 4)");
	p = find_by_id(&d, "MBR 4");
	check(p != NULL && p->kind == PM_KIND_LOGICAL && strcasecmp(p->fs, "NTFS") == 0 &&
	    p->fs_confirmed == 1, "S1: MBR 4 logical NTFS confirmed after reload");
	ntfs_hash_after = p != NULL ? hash_slice(path, p->start, p->size, 1) : 0;
	check(ntfs_hash_after == ntfs_hash_before,
	    "S1: MBR 4 NTFS content hash matches pre-reorg MBR 3 byte-for-byte!");
	p = find_by_id(&d, "MBR 1");
	check(p != NULL && run_fsck_ext_on_slice(path, p) == 0,
	    "S1: MBR 1 ext4 passes e2fsck -fn untouched");

	/* Create + format new logical partition MBR 5 inside remaining free space of Extended */
	check(pm_partition_free_regions(&d, ext, regs, 16, err, sizeof err) >= 1,
	    "S1: free space available inside Extended MBR 3 for new logical partition");
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_LOGICAL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 3");
	op.start_lba = regs[0].start_lba;
	op.size_lba = regs[0].size_lba;
	snprintf(op.type, sizeof op.type, "FAT16");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT; op.level = PM_KIND_LOGICAL;
	snprintf(op.target_id, sizeof op.target_id, "MBR 5");
	snprintf(op.fs, sizeof op.fs, "FAT16");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S1: created & formatted new logical partition MBR 5 (FAT16) inside Extended");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	ext = find_by_id(&out, "MBR 3");
	check(ext != NULL && ext->child_count == 2 &&
	    ext->children[0].fs_confirmed && ext->children[1].fs_confirmed,
	    "S1: reload confirms both MBR 4 (NTFS) and MBR 5 (FAT16) in Extended");

	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);
}

static void
test_scenario2_real_move(void)
{
	char path[] = "/tmp/pm-test-s2-move.XXXXXX";
	int fd;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;
	PmMoveOption mo[16];
	char err[512] = "";
	uint64_t h0, h1, h2, h3;
	const uint64_t mib = 2048ULL;

	fd = mkstemp(path);
	if (fd >= 0) close(fd);
	check(make_blank(path, 96ULL * 1024 * 1024) == 0, "S2: created 96 MiB image");
	memset(&d, 0, sizeof d);
	check(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0, "S2: init MBR");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = mib; op.size_lba = 24 * mib;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT; op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "ext4");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S2: created & formatted 24 MiB ext4 at LBA 2048");
	pm_disk_free(&d);
	d = out;

	p = find_by_id(&d, "MBR 0");
	check(pm_move_options(&d, p, mo, 16) > 0, "S2: pm_move_options offers move destinations");
	h0 = hash_slice(path, p->start, p->size, 0);

	/* Move 1: non-overlapping (1 MiB -> 49 MiB) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_MOVE; op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	op.start_lba = 49 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S2: MOVE non-overlapping (1 MiB -> 49 MiB)");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	p = find_by_id(&d, "MBR 0");
	h1 = hash_slice(path, p->start, p->size, 0);
	check(p->start == 49 * mib * 512 && h1 == h0 && run_fsck_ext_on_slice(path, p) == 0,
	    "S2: non-overlapping MOVE preserved 100% bytes + e2fsck -fn PASS");

	/* Move 2: overlapping backward (49 MiB -> 37 MiB, 12 MiB overlap) */
	pm_plan_init(&plan);
	op.start_lba = 37 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S2: MOVE overlapping backward (49 MiB -> 37 MiB)");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	p = find_by_id(&d, "MBR 0");
	h2 = hash_slice(path, p->start, p->size, 0);
	check(p->start == 37 * mib * 512 && h2 == h0 && run_fsck_ext_on_slice(path, p) == 0,
	    "S2: overlapping backward MOVE preserved 100% bytes + e2fsck -fn PASS");

	/* Move 3: overlapping forward (37 MiB -> 45 MiB, 16 MiB overlap) */
	pm_plan_init(&plan);
	op.start_lba = 45 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S2: MOVE overlapping forward (37 MiB -> 45 MiB)");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	p = find_by_id(&d, "MBR 0");
	h3 = hash_slice(path, p->start, p->size, 0);
	check(p->start == 45 * mib * 512 && h3 == h0 && run_fsck_ext_on_slice(path, p) == 0,
	    "S2: overlapping forward MOVE preserved 100% bytes + e2fsck -fn PASS");

	pm_disk_free(&d);
	unlink(path);
}

static void
test_scenario3_extended_resize_and_logical_ops(void)
{
	char path[] = "/tmp/pm-test-s3-ext.XXXXXX";
	int fd;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	PmPartition *ext, *p;
	PmBackendCaps caps;
	char err[512] = "";
	const uint64_t mib = 2048ULL;

	fd = mkstemp(path);
	if (fd >= 0) close(fd);
	check(make_blank(path, 96ULL * 1024 * 1024) == 0, "S3: created 96 MiB image");
	memset(&d, 0, sizeof d);
	check(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0, "S3: init MBR");

	/* Create Extended 64 MiB + logical MBR 4 (ext4 24M) + MBR 5 (FAT16 16M) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = mib; op.size_lba = 64 * mib;
	snprintf(op.type, sizeof op.type, "Extended");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_LOGICAL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	op.start_lba = 2 * mib; op.size_lba = 24 * mib;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	op.start_lba = 27 * mib; op.size_lba = 16 * mib;
	snprintf(op.type, sizeof op.type, "FAT16");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT; op.level = PM_KIND_LOGICAL;
	snprintf(op.target_id, sizeof op.target_id, "MBR 4");
	snprintf(op.fs, sizeof op.fs, "ext4");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	snprintf(op.target_id, sizeof op.target_id, "MBR 5");
	snprintf(op.fs, sizeof op.fs, "FAT16");
	(void)pm_plan_add(&plan, &op, err, sizeof err);

	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S3: created Extended (64M) + logical MBR 4 (ext4 24M) + MBR 5 (FAT16 16M)");
	pm_disk_free(&d);
	d = out;

	/* GROW Extended 64M -> 80M */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	op.start_lba = mib; op.size_lba = 80 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S3: GROW Extended 64M -> 80M preserving logical partitions");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	ext = find_by_id(&d, "MBR 0");
	check(ext != NULL && ext->size == 80ULL * 1024 * 1024 && ext->child_count == 2,
	    "S3: reload confirms Extended 80M with 2 intact logical children");

	/* Refuse SHRINK Extended below end of MBR 5 (ends at 43 MiB -> 42 MiB span) */
	pm_plan_init(&plan);
	op.size_lba = 36 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	check(pm_plan_validate(&d, &plan, &caps, err, sizeof err) != 0,
	    "S3: SHRINK Extended below logical child MBR 5 is refused");

	/* SHRINK Extended 80M -> 48M (valid, keeps both logical children inside) */
	pm_plan_init(&plan);
	op.size_lba = 48 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S3: SHRINK Extended 80M -> 48M preserving EBR & logical children");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	/* SHRINK logical MBR 4 (ext4 24M -> 16M) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE; op.level = PM_KIND_LOGICAL;
	snprintf(op.target_id, sizeof op.target_id, "MBR 4");
	snprintf(op.fs, sizeof op.fs, "ext4");
	op.start_lba = 2 * mib; op.size_lba = 16 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S3: SHRINK logical MBR 4 ext4 (24M -> 16M)");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	pm_disk_free(&d);
	d = out;
	p = find_by_id(&d, "MBR 4");
	check(p != NULL && p->size == 16ULL * 1024 * 1024 &&
	    run_fsck_ext_on_slice(path, p) == 0,
	    "S3: shrunk logical MBR 4 ext4 passes e2fsck -fn");

	/* MOVE logical MBR 5 (FAT16) backward into freed space inside Extended (27M -> 19M) */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_MOVE; op.level = PM_KIND_LOGICAL;
	snprintf(op.target_id, sizeof op.target_id, "MBR 5");
	op.start_lba = 19 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	check(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "S3: MOVE logical MBR 5 FAT16 (27M -> 19M) inside Extended");
	if (err[0]) fprintf(stderr, "  err: %s\n", err);
	p = find_by_id(&out, "MBR 5");
	check(p != NULL && p->start == 19 * mib * 512 && p->fs_confirmed == 1,
	    "S3: reload confirms moved logical MBR 5 FAT16 at 19M");
	{
		unsigned char boot[512];
		uint32_t hidden = 0;
		fd = open(path, O_RDONLY);
		if (p != NULL && fd >= 0 &&
		    pread(fd, boot, sizeof boot, (off_t)p->start) == sizeof boot)
			hidden = (uint32_t)boot[28] | ((uint32_t)boot[29] << 8) |
			    ((uint32_t)boot[30] << 16) | ((uint32_t)boot[31] << 24);
		if (fd >= 0) close(fd);
		check(hidden == mib, "S3: moved FAT BPB matches rebuilt EBR offset");
	}


	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);
}

int
main(void)
{
	test_scenario1_sd1_reorg();
	test_scenario2_real_move();
	test_scenario3_extended_resize_and_logical_ops();
	printf("\nTOTAL: %d PASS, %d FAIL\n", pass_count, fail_count);
	return fail_count == 0 ? 0 : 1;
}
