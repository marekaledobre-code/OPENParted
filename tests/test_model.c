/*
 * test_model.c - testy jednostkowe modelu i parserów.
 *
 * Testy nie wymagają GTK ani uprawnień administratora i nie dotykają dysków.
 * Sprawdzają między innymi odporne parsowanie błędnych, niepełnych i
 * spreparowanych danych wejściowych.
 */
#include "pm_model.h"
#include "pm_types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,	\
		    #cond);						\
	}								\
} while (0)

#define CHECK_U64(actual, expected) do {				\
	uint64_t a_ = (uint64_t)(actual);				\
	uint64_t e_ = (uint64_t)(expected);				\
	checks++;							\
	if (a_ != e_) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s = %llu, oczekiwano %llu\n", \
		    __FILE__, __LINE__, #actual,				\
		    (unsigned long long)a_, (unsigned long long)e_);	\
	}								\
} while (0)

static void
free_parts(PmDisk *disk)
{
	size_t i;

	if (disk->parts == NULL)
		return;
	for (i = 0; i < disk->part_count; i++)
		free(disk->parts[i].children);
	free(disk->parts);
	disk->parts = NULL;
	disk->part_count = 0;
	disk->part_cap = 0;
}

static void
test_formatting(void)
{
	char buf[64];

	pm_human_size(0, buf, sizeof buf);
	CHECK(strcmp(buf, "0 B") == 0);
	pm_human_size(512, buf, sizeof buf);
	CHECK(strcmp(buf, "512 B") == 0);
	pm_human_size(1024, buf, sizeof buf);
	CHECK(strcmp(buf, "1.00 kB") == 0);
	pm_human_size(1536, buf, sizeof buf);
	CHECK(strcmp(buf, "1.50 kB") == 0);
	pm_human_size(500107862016ULL, buf, sizeof buf);
	CHECK(strstr(buf, "GB") != NULL);
	pm_human_size(UINT64_MAX, buf, sizeof buf);
	CHECK(strstr(buf, "EB") != NULL);

	CHECK(strcmp(pm_scheme_name(PM_SCHEME_GPT), "GPT") == 0);
	{
		PmPartition outer;

		memset(&outer, 0, sizeof outer);
		outer.start_known = 1;
		outer.sector_size = 4096;
		outer.start = 2048ULL * 4096ULL;
		CHECK(pm_disklabel_offset_for(&outer) ==
		    2048ULL * 4096ULL + 512ULL);
	}
	CHECK(strcmp(pm_scheme_name(PM_SCHEME_MBR), "MBR") == 0);
	CHECK(strcmp(pm_scheme_name(PM_SCHEME_NONE), "brak tablicy") == 0);
	CHECK(strcmp(pm_kind_name(PM_KIND_LABEL), "disklabel") == 0);
	CHECK(strcmp(pm_fs_display("4.2BSD"), "ffs") == 0);
	CHECK(strcmp(pm_fs_display("unused"), "—") == 0);
	CHECK(strcmp(pm_fs_display("MSDOS"), "FAT") == 0);
	CHECK(strcmp(pm_fs_display(""), "—") == 0);
	CHECK(strcmp(pm_fs_display("ffs"), "ffs") == 0);
	{
		char type[32];

		pm_mbr_type_name(0xA6, type, sizeof type);
		CHECK(strcmp(type, "OpenBSD") == 0);
		pm_mbr_type_name(0xEE, type, sizeof type);
		CHECK(strstr(type, "EFI GPT") != NULL);
		pm_mbr_type_name(0x99, type, sizeof type);
		CHECK(strcmp(type, "0x99") == 0);
	}
}

static void
test_disknames(void)
{
	PmDiskList list;
	PmDisk *disk;
	int n;

	pm_disklist_init(&list);
	n = pm_parse_disknames("sd0:7331c0fc5f14df0c,vnd0:", &list);
	CHECK(n == 2);
	CHECK(list.count == 2);
	disk = pm_disklist_find(&list, "sd0");
	CHECK(disk != NULL);
	if (disk != NULL) {
		CHECK(strcmp(disk->dev, "/dev/sd0c") == 0);
		CHECK(strcmp(disk->duid, "7331c0fc5f14df0c") == 0);
		CHECK(strcmp(disk->bus, "SCSI/SATA") == 0);
		CHECK(disk->sector_size == 512);
	}
	disk = pm_disklist_find(&list, "vnd0");
	CHECK(disk != NULL);
	if (disk != NULL) {
		CHECK(strcmp(disk->bus, "wirtualny (vnd)") == 0);
		CHECK(disk->virtual_disk == 1);
	}
	pm_disklist_clear(&list);

	CHECK(pm_parse_disknames("", &list) == 0);
	CHECK(list.count == 0);
	CHECK(pm_parse_disknames(",,,", &list) == 0);
	CHECK(pm_parse_disknames("sd0:,sd0:", &list) == 1);
	pm_disklist_clear(&list);
	CHECK(pm_parse_disknames("%%%:?,", &list) == 0);
	CHECK(pm_parse_disknames(NULL, &list) == -1);
	pm_disklist_clear(&list);
	{
		char huge[1024];
		size_t i;

		strlcpy(huge, "sd0:", sizeof huge);
		for (i = 0; i < 30; i++)
			strlcat(huge, "sdX:", sizeof huge);
		n = pm_parse_disknames(huge, &list);
		CHECK(n >= 0 && n <= PM_MAX_DISKS);
		pm_disklist_clear(&list);
	}
}

static void
test_dmesg(void)
{
	PmDiskList list;
	PmDisk *disk;
	const char *log =
	    "OpenBSD 8.0 (GENERIC.MP) #2: Wed Oct  7 12:00:00 MDT 2026\n"
	    "sd0 at scsibus1 targ 0 lun 0: <ATA, Apacer AS340 240, H190> naa.5000000000000000\n"
	    "sd0: 228936MB, 512 bytes/sector, 468862128 sectors, thin\n"
	    "vnd0 at vscsi0: <Vendor, Product, 0> naa.1234\n"
	    "cd0 at scsibus2 targ 0 lun 0: <QEMU, QEMU DVD-ROM, 2.5+> removable\n";

	pm_disklist_init(&list);
	CHECK(pm_parse_disknames("sd0:,vnd0:,cd0:", &list) == 3);
	CHECK(pm_parse_dmesg(log, &list) >= 2);
	disk = pm_disklist_find(&list, "sd0");
	CHECK(disk != NULL);
	if (disk != NULL) {
		CHECK(strcmp(disk->model, "Apacer AS340 240") == 0);
		CHECK(disk->size_known == 1);
		CHECK_U64(disk->size, 468862128ULL * 512ULL);
		CHECK(disk->sector_size == 512);
	}
	disk = pm_disklist_find(&list, "cd0");
	CHECK(disk != NULL);
	if (disk != NULL)
		CHECK(strstr(disk->model, "QEMU DVD-ROM") != NULL);
	pm_disklist_clear(&list);

	/* ostatni wpis (najnowszy rozruch) wygrywa */
	pm_disklist_init(&list);
	CHECK(pm_parse_disknames("sd0:", &list) == 1);
	CHECK(pm_parse_dmesg(
	    "sd0 at scsibus0: <ATA, Stary Dysk, 1> x\n"
	    "sd0: 100MB, 512 bytes/sector, 204800 sectors\n"
	    "sd0 at scsibus1: <ATA, Nowy Dysk, 2> y\n"
	    "sd0: 228936MB, 512 bytes/sector, 468862128 sectors\n",
	    &list) == 4);
	disk = pm_disklist_find(&list, "sd0");
	CHECK(disk != NULL);
	if (disk != NULL) {
		CHECK(strcmp(disk->model, "Nowy Dysk") == 0);
		CHECK_U64(disk->size, 468862128ULL * 512ULL);
	}
	pm_disklist_clear(&list);

	/* GB, brak sektorów, śmieci, przepełnienie */
	pm_disklist_init(&list);
	CHECK(pm_parse_disknames("sd0:,sd1:", &list) == 2);
	CHECK(pm_parse_dmesg("sd1: 2GB, 512 bytes/sector, 4194304 sectors\n",
	    &list) >= 1);
	disk = pm_disklist_find(&list, "sd1");
	CHECK(disk != NULL);
	if (disk != NULL)
		CHECK_U64(disk->size, 4194304ULL * 512ULL);
	CHECK(pm_parse_dmesg("sd0: abcMB, nonsense\n", &list) >= 0);
	CHECK(pm_parse_dmesg("sd0: 99999999999999999999999MB, 512 bytes/sector,"
	    " 1 sectors\n", &list) >= 0);
	CHECK(pm_parse_dmesg(NULL, &list) == -1);
	pm_disklist_clear(&list);

	/* dmesg.boot może samodzielnie zbudować listę dysków (bez sysctl) */
	pm_disklist_init(&list);
	CHECK(pm_parse_dmesg(
	    "sd0 at scsibus1 targ 0 lun 0: <ATA, Apacer AS340 240, H190> naa.1\n"
	    "sd0: 228936MB, 512 bytes/sector, 468862128 sectors\n",
	    &list) >= 1);
	CHECK(list.count == 1);
	disk = pm_disklist_find(&list, "sd0");
	CHECK(disk != NULL);
	if (disk != NULL) {
		CHECK(disk->size_known == 1);
		CHECK_U64(disk->size, 468862128ULL * 512ULL);
		CHECK(strcmp(disk->model, "Apacer AS340 240") == 0);
	}
	pm_disklist_clear(&list);
}

static void
test_fdisk_mbr(void)
{
	const char *mbr =
	    "Disk: sd0\t      geometry: 121601/255/63 [1953525168 Sectors]\n"
	    "Offset: 0\t      Signature: 0xAA55\n"
	    "\t\t Starting\tEnding\t    LBA Info:\n"
	    " #: id\t C  H  S -\tC   H  S [     start:\t    size ]\n"
	    "------------------------------------------------------------------------\n"
	    " 0: 0B\t 0  1  1 -  26108   0 63 [\t  63:\t  419425020 ] FAT32\n"
	    " 1: 00\t 0  0  0 -\t0   0  0 [\t   0:\t       0 ] unused\n"
	    " 2: 00\t 0  0  0 -\t0   0  0 [\t   0:\t       0 ] unused\n"
	    "*3: A6 26108  1  1 - 121600 254 63 [ 419425083: 1534094982 ] OpenBSD\n"
	    "\n"
	    "NOTE: Partition entry #3 of this MBR is flagged as bootable.\n";
	PmDisk disk;
	char err[PM_NOTE_LEN];
	int n;

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	n = pm_parse_fdisk(mbr, &disk, err, sizeof err);
	CHECK(n == 2);
	CHECK(disk.scheme == PM_SCHEME_MBR);
	CHECK(disk.size_known == 1);
	CHECK_U64(disk.size, 1953525168ULL * 512ULL);
	CHECK(disk.part_count == 2);
	if (disk.part_count == 2) {
		CHECK(strcmp(disk.parts[0].id, "MBR 0") == 0);
		CHECK(strstr(disk.parts[0].type, "FAT") != NULL);
		CHECK_U64(disk.parts[0].start, 63ULL * 512ULL);
		CHECK_U64(disk.parts[0].size, 419425020ULL * 512ULL);
		CHECK(disk.parts[0].bootable == 0);
		CHECK(strcmp(disk.parts[1].id, "MBR 3") == 0);
		CHECK(strcmp(disk.parts[1].type, "OpenBSD") == 0);
		CHECK(disk.parts[1].bootable == 1);
		CHECK(disk.parts[1].has_label == 1);
		CHECK_U64(disk.parts[1].start, 419425083ULL * 512ULL);
	}
	free_parts(&disk);
}

static void
test_fdisk_gpt(void)
{
	const char *gpt =
	    "Disk: sd0\t      Usable LBA: 64 to 500118128 [500118192 Sectors]\n"
	    " #: type\t\t\t\t [\t start:\t\tsize ]\n"
	    "------------------------------------------------------------------------\n"
	    " 0: EFI Sys\t\t\t\t [\t    64:\t\t 960 ]\n"
	    " 2: OpenBSD\t\t\t\t [\t  1024:\t   500117105 ]\n";
	PmDisk disk;
	char err[PM_NOTE_LEN];
	int n;

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	n = pm_parse_fdisk(gpt, &disk, err, sizeof err);
	CHECK(n == 2);
	CHECK(disk.scheme == PM_SCHEME_GPT);
	CHECK_U64(disk.size, 500118192ULL * 512ULL);
	CHECK(disk.part_count == 2);
	if (disk.part_count == 2) {
		CHECK(strcmp(disk.parts[0].id, "GPT 1") == 0);
		CHECK(strcmp(disk.parts[0].type, "EFI Sys") == 0);
		CHECK(disk.parts[0].start_known == 1);
		CHECK_U64(disk.parts[0].start, 64ULL * 512ULL);
		CHECK_U64(disk.parts[0].size, 960ULL * 512ULL);
		CHECK(strcmp(disk.parts[1].id, "GPT 3") == 0);
		CHECK(strcmp(disk.parts[1].type, "OpenBSD") == 0);
		CHECK(disk.parts[1].has_label == 1);
		CHECK(disk.parts[1].size_known == 1);
	}
	free_parts(&disk);

	memset(&disk, 0, sizeof disk);
	disk.sector_size = 512;
	n = pm_parse_fdisk(
	    " 1: FreeBSD [ 2048: 2048 ]\n"
	    " 2: FreeBSD UFS [ 4096: 2048 ]\n"
	    " 3: 49f48d5a-b10e-11dc-b99b-0019d1879648 [ 6144: 2048 ]\n"
	    " 4: Free space [ 8192: 2048 ]\n"
	    " 5: Linux files* [ 10240: 2048 ]\n", &disk, err, sizeof err);
	CHECK(n == 4);
	if (n == 4) {
		CHECK(disk.parts[0].type_guid[0] == 0);
		CHECK(!strcmp(disk.parts[1].type_guid,
		    "516E7CB6-6ECF-11D6-8FF8-00022D09712B"));
		CHECK(!strcmp(disk.parts[2].type, "NetBSD FFS"));
		CHECK(!strcmp(disk.parts[3].type, "Linux filesystem"));
	}
	free_parts(&disk);
}

static void
test_fdisk_bad(void)
{
	PmDisk disk;
	char err[PM_NOTE_LEN];

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	CHECK(pm_parse_fdisk("", &disk, err, sizeof err) == -1);
	CHECK(pm_parse_fdisk("total nonsense\nwithout table\n", &disk, err,
	    sizeof err) == -1);
	CHECK(pm_parse_fdisk(NULL, &disk, err, sizeof err) == -1);
	CHECK(pm_parse_fdisk(" 1: OpenBSD [ 1024:", &disk, err,
	    sizeof err) == -1);
	CHECK(pm_parse_fdisk(" 1: [ 64: 960 ]\n", &disk, err,
	    sizeof err) == -1);
	/* uszkodzone dane nie mogą wyciec poza model */
	CHECK(disk.part_count == 0);
}

static void
test_disklabel(void)
{
	const char *label =
	    "# /dev/rsd0c:\n"
	    "type: SCSI\n"
	    "disk: SCSI disk\n"
	    "label: Root Disk\n"
	    "duid: 7331c0fc5f14df0c\n"
	    "flags:\n"
	    "bytes/sector: 512\n"
	    "sectors/track: 63\n"
	    "tracks/cylinder: 255\n"
	    "sectors/cylinder: 16065\n"
	    "cylinders: 60801\n"
	    "total sectors: 976773168\n"
	    "boundstart: 0\n"
	    "boundend: 976773168\n"
	    "drivedata: 0\n"
	    "\n"
	    "16 partitions:\n"
	    "#                size           offset  fstype [fsize bsize   cpg]\n"
	    "  a:          2097152               64  4.2BSD   2048 16384    1 # /\n"
	    "  b:          8388608          2097216    swap\n"
	    "  c:        976773168                0  unused\n"
	    "  d:          4194304         10485824  4.2BSD   2048 16384    1 # /tmp\n"
	    "  i:         67108864         14680128  4.2BSD   2048 16384    1 # /usr\n";
	PmDisk disk;
	char err[PM_NOTE_LEN];
	int n;

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	n = pm_parse_disklabel(label, &disk, err, sizeof err);
	CHECK(n == 4);
	CHECK(disk.has_disklabel == 1);
	CHECK(disk.size_known == 1);
	CHECK_U64(disk.size, 976773168ULL * 512ULL);
	CHECK(disk.sector_size == 512);
	CHECK(strcmp(disk.duid, "7331c0fc5f14df0c") == 0);
	CHECK(strcmp(disk.label, "Root Disk") == 0);
	CHECK(disk.part_count == 4);
	if (disk.part_count == 4) {
		CHECK(strcmp(disk.parts[0].id, "sd0a") == 0);
		CHECK(strcmp(disk.parts[0].fs, "ffs") == 0);
		CHECK(strcmp(disk.parts[0].mount, "/") == 0);
		CHECK_U64(disk.parts[0].start, 64ULL * 512ULL);
		CHECK_U64(disk.parts[0].size, 2097152ULL * 512ULL);
		CHECK(strcmp(disk.parts[1].id, "sd0b") == 0);
		CHECK(strcmp(disk.parts[1].fs, "swap") == 0);
		CHECK(strcmp(disk.parts[2].fs, "ffs") == 0);
		CHECK(strcmp(disk.parts[2].mount, "/tmp") == 0);
	}
	free_parts(&disk);
}

static void
test_disklabel_bad(void)
{
	PmDisk disk;
	char err[PM_NOTE_LEN];

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	CHECK(pm_parse_disklabel(NULL, &disk, err, sizeof err) == -1);
	CHECK(pm_parse_disklabel("", &disk, err, sizeof err) == -1);
	CHECK(pm_parse_disklabel("total nonsense\n", &disk, err,
	    sizeof err) == -1);
	/* uszkodzone wiersze są pomijane, etykieta nadal rozpoznana */
	CHECK(pm_parse_disklabel(
	    "bytes/sector: 512\n"
	    "total sectors: 100000\n"
	    "  a: not-a-number here 4.2BSD\n"
	    "  z: 100 200 4.2BSD\n"
	    "  c: 100000 0 unused\n", &disk, err, sizeof err) == 0);
	CHECK(disk.size_known == 1);
	/* przepełnienie rozmiaru nie może dać błędnych wartości */
	{
		PmDisk d2;

		memset(&d2, 0, sizeof d2);
		strlcpy(d2.name, "sd1", sizeof d2.name);
		CHECK(pm_parse_disklabel(
		    "bytes/sector: 512\n"
		    "total sectors: 18446744073709551615\n"
		    "  a: 18446744073709551615 0 4.2BSD\n", &d2, err,
		    sizeof err) >= 0);
		CHECK(d2.part_count <= 1);
		if (d2.part_count == 1 && d2.parts[0].size_known)
			CHECK(d2.parts[0].size == 0 ||
			    d2.parts[0].size == UINT64_MAX);
		free_parts(&d2);
	}
	free_parts(&disk);
}

static void
test_attach(void)
{
	PmDisk disk;
	PmPartition *outer, *lab;
	int n;

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	disk.size = 100000ULL * 512ULL;
	disk.size_known = 1;
	disk.scheme = PM_SCHEME_GPT;

	outer = pm_disk_add_part(&disk, PM_KIND_GPT);
	CHECK(outer != NULL);
	if (outer == NULL)
		return;
	strlcpy(outer->id, "GPT 2", sizeof outer->id);
	strlcpy(outer->type, "OpenBSD", sizeof outer->type);
	outer->start = 1000ULL * 512ULL;
	outer->size = 90000ULL * 512ULL;
	outer->start_known = 1;
	outer->size_known = 1;

	lab = pm_disk_add_part(&disk, PM_KIND_LABEL);
	CHECK(lab != NULL);
	if (lab != NULL) {
		strlcpy(lab->id, "sd0a", sizeof lab->id);
		strlcpy(lab->fs, "ffs", sizeof lab->fs);
		lab->start = 2000ULL * 512ULL;
		lab->size = 1000ULL * 512ULL;
		lab->start_known = 1;
		lab->size_known = 1;
	}
	lab = pm_disk_add_part(&disk, PM_KIND_LABEL);
	if (lab != NULL) {
		strlcpy(lab->id, "sd0b", sizeof lab->id);
		strlcpy(lab->fs, "swap", sizeof lab->fs);
		lab->start = 3000ULL * 512ULL;
		lab->size = 500ULL * 512ULL;
		lab->start_known = 1;
		lab->size_known = 1;
	}
	n = pm_attach_disklabel(&disk);
	CHECK(n == 2);
	CHECK(disk.part_count == 1);
	CHECK(disk.parts[0].child_count == 2);
	CHECK(disk.parts[0].has_label == 1);
	if (disk.parts[0].child_count == 2) {
		CHECK(strcmp(disk.parts[0].children[0].id, "sd0a") == 0);
		CHECK(strcmp(disk.parts[0].children[1].id, "sd0b") == 0);
	}

	/* partycja poza obszarem OpenBSD pozostaje na poziomie dysku */
	lab = pm_disk_add_part(&disk, PM_KIND_LABEL);
	if (lab != NULL) {
		strlcpy(lab->id, "sd0p", sizeof lab->id);
		lab->start = 95000ULL * 512ULL;
		lab->size = 100ULL * 512ULL;
		lab->start_known = 1;
		lab->size_known = 1;
	}
	CHECK(pm_attach_disklabel(&disk) == 0);
	CHECK(disk.part_count == 2);
	free_parts(&disk);
}

static void
test_mounts_and_devs(void)
{
	PmDisk disk;
	char name[PM_NAME_LEN], letter[4];

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	CHECK(pm_apply_mount(&disk, "/dev/sd0a", "ffs", "/", 12345) == 1);
	CHECK(disk.part_count == 1);
	if (disk.part_count == 1) {
		CHECK(strcmp(disk.parts[0].id, "sd0a") == 0);
		CHECK(strcmp(disk.parts[0].fs, "ffs") == 0);
		CHECK(strcmp(disk.parts[0].mount, "/") == 0);
		CHECK_U64(disk.parts[0].size, 12345);
		CHECK(disk.parts[0].from_mount == 1);
	}
	CHECK(pm_apply_mount(&disk, "/dev/sd0a", "ffs", "/home", 12345) == 1);
	CHECK(disk.part_count == 1);
	if (disk.part_count == 1)
		CHECK(strcmp(disk.parts[0].mount, "/home") == 0);
	CHECK(pm_apply_mount(&disk, "/dev/sd1a", "ffs", "/", 1) == 0);
	CHECK(pm_apply_mount(&disk, NULL, "ffs", "/", 1) == 0);
	free_parts(&disk);

	/* metadane mountów bez tworzenia fałszywych partycji */
	{
		PmDisk info;

		memset(&info, 0, sizeof info);
		strlcpy(info.name, "sd0", sizeof info.name);
		info.sector_size = 512;
		CHECK(pm_apply_mount_info(&info, "/dev/sd0a", "ffs", "/",
		    12345) == 1);
		CHECK(info.part_count == 0);
		CHECK(strstr(info.mounts, "a:/") != NULL);
		CHECK(pm_apply_mount_info(&info, "/dev/sd0c", "ffs", NULL,
		    4096) == 1);
		CHECK(info.size_known == 1 && info.size == 4096);
		CHECK(pm_apply_mount_info(&info, "/dev/sd1a", "ffs", "/", 1)
		    == 0);
		free_parts(&info);
	}

	/* Mapowanie źródeł montowania na partycje GPT + zagnieżdżony disklabel */
	{
		PmDisk g;
		PmPartition *efi, *cont, *other, *pa, *pb, *pd, *pl;

		memset(&g, 0, sizeof g);
		strlcpy(g.name, "sd0", sizeof g.name);
		g.scheme = PM_SCHEME_GPT;
		g.sector_size = 512;

		efi = pm_disk_add_part(&g, PM_KIND_GPT);
		strlcpy(efi->id, "GPT 1", sizeof efi->id);
		strlcpy(efi->type, "EFI Sys", sizeof efi->type);
		efi->dev_letter = 'i';

		cont = pm_disk_add_part(&g, PM_KIND_GPT);
		strlcpy(cont->id, "GPT 2", sizeof cont->id);
		strlcpy(cont->type, "OpenBSD", sizeof cont->type);
		cont->has_label = 1;

		pa = pm_part_add_child(cont, PM_KIND_LABEL);
		strlcpy(pa->id, "sd0a", sizeof pa->id);
		pa->index = 0;

		pb = pm_part_add_child(cont, PM_KIND_LABEL);
		strlcpy(pb->id, "sd0b", sizeof pb->id);
		pb->index = 1;

		pd = pm_part_add_child(cont, PM_KIND_LABEL);
		strlcpy(pd->id, "sd0d", sizeof pd->id);
		pd->index = 3;

		pl = pm_part_add_child(cont, PM_KIND_LABEL);
		strlcpy(pl->id, "sd0l", sizeof pl->id);
		pl->index = 11;

		other = pm_disk_add_part(&g, PM_KIND_GPT);
		strlcpy(other->id, "GPT 3", sizeof other->id);
		strlcpy(other->type, "Linux", sizeof other->type);

		/* Wiele zamontowanych partycji + równoważna ścieżka surowa /dev/rsd0l */
		CHECK(pm_apply_mount_info(&g, "/dev/sd0a", "ffs", "/", 0) == 1);
		CHECK(pm_apply_mount_info(&g, "/dev/rsd0l", "ffs", "/home", 0) == 1);
		CHECK(pm_apply_mount_info(&g, "/dev/sd0d", "ffs", "/tmp", 0) == 1);
		CHECK(pm_apply_mount_info(&g, "/dev/sd0i", "msdos", "/mnt/efi", 0) == 1);
		/* Idempotentność (bez duplikatów i wiszących przecinków) */
		CHECK(pm_apply_mount_info(&g, "/dev/sd0a", "ffs", "/", 0) == 1);
		/* Brak dopasowania: nieistniejąca litera, inny dysk, mfs, brak litery */
		CHECK(pm_apply_mount_info(&g, "/dev/sd0f", "ffs", "/usr", 0) == 1);
		CHECK(pm_apply_mount_info(&g, "/dev/sd0h", "ffs", "/usr/local", 0) == 1);
		CHECK(pm_apply_mount_info(&g, "/dev/sd1a", "ffs", "/other", 0) == 0);
		CHECK(pm_apply_mount_info(&g, "mfs:123", "mfs", "/ram", 0) == 0);
		CHECK(pm_apply_mount_info(&g, "/dev/sd0", "ffs", "/whole", 0) == 0);

		/* Brak sztucznych partycji; kontener GPT NIE dostaje mountu potomka */
		CHECK(g.part_count == 3);
		CHECK(cont->child_count == 4);
		CHECK(strcmp(cont->mount, "") == 0);
		CHECK(strcmp(pa->mount, "/") == 0);
		CHECK(strcmp(pl->mount, "/home") == 0);
		CHECK(strcmp(pd->mount, "/tmp") == 0);
		CHECK(strcmp(pb->mount, "") == 0);
		CHECK(strcmp(efi->mount, "/mnt/efi") == 0);
		CHECK(strcmp(other->mount, "") == 0);
		CHECK(strcmp(g.mounts,
		    "a:/, l:/home, d:/tmp, i:/mnt/efi, f:/usr, h:/usr/local") == 0);

		pm_disk_clear_mounts(&g);
		CHECK(g.mounts[0] == '\0');
		CHECK(pa->mount[0] == '\0' && pl->mount[0] == '\0' &&
		    pd->mount[0] == '\0' && efi->mount[0] == '\0');
		free_parts(&g);
	}

	CHECK(pm_dev_to_disk("/dev/sd0a", name, sizeof name, letter,
	    sizeof letter) == 0);
	CHECK(strcmp(name, "sd0") == 0);
	CHECK(strcmp(letter, "a") == 0);
	CHECK(pm_dev_to_disk("/dev/rsd0c", name, sizeof name, letter,
	    sizeof letter) == 0);
	CHECK(strcmp(name, "sd0") == 0);
	CHECK(strcmp(letter, "c") == 0);
	CHECK(pm_dev_to_disk("sd0a", name, sizeof name, letter,
	    sizeof letter) == 0);
	CHECK(strcmp(name, "sd0") == 0);
	CHECK(strcmp(letter, "a") == 0);
	CHECK(pm_dev_to_disk("/dev/vnd0c", name, sizeof name, letter,
	    sizeof letter) == 0);
	CHECK(strcmp(name, "vnd0") == 0);
	CHECK(strcmp(letter, "c") == 0);
	CHECK(pm_dev_to_disk("sd0", name, sizeof name, letter,
	    sizeof letter) == 0);
	CHECK(strcmp(letter, "") == 0);
	CHECK(pm_dev_to_disk("/dev/", name, sizeof name, letter,
	    sizeof letter) == -1);
	CHECK(pm_dev_to_disk("/dev/sd0!", name, sizeof name, letter,
	    sizeof letter) == -1);
	CHECK(pm_dev_to_disk(NULL, name, sizeof name, letter,
	    sizeof letter) == -1);

	/* partycja 'c' z mountu: cały nośnik, offset 0, znany rozmiar */
	{
		PmDisk vnd;

		memset(&vnd, 0, sizeof vnd);
		strlcpy(vnd.name, "vnd0", sizeof vnd.name);
		vnd.sector_size = 512;
		CHECK(pm_apply_mount(&vnd, "/dev/vnd0c", "cd9660",
		    "/mnt/debian-iso", 774144 * 1024) == 1);
		CHECK(vnd.part_count == 1);
		CHECK(vnd.size_known == 1);
		CHECK_U64(vnd.size, 774144ULL * 1024ULL);
		if (vnd.part_count == 1) {
			CHECK(vnd.parts[0].start_known == 1);
			CHECK_U64(vnd.parts[0].start, 0);
			CHECK(vnd.parts[0].size_known == 1);
			CHECK(strcmp(vnd.parts[0].fs, "cd9660") == 0);
		}
		free_parts(&vnd);
	}
}

static void
test_validate(void)
{
	PmDisk disk;
	PmPartition *a, *b;
	char err[PM_NOTE_LEN];

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	disk.size = 1000000;
	disk.size_known = 1;

	a = pm_disk_add_part(&disk, PM_KIND_GPT);
	CHECK(a != NULL);
	if (a == NULL)
		return;
	strlcpy(a->id, "GPT 1", sizeof a->id);
	a->start = 0;
	a->size = 500000;
	a->start_known = 1;
	a->size_known = 1;
	CHECK(pm_disk_validate(&disk, err, sizeof err) == 0);

	b = pm_disk_add_part(&disk, PM_KIND_GPT);
	CHECK(b != NULL);
	if (b == NULL)
		return;
	strlcpy(b->id, "GPT 2", sizeof b->id);
	b->start = 400000;
	b->size = 100000;
	b->start_known = 1;
	b->size_known = 1;
	CHECK(pm_disk_validate(&disk, err, sizeof err) == -1);
	CHECK(strstr(err, "nakładają") != NULL);

	b->start = 600000;
	b->size = 500000;
	CHECK(pm_disk_validate(&disk, err, sizeof err) == -1);
	CHECK(strstr(err, "wykracza") != NULL);

	b->start = 600000;
	b->size = 400000;
	CHECK(pm_disk_validate(&disk, err, sizeof err) == 0);

	free_parts(&disk);
}


static void
test_pqi_fat32_alias_and_letters(void)
{
	PmDisk disk;
	char err[PM_NOTE_LEN];
	const char *fdisk_txt =
	    "Disk: sd1\tgeometry: 245/255/63 [3941280 Sectors]\n"
	    "Offset: 0\tSignature: 0xAA55\n"
	    "            Starting         Ending         LBA Info:\n"
	    " #: id      C   H  S -      C   H  S [       start:        size ]\n"
	    "------------------------------------------------------------------------\n"
	    "*0: 0C      0   1  1 -    245  84 18 [          32:     3941248 ] Win95 FAT32L\n";
	const char *dl_txt =
	    "# /dev/rsd1c:\n"
	    "type: SCSI\n"
	    "bytes/sector: 512\n"
	    "sectors/track: 63\n"
	    "tracks/cylinder: 255\n"
	    "sectors/cylinder: 16065\n"
	    "cylinders: 245\n"
	    "total sectors: 3941280\n"
	    "16 partitions:\n"
	    "#                size           offset  fstype [fsize bsize   cpg]\n"
	    "  c:          3941280                0  unused\n"
	    "  i:          3941248               32   MSDOS\n";

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd1", sizeof disk.name);
	disk.sector_size = 512;
	CHECK(pm_parse_fdisk(fdisk_txt, &disk, err, sizeof err) == 1);
	CHECK(pm_parse_disklabel(dl_txt, &disk, err, sizeof err) == 1);
	CHECK(disk.part_count == 2);
	CHECK(disk.parts[1].kind == PM_KIND_LABEL);
	CHECK(disk.parts[1].index == 8);
	CHECK(pm_label_letter(&disk.parts[1]) == 'i');
	/* sd1i pokrywające FAT32 nie może zostać podpięte jako disklabel */
	CHECK(pm_attach_disklabel(&disk) == 0);
	CHECK(disk.part_count == 1);
	CHECK(disk.parts[0].kind == PM_KIND_MBR);
	CHECK(disk.parts[0].mbr_type == 0x0C);
	CHECK(disk.parts[0].has_label == 0);
	CHECK(disk.parts[0].child_count == 0);
	CHECK(strcmp(disk.parts[0].fs, "FAT") == 0);
	CHECK(disk.parts[0].dev_letter == 'i');
	CHECK(pm_partition_device_letter(&disk.parts[0]) == 'i');
	CHECK(pm_is_openbsd_container(&disk.parts[0]) == 0);
	CHECK(pm_disk_validate(&disk, err, sizeof err) == 0);
	/* Wymuszenie has_label na FAT32 musi zostać odrzucone przez walidator */
	disk.parts[0].has_label = 1;
	CHECK(pm_disk_validate(&disk, err, sizeof err) == -1);
	disk.parts[0].has_label = 0;
	free_parts(&disk);
}

/*
 * Docelowy układ pendrive'a PQI po zapisie: MBR 0 = OpenBSD (A6) z partycją
 * disklabel a=FFS, MBR 1 = FAT32. Etykieta zawiera dodatkowo wpis aliasu
 * i=MSDOS poza kontenerem OpenBSD. Jądro pokazuje go w disklabel, a model
 * musi przenieść go na partycję FAT32 jako literę urządzenia.
 */
static void
test_pqi_target_layout(void)
{
	PmDisk disk;
	PmPartition alias;
	char err[PM_NOTE_LEN];
	const char *fdisk_txt =
	    "Disk: sd1\tgeometry: 245/255/63 [3948544 Sectors]\n"
	    "Offset: 0\tSignature: 0xAA55\n"
	    "            Starting         Ending         LBA Info:\n"
	    " #: id      C   H  S -      C   H  S [       start:        size ]\n"
	    "------------------------------------------------------------------------\n"
	    " 0: A6      0   2  1 -    130 221 63 [        2048:     1048576 ] OpenBSD\n"
	    " 1: 0C    130 222  1 -    245  84 18 [     1050624:     2897920 ] Win95 FAT32L\n";
	const char *dl_txt =
	    "# /dev/rsd1c:\n"
	    "type: SCSI\n"
	    "bytes/sector: 512\n"
	    "sectors/track: 63\n"
	    "tracks/cylinder: 255\n"
	    "sectors/cylinder: 16065\n"
	    "cylinders: 245\n"
	    "total sectors: 3948544\n"
	    "16 partitions:\n"
	    "#                size           offset  fstype [fsize bsize   cpg]\n"
	    "  a:          1048576             2048  4.2BSD   2048 16384     1\n"
	    "  c:          3948544                0  unused\n"
	    "  i:          2897920          1050624   MSDOS\n";

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd1", sizeof disk.name);
	disk.sector_size = 512;
	CHECK(pm_parse_fdisk(fdisk_txt, &disk, err, sizeof err) == 2);
	CHECK(pm_parse_disklabel(dl_txt, &disk, err, sizeof err) == 2);
	CHECK(disk.part_count == 4);	/* 2 MBR + wpisy a i i */
	CHECK(pm_attach_disklabel(&disk) == 1);
	CHECK(disk.part_count == 2);
	CHECK(strcmp(disk.parts[0].id, "MBR 0") == 0);
	CHECK(disk.parts[0].mbr_type == 0xA6);
	CHECK(pm_is_openbsd_container(&disk.parts[0]) == 1);
	CHECK(disk.parts[0].child_count == 1);
	if (disk.parts[0].child_count == 1) {
		CHECK(pm_label_letter(&disk.parts[0].children[0]) == 'a');
		CHECK(strcmp(disk.parts[0].children[0].fs, "ffs") == 0);
		CHECK(pm_partition_start_lba(&disk.parts[0].children[0]) ==
		    2048);
		CHECK(pm_partition_size_lba(&disk.parts[0].children[0]) ==
		    1048576);
	}
	CHECK(disk.parts[1].mbr_type == 0x0C);
	CHECK(disk.parts[1].dev_letter == 'i');
	CHECK(pm_partition_device_letter(&disk.parts[1]) == 'i');
	CHECK(pm_partition_start_lba(&disk.parts[1]) == 1050624);
	CHECK(pm_partition_size_lba(&disk.parts[1]) == 2897920);
	CHECK(strcmp(disk.parts[1].fs, "FAT") == 0);
	CHECK(pm_disk_validate(&disk, err, sizeof err) == 0);

	/* Identyfikatory różnią się źródłem: "a" (kolejka) vs "sd1a" (odczyt). */
	memset(&alias, 0, sizeof alias);
	snprintf(alias.id, sizeof alias.id, "a");
	alias.kind = PM_KIND_LABEL;
	alias.index = 0;
	CHECK(pm_same_label_part(&alias, &disk.parts[0].children[0]) == 1);
	snprintf(alias.id, sizeof alias.id, "sd1a");
	CHECK(pm_same_label_part(&alias, &disk.parts[0].children[0]) == 1);
	snprintf(alias.id, sizeof alias.id, "sd1b");
	CHECK(pm_same_label_part(&alias, &disk.parts[0].children[0]) == 0);

	free_parts(&disk);
}

/*
 * W-03: disklabel ma wspolny typ FS_EXT2FS dla ext2/ext3/ext4. GUI nie
 * moze zgadywac "ext2"; bez superbloku musi pokazac typ niepotwierdzony.
 */
static void
test_ext_display(void)
{
	PmPartition p;

	CHECK(strcmp(pm_fs_display("Ext2FS"), "ext?") == 0);
	CHECK(strcmp(pm_fs_display("ext2"), "ext2") == 0);
	CHECK(strcmp(pm_fs_display("FFS"), "ffs") == 0);
	CHECK(strcmp(pm_fs_display("MSDOS"), "FAT") == 0);

	memset(&p, 0, sizeof p);
	snprintf(p.fs, sizeof p.fs, "ext?");
	CHECK(strcmp(pm_partition_fs_display(&p), "ext2/3/4?") == 0);
	snprintf(p.fs, sizeof p.fs, "ext2");
	CHECK(strcmp(pm_partition_fs_display(&p), "ext2/3/4?") == 0);
	p.fs_confirmed = 1;
	snprintf(p.fs, sizeof p.fs, "ext3");
	CHECK(strcmp(pm_partition_fs_display(&p), "ext3") == 0);
	memset(&p, 0, sizeof p);
	snprintf(p.fs, sizeof p.fs, "ffs");
	p.fs_confirmed = 1;
	CHECK(strcmp(pm_partition_fs_display(&p), "ffs") == 0);

	/* Ta sama klasyfikacja co backend (wspolna funkcja). */
	CHECK(strcmp(pm_fs_classify_ext(0, 0, 0), "ext2") == 0);
	CHECK(strcmp(pm_fs_classify_ext(0x4, 0, 0), "ext3") == 0);
	CHECK(strcmp(pm_fs_classify_ext(0, 0x40, 0), "ext4") == 0);
	CHECK(strcmp(pm_fs_classify_ext(0, 0x80, 0), "ext4") == 0);
	CHECK(strcmp(pm_fs_classify_ext(0x4, 0x40, 0), "ext4") == 0);
}

int
main(void)
{
	test_formatting();
	test_ext_display();
	test_disknames();
	test_dmesg();
	test_fdisk_mbr();
	test_fdisk_gpt();
	test_fdisk_bad();
	test_disklabel();
	test_disklabel_bad();
	test_attach();
	test_mounts_and_devs();
	test_validate();
	test_pqi_fat32_alias_and_letters();
	test_pqi_target_layout();

	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_MODEL FAIL\n");
		return 1;
	}
	printf("TEST_MODEL PASS\n");
	return 0;
}
