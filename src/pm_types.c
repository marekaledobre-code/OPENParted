/*
 * pm_types.c - katalog typów partycji i systemów plików.
 */
#include "pm_types.h"

#include <sys/stat.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * Kolejność ma znaczenie: dla danego GUID/kodu pierwszy wpis jest nazwą
 * kanoniczną używaną przy odczycie. Wpisy z gui_visible=0 to aliasy
 * zgodności (np. "Linux", "EFI Sys", "FAT32").
 */
static const PmPartitionType types[] = {
	{ "EFI System", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", 0xEF,
	    "FAT32", 1 },
	{ "EFI Sys", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", 0xEF,
	    "FAT32", 0 },
	{ "EFI", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", 0xEF,
	    "FAT32", 0 },
	{ "Microsoft Basic Data", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
	    0x07, "", 1 },
	{ "MS Basic Data", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
	    0x07, "", 0 },
	{ "Microsoft Reserved", "E3C9E316-0B5C-4DB8-817D-F92DF00215AE",
	    0, "", 1 },
	{ "Windows Recovery", "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC",
	    0x27, "NTFS", 1 },
	{ "Linux filesystem", "0FC63DAF-8483-4772-8E79-3D69D8477DE4",
	    0x83, "ext4", 1 },
	{ "Linux", "0FC63DAF-8483-4772-8E79-3D69D8477DE4", 0x83,
	    "ext4", 0 },
	{ "Linux swap", "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F", 0x82,
	    "linux-swap", 1 },
	{ "Linux LVM", "E6D6D379-F507-44C2-A23C-238F2A3DF928", 0x8E,
	    "", 1 },
	{ "Linux RAID", "A19D880F-05FC-4D3B-A006-743F0F84911E", 0xFD,
	    "", 1 },
	{ "Linux home", "933AC7E1-2EB4-4F13-B844-0E14E2AEF915", 0x83,
	    "ext4", 1 },
	{ "Linux root", "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709", 0x83,
	    "ext4", 1 },
	{ "FreeBSD UFS", "516E7CB6-6ECF-11D6-8FF8-00022D09712B", 0xA5,
	    "ufs2", 1 },
	{ "FreeBSD", "516E7CB6-6ECF-11D6-8FF8-00022D09712B", 0xA5,
	    "ufs2", 0 },
	{ "FreeBSD swap", "516E7CB5-6ECF-11D6-8FF8-00022D09712B", 0,
	    "", 1 },
	{ "FreeBSD ZFS", "516E7CBA-6ECF-11D6-8FF8-00022D09712B", 0,
	    "", 1 },
	{ "NetBSD FFS", "49F48D5A-B10E-11DC-B99B-0019D1879648", 0xA9,
	    "ffsv2", 1 },
	{ "NetBSD", "49F48D5A-B10E-11DC-B99B-0019D1879648", 0xA9,
	    "ffsv2", 0 },
	{ "NetBSD swap", "49F48D32-B10E-11DC-B99B-0019D1879648", 0,
	    "", 1 },
	{ "Apple HFS+", "48465300-0000-11AA-AA11-00306543ECAC", 0xAF,
	    "hfsplus", 1 },
	{ "HFS+", "48465300-0000-11AA-AA11-00306543ECAC", 0xAF,
	    "", 0 },
	{ "Apple APFS", "7C3457EF-0000-11AA-AA11-00306543ECAC", 0,
	    "apfs", 1 },
	{ "BIOS Boot", "21686148-6449-6E6F-744E-656564454649", 0,
	    "", 1 },
	{ "OpenBSD", "824CC7A0-36A8-11E3-890A-952519AD3F61", 0xA6,
	    "ffs", 1 },
	{ "FAT32", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", 0x0C,
	    "FAT32", 1 },
	{ "FAT16", "", 0x06, "FAT16", 1 },
	{ "FAT12", "", 0x01, "FAT12", 1 },
	{ "FAT", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", 0x0C,
	    "FAT32", 0 },
	{ "NTFS", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", 0x07,
	    "NTFS", 0 },
	{ "Extended", "", 0x0F, "", 1 },
	{ "Extended (CHS)", "", 0x05, "", 0 },
};

static const PmFsType filesystems[] = {
	{ "ffs", "FFS (OpenBSD, domyślny)" },
	{ "FFS1", "FFS1 (OpenBSD)" },
	{ "FFS2", "FFS2 (OpenBSD)" },
	{ "FAT12", "FAT12" },
	{ "FAT16", "FAT16" },
	{ "FAT32", "FAT32" },
	{ "FAT", "FAT (automatyczny)" },
	{ "ext2", "ext2" },
	{ "ext3", "ext3" },
	{ "ext4", "ext4" },
	{ "NTFS", "NTFS" },
	{ "ufs1", "UFS1 (FreeBSD)" },
	{ "ufs2", "UFS2 (FreeBSD)" },
	{ "ffsv1", "FFSv1 (NetBSD)" },
	{ "ffsv2", "FFSv2 (NetBSD)" },
	{ "exFAT", "exFAT" },
	{ "linux-swap", "Linux Swap (4 KiB)" },
	{ "f2fs", "F2FS" },
	{ "nilfs2", "NILFS2" },
	{ "udf", "UDF 1.02" },
	{ "hfs", "HFS (Classic)" },
	{ "hfsplus", "HFS+ (macOS)" },
	{ "apfs", "APFS (macOS)" },
	{ "btrfs", "Btrfs (Linux)" },
	{ "xfs", "XFS (Linux)" },
};

const PmPartitionType *
pm_type_table(size_t *count)
{
	if (count != NULL)
		*count = sizeof types / sizeof types[0];
	return types;
}

const PmPartitionType *
pm_type_by_name(const char *name)
{
	size_t i;

	if (name == NULL)
		return NULL;
	for (i = 0; i < sizeof types / sizeof types[0]; i++) {
		if (strcasecmp(name, types[i].name) == 0)
			return &types[i];
	}
	return NULL;
}

const PmPartitionType *
pm_type_by_guid(const char *guid)
{
	size_t i;

	if (guid == NULL || guid[0] == '\0')
		return NULL;
	for (i = 0; i < sizeof types / sizeof types[0]; i++) {
		if (types[i].gpt_guid[0] != '\0' &&
		    strcasecmp(guid, types[i].gpt_guid) == 0)
			return &types[i];
	}
	return NULL;
}

const PmPartitionType *
pm_type_by_mbr(unsigned int code)
{
	size_t i;

	if (code == 0)
		return NULL;
	for (i = 0; i < sizeof types / sizeof types[0]; i++) {
		if (types[i].mbr_type == code)
			return &types[i];
	}
	return NULL;
}

int
pm_type_guid_valid(const char *guid)
{
	int dashes = 0;
	size_t i, len;

	if (guid == NULL)
		return 0;
	len = strlen(guid);
	if (len != 36)
		return 0;
	for (i = 0; i < len; i++) {
		if (guid[i] == '-') {
			if (i != 8 && i != 13 && i != 18 && i != 23)
				return 0;
			dashes++;
			continue;
		}
		if (!isxdigit((unsigned char)guid[i]))
			return 0;
	}
	return dashes == 4;
}

int
pm_type_is_openbsd(const char *name, const char *guid, unsigned int mbr)
{
	if (name != NULL && strcasecmp(name, "OpenBSD") == 0)
		return 1;
	if (mbr == 0xA6)
		return 1;
	if (guid != NULL && strcasecmp(guid,
	    "824CC7A0-36A8-11E3-890A-952519AD3F61") == 0)
		return 1;
	return 0;
}

int
pm_type_guid_for(const char *name, const char *explicit_guid,
    char *out, size_t outlen)
{
	const PmPartitionType *t;

	if (out == NULL || outlen == 0)
		return -1;
	out[0] = '\0';
	if (explicit_guid != NULL && explicit_guid[0] != '\0') {
		if (!pm_type_guid_valid(explicit_guid))
			return -1;
		snprintf(out, outlen, "%s", explicit_guid);
		return 0;
	}
	t = pm_type_by_name(name);
	if (t == NULL || t->gpt_guid[0] == '\0')
		return -1;
	snprintf(out, outlen, "%s", t->gpt_guid);
	return 0;
}

unsigned int
pm_type_mbr_for(const char *name, unsigned int explicit_code)
{
	const PmPartitionType *t;

	if (explicit_code > 0 && explicit_code <= 0xFF)
		return explicit_code;
	t = pm_type_by_name(name);
	if (t == NULL)
		return 0;
	return t->mbr_type;
}

const char *
pm_type_name_for_guid(const char *guid)
{
	const PmPartitionType *t = pm_type_by_guid(guid);

	return t != NULL ? t->name : "Custom GPT";
}

const char *
pm_type_name_for_mbr(unsigned int code)
{
	const PmPartitionType *t = pm_type_by_mbr(code);
	static _Thread_local char unknown[8];

	if (t != NULL)
		return t->name;
	snprintf(unknown, sizeof unknown, "0x%02X", code & 0xFF);
	return unknown;
}

const char *
pm_type_default_fs(const char *name)
{
	const PmPartitionType *t = pm_type_by_name(name);

	return t != NULL ? t->default_fs : "";
}

const PmFsType *
pm_fs_table(size_t *count)
{
	if (count != NULL)
		*count = sizeof filesystems / sizeof filesystems[0];
	return filesystems;
}

const PmFsType *
pm_fs_by_id(const char *id)
{
	size_t i;

	if (id == NULL || id[0] == '\0')
		return NULL;
	for (i = 0; i < sizeof filesystems / sizeof filesystems[0]; i++) {
		if (strcasecmp(id, filesystems[i].id) == 0)
			return &filesystems[i];
	}
	return NULL;
}

int
pm_fs_is_known(const char *id)
{
	return id != NULL && (id[0] == '\0' || pm_fs_by_id(id) != NULL);
}

int
pm_fs_is_ffs(const char *id)
{
	return id != NULL && (strcasecmp(id, "ffs") == 0 ||
	    strcasecmp(id, "FFS1") == 0 || strcasecmp(id, "FFS2") == 0);
}

int
pm_fs_is_fat(const char *id)
{
	if (id == NULL)
		return 0;
	return strcasecmp(id, "FAT") == 0 ||
	    strcasecmp(id, "FAT12") == 0 ||
	    strcasecmp(id, "FAT16") == 0 ||
	    strcasecmp(id, "FAT32") == 0;
}

#ifndef PM_FORMAT_DIR
#define PM_FORMAT_DIR "/usr/local/libexec/openparted"
#endif

static const struct image_format {
	const char *fs, *type, *tool, *device;
} image_formats[] = {
	{ "xfs", "Linux filesystem", PM_FORMAT_DIR "/mkfs.xfs",
	    "/usr/local/sbin/openparted/mkfs.xfs" },
	{ "ffsv2", "NetBSD FFS", PM_FORMAT_DIR "/newfs_netbsd",
	    "/usr/local/sbin/openparted/newfs_netbsd" },
	{ "ffsv1", "NetBSD FFS", PM_FORMAT_DIR "/newfs_netbsd",
	    "/usr/local/sbin/openparted/newfs_netbsd" },
	{ "ufs2", "FreeBSD UFS", PM_FORMAT_DIR "/newfs_freebsd",
	    "/usr/local/sbin/openparted/newfs_freebsd" },
	{ "ufs1", "FreeBSD UFS", PM_FORMAT_DIR "/newfs_freebsd",
	    "/usr/local/sbin/openparted/newfs_freebsd" },
	{ "exFAT", "Microsoft Basic Data", PM_FORMAT_DIR "/mkexfatfs",
	    "/usr/local/sbin/openparted/mkexfatfs" },
	{ "udf", "Microsoft Basic Data", PM_FORMAT_DIR "/mkudffs",
	    "/usr/local/sbin/openparted/mkudffs" },
	{ "linux-swap", "Linux swap", NULL, NULL },
	{ "btrfs", "Linux filesystem", PM_FORMAT_DIR "/mkfs.btrfs",
	    "/usr/local/sbin/openparted/mkfs.btrfs" },
	{ "f2fs", "Linux filesystem", PM_FORMAT_DIR "/mkfs.f2fs",
	    "/usr/local/sbin/openparted/mkfs.f2fs" },
	{ "nilfs2", "Linux filesystem", PM_FORMAT_DIR "/mkfs.nilfs2",
	    "/usr/local/sbin/openparted/mkfs.nilfs2" },
	{ "hfs", "Apple HFS+", PM_FORMAT_DIR "/hformat",
	    "/usr/local/sbin/openparted/hformat" },
	{ "hfsplus", "Apple HFS+", PM_FORMAT_DIR "/newfs_hfs",
	    "/usr/local/sbin/openparted/newfs_hfs" },
};

static const struct image_format *
image_format(const char *id)
{
	size_t i;

	for (i = 0; id && i < sizeof image_formats / sizeof image_formats[0]; i++)
		if (strcasecmp(id, image_formats[i].fs) == 0)
			return &image_formats[i];
	return NULL;
}

const PmPartitionType *
pm_format_type(const char *id)
{
	const struct image_format *f = image_format(id);

	return f ? pm_type_by_name(f->type) : NULL;
}

int
pm_fs_foreign_ufs(const char *id)
{
	return id && (!strcasecmp(id, "ufs1") || !strcasecmp(id, "ufs2") ||
	    !strcasecmp(id, "ffsv1") || !strcasecmp(id, "ffsv2"));
}

int
pm_format_geometry(const char *id, uint64_t size, uint32_t ss)
{
	if (!ss)
		ss = 512;
	if ((ss != 512 && ss != 4096) || !size || size % ss || size > INT64_MAX)
		return 0;
	if (pm_fs_foreign_ufs(id))
		return size >= (8ULL << 20) && !(size % 4096);
	if (!strcasecmp(id, "xfs"))
		return size >= (300ULL << 20) && !(size % 4096);
	if (!strcasecmp(id, "linux-swap"))
		return size >= 40960 && !(size % 4096) &&
		    size / 4096 - 1 <= UINT32_MAX;
	if (!strcasecmp(id, "udf"))
		return size / ss <= UINT32_MAX;
	if (!strcasecmp(id, "exFAT") || !strcasecmp(id, "hfs"))
		return ss == 512;
	return !(size % 4096);
}

static int
tool_ok(const char *path)
{
	return path != NULL && access(path, X_OK) == 0;
}

const char *
pm_fs_tool_path(const char *id, int image_backend)
{
	const struct image_format *f = image_format(id);

	if (f && !image_backend) {
		struct stat st;

		return f->device && lstat("/usr/local/sbin/openparted", &st) == 0 &&
		    S_ISDIR(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 022) &&
		    lstat(f->device, &st) == 0 &&
		    S_ISREG(st.st_mode) && st.st_uid == 0 &&
		    !(st.st_mode & 022) && tool_ok(f->device) ? f->device : NULL;
	}
	if (f)
		return geteuid() != 0 && !issetugid() &&
		    tool_ok(f->tool) ? f->tool : NULL;
	if (id == NULL)
		return NULL;
	if (pm_fs_is_ffs(id)) {
		if (image_backend)
			return tool_ok("/usr/sbin/makefs") ?
			    "/usr/sbin/makefs" : NULL;
		return tool_ok("/sbin/newfs") ? "/sbin/newfs" : NULL;
	}
	if (pm_fs_is_fat(id)) {
		if (image_backend)
			return tool_ok("/usr/sbin/makefs") ?
			    "/usr/sbin/makefs" : NULL;
		return tool_ok("/sbin/newfs_msdos") ?
		    "/sbin/newfs_msdos" : NULL;
	}
	if (strcasecmp(id, "ext2") == 0)
		return tool_ok("/usr/local/sbin/mkfs.ext2") ?
		    "/usr/local/sbin/mkfs.ext2" : NULL;
	if (strcasecmp(id, "ext3") == 0)
		return tool_ok("/usr/local/sbin/mkfs.ext3") ?
		    "/usr/local/sbin/mkfs.ext3" : NULL;
	if (strcasecmp(id, "ext4") == 0)
		return tool_ok("/usr/local/sbin/mkfs.ext4") ?
		    "/usr/local/sbin/mkfs.ext4" : NULL;
	if (strcasecmp(id, "NTFS") == 0) {
		if (tool_ok("/usr/local/sbin/mkntfs"))
			return "/usr/local/sbin/mkntfs";
		if (tool_ok("/usr/local/sbin/mkfs.ntfs"))
			return "/usr/local/sbin/mkfs.ntfs";
		return NULL;
	}
	return NULL;
}

static const char *
trusted_openparted_tool(const char *img, const char *dev, int image_backend)
{
	if (!image_backend) {
		struct stat st;
		return lstat("/usr/local/sbin/openparted", &st) == 0 &&
		    S_ISDIR(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 022) &&
		    lstat(dev, &st) == 0 && S_ISREG(st.st_mode) &&
		    st.st_uid == 0 && !(st.st_mode & 022) && tool_ok(dev) ? dev : NULL;
	}
	return geteuid() != 0 && !issetugid() && tool_ok(img) ? img : NULL;
}

const char *
pm_grow_tool_path(const char *id, int image_backend)
{
	const char *img = NULL, *dev = NULL;

	if (id == NULL)
		return NULL;
	if (strcasecmp(id, "f2fs") == 0) {
		img = PM_FORMAT_DIR "/resize.f2fs";
		dev = "/usr/local/sbin/openparted/resize.f2fs";
	} else if (strcasecmp(id, "ufs1") == 0 || strcasecmp(id, "ufs2") == 0) {
		img = PM_FORMAT_DIR "/growfs_freebsd";
		dev = "/usr/local/sbin/openparted/growfs_freebsd";
	} else if (strcasecmp(id, "ffsv1") == 0 || strcasecmp(id, "ffsv2") == 0) {
		img = PM_FORMAT_DIR "/resize_netbsd";
		dev = "/usr/local/sbin/openparted/resize_netbsd";
	} else {
		return NULL;
	}
	return trusted_openparted_tool(img, dev, image_backend);
}

int
pm_fs_can_grow(const char *id, int image_backend)
{
	if (id == NULL || id[0] == '\0')
		return 0;
	if (strcasecmp(id, "linux-swap") == 0 || strcasecmp(id, "exFAT") == 0 ||
	    strcasecmp(id, "FAT12") == 0)
		return 1;
	return pm_grow_tool_path(id, image_backend) != NULL;
}

const char *
pm_shrink_tool_path(const char *id, int image_backend)
{
	/* Only NetBSD FFSv1 supports native in-place shrink via resize_netbsd. */
	if (id == NULL || strcasecmp(id, "ffsv1") != 0)
		return NULL;
	return pm_grow_tool_path(id, image_backend);
}

const char *
pm_fsck_tool_path(const char *id, int image_backend)
{
	if (id == NULL)
		return NULL;
	if (strcasecmp(id, "ffsv1") == 0 || strcasecmp(id, "ffsv2") == 0)
		return trusted_openparted_tool(PM_FORMAT_DIR "/fsck_netbsd",
		    "/usr/local/sbin/openparted/fsck_netbsd", image_backend);
	if (strcasecmp(id, "ufs1") == 0 || strcasecmp(id, "ufs2") == 0)
		return trusted_openparted_tool(PM_FORMAT_DIR "/fsck_freebsd",
		    "/usr/local/sbin/openparted/fsck_freebsd", image_backend);
	return NULL;
}

const char *
pm_migrate_tool_path(int image_backend)
{
	return trusted_openparted_tool(PM_FORMAT_DIR "/migrate_bsd_ufs",
	    "/usr/local/sbin/openparted/migrate_bsd_ufs", image_backend);
}

int
pm_fs_can_shrink_native(const char *id, int image_backend)
{
	return pm_shrink_tool_path(id, image_backend) != NULL;
}

int
pm_fs_can_shrink_offline(const char *id, int image_backend)
{
	if (id == NULL)
		return 0;
	/* Stage 2: NetBSD FFSv2 and FreeBSD UFS1 enabled; FreeBSD UFS2 follows in stage 3. */
	if (strcasecmp(id, "ffsv2") != 0 && strcasecmp(id, "ufs1") != 0)
		return 0;
	return pm_fs_tool_path(id, image_backend) != NULL &&
	    pm_fsck_tool_path(id, image_backend) != NULL &&
	    pm_migrate_tool_path(image_backend) != NULL;
}

int
pm_fs_available(const char *id, int image_backend)
{
	if (id == NULL || id[0] == '\0')
		return 1;
	if (strcasecmp(id, "linux-swap") == 0)
		return 1;
	return pm_fs_tool_path(id, image_backend) != NULL;
}

const char *
pm_fs_label(const char *id)
{
	const PmFsType *t = pm_fs_by_id(id);

	return t != NULL ? t->label : id;
}

const char *
pm_fs_classify_ext(uint32_t compat, uint32_t incompat, uint32_t rocompat)
{
	/*
	 * Kolejnosc jak w e2fsprogs: najpierw cechy ext4 (extent,
	 * 64bit, metadata_csum, flex_bg), potem has_journal (ext3),
	 * w przeciwnym razie ext2.
	 */
	if ((incompat & (0x0040U | 0x0080U | 0x0200U | 0x0400U)) != 0 ||
	    (rocompat & 0x0400U) != 0)
		return "ext4";
	if ((compat & 0x0004U) != 0)
		return "ext3";
	return "ext2";
}

int
pm_fs_matches(const char *detected, const char *requested)
{
	if (requested == NULL || requested[0] == '\0')
		return 1;
	if (detected == NULL || detected[0] == '\0')
		return 0;
	if (strcasecmp(requested, "FAT") == 0)
		return pm_fs_is_fat(detected);
	if (pm_fs_is_fat(requested))
		return strcasecmp(detected, requested) == 0 ||
		    strcasecmp(detected, "FAT") == 0;
	if (strcasecmp(requested, "ext2") == 0 ||
	    strcasecmp(requested, "ext3") == 0 ||
	    strcasecmp(requested, "ext4") == 0)
		return strcasecmp(detected, requested) == 0;
	return strcasecmp(detected, requested) == 0;
}
