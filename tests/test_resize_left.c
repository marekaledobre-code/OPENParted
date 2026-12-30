#include "pm_types.h"
#include "pm_i18n.h"
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;
static int failures;

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond) {
		printf("LEFT OK   %s\n", msg);
	} else {
		fprintf(stderr, "LEFT FAIL %s\n", msg);
		failures++;
	}
}

static uint16_t
rd16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
rd32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd64(const unsigned char *p)
{
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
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
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			if (devnull > 2)
				close(devnull);
		}
		execv(argv[0], argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int
create_sparse(const char *path, uint64_t bytes)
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

static int
write_file_bytes(const char *path, const unsigned char *buf, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	size_t off = 0;

	if (fd < 0)
		return -1;
	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n <= 0) {
			close(fd);
			return -1;
		}
		off += (size_t)n;
	}
	close(fd);
	return 0;
}

static int
read_file_all(const char *path, unsigned char **out, size_t *outlen)
{
	struct stat st;
	int fd;
	unsigned char *buf;
	size_t off = 0;

	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
		return -1;
	buf = malloc((size_t)st.st_size + 1);
	if (buf == NULL)
		return -1;
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		free(buf);
		return -1;
	}
	while (off < (size_t)st.st_size) {
		ssize_t n = read(fd, buf + off, (size_t)st.st_size - off);
		if (n <= 0) {
			close(fd);
			free(buf);
			return -1;
		}
		off += (size_t)n;
	}
	close(fd);
	buf[off] = 0;
	*out = buf;
	*outlen = off;
	return 0;
}

static int
copy_file_into_image(const char *src, const char *img, uint64_t offset)
{
	unsigned char buf[65536];
	int in, out;
	ssize_t n;
	uint64_t pos = offset;

	in = open(src, O_RDONLY);
	out = open(img, O_RDWR);
	if (in < 0 || out < 0) {
		if (in >= 0) close(in);
		if (out >= 0) close(out);
		return -1;
	}
	while ((n = read(in, buf, sizeof buf)) > 0) {
		size_t done = 0;
		while (done < (size_t)n) {
			ssize_t w = pwrite(out, buf + done, (size_t)n - done,
			    (off_t)(pos + done));
			if (w <= 0) {
				close(in);
				close(out);
				return -1;
			}
			done += (size_t)w;
		}
		pos += (uint64_t)n;
	}
	close(in);
	close(out);
	return n < 0 ? -1 : 0;
}

static uint64_t
hash_file(const char *path)
{
	unsigned char buf[65536];
	int fd = open(path, O_RDONLY);
	uint64_t h = 1469598103934665603ULL;
	ssize_t n;

	if (fd < 0)
		return 0;
	while ((n = read(fd, buf, sizeof buf)) > 0) {
		for (ssize_t i = 0; i < n; i++) {
			h ^= buf[i];
			h *= 1099511628211ULL;
		}
	}
	close(fd);
	return h;
}

static int
fill_image_range(const char *img, uint64_t off, const unsigned char *pat,
    size_t len)
{
	int fd = open(img, O_RDWR);
	size_t done = 0;

	if (fd < 0)
		return -1;
	while (done < len) {
		ssize_t w = pwrite(fd, pat + done, len - done, (off_t)(off + done));
		if (w <= 0) {
			close(fd);
			return -1;
		}
		done += (size_t)w;
	}
	close(fd);
	return 0;
}

static int
verify_image_range(const char *img, uint64_t off, const unsigned char *pat,
    size_t len)
{
	unsigned char *buf = malloc(len);
	int fd = open(img, O_RDONLY);
	size_t done = 0;
	int ok = 0;

	if (buf == NULL || fd < 0) {
		free(buf);
		if (fd >= 0) close(fd);
		return 0;
	}
	while (done < len) {
		ssize_t n = pread(fd, buf + done, len - done, (off_t)(off + done));
		if (n <= 0)
			break;
		done += (size_t)n;
	}
	ok = done == len && memcmp(buf, pat, len) == 0;
	free(buf);
	close(fd);
	return ok;
}

static void
make_payload(unsigned char *buf, size_t len, unsigned int seed)
{
	size_t i;
	uint32_t x = seed;

	for (i = 0; i < len; i++) {
		x = x * 1664525U + 1013904223U;
		buf[i] = (unsigned char)(x >> 24);
	}
}

static void
test_ext4_gpt(const char *dir, int overlapping)
{
	char img[256], partfs[256], payload_a[256], payload_b[256];
	char cmd1[512], cmd2[512], out_a[256], out_b[256], err[512];
	unsigned char data_a[4096], data_b[131072], guard[65536];
	unsigned char *ra = NULL, *rb = NULL, sb[1024];
	size_t ral = 0, rbl = 0;
	const uint64_t mib = 2048;
	uint64_t p2_start = overlapping ? 12 * mib : 28 * mib;
	uint64_t p2_size = overlapping ? 24 * mib : 16 * mib;
	uint64_t new_start = 4 * mib;
	uint64_t new_size = (p2_start + p2_size) - new_start;
	uint64_t total_mib = 56;
	PmDisk disk, out;
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	uint64_t min_start = 0, max_size = 0;
	const char *tag = overlapping ? "ext4 GPT overlapping" : "ext4 GPT non-overlapping";
	char msg[160];
	int fd;

	snprintf(img, sizeof img, "%s/ext4_%s.img", dir, overlapping ? "ovl" : "nonovl");
	snprintf(partfs, sizeof partfs, "%s/ext4_%s.part", dir, overlapping ? "ovl" : "nonovl");
	snprintf(payload_a, sizeof payload_a, "%s/a.bin", dir);
	snprintf(payload_b, sizeof payload_b, "%s/b.bin", dir);
	snprintf(out_a, sizeof out_a, "%s/out_a.bin", dir);
	snprintf(out_b, sizeof out_b, "%s/out_b.bin", dir);

	make_payload(data_a, sizeof data_a, overlapping ? 0x1111U : 0x3333U);
	make_payload(data_b, sizeof data_b, overlapping ? 0x2222U : 0x4444U);
	make_payload(guard, sizeof guard, 0x9999U);
	check(write_file_bytes(payload_a, data_a, sizeof data_a) == 0 &&
	    write_file_bytes(payload_b, data_b, sizeof data_b) == 0,
	    "prepare ext4 test payload files");

	check(create_sparse(img, total_mib * 1048576ULL) == 0, "create ext4 GPT image");
	memset(&disk, 0, sizeof disk);
	check(pm_image_init(img, PM_SCHEME_GPT, &disk, err, sizeof err) == 0,
	    "init GPT for ext4");

	/* Partition 1 at [1 MiB, 4 MiB) acts as left neighbor boundary. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	op.start_lba = 1 * mib;
	op.size_lba = 3 * mib;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue neighbor GPT 1");

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	op.start_lba = p2_start;
	op.size_lba = p2_size;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue target GPT 2");

	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0,
	    "create GPT partitions for ext4");
	pm_disk_free(&disk);
	pm_disk_free(&out);

	/* Fill neighbor partition guard data. */
	check(fill_image_range(img, 1 * 1048576ULL, guard, sizeof guard) == 0,
	    "write neighbor guard pattern");

	/* Create real ext4 filesystem with real files via mkfs.ext4 + debugfs. */
	check(create_sparse(partfs, p2_size * 512ULL) == 0, "create ext4 scratch fs");
	{
		char *mk[] = { (char *)"/usr/local/sbin/mkfs.ext4", (char *)"-F",
		    (char *)"-q", (char *)"-b", (char *)"4096", partfs, NULL };
		check(run_cmd(mk) == 0, "mkfs.ext4 -b 4096");
	}
	snprintf(cmd1, sizeof cmd1, "write %s alpha.bin", payload_a);
	snprintf(cmd2, sizeof cmd2, "write %s beta.bin", payload_b);
	{
		char *d1[] = { (char *)"/usr/local/sbin/debugfs", (char *)"-w",
		    (char *)"-R", cmd1, partfs, NULL };
		char *d2[] = { (char *)"/usr/local/sbin/debugfs", (char *)"-w",
		    (char *)"-R", cmd2, partfs, NULL };
		char *ck[] = { (char *)"/usr/local/sbin/e2fsck", (char *)"-fn",
		    partfs, NULL };
		check(run_cmd(d1) == 0 && run_cmd(d2) == 0 && run_cmd(ck) == 0,
		    "populate ext4 with real files and verify e2fsck before");
	}
	check(copy_file_into_image(partfs, img, p2_start * 512ULL) == 0,
	    "copy populated ext4 into GPT 2");

	pm_disklist_init(&list);
	check(pm_image_load(img, &list, err, sizeof err) == 0 && list.count == 1 &&
	    list.disks[0].part_count == 2, "reload GPT image with ext4");
	disk = list.disks[0];
	check(strcasecmp(disk.parts[1].fs, "ext4") == 0 && disk.parts[1].ext_resize_ready,
	    "probe detects ext4 resize-ready");

	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	check(pm_partition_can_resize_left(&disk, &disk.parts[1], &caps,
	    &min_start, &max_size, err, sizeof err) == 0 &&
	    min_start == new_start && max_size == new_size,
	    "can_resize_left reports exact min_start and max_size");

	/* Execute single left-RESIZE operation. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_GPT;
	snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[1].id);
	snprintf(op.fs, sizeof op.fs, "%s", disk.parts[1].fs);
	op.start_lba = new_start;
	op.size_lba = new_size;
	op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue single left-RESIZE");
	check(pm_op_is_left_resize(&disk, &op) == 1 &&
	    pm_plan_has_left_resize(&disk, &plan) == 1,
	    "detect left-resize operation and plan");

	/* Verify queue description clearly mentions both stages in EN and PL. */
	{
		char desc_pl[512], desc_en[512];
		pm_language_set(PM_LANG_PL);
		pm_op_describe_for_disk_translated(&disk, &op, desc_pl, sizeof desc_pl, pm_tr);
		pm_language_set(PM_LANG_EN);
		pm_op_describe_for_disk_translated(&disk, &op, desc_en, sizeof desc_en, pm_tr);
		check(strstr(desc_pl, "etap 1/2 MOVE") != NULL &&
		    strstr(desc_pl, "etap 2/2 GROW") != NULL,
		    "queue description shows both stages in PL");
		check(strstr(desc_en, "stage 1/2 MOVE") != NULL &&
		    strstr(desc_en, "stage 2/2 GROW") != NULL,
		    "queue description shows both stages in EN");
	}

	memset(&out, 0, sizeof out);
	snprintf(msg, sizeof msg, "%s: execute single APPLY left-resize", tag);
	if (pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) != 0)
		fprintf(stderr, "  err: %s\n", err);
	else
		check(1, msg);
	if (out.part_count != 2) {
		check(0, msg);
		pm_disklist_clear(&list);
		return;
	}
	check(pm_partition_start_lba(&out.parts[1]) == new_start &&
	    pm_partition_size_lba(&out.parts[1]) == new_size &&
	    pm_partition_start_lba(&out.parts[1]) + pm_partition_size_lba(&out.parts[1]) ==
	    p2_start + p2_size,
	    "ext4 new start, grown size, and preserved end boundary");
	check(verify_image_range(img, 1 * 1048576ULL, guard, sizeof guard),
	    "neighbor partition untouched after ext4 left-resize");

	/* Extract grown ext4 and verify e2fsck + superblock + every file byte-for-byte. */
	check(pm_image_extract_partition(img, &out.parts[1], partfs, err, sizeof err) == 0,
	    "extract grown ext4 partition");
	{
		char *ck[] = { (char *)"/usr/local/sbin/e2fsck", (char *)"-fn",
		    partfs, NULL };
		check(run_cmd(ck) == 0, "e2fsck -fn clean after ext4 left-resize");
	}
	fd = open(partfs, O_RDONLY);
	check(fd >= 0 && pread(fd, sb, sizeof sb, 1024) == (ssize_t)sizeof sb &&
	    rd16(sb + 56) == 0xef53U &&
	    rd32(sb + 4) == (uint32_t)((new_size * 512ULL) / 4096ULL),
	    "ext4 superblock block count matches grown size");
	if (fd >= 0) close(fd);

	unlink(out_a);
	unlink(out_b);
	snprintf(cmd1, sizeof cmd1, "dump alpha.bin %s", out_a);
	snprintf(cmd2, sizeof cmd2, "dump beta.bin %s", out_b);
	{
		char *d1[] = { (char *)"/usr/local/sbin/debugfs", (char *)"-R",
		    cmd1, partfs, NULL };
		char *d2[] = { (char *)"/usr/local/sbin/debugfs", (char *)"-R",
		    cmd2, partfs, NULL };
		check(run_cmd(d1) == 0 && run_cmd(d2) == 0,
		    "dump real files from grown ext4");
	}
	check(read_file_all(out_a, &ra, &ral) == 0 && ral == sizeof data_a &&
	    memcmp(ra, data_a, sizeof data_a) == 0 &&
	    read_file_all(out_b, &rb, &rbl) == 0 && rbl == sizeof data_b &&
	    memcmp(rb, data_b, sizeof data_b) == 0,
	    "all ext4 real file bytes identical before and after left-resize");
	free(ra);
	free(rb);

	/* Regression: normal right-resize still works on the grown partition. */
	if (overlapping) {
		uint64_t right_size = new_size + 4 * mib;
		PmDisk out2;

		pm_plan_init(&plan);
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_RESIZE;
		op.level = PM_KIND_GPT;
		snprintf(op.target_id, sizeof op.target_id, "%s", out.parts[1].id);
		snprintf(op.fs, sizeof op.fs, "%s", out.parts[1].fs);
		op.start_lba = new_start;
		op.size_lba = right_size;
		op.grow_fs = 1;
		check(pm_plan_add(&plan, &op, err, sizeof err) == 0 &&
		    !pm_op_is_left_resize(&out, &op),
		    "regression: right-resize not treated as left-resize");
		memset(&out2, 0, sizeof out2);
		check(pm_plan_execute_image(img, &out, &plan, &out2, err, sizeof err) == 0 &&
		    pm_partition_start_lba(&out2.parts[1]) == new_start &&
		    pm_partition_size_lba(&out2.parts[1]) == right_size,
		    "regression: right-resize grows ext4 cleanly");
		check(pm_image_extract_partition(img, &out2.parts[1], partfs, err, sizeof err) == 0,
		    "extract right-resized ext4");
		{
			char *ck[] = { (char *)"/usr/local/sbin/e2fsck", (char *)"-fn",
			    partfs, NULL };
			check(run_cmd(ck) == 0, "regression: e2fsck clean after right-resize");
		}
		pm_disk_free(&out2);
	}

	pm_disk_free(&out);
	pm_disklist_clear(&list);
}

static void
test_fat16_mbr(const char *dir, int logical)
{
	char img[256], partfs[256], srcdir[256], fpath[320], err[512];
	unsigned char payload[16384], bpb[512];
	unsigned char *extracted = NULL;
	size_t extlen = 0;
	const uint64_t mib = 2048;
	uint64_t old_start = 12 * mib;
	uint64_t old_size = 16 * mib;
	uint64_t new_start = logical ? 6 * mib : 4 * mib;
	uint64_t new_size = (old_start + old_size) - new_start;
	uint32_t tot_sec;
	PmDisk disk, out;
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmPartition *target = NULL;
	int fd;

	snprintf(img, sizeof img, "%s/fat16_%s.img", dir, logical ? "log" : "pri");
	snprintf(partfs, sizeof partfs, "%s/fat16_%s.part", dir, logical ? "log" : "pri");
	snprintf(srcdir, sizeof srcdir, "%s/fatsrc_%s", dir, logical ? "log" : "pri");
	mkdir(srcdir, 0700);
	make_payload(payload, sizeof payload, logical ? 0x7777U : 0x5555U);
	memcpy(payload, "OPENPARTED-FAT16-INTEGRITY-MARKER!", 34);
	snprintf(fpath, sizeof fpath, "%s/DATA.BIN", srcdir);
	check(write_file_bytes(fpath, payload, sizeof payload) == 0,
	    "write FAT16 test payload file");

	check(create_sparse(img, 40 * 1048576ULL) == 0, "create FAT16 MBR image");
	memset(&disk, 0, sizeof disk);
	check(pm_image_init(img, PM_SCHEME_MBR, &disk, err, sizeof err) == 0,
	    "init MBR for FAT16");

	pm_plan_init(&plan);
	if (!logical) {
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_CREATE;
		op.level = PM_KIND_MBR;
		snprintf(op.type, sizeof op.type, "FAT16");
		op.start_lba = old_start;
		op.size_lba = old_size;
		check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
		    "queue MBR primary FAT16");
	} else {
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_CREATE;
		op.level = PM_KIND_MBR;
		snprintf(op.type, sizeof op.type, "Extended");
		op.start_lba = 2 * mib;
		op.size_lba = 32 * mib;
		check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
		    "queue MBR Extended container");
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_CREATE;
		op.level = PM_KIND_LOGICAL;
		snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
		snprintf(op.type, sizeof op.type, "FAT16");
		op.start_lba = old_start;
		op.size_lba = old_size;
		check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
		    "queue MBR logical FAT16");
	}
	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0,
	    "create MBR partition(s) for FAT16");
	pm_disk_free(&disk);
	pm_disk_free(&out);

	/* Populate real FAT16 filesystem using makefs -t msdos. */
	{
		char szbuf[32];
		snprintf(szbuf, sizeof szbuf, "%llu", (unsigned long long)(old_size * 512ULL));
		char *mk[] = { (char *)"/usr/sbin/makefs", (char *)"-t", (char *)"msdos",
		    (char *)"-o", (char *)"fat_type=16",
		    (char *)"-s", szbuf, partfs, srcdir, NULL };
		check(run_cmd(mk) == 0, "makefs -t msdos FAT16 with real file");
	}
	check(copy_file_into_image(partfs, img, old_start * 512ULL) == 0,
	    "copy populated FAT16 into MBR partition");

	pm_disklist_init(&list);
	check(pm_image_load(img, &list, err, sizeof err) == 0 && list.count == 1,
	    "reload MBR image with FAT16");
	disk = list.disks[0];
	target = logical ? &disk.parts[0].children[0] : &disk.parts[0];
	check(pm_fs_is_fat(target->fs), "probe detects FAT16");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = target->kind;
	snprintf(op.target_id, sizeof op.target_id, "%s", target->id);
	snprintf(op.fs, sizeof op.fs, "%s", target->fs);
	op.start_lba = new_start;
	op.size_lba = new_size;
	op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue FAT16 left-RESIZE");

	memset(&out, 0, sizeof out);
	if (pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) != 0) {
		fprintf(stderr, "  FAT16 err: %s\n", err);
		check(0, logical ? "FAT16 MBR logical left-resize" : "FAT16 MBR primary left-resize");
		pm_disklist_clear(&list);
		return;
	}
	check(1, logical ? "FAT16 MBR logical left-resize" : "FAT16 MBR primary left-resize");
	target = logical ? &out.parts[0].children[0] : &out.parts[0];
	check(pm_partition_start_lba(target) == new_start &&
	    pm_partition_size_lba(target) == new_size &&
	    pm_partition_start_lba(target) + pm_partition_size_lba(target) == old_start + old_size,
	    "FAT16 geometry matches left-resize with fixed end");

	/* Check BPB total_sectors, hidden_sectors, fsck_msdos, and real file payload. */
	check(pm_image_extract_partition(img, target, partfs, err, sizeof err) == 0,
	    "extract grown FAT16");
	fd = open(partfs, O_RDONLY);
	check(fd >= 0 && pread(fd, bpb, 512, 0) == 512, "read FAT16 BPB");
	if (fd >= 0) close(fd);
	tot_sec = rd16(bpb + 19) != 0 ? rd16(bpb + 19) : rd32(bpb + 32);
	check(tot_sec == (uint32_t)new_size,
	    "FAT16 BPB total_sectors updated to grown size");
	check(rd32(bpb + 28) == (uint32_t)(logical ? new_start - 2 * mib : new_start),
	    "FAT16 BPB hidden sectors updated");
	check(read_file_all(partfs, &extracted, &extlen) == 0 &&
	    extlen == new_size * 512ULL,
	    "read full grown FAT16 image");
	if (extracted != NULL) {
		uint16_t bps = rd16(bpb + 11);
		uint8_t spc = bpb[13];
		uint16_t rsvd = rd16(bpb + 14);
		uint8_t nfats = bpb[16];
		uint16_t root_ent = rd16(bpb + 17);
		uint16_t fat_secs = rd16(bpb + 22);
		size_t fat_off = (size_t)rsvd * bps;
		size_t fat_len = (size_t)fat_secs * bps;
		size_t root_off = fat_off + (size_t)nfats * fat_len;
		size_t root_len = (size_t)root_ent * 32U;
		size_t data_off = root_off + root_len;
		size_t cl_bytes = (size_t)bps * spc;
		int fats_ok = bps == 512 && spc > 0 && nfats >= 2 &&
		    rd16(bpb + 510) == 0xAA55U &&
		    data_off < extlen &&
		    memcmp(extracted + fat_off, extracted + fat_off + fat_len, fat_len) == 0;
		int file_ok = 0;

		check(fats_ok, "FAT16 BPB valid and FAT copies identical after expansion");
		if (fats_ok) {
			size_t ei;
			for (ei = 0; ei + 32 <= root_len; ei += 32) {
				const unsigned char *de = extracted + root_off + ei;
				if (de[0] == 0x00)
					break;
				if (memcmp(de, "DATA    BIN", 11) == 0 &&
				    rd32(de + 28) == sizeof payload) {
					uint16_t cl = rd16(de + 26);
					size_t copied = 0;
					unsigned char rebuilt[sizeof payload];

					while (cl >= 2 && cl < 0xFFF8U && copied < sizeof payload) {
						size_t coff = data_off + (size_t)(cl - 2) * cl_bytes;
						size_t take = sizeof payload - copied;
						if (take > cl_bytes)
							take = cl_bytes;
						if (coff + take > extlen)
							break;
						memcpy(rebuilt + copied, extracted + coff, take);
						copied += take;
						cl = rd16(extracted + fat_off + (size_t)cl * 2);
					}
					file_ok = copied == sizeof payload &&
					    memcmp(rebuilt, payload, sizeof payload) == 0;
					break;
				}
			}
		}
		check(file_ok, "FAT16 DATA.BIN read via root dir + cluster chain matches byte-for-byte");
		free(extracted);
	}

	pm_disk_free(&out);
	pm_disklist_clear(&list);
}

static void
test_ntfs_mbr(const char *dir)
{
	char img[256], partfs[256], err[512];
	unsigned char boot[512], bkboot[512];
	const uint64_t mib = 2048;
	uint64_t old_start = 12 * mib, old_size = 16 * mib;
	uint64_t new_start = 4 * mib, new_size = 24 * mib;
	PmDisk disk, out;
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	uint64_t total_sec;
	int fd;

	if (access("/usr/local/sbin/mkntfs", X_OK) != 0 || !pm_ntfs_resize_available()) {
		printf("LEFT SKIP NTFS tools unavailable\n");
		return;
	}
	snprintf(img, sizeof img, "%s/ntfs.img", dir);
	snprintf(partfs, sizeof partfs, "%s/ntfs.part", dir);
	check(create_sparse(img, 40 * 1048576ULL) == 0, "create NTFS MBR image");
	memset(&disk, 0, sizeof disk);
	check(pm_image_init(img, PM_SCHEME_MBR, &disk, err, sizeof err) == 0,
	    "init MBR for NTFS");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	snprintf(op.type, sizeof op.type, "NTFS");
	op.start_lba = old_start;
	op.size_lba = old_size;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue MBR NTFS");
	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0,
	    "create MBR NTFS partition");
	pm_disk_free(&disk);
	pm_disk_free(&out);

	check(create_sparse(partfs, old_size * 512ULL) == 0, "create NTFS scratch file");
	{
		char *mk[] = { (char *)"/usr/local/sbin/mkntfs", (char *)"-F",
		    (char *)"-q", (char *)"-Q", (char *)"-s", (char *)"512",
		    (char *)"-p", (char *)"24576", partfs, NULL };
		check(run_cmd(mk) == 0, "mkntfs scratch volume");
	}
	check(copy_file_into_image(partfs, img, old_start * 512ULL) == 0,
	    "copy NTFS into MBR partition");

	pm_disklist_init(&list);
	check(pm_image_load(img, &list, err, sizeof err) == 0 && list.count == 1,
	    "reload MBR NTFS image");
	disk = list.disks[0];
	check(strcasecmp(disk.parts[0].fs, "NTFS") == 0 && disk.parts[0].fs_confirmed,
	    "probe confirms NTFS");

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
	snprintf(op.fs, sizeof op.fs, "NTFS");
	op.start_lba = new_start;
	op.size_lba = new_size;
	op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue NTFS left-RESIZE");

	memset(&out, 0, sizeof out);
	if (pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) != 0) {
		fprintf(stderr, "  NTFS err: %s\n", err);
		check(0, "NTFS MBR overlapping left-resize");
		pm_disklist_clear(&list);
		return;
	}
	check(1, "NTFS MBR overlapping left-resize");
	check(pm_partition_start_lba(&out.parts[0]) == new_start &&
	    pm_partition_size_lba(&out.parts[0]) == new_size,
	    "NTFS geometry matches left-resize");

	check(pm_image_extract_partition(img, &out.parts[0], partfs, err, sizeof err) == 0,
	    "extract grown NTFS");
	fd = open(partfs, O_RDONLY);
	check(fd >= 0 && pread(fd, boot, 512, 0) == 512, "read NTFS boot sector");
	total_sec = rd64(boot + 40);
	check(total_sec >= new_size - 8 && total_sec <= new_size,
	    "NTFS total_sectors grew to new volume size");
	check(rd32(boot + 28) == (uint32_t)new_start,
	    "NTFS primary boot sector hidden_sectors updated");
	check(fd >= 0 && pread(fd, bkboot, 512, (off_t)(new_size - 1) * 512) == 512 &&
	    memcmp(bkboot + 3, "NTFS    ", 8) == 0 &&
	    rd32(bkboot + 28) == (uint32_t)new_start,
	    "NTFS backup boot sector valid with updated hidden_sectors");
	if (fd >= 0) close(fd);
	{
		char *ni[] = { (char *)"/usr/local/sbin/ntfsresize", (char *)"-i",
		    (char *)"-f", partfs, NULL };
		check(run_cmd(ni) == 0, "ntfsresize -i passes on grown NTFS");
	}
	pm_disk_free(&out);
	pm_disklist_clear(&list);
}

static void
test_stage2_failure_and_negatives(const char *dir)
{
	char img[256], partfs[256], planpath[256], err[512];
	const uint64_t mib = 2048;
	uint64_t hash_before, hash_after;
	PmDisk disk, out;
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	PmDevicePlan loaded;
	int fd;
	unsigned char garbage[4096];

	/* 1. Stage 2 (GROW) failure after Stage 1 (MOVE) on corrupted ext4. */
	snprintf(img, sizeof img, "%s/stage2fail.img", dir);
	snprintf(partfs, sizeof partfs, "%s/stage2fail.part", dir);
	check(create_sparse(img, 40 * 1048576ULL) == 0, "create stage2-fail image");
	memset(&disk, 0, sizeof disk);
	check(pm_image_init(img, PM_SCHEME_GPT, &disk, err, sizeof err) == 0,
	    "init GPT for stage2-fail");
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	op.start_lba = 12 * mib;
	op.size_lba = 16 * mib;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue stage2-fail partition");
	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) == 0,
	    "create stage2-fail partition");
	pm_disk_free(&disk);
	pm_disk_free(&out);

	check(create_sparse(partfs, 16 * 1048576ULL) == 0, "create corruptible ext4");
	{
		char *mk[] = { (char *)"/usr/local/sbin/mkfs.ext4", (char *)"-F",
		    (char *)"-q", (char *)"-b", (char *)"4096", partfs, NULL };
		check(run_cmd(mk) == 0, "mkfs.ext4 for stage2-fail");
	}
	/* Corrupt group descriptors at 4096 B so probe still detects ext4
	 * superblock (at 1024 B) but e2fsck -fn fails in Stage 2 GROW! */
	memset(garbage, 0xA5, sizeof garbage);
	fd = open(partfs, O_RDWR);
	check(fd >= 0 && pwrite(fd, garbage, sizeof garbage, 4096) == (ssize_t)sizeof garbage,
	    "corrupt ext4 group descriptor table");
	if (fd >= 0) close(fd);
	check(copy_file_into_image(partfs, img, 12 * mib * 512ULL) == 0,
	    "copy corrupted ext4 into image");
	hash_before = hash_file(img);

	pm_disklist_init(&list);
	check(pm_image_load(img, &list, err, sizeof err) == 0 && list.count == 1,
	    "reload stage2-fail image");
	disk = list.disks[0];
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_GPT;
	snprintf(op.target_id, sizeof op.target_id, "%s", disk.parts[0].id);
	snprintf(op.fs, sizeof op.fs, "%s", disk.parts[0].fs);
	op.start_lba = 4 * mib;
	op.size_lba = 24 * mib;
	op.grow_fs = 1;
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "queue stage2-fail left-RESIZE");
	err[0] = '\0';
	memset(&out, 0, sizeof out);
	check(pm_plan_execute_image(img, &disk, &plan, &out, err, sizeof err) != 0,
	    "stage 2 failure stops left-resize cleanly");
	check(strstr(err, "etap 2/2") != NULL && strstr(err, "rollback") == NULL,
	    "stage 2 error reports stage 2 failure without fake rollback");
	hash_after = hash_file(img);
	check(hash_before == hash_after && hash_before != 0,
	    "source image untouched on stage 2 failure");

	/* 2. Plan serialization round-trip (pm_plan_save + pm_plan_load). */
	snprintf(planpath, sizeof planpath, "%s/left.plan", dir);
	snprintf(disk.name, sizeof disk.name, "vnd0");
	check(pm_plan_save(planpath, "vnd0", &disk, &plan, err, sizeof err) == 0 &&
	    pm_plan_load(planpath, &loaded, err, sizeof err) == 0 &&
	    loaded.plan.count == 1 &&
	    loaded.plan.ops[0].kind == PM_OP_RESIZE &&
	    loaded.plan.ops[0].start_lba == 4 * mib &&
	    loaded.plan.ops[0].size_lba == 24 * mib &&
	    loaded.plan.ops[0].grow_fs == 1 &&
	    pm_op_is_left_resize(&disk, &loaded.plan.ops[0]) == 1,
	    "plan save/load preserves left-resize operation");

	/* 3. Negative validation cases: overlap, no space, wrong end, unaligned,
	 *    grow_fs=0, unsupported FS, multi-op queue, mounted, container. */
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;

	/* grow_fs = 0 rejected */
	op.grow_fs = 0;
	pm_plan_init(&plan);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "reject left-resize with grow_fs=0");

	/* changed end boundary rejected */
	op.grow_fs = 1;
	op.start_lba = 4 * mib;
	op.size_lba = 20 * mib; /* end 24 MiB != 28 MiB */
	pm_plan_init(&plan);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "reject left-resize that changes end boundary");

	/* moving start right rejected */
	op.start_lba = 14 * mib;
	op.size_lba = 14 * mib;
	pm_plan_init(&plan);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "reject moving start to the right");

	/* unaligned start rejected */
	op.start_lba = 4 * mib + 1;
	op.size_lba = 24 * mib - 1;
	pm_plan_init(&plan);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "reject unaligned start_lba on GPT");

	/* past first_usable_lba rejected */
	op.start_lba = 0;
	op.start_lba = 1; /* < first_usable_lba */
	op.size_lba = 28 * mib - 1;
	pm_plan_init(&plan);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "reject start_lba before first_usable_lba");

	/* multi-op queue with left-resize rejected */
	op.start_lba = 4 * mib;
	op.size_lba = 24 * mib;
	op.grow_fs = 1;
	pm_plan_init(&plan);
	pm_plan_add(&plan, &op, err, sizeof err);
	{
		PmOperation op2;
		memset(&op2, 0, sizeof op2);
		op2.kind = PM_OP_CREATE;
		op2.level = PM_KIND_GPT;
		snprintf(op2.type, sizeof op2.type, "Linux filesystem");
		op2.start_lba = 30 * mib;
		op2.size_lba = 4 * mib;
		pm_plan_add(&plan, &op2, err, sizeof err);
	}
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "reject multi-op plan containing left-resize");

	/* Unsupported FS cases */
	pm_plan_init(&plan);
	pm_plan_add(&plan, &op, err, sizeof err);
	{
		const char *bad_fs[] = { "", "xfs", "btrfs", "ffs", "NTFS" };
		size_t bi;
		for (bi = 0; bi < sizeof bad_fs / sizeof bad_fs[0]; bi++) {
			PmDisk td;
			pm_disk_clone(&td, &disk);
			snprintf(td.parts[0].fs, sizeof td.parts[0].fs, "%s", bad_fs[bi]);
			td.parts[0].fs_confirmed = 0;
			td.parts[0].ext_resize_ready = 0;
			check(pm_partition_can_resize_left(&td, &td.parts[0], &caps,
			    NULL, NULL, err, sizeof err) != 0 &&
			    pm_plan_validate(&td, &plan, &caps, err, sizeof err) != 0,
			    "reject unsupported FS for left-resize");
			pm_disk_free(&td);
		}
	}

	/* Mounted partition rejected */
	{
		PmDisk td;
		pm_disk_clone(&td, &disk);
		snprintf(td.parts[0].mount, sizeof td.parts[0].mount, "/mnt/test");
		check(pm_partition_can_resize_left(&td, &td.parts[0], &caps,
		    NULL, NULL, err, sizeof err) != 0 &&
		    pm_plan_validate(&td, &plan, &caps, err, sizeof err) != 0,
		    "reject mounted partition for left-resize");
		pm_disk_free(&td);
	}

	/* Overlap with preceding partition & no free space before partition */
	{
		PmDisk td;
		PmPartition *prev;
		pm_disk_clone(&td, &disk);
		prev = pm_disk_add_part(&td, PM_KIND_GPT);
		check(prev != NULL, "add preceding neighbor in memory");
		if (prev != NULL) {
			/* Swap so prev is before target and adjacent to 12 MiB */
			*prev = td.parts[0];
			snprintf(td.parts[0].id, sizeof td.parts[0].id, "GPT 1");
			td.parts[0].index = 1;
			td.parts[0].start = 1 * mib * 512ULL;
			td.parts[0].size = 11 * mib * 512ULL; /* ends exactly at 12 MiB */
			snprintf(td.parts[1].id, sizeof td.parts[1].id, "GPT 2");
			td.parts[1].index = 2;
			snprintf(op.target_id, sizeof op.target_id, "GPT 2");
			pm_plan_init(&plan);
			pm_plan_add(&plan, &op, err, sizeof err);
			check(pm_partition_can_resize_left(&td, &td.parts[1], &caps,
			    NULL, NULL, err, sizeof err) != 0,
			    "can_resize_left fails when no free space before partition");
			check(pm_plan_validate(&td, &plan, &caps, err, sizeof err) != 0,
			    "validate rejects left-resize overlapping preceding partition");
		}
		pm_disk_free(&td);
	}

	pm_disklist_clear(&list);
}

int
main(void)
{
	char dir[] = "/tmp/pm-left-resize.XXXXXX";

	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	test_ext4_gpt(dir, 1);
	test_ext4_gpt(dir, 0);
	test_fat16_mbr(dir, 0);
	test_fat16_mbr(dir, 1);
	test_ntfs_mbr(dir);
	test_stage2_failure_and_negatives(dir);

	{
		char *rm[] = { (char *)"/bin/rm", (char *)"-rf", dir, NULL };
		(void)run_cmd(rm);
	}
	printf("%d/%d checks OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_RESIZE_LEFT FAIL\n");
		return 1;
	}
	printf("TEST_RESIZE_LEFT PASS\n");
	return 0;
}
