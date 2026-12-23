#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"
#include "pm_types.h"

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL line %d: %s (err=%s)\n", \
		    __LINE__, #cond, g_err[0] ? g_err : "(none)"); \
		return 1; \
	} \
} while (0)

static char g_err[512];

static uint16_t rd16(const unsigned char *p) {
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t rd32(const unsigned char *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const unsigned char *p) {
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int
load_one(const char *path, PmDisk *out)
{
	PmDiskList list;

	pm_disklist_init(&list);
	g_err[0] = '\0';
	if (pm_image_load(path, &list, g_err, sizeof g_err) != 0 ||
	    list.count != 1) {
		pm_disklist_clear(&list);
		return -1;
	}
	if (pm_disk_clone(out, &list.disks[0]) != 0) {
		pm_disklist_clear(&list);
		return -1;
	}
	pm_disklist_clear(&list);
	return 0;
}

static int
exec_plan(const char *path, const PmDisk *d, const PmPlan *plan,
    const PmBackendCaps *caps)
{
	PmDisk after;

	memset(&after, 0, sizeof after);
	g_err[0] = '\0';
	if (pm_plan_validate(d, plan, caps, g_err, sizeof g_err) != 0)
		return -1;
	if (pm_plan_execute_image(path, d, plan, &after, g_err, sizeof g_err) != 0)
		return -1;
	pm_disk_free(&after);
	return 0;
}

static int
create_blank_image(const char *path, uint64_t mib, PmScheme scheme)
{
	int fd;
	PmDisk d;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;

	unlink(path);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)(mib * 1024ULL * 1024ULL)) != 0) {
		close(fd);
		return -1;
	}
	close(fd);

	memset(&d, 0, sizeof d);
	if (load_one(path, &d) != 0)
		return -1;
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_INIT_TABLE;
	op.level = (scheme == PM_SCHEME_GPT) ? PM_KIND_GPT : PM_KIND_MBR;
	if (pm_plan_add(&plan, &op, g_err, sizeof g_err) != 0) {
		pm_disk_free(&d);
		return -1;
	}
	memset(&caps, 0, sizeof caps);
	caps.image_backend = 1;
	if (exec_plan(path, &d, &plan, &caps) != 0) {
		pm_disk_free(&d);
		return -1;
	}
	pm_disk_free(&d);
	return 0;
}

static int
verify_ntfs_boot(const char *path, const PmPartition *p, uint64_t expected_mib)
{
	unsigned char sb[512];
	int fd = open(path, O_RDONLY);
	uint16_t bps;
	uint64_t total_sec, vol_bytes, expect_bytes;

	if (fd < 0)
		return -1;
	if (pread(fd, sb, sizeof sb, (off_t)p->start) != (ssize_t)sizeof sb) {
		close(fd);
		return -1;
	}
	close(fd);
	if (memcmp(sb + 3, "NTFS    ", 8) != 0 || rd16(sb + 510) != 0xAA55U)
		return -1;
	bps = rd16(sb + 11);
	total_sec = rd64(sb + 40);
	vol_bytes = total_sec * bps;
	expect_bytes = expected_mib * 1024ULL * 1024ULL;
	if (vol_bytes == 0 || vol_bytes > expect_bytes ||
	    expect_bytes - vol_bytes > 2ULL * 1024 * 1024) {
		snprintf(g_err, sizeof g_err,
		    "NTFS boot vol_bytes=%llu vs expected=%llu",
		    (unsigned long long)vol_bytes,
		    (unsigned long long)expect_bytes);
		return -1;
	}
	return 0;
}

static int
test_fs_lifecycle(const char *path, PmScheme scheme, const char *type_name,
    const char *fs_name)
{
	PmDisk d;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	PmPartition *p;
	uint64_t min = 0, max = 0;
	int can_shrink = 0, can_grow = 0;
	char reason[512] = "";
	PmKind kind = (scheme == PM_SCHEME_GPT) ? PM_KIND_GPT : PM_KIND_MBR;
	const char *pid = (scheme == PM_SCHEME_GPT) ? "GPT 1" : "MBR 0";

	CHECK(create_blank_image(path, 160, scheme) == 0);
	memset(&caps, 0, sizeof caps);
	caps.image_backend = 1;

	/* 1. CREATE + FORMAT in one APPLY */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = kind;
	snprintf(op.type, sizeof op.type, "%s", type_name);
	op.start_lba = 2048;
	op.size_lba = 96ULL * 2048;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	op.level = kind;
	snprintf(op.target_id, sizeof op.target_id, "%s", pid);
	snprintf(op.fs, sizeof op.fs, "%s", fs_name);
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	/* Re-read and confirm CREATE + FORMAT */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 1);
	p = &d.parts[0];
	CHECK(strcmp(p->id, pid) == 0);
	CHECK(p->size == 96ULL * 1024 * 1024);
	CHECK(p->fs_confirmed == 1);
	CHECK(pm_fs_matches(p->fs, fs_name));
	if (strcasecmp(fs_name, "NTFS") == 0)
		CHECK(verify_ntfs_boot(path, p, 96) == 0);

	/* 2. SHRINK 96 MiB -> 64 MiB */
	CHECK(pm_partition_resize_limits(&d, p, &min, &max, &can_shrink,
	    &can_grow, reason, sizeof reason) == 0);
	CHECK(can_shrink && can_grow);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = kind;
	snprintf(op.target_id, sizeof op.target_id, "%s", pid);
	snprintf(op.fs, sizeof op.fs, "%s", p->fs);
	op.start_lba = 2048;
	op.size_lba = 64ULL * 2048;
	op.grow_fs = 0;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	/* Re-read and confirm SHRINK */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 1);
	p = &d.parts[0];
	CHECK(p->size == 64ULL * 1024 * 1024);
	CHECK(p->fs_confirmed == 1);
	CHECK(pm_fs_matches(p->fs, fs_name));
	if (strcasecmp(fs_name, "NTFS") == 0)
		CHECK(verify_ntfs_boot(path, p, 64) == 0);

	/* 3. GROW 64 MiB -> 80 MiB (with FS) */
	CHECK(pm_partition_resize_limits(&d, p, &min, &max, &can_shrink,
	    &can_grow, reason, sizeof reason) == 0);
	CHECK(can_shrink && can_grow);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = kind;
	snprintf(op.target_id, sizeof op.target_id, "%s", pid);
	snprintf(op.fs, sizeof op.fs, "%s", p->fs);
	op.start_lba = 2048;
	op.size_lba = 80ULL * 2048;
	op.grow_fs = 1;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	/* Re-read and confirm GROW */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 1);
	p = &d.parts[0];
	CHECK(p->size == 80ULL * 1024 * 1024);
	CHECK(p->fs_confirmed == 1);
	CHECK(pm_fs_matches(p->fs, fs_name));
	if (strcasecmp(fs_name, "NTFS") == 0)
		CHECK(verify_ntfs_boot(path, p, 80) == 0);

	/* 4. DELETE */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	op.level = kind;
	snprintf(op.target_id, sizeof op.target_id, "%s", pid);
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	/* Re-read and confirm DELETE */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 0);
	pm_disk_free(&d);

	unlink(path);
	printf("LIFECYCLE PASS: %s %s (CREATE+FORMAT -> SHRINK -> GROW -> DELETE)\n",
	    scheme == PM_SCHEME_GPT ? "GPT" : "MBR", fs_name);
	return 0;
}

static int
test_stale_ffs_to_ntfs_recovery(const char *path)
{
	PmDisk d;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	PmPartition *p;
	uint64_t min = 0, max = 0;
	int can_shrink = 0, can_grow = 0;
	char reason[512] = "";
	unsigned char ffs_magic[4] = { 0x54, 0x19, 0x01, 0x00 };
	int fd;

	CHECK(create_blank_image(path, 160, PM_SCHEME_MBR) == 0);
	memset(&caps, 0, sizeof caps);
	caps.image_backend = 1;

	/* Create MBR 0x07 NTFS WITHOUT format, then plant stale FFS superblock */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	snprintf(op.type, sizeof op.type, "NTFS");
	op.start_lba = 2048;
	op.size_lba = 96ULL * 2048;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	fd = open(path, O_RDWR);
	CHECK(fd >= 0);
	CHECK(pwrite(fd, ffs_magic, 4, (off_t)(2048ULL * 512 + 8192 + 1372)) == 4);
	close(fd);

	/* Re-read: must detect real FFS, NOT NTFS, and block SHRINK */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 1);
	p = &d.parts[0];
	CHECK(strcasecmp(p->fs, "ffs") == 0 && p->fs_confirmed == 1);
	CHECK(pm_partition_resize_limits(&d, p, &min, &max, &can_shrink,
	    &can_grow, reason, sizeof reason) == 0);
	CHECK(!can_shrink);

	/* Now FORMAT to real NTFS -> APPLY -> re-read */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	p = &d.parts[0];
	CHECK(strcasecmp(p->fs, "NTFS") == 0 && p->fs_confirmed == 1);
	CHECK(verify_ntfs_boot(path, p, 96) == 0);

	/* Now SHRINK 96 -> 64 MiB succeeds! */
	CHECK(pm_partition_resize_limits(&d, p, &min, &max, &can_shrink,
	    &can_grow, reason, sizeof reason) == 0);
	CHECK(can_shrink);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	op.start_lba = 2048;
	op.size_lba = 64ULL * 2048;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	p = &d.parts[0];
	CHECK(p->size == 64ULL * 1024 * 1024 && strcasecmp(p->fs, "NTFS") == 0 &&
	    p->fs_confirmed == 1);
	CHECK(verify_ntfs_boot(path, p, 64) == 0);
	pm_disk_free(&d);

	unlink(path);
	puts("LIFECYCLE PASS: MBR stale-FFS -> FORMAT NTFS -> SHRINK NTFS verified");
	return 0;
}

static int
test_ffs_container_lifecycle(const char *path, PmScheme scheme)
{
	PmDisk d;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	PmPartition *c, *a;
	uint64_t min = 0, max = 0;
	int can_shrink = 0, can_grow = 0;
	char reason[512] = "";
	PmKind kind = (scheme == PM_SCHEME_GPT) ? PM_KIND_GPT : PM_KIND_MBR;
	const char *cid = (scheme == PM_SCHEME_GPT) ? "GPT 1" : "MBR 0";

	CHECK(create_blank_image(path, 160, scheme) == 0);
	memset(&caps, 0, sizeof caps);
	caps.image_backend = 1;

	/* CREATE OpenBSD container + disklabel a + FORMAT ffs in ONE APPLY */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = kind;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	op.start_lba = 2048;
	op.size_lba = 96ULL * 2048;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_LABEL;
	snprintf(op.parent_id, sizeof op.parent_id, "%s", cid);
	snprintf(op.type, sizeof op.type, "4.2BSD");
	op.start_lba = 2048;
	op.size_lba = 64ULL * 2048;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	/* Re-read: FFS confirmed, SHRINK refused */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 1);
	c = &d.parts[0];
	CHECK(c->child_count == 1);
	a = &c->children[0];
	CHECK(strcmp(a->id, "a") == 0 && strcasecmp(a->fs, "ffs") == 0 &&
	    a->fs_confirmed == 1);
	CHECK(pm_partition_resize_limits(&d, a, &min, &max, &can_shrink,
	    &can_grow, reason, sizeof reason) == 0);
	CHECK(!can_shrink && can_grow);

	/* DELETE a + DELETE container in one APPLY */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	op.level = PM_KIND_LABEL;
	snprintf(op.target_id, sizeof op.target_id, "a");
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	op.level = kind;
	snprintf(op.target_id, sizeof op.target_id, "%s", cid);
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 0);
	pm_disk_free(&d);

	unlink(path);
	printf("LIFECYCLE PASS: %s FFS (CREATE+FORMAT -> SHRINK-BLOCKED -> DELETE)\n",
	    scheme == PM_SCHEME_GPT ? "GPT" : "MBR");
	return 0;
}

static int
test_multiop_delete_create_format(const char *path)
{
	PmDisk d;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	PmPartition *p;

	CHECK(create_blank_image(path, 160, PM_SCHEME_MBR) == 0);
	memset(&caps, 0, sizeof caps);
	caps.image_backend = 1;

	/* Seed FAT32 on MBR 0 */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	snprintf(op.type, sizeof op.type, "FAT32");
	op.start_lba = 2048;
	op.size_lba = 64ULL * 2048;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "FAT32");
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	/* Single APPLY: DELETE MBR 0 -> CREATE NTFS 96 MiB -> FORMAT NTFS */
	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	snprintf(op.type, sizeof op.type, "NTFS");
	op.start_lba = 2048;
	op.size_lba = 96ULL * 2048;
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	CHECK(pm_plan_add(&plan, &op, g_err, sizeof g_err) == 0);
	CHECK(exec_plan(path, &d, &plan, &caps) == 0);
	pm_disk_free(&d);

	memset(&d, 0, sizeof d);
	CHECK(load_one(path, &d) == 0);
	CHECK(d.part_count == 1);
	p = &d.parts[0];
	CHECK(p->size == 96ULL * 1024 * 1024 && strcasecmp(p->fs, "NTFS") == 0 &&
	    p->fs_confirmed == 1);
	CHECK(verify_ntfs_boot(path, p, 96) == 0);
	pm_disk_free(&d);

	unlink(path);
	puts("LIFECYCLE PASS: Multi-op APPLY (DELETE -> CREATE -> FORMAT NTFS)");
	return 0;
}

int
main(void)
{
	CHECK(test_fs_lifecycle("tests/out/lc_mbr_ntfs.img", PM_SCHEME_MBR, "NTFS", "NTFS") == 0);
	CHECK(test_fs_lifecycle("tests/out/lc_gpt_ntfs.img", PM_SCHEME_GPT, "NTFS", "NTFS") == 0);
	CHECK(test_stale_ffs_to_ntfs_recovery("tests/out/lc_mbr_stale_ffs.img") == 0);
	CHECK(test_fs_lifecycle("tests/out/lc_mbr_fat32.img", PM_SCHEME_MBR, "FAT32", "FAT32") == 0);
	CHECK(test_fs_lifecycle("tests/out/lc_gpt_fat32.img", PM_SCHEME_GPT, "FAT32", "FAT32") == 0);
	CHECK(test_fs_lifecycle("tests/out/lc_mbr_ext4.img", PM_SCHEME_MBR, "Linux", "ext4") == 0);
	CHECK(test_fs_lifecycle("tests/out/lc_gpt_ext4.img", PM_SCHEME_GPT, "Linux", "ext4") == 0);
	CHECK(test_ffs_container_lifecycle("tests/out/lc_mbr_ffs.img", PM_SCHEME_MBR) == 0);
	CHECK(test_ffs_container_lifecycle("tests/out/lc_gpt_ffs.img", PM_SCHEME_GPT) == 0);
	CHECK(test_multiop_delete_create_format("tests/out/lc_multiop.img") == 0);
	puts("FULL_LIFECYCLE_ACCEPTANCE PASS (10/10)");
	return 0;
}
