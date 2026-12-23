#include "pm_model.h"
#include "pm_priv.h"
#include "pm_image.h"
#include "pm_ops.h"
#include "pm_device.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
test_fdisk_parser_ebr(void)
{
	const char *sd1_fdisk =
	    "Disk: sd1\tgeometry: 60801/255/63 [976773168 Sectors]\n"
	    "Offset: 0\tSignature: 0xAA55\n"
	    "            Starting         Ending         LBA Info:\n"
	    " #: id      C   H   S -      C   H   S [       start:        size ]\n"
	    "-------------------------------------------------------------------------------\n"
	    " 0: 0F  23449 144  56 -  35899  22  27 [   376717312:   200001536 ] Extended LBA\n"
	    " 1: 83   3263 170  44 -  23449 144  55 [    52430848:   324286464 ] Linux files*\n"
	    " 2: A6  35899  22  28 -  55786  75  33 [   576718848:   319488000 ] OpenBSD\n"
	    " 3: 07  55786  75  34 -  60294 178  44 [   896206848:    72427520 ] NTFS\n"
	    "Disk: sd1\tgeometry: 60801/255/63 [976773168 Sectors]\n"
	    "Offset: 376717312\tSignature: 0xAA55\n"
	    "            Starting         Ending         LBA Info:\n"
	    " #: id      C   H   S -      C   H   S [       start:        size ]\n"
	    "-------------------------------------------------------------------------------\n"
	    " 0: 07  23449 177  25 -  26713  60  35 [   376719360:    52428800 ] NTFS\n"
	    " 1: 05  26713  60  36 -  30000  60  35 [   429148160:    52430848 ] DOS extended\n"
	    " 2: 00      0   0   0 -      0   0   0 [   376717312:           0 ] Unused\n"
	    " 3: 00      0   0   0 -      0   0   0 [   376717312:           0 ] Unused\n"
	    "Disk: sd1\tgeometry: 60801/255/63 [976773168 Sectors]\n"
	    "Offset: 429148160\tSignature: 0xAA55\n"
	    "            Starting         Ending         LBA Info:\n"
	    " #: id      C   H   S -      C   H   S [       start:        size ]\n"
	    "-------------------------------------------------------------------------------\n"
	    " 0: 83  26713  93   5 -  30000  60  35 [   429150208:    52428800 ] Linux files*\n"
	    " 1: 00      0   0   0 -      0   0   0 [   376717312:           0 ] Unused\n";
	PmDisk d;
	char err[256] = "";
	const PmPartition *ext, *l4, *l5;
	PmFreeRegion regs[16];
	int nfree;

	memset(&d, 0, sizeof d); snprintf(d.name, sizeof d.name, "sd1"); d.sector_size = 512;
	chk(pm_parse_fdisk(sd1_fdisk, &d, err, sizeof err) >= 0,
	    "fdisk: parsed multi-EBR output");
	chk(d.scheme == PM_SCHEME_MBR && d.part_count == 4,
	    "fdisk: 4 primary MBR partitions (no duplicate MBR 0)");
	chk(pm_disk_validate(&d, err, sizeof err) == 0,
	    "fdisk: pm_disk_validate passes without false overlap");
	if (err[0]) fprintf(stderr, "  validate err: %s\n", err);
	ext = find_p(&d, "MBR 0");
	l4 = find_p(&d, "MBR 4");
	l5 = find_p(&d, "MBR 5");
	chk(ext != NULL && pm_is_mbr_extended(ext) && ext->child_count == 2,
	    "fdisk: MBR 0 is Extended with 2 logical children");
	chk(l4 != NULL && l4->kind == PM_KIND_LOGICAL &&
	    pm_partition_start_lba(l4) == 376719360ULL &&
	    pm_partition_size_lba(l4) == 52428800ULL,
	    "fdisk: MBR 4 logical NTFS at 376719360+52428800");
	chk(l5 != NULL && l5->kind == PM_KIND_LOGICAL &&
	    pm_partition_start_lba(l5) == 429150208ULL &&
	    pm_partition_size_lba(l5) == 52428800ULL,
	    "fdisk: MBR 5 logical Linux at 429150208+52428800");
	nfree = pm_partition_free_regions(&d, ext, regs, 16, err, sizeof err);
	chk(nfree == 1 && regs[0].size_lba > 90000000ULL,
	    "fdisk: remaining free space inside Extended detected");
	pm_disk_free(&d);
}

static void
test_real_sd1_readonly(void)
{
	PmDisk d;
	char err[512] = "";
	const PmPartition *ext, *l4, *p1, *p2, *p3;
	PmFreeRegion regs[16];
	int nfree;

	memset(&d, 0, sizeof d); snprintf(d.name, sizeof d.name, "sd1"); d.sector_size = 512;
	chk(pm_priv_read("sd1", &d, err, sizeof err) == 0,
	    "sd1(RO): pm_priv_read succeeds without overlap error");
	if (err[0]) fprintf(stderr, "  priv_read err: %s\n", err);
	chk(d.scheme == PM_SCHEME_MBR && d.part_count == 4,
	    "sd1(RO): scheme MBR, 4 primary partitions");
	chk(pm_disk_validate(&d, err, sizeof err) == 0,
	    "sd1(RO): pm_disk_validate OK");
	ext = find_p(&d, "MBR 0");
	p1 = find_p(&d, "MBR 1");
	p2 = find_p(&d, "MBR 2");
	p3 = find_p(&d, "MBR 3");
	l4 = find_p(&d, "MBR 4");
	chk(ext != NULL && pm_is_mbr_extended(ext) && ext->child_count == 1,
	    "sd1(RO): MBR 0 Extended with 1 logical child");
	chk(ext != NULL && ext->dev_letter == '\0' && ext->fs[0] == '\0',
	    "sd1(RO): MBR 0 Extended has no bogus dev_letter or fs");
	chk(l4 != NULL && l4->kind == PM_KIND_LOGICAL &&
	    pm_partition_start_lba(l4) == 376719360ULL &&
	    pm_partition_size_lba(l4) == 52428800ULL,
	    "sd1(RO): MBR 4 logical at 376719360+52428800");
	chk(l4 != NULL && pm_partition_device_letter(l4) == 'i',
	    "sd1(RO): MBR 4 adopted disklabel alias letter 'i'");
	chk(p1 != NULL && p2 != NULL && p3 != NULL && p2->child_count == 1,
	    "sd1(RO): MBR 1 (Linux), MBR 2 (OpenBSD+a), MBR 3 (NTFS) intact");
	nfree = pm_partition_free_regions(&d, ext, regs, 16, err, sizeof err);
	chk(nfree == 1 && regs[0].start_lba == 429150208ULL &&
	    regs[0].size_lba > 140000000ULL,
	    "sd1(RO): free space inside Extended (~70 GiB) available for MBR 5");
	if (nfree > 0) {
		char h[64];
		pm_human_iec(regs[0].size_bytes, h, sizeof h);
		printf("INFO  sd1 Extended free: LBA %llu..%llu (%s)\n",
		    (unsigned long long)regs[0].start_lba,
		    (unsigned long long)(regs[0].start_lba + regs[0].size_lba - 1), h);
	}
	/* Also verify planning a new logical partition MBR 5 inside sd1 Extended succeeds (model only, no write) */
	if (nfree > 0) {
		PmPlan plan;
		PmOperation op;
		PmBackendCaps caps;
		pm_plan_init(&plan);
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_CREATE;
		op.level = PM_KIND_LOGICAL;
		snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
		snprintf(op.type, sizeof op.type, "Linux filesystem");
		op.start_lba = regs[0].start_lba;
		op.size_lba = 20480ULL; /* 10 MiB */
		chk(pm_plan_add(&plan, &op, err, sizeof err) == 0,
		    "sd1(RO): plan add CREATE logical MBR 5");
		memset(&caps, 0, sizeof caps);
		caps.device_backend = 1;
		caps.device_writable = 1;
		chk(pm_plan_validate(&d, &plan, &caps, err, sizeof err) == 0,
		    "sd1(RO): plan validate CREATE logical MBR 5 passes");
		if (err[0]) fprintf(stderr, "  plan err: %s\n", err);
	}
	pm_disk_free(&d);
}

static void
test_image_sd1_to_logical_and_create(void)
{
	char path[] = "/tmp/pm_sd1_ebr_test.img";
	int fd;
	PmDiskList list;
	PmDisk d, out;
	PmPlan plan;
	PmOperation op;
	char err[512] = "";
	const PmPartition *ext, *l4, *l5;
	PmFreeRegion regs[16];
	int nfree;
	const uint64_t mib = 2048ULL;

	unlink(path);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	chk(fd >= 0 && ftruncate(fd, (off_t)(160ULL * 1024 * 1024)) == 0,
	    "img: created 160 MiB test image");
	if (fd >= 0) close(fd);

	memset(&d, 0, sizeof d); chk(pm_image_init(path, PM_SCHEME_MBR, &d, err, sizeof err) == 0,
	    "img: initialized MBR");
	pm_disklist_init(&list);
	chk(pm_image_load(path, &list, err, sizeof err) == 0 && list.count == 1,
	    "img: loaded blank MBR");
	pm_disk_free(&d); d = list.disks[0];
	memset(&list.disks[0], 0, sizeof list.disks[0]);
	list.count = 0;

	/* Mirror sd1 before TO_LOGICAL: 4 primary partitions + free gap */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE; op.level = PM_KIND_MBR;
	op.start_lba = 1 * mib; op.size_lba = 20 * mib;
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 0 */
	op.start_lba = 21 * mib; op.size_lba = 20 * mib;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 1 */
	/* Leave 60 MiB free gap at 41..101 MiB for Extended + TO_LOGICAL */
	op.start_lba = 101 * mib; op.size_lba = 24 * mib;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 2 */
	op.start_lba = 125 * mib; op.size_lba = 20 * mib;
	snprintf(op.type, sizeof op.type, "Microsoft Basic Data");
	(void)pm_plan_add(&plan, &op, err, sizeof err); /* MBR 3 */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	snprintf(op.fs, sizeof op.fs, "NTFS");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	snprintf(op.target_id, sizeof op.target_id, "MBR 1");
	snprintf(op.fs, sizeof op.fs, "ext4");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "img: seeded 4-primary sd1-like layout (NTFS, ext4, OpenBSD, NTFS)");
	if (err[0]) fprintf(stderr, "  seed err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	/* Run TO_LOGICAL on MBR 0 into the 60 MiB gap at 41..101 MiB */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_TO_LOGICAL;
	op.level = PM_KIND_MBR;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	op.start_lba = 41 * mib;
	op.size_lba = 60 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "img: TO_LOGICAL on MBR 0 succeeds and verifies reload");
	if (err[0]) fprintf(stderr, "  to_logical err: %s\n", err);
	pm_disk_free(&d);
	d = out;

	ext = find_p(&d, "MBR 0");
	l4 = find_p(&d, "MBR 4");
	chk(ext != NULL && pm_is_mbr_extended(ext) && ext->child_count == 1,
	    "img: after TO_LOGICAL, MBR 0 is Extended with 1 logical child");
	chk(l4 != NULL && l4->kind == PM_KIND_LOGICAL &&
	    pm_partition_start_lba(l4) == 42 * mib &&
	    pm_partition_size_lba(l4) == 20 * mib &&
	    strcasecmp(l4->fs, "NTFS") == 0,
	    "img: MBR 4 is logical NTFS at 42M+20M with intact FS");

	nfree = pm_partition_free_regions(&d, ext, regs, 16, err, sizeof err);
	chk(nfree == 1 && regs[0].start_lba == 63 * mib && regs[0].size_lba >= 30 * mib,
	    "img: remaining free space inside Extended available");

	/* Create a second logical partition MBR 5 inside Extended and format FAT16 */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_LOGICAL;
	snprintf(op.parent_id, sizeof op.parent_id, "MBR 0");
	snprintf(op.type, sizeof op.type, "FAT16");
	op.start_lba = regs[0].start_lba;
	op.size_lba = 16 * mib;
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "MBR 5");
	snprintf(op.fs, sizeof op.fs, "FAT16");
	(void)pm_plan_add(&plan, &op, err, sizeof err);
	memset(&out, 0, sizeof out);
	err[0] = '\0';
	chk(pm_plan_execute_image(path, &d, &plan, &out, err, sizeof err) == 0,
	    "img: CREATE + FORMAT second logical MBR 5 inside Extended");
	if (err[0]) fprintf(stderr, "  create l5 err: %s\n", err);

	ext = find_p(&out, "MBR 0");
	l4 = find_p(&out, "MBR 4");
	l5 = find_p(&out, "MBR 5");
	chk(ext != NULL && ext->child_count == 2 &&
	    l4 != NULL && l5 != NULL && l5->kind == PM_KIND_LOGICAL &&
	    strcasecmp(l5->fs, "FAT") == 0,
	    "img: reload confirms MBR 0 Extended with MBR 4 (NTFS) + MBR 5 (FAT)");

	pm_disk_free(&d);
	pm_disk_free(&out);
	unlink(path);
}

int
main(void)
{
	test_fdisk_parser_ebr();
	test_real_sd1_readonly();
	test_image_sd1_to_logical_and_create();
	printf("\nTOTAL: %d PASS, %d FAIL\n", pass_n, fail_n);
	return fail_n == 0 ? 0 : 1;
}
