#include "pm_image.h"
#include "pm_ops.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
check_progress(PmMoveStage stage, uint64_t done, uint64_t total, void *ctx)
{
	static unsigned int step;
	static const PmMoveStage stages[] = {
		PM_MOVE_COPY, PM_MOVE_COPY, PM_MOVE_COPY, PM_MOVE_SYNC,
		PM_MOVE_VERIFY, PM_MOVE_VERIFY
	};
	const uint64_t bytes[] = {0, 512, total, total, 0, total - 512};
	int fd = *(int *)ctx;

	assert(step < sizeof stages / sizeof stages[0]);
	assert(stage == stages[step] && done == bytes[step]);
	step++;
	if (stage == PM_MOVE_VERIFY && done == 0)
		assert(pwrite(fd, "X", 1, 512 + total - 1) == 1);
}

int
main(int argc, char **argv)
{
	char path[] = "/tmp/pm-disklabel-move.XXXXXXXX", err[512] = "";
	PmDisk disk = {0}, loaded = {0};
	PmOperation op = {0};
	PmPlan plan;
	PmMoveOption opts[32];
	PmFreeRegion gaps[32];
	unsigned char *data, *actual;
	uint64_t starts[] = {65536, 65535, 40000, 70000};
	size_t i, j, len = 8193 * 512;
	int fd, n, found;
	uint64_t minimum, maximum;
	int shrink, grow;
	if (argc == 4) {
		PmDiskList list = {0};
		assert(pm_image_load(argv[1], &list, err, sizeof err) == 0);
		disk = list.disks[0];
		op.kind = PM_OP_MOVE; op.level = PM_KIND_LABEL;
		snprintf(op.target_id, sizeof op.target_id, "%s", argv[2]);
		op.start_lba = strtoull(argv[3], NULL, 10);
		pm_plan_init(&plan);
		assert(pm_plan_add(&plan, &op, err, sizeof err) == 0);
		if (pm_plan_execute_image(argv[1], &disk, &plan, &loaded, err, sizeof err)) {
			fprintf(stderr, "%s\n", err); return 1;
		}
		pm_disk_free(&disk); pm_disk_free(&loaded); return 0;
	}
	assert(argc == 1);
	fd = mkstemp(path);
	assert(fd >= 0 && ftruncate(fd, 128 * 1048576) == 0);
	/* Backward overlap starts with a short block. Corrupt its last byte. */
	assert(pm_image_move_range_fd(fd, 0, 512, 8 * 1048576 + 512,
	    check_progress, &fd, err, sizeof err) == -1);
	assert(strstr(err, "weryfikacji bloku 1") != NULL);
	err[0] = '\0';
	assert(pm_image_init(path, PM_SCHEME_MBR, &disk, err, sizeof err) == 0);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 2048; op.size_lba = 256000;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	assert(pm_op_apply_model(&disk, &op, err, sizeof err) == 0);
	op.level = PM_KIND_LABEL; op.start_lba = 32768; op.size_lba = 8192;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	snprintf(op.type, sizeof op.type, "disklabel");
	snprintf(op.fs, sizeof op.fs, "swap");
	assert(pm_op_apply_model(&disk, &op, err, sizeof err) == 0);
	op.start_lba = 100352; op.size_lba = 8192;
	assert(pm_op_apply_model(&disk, &op, err, sizeof err) == 0);
	disk.parts[0].children[0].size += 512;
	disk.parts[0].children[1].start = 100001ULL * 512;
	assert(pm_image_write(path, &disk, err, sizeof err) == 0);
	data = malloc(len); actual = malloc(len); assert(data && actual);
	for (i = 0; i < len; i++) data[i] = (unsigned char)(i * 17 + i / 512);
	assert(pwrite(fd, data, len, 32768ULL * 512) == (ssize_t)len);
	close(fd);
	op.kind = PM_OP_MOVE;
	snprintf(op.target_id, sizeof op.target_id, "a");
	/* Exact tail: rounding 100001 down to MiB would hide this placement. */
	n = pm_move_options(&disk, &disk.parts[0].children[0], opts, 32);
	for (i = 0, found = 0; i < (size_t)n; i++) if (opts[i].start_lba == 100001 - 8193) found = 1;
	assert(found);
	op.start_lba = 2049;
	assert(pm_op_apply_model(&disk, &op, err, sizeof err) == -1);
	op.start_lba = 100000;
	assert(pm_op_apply_model(&disk, &op, err, sizeof err) == -1);
	op.start_lba = 260000;
	assert(pm_op_apply_model(&disk, &op, err, sizeof err) == -1);
	for (j = 0; j < sizeof starts / sizeof starts[0]; j++) {
		op.start_lba = starts[j];
		pm_plan_init(&plan);
		assert(pm_plan_add(&plan, &op, err, sizeof err) == 0);
		if (pm_plan_execute_image(path, &disk, &plan, &loaded, err, sizeof err)) {
			fprintf(stderr, "%s\n", err); abort();
		}
		pm_disk_free(&disk); disk = loaded; memset(&loaded, 0, sizeof loaded);
		fd = open(path, O_RDONLY); assert(fd >= 0);
		assert(pread(fd, actual, len, starts[j] * 512) == (ssize_t)len);
		assert(memcmp(data, actual, len) == 0); close(fd);
		assert(pm_partition_start_lba(&disk.parts[0].children[0]) == starts[j]);
		assert(pm_partition_start_lba(&disk.parts[0].children[1]) == 100001);
		n = pm_partition_free_regions(&disk, &disk.parts[0], gaps, 32, err, sizeof err);
		assert(n > 0);
		/* Exact gap after MOVE survives binary disklabel reread. */
		for (i = 0, found = 0; i < (size_t)n; i++)
			if (gaps[i].start_lba == starts[j] + 8193 &&
			    gaps[i].size_lba == 100001 - starts[j] - 8193) found = 1;
		assert(found);
		assert(pm_partition_resize_limits(&disk, &disk.parts[0].children[0],
		    &minimum, &maximum, &shrink, &grow, err, sizeof err) == 0);
		assert(grow && maximum == 100001 - starts[j]);
	}
	free(data); free(actual); pm_disk_free(&disk); unlink(path);
	puts("DISKLABEL_MOVE PASS: exact geometry, bounds, overlap both directions, reread, all bytes");
	return 0;
}
