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

#include "pm_identity.h"
#include "pm_ffs.h"

#define OUT_SIZE (256 * 1024)
#define TOOL_TIMEOUT_MS 10000

/*
 * OpenBSD 8.0: libc abortuje program setgid/setuid, jeśli binarka nie
 * deklaruje w tym globalnym symbolu, jaki bit ma prawo ustawiać.
 * Pomocnik jest instalowany wyłącznie jako setgid operator.
 */
mode_t _permit_setugid = S_ISGID;

static int
valid_device(const char *dev)
{
	size_t i, len;

	if (dev == NULL)
		return 0;
	len = strlen(dev);
	if (len < 2 || len > 15)
		return 0;
	if (!islower((unsigned char)dev[0]))
		return 0;
	for (i = 1; i < len; i++) {
		if (!islower((unsigned char)dev[i]) &&
		    !isdigit((unsigned char)dev[i]))
			return 0;
	}
	return 1;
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
	int pipefd[2];
	pid_t pid;
	size_t used = 0;
	int status, timed_out = 0;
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
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		argv[0] = (char *)path;
		if (flag != NULL) {
			argv[1] = (char *)flag;
			argv[2] = (char *)device;
			argv[3] = NULL;
		} else {
			argv[1] = (char *)device;
			argv[2] = NULL;
		}
		execve(path, argv, envp);
		_exit(127);
	}
	close(pipefd[1]);
	for (;;) {
		struct pollfd pfd;
		int pr;
		ssize_t n;

		pfd.fd = pipefd[0];
		pfd.events = POLLIN;
		pr = poll(&pfd, 1, TOOL_TIMEOUT_MS);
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
 * Wypisuje tozsamosc nosnika (K-02) liczoną z surowych sektorow.
 * Pomocnik ma tylko odczyt; hash nie ujawnia zawartosci, jedynie
 * wiaze plan z konkretnym nosnikiem. Stary pomocnik nie zna tego
 * pola, klient przechodzi wtedy na tozsamosc modelowa.
 */

static void
print_identity(const char *device, const char *label_text)
{
	char path[64];
	char id[PM_IDENTITY_LEN];
	char err[128] = "";
	struct stat st;
	uint32_t ss = 0;
	uint64_t total = 0;
	int fd;

	/*
	 * Geometria pochodzi z tekstu disklabel, ktory pomocnik juz posiada.
	 * Nie uzywamy taska ioctl: backend dziala pod pledge i DIOCGDINFO
	 * nie jest dozwolonym ioctl (SIGABRT). Sama tozsamosc jest liczona
	 * z surowych sektorow otwartego deskryptora.
	 */
	if (pm_identity_label_geometry(label_text, &ss, &total) != 0)
		return;
	if (total > UINT64_MAX / ss)
		return;
	snprintf(path, sizeof path, "/dev/r%sc", device);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
		close(fd);
		return;
	}
	if (pm_identity_medium_fd(fd, total * ss, ss, id, sizeof id, err,
	    sizeof err) != 0) {
		close(fd);
		return;
	}
	close(fd);
	printf("identity=%s\n", id);
	printf("identity_source=%s\n", PM_IDENTITY_SRC_RAW);
}


static uint16_t
le_u16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
ext_u32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
le_u64(const unsigned char *p)
{
	return (uint64_t)ext_u32(p) | ((uint64_t)ext_u32(p + 4) << 32);
}

static int
probe_read_aligned(int fd, uint32_t ss, uint64_t start_bytes,
    uint64_t size_bytes, uint64_t rel_off, unsigned char *buf, size_t len)
{
	unsigned char tmp[8192];
	uint64_t abs_off, aligned_off, delta, end_off, aligned_len;
	uint32_t unit;
	ssize_t n;

	if (len == 0 || rel_off > size_bytes || len > size_bytes - rel_off)
		return -1;
	unit = (ss >= 512 && ss <= 4096 && (ss & (ss - 1)) == 0) ? ss : 512U;
	if (start_bytes > (uint64_t)INT64_MAX - rel_off)
		return -1;
	abs_off = start_bytes + rel_off;
	aligned_off = abs_off - (abs_off % unit);
	delta = abs_off - aligned_off;
	if (delta > (uint64_t)sizeof tmp || len > (uint64_t)sizeof tmp - delta)
		return -1;
	end_off = delta + len;
	aligned_len = ((end_off + unit - 1) / unit) * unit;
	if (aligned_len > (uint64_t)sizeof tmp)
		return -1;
	if (aligned_off > (uint64_t)INT64_MAX - aligned_len)
		return -1;
	n = pread(fd, tmp, (size_t)aligned_len, (off_t)aligned_off);
	if (n != (ssize_t)aligned_len)
		return -1;
	memcpy(buf, tmp + delta, len);
	return 0;
}

static const char *
probe_part_fs(int fd, uint32_t ss, uint64_t start_bytes, uint64_t size_bytes)
{
	unsigned char sb[512], boot[512], meta_sb[512];
	unsigned char iso[8];
	int boot_ok = 0, meta_ok;

	if (probe_read_aligned(fd, ss, start_bytes, size_bytes, 0,
	    sb, sizeof sb) == 0) {
		memcpy(boot, sb, sizeof boot);
		boot_ok = 1;
		if (memcmp(sb + 3, "EXFAT   ", 8) == 0 &&
		    le_u16(sb + 510) == 0xaa55 && sb[108] >= 9 &&
		    sb[108] <= 12 && ext_u32(sb + 92) > 0)
			return "exFAT";
		if (le_u16(sb + 510) == 0xAA55U &&
		    memcmp(sb + 3, "NTFS    ", 8) == 0) {
			uint16_t bps = le_u16(sb + 11);
			uint8_t spc = sb[13];
			uint64_t tsec = le_u64(sb + 40);

			if (bps >= 512 && bps <= 4096 && (bps & (bps - 1)) == 0 &&
			    spc != 0 && spc <= 128 && (spc & (spc - 1)) == 0 &&
			    tsec > 0 && tsec <= size_bytes / bps)
				return "NTFS";
		}
		if (le_u16(sb + 510) == 0xAA55U &&
		    (memcmp(sb + 54, "FAT", 3) == 0 ||
		    memcmp(sb + 82, "FAT", 3) == 0)) {
			uint16_t bps = le_u16(sb + 11);
			uint8_t spc = sb[13];
			uint32_t tsec = le_u16(sb + 19);

			if (tsec == 0)
				tsec = ext_u32(sb + 32);
			if (bps >= 512 && bps <= 4096 && (bps & (bps - 1)) == 0 &&
			    spc != 0 && spc <= 128 && (spc & (spc - 1)) == 0 &&
			    sb[16] >= 1 && tsec > 0) {
				uint32_t fatsz = le_u16(sb + 22);
				uint32_t rsvd = le_u16(sb + 14);
				uint32_t root = ((uint32_t)le_u16(sb + 17) * 32U + bps - 1U) / bps;
				uint32_t meta;

				if (fatsz == 0)
					fatsz = ext_u32(sb + 36);
				meta = rsvd + (uint32_t)sb[16] * fatsz + root;
				if (fatsz > 0 && tsec > meta) {
					uint32_t cl = (tsec - meta) / spc;
					if (cl < 4085U)
						return "FAT12";
					if (cl < 65525U)
						return "FAT16";
					return "FAT32";
				}
				return "FAT";
			}
		}
	}
	if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    8192ULL + 1372ULL, sb, 4) == 0) {
		uint32_t m = ext_u32(sb);

		if (m == 0x00011954U || m == 0x19540119U)
			return "ffs";
	}
	if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    65536ULL + 1372ULL, sb, 4) == 0) {
		uint32_t m = ext_u32(sb);

		if (m == 0x00011954U || m == 0x19540119U)
			return "ffs";
	}
	if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    16ULL * 2048ULL + 1ULL, iso, 5) == 0 &&
	    memcmp(iso, "CD001", 5) == 0)
		return "cd9660";
	meta_ok = probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    1024ULL, sb, sizeof sb) == 0;
	if (meta_ok) memcpy(meta_sb, sb, sizeof meta_sb);
	if (meta_ok && le_u16(sb + 56) == 0xef53U) {
		uint32_t compat = ext_u32(sb + 92);
		uint32_t incompat = ext_u32(sb + 96);
		uint32_t rocompat = ext_u32(sb + 100);

		if ((incompat & (0x40U | 0x80U | 0x200U | 0x400U)) != 0 ||
		    (rocompat & 0x400U) != 0)
			return "ext4";
		if ((compat & 0x4U) != 0)
			return "ext3";
		return "ext2";
	}
	if (boot_ok) memcpy(sb, boot, sizeof sb);
	if (boot_ok || probe_read_aligned(fd, ss, start_bytes, size_bytes, 0,
	    sb, sizeof sb) == 0) {
		if (memcmp(sb, "XFSB", 4) == 0) {
			uint32_t bs = ((uint32_t)sb[4] << 24) |
			    ((uint32_t)sb[5] << 16) |
			    ((uint32_t)sb[6] << 8) | sb[7];

			if (bs >= 512 && bs <= 65536 && (bs & (bs - 1)) == 0)
				return "xfs";
		} else if (memcmp(sb + 32, "NXSB", 4) == 0) {
			uint32_t bs = ext_u32(sb + 36);

			if (bs >= 4096 && bs <= 65536 && (bs & (bs - 1)) == 0)
				return "apfs";
		}
	}
	if (meta_ok) memcpy(sb, meta_sb, sizeof sb);
	if ((meta_ok || probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    1024ULL, sb, 4) == 0) &&
	    sb[0] == 'H' && sb[1] == '+' && sb[2] == 0 && sb[3] == 4)
		return "hfsplus";
	if (meta_ok || probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    1024, sb, sizeof sb) == 0) {
		if (!memcmp(sb, "BD", 2) && sb[36] <= 27)
			return "hfs";
		if (ext_u32(sb) == 0xf2f52010 && ext_u32(sb + 16) == 12)
			return "f2fs";
		if (ext_u32(sb) == 2 && le_u16(sb + 6) == 0x3434)
			return "nilfs2";
		if (ext_u32(sb) == 1 && ext_u32(sb + 4) &&
		    !probe_read_aligned(fd, ss, start_bytes, size_bytes, 4086, sb, 10) &&
		    !memcmp(sb, "SWAPSPACE2", 10))
			return "linux-swap";
	}
	if (!probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    32769 + (ss == 4096 ? 4096 : 2048), sb, 5) &&
	    (!memcmp(sb, "NSR02", 5) || !memcmp(sb, "NSR03", 5)))
		return "udf";
	if (probe_read_aligned(fd, ss, start_bytes, size_bytes,
	    0x10040ULL, sb, 8) == 0 &&
	    memcmp(sb, "_BHRfS_M", 8) == 0)
		return "btrfs";
	return "none";
}

struct probe_range {
	uint64_t start;
	uint64_t size;
};

static void
add_probe_range(struct probe_range *ranges, size_t *count, size_t max,
    uint64_t start, uint64_t size, uint64_t total)
{
	size_t i;

	if (size == 0 || start > total || size > total - start || *count >= max)
		return;
	for (i = 0; i < *count; i++) {
		if (ranges[i].start == start && ranges[i].size == size)
			return;
	}
	ranges[*count].start = start;
	ranges[*count].size = size;
	(*count)++;
}

static size_t
collect_probe_ranges(const char *label, const char *fdisk_out,
    const struct probe_range *ebr, size_t ebr_count, uint64_t total,
    struct probe_range *ranges, size_t max)
{
	char *copy, *line, *next;
	size_t count = 0, i;

	if (label != NULL && (copy = strdup(label)) != NULL) {
		next = copy;
		while ((line = strsep(&next, "\n")) != NULL) {
			char letter, type[32];
			unsigned long long size, start;

			if (sscanf(line, " %c: %llu %llu %31s", &letter, &size, &start,
			    type) != 4 || letter < 'a' || letter > 'p' || letter == 'c')
				continue;
			add_probe_range(ranges, &count, max, start, size, total);
		}
		free(copy);
	}
	if (fdisk_out != NULL && (copy = strdup(fdisk_out)) != NULL) {
		next = copy;
		while ((line = strsep(&next, "\n")) != NULL) {
			const char *br = strchr(line, '[');
			unsigned long long start, size;

			if (br == NULL || strstr(line, ": Free") != NULL)
				continue;
			if (sscanf(br, "[ %llu: %llu ]", &start, &size) == 2)
				add_probe_range(ranges, &count, max, start, size, total);
		}
		free(copy);
	}
	for (i = 0; i < ebr_count; i++)
		add_probe_range(ranges, &count, max, ebr[i].start, ebr[i].size, total);
	return count;
}

static void
print_fs_probes(const char *device, const char *label,
    const struct probe_range *ranges, size_t count)
{
	char path[64];
	uint32_t ss = 0;
	uint64_t total = 0;
	int fd;
	struct stat st;
	size_t i;

	printf("@@FS@@\n");
	if (pm_identity_label_geometry(label, &ss, &total) != 0 || ss == 0 ||
	    total > INT64_MAX / ss)
		return;
	snprintf(path, sizeof path, "/dev/r%sc", device);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
		close(fd);
		return;
	}
	for (i = 0; i < count; i++) {
		uint64_t start = ranges[i].start, size = ranges[i].size;
		const char *fs = probe_part_fs(fd, ss, start * ss, size * ss);

		if (strcmp(fs, "ffs") == 0) {
			PmPartition p = {0};
			p.start = start * ss; p.size = size * ss;
			p.sector_size = ss;
			int v = pm_ffs_version_fd(fd, &p);
			printf("%llu %llu %s %llu %llu\n",
			    (unsigned long long)(start * ss),
			    (unsigned long long)(size * ss),
			    v == 1 ? "ffs1" : v == 2 ? "ffs2" : "ffs",
			    (unsigned long long)p.ffs_size_bytes,
			    (unsigned long long)p.ffs_group_bytes);
		} else {
			printf("%llu %llu %s\n",
			    (unsigned long long)(start * ss),
			    (unsigned long long)(size * ss), fs);
		}
	}
	close(fd);
}

static void
print_ext_probes(const char *device, const char *label,
    const struct probe_range *ranges, size_t count)
{
	char path[64];
	unsigned char sb[1024];
	uint32_t ss = 0;
	uint64_t total = 0;
	int fd;
	struct stat st;
	size_t i;

	printf("@@EXT@@\n");
	if (pm_identity_label_geometry(label, &ss, &total) != 0 || ss == 0 ||
	    total > INT64_MAX / ss) return;
	snprintf(path, sizeof path, "/dev/r%sc", device);
	fd = open(path, O_RDONLY);
	if (fd < 0) return;
	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) { close(fd); return; }
	for (i = 0; i < count; i++) {
		uint64_t start = ranges[i].start, size = ranges[i].size;
		uint32_t compat, incompat, rocompat;
		const char *fs;
		int ready;

		if (size < (2048U + ss - 1) / ss)
			continue;
		if (probe_read_aligned(fd, ss, start * ss, size * ss, 1024ULL,
		    sb, sizeof sb) != 0 ||
		    sb[56] != 0x53 || sb[57] != 0xef)
			continue;
		compat = ext_u32(sb + 92); incompat = ext_u32(sb + 96); rocompat = ext_u32(sb + 100);
		fs = ((incompat & (0x40 | 0x80 | 0x200 | 0x400)) || (rocompat & 0x400)) ?
		    "ext4" : (compat & 4) ? "ext3" : "ext2";
		ready = ext_u32(sb + 24) == 2 && (incompat & (0x4 | 0x8 | 0x10 | 0x10000)) == 0 &&
		    ext_u32(sb + 0xe4) == 0 && (rocompat & 0x200) == 0;
		printf("%llu %llu %s %d\n", (unsigned long long)(start * ss),
		    (unsigned long long)(size * ss), fs, ready);
	}
	close(fd);
}

static int
do_read(const char *device)
{
	char *dl, *fd_out;
	int dl_status = -1, fd_status = -1;
	int rc = 0;

	if (!valid_device(device)) {
		fprintf(stderr, "Nieprawidłowa nazwa urządzenia\n");
		return 2;
	}
	dl = calloc(1, OUT_SIZE);
	fd_out = calloc(1, OUT_SIZE);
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

	printf("PM_PRIV_HELPER 1\n");
	printf("device=%s\n", device);
	printf("read_only=1\n");
	printf("disklabel_status=%d\n", dl_status);
	printf("fdisk_status=%d\n", fd_status);
	print_identity(device, dl);
	printf("@@DISKLABEL@@\n%s\n", dl);
	printf("@@FDISK@@\n%s\n", fd_out);
	struct probe_range ebr_ranges[64], all_ranges[256];
	size_t ebr_count = 0, range_count = 0;
	uint32_t pss = 0;
	uint64_t ptotal = 0;
	{
		char epath[64];
		unsigned char mbr[512], ebr[512];
		uint32_t ss = 0;
		uint64_t total = 0;
		int efd;
		struct stat est;

		printf("@@EBR@@\n");
		if (pm_identity_label_geometry(dl, &ss, &total) == 0 && ss == 512 &&
		    snprintf(epath, sizeof epath, "/dev/r%sc", device) < (int)sizeof epath &&
		    (efd = open(epath, O_RDONLY)) >= 0) {
			if (fstat(efd, &est) == 0 && S_ISCHR(est.st_mode) &&
			    pread(efd, mbr, sizeof mbr, 0) == (ssize_t)sizeof mbr &&
			    le_u16(mbr + 510) == 0xAA55U) {
				int slot, log_idx = 4;
				for (slot = 0; slot < 4; slot++) {
					const unsigned char *me = mbr + 446 + slot * 16;
					uint64_t ext_start, ext_size, ext_end, ebr_lba;
					int step;
					if (me[4] != 0x05 && me[4] != 0x0f && me[4] != 0x85)
						continue;
					ext_start = ext_u32(me + 8);
					ext_size = ext_u32(me + 12);
					ext_end = ext_start + ext_size;
					if (ext_size == 0 || ext_end > total)
						continue;
					ebr_lba = ext_start;
					for (step = 0; step < 60; step++) {
						const unsigned char *e0, *e1;
						uint32_t rs, cnt, nrel;
						uint64_t as, nlba;
						if (pread(efd, ebr, sizeof ebr, (off_t)(ebr_lba * 512ULL)) != (ssize_t)sizeof ebr ||
						    le_u16(ebr + 510) != 0xAA55U)
							break;
						e0 = ebr + 446;
						e1 = ebr + 446 + 16;
						if (e0[4] != 0 && e0[4] != 0x05 && e0[4] != 0x0f && e0[4] != 0x85) {
							rs = ext_u32(e0 + 8);
							cnt = ext_u32(e0 + 12);
							as = ebr_lba + rs;
							if (rs > 0 && cnt > 0 && as + cnt <= ext_end) {
								printf("%d %d %u %llu %llu\n", slot, log_idx++,
								    (unsigned int)e0[4],
								    (unsigned long long)as,
								    (unsigned long long)cnt);
								if (ebr_count < 64) {
									ebr_ranges[ebr_count].start = as;
									ebr_ranges[ebr_count].size = cnt;
									ebr_count++;
								}
							}
						}
						if (e1[4] != 0x05 && e1[4] != 0x0f && e1[4] != 0x85)
							break;
						nrel = ext_u32(e1 + 8);
						nlba = ext_start + nrel;
						if (nrel == 0 || nlba <= ebr_lba || nlba >= ext_end)
							break;
						ebr_lba = nlba;
					}
				}
			}
			close(efd);
		}
	}
	if (pm_identity_label_geometry(dl, &pss, &ptotal) == 0 && pss != 0)
		range_count = collect_probe_ranges(dl, fd_out, ebr_ranges, ebr_count,
		    ptotal, all_ranges, sizeof all_ranges / sizeof all_ranges[0]);
	print_fs_probes(device, dl, all_ranges, range_count);
	print_ext_probes(device, dl, all_ranges, range_count);
	printf("@@END@@\n");
	if (dl_status != 0 && fd_status != 0)
		rc = 3;
	free(dl);
	free(fd_out);
	return rc;
}

static int
do_check(const char *device)
{
	char path[64];
	int fd;
	struct stat st;

	if (!valid_device(device)) {
		fprintf(stderr, "Nieprawidłowa nazwa urządzenia\n");
		return 2;
	}
	snprintf(path, sizeof path, "/dev/r%sc", device);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		printf("PM_PRIV_HELPER 1\ndevice=%s\nread_only=1\n"
		    "device_read=no\nerrno=%d\n", device, errno);
		return 3;
	}
	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
		close(fd);
		printf("PM_PRIV_HELPER 1\ndevice=%s\nread_only=1\n"
		    "device_read=no\nerrno=%d\n", device, EINVAL);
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
		printf("PM_PRIV_HELPER 1\n");
		printf("read_only=1\nwrite=0\nversion=0.5\n");
		printf("uid=%ld euid=%ld gid=%ld egid=%ld\n",
		    (long)getuid(), (long)geteuid(),
		    (long)getgid(), (long)getegid());
		printf("setgid_active=%d\n", getegid() != getgid());
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "--read") == 0)
		return do_read(argv[2]);
	if (argc == 3 && strcmp(argv[1], "--check") == 0)
		return do_check(argv[2]);
	usage(stderr);
	return 2;
}
