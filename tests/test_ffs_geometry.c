#include "pm_ffs.h"
#include "pm_ops.h"
#include <sys/param.h>
#include <sys/stat.h>
#include <ufs/ffs/fs.h>
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	char path[] = "/tmp/pm-ffs-geometry-XXXXXX";
	unsigned char buf[SBSIZE];
	int fd, version, ss, fsize;
	if (argc == 2) {
		struct stat st;
		PmPartition p = {0};
		fd = open(argv[1], O_RDONLY);
		assert(fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode));
		p.size = (uint64_t)st.st_size; p.sector_size = 512;
		assert(pm_ffs_probe_fd(fd, &p) == 0);
		printf("REAL FFS primary: fs=%llu B group=%llu B\n",
		    (unsigned long long)p.ffs_size_bytes, (unsigned long long)p.ffs_group_bytes);
		close(fd); return 0;
	}
	fd = mkstemp(path);
	assert(fd >= 0 && ftruncate(fd, 128 * 1048576) == 0);
	unlink(path);
	for (version = 1; version <= 2; version++) {
		for (ss = 512; ss <= 4096; ss *= 8) {
			for (fsize = 1024; fsize <= 4096; fsize *= 2) {
				struct fs sb = {0};
				PmPartition p = {0};
				PmDisk d = {0};
				uint64_t group = (uint64_t)fsize * 4096;
				uint64_t old = (uint64_t)fsize * 8192;
				sb.fs_magic = version == 1 ? FS_UFS1_MAGIC : FS_UFS2_MAGIC;
				sb.fs_fsize = fsize; sb.fs_frag = 8; sb.fs_bsize = fsize * 8;
				sb.fs_fpg = 4096; sb.fs_size = sb.fs_ffs1_size = 8192;
				sb.fs_sblockloc = SBLOCK_UFS2;
				memset(buf, 0, sizeof buf); memcpy(buf, &sb, sizeof sb);
				assert(pwrite(fd, buf, sizeof buf, SBLOCK_UFS2) == sizeof buf);
				p.size = 128 * 1048576; p.sector_size = (uint32_t)ss;
				assert(pm_ffs_probe_fd(fd, &p) == 0);
				assert(p.ffs_size_bytes == old && p.ffs_group_bytes == group);
				assert(pm_ffs_grow_size(&p, old + group - 1) == old);
				assert(pm_ffs_grow_size(&p, old + group) == old + group);
				p.kind = PM_KIND_LABEL; snprintf(p.fs, sizeof p.fs, "ffs");
				p.size = old + (uint64_t)ss;
				assert(pm_partition_resize_snap(&d, &p, p.size / ss + 1, 1,
				    128 * 1048576 / (uint64_t)ss) == p.size / ss + 1);
				assert(pm_partition_resize_snap(&d, &p, p.size / ss - 1, 1,
				    128 * 1048576 / (uint64_t)ss) == p.size / ss - 1);
				sb.fs_fsize = 123; memcpy(buf, &sb, sizeof sb);
				assert(pwrite(fd, buf, sizeof buf, SBLOCK_UFS2) == sizeof buf);
				assert(pm_ffs_probe_fd(fd, &p) == -1);
				assert(p.ffs_size_bytes == 0 && p.ffs_group_bytes == 0);
			}
		}
	}
	close(fd); puts("FFS_GEOMETRY PASS (FFS1/2, sectors 512/4096, fragments 1/2/4 KiB)");
	return 0;
}
