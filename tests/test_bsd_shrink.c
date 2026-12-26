#include "pm_ffs.h"
#include "pm_identity.h"
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"
#include "pm_types.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <ufs/ffs/fs.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;

static void
check(int cond, const char *msg)
{
	if (!cond) {
		printf("BSD_SHRINK FAIL: %s\n", msg);
		failures++;
	} else {
		printf("BSD_SHRINK OK:   %s\n", msg);
	}
}

static int
sha256_file(const char *path, char out[65])
{
	unsigned char buf[65536];
	unsigned char *all = NULL;
	struct stat st;
	size_t done = 0;
	ssize_t n;
	int fd;
	unsigned char digest[32];

	fd = open(path, O_RDONLY);
	if (fd < 0 || fstat(fd, &st) != 0) {
		if (fd >= 0) close(fd);
		return -1;
	}
	all = malloc((size_t)st.st_size);
	if (all == NULL) {
		close(fd);
		return -1;
	}
	while (done < (size_t)st.st_size) {
		size_t want = (size_t)st.st_size - done;
		if (want > sizeof buf) want = sizeof buf;
		n = read(fd, all + done, want);
		if (n <= 0) {
			free(all);
			close(fd);
			return -1;
		}
		done += (size_t)n;
	}
	close(fd);
	pm_sha256(all, (size_t)st.st_size, digest);
	free(all);
	pm_sha256_hex(digest, out, 65);
	return 0;
}

static unsigned recorded_stages[16];
static size_t recorded_stage_count = 0;

static void
record_progress(unsigned stage, unsigned percent, void *arg)
{
	(void)percent;
	(void)arg;
	if (recorded_stage_count == 0 ||
	    recorded_stages[recorded_stage_count - 1] != stage) {
		if (recorded_stage_count < 16)
			recorded_stages[recorded_stage_count++] = stage;
	}
}

static int
run_cmd(char *const argv[])
{
	pid_t pid = fork();
	int status;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		int nullfd = open("/dev/null", O_WRONLY);
		if (nullfd >= 0) {
			dup2(nullfd, STDOUT_FILENO);
			dup2(nullfd, STDERR_FILENO);
			close(nullfd);
		}
		execv(argv[0], argv);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int
create_gpt_image_ss(const char *path, uint64_t bytes, uint32_t ss,
    PmDisk *out, char *err, size_t errlen)
{
	PmDisk init;
	PmDiskList list;
	int fd;

	unlink(path);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0 || close(fd) != 0)
		return -1;
	memset(&init, 0, sizeof init);
	init.scheme = PM_SCHEME_GPT;
	init.sector_size = ss;
	init.size = bytes;
	init.size_known = 1;
	init.total_sectors = bytes / ss;
	init.first_usable_lba = 34;
	init.last_usable_lba = init.total_sectors - 34;
	if (pm_image_write(path, &init, err, errlen) != 0)
		return -1;
	pm_disklist_init(&list);
	if (pm_image_load(path, &list, err, errlen) != 0 || list.count != 1) {
		pm_disklist_clear(&list);
		return -1;
	}
	*out = list.disks[0];
	return 0;
}

static int
copy_file_at(const char *src, const char *dst, uint64_t dst_off)
{
	unsigned char buf[65536];
	int in, out;
	ssize_t n;
	uint64_t pos = 0;

	in = open(src, O_RDONLY);
	out = open(dst, O_RDWR);
	if (in < 0 || out < 0) {
		if (in >= 0) close(in);
		if (out >= 0) close(out);
		return -1;
	}
	while ((n = read(in, buf, sizeof buf)) > 0) {
		if (pwrite(out, buf, (size_t)n, (off_t)(dst_off + pos)) != n) {
			close(in);
			close(out);
			return -1;
		}
		pos += (uint64_t)n;
	}
	close(in);
	close(out);
	return n == 0 ? 0 : -1;
}

static void
capability_and_rejection_tests(void)
{
	PmDisk disk;
	PmPartition *p;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	uint64_t min_lba, max_lba;
	int can_shrink = 0, can_grow = 0;
	char reason[256], err[512];
	const char *unsupported[] = { "ffsv2", "ufs1", "ufs2", "ffs" };
	size_t i;

	check(pm_fs_can_shrink_native("ffsv1", 1) == 1,
	    "pm_fs_can_shrink_native(ffsv1, image) == 1");
	check(pm_fs_can_shrink_native("ffsv2", 1) == 0,
	    "pm_fs_can_shrink_native(ffsv2, image) == 0");
	check(pm_fs_can_shrink_native("ufs1", 1) == 0,
	    "pm_fs_can_shrink_native(ufs1, image) == 0");
	check(pm_fs_can_shrink_native("ufs2", 1) == 0,
	    "pm_fs_can_shrink_native(ufs2, image) == 0");
	check(pm_fs_can_shrink_native("ffs", 1) == 0,
	    "pm_fs_can_shrink_native(ffs, image) == 0");

	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;

	for (i = 0; i < sizeof unsupported / sizeof unsupported[0]; i++) {
		memset(&disk, 0, sizeof disk);
		disk.scheme = PM_SCHEME_GPT;
		disk.image_backed = 1;
		disk.write_allowed = 1;
		disk.sector_size = 512;
		disk.size = 128ULL << 20;
		disk.size_known = 1;
		disk.total_sectors = disk.size / 512;
		disk.first_usable_lba = 34;
		disk.last_usable_lba = disk.total_sectors - 34;
		disk.parts = calloc(1, sizeof *disk.parts);
		disk.part_count = 1;
		p = &disk.parts[0];
		p->kind = PM_KIND_GPT;
		snprintf(p->id, sizeof p->id, "GPT 1");
		snprintf(p->type, sizeof p->type,
		    strncmp(unsupported[i], "ufs", 3) == 0 ? "FreeBSD UFS" : "NetBSD FFS");
		snprintf(p->fs, sizeof p->fs, "%s", unsupported[i]);
		p->fs_confirmed = 1;
		p->sector_size = 512;
		p->start = 1ULL << 20;
		p->size = 64ULL << 20;
		p->start_known = p->size_known = 1;

		check(pm_partition_resize_limits(&disk, p, &min_lba, &max_lba,
		    &can_shrink, &can_grow, reason, sizeof reason) == 0 &&
		    can_shrink == 0, unsupported[i]);

		pm_plan_init(&plan);
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_RESIZE;
		op.level = PM_KIND_GPT;
		snprintf(op.target_id, sizeof op.target_id, "GPT 1");
		op.start_lba = p->start / 512;
		op.size_lba = (32ULL << 20) / 512;
		pm_plan_add(&plan, &op, err, sizeof err);
		check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
		    "validate rejects unsupported BSD shrink");
		pm_disk_free(&disk);
	}

	/* Confirmed ffsv1: shrink allowed, min >= 8 MiB, unconfirmed rejected, multi-op rejected */
	memset(&disk, 0, sizeof disk);
	disk.scheme = PM_SCHEME_GPT;
	disk.image_backed = 1;
	disk.write_allowed = 1;
	disk.sector_size = 512;
	disk.size = 128ULL << 20;
	disk.size_known = 1;
	disk.total_sectors = disk.size / 512;
	disk.first_usable_lba = 34;
	disk.last_usable_lba = disk.total_sectors - 34;
	disk.parts = calloc(1, sizeof *disk.parts);
	disk.part_count = 1;
	p = &disk.parts[0];
	p->kind = PM_KIND_GPT;
	snprintf(p->id, sizeof p->id, "GPT 1");
	snprintf(p->type, sizeof p->type, "NetBSD FFS");
	snprintf(p->fs, sizeof p->fs, "ffsv1");
	p->fs_confirmed = 0;
	p->sector_size = 512;
	p->start = 1ULL << 20;
	p->size = 64ULL << 20;
	p->start_known = p->size_known = 1;
	check(pm_partition_resize_limits(&disk, p, &min_lba, &max_lba,
	    &can_shrink, &can_grow, reason, sizeof reason) == 0 &&
	    can_shrink == 0, "unconfirmed ffsv1 cannot shrink");

	p->fs_confirmed = 1;
	check(pm_partition_resize_limits(&disk, p, &min_lba, &max_lba,
	    &can_shrink, &can_grow, reason, sizeof reason) == 0 &&
	    can_shrink == 1 && min_lba == (8ULL << 20) / 512,
	    "confirmed ffsv1 can_shrink=1 and min_lba=8 MiB");

	/* Target < 8 MiB rejected */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_GPT;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	op.start_lba = p->start / 512;
	op.size_lba = (4ULL << 20) / 512;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "ffsv1 shrink < 8 MiB rejected");

	/* Multi-op plan with ffsv1 shrink rejected (must be single APPLY) */
	pm_plan_init(&plan);
	op.size_lba = (32ULL << 20) / 512;
	pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	op.start_lba = (66ULL << 20) / 512;
	op.size_lba = (16ULL << 20) / 512;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "ffsv1 shrink requires single-op APPLY");

	pm_disk_free(&disk);
}

static void
e2e_shrink_and_errors_test(uint32_t ss)
{
	char tmpl[] = "/tmp/pm-bsd-shrink.XXXXXX";
	char rootdir[256], fspath[256], imgpath[256], slicepath[256];
	char err[512], sha_before[65], sha_after[65], ssbuf[16], optbuf[64];
	PmDisk disk = {0}, out = {0};
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	PmFreeRegion regs[8];
	PmFfsv1Info info;
	int fd, nreg, r;
	uint64_t img_bytes = 96ULL << 20;
	uint64_t part_bytes = 64ULL << 20;
	uint64_t shrink_bytes = 28ULL << 20;
	uint64_t grow_bytes = 48ULL << 20;
	uint64_t part_start = 1ULL << 20;
	int i;

	if (mkdtemp(tmpl) == NULL) {
		check(0, "mkdtemp");
		return;
	}
	snprintf(rootdir, sizeof rootdir, "%s/root", tmpl);
	snprintf(fspath, sizeof fspath, "%s/fs.img", tmpl);
	snprintf(imgpath, sizeof imgpath, "%s/disk.img", tmpl);
	snprintf(slicepath, sizeof slicepath, "%s/slice.img", tmpl);
	mkdir(rootdir, 0755);

	/* Populate ~12 MiB of deterministic test files across subdirs */
	for (i = 0; i < 12; i++) {
		char sub[300], fp[340];
		unsigned char blk[65536];
		int k;
		snprintf(sub, sizeof sub, "%s/dir_%d", rootdir, i % 4);
		mkdir(sub, 0755);
		snprintf(fp, sizeof fp, "%s/file_%02d.bin", sub, i);
		fd = open(fp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		for (k = 0; k < 16; k++) {
			memset(blk, (unsigned char)(i * 17 + k * 3 + ss), sizeof blk);
			(void)write(fd, blk, sizeof blk);
		}
		close(fd);
	}

	snprintf(ssbuf, sizeof ssbuf, "%u", ss);
	snprintf(optbuf, sizeof optbuf, "version=1,bsize=%u,fsize=%u,density=4096",
	    ss == 4096 ? 32768U : 8192U, ss == 4096 ? 4096U : 1024U);
	{
		char *argv[] = {
			(char *)"/usr/sbin/makefs", (char *)"-t", (char *)"ffs",
			(char *)"-S", ssbuf, (char *)"-s", (char *)"64m",
			(char *)"-o", optbuf, fspath, rootdir, NULL
		};
		check(run_cmd(argv) == 0,
		    ss == 4096 ? "makefs 4096B populated ffsv1" : "makefs 512B populated ffsv1");
	}

	check(create_gpt_image_ss(imgpath, img_bytes, ss, &disk, err, sizeof err) == 0,
	    ss == 4096 ? "create 4096B GPT image" : "create 512B GPT image");
	check(disk.sector_size == ss, "reloaded disk sector_size matches");

	/* Create NetBSD FFS GPT partition */
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "NetBSD FFS");
	op.start_lba = part_start / ss;
	op.size_lba = part_bytes / ss;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0 &&
	    pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err) == 0,
	    "create NetBSD FFS partition");
	pm_disk_free(&disk);
	disk = out;

	/* Write populated FFSv1 into GPT 1 and reload */
	check(copy_file_at(fspath, imgpath, part_start) == 0,
	    "copy populated ffsv1 into GPT 1");
	pm_disk_free(&disk);
	pm_disklist_init(&list);
	check(pm_image_load(imgpath, &list, err, sizeof err) == 0 && list.count == 1,
	    "reload GPT image with populated ffsv1");
	disk = list.disks[0];
	check(disk.part_count == 1 && strcmp(disk.parts[0].fs, "ffsv1") == 0 &&
	    disk.parts[0].fs_confirmed, "probe detects confirmed ffsv1");

	/* Error Case 1: Insufficient space (12 MiB data -> 10 MiB target) leaves image untouched */
	check(sha256_file(imgpath, sha_before) == 0, "hash before no-space error");
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_GPT;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	op.start_lba = part_start / ss;
	op.size_lba = (10ULL << 20) / ss;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "no-space plan passes geometry validate");
	r = pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err);
	check(r != 0 && strstr(err, "brak miejsca") != NULL,
	    "no-space shrink rejected cleanly");
	check(sha256_file(imgpath, sha_after) == 0 && strcmp(sha_before, sha_after) == 0,
	    "image SHA256 and partition bounds 100% unchanged after no-space error");

	/* Error Case 2: Corrupted CG header rejected, image untouched */
	{
		char badpath[256], bad_sha1[65], bad_sha2[65];
		struct fs sb;
		uint64_t cg0_off;
		uint32_t zero = 0;
		PmDisk bdisk;

		snprintf(badpath, sizeof badpath, "%s/corrupt.img", tmpl);
		fd = open(badpath, O_RDWR | O_CREAT | O_TRUNC, 0600);
		(void)ftruncate(fd, (off_t)img_bytes);
		close(fd);
		copy_file_at(imgpath, badpath, 0);

		fd = open(badpath, O_RDWR);
		(void)pread(fd, &sb, sizeof sb, (off_t)(part_start + SBLOCK_UFS1));
		cg0_off = part_start + (uint64_t)cgtod(&sb, 0) * (uint64_t)sb.fs_fsize;
		(void)pwrite(fd, &zero, sizeof zero, (off_t)(cg0_off + 4)); /* corrupt cg_magic */
		close(fd);

		pm_disklist_init(&list);
		check(pm_image_load(badpath, &list, err, sizeof err) == 0 && list.count == 1,
		    "load image with corrupted CG header");
		bdisk = list.disks[0];
			check(sha256_file(badpath, bad_sha1) == 0, "hash corrupt image before shrink");
		op.size_lba = shrink_bytes / ss;
		pm_plan_init(&plan);
		pm_plan_add(&plan, &op, err, sizeof err);
		r = pm_plan_execute_image(badpath, &bdisk, &plan, &out, err, sizeof err);
		check(r != 0 && strstr(err, "grupy cylindrów") != NULL,
		    "corrupted CG header rejected before shrinking");
		check(sha256_file(badpath, bad_sha2) == 0 && strcmp(bad_sha1, bad_sha2) == 0,
		    "corrupted image SHA256 and bounds unchanged after error");
		pm_disk_free(&bdisk);
		unlink(badpath);
	}

	/* Positive Case: Real SHRINK 64 MiB -> 28 MiB in single APPLY with stage tracking */
	recorded_stage_count = 0;
	pm_format_set_progress(record_progress, NULL);
	pm_plan_init(&plan);
	op.size_lba = shrink_bytes / ss;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "ffsv1 shrink plan validates");
	r = pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err);
	pm_format_set_progress(NULL, NULL);
	if (r != 0)
		printf("  shrink err: %s\n", err);
	check(r == 0, ss == 4096 ? "ffsv1 4096B SHRINK 64M->28M OK" : "ffsv1 512B SHRINK 64M->28M OK");
	if (r == 0) {
		int seen_check = 0, seen_reloc = 0, seen_verify = 0, seen_bounds = 0, seen_reload = 0;
		size_t si;
		for (si = 0; si < recorded_stage_count; si++) {
			if (recorded_stages[si] == PM_SHRINK_CHECK) seen_check = 1;
			if (recorded_stages[si] == PM_SHRINK_RELOC && seen_check) seen_reloc = 1;
			if (recorded_stages[si] == PM_SHRINK_VERIFY && seen_reloc) seen_verify = 1;
			if (recorded_stages[si] == PM_SHRINK_BOUNDS && seen_verify) seen_bounds = 1;
			if (recorded_stages[si] == PM_SHRINK_RELOAD && seen_bounds) seen_reload = 1;
		}
		check(seen_check && seen_reloc && seen_verify && seen_bounds && seen_reload,
		    "all 5 SHRINK progress stages emitted in exact order");
		pm_disk_free(&disk);
		disk = out;
		check(disk.part_count == 1 && disk.parts[0].size == shrink_bytes &&
		    strcmp(disk.parts[0].fs, "ffsv1") == 0 && disk.parts[0].fs_confirmed,
		    "reloaded shrunk partition matches new size and confirmed ffsv1");

		nreg = pm_disk_free_regions(&disk, regs, 8, err, sizeof err);
		check(nreg >= 1 && regs[nreg - 1].size_bytes >= (part_bytes - shrink_bytes),
		    "recovered free space visible after shrunk partition");

		/* Independent pm_ffsv1_check_fd on extracted partition */
		check(pm_image_extract_partition(imgpath, &disk.parts[0], slicepath, err, sizeof err) == 0,
		    "extract shrunk partition");
		fd = open(slicepath, O_RDONLY);
		check(fd >= 0 && pm_ffsv1_check_fd(fd, shrink_bytes, ss, &info, err, sizeof err) == 0 &&
		    info.fs_bytes <= shrink_bytes,
		    "independent pm_ffsv1_check_fd PASS after shrink");
		if (fd >= 0) close(fd);
		unlink(slicepath);

		/* Follow-up GROW 28 MiB -> 48 MiB works on shrunk partition (regression + roundtrip) */
		pm_plan_init(&plan);
		op.size_lba = grow_bytes / ss;
		op.grow_fs = 1;
		pm_plan_add(&plan, &op, err, sizeof err);
		r = pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err);
		if (r != 0)
			printf("  grow err: %s\n", err);
		check(r == 0 && out.parts[0].size == grow_bytes &&
		    strcmp(out.parts[0].fs, "ffsv1") == 0,
		    ss == 4096 ? "ffsv1 4096B GROW 28M->48M after shrink OK" :
		    "ffsv1 512B GROW 28M->48M after shrink OK");
		if (r == 0) {
			pm_disk_free(&disk);
			disk = out;
		}
	}

	pm_disk_free(&disk);
	{
		char *rm[] = { (char *)"/bin/rm", (char *)"-rf", tmpl, NULL };
		(void)run_cmd(rm);
	}
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	capability_and_rejection_tests();
	e2e_shrink_and_errors_test(512);
	e2e_shrink_and_errors_test(4096);
	if (failures != 0) {
		printf("TEST_BSD_SHRINK FAIL (%d failures)\n", failures);
		return 1;
	}
	printf("TEST_BSD_SHRINK PASS\n");
	return 0;
}
