/*
 * priv_helper.c - oddzielony, wyłącznie czytający pomocnik uprzywilejowany.
 *
 * Nie zawiera GTK i nie wykonuje żadnych operacji zapisu. Docelowo może być
 * zainstalowany przez administratora jako setgid operator:
 *
 *     chgrp operator bin/pm-priv-helper
 *     chmod 2755 bin/pm-priv-helper
 *
 * Grupa operator ma prawo tylko do odczytu urządzeń /dev/rsd*c, więc pomocnik
 * nie może zapisywać dysków. Instalacja nie jest wykonywana automatycznie.
 */
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pm_ffs.h"
#include "pm_identity.h"

#define OUT_SIZE		(256 * 1024)
#define TOOL_TIMEOUT_MS		10000
#define MAX_EBR_RANGES		64
#define MAX_PROBE_RANGES	256

/*
 * OpenBSD 8.0: libc abortuje program setgid/setuid, jeśli binarka nie
 * deklaruje w tym globalnym symbolu, jaki bit ma prawo ustawiać.
 * Pomocnik jest instalowany wyłącznie jako setgid operator.
 */
mode_t _permit_setugid = S_ISGID;

struct probe_range {
	uint64_t	start;
	uint64_t	size;
};

struct ext_cache {
	int		probed;
	const char     *fs;
	int		ready;
};

static uint16_t
le_u16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
le_u32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
le_u64(const unsigned char *p)
{
	return (uint64_t)le_u32(p) | ((uint64_t)le_u32(p + 4) << 32);
}

static int
is_pow2(uint32_t v)
{
	return v != 0 && (v & (v - 1)) == 0;
}

static int
is_mbr_extended(uint8_t t)
{
	return t == 0x05 || t == 0x0f || t == 0x85;
}

static int
valid_device(const char *dev)
{
	size_t i, len;

	if (dev == NULL)
		return 0;
	len = strlen(dev);
	if (len < 2 || len > 15 || !islower((unsigned char)dev[0]))
		return 0;
	for (i = 1; i < len; i++) {
		if (!islower((unsigned char)dev[i]) &&
		    !isdigit((unsigned char)dev[i]))
			return 0;
	}
	return 1;
}

static int
open_raw_device(const char *device, int *errp)
{
	char path[64];
	struct stat st;
	int fd;

	if (snprintf(path, sizeof path, "/dev/r%sc", device) >=
	    (int)sizeof path) {
		if (errp != NULL)
			*errp = ENAMETOOLONG;
		return -1;
	}
	if ((fd = open(path, O_RDONLY)) < 0) {
		if (errp != NULL)
			*errp = errno;
		return -1;
	}
	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
		close(fd);
		if (errp != NULL)
			*errp = EINVAL;
		return -1;
	}
	return fd;
}

static int
check_tool(const char *path)
{
	struct stat st;

	if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)
		return -1;
	if (lstat("/sbin", &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)
		return -1;
	return 0;
}

static int
run_tool(const char *path, const char *flag, const char *device, char *out,
    size_t outlen, int *exit_status)
{
	int pipefd[2], status, timed_out = 0;
	pid_t pid;
	size_t used = 0;
	char *argv[4];
	char *envp[] = {
		(char *)"PATH=/sbin:/usr/sbin:/bin:/usr/bin",
		(char *)"LC_ALL=C",
		NULL
	};

	*exit_status = -1;
	out[0] = '\0';
	if (check_tool(path) != 0) {
		snprintf(out, outlen, "niedozwolone narzędzie: %s", path);
		return -1;
	}
	if (pipe(pipefd) != 0)
		return -1;
	if ((pid = fork()) < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		int argc = 0;

		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		argv[argc++] = (char *)path;
		if (flag != NULL)
			argv[argc++] = (char *)flag;
		argv[argc++] = (char *)device;
		argv[argc] = NULL;
		execve(path, argv, envp);
		_exit(127);
	}
	close(pipefd[1]);
	for (;;) {
		struct pollfd pfd = { pipefd[0], POLLIN, 0 };
		int pr = poll(&pfd, 1, TOOL_TIMEOUT_MS);
		ssize_t n;

		if (pr <= 0) {
			timed_out = pr == 0;
			break;
		}
		n = read(pipefd[0], out + used, outlen - 1 - used);
		if (n <= 0)
			break;
		used += (size_t)n;
		if (used >= outlen - 1)
			break;
	}
	out[used] = '\0';
	close(pipefd[0]);
	if (timed_out) {
		kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
		return -1;
	}
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	*exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	return 0;
}

/*
 * Wypisuje tożsamość nośnika (K-02) liczoną z surowych sektorów.
 * Geometria pochodzi z tekstu disklabel (bez ioctl DIOCGDINFO pod pledge).
 */
static void
print_identity(int fd, uint32_t ss, uint64_t total)
{
	char id[PM_IDENTITY_LEN], err[128] = "";

	if (fd < 0 || ss == 0 || total > UINT64_MAX / ss)
		return;
	if (pm_identity_medium_fd(fd, total * ss, ss, id, sizeof id, err,
	    sizeof err) != 0)
		return;
	printf("identity=%s\nidentity_source=%s\n", id, PM_IDENTITY_SRC_RAW);
}

static int
probe_read_aligned(int fd, uint32_t ss, uint64_t start_bytes,
    uint64_t size_bytes, uint64_t rel_off, unsigned char *buf, size_t len)
{
	unsigned char tmp[8192];
	uint64_t abs_off, aligned_off, delta, aligned_len;
	uint32_t unit;

	if (len == 0 || rel_off > size_bytes || len > size_bytes - rel_off)
		return -1;
	unit = (ss >= 512 && ss <= 4096 && is_pow2(ss)) ? ss : 512U;
	if (start_bytes > (uint64_t)INT64_MAX - rel_off)
		return -1;
	abs_off = start_bytes + rel_off;
	aligned_off = abs_off - (abs_off % unit);
	delta = abs_off - aligned_off;
	if (delta > sizeof tmp || len > sizeof tmp - delta)
		return -1;
	aligned_len = ((delta + len + unit - 1) / unit) * unit;
	if (aligned_len > sizeof tmp ||
	    aligned_off > (uint64_t)INT64_MAX - aligned_len)
		return -1;
	if (pread(fd, tmp, (size_t)aligned_len, (off_t)aligned_off) !=
	    (ssize_t)aligned_len)
		return -1;
	memcpy(buf, tmp + delta, len);
	return 0;
}

static int
probe_ext_sb(const unsigned char *sb, const char **fs_out, int *ready_out)
{
	uint32_t compat, incompat, rocompat;

	if (le_u16(sb + 56) != 0xef53U)
		return 0;
	compat = le_u32(sb + 92);
	incompat = le_u32(sb + 96);
	rocompat = le_u32(sb + 100);
	if (fs_out != NULL) {
		if ((incompat & (0x40U | 0x80U | 0x200U | 0x400U)) != 0 ||
		    (rocompat & 0x400U) != 0)
			*fs_out = "ext4";
		else if ((compat & 0x4U) != 0)
			*fs_out = "ext3";
		else
			*fs_out = "ext2";
	}
	if (ready_out != NULL) {
		*ready_out = le_u32(sb + 24) == 2 &&
		    (incompat & (0x4U | 0x8U | 0x10U | 0x10000U)) == 0 &&
		    le_u32(sb + 0xe4) == 0 && (rocompat & 0x200U) == 0;
	}
	return 1;
}

static const char *
probe_boot_fs(const unsigned char *boot, uint64_t size_bytes)
{
	uint16_t bps;
	uint8_t spc;

	if (le_u16(boot + 510) != 0xAA55U)
		return NULL;
	if (memcmp(boot + 3, "EXFAT   ", 8) == 0 &&
	    boot[108] >= 9 && boot[108] <= 12 && le_u32(boot + 92) > 0)
		return "exFAT";
	bps = le_u16(boot + 11);
	spc = boot[13];
	if (bps < 512 || bps > 4096 || !is_pow2(bps) ||
	    spc == 0 || spc > 128 || !is_pow2(spc))
		return NULL;
	if (memcmp(boot + 3, "NTFS    ", 8) == 0) {
		uint64_t tsec = le_u64(boot + 40);

		if (tsec > 0 && tsec <= size_bytes / bps)
			return "NTFS";
	}
	if ((memcmp(boot + 54, "FAT", 3) == 0 ||
	    memcmp(boot + 82, "FAT", 3) == 0) && boot[16] >= 1) {
		uint32_t tsec = le_u16(boot + 19);
		uint32_t fatsz = le_u16(boot + 22);
		uint32_t rsvd = le_u16(boot + 14);
		uint32_t root = ((uint32_t)le_u16(boot + 17) * 32U +
		    bps - 1U) / bps;
		uint32_t meta;

		if (tsec == 0)
			tsec = le_u32(boot + 32);
		if (tsec == 0)
			return NULL;
		if (fatsz == 0)
			fatsz = le_u32(boot + 36);
		meta = rsvd + (uint32_t)boot[16] * fatsz + root;
		if (fatsz > 0 && tsec > meta) {
			uint32_t cl = (tsec - meta) / spc;

			return cl < 4085U ? "FAT12" :
			    cl < 65525U ? "FAT16" : "FAT32";
		}
		return "FAT";
	}
	return NULL;
}

static const char *
probe_part_fs(int fd, uint32_t ss, uint64_t start_bytes, uint64_t size_bytes,
    struct ext_cache *ec)
{
	static const uint64_t ffs_offs[] = { 8192ULL, 65536ULL };
	unsigned char boot[512], meta[1024], sig[16];
	const char *fs;
	size_t i, meta_len;
	int boot_ok, meta_ok;

	boot_ok = probe_read_aligned(fd, ss, start_bytes, size_bytes, 0,
	    boot, sizeof boot) == 0;
	if (boot_ok && (fs = probe_boot_fs(boot, size_bytes)) != NULL)
		return fs;

	for (i = 0; i < sizeof ffs_offs / sizeof ffs_offs[0]; i++) {
		if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
		    ffs_offs[i] + 1372ULL, sig, 4) == 0) {
			uint32_t m = le_u32(sig);

			if (m == 0x00011954U || m == 0x19540119U)
				return "ffs";
		}
	}

	if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    16ULL * 2048ULL + 1ULL, sig, 5) == 0 &&
	    memcmp(sig, "CD001", 5) == 0)
		return "cd9660";

	meta_len = size_bytes >= 2048ULL ? sizeof meta : 512U;
	meta_ok = probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    1024ULL, meta, meta_len) == 0;
	if (meta_ok && meta_len == sizeof meta && ec != NULL) {
		ec->probed = 1;
		probe_ext_sb(meta, &ec->fs, &ec->ready);
	}
	if (meta_ok && probe_ext_sb(meta, &fs, NULL))
		return fs;

	if (boot_ok) {
		if (memcmp(boot, "XFSB", 4) == 0) {
			uint32_t bs = ((uint32_t)boot[4] << 24) |
			    ((uint32_t)boot[5] << 16) |
			    ((uint32_t)boot[6] << 8) | boot[7];

			if (bs >= 512 && bs <= 65536 && is_pow2(bs))
				return "xfs";
		} else if (memcmp(boot + 32, "NXSB", 4) == 0) {
			uint32_t bs = le_u32(boot + 36);

			if (bs >= 4096 && bs <= 65536 && is_pow2(bs))
				return "apfs";
		}
	}

	if (meta_ok) {
		if (meta[0] == 'H' && meta[1] == '+' &&
		    meta[2] == 0 && meta[3] == 4)
			return "hfsplus";
		if (memcmp(meta, "BD", 2) == 0 && meta[36] <= 27)
			return "hfs";
		if (le_u32(meta) == 0xf2f52010U && le_u32(meta + 16) == 12)
			return "f2fs";
		if (le_u32(meta) == 2 && le_u16(meta + 6) == 0x3434U)
			return "nilfs2";
		if (le_u32(meta) == 1 && le_u32(meta + 4) != 0 &&
		    probe_read_aligned(fd, ss, start_bytes, size_bytes,
		    4086ULL, sig, 10) == 0 &&
		    memcmp(sig, "SWAPSPACE2", 10) == 0)
			return "linux-swap";
	}

	if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    32769ULL + (ss == 4096 ? 4096ULL : 2048ULL), sig, 5) == 0 &&
	    (memcmp(sig, "NSR02", 5) == 0 || memcmp(sig, "NSR03", 5) == 0))
		return "udf";

	if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    0x10040ULL, sig, 8) == 0 && memcmp(sig, "_BHRfS_M", 8) == 0)
		return "btrfs";

	return "none";
}

static void
add_probe_range(struct probe_range *ranges, size_t *count, size_t max,
    uint64_t start, uint64_t size, uint64_t total)
{
	size_t i;

	if (size == 0 || start > total || size > total - start ||
	    *count >= max)
		return;
	for (i = 0; i < *count; i++) {
		if (ranges[i].start == start && ranges[i].size == size)
			return;
	}
	ranges[*count].start = start;
	ranges[*count].size = size;
	(*count)++;
}

static const char *
next_line(const char *p, char *buf, size_t bufsz)
{
	const char *nl;
	size_t len;

	if (p == NULL || *p == '\0')
		return NULL;
	nl = strchr(p, '\n');
	len = nl != NULL ? (size_t)(nl - p) : strlen(p);
	if (len >= bufsz)
		len = bufsz - 1;
	memcpy(buf, p, len);
	buf[len] = '\0';
	return nl != NULL ? nl + 1 : p + strlen(p);
}

static size_t
collect_probe_ranges(const char *label, const char *fdisk_out,
    const struct probe_range *ebr, size_t ebr_count, uint64_t total,
    struct probe_range *ranges, size_t max)
{
	char line[512];
	const char *p;
	size_t count = 0, i;

	for (p = label; (p = next_line(p, line, sizeof line)) != NULL; ) {
		char letter, type[32];
		unsigned long long size, start;

		if (sscanf(line, " %c: %llu %llu %31s", &letter, &size,
		    &start, type) == 4 &&
		    letter >= 'a' && letter <= 'p' && letter != 'c')
			add_probe_range(ranges, &count, max, start, size,
			    total);
	}
	for (p = fdisk_out; (p = next_line(p, line, sizeof line)) != NULL; ) {
		const char *br = strchr(line, '[');
		unsigned long long start, size;

		if (br != NULL && strstr(line, ": Free") == NULL &&
		    sscanf(br, "[ %llu: %llu ]", &start, &size) == 2)
			add_probe_range(ranges, &count, max, start, size,
			    total);
	}
	for (i = 0; i < ebr_count; i++)
		add_probe_range(ranges, &count, max, ebr[i].start,
		    ebr[i].size, total);
	return count;
}

static void
scan_ebr_chain(int fd, int slot, uint64_t ext_start, uint64_t ext_end,
    int *log_idx, struct probe_range *ebr_ranges, size_t *ebr_count,
    size_t max_ebr)
{
	unsigned char ebr[512];
	uint64_t ebr_lba = ext_start;
	int step;

	for (step = 0; step < 60; step++) {
		const unsigned char *e0 = ebr + 446, *e1 = ebr + 446 + 16;
		uint32_t rs, cnt, nrel;
		uint64_t as, nlba;

		if (pread(fd, ebr, sizeof ebr, (off_t)(ebr_lba * 512ULL)) !=
		    (ssize_t)sizeof ebr || le_u16(ebr + 510) != 0xAA55U)
			break;
		if (e0[4] != 0 && !is_mbr_extended(e0[4])) {
			rs = le_u32(e0 + 8);
			cnt = le_u32(e0 + 12);
			as = ebr_lba + rs;
			if (rs > 0 && cnt > 0 && as + cnt <= ext_end) {
				printf("%d %d %u %llu %llu\n", slot,
				    (*log_idx)++, (unsigned int)e0[4],
				    (unsigned long long)as,
				    (unsigned long long)cnt);
				if (*ebr_count < max_ebr) {
					ebr_ranges[*ebr_count].start = as;
					ebr_ranges[*ebr_count].size = cnt;
					(*ebr_count)++;
				}
			}
		}
		if (!is_mbr_extended(e1[4]))
			break;
		nrel = le_u32(e1 + 8);
		nlba = ext_start + nrel;
		if (nrel == 0 || nlba <= ebr_lba || nlba >= ext_end)
			break;
		ebr_lba = nlba;
	}
}

static size_t
print_ebr(int fd, uint32_t ss, uint64_t total, struct probe_range *ebr_ranges,
    size_t max_ebr)
{
	unsigned char mbr[512];
	size_t ebr_count = 0;
	int slot, log_idx = 4;

	printf("@@EBR@@\n");
	if (fd < 0 || ss != 512 ||
	    pread(fd, mbr, sizeof mbr, 0) != (ssize_t)sizeof mbr ||
	    le_u16(mbr + 510) != 0xAA55U)
		return 0;

	for (slot = 0; slot < 4; slot++) {
		const unsigned char *me = mbr + 446 + slot * 16;
		uint64_t ext_start = le_u32(me + 8);
		uint64_t ext_size = le_u32(me + 12);

		if (!is_mbr_extended(me[4]) || ext_size == 0 ||
		    ext_start + ext_size > total)
			continue;
		scan_ebr_chain(fd, slot, ext_start, ext_start + ext_size,
		    &log_idx, ebr_ranges, &ebr_count, max_ebr);
	}
	return ebr_count;
}

static void
print_fs_probes(int fd, uint32_t ss, uint64_t total,
    const struct probe_range *ranges, size_t count, struct ext_cache *cache)
{
	size_t i;

	printf("@@FS@@\n");
	if (fd < 0 || ss == 0 || total > (uint64_t)INT64_MAX / ss)
		return;
	for (i = 0; i < count; i++) {
		uint64_t start = ranges[i].start * ss;
		uint64_t size = ranges[i].size * ss;
		const char *fs = probe_part_fs(fd, ss, start, size, &cache[i]);

		if (strcmp(fs, "ffs") == 0) {
			PmPartition p = {0};
			int v;

			p.start = start;
			p.size = size;
			p.sector_size = ss;
			v = pm_ffs_version_fd(fd, &p);
			printf("%llu %llu %s %llu %llu\n",
			    (unsigned long long)start,
			    (unsigned long long)size,
			    v == 1 ? "ffs1" : v == 2 ? "ffs2" : "ffs",
			    (unsigned long long)p.ffs_size_bytes,
			    (unsigned long long)p.ffs_group_bytes);
		} else {
			printf("%llu %llu %s\n", (unsigned long long)start,
			    (unsigned long long)size, fs);
		}
	}
}

static void
print_ext_probes(int fd, uint32_t ss, uint64_t total,
    const struct probe_range *ranges, size_t count,
    const struct ext_cache *cache)
{
	unsigned char sb[1024];
	size_t i;

	printf("@@EXT@@\n");
	if (fd < 0 || ss == 0 || total > (uint64_t)INT64_MAX / ss)
		return;
	for (i = 0; i < count; i++) {
		uint64_t start = ranges[i].start * ss;
		uint64_t size = ranges[i].size * ss;
		const char *fs = NULL;
		int ready = 0;

		if (ranges[i].size < (2048U + ss - 1) / ss)
			continue;
		if (cache[i].probed) {
			if (cache[i].fs == NULL)
				continue;
			fs = cache[i].fs;
			ready = cache[i].ready;
		} else if (probe_read_aligned(fd, ss, start, size, 1024ULL,
		    sb, sizeof sb) != 0 || !probe_ext_sb(sb, &fs, &ready)) {
			continue;
		}
		printf("%llu %llu %s %d\n", (unsigned long long)start,
		    (unsigned long long)size, fs, ready);
	}
}

static int
do_read(const char *device)
{
	struct probe_range ebr_ranges[MAX_EBR_RANGES];
	struct probe_range all_ranges[MAX_PROBE_RANGES];
	struct ext_cache ext_cache[MAX_PROBE_RANGES];
	char *dl, *fd_out;
	uint32_t ss = 0;
	uint64_t total = 0;
	size_t ebr_count, range_count = 0;
	int dl_status = -1, fd_status = -1, fd = -1, rc = 0;

	if (!valid_device(device)) {
		fprintf(stderr, "Nieprawidłowa nazwa urządzenia\n");
		return 2;
	}
	dl = malloc(OUT_SIZE);
	fd_out = malloc(OUT_SIZE);
	if (dl == NULL || fd_out == NULL) {
		free(dl);
		free(fd_out);
		fprintf(stderr, "Brak pamięci\n");
		return 1;
	}
	if (run_tool("/sbin/disklabel", "-n", device, dl, OUT_SIZE,
	    &dl_status) != 0)
		dl_status = -1;
	if (run_tool("/sbin/fdisk", NULL, device, fd_out, OUT_SIZE,
	    &fd_status) != 0)
		fd_status = -1;

	if (pm_identity_label_geometry(dl, &ss, &total) == 0 && ss != 0)
		fd = open_raw_device(device, NULL);

	printf("PM_PRIV_HELPER 1\ndevice=%s\nread_only=1\n"
	    "disklabel_status=%d\nfdisk_status=%d\n",
	    device, dl_status, fd_status);
	print_identity(fd, ss, total);
	printf("@@DISKLABEL@@\n%s\n@@FDISK@@\n%s\n", dl, fd_out);

	ebr_count = print_ebr(fd, ss, total, ebr_ranges, MAX_EBR_RANGES);
	if (ss != 0)
		range_count = collect_probe_ranges(dl, fd_out, ebr_ranges,
		    ebr_count, total, all_ranges, MAX_PROBE_RANGES);
	memset(ext_cache, 0, range_count * sizeof ext_cache[0]);
	print_fs_probes(fd, ss, total, all_ranges, range_count, ext_cache);
	print_ext_probes(fd, ss, total, all_ranges, range_count, ext_cache);
	printf("@@END@@\n");

	if (fd >= 0)
		close(fd);
	if (dl_status != 0 && fd_status != 0)
		rc = 3;
	free(dl);
	free(fd_out);
	return rc;
}

static int
do_check(const char *device)
{
	int fd, err = 0;

	if (!valid_device(device)) {
		fprintf(stderr, "Nieprawidłowa nazwa urządzenia\n");
		return 2;
	}
	if ((fd = open_raw_device(device, &err)) < 0) {
		printf("PM_PRIV_HELPER 1\ndevice=%s\nread_only=1\n"
		    "device_read=no\nerrno=%d\n", device, err);
		return 3;
	}
	close(fd);
	printf("PM_PRIV_HELPER 1\ndevice=%s\nread_only=1\n"
	    "device_read=yes\neuid=%ld egid=%ld\n", device,
	    (long)geteuid(), (long)getegid());
	return 0;
}

static void
usage(FILE *out)
{
	fprintf(out,
	    "pm-priv-helper - pomocnik tylko do odczytu\n"
	    "Użycie:\n"
	    "  pm-priv-helper --read <dysk>\n"
	    "  pm-priv-helper --check <dysk>\n"
	    "  pm-priv-helper --capabilities\n"
	    "  pm-priv-helper --version\n"
	    "  pm-priv-helper --help\n"
	    "\n"
	    "Pomocnik nie wykonuje operacji zapisu. Może być zainstalowany\n"
	    "jako setgid operator, aby odczytywać /dev/rsd*c (0640).\n");
}

int
main(int argc, char **argv)
{
#ifdef __OpenBSD__
	/*
	 * Ograniczamy system plików do /dev i dwóch narzędzi odczytowych.
	 * Potem pledge bez wpath/cpath: brak jakiejkolwiek możliwości zapisu.
	 */
	unveil("/dev", "r");
	unveil("/sbin", "r");
	/* fdisk czyta domyślny bootcode /usr/mdec/mbr nawet w trybie odczytu. */
	unveil("/usr/mdec", "r");
	unveil("/sbin/disklabel", "rx");
	unveil("/sbin/fdisk", "rx");
	unveil("/etc/disktab", "r");
	unveil(NULL, NULL);
	/*
	 * disklabel (READ) deklaruje pledge("stdio rpath wpath disklabel"),
	 * mimo otwarcia urządzenia O_RDONLY; fdisk deklaruje
	 * "stdio disklabel proc exec rpath". Suma tych potrzeb to
	 * stdio rpath wpath disklabel proc exec.
	 * Brak cpath. Wszystkie ścieżki writable są odcięte przez unveil
	 * (tylko /dev, /sbin, /usr/mdec, /etc/disktab w trybie r), więc
	 * wpath nie pozwala zapisać urządzenia ani plików systemowych.
	 * disklabel -n dodatkowo wyklucza trwałe zmiany etykiety.
	 */
	if (pledge("stdio rpath proc exec disklabel",
	    "stdio rpath wpath disklabel proc exec") == -1) {
		fprintf(stderr, "pledge: %s\n", strerror(errno));
		return 1;
	}
#endif
	if (argc == 2 && strcmp(argv[1], "--help") == 0) {
		usage(stdout);
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "--version") == 0) {
		printf("pm-priv-helper 0.5\n");
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "--capabilities") == 0) {
		printf("PM_PRIV_HELPER 1\nread_only=1\nwrite=0\nversion=0.5\n"
		    "uid=%ld euid=%ld gid=%ld egid=%ld\nsetgid_active=%d\n",
		    (long)getuid(), (long)geteuid(),
		    (long)getgid(), (long)getegid(),
		    getegid() != getgid());
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "--read") == 0)
		return do_read(argv[2]);
	if (argc == 3 && strcmp(argv[1], "--check") == 0)
		return do_check(argv[2]);
	usage(stderr);
	return 2;
}
