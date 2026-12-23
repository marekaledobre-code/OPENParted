/*
 * test_types.c - katalog typów partycji i systemów plików.
 */
#include "pm_types.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int checks;
static int failures;

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond) {
		printf("TYPES OK   %s\n", msg);
	} else {
		printf("TYPES FAIL %s\n", msg);
		failures++;
	}
}

int
main(void)
{
	const PmPartitionType *t;
	size_t n, i, visible_gpt = 0, visible_mbr = 0;
	char guid[40];

	setvbuf(stdout, NULL, _IONBF, 0);

	t = pm_type_by_name("Linux filesystem");
	check(t != NULL && t->gpt_guid[0] != '\0' && t->mbr_type == 0x83,
	    "Linux filesystem: GUID i 0x83");
	t = pm_type_by_name("Linux swap");
	check(t != NULL && t->mbr_type == 0x82, "Linux swap: 0x82");
	t = pm_type_by_name("Linux LVM");
	check(t != NULL && t->mbr_type == 0x8E, "Linux LVM: 0x8E");
	t = pm_type_by_name("Linux RAID");
	check(t != NULL && t->mbr_type == 0xFD, "Linux RAID: 0xFD");
	t = pm_type_by_name("Microsoft Basic Data");
	check(t != NULL && t->mbr_type == 0x07 &&
	    strcasecmp(t->gpt_guid,
	    "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7") == 0,
	    "Microsoft Basic Data: GUID i 0x07");
	t = pm_type_by_name("EFI System");
	check(t != NULL && t->mbr_type == 0xEF, "EFI System: 0xEF");
	t = pm_type_by_name("FreeBSD UFS");
	check(t != NULL && t->mbr_type == 0xA5, "FreeBSD UFS: 0xA5");
	t = pm_type_by_name("NetBSD FFS");
	check(t != NULL && t->mbr_type == 0xA9, "NetBSD FFS: 0xA9");
	t = pm_type_by_name("Apple HFS+");
	check(t != NULL && t->mbr_type == 0xAF, "Apple HFS+: 0xAF");
	t = pm_type_by_name("Apple APFS");
	check(t != NULL && t->mbr_type == 0 &&
	    strcasecmp(t->gpt_guid,
	    "7C3457EF-0000-11AA-AA11-00306543ECAC") == 0,
	    "Apple APFS: GUID GPT");
	t = pm_type_by_name("BIOS Boot");
	check(t != NULL && t->mbr_type == 0 &&
	    strcasecmp(t->gpt_guid,
	    "21686148-6449-6E6F-744E-656564454649") == 0,
	    "BIOS Boot: GUID GPT");
	t = pm_type_by_name("OpenBSD");
	check(t != NULL && t->mbr_type == 0xA6, "OpenBSD: 0xA6");

	check(pm_type_by_name("Linux") != NULL, "alias Linux");
	check(pm_type_by_name("EFI Sys") != NULL, "alias EFI Sys");
	check(strcasecmp(pm_type_name_for_guid(
	    "0FC63DAF-8483-4772-8E79-3D69D8477DE4"),
	    "Linux filesystem") == 0, "GUID -> nazwa Linux");
	check(strcmp(pm_type_name_for_mbr(0x83), "Linux filesystem") == 0,
	    "0x83 -> Linux filesystem");
	check(strcmp(pm_type_name_for_mbr(0x99), "0x99") == 0,
	    "nieznany kod MBR zachowany");

	check(pm_type_is_openbsd("Custom", NULL, 0xA6),
	    "0xA6 rozpoznany jako OpenBSD");
	check(pm_type_is_openbsd("Custom",
	    "824CC7A0-36A8-11E3-890A-952519AD3F61", 0),
	    "GUID OpenBSD rozpoznany bez nazwy");

	check(pm_type_guid_valid("12345678-1234-5678-9ABC-DEF012345678"),
	    "poprawny GUID");
	check(!pm_type_guid_valid("1234"),
	    "niepoprawny GUID odrzucony");
	check(pm_type_guid_for("Własny", "12345678-1234-5678-9ABC-DEF012345678",
	    guid, sizeof guid) == 0 &&
	    strcasecmp(guid, "12345678-1234-5678-9ABC-DEF012345678") == 0,
	    "custom GUID zachowany");
	check(pm_type_mbr_for("Własny", 0x99) == 0x99,
	    "custom kod MBR zachowany");

	t = pm_type_table(&n);
	for (i = 0; i < n; i++) {
		if (!t[i].gui_visible)
			continue;
		if (t[i].gpt_guid[0] != '\0')
			visible_gpt++;
		if (t[i].mbr_type != 0)
			visible_mbr++;
	}
	check(visible_gpt >= 15, "co najmniej 15 typów GPT w GUI");
	check(visible_mbr >= 10, "co najmniej 10 typów MBR w GUI");

	check(pm_fs_is_known("ext4") && pm_fs_is_known("NTFS") &&
	    pm_fs_is_known("FAT12") && pm_fs_is_known("FAT16") &&
	    pm_fs_is_known("FAT32"), "znane systemy plików");
	{
		static const struct {
			const char *type, *fs, *guid;
			unsigned int mbr;
		} foreign[] = {
			{ "FreeBSD UFS", "ufs2",
			  "516E7CB6-6ECF-11D6-8FF8-00022D09712B", 0xA5 },
			{ "NetBSD FFS", "ffsv2",
			  "49F48D5A-B10E-11DC-B99B-0019D1879648", 0xA9 },
			{ "Apple HFS+", "hfsplus",
			  "48465300-0000-11AA-AA11-00306543ECAC", 0xAF },
			{ "Apple APFS", "apfs",
			  "7C3457EF-0000-11AA-AA11-00306543ECAC", 0 },
			{ "Linux filesystem", "ext4",
			  "0FC63DAF-8483-4772-8E79-3D69D8477DE4", 0x83 },
		};
		static const char *new_fs[] = { "ufs1", "ufs2", "ffsv1",
		    "ffsv2", "hfsplus", "apfs", "btrfs", "xfs" };

		for (i = 0; i < sizeof foreign / sizeof foreign[0]; i++) {
			t = pm_type_by_name(foreign[i].type);
			check(t != NULL &&
			    strcasecmp(t->gpt_guid, foreign[i].guid) == 0 &&
			    t->mbr_type == foreign[i].mbr &&
			    strcmp(pm_type_default_fs(foreign[i].type),
			    foreign[i].fs) == 0,
			    foreign[i].type);
		}
		for (i = 0; i < sizeof new_fs / sizeof new_fs[0]; i++) {
			check(pm_fs_is_known(new_fs[i]) &&
			    (pm_format_type(new_fs[i]) || !pm_fs_available(new_fs[i], 1)) &&
			    (!pm_fs_available(new_fs[i], 0) || pm_format_type(new_fs[i])), new_fs[i]);
		}
	}
	check(pm_fs_is_known("exFAT"), "exFAT");
	check(pm_fs_available("ffs", 1), "ffs dostępny dla obrazu");
	check(pm_fs_available("ffs", 0), "ffs dostępny dla urządzenia");
	check(pm_fs_available("FAT", 1), "FAT dostępny dla obrazu");
	check(!pm_format_geometry("exFAT", 1ULL << 32, 4096), "mkexfatfs: 512 B");
	check(pm_format_geometry("udf", 1ULL << 32, 4096), "UDF 4 GiB 4Kn");
	check(pm_format_geometry("linux-swap", 1ULL << 31, 4096) &&
	    !pm_format_geometry("linux-swap", 1ULL << 45, 512), "swap v1: limit stron");
	if (access("/usr/local/sbin/mkfs.ext4", X_OK) == 0)
		check(pm_fs_available("ext4", 1), "ext4 wykryty");
	if (access("/usr/local/sbin/mkntfs", X_OK) == 0)
		check(pm_fs_available("NTFS", 1), "NTFS wykryty");
	check(pm_fs_matches("FAT", "FAT32"), "FAT32 pasuje do FAT");
	check(pm_fs_matches("ext4", "ext4"), "ext4 pasuje do ext4");
	check(!pm_fs_matches("ext4", "ext3"), "ext3 != ext4");
	check(pm_fs_matches("NTFS", "NTFS"), "NTFS pasuje");

	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_TYPES FAIL\n");
		return 1;
	}
	printf("TEST_TYPES PASS\n");
	return 0;
}
