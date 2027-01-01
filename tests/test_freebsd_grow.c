#include "pm_image.h"
#include "pm_identity.h"
#include "pm_model.h"
#include "pm_ops.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sha2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define SBLOCK_UFS1_OFF 8192ULL
#define SBLOCK_UFS2_OFF 65536ULL
#define SB_OFF_NCG 44
#define SB_OFF_FSIZE 52
#define SB_OFF_OLD_CSADDR 152
#define SB_OFF_FPG 188
#define SB_OFF_CSADDR 1096

static int failures;

static void
check(int cond, const char *msg)
{
	if (cond) {
		printf("OK   %s\n", msg);
	} else {
		fprintf(stderr, "FAIL %s\n", msg);
		failures++;
	}
}

static int
run_cmd(char *const argv[])
{
	pid_t pid;
	int status = 0;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) {
			dup2(dn, STDOUT_FILENO);
			dup2(dn, STDERR_FILENO);
			if (dn > 2)
				close(dn);
		}
		execv(argv[0], argv);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static const char *
find_newfs_freebsd(void)
{
	if (access("bin/newfs_freebsd", X_OK) == 0)
		return "bin/newfs_freebsd";
	return "/usr/local/sbin/openparted/newfs_freebsd";
}

static int
is_ufs1(const char *fs)
{
	return strcasecmp(fs, "ufs1") == 0;
}

static int
run_fsck_freebsd(const char *path, uint64_t off)
{
	char offbuf[32];
	char *argv[6];

	snprintf(offbuf, sizeof offbuf, "%llu", (unsigned long long)off);
	argv[0] = (char *)"bin/fsck_freebsd";
	argv[1] = (char *)"-fn";
	argv[2] = (char *)"-O";
	argv[3] = offbuf;
	argv[4] = (char *)path;
	argv[5] = NULL;
	return run_cmd(argv);
}

static int
copy_range(const char *src, uint64_t src_off, const char *dst, uint64_t dst_off,
    uint64_t len)
{
	unsigned char buf[65536];
	int sfd, dfd;
	uint64_t done = 0;

	sfd = open(src, O_RDONLY);
	if (sfd < 0)
		return -1;
	dfd = open(dst, O_RDWR | O_CREAT, 0600);
	if (dfd < 0) {
		close(sfd);
		return -1;
	}
	while (done < len) {
		size_t chunk = (len - done) > sizeof buf ? sizeof buf :
		    (size_t)(len - done);
		ssize_t nr = pread(sfd, buf, chunk, (off_t)(src_off + done));
		if (nr <= 0) {
			close(sfd);
			close(dfd);
			return -1;
		}
		if (pwrite(dfd, buf, (size_t)nr, (off_t)(dst_off + done)) != nr) {
			close(sfd);
			close(dfd);
			return -1;
		}
		done += (uint64_t)nr;
	}
	close(sfd);
	close(dfd);
	return 0;
}

static int
hash_file(const char *path, char out[65])
{
	return SHA256File(path, out) != NULL ? 0 : -1;
}

static int
read_ufs_geom(const char *path, uint64_t part_off, const char *fs,
    int32_t *ncg, int32_t *fsize, int32_t *fpg)
{
	unsigned char sb[2048];
	uint64_t sboff = is_ufs1(fs) ? SBLOCK_UFS1_OFF : SBLOCK_UFS2_OFF;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (pread(fd, sb, sizeof sb, (off_t)(part_off + sboff)) !=
	    (ssize_t)sizeof sb) {
		close(fd);
		return -1;
	}
	close(fd);
	memcpy(ncg, sb + SB_OFF_NCG, sizeof *ncg);
	memcpy(fsize, sb + SB_OFF_FSIZE, sizeof *fsize);
	memcpy(fpg, sb + SB_OFF_FPG, sizeof *fpg);
	return (*ncg > 0 && *fsize > 0 && *fpg > 0) ? 0 : -1;
}

static int
make_ufs_file(const char *path, const char *fs, uint64_t bytes)
{
	char szbuf[32];
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	char *argv[6];

	if (fd < 0)
		return -1;
	close(fd);
	snprintf(szbuf, sizeof szbuf, "%llu", (unsigned long long)bytes);
	argv[0] = (char *)find_newfs_freebsd();
	argv[1] = (char *)(is_ufs1(fs) ? "1" : "2");
	argv[2] = (char *)"512";
	argv[3] = (char *)path;
	argv[4] = szbuf;
	argv[5] = NULL;
	return run_cmd(argv);
}

static int
make_gpt_with_ufs(const char *imgpath, const char *refpath, const char *fs,
    uint64_t disk_bytes, uint64_t part_bytes, PmDisk *out_disk)
{
	PmDisk disk = { 0 }, out = { 0 };
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	char err[512] = "";
	int fd;

	fd = open(imgpath, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)disk_bytes) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	if (pm_image_init(imgpath, PM_SCHEME_GPT, &disk, err, sizeof err) != 0)
		return -1;
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	op.start_lba = 2048;
	op.size_lba = part_bytes / 512ULL;
	strlcpy(op.fs, fs, sizeof op.fs);
	strlcpy(op.type, "FreeBSD UFS", sizeof op.type);
	if (pm_plan_add(&plan, &op, err, sizeof err) != 0 ||
	    pm_plan_execute_image(imgpath, &disk, &plan, &out, err, sizeof err) != 0) {
		pm_disk_free(&disk);
		return -1;
	}
	pm_disk_free(&disk);
	if (make_ufs_file(refpath, fs, part_bytes) != 0 ||
	    copy_range(refpath, 0, imgpath, out.parts[0].start, part_bytes) != 0) {
		pm_disk_free(&out);
		return -1;
	}
	pm_disk_free(&out);
	pm_disklist_init(&list);
	if (pm_image_load(imgpath, &list, err, sizeof err) != 0 || list.count != 1)
		return -1;
	*out_disk = list.disks[0];
	return 0;
}

static void
test_multi_grow(const char *dir, const char *fs)
{
	char img[256], ref[256], parttmp[256], err[512], label[160];
	uint64_t targets[] = { 96ULL << 20, 160ULL << 20, 256ULL << 20 };
	PmDisk disk = { 0 }, out = { 0 };
	size_t i;

	snprintf(img, sizeof img, "%s/multi-%s.img", dir, fs);
	snprintf(ref, sizeof ref, "%s/multi-%s.ref", dir, fs);
	snprintf(parttmp, sizeof parttmp, "%s/multi-%s.part", dir, fs);
	snprintf(label, sizeof label, "multi-grow %s: create 320 MiB GPT with 64 MiB FS", fs);
	check(make_gpt_with_ufs(img, ref, fs, 320ULL << 20, 64ULL << 20, &disk) == 0, label);
	snprintf(label, sizeof label, "multi-grow %s: initial fsck_freebsd -fn PASS", fs);
	check(run_fsck_freebsd(img, disk.parts[0].start) == 0, label);

	for (i = 0; i < sizeof targets / sizeof targets[0]; i++) {
		PmPlan plan;
		PmOperation op;
		char h1[65], h2[65];

		unlink(parttmp);
		check(copy_range(img, disk.parts[0].start, parttmp, 0,
		    disk.parts[0].size) == 0, "multi-grow: extract partition for -N check");
		check(hash_file(parttmp, h1) == 0, "multi-grow: hash before -N");
		err[0] = '\0';
		snprintf(label, sizeof label,
		    "multi-grow %s step %zu: growfs_freebsd -N pre-check PASS (%llu MiB)",
		    fs, i + 1, (unsigned long long)(targets[i] >> 20));
		check(pm_external_grow_check(parttmp, fs, targets[i], 1,
		    err, sizeof err) == 0, label);
		check(hash_file(parttmp, h2) == 0 && strcmp(h1, h2) == 0,
		    "multi-grow: -N pre-check is strictly read-only");

		pm_plan_init(&plan);
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_RESIZE;
		op.grow_fs = 1;
		strlcpy(op.target_id, disk.parts[0].id, sizeof op.target_id);
		op.size_lba = targets[i] / 512ULL;
		err[0] = '\0';
		check(pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
		    pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0,
		    "multi-grow: execute GROW plan");
		pm_disk_free(&disk);
		disk = out;
		snprintf(label, sizeof label,
		    "multi-grow %s step %zu: fsck_freebsd -fn PASS (%llu MiB)",
		    fs, i + 1, (unsigned long long)(targets[i] >> 20));
		check(run_fsck_freebsd(img, disk.parts[0].start) == 0, label);
	}
	pm_disk_free(&disk);
	unlink(img);
	unlink(ref);
	unlink(parttmp);
}

static void
test_single_cg_grow(const char *dir, const char *fs)
{
	char img[256], ref[256], parttmp[256], err[512], label[160];
	PmDisk disk = { 0 }, out = { 0 };
	PmPlan plan;
	PmOperation op;
	int32_t ncg_before = 0, fsize = 0, fpg = 0;
	int32_t ncg_after = 0, fsize2 = 0, fpg2 = 0;
	uint64_t cg_bytes, target_bytes;

	snprintf(img, sizeof img, "%s/onecg-%s.img", dir, fs);
	snprintf(ref, sizeof ref, "%s/onecg-%s.ref", dir, fs);
	snprintf(parttmp, sizeof parttmp, "%s/onecg-%s.part", dir, fs);
	snprintf(label, sizeof label, "1-cg-grow %s: create 64 MiB GPT with 16 MiB FS", fs);
	check(make_gpt_with_ufs(img, ref, fs, 64ULL << 20, 16ULL << 20, &disk) == 0, label);
	check(read_ufs_geom(img, disk.parts[0].start, fs,
	    &ncg_before, &fsize, &fpg) == 0, "1-cg-grow: read initial CG geometry");
	cg_bytes = (uint64_t)fpg * (uint64_t)fsize;
	target_bytes = (disk.parts[0].size + cg_bytes) & ~((1ULL << 20) - 1);
	if (target_bytes <= disk.parts[0].size)
		target_bytes = (disk.parts[0].size + cg_bytes + (1ULL << 20) - 1) &
		    ~((1ULL << 20) - 1);

	check(copy_range(img, disk.parts[0].start, parttmp, 0,
	    disk.parts[0].size) == 0, "1-cg-grow: extract partition for -N check");
	err[0] = '\0';
	snprintf(label, sizeof label,
	    "1-cg-grow %s: growfs_freebsd -N allows +1 CG (%d -> %d)",
	    fs, ncg_before, ncg_before + 1);
	check(pm_external_grow_check(parttmp, fs, target_bytes, 1,
	    err, sizeof err) == 0, label);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.grow_fs = 1;
	strlcpy(op.target_id, disk.parts[0].id, sizeof op.target_id);
	op.size_lba = target_bytes / 512ULL;
	err[0] = '\0';
	snprintf(label, sizeof label, "1-cg-grow %s: execute +1 CG GROW plan", fs);
	if (pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
	    pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0) {
		check(1, label);
		pm_disk_free(&disk);
		disk = out;
		check(read_ufs_geom(img, disk.parts[0].start, fs,
		    &ncg_after, &fsize2, &fpg2) == 0 && ncg_after == ncg_before + 1,
		    "1-cg-grow: fs_ncg incremented by exactly 1");
		snprintf(label, sizeof label, "1-cg-grow %s: fsck_freebsd -fn PASS", fs);
		check(run_fsck_freebsd(img, disk.parts[0].start) == 0, label);
	} else {
		fprintf(stderr, "  detail (%s, cg=%llu B, target=%llu B): %s\n",
		    fs, (unsigned long long)cg_bytes,
		    (unsigned long long)target_bytes, err);
		check(0, label);
	}

	pm_disk_free(&disk);
	unlink(img);
	unlink(ref);
	unlink(parttmp);
}

static void
test_cg_limit(const char *dir, const char *fs)
{
	char fsimg[256], h1[65], h2[65], err[512], label[160];
	uint64_t init_sz = 8ULL << 20;
	uint64_t huge_sz = 512ULL << 30;
	int fd;

	snprintf(fsimg, sizeof fsimg, "%s/cglim-%s.img", dir, fs);
	snprintf(label, sizeof label, "cg-limit %s: create 8 MiB FS image", fs);
	check(make_ufs_file(fsimg, fs, init_sz) == 0, label);
	check(run_fsck_freebsd(fsimg, 0) == 0, "cg-limit: initial fsck_freebsd -fn PASS");
	check(hash_file(fsimg, h1) == 0, "cg-limit: hash initial image");

	err[0] = '\0';
	snprintf(label, sizeof label,
	    "cg-limit %s: growfs_freebsd -N rejects csum CG overflow", fs);
	check(pm_external_grow_check(fsimg, fs, huge_sz, 1,
	    err, sizeof err) != 0 &&
	    strstr(err, "exceeds cylinder group") != NULL, label);
	check(hash_file(fsimg, h2) == 0 && strcmp(h1, h2) == 0,
	    "cg-limit: image unchanged after -N rejection");

	fd = open(fsimg, O_RDWR);
	check(fd >= 0 && ftruncate(fd, (off_t)huge_sz) == 0,
	    "cg-limit: sparse-extend file to 512 GiB");
	if (fd >= 0)
		close(fd);
	err[0] = '\0';
	snprintf(label, sizeof label,
	    "cg-limit %s: growfs_freebsd -y rejects csum CG overflow before writes", fs);
	check(pm_external_grow_guarded(fsimg, fs, huge_sz, 512, 1,
	    NULL, NULL, err, sizeof err) != 0 &&
	    strstr(err, "exceeds cylinder group") != NULL, label);
	fd = open(fsimg, O_RDWR);
	if (fd >= 0) {
		(void)ftruncate(fd, (off_t)init_sz);
		close(fd);
	}
	check(hash_file(fsimg, h2) == 0 && strcmp(h1, h2) == 0,
	    "cg-limit: image byte-for-byte unchanged after -y rejection");
	check(run_fsck_freebsd(fsimg, 0) == 0, "cg-limit: fsck_freebsd -fn still PASS");
	unlink(fsimg);
}

static void
test_invalid_sb_before_gpt(const char *dir, const char *fs)
{
	char img[256], ref[256], parttmp[256], h1[65], h2[65], err[512], label[160];
	unsigned char sb[8192];
	uint64_t sboff = is_ufs1(fs) ? SBLOCK_UFS1_OFF : SBLOCK_UFS2_OFF;
	PmDisk disk = { 0 }, out = { 0 };
	PmPlan plan;
	PmOperation op;
	int fd;

	snprintf(img, sizeof img, "%s/badsb-%s.img", dir, fs);
	snprintf(ref, sizeof ref, "%s/badsb-%s.ref", dir, fs);
	snprintf(parttmp, sizeof parttmp, "%s/badsb-%s.part", dir, fs);
	snprintf(label, sizeof label, "bad-sb %s: create 160 MiB GPT with 64 MiB FS", fs);
	check(make_gpt_with_ufs(img, ref, fs, 160ULL << 20, 64ULL << 20, &disk) == 0, label);

	fd = open(img, O_RDWR);
	check(fd >= 0 && pread(fd, sb, sizeof sb,
	    (off_t)(disk.parts[0].start + sboff)) == (ssize_t)sizeof sb,
	    "bad-sb: read primary superblock");
	if (fd >= 0) {
		int32_t fpg = 0, bad32;
		int64_t bad64;
		memcpy(&fpg, sb + SB_OFF_FPG, sizeof fpg);
		bad32 = fpg > 1 ? fpg - 1 : 0x7ffffff0;
		bad64 = (int64_t)bad32;
		memcpy(sb + SB_OFF_OLD_CSADDR, &bad32, sizeof bad32);
		memcpy(sb + SB_OFF_CSADDR, &bad64, sizeof bad64);
		check(pwrite(fd, sb, sizeof sb,
		    (off_t)(disk.parts[0].start + sboff)) == (ssize_t)sizeof sb,
		    "bad-sb: write corrupted superblock");
		close(fd);
	}

	check(hash_file(img, h1) == 0, "bad-sb: hash GPT image before GROW");
	check(copy_range(img, disk.parts[0].start, parttmp, 0,
	    disk.parts[0].size) == 0, "bad-sb: extract partition");

	err[0] = '\0';
	snprintf(label, sizeof label,
	    "bad-sb %s: growfs_freebsd -N rejects invalid superblock", fs);
	check(pm_external_grow_check(parttmp, fs, 96ULL << 20, 1,
	    err, sizeof err) != 0 &&
	    strstr(err, "superblock not recognized") != NULL, label);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.grow_fs = 1;
	strlcpy(op.target_id, disk.parts[0].id, sizeof op.target_id);
	op.size_lba = (96ULL << 20) / 512ULL;
	err[0] = '\0';
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "bad-sb: add GROW plan");
	snprintf(label, sizeof label,
	    "bad-sb %s: pm_plan_execute_image rejects invalid superblock", fs);
	check(pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) != 0, label);
	check(hash_file(img, h2) == 0 && strcmp(h1, h2) == 0,
	    "bad-sb: GPT image byte-for-byte unchanged after rejection");
	pm_disk_free(&disk);
	unlink(img);
	unlink(ref);
	unlink(parttmp);
}

static void
test_resize_left_ufs2(const char *dir)
{
	char img[256], ref[256], parttmp[256], err[512], lerr[512];
	PmDisk disk = { 0 }, out = { 0 };
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	uint64_t lmin = 0, lmax = 0, old_start, old_size, old_end, new_start;
	int fd;

	snprintf(img, sizeof img, "%s/left-ufs2.img", dir);
	snprintf(ref, sizeof ref, "%s/left-ufs2.ref", dir);
	snprintf(parttmp, sizeof parttmp, "%s/left-ufs2.part", dir);

	fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0600);
	check(fd >= 0 && ftruncate(fd, (off_t)(160ULL << 20)) == 0,
	    "resize-left ufs2: create 160 MiB GPT image");
	if (fd >= 0)
		close(fd);
	err[0] = '\0';
	check(pm_image_init(img, PM_SCHEME_GPT, &disk, err, sizeof err) == 0,
	    "resize-left ufs2: init GPT");

	/* Partition at 32 MiB..96 MiB (leaving 31 MiB free space before it). */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	op.start_lba = (32ULL << 20) / 512ULL;
	op.size_lba = (64ULL << 20) / 512ULL;
	strlcpy(op.fs, "ufs2", sizeof op.fs);
	strlcpy(op.type, "FreeBSD UFS", sizeof op.type);
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
	    pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0,
	    "resize-left ufs2: create 64 MiB partition with free space before it");
	pm_disk_free(&disk);
	disk = out;

	check(make_ufs_file(ref, "ufs2", 64ULL << 20) == 0 &&
	    copy_range(ref, 0, img, disk.parts[0].start, 64ULL << 20) == 0,
	    "resize-left ufs2: format and write 64 MiB UFS2");
	pm_disk_free(&disk);

	pm_disklist_init(&list);
	check(pm_image_load(img, &list, err, sizeof err) == 0 && list.count == 1,
	    "resize-left ufs2: reload GPT image");
	disk = list.disks[0];
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	caps.device_backend = 0;

	lerr[0] = '\0';
	check(pm_partition_can_resize_left(&disk, &disk.parts[0], &caps,
	    &lmin, &lmax, lerr, sizeof lerr) == 0 &&
	    lmin == 2048 && lmax == (95ULL << 20) / 512ULL,
	    "resize-left ufs2: can_resize_left reports exact min_start and max_size");

	old_start = pm_partition_start_lba(&disk.parts[0]);
	old_size = pm_partition_size_lba(&disk.parts[0]);
	old_end = old_start + old_size;
	new_start = old_end - lmax;

	/* Pre-check growfs_freebsd -N before MOVE/GPT write. */
	check(copy_range(img, disk.parts[0].start, parttmp, 0,
	    disk.parts[0].size) == 0, "resize-left ufs2: extract partition for -N");
	err[0] = '\0';
	check(pm_external_grow_check(parttmp, "ufs2", lmax * 512ULL, 1,
	    err, sizeof err) == 0,
	    "resize-left ufs2: growfs_freebsd -N pre-check PASS before MOVE/GPT");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = disk.parts[0].kind;
	strlcpy(op.target_id, disk.parts[0].id, sizeof op.target_id);
	strlcpy(op.fs, disk.parts[0].fs, sizeof op.fs);
	op.start_lba = new_start;
	op.size_lba = lmax;
	op.grow_fs = 1;
	err[0] = '\0';
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
	    pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "resize-left ufs2: plan add and validate PASS");
	check(pm_plan_has_left_resize(&disk, &plan) == 1,
	    "resize-left ufs2: detected as left-resize (MOVE + GROW)");
	err[0] = '\0';
	check(pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0,
	    "resize-left ufs2: execute single-APPLY MOVE + GROW PASS");
	pm_disk_free(&disk);
	disk = out;
	check(pm_partition_start_lba(&disk.parts[0]) == new_start &&
	    pm_partition_size_lba(&disk.parts[0]) == lmax &&
	    pm_partition_start_lba(&disk.parts[0]) +
	    pm_partition_size_lba(&disk.parts[0]) == old_end,
	    "resize-left ufs2: new start, grown size, and fixed end verified");
	check(run_fsck_freebsd(img, disk.parts[0].start) == 0,
	    "resize-left ufs2: fsck_freebsd -fn PASS after MOVE + GROW");

	pm_disk_free(&disk);
	unlink(img);
	unlink(ref);
	unlink(parttmp);
}

int
main(void)
{
	char tmpl[] = "/tmp/pm-test-fbgrow-XXXXXX";
	char *dir = mkdtemp(tmpl);

	if (dir == NULL) {
		perror("mkdtemp");
		return 1;
	}
	test_multi_grow(dir, "ufs2");
	test_multi_grow(dir, "ufs1");
	test_single_cg_grow(dir, "ufs2");
	test_single_cg_grow(dir, "ufs1");
	test_cg_limit(dir, "ufs2");
	test_cg_limit(dir, "ufs1");
	test_invalid_sb_before_gpt(dir, "ufs2");
	test_invalid_sb_before_gpt(dir, "ufs1");
	test_resize_left_ufs2(dir);

	rmdir(dir);
	if (failures != 0) {
		fprintf(stderr, "TEST_FREEBSD_GROW FAIL (%d failures)\n", failures);
		return 1;
	}
	printf("TEST_FREEBSD_GROW PASS\n");
	return 0;
}
