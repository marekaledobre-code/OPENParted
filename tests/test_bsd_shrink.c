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
	const char *unsupported[] = { "ffs" };
	size_t i;

	check(pm_fs_can_shrink_native("ffsv1", 1) == 1,
	    "pm_fs_can_shrink_native(ffsv1, image) == 1");
	check(pm_fs_can_shrink_native("ffsv2", 1) == 0,
	    "pm_fs_can_shrink_native(ffsv2, image) == 0");
	check(pm_fs_can_shrink_offline("ffsv2", 1) == 1,
	    "pm_fs_can_shrink_offline(ffsv2, image) == 1");
	check(pm_fs_can_shrink_offline("ufs1", 1) == 1,
	    "pm_fs_can_shrink_offline(ufs1, image) == 1");
	check(pm_fs_can_shrink_offline("ufs2", 1) == 1,
	    "pm_fs_can_shrink_offline(ufs2, image) == 1");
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

	/* Device-mode (image_backed=0) limits & diagnostic checks for all 4 BSD variants */
	{
		const char *variants[] = { "ffsv1", "ffsv2", "ufs1", "ufs2" };
		size_t vi;
		disk.image_backed = 0;
		disk.parts[0].size = (disk.last_usable_lba + 1 - (disk.parts[0].start / 512)) * 512;
		for (vi = 0; vi < 4; vi++) {
			int expect_avail = (vi == 0) ? pm_fs_can_shrink_native("ffsv1", 0) :
			    pm_fs_can_shrink_offline(variants[vi], 0);
			snprintf(disk.parts[0].fs, sizeof disk.parts[0].fs, "%s", variants[vi]);
			disk.parts[0].fs_confirmed = 0;
			reason[0] = '\0';
			check(pm_partition_resize_limits(&disk, &disk.parts[0],
			    &min_lba, &max_lba, &can_shrink, &can_grow, reason, sizeof reason) == 0 &&
			    can_shrink == 0 && strstr(reason, "nie jest obsługiwane") == NULL,
			    "device-mode unconfirmed BSD FS gives accurate diagnostic");

			disk.parts[0].fs_confirmed = 1;
			reason[0] = '\0';
			check(pm_partition_resize_limits(&disk, &disk.parts[0],
			    &min_lba, &max_lba, &can_shrink, &can_grow, reason, sizeof reason) == 0 &&
			    can_shrink == expect_avail,
			    "device-mode confirmed BSD FS can_shrink matches trusted tool availability");
			if (!expect_avail) {
				check(strstr(reason, "/usr/local/sbin/openparted") != NULL &&
				    strstr(reason, "nie jest obsługiwane") == NULL,
				    "device-mode missing tools reason names /usr/local/sbin/openparted");
			}
		}
	}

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


#include <signal.h>

static int
run_fsck_at(const char *fs, const char *imgpath, uint64_t ofs)
{
	char ofsbuf[32];
	char *argv[8];
	int n = 0;

	snprintf(ofsbuf, sizeof ofsbuf, "%llu", (unsigned long long)ofs);
	if (strcasecmp(fs, "ffsv2") == 0) {
		argv[n++] = (char *)"bin/fsck_netbsd";
		argv[n++] = (char *)"-F";
	} else {
		argv[n++] = (char *)"bin/fsck_freebsd";
	}
	argv[n++] = (char *)"-f";
	argv[n++] = (char *)"-n";
	if (ofs != 0) {
		argv[n++] = (char *)"-O";
		argv[n++] = ofsbuf;
	}
	argv[n++] = (char *)imgpath;
	argv[n] = NULL;
	return run_cmd(argv);
}

static int
run_verify_against(const char *fs, const char *ref_part, uint64_t ref_bytes,
    const char *imgpath, uint64_t dst_ofs, uint64_t dst_bytes, int ignore_fsmnt)
{
	/* Verify dst slice against ref_part (migrate_bsd_ufs --verify expects dst at ofs 0,
	 * so we swap src/dst: src = imgpath@dst_ofs, dst = ref_part@0 — verification is symmetric!). */
	char ofsbuf[32], dbytesbuf[32];
	char *argv[10];

	(void)ref_bytes;
	snprintf(ofsbuf, sizeof ofsbuf, "%llu", (unsigned long long)dst_ofs);
	snprintf(dbytesbuf, sizeof dbytesbuf, "%llu", (unsigned long long)dst_bytes);
	argv[0] = (char *)"bin/migrate_bsd_ufs";
	argv[1] = (char *)"--verify";
	argv[2] = (char *)fs;
	argv[3] = (char *)imgpath;
	argv[4] = ofsbuf;
	argv[5] = dbytesbuf;
	argv[6] = (char *)ref_part;
	argv[7] = ignore_fsmnt ? (char *)"--ignore-fsmnt" : NULL;
	argv[8] = NULL;
	return run_cmd(argv);
}

static void
e2e_offline_bsd_shrink_test(const char *fs, const char *ptype, uint32_t ss)
{
	char tmpl[] = "/tmp/pm_bsd_off_XXXXXX";
	char imgpath[256], refpath[256], badimg[256], err[512], label[160];
	char hash_before[65], hash_after[65], ofsbuf[32], ssbuf[16], szbuf[32];
	PmDisk disk, out;
	memset(&out, 0, sizeof out);
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmFreeRegion regs[8];
	uint64_t img_bytes = 256ULL << 20;
	uint64_t part_bytes = 192ULL << 20;
	uint64_t shrink_bytes = 32ULL << 20;
	uint64_t grow_bytes = 96ULL << 20;
	uint64_t min_lba = 0, max_lba = 0;
	int can_shrink = 0, can_grow = 0;
	size_t nreg;
	int r, fd;

	if (mkdtemp(tmpl) == NULL) {
		check(0, "mkdtemp offline test");
		return;
	}
	snprintf(imgpath, sizeof imgpath, "%s/disk.img", tmpl);
	snprintf(refpath, sizeof refpath, "%s/ref.img", tmpl);
	snprintf(badimg, sizeof badimg, "%s/bad.img", tmpl);

	check(create_gpt_image_ss(imgpath, img_bytes, ss, &disk, err, sizeof err) == 0,
	    "create GPT image for offline BSD shrink");

	/* Create 192 MiB partition */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	op.start_lba = (1ULL << 20) / ss;
	op.size_lba = part_bytes / ss;
	snprintf(op.type, sizeof op.type, "%s", ptype);
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "plan create BSD partition");
	check(pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err) == 0,
	    "execute create BSD partition");
	pm_disk_free(&disk);
	disk = out;

	/* Format standalone ref image with newfs + populate via seed_bsd_ufs + copy into GPT */
	fd = open(refpath, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) close(fd);
	snprintf(ssbuf, sizeof ssbuf, "%u", ss);
	snprintf(szbuf, sizeof szbuf, "%llu", (unsigned long long)part_bytes);
	{
		char *mk[] = {
			(char *)(strcasecmp(fs, "ffsv2") == 0 ? "bin/newfs_netbsd" : "bin/newfs_freebsd"),
			(char *)(strcasecmp(fs, "ufs1") == 0 ? "1" : "2"),
			ssbuf, refpath, szbuf, NULL
		};
		check(run_cmd(mk) == 0, "newfs ref BSD partition");
	}
	{
		char *sd[] = { (char *)"build/seed_bsd_ufs", (char *)fs, refpath, (char *)"0", NULL };
		check(run_cmd(sd) == 0, "seed rich BSD partition fixture");
	}
	check(run_fsck_at(fs, refpath, 0) == 0, "seeded source passes independent fsck");
	check(copy_file_at(refpath, imgpath, disk.parts[0].start) == 0,
	    "write populated BSD partition into GPT image");

	/* Reload GPT image and confirm detection */
	pm_disk_free(&disk);
	pm_disklist_init(&list);
	check(pm_image_load(imgpath, &list, err, sizeof err) == 0 && list.count == 1,
	    "reload populated BSD GPT image");
	disk = list.disks[0];
	snprintf(label, sizeof label, "%s %uB detected confirmed & shrinkable", fs, ss);
	pm_partition_resize_limits(&disk, &disk.parts[0], &min_lba, &max_lba,
	    &can_shrink, &can_grow, NULL, 0);
	check(disk.part_count == 1 && strcasecmp(disk.parts[0].fs, fs) == 0 &&
	    disk.parts[0].fs_confirmed && can_shrink == 1 && can_grow == 1, label);

	check(sha256_file(imgpath, hash_before) == 0, "SHA-256 disk image before negative tests");

	/* Negative 1: corrupted / dirty / unsupported feature FS rejected, image intact */
	{
		const char *badmodes[3];
		size_t bm;
		if (strcasecmp(fs, "ffsv2") == 0) {
			badmodes[0] = "dirty"; badmodes[1] = "snap"; badmodes[2] = "wapbl";
		} else {
			badmodes[0] = "dirty"; badmodes[1] = "snap"; badmodes[2] = "suj";
		}
		for (bm = 0; bm < 3; bm++) {
			char *cp[] = { (char *)"/bin/cp", imgpath, badimg, NULL };
			char bhash1[65], bhash2[65];
			snprintf(ofsbuf, sizeof ofsbuf, "%llu", (unsigned long long)disk.parts[0].start);
			check(run_cmd(cp) == 0, "copy bad test image");
			{
				char *co[] = { (char *)"build/seed_bsd_ufs", (char *)"--corrupt",
					(char *)fs, badimg, ofsbuf, (char *)badmodes[bm], NULL };
				check(run_cmd(co) == 0, "inject fault into test image");
			}
			check(sha256_file(badimg, bhash1) == 0, "hash bad image before shrink");
			pm_plan_init(&plan);
			memset(&op, 0, sizeof op);
			op.kind = PM_OP_RESIZE;
			snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
			op.size_lba = shrink_bytes / ss;
			pm_plan_add(&plan, &op, err, sizeof err);
			r = pm_plan_execute_image(badimg, &disk, &plan, &out, err, sizeof err);
			check(r != 0, "reject unsafe/dirty/snapshot/journaled BSD FS");
			check(sha256_file(badimg, bhash2) == 0 && strcmp(bhash1, bhash2) == 0,
			    "rejected bad image remains byte-for-byte untouched");
			unlink(badimg);
		}
	}

	/* Negative 2: unwritable/missing workspace dir rejected, source intact */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
	op.size_lba = shrink_bytes / ss;
	snprintf(op.backup_dir, sizeof op.backup_dir, "/nonexistent_openparted_dir_999");
	pm_plan_add(&plan, &op, err, sizeof err);
	r = pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err);
	check(r != 0, "reject invalid workspace directory");
	check(sha256_file(imgpath, hash_after) == 0 && strcmp(hash_before, hash_after) == 0,
	    "source image byte-for-byte untouched after workspace error");

	/* Negative 3: mid-operation SIGKILL interruption leaves original image intact */
	{
		pid_t cpid = fork();
		if (cpid == 0) {
			PmDisk cout;
			pm_plan_init(&plan);
			memset(&op, 0, sizeof op);
			op.kind = PM_OP_RESIZE;
			snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
			op.size_lba = shrink_bytes / ss;
			pm_plan_add(&plan, &op, err, sizeof err);
			(void)pm_plan_execute_image(imgpath, &disk, &plan, &cout, err, sizeof err);
			_exit(0);
		}
		if (cpid > 0) {
			int st = 0;
			usleep(30000);
			(void)kill(cpid, SIGKILL);
			(void)waitpid(cpid, &st, 0);
			/* Clean any leftover .pmtmp.<cpid> */
			snprintf(badimg, sizeof badimg, "%s.pmtmp.%ld", imgpath, (long)cpid);
			unlink(badimg);
		}
		check(sha256_file(imgpath, hash_after) == 0 && strcmp(hash_before, hash_after) == 0,
		    "source image byte-for-byte intact after mid-APPLY SIGKILL");
	}

	/* Positive: SHRINK 192 MiB -> 32 MiB via single RESIZE + APPLY */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
	op.size_lba = shrink_bytes / ss;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "plan offline BSD shrink");
	recorded_stage_count = 0;
	pm_format_set_progress(record_progress, NULL);
	r = pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err);
	pm_format_set_progress(NULL, NULL);
	if (r != 0)
		printf("  offline shrink err: %s\n", err);
	snprintf(label, sizeof label, "%s %uB SHRINK 192M->32M OK", fs, ss);
	check(r == 0, label);
	if (r == 0) {
		int s1 = 0, s2 = 0, s3 = 0, s4 = 0, s5 = 0, s6 = 0;
		size_t si;
		for (si = 0; si < recorded_stage_count; si++) {
			if (recorded_stages[si] == PM_SHRINK_CHECK) s1 = 1;
			if (recorded_stages[si] == PM_SHRINK_RELOC && s1) s2 = 1;
			if (recorded_stages[si] == PM_SHRINK_VERIFY && s2) s3 = 1;
			if (recorded_stages[si] == PM_SHRINK_WRITE && s3) s4 = 1;
			if (recorded_stages[si] == PM_SHRINK_BOUNDS && s4) s5 = 1;
			if (recorded_stages[si] == PM_SHRINK_RELOAD && s5) s6 = 1;
		}
		check(s1 && s2 && s3 && s4 && s5 && s6,
		    "all 6 offline SHRINK progress stages emitted in exact order");
		pm_disk_free(&disk);
		disk = out;
		check(disk.part_count == 1 && disk.parts[0].size == shrink_bytes &&
		    strcasecmp(disk.parts[0].fs, fs) == 0 && disk.parts[0].fs_confirmed,
		    "reloaded shrunk BSD partition matches new size and confirmed FS");

		nreg = pm_disk_free_regions(&disk, regs, 8, err, sizeof err);
		check(nreg >= 1 && regs[nreg - 1].size_bytes >= (part_bytes - shrink_bytes),
		    "recovered free space visible after shrunk BSD partition");

		/* Independent upstream fsck directly at partition offset */
		check(run_fsck_at(fs, imgpath, disk.parts[0].start) == 0,
		    "independent upstream fsck PASS on shrunk partition");
		/* Independent SHA-256 + metadata + hardlinks + extattrs/ACLs verification */
		check(run_verify_against(fs, refpath, part_bytes, imgpath,
		    disk.parts[0].start, shrink_bytes, 0) == 0,
		    "independent SHA-256 + metadata + extattr/ACL verification PASS after shrink");

		/* Follow-up GROW 32 MiB -> 96 MiB after SHRINK */
		pm_plan_init(&plan);
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_RESIZE;
		snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
		op.size_lba = grow_bytes / ss;
		op.grow_fs = 1;
		pm_plan_add(&plan, &op, err, sizeof err);
		r = pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err);
		if (r != 0)
			printf("  grow-after-shrink err: %s\n", err);
		snprintf(label, sizeof label, "%s %uB GROW 32M->96M after shrink OK", fs, ss);
		check(r == 0 && out.parts[0].size == grow_bytes &&
		    strcasecmp(out.parts[0].fs, fs) == 0, label);
		if (r == 0) {
			pm_disk_free(&disk);
			disk = out;
			check(run_fsck_at(fs, imgpath, disk.parts[0].start) == 0,
			    "independent upstream fsck PASS after GROW-after-SHRINK");
			check(run_verify_against(fs, refpath, part_bytes, imgpath,
			    disk.parts[0].start, grow_bytes, 1) == 0,
			    "SHA-256 + metadata + extattr/ACL verification PASS after GROW-after-SHRINK");
		}
	}

	pm_disk_free(&disk);
	{
		char *rm[] = { (char *)"/bin/rm", (char *)"-rf", tmpl, NULL };
		(void)run_cmd(rm);
	}
}

static void
large_sparse_offline_shrink_test(const char *fs, const char *ptype)
{
	/* Large multi-CG test: 128 GiB sparse GPT (4096 B sectors), 3 GiB -> 1 GiB SHRINK */
	char tmpl[] = "/tmp/pm_bsd_lg_XXXXXX";
	char imgpath[256], err[512], label[160], ofsbuf[32];
	PmDisk disk, out;
	memset(&out, 0, sizeof out);
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmFreeRegion regs[8];
	uint32_t ss = 4096;
	uint64_t img_bytes = 1024ULL << 20;
	uint64_t part_bytes = 768ULL << 20;
	uint64_t shrink_bytes = 128ULL << 20;
	int r;

	if (mkdtemp(tmpl) == NULL) {
		check(0, "mkdtemp large sparse test");
		return;
	}
	snprintf(imgpath, sizeof imgpath, "%s/disk4g.img", tmpl);

	check(create_gpt_image_ss(imgpath, img_bytes, ss, &disk, err, sizeof err) == 0,
	    "create 1 GiB multi-CG sparse GPT image (4096B)");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	op.start_lba = (1ULL << 20) / ss;
	op.size_lba = part_bytes / ss;
	snprintf(op.type, sizeof op.type, "%s", ptype);
	r = (pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
	    pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err) == 0) ? 0 : -1;
	if (r != 0) printf("  create 3G err: %s\n", err);
	check(r == 0, "create 768 MiB GPT partition");
	if (r != 0) goto done;
	pm_disk_free(&disk);
	disk = out;

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
	snprintf(op.fs, sizeof op.fs, "%s", fs);
	r = (pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
	    pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err) == 0) ? 0 : -1;
	if (r != 0) printf("  format 3G err: %s\n", err);
	check(r == 0, "FORMAT 768 MiB BSD partition");
	if (r != 0) goto done;
	pm_disk_free(&disk);
	disk = out;

	/* Seed files directly in the LAST CG (~3 GiB offset!) */
	snprintf(ofsbuf, sizeof ofsbuf, "%llu", (unsigned long long)disk.parts[0].start);
	{
		char *sd[] = { (char *)"build/seed_bsd_ufs", (char *)fs, imgpath, ofsbuf, NULL };
		check(run_cmd(sd) == 0, "seed files in last CG of 768 MiB partition");
	}
	check(run_fsck_at(fs, imgpath, disk.parts[0].start) == 0,
	    "768 MiB seeded source passes independent fsck");

	pm_disk_free(&disk);
	pm_disklist_init(&list);
	check(pm_image_load(imgpath, &list, err, sizeof err) == 0 && list.count == 1,
	    "reload 768 MiB GPT image");
	disk = list.disks[0];

	/* Shrink 3 GiB -> 1 GiB via single RESIZE + APPLY */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
	op.size_lba = shrink_bytes / ss;
	pm_plan_add(&plan, &op, err, sizeof err);
	r = pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err);
	if (r != 0)
		printf("  3G shrink err: %s\n", err);
	snprintf(label, sizeof label, "%s 768 MiB -> 128 MiB SHRINK OK", fs);
	check(r == 0, label);
	if (r == 0) {
		size_t nreg;
		pm_disk_free(&disk);
		disk = out;
		check(disk.part_count == 1 && disk.parts[0].size == shrink_bytes &&
		    strcasecmp(disk.parts[0].fs, fs) == 0 && disk.parts[0].fs_confirmed,
		    "768 MiB shrunk partition reloaded as 128 MiB confirmed FS");
		nreg = pm_disk_free_regions(&disk, regs, 8, err, sizeof err);
		check(nreg >= 1 && regs[nreg - 1].size_bytes >= (part_bytes - shrink_bytes),
		    "640 MiB recovered free space visible after 768M->128M shrink");
		check(run_fsck_at(fs, imgpath, disk.parts[0].start) == 0,
		    "independent upstream fsck PASS on 768M->128M shrunk partition");
	}

done:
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
	e2e_offline_bsd_shrink_test("ffsv2", "NetBSD FFS", 512);
	e2e_offline_bsd_shrink_test("ffsv2", "NetBSD FFS", 4096);
	large_sparse_offline_shrink_test("ffsv2", "NetBSD FFS");
	e2e_offline_bsd_shrink_test("ufs1", "FreeBSD UFS", 512);
	e2e_offline_bsd_shrink_test("ufs1", "FreeBSD UFS", 4096);
	large_sparse_offline_shrink_test("ufs1", "FreeBSD UFS");
	e2e_offline_bsd_shrink_test("ufs2", "FreeBSD UFS", 512);
	e2e_offline_bsd_shrink_test("ufs2", "FreeBSD UFS", 4096);
	large_sparse_offline_shrink_test("ufs2", "FreeBSD UFS");
	if (failures != 0) {
		printf("TEST_BSD_SHRINK FAIL (%d failures)\n", failures);
		return 1;
	}
	printf("TEST_BSD_SHRINK PASS\n");
	return 0;
}
