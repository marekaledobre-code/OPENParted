/* MOVE throughput on a private vnd only. Never accepts sd devices. */
#include "pm_image.h"

#include <sys/stat.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024ULL * 1024ULL)
#define MOVE_LEN (192ULL * MIB)
#define LOW_OFF (16ULL * MIB)
#define HIGH_OFF (80ULL * MIB)

static double
seconds(const struct timespec *a, const struct timespec *b)
{
	return (double)(b->tv_sec - a->tv_sec) +
	    (double)(b->tv_nsec - a->tv_nsec) / 1000000000.0;
}

static void
pattern(unsigned char *buf, uint64_t position)
{
	size_t i;
	for (i = 0; i < MIB; i++)
		buf[i] = (unsigned char)(((position / MIB) * 131 +
		    i * 17 + i / 256) % 251);
}

static int
run_case(int fd, uint64_t src, uint64_t dst, const char *name)
{
	unsigned char *expected = malloc(MIB), *actual = malloc(MIB);
	struct timespec begin, end;
	char err[512] = "";
	uint64_t off;
	double elapsed;
	int rc = 1;

	if (expected == NULL || actual == NULL)
		goto done;
	for (off = 0; off < MOVE_LEN; off += MIB) {
		pattern(expected, off);
		if (pwrite(fd, expected, MIB, src + off) != (ssize_t)MIB) {
			perror("seed vnd");
			goto done;
		}
	}
	if (fsync(fd) != 0 || clock_gettime(CLOCK_MONOTONIC, &begin) != 0) {
		perror("fsync/clock");
		goto done;
	}
	if (pm_image_move_range_fd(fd, src, dst, MOVE_LEN, NULL, NULL, err,
	    sizeof err) != 0 || fsync(fd) != 0) {
		fprintf(stderr, "MOVE %s: %s\n", name, err);
		goto done;
	}
	if (clock_gettime(CLOCK_MONOTONIC, &end) != 0)
		goto done;
	for (off = 0; off < MOVE_LEN; off += MIB) {
		pattern(expected, off);
		if (pread(fd, actual, MIB, dst + off) != (ssize_t)MIB ||
		    memcmp(expected, actual, MIB) != 0) {
			fprintf(stderr, "VERIFY %s failed at MiB %llu\n",
			    name, (unsigned long long)(off / MIB));
			goto done;
		}
	}
	elapsed = seconds(&begin, &end);
	printf("%s: 192 MiB, %.3f s, %.2f MiB/s, verified\n",
	    name, elapsed, 192.0 / elapsed);
	rc = 0;
done:
	free(expected);
	free(actual);
	return rc;
}

static int
probe_copy(int fd, uint64_t src, uint64_t dst, size_t chunk,
    const char *name)
{
	unsigned char *buf = malloc(chunk), *expected = malloc(MIB);
	struct timespec begin, copied, synced;
	uint64_t off;
	int backward = dst > src;
	int rc = 1;

	if (buf == NULL || expected == NULL)
		goto done;
	for (off = 0; off < MOVE_LEN; off += MIB) {
		pattern(expected, off);
		if (pwrite(fd, expected, MIB, src + off) != (ssize_t)MIB)
			goto done;
	}
	if (fsync(fd) != 0 || clock_gettime(CLOCK_MONOTONIC, &begin) != 0)
		goto done;
	for (off = 0; off < MOVE_LEN; off += chunk) {
		uint64_t pos = backward ? MOVE_LEN - off - chunk : off;
		if (pread(fd, buf, chunk, src + pos) != (ssize_t)chunk ||
		    pwrite(fd, buf, chunk, dst + pos) != (ssize_t)chunk)
			goto done;
	}
	if (clock_gettime(CLOCK_MONOTONIC, &copied) != 0 ||
	    fsync(fd) != 0 ||
	    clock_gettime(CLOCK_MONOTONIC, &synced) != 0)
		goto done;
	for (off = 0; off < MOVE_LEN; off += MIB) {
		pattern(expected, off);
		if (pread(fd, buf, MIB, dst + off) != (ssize_t)MIB ||
		    memcmp(expected, buf, MIB) != 0)
			goto done;
	}
	printf("probe-%s-%zuMiB: copy %.3f s (%.2f MiB/s), fsync %.3f s, verified\n",
	    name, (size_t)(chunk / MIB), seconds(&begin, &copied),
	    192.0 / seconds(&begin, &copied), seconds(&copied, &synced));
	rc = 0;
done:
	if (rc != 0)
		fprintf(stderr, "probe-%s-%zuMiB failed\n", name, (size_t)(chunk / MIB));
	free(buf);
	free(expected);
	return rc;
}

int
main(int argc, char **argv)
{
	struct stat st;
	const char *p;
	int fd, rc;

	if (argc != 2 || strncmp(argv[1], "/dev/rvnd", 9) != 0)
		return 2;
	p = argv[1] + 9;
	if (*p < '0' || *p > '9')
		return 2;
	while (*p >= '0' && *p <= '9')
		p++;
	if (strcmp(p, "c") != 0 || stat(argv[1], &st) != 0 ||
	    !S_ISCHR(st.st_mode))
		return 2;
	fd = open(argv[1], O_RDWR);
	if (fd < 0) {
		perror("open private vnd");
		return 2;
	}
	rc = run_case(fd, LOW_OFF, HIGH_OFF, "overlap-right");
	if (rc == 0)
		rc = run_case(fd, HIGH_OFF, LOW_OFF, "overlap-left");
	if (rc == 0)
		rc = probe_copy(fd, LOW_OFF, HIGH_OFF, MIB, "right");
	if (rc == 0)
		rc = probe_copy(fd, LOW_OFF, HIGH_OFF, 8 * MIB, "right");
	if (rc == 0)
		rc = probe_copy(fd, HIGH_OFF, LOW_OFF, MIB, "left");
	if (rc == 0)
		rc = probe_copy(fd, HIGH_OFF, LOW_OFF, 8 * MIB, "left");
	close(fd);
	return rc;
}
