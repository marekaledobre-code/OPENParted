
#include "../src/priv_client.c"

int main(void)
{
	PmDisk disk;
	PmPartition *p;
	memset(&disk, 0, sizeof disk);
	p = pm_disk_add_part(&disk, PM_KIND_GPT);
	if (p == NULL) return 1;
	p->start_known = p->size_known = 1; p->start = 1048576; p->size = 50331648;
	parse_ext_probes("@@EXT@@\n1048576 50331648 ext4 1\n@@END@@\n", &disk);
	if (strcmp(p->fs, "ext4") || !p->fs_confirmed || !p->ext_resize_ready) return 1;
	parse_ext_probes("@@EXT@@\n1048577 50331648 ext2 1\n1048576 50331648 FAT 1\n1048576 50331648 ext2 2\n@@END@@\n", &disk);
	if (strcmp(p->fs, "ext4")) return 1;
	parse_ext_probes("@@EXT@@\n1048576 50331648 ext3 0\n@@END@@\n", &disk);
	if (strcmp(p->fs, "ext3") || p->ext_resize_ready) return 1;
	parse_fs_probes("@@FS@@\n1048576 50331648 NTFS\n@@END@@\n", &disk);
	if (strcmp(p->fs, "NTFS") || !p->fs_confirmed) return 1;
	parse_fs_probes("@@FS@@\n1048576 50331648 none\n@@END@@\n", &disk);
	if (p->fs_confirmed) return 1;
	parse_fs_probes("@@FS@@\n1048576 50331648 bogus\n@@END@@\n", &disk);
	if (p->fs_confirmed) return 1;
	parse_fs_probes("@@FS@@\n1048576 50331648 ffs\n@@END@@\n", &disk);
	if (strcmp(p->fs, "ffs") || !p->fs_confirmed) return 1;
	parse_fs_probes("@@FS@@\n1048576 50331648 ffs 33554432 8388608\n@@END@@\n", &disk);
	if (p->ffs_size_bytes != 33554432 || p->ffs_group_bytes != 8388608) return 1;
	pm_disk_free(&disk); puts("RESIZE_METADATA PASS"); return 0;
}
