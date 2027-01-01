/*
 * device.c - backend urządzeń fizycznych (0.3).
 *
 * Uruchamiany wyłącznie przez pm-device-backend pod doas. Nie podnosi
 * uprawnień samodzielnie. Nazwy dysków nie są zaszyte: wynikają z planu
 * i właściwości /dev. Zapis jest odmawiany, gdy jakakolwiek partycja dysku
 * jest zamontowana, gdy plan nie przechodzi walidacji lub gdy euid != 0.
 */
#include "pm_device.h"
#include "pm_ffs.h"

#include "pm_identity.h"
#include "pm_image.h"
#include "pm_ops.h"
#include "pm_types.h"

#include <sys/param.h>
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/disklabel.h>
#include <ufs/ffs/fs.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sha2.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TOOL_OUT_SIZE (256 * 1024)
#define TOOL_READONLY_TIMEOUT_MS 1800000
#define TOOL_HEARTBEAT_MS 5000
#define TOOL_STALL_WARN_SEC 300

/* Stan raportu dla GUI. Backend jest jednoprocesowy, więc proste pola
 * statyczne wystarczają; są resetowane na początku pm_device_apply(). */
static int apply_partial;
static char apply_stage[128];
static const char *apply_partial_note;

static void
device_move_progress(PmMoveStage stage, uint64_t done, uint64_t total, void *ctx)
{
	(void)ctx;
	fprintf(stderr, "PMMOVE %llu %llu %d\n",
	    (unsigned long long)done, (unsigned long long)total, stage);
	fflush(stderr);
}

static void
device_format_progress(unsigned stage, unsigned percent, void *arg)
{
	(void)arg;
	fprintf(stderr, "PMFORMAT %u %u\n", stage, percent);
	fflush(stderr);
}

static void
device_tool_heartbeat(uint64_t elapsed_sec, const char *tool, void *arg)
{
	(void)arg;
	fprintf(stderr, "PMHEARTBEAT %llu %s %s\n",
	    (unsigned long long)elapsed_sec,
	    tool != NULL && tool[0] != '\0' ? tool : "tool",
	    apply_stage[0] ? apply_stage : "operacja");
	fflush(stderr);
}

static uint64_t
monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL +
	    (uint64_t)(ts.tv_nsec / 1000000L);
}

static int
tool_is_readonly_argv(char *const argv[])
{
	const char *base;
	size_t i;

	if (argv == NULL || argv[0] == NULL)
		return 0;
	base = strrchr(argv[0], '/');
	base = base != NULL ? base + 1 : argv[0];
	if (strcmp(base, "fdisk") == 0 || strcmp(base, "disklabel") == 0)
		return 1;
	if (strcmp(base, "fsck_ffs") == 0) {
		for (i = 1; argv[i] != NULL; i++) {
			if (strcmp(argv[i], "-fn") == 0 ||
			    strcmp(argv[i], "-n") == 0)
				return 1;
		}
		return 0;
	}
	if (strcmp(base, "restore") == 0) {
		for (i = 1; argv[i] != NULL; i++) {
			if (strcmp(argv[i], "-t") == 0)
				return 1;
		}
		return 0;
	}
	if (strcmp(base, "mount") == 0) {
		for (i = 1; argv[i] != NULL; i++) {
			if (strcmp(argv[i], "-r") == 0)
				return 1;
		}
		return 0;
	}
	return 0;
}

/*
 * Uruchomienie narzędzia z rozróżnieniem operacji odczytu i modyfikujących:
 *   - PM_TOOL_READONLY: ograniczony czas bezczynności (SIGTERM + krótka
 *     zwłoka przed SIGKILL); bezpieczne przerwanie operacji bez zapisu.
 *   - PM_TOOL_MODIFYING: NIGDY nie wysyła automatycznego SIGKILL przy braku
 *     wyjścia stdout/stderr (długi zapis / newfs / dump / restore / growfs
 *     może być cichy przez długi czas). Zamiast tego okresowo sprawdza
 *     waitpid(WNOHANG) i raportuje rzeczywisty upływ czasu oraz etap
 *     (PMHEARTBEAT), bez fikcyjnego postępu procentowego.
 */
int
pm_device_run_tool_ex(char *const argv[], const char *cwd, PmToolClass tclass,
    int timeout_ms, int heartbeat_ms, char *out, size_t outlen, int keep_tail,
    int *exit_status)
{
	int pipefd[2], status = 0, timed_out = 0, read_error = 0, wrapped = 0;
	int reaped = 0, hb_ms;
	pid_t pid;
	size_t used = 0, ring_cap = outlen > 1 ? outlen - 1 : 0;
	uint64_t start_ms, last_io_ms, last_hb_ms, last_warn_sec = 0;
	const char *tbase;

	*exit_status = -128;
	if (outlen > 0)
		out[0] = '\0';
	if (argv == NULL || argv[0] == NULL)
		return -1;
	tbase = strrchr(argv[0], '/');
	tbase = tbase != NULL ? tbase + 1 : argv[0];
	hb_ms = heartbeat_ms > 0 ? heartbeat_ms : TOOL_HEARTBEAT_MS;
	if (pipe(pipefd) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
		char *const envp[] = {
			"PATH=/sbin:/usr/sbin:/bin:/usr/bin:/usr/local/sbin:/usr/local/bin",
			"LC_ALL=C", NULL
		};

		if (devnull >= 0) {
			(void)dup2(devnull, STDIN_FILENO);
			if (devnull > 2)
				close(devnull);
		}
		close(pipefd[0]);
		(void)dup2(pipefd[1], STDERR_FILENO);
		(void)dup2(pipefd[1], STDOUT_FILENO);
		if (pipefd[1] > 2)
			close(pipefd[1]);
		if (cwd != NULL && chdir(cwd) != 0)
			_exit(126);
		execve(argv[0], argv, envp);
		_exit(127);
	}
	close(pipefd[1]);
	start_ms = last_io_ms = last_hb_ms = monotonic_ms();
	if (tclass == PM_TOOL_MODIFYING) {
		fprintf(stderr, "PMHEARTBEAT 0 %s %s\n",
		    tbase, apply_stage[0] ? apply_stage : "operacja");
		fflush(stderr);
	}
	for (;;) {
		struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
		char drain[4096];
		int wait_ms = hb_ms, pr;
		ssize_t n;

		if (tclass == PM_TOOL_READONLY && timeout_ms > 0) {
			uint64_t now_ms = monotonic_ms();
			uint64_t quiet_ms = now_ms >= last_io_ms ?
			    now_ms - last_io_ms : 0;

			if (quiet_ms >= (uint64_t)timeout_ms) {
				timed_out = 1;
				break;
			}
			if ((uint64_t)timeout_ms - quiet_ms < (uint64_t)wait_ms)
				wait_ms = (int)((uint64_t)timeout_ms - quiet_ms);
		}
		pr = poll(&pfd, 1, wait_ms);
		if (pr < 0 && errno == EINTR)
			continue;
		if (pr < 0) {
			read_error = 1;
			break;
		}
		if (pr == 0) {
			uint64_t now_ms = monotonic_ms();
			uint64_t elapsed_sec = now_ms >= start_ms ?
			    (now_ms - start_ms) / 1000ULL : 0;
			uint64_t quiet_sec = now_ms >= last_io_ms ?
			    (now_ms - last_io_ms) / 1000ULL : 0;
			pid_t w = waitpid(pid, &status, WNOHANG);

			if (w == pid) {
				reaped = 1;
				break;
			}
			if (tclass == PM_TOOL_READONLY) {
				if (timeout_ms > 0 && now_ms >= last_io_ms &&
				    now_ms - last_io_ms >= (uint64_t)timeout_ms) {
					timed_out = 1;
					break;
				}
			} else {
				if (quiet_sec >= TOOL_STALL_WARN_SEC &&
				    quiet_sec >= last_warn_sec + TOOL_STALL_WARN_SEC) {
					last_warn_sec = quiet_sec;
					fprintf(stderr,
					    "PMHEARTBEAT %llu %s %s (brak wyjścia przez %llu s; aktywna operacja nie jest zabijana automatycznie)\n",
					    (unsigned long long)elapsed_sec,
					    tbase,
					    apply_stage[0] ? apply_stage : "operacja",
					    (unsigned long long)quiet_sec);
				} else {
					fprintf(stderr, "PMHEARTBEAT %llu %s %s\n",
					    (unsigned long long)elapsed_sec,
					    tbase,
					    apply_stage[0] ? apply_stage : "operacja");
				}
				last_hb_ms = now_ms;
				fflush(stderr);
			}
			continue;
		}
		last_io_ms = monotonic_ms();
		last_warn_sec = 0;
		if (tclass == PM_TOOL_MODIFYING &&
		    last_io_ms >= last_hb_ms + (uint64_t)hb_ms) {
			last_hb_ms = last_io_ms;
			fprintf(stderr, "PMHEARTBEAT %llu %s %s\n",
			    (unsigned long long)(last_io_ms >= start_ms ?
			    (last_io_ms - start_ms) / 1000ULL : 0),
			    tbase, apply_stage[0] ? apply_stage : "operacja");
			fflush(stderr);
		}
		if (keep_tail && ring_cap > 0) {
			n = read(pipefd[0], drain, sizeof drain);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0) {
				read_error = n < 0;
				break;
			}
			if ((size_t)n >= ring_cap) {
				memcpy(out, drain + ((size_t)n - ring_cap), ring_cap);
				used = 0;
				wrapped = 1;
			} else {
				size_t rem = ring_cap - used;
				if ((size_t)n <= rem) {
					memcpy(out + used, drain, (size_t)n);
					used += (size_t)n;
					if (used == ring_cap) {
						used = 0;
						wrapped = 1;
					}
				} else {
					memcpy(out + used, drain, rem);
					memcpy(out, drain + rem, (size_t)n - rem);
					used = (size_t)n - rem;
					wrapped = 1;
				}
			}
		} else {
			char *dst = used + 1 < outlen ? out + used : drain;
			size_t cap = used + 1 < outlen ? outlen - 1 - used : sizeof drain;

			n = read(pipefd[0], dst, cap);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0) {
				read_error = n < 0;
				break;
			}
			if (dst != drain)
				used += (size_t)n;
		}
	}
	if (keep_tail && wrapped && ring_cap > 0) {
		if (used > 0) {
			char *tmp = malloc(ring_cap);
			if (tmp != NULL) {
				size_t first = ring_cap - used;
				memcpy(tmp, out + used, first);
				memcpy(tmp + first, out, used);
				memcpy(out, tmp, ring_cap);
				free(tmp);
			}
		}
		out[ring_cap] = '\0';
	} else if (outlen > 0) {
		out[used] = '\0';
	}
	close(pipefd[0]);
	if (!reaped && timed_out && tclass == PM_TOOL_READONLY) {
		int k;

		(void)kill(pid, SIGTERM);
		for (k = 0; k < 10; k++) {
			if (waitpid(pid, &status, WNOHANG) == pid) {
				reaped = 1;
				break;
			}
			(void)poll(NULL, 0, 50);
		}
		if (!reaped)
			(void)kill(pid, SIGKILL);
	} else if (!reaped && read_error && tclass == PM_TOOL_READONLY) {
		(void)kill(pid, SIGTERM);
	}
	while (!reaped && waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (timed_out) {
		errno = ETIMEDOUT;
		return -1;
	}
	if (read_error && tclass == PM_TOOL_READONLY)
		return -1;
	if (WIFEXITED(status))
		*exit_status = WEXITSTATUS(status);
	else if (WIFSIGNALED(status))
		*exit_status = -WTERMSIG(status);
	else
		*exit_status = -128;
	return 0;
}

static int
run_tool_cwd(char *const argv[], const char *cwd, char *out, size_t outlen,
    int keep_tail, int *exit_status)
{
	PmToolClass tclass = tool_is_readonly_argv(argv) ?
	    PM_TOOL_READONLY : PM_TOOL_MODIFYING;

	return pm_device_run_tool_ex(argv, cwd, tclass,
	    tclass == PM_TOOL_READONLY ? TOOL_READONLY_TIMEOUT_MS : 0,
	    TOOL_HEARTBEAT_MS, out, outlen, keep_tail, exit_status);
}

static int
run_tool(char *const argv[], char *out, size_t outlen, int *exit_status)
{
	return pm_device_run_tool_ex(argv, NULL, PM_TOOL_READONLY,
	    TOOL_READONLY_TIMEOUT_MS, TOOL_HEARTBEAT_MS, out, outlen, 0,
	    exit_status);
}

static void
first_line(const char *s, char *out, size_t outlen)
{
	size_t i = 0;

	while (s != NULL && *s != '\0' && *s != '\n' && i + 1 < outlen)
		out[i++] = *s++;
	out[i] = '\0';
}

static void
append_note(char *err, size_t errlen, const char *note)
{
	size_t used;

	if (err == NULL || errlen == 0 || note == NULL || note[0] == '\0')
		return;
	used = strlen(err);
	if (used + 3 < errlen)
		snprintf(err + used, errlen - used, " (%s)", note);
}

static int
contains_ci(const char *hay, const char *needle)
{
	size_t nlen;

	if (hay == NULL || needle == NULL)
		return 0;
	nlen = strlen(needle);
	if (nlen == 0)
		return 1;
	for (; *hay != '\0'; hay++) {
		size_t i;

		for (i = 0; i < nlen; i++) {
			char a = hay[i];
			char b = needle[i];

			if (a >= 'A' && a <= 'Z')
				a = (char)(a - 'A' + 'a');
			if (b >= 'A' && b <= 'Z')
				b = (char)(b - 'A' + 'a');
			if (a != b)
				break;
		}
		if (i == nlen)
			return 1;
	}
	return 0;
}

/*
 * Czy komunikat narzędzia oznacza legalny stan "brak tablicy/etykiety",
 * a nie błąd uprawnień lub I/O? Tylko taki stan można uzupełnić zapisem;
 * każdy inny błąd nadal blokuje write_allowed.
 */
static int
looks_unformatted(const char *text)
{
	return contains_ci(text, "no disk label") ||
	    contains_ci(text, "no disklabel") ||
	    contains_ci(text, "no mbr") ||
	    contains_ci(text, "invalid mbr") ||
	    contains_ci(text, "no partition table") ||
	    contains_ci(text, "signature 0x0000");
}

/*
 * Uzupełnia fs z sygnatur odczytanych z surowego urządzenia. Dzięki temu
 * backend nie zgodzi się na zmniejszenie partycji z FFS/FAT tylko dlatego,
 * że tablica partycji nie opisuje systemu plików.
 */
static void
probe_fs_device(const char *raw, PmPartition *parts, size_t count)
{
	size_t i, j;
	int ffs_fd = open(raw, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

	for (i = 0; i < count; i++) {
		PmPartition *p = &parts[i];

		if (p->child_count == 0 && !p->has_label &&
		    !pm_is_mbr_extended(p) &&
		    strcasecmp(p->fs, "swap") != 0 &&
		    p->start_known && p->size_known) {
			char det[32] = "";

			pm_image_probe_fs(raw, p, det, sizeof det);
			if (det[0] != '\0') {
				snprintf(p->fs, sizeof p->fs, "%s", det);
				p->fs_confirmed = 1;
			} else {
				p->fs_confirmed = 0;
			}
		}
		if (strcasecmp(p->fs, "ffs") == 0)
			(void)pm_ffs_probe_fd(ffs_fd, p);
		p->ext_resize_ready = pm_ext_partition_ready(raw, p);
		for (j = 0; j < p->child_count; j++) {
			PmPartition *c = &p->children[j];
			if (strcasecmp(c->fs, "ffs") == 0)
				(void)pm_ffs_probe_fd(ffs_fd, c);
			c->ext_resize_ready = pm_ext_partition_ready(raw, c);

			if (strcasecmp(c->fs, "swap") != 0 &&
			    c->start_known && c->size_known) {
				char det[32] = "";

				pm_image_probe_fs(raw, c, det, sizeof det);
				if (det[0] != '\0') {
					snprintf(c->fs, sizeof c->fs, "%s",
					    det);
					c->fs_confirmed = 1;
				} else {
					c->fs_confirmed = 0;
				}
			}
		}
	}
	if (ffs_fd >= 0)
		close(ffs_fd);
}

int
pm_device_name_valid(const char *device)
{
	size_t i, len;

	if (device == NULL)
		return 0;
	len = strlen(device);
	if (len < 2 || len > 15 || !(device[0] >= 'a' && device[0] <= 'z'))
		return 0;
	for (i = 1; i < len; i++) {
		char c = device[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
			return 0;
	}
	return 1;
}

int
pm_device_raw_path(const char *device, char *out, size_t outlen)
{
	if (!pm_device_name_valid(device))
		return -1;
	snprintf(out, outlen, "/dev/r%sc", device);
	return 0;
}

int
pm_device_part_path(const char *device, char letter, char *out, size_t outlen)
{
	if (!pm_device_name_valid(device) || letter < 'a' || letter > 'p')
		return -1;
	if (letter == 'c')
		return -1;
	snprintf(out, outlen, "/dev/r%s%c", device, letter);
	return 0;
}

int
pm_device_mounted(const char *device, char *where, size_t wherelen)
{
	struct statfs *mnt = NULL;
	int count, i;

	if (where != NULL && wherelen > 0)
		where[0] = '\0';
	{
		struct statfs root_st;
		char rname[PM_NAME_LEN], rlet[4];

		if (statfs("/", &root_st) == 0 &&
		    strncmp(root_st.f_mntfromname, "/dev/", 5) == 0 &&
		    pm_dev_to_disk(root_st.f_mntfromname, rname, sizeof rname,
		    rlet, sizeof rlet) == 0 &&
		    strcmp(rname, device) == 0) {
			if (where != NULL && wherelen > 0)
				snprintf(where, wherelen, "/");
			return 1;
		}
	}
	count = getmntinfo(&mnt, MNT_NOWAIT);
	if (count <= 0)
		return -1;
	for (i = 0; i < count; i++) {
		char dname[PM_NAME_LEN], letter[4];

		if (strncmp(mnt[i].f_mntfromname, "/dev/", 5) != 0)
			continue;
		if (pm_dev_to_disk(mnt[i].f_mntfromname, dname, sizeof dname,
		    letter, sizeof letter) != 0)
			continue;
		if (strcmp(dname, device) == 0) {
			if (where != NULL && wherelen > 0)
				snprintf(where, wherelen, "%s",
				    mnt[i].f_mntonname);
			return 1;
		}
	}
	return 0;
}

/*
 * Wypełnia model rzeczywistą listą mountów tego dysku. Model z
 * pm_device_load() nie zawiera mountów, więc bez tego kroku walidacja
 * planu nie wiedziałaby, których partycji nie wolno zmieniać.
 */
static int
collect_model_mounts(PmDisk *disk, char *err, size_t errlen)
{
	struct statfs *mnt = NULL;
	int count, i;

	if (disk == NULL) {
		snprintf(err, errlen, "Brak modelu do sprawdzenia mountów");
		return -1;
	}
	pm_disk_clear_mounts(disk);
	count = getmntinfo(&mnt, MNT_NOWAIT);
	if (count <= 0) {
		snprintf(err, errlen, "Nie można odczytać listy mountów: %s",
		    strerror(errno));
		return -1;
	}
	for (i = 0; i < count; i++) {
		char dname[PM_NAME_LEN], letter[4];

		if (strncmp(mnt[i].f_mntfromname, "/dev/", 5) != 0)
			continue;
		if (pm_dev_to_disk(mnt[i].f_mntfromname, dname, sizeof dname,
		    letter, sizeof letter) != 0)
			continue;
		if (strcmp(dname, disk->name) != 0)
			continue;
		(void)pm_apply_mount_info(disk, mnt[i].f_mntfromname,
		    mnt[i].f_fstypename, mnt[i].f_mntonname, 0);
	}
	/* Swap is not in getmntinfo(), but copying an active swap is unsafe. */
	{
		char *out = calloc(1, TOOL_OUT_SIZE), *line, *save;
		char *argv[] = { (char *)"/sbin/swapctl", (char *)"-l", NULL };
		int status;

		/* OpenBSD swapctl -l exits 1 for an empty list. */
		if (out == NULL || run_tool(argv, out, TOOL_OUT_SIZE, &status) != 0 ||
		    (status != 0 && !(status == 1 &&
		    !strcmp(out, "swapctl: no swap devices configured\n")))) {
			free(out);
			snprintf(err, errlen, "Nie można sprawdzić aktywnych partycji swap");
			return -1;
		}
		for (line = strtok_r(out, "\n", &save); line != NULL;
		    line = strtok_r(NULL, "\n", &save)) {
			char path[PATH_MAX], dname[PM_NAME_LEN], letter[4];

			if (sscanf(line, "%1023s", path) != 1 ||
			    pm_dev_to_disk(path, dname, sizeof dname, letter, sizeof letter) != 0 ||
			    strcmp(dname, disk->name) != 0)
				continue;
			(void)pm_apply_mount_info(disk, path, "swap", "[active swap]", 0);
		}
		free(out);
	}
	return 0;
}

static int
device_load(const char *device, PmDisk *disk, char *err, size_t errlen,
    int probe_fs)
{
	char *fdisk_out = NULL, *label_out = NULL;
	char ferr[256] = "", lerr[256] = "";
	char line[256];
	char raw[64];
	int fstatus = -1, lstatus = -1, fd_rc = -1, dl_rc = -1, rc = -1;
	int integrity_ok = 1;
	char *fargv[3], *largv[3];

	if (disk == NULL || !pm_device_name_valid(device)) {
		snprintf(err, errlen, "Nieprawidłowa nazwa urządzenia");
		return -1;
	}
	if (pm_device_raw_path(device, raw, sizeof raw) != 0)
		return -1;
	memset(disk, 0, sizeof *disk);
	snprintf(disk->name, sizeof disk->name, "%s", device);
	snprintf(disk->dev, sizeof disk->dev, "%s", raw);
	snprintf(disk->bus, sizeof disk->bus, "urządzenie fizyczne");
	disk->sector_size = 512;
	disk->size_known = 0;
	disk->scheme = PM_SCHEME_NONE;

	fdisk_out = calloc(1, TOOL_OUT_SIZE);
	label_out = calloc(1, TOOL_OUT_SIZE);
	if (fdisk_out == NULL || label_out == NULL) {
		snprintf(err, errlen, "Brak pamięci");
		goto out;
	}
	fargv[0] = (char *)"/sbin/fdisk";
	fargv[1] = (char *)device;
	fargv[2] = NULL;
	largv[0] = (char *)"/sbin/disklabel";
	largv[1] = (char *)device;
	largv[2] = NULL;
	(void)run_tool(fargv, fdisk_out, TOOL_OUT_SIZE, &fstatus);
	(void)run_tool(largv, label_out, TOOL_OUT_SIZE, &lstatus);
	if (fstatus == 0) {
		fd_rc = pm_parse_fdisk(fdisk_out, disk, ferr, sizeof ferr);
		if (fd_rc < 0) {
			first_line(ferr[0] != '\0' ? ferr : fdisk_out,
			    line, sizeof line);
			snprintf(err, errlen, "fdisk: %s", line);
		}
	} else {
		first_line(fdisk_out, line, sizeof line);
		snprintf(err, errlen, "fdisk: %s", line);
	}
	if (lstatus == 0) {
		dl_rc = pm_parse_disklabel(label_out, disk, lerr, sizeof lerr);
		if (dl_rc < 0 && err[0] == '\0') {
			first_line(lerr[0] != '\0' ? lerr : label_out,
			    line, sizeof line);
			snprintf(err, errlen, "disklabel: %s", line);
		}
	} else if (err[0] == '\0') {
		first_line(label_out, line, sizeof line);
		snprintf(err, errlen, "disklabel: %s", line);
	}
	{
		int fd_ok = fstatus == 0 && fd_rc >= 0;
		int dl_ok = lstatus == 0 && dl_rc >= 0;
		int fd_empty = !fd_ok &&
		    (looks_unformatted(fdisk_out) || looks_unformatted(ferr));
		int dl_empty = !dl_ok &&
		    (looks_unformatted(label_out) || looks_unformatted(lerr));

		/*
		 * Komplet danych jest wymagany, z wyjątkiem legalnego stanu
		 * "brak tablicy/etykiety": wtedy zapis tablicy może ten stan
		 * uzupełnić. Błąd uprawnień, I/O albo nieznany schemat nadal
		 * blokuje zapis.
		 */
		if (!fd_ok && !dl_ok) {
			snprintf(err, errlen,
			    "Nie można odczytać tablicy partycji urządzenia");
			goto out;
		}
		if (!fd_ok && !fd_empty) {
			snprintf(line, sizeof line, "%.200s", err);
			snprintf(err, errlen,
			    "Odczyt MBR/GPT nie powiódł się: %s", line);
			goto out;
		}
		if (!dl_ok && !dl_empty) {
			snprintf(line, sizeof line, "%.200s", err);
			snprintf(err, errlen,
			    "Odczyt disklabel nie powiódł się: %s", line);
			goto out;
		}
	}
	if (disk->scheme == PM_SCHEME_MBR && disk->size_known && disk->size > 0) {
		int efd = open(raw, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		if (efd >= 0) {
			char eerr[256] = "";
			(void)pm_image_load_ebr_fd(efd, disk, disk->size,
			    disk->sector_size != 0 ? disk->sector_size : 512,
			    eerr, sizeof eerr);
			close(efd);
		}
	}
	(void)pm_attach_disklabel(disk);
	pm_disk_finalize_geometry(disk);
	if (probe_fs && geteuid() == 0 && disk->part_count > 0)
		probe_fs_device(raw, disk->parts, disk->part_count);
	if (!disk->size_known || disk->size == 0) {
		snprintf(err, errlen, "Nie udało się ustalić rozmiaru urządzenia");
		goto out;
	}
	if (disk->scheme == PM_SCHEME_UNKNOWN) {
		snprintf(err, errlen,
		    "Nieobsługiwany lub uszkodzony układ partycji");
		goto out;
	}
	if (pm_disk_validate(disk, err, errlen) != 0)
		goto out;
	/*
	 * S-02: integralnosc tablic na surowym nosniku. Wynik tekstowego
	 * fdisk nie wystarcza - uszkodzony GPT moze byc przez niego
	 * odczytany. Sprawdzamy CRC obu naglowkow i obu tablic oraz
	 * zgodnosc kopii glownej z zapasowa.
	 *
	 * K-02: rownolegle ustalamy tozsamosc nosnika. Przy braku
	 * uprawnien root zostaje tylko tozsamosc modelowa (DUID/GUID),
	 * a zapis i tak wymaga pozniejszej weryfikacji na deskryptorze.
	 */
	{
		int ifd;
		char ierr[256] = "";
		char iid[PM_IDENTITY_LEN];

		ifd = open(raw, O_RDONLY | O_CLOEXEC);
		if (ifd >= 0) {
			int irc = pm_image_integrity_fd(ifd, disk->size, ierr,
			    sizeof ierr);

			if (irc < 0) {
				snprintf(err, errlen,
				    "Niespojna tablica partycji: %.200s", ierr);
				integrity_ok = 0;
				disk->write_allowed = 0;
				if (disk->note[0] == '\0')
					snprintf(disk->note, sizeof disk->note,
					    "%s", ierr);
			} else if (geteuid() == 0 &&
			    pm_identity_medium_fd(ifd, disk->size,
			    disk->sector_size, iid, sizeof iid, ierr,
			    sizeof ierr) == 0) {
				snprintf(disk->identity,
				    sizeof disk->identity, "%s", iid);
				snprintf(disk->identity_source,
				    sizeof disk->identity_source, "%s",
				    PM_IDENTITY_SRC_RAW);
			}
			close(ifd);
		} else {
			snprintf(err, errlen,
			    "Nie mozna otworzyc %s do kontroli integralnosci: %s",
			    raw, strerror(errno));
			integrity_ok = 0;
			disk->write_allowed = 0;
		}
		if (disk->identity[0] == '\0' &&
		    pm_identity_model(disk, iid, sizeof iid) == 0) {
			snprintf(disk->identity, sizeof disk->identity, "%s",
			    iid);
			snprintf(disk->identity_source,
			    sizeof disk->identity_source, "%s",
			    PM_IDENTITY_SRC_MODEL);
		}
	}
	if (disk->identity[0] == '\0') {
		/*
		 * Nosnik bez DUID/GUID i bez potwierdzonej zawartosci jest
		 * niejednoznaczny. Zapis bedzie odrzucony w verify_device_fd.
		 */
		snprintf(disk->identity, sizeof disk->identity, "none");
		snprintf(disk->identity_source,
		    sizeof disk->identity_source, "%s",
		    PM_IDENTITY_SRC_NONE);
		disk->write_allowed = 0;
		if (disk->note[0] == '\0')
			snprintf(disk->note, sizeof disk->note,
			    "Brak trwalej tozsamosci nosnika - zapis zablokowany");
	}
	/*
	 * Zapis dozwolony tylko przy spojnej tablicy i potwierdzonej
	 * tozsamosci nosnika. Kazdy blad powyzej zostawia write_allowed=0.
	 */
	disk->write_allowed = (integrity_ok &&
	    disk->identity_source[0] != '\0' &&
	    strcmp(disk->identity_source, PM_IDENTITY_SRC_NONE) != 0) ? 1 : 0;
	err[0] = '\0';
	rc = 0;
out:
	if (rc != 0)
		pm_disk_free(disk);
	free(fdisk_out);
	free(label_out);
	return rc;
}

int
pm_device_load(const char *device, PmDisk *disk, char *err, size_t errlen)
{
	return device_load(device, disk, err, errlen, 1);
}

static int
same_geometry(const PmPartition *a, const PmPartition *b)
{
	if (a == NULL || b == NULL)
		return 0;
	if (!a->start_known || !a->size_known ||
	    !b->start_known || !b->size_known)
		return 0;
	if (a->start != b->start || a->size != b->size)
		return 0;
	return 1;
}

/*
 * Ustala literę urządzenia dla celu operacji FS. Model live pochodzi
 * z odczytu po zapisie tablicy i po disklabel -c, więc odzwierciedla
 * etykietę, którą widzi jądro. Dla partycji disklabel sprawdzamy literę
 * i geometrię; dla partycji GPT/MBR szukamy wpisu etykiety o tej samej
 * geometrii (jądro nadaje literę aliasu, np. i dla FAT/EFI).
 */
int
pm_device_resolve_letter(const PmDisk *live, const PmPartition *target,
    char *letter, char *err, size_t errlen)
{
	size_t i, j;
	char want = '\0';

	if (letter != NULL)
		*letter = '\0';
	if (live == NULL || target == NULL) {
		snprintf(err, errlen, "Brak modelu lub celu operacji");
		return -1;
	}
	if (!target->start_known || !target->size_known) {
		snprintf(err, errlen,
		    "Partycja %s nie ma znanej geometrii", target->id);
		return -1;
	}
	if (target->kind == PM_KIND_LABEL)
		want = pm_label_letter(target);
	for (i = 0; i < live->part_count; i++) {
		const PmPartition *p = &live->parts[i];
		char pl = pm_partition_device_letter(p);

		if (target->kind != PM_KIND_LABEL && pl != '\0' &&
		    same_geometry(p, target)) {
			if (letter != NULL)
				*letter = pl;
			return 0;
		}
		if (target->kind == PM_KIND_LABEL && p->kind == PM_KIND_LABEL &&
		    pm_label_letter(p) == want && same_geometry(p, target)) {
			if (letter != NULL)
				*letter = want;
			return 0;
		}
		for (j = 0; j < p->child_count; j++) {
			const PmPartition *c = &p->children[j];
			char cl = pm_partition_device_letter(c);

			if (target->kind == PM_KIND_LABEL) {
				if (cl == want && same_geometry(c, target)) {
					if (letter != NULL)
						*letter = cl;
					return 0;
				}
			} else if (cl != '\0' && same_geometry(c, target)) {
				if (letter != NULL)
					*letter = cl;
				return 0;
			}
		}
	}
	if (target->kind == PM_KIND_LABEL)
		snprintf(err, errlen,
		    "Po zapisie jądro nie widzi partycji disklabel %c "
		    "o oczekiwanej geometrii (offset %llu, rozmiar %llu)",
		    want != '\0' ? want : '?',
		    (unsigned long long)pm_partition_start_lba(target),
		    (unsigned long long)pm_partition_size_lba(target));
	else
		snprintf(err, errlen,
		    "Po zapisie jądro nie utworzyło litery urządzenia dla "
		    "partycji %s (offset %llu, rozmiar %llu). Dysk ma "
		    "prawdopodobnie disklabel, który nie zawiera wpisu dla "
		    "tego obszaru", target->id,
		    (unsigned long long)pm_partition_start_lba(target),
		    (unsigned long long)pm_partition_size_lba(target));
	return -1;
}

/*
 * Odświeża jądrową kopię etykiety na podstawie zapisu na dysku.
 * disklabel -c nie modyfikuje nośnika; pozwala jednak jądru zobaczyć
 * nowe wpisy i rozmiary przed newfs/growfs. Wynik nie jest traktowany
 * jako twardy błąd: ostatecznym kryterium jest to, czy po odczycie
 * pm_device_resolve_letter() znajdzie właściwe litery. Komunikat trafia
 * do opisu błędu, jeśli weryfikacja się nie powiedzie.
 */
static int
refresh_kernel_label(const char *device, char *note, size_t notelen)
{
	char *argv[4];
	char *out;
	int status = -1;
	char line[256];

	if (note != NULL && notelen > 0)
		note[0] = '\0';
	out = calloc(1, TOOL_OUT_SIZE);
	if (out == NULL)
		return -1;
	argv[0] = (char *)"/sbin/disklabel";
	argv[1] = (char *)"-c";
	argv[2] = (char *)device;
	argv[3] = NULL;
	if (run_tool(argv, out, TOOL_OUT_SIZE, &status) != 0) {
		if (note != NULL)
			snprintf(note, notelen, "disklabel -c: nie można uruchomić");
		free(out);
		return -1;
	}
	if (status != 0) {
		first_line(out, line, sizeof line);
		if (note != NULL)
			snprintf(note, notelen, "disklabel -c: %s", line);
		free(out);
		return -1;
	}
	free(out);
	return 0;
}

static int
plan_directory(const char *plan_path, char *dir, size_t dirlen,
    char *base, size_t baselen)
{
	const char *slash;

	if (plan_path == NULL || plan_path[0] != '/')
		return -1;
	slash = strrchr(plan_path, '/');
	if (slash == NULL || slash[1] == '\0')
		return -1;
	if ((size_t)(slash - plan_path) >= dirlen)
		return -1;
	memcpy(dir, plan_path, (size_t)(slash - plan_path));
	dir[slash - plan_path] = '\0';
	if (dir[0] == '\0')
		return -1;
	if (strlen(slash + 1) >= baselen)
		return -1;
	snprintf(base, baselen, "%s", slash + 1);
	return 0;
}

static int
check_plan_security(const char *plan_path, char *dir, size_t dirlen,
    char *base, size_t baselen, uid_t *owner, char *err, size_t errlen)
{
	struct stat st, dst;
	const char *user;
	struct passwd *pw;

	if (plan_directory(plan_path, dir, dirlen, base, baselen) != 0) {
		snprintf(err, errlen, "Plan musi mieć ścieżkę bezwzględną");
		return -1;
	}
	user = getenv("DOAS_USER");
	if (geteuid() == 0) {
		if (user == NULL || user[0] == '\0')
			user = "root";
		pw = getpwnam(user);
		if (pw == NULL) {
			snprintf(err, errlen, "Nieznany użytkownik doas");
			return -1;
		}
		*owner = pw->pw_uid;
	} else {
		*owner = getuid();
	}
	if (lstat(plan_path, &st) != 0 || !S_ISREG(st.st_mode)) {
		snprintf(err, errlen, "Plan nie jest zwykłym plikiem");
		return -1;
	}
	if (st.st_uid != *owner) {
		snprintf(err, errlen, "Plan nie należy do użytkownika doas");
		return -1;
	}
	if ((st.st_mode & 077) != 0) {
		snprintf(err, errlen, "Plan ma zbyt szerokie uprawnienia");
		return -1;
	}
	if (lstat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode) ||
	    S_ISLNK(dst.st_mode)) {
		snprintf(err, errlen, "Katalog planu nie jest bezpieczny");
		return -1;
	}
	if (dst.st_uid != *owner || (dst.st_mode & 077) != 0) {
		snprintf(err, errlen,
		    "Katalog planu musi być prywatny i należeć do użytkownika");
		return -1;
	}
	return 0;
}

int
pm_device_validate_plan_path(const char *plan_path, char *err, size_t errlen)
{
	char dir[PATH_MAX], base[NAME_MAX + 1];
	uid_t owner;

	return check_plan_security(plan_path, dir, sizeof dir, base,
	    sizeof base, &owner, err, errlen);
}

int
pm_device_result_path(const char *plan_path, char *out, size_t outlen,
    char *err, size_t errlen)
{
	char dir[PATH_MAX], base[NAME_MAX + 1];

	if (plan_directory(plan_path, dir, sizeof dir, base, sizeof base) != 0) {
		snprintf(err, errlen, "Nieprawidłowa ścieżka planu");
		return -1;
	}
	if (snprintf(out, outlen, "%s/result", dir) >= (int)outlen) {
		snprintf(err, errlen, "Ścieżka wyniku jest zbyt długa");
		return -1;
	}
	return 0;
}

static int
write_result(const char *plan_path, uid_t owner, int ok, const char *message)
{
	char path[PATH_MAX];
	char err[128];
	int fd;
	int partial;

	if (pm_device_result_path(plan_path, path, sizeof path, err,
	    sizeof err) != 0)
		return -1;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	(void)owner;	/* katalog 0700 należy do użytkownika doas */
	/*
	 * partial=1 oznacza wyłącznie stan, w którym zapis mógł zostać
	 * rozpoczęty, ale plan nie zakończył się sukcesem. Przy status=ok
	 * wszystkie etapy (tablica, etykiety, FS, ponowny odczyt) są
	 * zakończone, więc partial musi być 0. Wcześniej flaga pozostawała
	 * ustawiona przez cały zapis i sukces raportował partial=1.
	 */
	partial = ok ? 0 : (apply_partial ? 1 : 0);
	if (!ok && apply_partial_note != NULL && apply_partial_note[0] != '\0')
		dprintf(fd,
		    "PMRESULT 1\nstatus=error\npartial=%d\nstage=%s\nmessage=%s [%s]\n",
		    partial,
		    apply_stage[0] ? apply_stage : "walidacja",
		    message != NULL ? message : "", apply_partial_note);
	else
		dprintf(fd,
		    "PMRESULT 1\nstatus=%s\npartial=%d\nstage=%s\nmessage=%s\n",
		    ok ? "ok" : "error", partial,
		    apply_stage[0] ? apply_stage : "walidacja",
		    message != NULL ? message : "");
	if (fsync(fd) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

/*
 * Znacznik startu backendu. GUI używa go do odróżnienia:
 *   - backend nie wystartował (brak znacznika) -> brak zapisu,
 *   - backend wystartował, ale nie zapisał wyniku -> stan nieznany,
 *     trzeba ponownie odczytać dysk i wyczyścić kolejkę.
 * Znacznik nie zawiera żadnych danych uwierzytelniających.
 */
static int
write_started(const char *plan_path, uid_t owner, char *err, size_t errlen)
{
	char dir[PATH_MAX], base[NAME_MAX + 1];
	char path[PATH_MAX];
	int fd;

	if (plan_directory(plan_path, dir, sizeof dir, base, sizeof base) != 0) {
		snprintf(err, errlen, "Nieprawidłowa ścieżka planu");
		return -1;
	}
	if (snprintf(path, sizeof path, "%s/started", dir) >=
	    (int)sizeof path) {
		snprintf(err, errlen, "Ścieżka znacznika jest zbyt długa");
		return -1;
	}
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		snprintf(err, errlen,
		    "Nie można utworzyć znacznika startu backendu: %s",
		    strerror(errno));
		return -1;
	}
	(void)owner;
	dprintf(fd, "PMSTARTED 1\npid=%ld\n", (long)getpid());
	if (fsync(fd) != 0) {
		snprintf(err, errlen,
		    "Nie można zapisać znacznika startu backendu: %s",
		    strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int
find_part(const PmPartition *parts, size_t count, const char *id,
    PmPartition **out)
{
	size_t i, j;

	for (i = 0; i < count; i++) {
		if (strcmp(parts[i].id, id) == 0) {
			*out = (PmPartition *)&parts[i];
			return 0;
		}
		for (j = 0; j < parts[i].child_count; j++) {
			PmPartition *child = &parts[i].children[j];

			/* CREATE queues "a"; disklabel returns e.g. "vnd0a". */
			if (!strcmp(child->id, id) || (id[0] && !id[1] &&
			    pm_label_letter(child) == id[0])) {
				*out = child;
				return 0;
			}
		}
	}
	return -1;
}


static uint16_t
dev_le16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint64_t
dev_le64(const unsigned char *p)
{
	uint64_t v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = (v << 8) | p[i];
	return v;
}

static int
device_block_part_path(const char *raw_partpath, char *out, size_t outlen,
    char *err, size_t errlen)
{
	struct stat raw_st, blk_st;
	size_t i, len;
	int rfd, bfd;

	if (raw_partpath == NULL || out == NULL || outlen == 0)
		goto bad;
	len = strlen(raw_partpath);
	if (strncmp(raw_partpath, "/dev/r", 6) != 0 || len < 9 ||
	    raw_partpath[len - 1] < 'a' || raw_partpath[len - 1] > 'p' ||
	    raw_partpath[len - 1] == 'c')
		goto bad;
	for (i = 6; i < len; i++) {
		if (!((raw_partpath[i] >= 'a' && raw_partpath[i] <= 'z') ||
		    (raw_partpath[i] >= '0' && raw_partpath[i] <= '9')))
			goto bad;
	}
	if (snprintf(out, outlen, "/dev/%s", raw_partpath + 6) >= (int)outlen)
		goto bad;
	rfd = open(raw_partpath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (rfd < 0)
		goto bad;
	bfd = open(out, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (bfd < 0) {
		close(rfd);
		goto bad;
	}
	if (fstat(rfd, &raw_st) != 0 || fstat(bfd, &blk_st) != 0 ||
	    !S_ISCHR(raw_st.st_mode) || !S_ISBLK(blk_st.st_mode) ||
	    minor(raw_st.st_rdev) != minor(blk_st.st_rdev)) {
		close(rfd);
		close(bfd);
		goto bad;
	}
	close(rfd);
	close(bfd);
	return 0;
bad:
	snprintf(err, errlen,
	    "Brak zgodnego urządzenia blokowego dla %s",
	    raw_partpath != NULL ? raw_partpath : "(brak)");
	return -1;
}

static int
verify_ntfs_boot_path(const char *path, uint64_t expected_bytes,
    char *err, size_t errlen)
{
	unsigned char boot[512];
	uint16_t bps;
	uint64_t total_sec, vol_bytes;
	int fd;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || pread(fd, boot, sizeof boot, 0) != (ssize_t)sizeof boot) {
		if (fd >= 0)
			close(fd);
		snprintf(err, errlen, "Nie można odczytać sektora rozruchowego NTFS z %s", path);
		return -1;
	}
	close(fd);
	if (memcmp(boot + 3, "NTFS    ", 8) != 0 || dev_le16(boot + 510) != 0xAA55U) {
		snprintf(err, errlen, "Brak poprawnej sygnatury NTFS na %s", path);
		return -1;
	}
	bps = dev_le16(boot + 11);
	if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0) {
		snprintf(err, errlen, "Nieprawidłowy rozmiar sektora NTFS (%u B)", (unsigned int)bps);
		return -1;
	}
	total_sec = dev_le64(boot + 40);
	if (total_sec == 0 || total_sec > UINT64_MAX / bps) {
		snprintf(err, errlen, "Nieprawidłowa liczba sektorów NTFS");
		return -1;
	}
	vol_bytes = total_sec * (uint64_t)bps;
	if (expected_bytes > 0 &&
	    (vol_bytes > expected_bytes || expected_bytes - vol_bytes > 65536ULL)) {
		snprintf(err, errlen,
		    "Rozmiar wolumenu NTFS (%llu B) niezgodny z granicą partycji (%llu B)",
		    (unsigned long long)vol_bytes, (unsigned long long)expected_bytes);
		return -1;
	}
	return 0;
}

static int
ffs_inspect_path(const char *path, uint64_t limit, int *is_ffs2_out,
    uint64_t *total_out, uint64_t *used_out)
{
	unsigned char buf[SBSIZE];
	struct fs sb;
	const off_t offsets[] = { SBLOCK_UFS2, SBLOCK_UFS1 };
	uint64_t fragments, free_frags, used_frags, bytes;
	size_t i;
	int fd;

	if (is_ffs2_out != NULL)
		*is_ffs2_out = 0;
	if (total_out != NULL)
		*total_out = 0;
	if (used_out != NULL)
		*used_out = 0;
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -1;
	for (i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
		/* Raw OpenBSD character devices require sector-aligned I/O.
		 * sizeof(struct fs) is 1384 (not a multiple of 512), so read
		 * a full SBSIZE (8192 B) block before copying struct fs. */
		if ((uint64_t)offsets[i] > limit ||
		    (uint64_t)sizeof buf > limit - (uint64_t)offsets[i] ||
		    pread(fd, buf, sizeof buf, offsets[i]) != (ssize_t)sizeof buf)
			continue;
		memcpy(&sb, buf, sizeof sb);
		if (sb.fs_magic != FS_UFS1_MAGIC && sb.fs_magic != FS_UFS2_MAGIC)
			continue;
		if (sb.fs_fsize <= 0 || (sb.fs_fsize & (sb.fs_fsize - 1)) != 0 ||
		    sb.fs_frag <= 0)
			continue;
		fragments = sb.fs_magic == FS_UFS1_MAGIC ? (uint32_t)sb.fs_ffs1_size :
		    (sb.fs_size > 0 ? (uint64_t)sb.fs_size : 0);
		if (fragments == 0 || fragments > limit / (uint64_t)sb.fs_fsize)
			continue;
		bytes = fragments * (uint64_t)sb.fs_fsize;
		if (sb.fs_magic == FS_UFS1_MAGIC) {
			uint64_t nb = sb.fs_ffs1_cstotal.cs_nbfree > 0 ?
			    (uint64_t)sb.fs_ffs1_cstotal.cs_nbfree : 0;
			uint64_t nf = sb.fs_ffs1_cstotal.cs_nffree > 0 ?
			    (uint64_t)sb.fs_ffs1_cstotal.cs_nffree : 0;
			free_frags = nb * (uint64_t)sb.fs_frag + nf;
		} else {
			uint64_t nb = sb.fs_cstotal.cs_nbfree > 0 ?
			    (uint64_t)sb.fs_cstotal.cs_nbfree : 0;
			uint64_t nf = sb.fs_cstotal.cs_nffree > 0 ?
			    (uint64_t)sb.fs_cstotal.cs_nffree : 0;
			free_frags = nb * (uint64_t)sb.fs_frag + nf;
		}
		used_frags = fragments > free_frags ? fragments - free_frags : 0;
		if (is_ffs2_out != NULL)
			*is_ffs2_out = (sb.fs_magic == FS_UFS2_MAGIC);
		if (total_out != NULL)
			*total_out = bytes;
		if (used_out != NULL)
			*used_out = used_frags * (uint64_t)sb.fs_fsize;
		close(fd);
		return 0;
	}
	close(fd);
	return -1;
}

static uint64_t
ffs_size_path(const char *path, uint64_t limit)
{
	uint64_t bytes = 0;

	if (ffs_inspect_path(path, limit, NULL, &bytes, NULL) != 0)
		return 0;
	return bytes;
}

static void
summarize_tool_output(const char *out, char *dst, size_t dstlen)
{
	char clean[2048];
	size_t n = 0, start = 0;
	int space = 1;
	const char *p = out;

	if (dstlen == 0)
		return;
	dst[0] = '\0';
	if (out == NULL)
		return;
	while (*p != '\0' && n + 1 < sizeof clean) {
		unsigned char c = (unsigned char)*p++;
		if (c == '\r' || c == '\n' || c == '\t' || c == ' ' || c < 32 || c >= 127) {
			if (!space) {
				clean[n++] = ' ';
				space = 1;
			}
		} else {
			clean[n++] = (char)c;
			space = 0;
		}
	}
	while (n > 0 && clean[n - 1] == ' ')
		n--;
	if (n > dstlen - 1)
		start = n - (dstlen - 1);
	memcpy(dst, clean + start, n - start);
	dst[n - start] = '\0';
}

static int
run_tool_checked_out_cwd(char *const argv[], const char *cwd, char *cap_out,
    size_t cap_len, char *err, size_t errlen)
{
	struct stat st;
	char out[2048];
	int status = -128;
	char line[240];

	if (cap_out != NULL && cap_len > 0)
		cap_out[0] = '\0';
	if (argv == NULL || argv[0] == NULL || lstat(argv[0], &st) != 0 ||
	    !S_ISREG(st.st_mode) || st.st_uid != 0 ||
	    (st.st_mode & 022) != 0) {
		snprintf(err, errlen,
		    "Narzędzie %s nie jest zaufanym plikiem roota",
		    argv != NULL && argv[0] != NULL ? argv[0] : "(brak)");
		return -1;
	}
	if (run_tool_cwd(argv, cwd, out, sizeof out, 1, &status) != 0) {
		if (errno == ETIMEDOUT)
			snprintf(err, errlen,
			    "%s: przekroczyło limit czasu (operacja odczytu)",
			    argv[0]);
		else
			snprintf(err, errlen, "Nie można uruchomić %s", argv[0]);
		return -1;
	}
	if (cap_out != NULL && cap_len > 0)
		strlcpy(cap_out, out, cap_len);
	if (status != 0) {
		summarize_tool_output(out, line, sizeof line);
		if (status > 0) {
			if (line[0] != '\0')
				snprintf(err, errlen, "%s: kod wyjścia %d: %s",
				    argv[0], status, line);
			else
				snprintf(err, errlen, "%s: kod wyjścia %d",
				    argv[0], status);
		} else if (status > -128) {
			if (line[0] != '\0')
				snprintf(err, errlen, "%s: przerwane sygnałem %d: %s",
				    argv[0], -status, line);
			else
				snprintf(err, errlen, "%s: przerwane sygnałem %d",
				    argv[0], -status);
		} else {
			snprintf(err, errlen, "%s: %s", argv[0],
			    line[0] != '\0' ? line : "kod błędu");
		}
		return -1;
	}
	return 0;
}

static int
run_tool_checked_cwd(char *const argv[], const char *cwd, char *err,
    size_t errlen)
{
	return run_tool_checked_out_cwd(argv, cwd, NULL, 0, err, errlen);
}

static int
run_tool_checked(char *const argv[], char *err, size_t errlen)
{
	return run_tool_checked_cwd(argv, NULL, err, errlen);
}


/*
 * Rzeczywisty rozmiar partycji odczytanej PO zapisie tablicy. Dla
 * FORMAT/GROWFS nie używamy rozmiaru z planu ani z finalnego modelu,
 * tylko geometrii, którą jądro pokazało w disklabelu. To ta sama
 * geometria, po której rozwiązano literę urządzenia.
 */
static uint64_t
live_part_size_bytes(const PmDisk *live, char letter,
    const PmPartition *target)
{
	size_t i, j;

	if (live == NULL || target == NULL || letter == '\0')
		return 0;
	for (i = 0; i < live->part_count; i++) {
		const PmPartition *p = &live->parts[i];

		if (pm_partition_device_letter(p) == letter &&
		    same_geometry(p, target))
			return p->size;
		for (j = 0; j < p->child_count; j++) {
			const PmPartition *c = &p->children[j];

			if (pm_partition_device_letter(c) == letter &&
			    same_geometry(c, target))
				return c->size;
		}
	}
	return 0;
}

/*
 * Oddzielna walidacja 4 warunków przed shrink FS na urządzeniu fizycznym:
 *   1. zgodność wykrytej sygnatury FS z modelem,
 *   2. rozwiązanie litery urządzenia partycji,
 *   3. zgodność rzeczywistego rozmiaru partycji z modelem,
 *   4. poprawna ścieżka urządzenia partycji.
 */
static int
check_shrink_target(const PmDisk *current, const char *device, const char *raw,
    const PmPartition *old, const char *actual, const char *label,
    char *partpath, size_t partpathlen, char *err, size_t errlen)
{
	char letter = '\0';
	char rerr[256] = "";
	uint64_t live_size;

	if (!pm_fs_matches(actual, old->fs)) {
		snprintf(err, errlen,
		    "Shrink %s (%s): niezgodny FS na %s (offset %llu B): "
		    "oczekiwano '%s', wykryto '%s'",
		    label, old->id, raw, (unsigned long long)old->start,
		    old->fs, actual[0] != '\0' ? actual : "brak");
		return -1;
	}
	if (pm_device_resolve_letter(current, old, &letter, rerr,
	    sizeof rerr) != 0) {
		snprintf(err, errlen,
		    "Shrink %s (%s): brak potwierdzonej litery urządzenia "
		    "(dev_letter='%c', offset=%llu B, rozmiar=%llu B): %s",
		    label, old->id,
		    old->dev_letter != '\0' ? old->dev_letter : '-',
		    (unsigned long long)old->start,
		    (unsigned long long)old->size,
		    rerr[0] != '\0' ? rerr : "nieznany błąd");
		return -1;
	}
	live_size = live_part_size_bytes(current, letter, old);
	if (live_size != old->size) {
		snprintf(err, errlen,
		    "Shrink %s (%s): niezgodny rozmiar partycji (litera '%c'): "
		    "oczekiwano %llu B, odczytano %llu B",
		    label, old->id, letter,
		    (unsigned long long)old->size,
		    (unsigned long long)live_size);
		return -1;
	}
	if (pm_device_part_path(device, letter, partpath, partpathlen) != 0) {
		snprintf(err, errlen,
		    "Shrink %s (%s): nieprawidłowa ścieżka urządzenia partycji "
		    "(dysk='%s', litera='%c')",
		    label, old->id, device, letter);
		return -1;
	}
	return 0;
}

static int
is_ext_fs(const char *fs)
{
	return fs != NULL && (strcasecmp(fs, "ext2") == 0 ||
	    strcasecmp(fs, "ext3") == 0 || strcasecmp(fs, "ext4") == 0);
}

static uint16_t
le16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
le32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/*
 * Weryfikacja superbloku ext po formatowaniu: sygnatura 0xEF53,
 * rozmiar bloku 4096, dokładna liczba bloków wynikająca z geometrii
 * partycji oraz typ ext2/ext3/ext4 wynikający z flag features.
 * Dzięki temu "status=ok" nie opiera się wyłącznie na kodzie wyjścia
 * mkfs.extN.
 */
static int
verify_ext_super(const char *raw, const PmPartition *part, const char *fs,
    uint64_t expected_blocks, char *err, size_t errlen)
{
	unsigned char sb[1024];
	uint32_t magic, log_bs, blocks_lo, blocks_hi;
	uint32_t compat, incompat, rocompat;
	uint64_t block_size, blocks;
	const char *detected = NULL;
	int fd;
	ssize_t n;

	if (raw == NULL || part == NULL || fs == NULL ||
	    !part->start_known || part->size == 0) {
		snprintf(err, errlen,
		    "Brak geometrii partycji do weryfikacji %s",
		    fs != NULL ? fs : "ext");
		return -1;
	}
	fd = open(raw, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		snprintf(err, errlen, "Nie można otworzyć %s do weryfikacji "
		    "superbloku %s: %s", raw, fs, strerror(errno));
		return -1;
	}
	n = pread(fd, sb, sizeof sb, (off_t)(part->start + 1024));
	close(fd);
	if (n != (ssize_t)sizeof sb) {
		snprintf(err, errlen,
		    "Nie można odczytać superbloku %s z partycji %s",
		    fs, part->id);
		return -1;
	}
	magic = le16(sb + 56);
	if (magic != 0xEF53) {
		snprintf(err, errlen,
		    "Brak sygnatury ext na partycji %s (magic=0x%04x)",
		    part->id, magic);
		return -1;
	}
	log_bs = le32(sb + 24);
	if (log_bs > 6) {
		snprintf(err, errlen,
		    "Nieprawidłowy logarytm rozmiaru bloku ext na %s: %u",
		    part->id, log_bs);
		return -1;
	}
	block_size = 1024ULL << log_bs;
	if (block_size != 4096) {
		snprintf(err, errlen,
		    "Nieoczekiwany rozmiar bloku ext na %s: %llu B "
		    "(oczekiwano 4096)", part->id,
		    (unsigned long long)block_size);
		return -1;
	}
	blocks_lo = le32(sb + 4);
	blocks_hi = le32(sb + 0x150);
	blocks = (uint64_t)blocks_lo | ((uint64_t)blocks_hi << 32);
	if (blocks != expected_blocks) {
		snprintf(err, errlen,
		    "Nieprawidłowa geometria %s na %s: %llu bloków po "
		    "4096 B, oczekiwano %llu (partycja %llu B)",
		    fs, part->id, (unsigned long long)blocks,
		    (unsigned long long)expected_blocks,
		    (unsigned long long)part->size);
		return -1;
	}
	if (expected_blocks > UINT64_MAX / 4096 ||
	    expected_blocks * 4096 > part->size) {
		snprintf(err, errlen,
		    "System plików %s na %s wykracza poza partycję",
		    fs, part->id);
		return -1;
	}
	compat = le32(sb + 92);
	incompat = le32(sb + 96);
	rocompat = le32(sb + 100);
	detected = pm_fs_classify_ext(compat, incompat, rocompat);
	if (!pm_fs_matches(detected, fs)) {
		snprintf(err, errlen,
		    "Partycja %s ma system %s, oczekiwano %s",
		    part->id, detected, fs);
		return -1;
	}
	return 0;
}


static uint32_t
rd32_local(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd64_local(const unsigned char *p)
{
	return (uint64_t)rd32_local(p) |
	    ((uint64_t)rd32_local(p + 4) << 32);
}

/* ------------------------------------------------------------------ */
/* K-02: tozsamosc i geometria na konkretnym deskryptorze             */
/* ------------------------------------------------------------------ */

/*
 * Geometria odczytana z TEGO deskryptora, bez ioctl.
 *
 * Backend dziala pod pledge("... disklabel"), a DIOCGDINFO nie jest
 * dozwolonym ioctl w tym zestawie obietnic (proba konczy sie SIGABRT).
 * Dlatego geometrie wyprowadzamy z danych:
 *   - GPT: alternate_lba + 1 daje dokladna liczbe sektorow,
 *   - disklabel: d_secsize i d_secperunit z sektora etykiety,
 *   - MBR bez etykiety w LBA 1: rozmiar z planu potwierdzony granicami
 *     odczytu pelnych sektorow na otwartym deskryptorze.
 * Kazda sciezka jest zwiazana z przekazanym deskryptorem.
 */
static int
descriptor_geometry(int fd, uint64_t fallback_bytes, uint32_t fallback_ss,
    uint32_t *sector_size, uint64_t *total_sectors, char *err,
    size_t errlen)
{
	unsigned char buf[4096];
	uint32_t ss = 0;
	uint64_t total = 0;

	if (pread(fd, buf, 4096, 4096) == 4096 &&
	    memcmp(buf, "EFI PART", 8) == 0)
		ss = 4096;
	else if (pread(fd, buf, 512, 512) == 512 &&
	    memcmp(buf, "EFI PART", 8) == 0)
		ss = 512;
	if (ss != 0) {
		if (pread(fd, buf, ss, ss) != (ssize_t)ss) {
			snprintf(err, errlen, "Nie mozna odczytac naglowka GPT");
			return -1;
		}
		total = rd64_local(buf + 32) + 1;
		if (total < 3) {
			snprintf(err, errlen, "GPT: nieprawidlowy alternate_lba");
			return -1;
		}
		*sector_size = ss;
		*total_sectors = total;
		return 0;
	}
	if (pread(fd, buf, 512, 512) == 512) {
		struct disklabel dl;
		size_t copy = 512 < sizeof dl ? 512 : sizeof dl;

		memset(&dl, 0, sizeof dl);
		memcpy(&dl, buf, copy);
		if (dl.d_magic == DISKMAGIC && dl.d_magic2 == DISKMAGIC &&
		    dl.d_secsize >= 512 && dl.d_secsize <= 4096) {
			total = (uint64_t)dl.d_secperunit |
			    ((uint64_t)dl.d_secperunith << 32);
			if (total >= 2) {
				*sector_size = dl.d_secsize;
				*total_sectors = total;
				return 0;
			}
		}
	}
	/* MBR bez etykiety w LBA 1: plan + granice na deskryptorze. */
	if (fallback_ss < 512 || fallback_ss > 4096 || fallback_bytes == 0) {
		snprintf(err, errlen, "Brak geometrii nosnika do weryfikacji");
		return -1;
	}
	ss = fallback_ss;
	total = fallback_bytes / ss;
	if (total < 2 || total > UINT64_MAX / ss) {
		snprintf(err, errlen, "Nieprawidlowy rozmiar nosnika w planie");
		return -1;
	}
	if (pm_identity_check_capacity_fd(fd, total * ss, ss, err,
	    errlen) != 0)
		return -1;
	*sector_size = ss;
	*total_sectors = total;
	return 0;
}

static int
hexval_local(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" -> 16 bajtow w ukladzie GPT. */
static int
guid_str_bytes(const char *s, unsigned char out[16])
{
	static const int groups[5] = { 8, 4, 4, 4, 12 };
	size_t si = 0;
	int g, i, k = 0;

	if (s == NULL)
		return -1;
	for (g = 0; g < 5; g++) {
		for (i = 0; i < groups[g]; i += 2) {
			int hi, lo;

			if (g > 0 && i == 0) {
				if (s[si] != '-')
					return -1;
				si++;
			}
			hi = hexval_local((unsigned char)s[si++]);
			lo = hexval_local((unsigned char)s[si++]);
			if (hi < 0 || lo < 0 || k >= 16)
				return -1;
			out[k++] = (unsigned char)((hi << 4) | lo);
		}
	}
	if (s[si] != '\0' || k != 16)
		return -1;
	/* GPT przechowuje trzy pierwsze pola jako little-endian. */
	{
		unsigned char t;

		t = out[0]; out[0] = out[3]; out[3] = t;
		t = out[1]; out[1] = out[2]; out[2] = t;
		t = out[4]; out[4] = out[5]; out[5] = t;
		t = out[6]; out[6] = out[7]; out[7] = t;
	}
	return 0;
}

/* Czy 8-bajtowy DUID z etykiety odpowiada tekstowemu DUID z disklabel? */
static int
duid_matches(const unsigned char uid[8], const char *text)
{
	char buf[17];
	int i;

	if (text == NULL || strlen(text) != 16)
		return 0;
	for (i = 0; i < 8; i++)
		snprintf(buf + i * 2, 3, "%02x", uid[i]);
	if (strcasecmp(buf, text) == 0)
		return 1;
	/* Niektore wersje pokazuja DUID jako u64 little-endian. */
	{
		uint64_t v = 0;

		for (i = 7; i >= 0; i--)
			v = (v << 8) | uid[i];
		snprintf(buf, sizeof buf, "%016llx",
		    (unsigned long long)v);
	}
	return strcasecmp(buf, text) == 0;
}

/*
 * Sprawdza, czy trwaly identyfikator z modelu (DUID lub GUID dysku GPT)
 * rzeczywiscie wystepuje na otwartym deskryptorze. To wiaze model
 * odczytany narzedziami z konkretnym nosnikiem, a nie z jego nazwa.
 */
static int
raw_label_matches(int fd, uint64_t offset, uint64_t total_bytes,
    uint32_t ss, const char *duid)
{
	unsigned char block[4096];
	uint64_t base = offset - offset % ss;
	const unsigned char *label;

	if (total_bytes < ss || base > total_bytes - ss ||
	    pread(fd, block, ss, (off_t)base) != (ssize_t)ss)
		return 0;
	label = block + offset % ss;
	return rd32_local(label) == DISKMAGIC &&
	    duid_matches(label + offsetof(struct disklabel, d_uid), duid);
}

static int
verify_stable_ids_fd(int fd, uint64_t total_bytes, const PmDisk *model,
    char *err, size_t errlen)
{
	unsigned char sec[4096];
	unsigned char hdr[4096];
	uint32_t ss = model->sector_size, i;
	uint64_t total;
	int want_gpt, want_duid = model->duid[0] != '\0';

	if (ss != 512 && ss != 4096) {
		snprintf(err, errlen, "Nieobslugiwana wielkosc sektora");
		return -1;
	}
	if (pread(fd, hdr, ss, (off_t)ss) != (ssize_t)ss) {
		snprintf(err, errlen, "Nie mozna odczytac sektora naglowka GPT");
		return -1;
	}
	want_gpt = memcmp(hdr, "EFI PART", 8) == 0;
	total = total_bytes / ss;

	if (model->gpt_disk_guid[0] != '\0') {
		unsigned char want[16];

		if (!want_gpt || guid_str_bytes(model->gpt_disk_guid, want) != 0) {
			snprintf(err, errlen,
			    "Nie mozna potwierdzic GUID dysku GPT na "
			    "deskryptorze");
			return -1;
		}
		if (memcmp(hdr + 56, want, 16) != 0) {
			snprintf(err, errlen,
			    "GUID dysku na nosniku nie odpowiada modelowi");
			return -1;
		}
	}

	if (!want_duid) {
		if (model->gpt_disk_guid[0] != '\0')
			return 0;
		snprintf(err, errlen,
		    "Model nie ma trwalego identyfikatora nosnika");
		return -1;
	}

	/*
	 * Etykieta cale-go nosnika (offset 512) oraz etykiety pod poczatkami
	 * partycji MBR/GPT. Kazda z nich moze zawierac DUID modelu.
	 */
	if (pread(fd, sec, ss, 0) != (ssize_t)ss) {
		snprintf(err, errlen, "Nie mozna odczytac sektora 0");
		return -1;
	}
	{
		const unsigned char *wl = ss == 512 ? hdr : sec + 512;

		if (rd32_local(wl) == DISKMAGIC &&
		    duid_matches(wl + offsetof(struct disklabel, d_uid),
		    model->duid))
			return 0;
	}
	for (i = 0; i < 4; i++) {
		uint64_t start = (uint64_t)sec[446 + i * 16 + 8] |
		    ((uint64_t)sec[446 + i * 16 + 9] << 8) |
		    ((uint64_t)sec[446 + i * 16 + 10] << 16) |
		    ((uint64_t)sec[446 + i * 16 + 11] << 24);

		if (sec[446 + i * 16 + 4] == 0 || start == 0 ||
		    start >= total)
			continue;
		if (raw_label_matches(fd, start * ss + 512,
		    total_bytes, ss, model->duid))
			return 0;
	}
	/* Etykiety partycji GPT. */
	if (want_gpt) {
		uint64_t elba, alt;
		uint32_t count, esize;
		unsigned char *entries;
		uint64_t elen;

		elba = rd64_local(hdr + 72);
		count = rd32_local(hdr + 80);
		esize = rd32_local(hdr + 84);
		alt = rd64_local(hdr + 32);
		if (count == 0 || count > 4096 || esize < 128 || esize > 1024 ||
		    elba < 2 || elba >= total || alt <= elba || alt >= total) {
			snprintf(err, errlen, "GPT: nieprawidlowe pola naglowka");
			return -1;
		}
		elen = (uint64_t)count * esize;
		if (elen > 16U * 1024U * 1024U) {
			snprintf(err, errlen, "GPT: tablica wpisow za duza");
			return -1;
		}
		entries = malloc((size_t)((elen + ss - 1) / ss * ss));
		if (entries == NULL) {
			snprintf(err, errlen, "Brak pamięci na wpisy GPT");
			return -1;
		}
		if (pread(fd, entries, (size_t)((elen + ss - 1) / ss * ss),
		    (off_t)(elba * ss)) !=
		    (ssize_t)((elen + ss - 1) / ss * ss)) {
			free(entries);
			snprintf(err, errlen, "Nie mozna odczytac wpisow GPT");
			return -1;
		}
		for (i = 0; i < count; i++) {
			uint64_t first = rd64_local(entries +
			    (size_t)i * esize + 32);

			if (first == 0 || first >= total)
				continue;
			if (raw_label_matches(fd, first * ss + 512,
			    total_bytes, ss, model->duid)) {
				free(entries);
				return 0;
			}
		}
		free(entries);
	}
	snprintf(err, errlen,
	    "DUID modelu nie wystepuje w zadnej etykiecie na deskryptorze");
	return -1;
}

/*
 * Weryfikacja przed pierwszym zapisem: ten sam deskryptor, ta sama
 * tozsamosc nosnika i ta sama geometria jadra. Wywolywana dla O_RDONLY
 * (--check) i O_RDWR (--apply).
 */
static int
verify_device_fd(int fd, const PmDevicePlan *dp, const PmDisk *model,
    dev_t node_rdev, char *err, size_t errlen)
{
	struct stat st;
	uint32_t ss = 0;
	uint64_t total = 0, total_bytes;
	char got[PM_IDENTITY_LEN];

	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
		snprintf(err, errlen, "Deskryptor nie jest urzadzeniem znakowym");
		return -1;
	}
	if (st.st_rdev != node_rdev) {
		snprintf(err, errlen,
		    "Wezel urzadzenia zmienil sie od walidacji planu");
		return -1;
	}
	if (descriptor_geometry(fd, dp->size, dp->sector_size, &ss,
	    &total, err, errlen) != 0)
		return -1;
	if (ss != dp->sector_size || total != dp->total_sectors) {
		snprintf(err, errlen,
		    "Geometria jadra (%u B, %llu sektorow) nie odpowiada "
		    "planowi (%u B, %llu sektorow)", ss,
		    (unsigned long long)total, dp->sector_size,
		    (unsigned long long)dp->total_sectors);
		return -1;
	}
	if (dp->identity_source[0] == '\0' ||
	    strcmp(dp->identity_source, PM_IDENTITY_SRC_NONE) == 0) {
		snprintf(err, errlen,
		    "Plan nie jest zwiazany z potwierdzona tozsamoscia "
		    "nosnika - zapis zablokowany");
		return -1;
	}
	total_bytes = total * ss;
	if (strcmp(dp->identity_source, PM_IDENTITY_SRC_RAW) == 0) {
		if (pm_identity_medium_fd(fd, total_bytes, ss, got, sizeof got,
		    err, errlen) != 0)
			return -1;
		if (!pm_identity_equal(got, dp->identity)) {
			snprintf(err, errlen,
			    "Tozsamosc nosnika na deskryptorze nie odpowiada "
			    "planowi - podmieniono urzadzenie");
			return -1;
		}
		return 0;
	}
	if (strcmp(dp->identity_source, PM_IDENTITY_SRC_MODEL) == 0) {
		char mid[PM_IDENTITY_LEN];

		if (pm_identity_model(model, mid, sizeof mid) != 0 ||
		    !pm_identity_equal(mid, dp->identity)) {
			snprintf(err, errlen,
			    "Model urzadzenia nie odpowiada tozsamosci planu");
			return -1;
		}
		if (verify_stable_ids_fd(fd, total_bytes, model, err,
		    errlen) != 0)
			return -1;
		return 0;
	}
	snprintf(err, errlen, "Nieznane zrodlo tozsamosci w planie");
	return -1;
}


struct FsMountGuard {
	PmDisk *disk;
	const PmPartition *part;
};

static int
fs_mount_guard(void *data, char *err, size_t errlen)
{
	struct FsMountGuard *g = data;
	size_t i, j;
	int blocked;
	if (collect_model_mounts(g->disk, err, errlen) != 0) return -1;
	blocked = pm_disk_whole_mounted(g->disk) || pm_disk_mounts_unresolved(g->disk) ||
	    pm_partition_mounted(g->disk, g->part, NULL, 0) ||
	    pm_partition_has_mounted_child(g->disk, g->part, NULL, 0);
	for (i = 0; i < g->disk->part_count; i++) {
		PmPartition *p = &g->disk->parts[i];
		for (j = 0; j < p->child_count; j++) {
			if (&p->children[j] == g->part && pm_partition_mounted(g->disk, p, NULL, 0)) blocked = 1;
		}
	}
	if (blocked) {
		snprintf(err, errlen, "Partycja lub kontener zamontowano przed operacją FS; zapis wstrzymany");
		return -1;
	}
	return 0;
}

struct FormatGuard {
	struct FsMountGuard mount;
	const char *device;
	char letter;
};

static int
format_guard(void *data, char *err, size_t len)
{
	struct FormatGuard *g = data;
	const PmPartition *p = g->mount.part;
	PmDisk live;
	char letter;
	int ok;

	if (device_load(g->device, &live, err, len, 0))
		return -1;
	if (g->letter != '\0') {
		ok = pm_device_resolve_letter(&live, p, &letter, err, len) == 0 &&
		    letter == g->letter && live_part_size_bytes(&live, letter, p) == p->size;
	} else {
		PmPartition *lp = NULL;

		ok = find_part(live.parts, live.part_count, p->id, &lp) == 0 &&
		    lp != NULL && same_geometry(lp, p);
	}
	pm_disk_free(&live);
	if (!ok) {
		snprintf(err, len, "FORMAT: zmiana geometrii lub litery partycji");
		return -1;
	}
	return fs_mount_guard(&g->mount, err, len);
}


/* ------------------------------------------------------------------ */
/* OpenBSD FFS SHRINK: trwały backup, weryfikacja SHA-256 i odzyskiwanie */
/* ------------------------------------------------------------------ */

typedef struct {
	int active;
	int ffs2;
	int mounted_tmp;
	PmFfsShrinkStage stage;
	uint64_t before_bytes;
	uint64_t target_bytes;
	size_t op_idx;
	char partpath[64];
	char blockpath[64];
	char work_dir[512];
	char mntdir[560];
	char dump_path[560];
	char info_path[560];
	char dump_sha[65];
	PmFfsTree before_snap;
} PmFfsShrinkCtx;

static int
ffs_fsync_path(const char *path, int is_dir)
{
	int fd, rc;

	fd = open(path, O_RDONLY | (is_dir ? O_DIRECTORY : O_NOFOLLOW) |
	    O_CLOEXEC);
	if (fd < 0)
		return -1;
	rc = fsync(fd);
	close(fd);
	return rc;
}

static int
ffs_sha256_file(const char *path, unsigned char digest[32], char *err,
    size_t errlen)
{
	SHA2_CTX ctx;
	unsigned char buf[65536];
	int fd;
	ssize_t n;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		snprintf(err, errlen, "Nie można odczytać %s do SHA-256: %s",
		    path, strerror(errno));
		return -1;
	}
	SHA256Init(&ctx);
	for (;;) {
		n = read(fd, buf, sizeof buf);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			snprintf(err, errlen, "Błąd odczytu %s: %s",
			    path, strerror(errno));
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		SHA256Update(&ctx, buf, (size_t)n);
	}
	close(fd);
	SHA256Final(digest, &ctx);
	return 0;
}

int
pm_ffs_shrink_validate_backup_dir(const char *dir, const PmDisk *disk,
    const PmPartition *part, uint64_t need_bytes, uint64_t *avail_out,
    int *same_disk_out, char *err, size_t errlen)
{
	struct statfs sfs;
	char clean[PM_TEXT_LEN], resolved[PATH_MAX];
	uint64_t avail = 0;
	size_t len;

	if (avail_out != NULL)
		*avail_out = 0;
	if (same_disk_out != NULL)
		*same_disk_out = 0;
	if (dir == NULL || dir[0] == '\0') {
		snprintf(err, errlen,
		    "SHRINK FFS wymaga jawnego, trwałego katalogu roboczego "
		    "poza /tmp, /var/tmp i zmniejszanym systemem plików");
		return -1;
	}
	if (strlcpy(clean, dir, sizeof clean) >= sizeof clean) {
		snprintf(err, errlen,
		    "Katalog kopii dump nie istnieje lub nie jest "
		    "katalogiem: %s", dir);
		return -1;
	}
	len = strlen(clean);
	while (len > 1 && clean[len - 1] == '/')
		clean[--len] = '\0';
	if (pm_backup_dir_validate(clean, disk, part, &avail, err,
	    errlen) != 0)
		return -1;
	if (realpath(clean, resolved) == NULL) {
		snprintf(err, errlen,
		    "Katalog kopii dump nie istnieje lub nie jest "
		    "katalogiem: %s", clean);
		return -1;
	}
	if (access(resolved, W_OK | X_OK) != 0) {
		snprintf(err, errlen,
		    "SHRINK FFS: brak uprawnień zapisu w katalogu kopii %s",
		    clean);
		return -1;
	}
	if (statfs(resolved, &sfs) != 0) {
		snprintf(err, errlen,
		    "SHRINK FFS: nie można sprawdzić systemu plików %s: %s",
		    clean, strerror(errno));
		return -1;
	}
	if (same_disk_out != NULL && disk != NULL && disk->name[0] != '\0' &&
	    strncmp(sfs.f_mntfromname, "/dev/", 5) == 0) {
		char bdisk[PM_NAME_LEN], blet[4];

		if (pm_dev_to_disk(sfs.f_mntfromname, bdisk, sizeof bdisk,
		    blet, sizeof blet) == 0 && strcmp(bdisk, disk->name) == 0)
			*same_disk_out = 1;
	}
	if (avail_out != NULL)
		*avail_out = avail;
	if (need_bytes > 0 && avail < need_bytes) {
		char have_h[32], need_h[32];

		pm_human_iec(avail, have_h, sizeof have_h);
		pm_human_iec(need_bytes, need_h, sizeof need_h);
		snprintf(err, errlen,
		    "SHRINK FFS: za mało wolnego miejsca w %s na bezpieczną "
		    "kopię dump (%s dostępne, wymagane >= %s)",
		    clean, have_h, need_h);
		return -1;
	}
	return 0;
}

void
pm_ffs_tree_free(PmFfsTree *tree)
{
	size_t i;

	if (tree == NULL)
		return;
	for (i = 0; i < tree->count; i++) {
		free(tree->items[i].relpath);
		free(tree->items[i].link_target);
		free(tree->items[i].hardlink_ref);
	}
	free(tree->items);
	tree->items = NULL;
	tree->count = 0;
	tree->cap = 0;
}

static int
ffs_tree_push(PmFfsTree *tree, const PmFfsTreeEntry *e)
{
	if (tree->count == tree->cap) {
		size_t ncap = tree->cap == 0 ? 64 : tree->cap * 2;
		PmFfsTreeEntry *ni;

		if (ncap < tree->cap)
			return -1;
		ni = reallocarray(tree->items, ncap, sizeof *ni);
		if (ni == NULL)
			return -1;
		tree->items = ni;
		tree->cap = ncap;
	}
	tree->items[tree->count++] = *e;
	return 0;
}

static int
ffs_tree_entry_cmp(const void *a, const void *b)
{
	const PmFfsTreeEntry *ea = a;
	const PmFfsTreeEntry *eb = b;

	return strcmp(ea->relpath, eb->relpath);
}

static int
ffs_tree_walk(const char *root, const char *rel, PmFfsTree *tree,
    char *err, size_t errlen)
{
	char full[PATH_MAX];
	struct stat st;
	PmFfsTreeEntry e;

	if (rel[0] == '\0')
		snprintf(full, sizeof full, "%s", root);
	else
		snprintf(full, sizeof full, "%s/%s", root, rel);
	if (lstat(full, &st) != 0) {
		snprintf(err, errlen, "Weryfikacja FFS: lstat %s: %s",
		    rel[0] ? rel : ".", strerror(errno));
		return -1;
	}
	memset(&e, 0, sizeof e);
	e.relpath = strdup(rel[0] ? rel : ".");
	if (e.relpath == NULL) {
		snprintf(err, errlen, "Weryfikacja FFS: brak pamięci");
		return -1;
	}
	e.mode = st.st_mode & (S_IFMT | 07777);
	e.uid = st.st_uid;
	e.gid = st.st_gid;
	e.flags = st.st_flags;
	e.rdev = (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) ? st.st_rdev : 0;
	e.size = (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) ?
	    (uint64_t)st.st_size : 0;
	e.atime_sec = (int64_t)st.st_atim.tv_sec;
	e.atime_nsec = st.st_atim.tv_nsec;
	e.mtime_sec = (int64_t)st.st_mtim.tv_sec;
	e.mtime_nsec = st.st_mtim.tv_nsec;
	e.nlink = S_ISDIR(st.st_mode) ? 0 : st.st_nlink;
	e.dev = st.st_dev;
	e.ino = st.st_ino;

	if (S_ISREG(st.st_mode)) {
		if (ffs_sha256_file(full, e.sha256, err, errlen) != 0) {
			free(e.relpath);
			return -1;
		}
		e.has_sha256 = 1;
	} else if (S_ISLNK(st.st_mode)) {
		char lbuf[PATH_MAX];
		ssize_t ln = readlink(full, lbuf, sizeof lbuf - 1);

		if (ln < 0) {
			snprintf(err, errlen, "Weryfikacja FFS: readlink %s: %s",
			    rel, strerror(errno));
			free(e.relpath);
			return -1;
		}
		lbuf[ln] = '\0';
		e.link_target = strdup(lbuf);
		if (e.link_target == NULL) {
			snprintf(err, errlen, "Weryfikacja FFS: brak pamięci");
			free(e.relpath);
			return -1;
		}
	}
	if (ffs_tree_push(tree, &e) != 0) {
		free(e.relpath);
		free(e.link_target);
		snprintf(err, errlen, "Weryfikacja FFS: brak pamięci");
		return -1;
	}
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(full);
		struct dirent *de;

		if (d == NULL) {
			snprintf(err, errlen, "Weryfikacja FFS: opendir %s: %s",
			    rel[0] ? rel : ".", strerror(errno));
			return -1;
		}
		while ((de = readdir(d)) != NULL) {
			char child[PATH_MAX];

			if (strcmp(de->d_name, ".") == 0 ||
			    strcmp(de->d_name, "..") == 0)
				continue;
			if (rel[0] == '\0')
				snprintf(child, sizeof child, "%s", de->d_name);
			else
				snprintf(child, sizeof child, "%s/%s", rel,
				    de->d_name);
			if (ffs_tree_walk(root, child, tree, err, errlen) != 0) {
				closedir(d);
				return -1;
			}
		}
		closedir(d);
	}
	return 0;
}

int
pm_ffs_tree_snapshot(const char *root, PmFfsTree *tree, char *err,
    size_t errlen)
{
	size_t i, j;

	memset(tree, 0, sizeof *tree);
	if (root == NULL || root[0] == '\0') {
		snprintf(err, errlen, "Weryfikacja FFS: brak katalogu źródłowego");
		return -1;
	}
	if (ffs_tree_walk(root, "", tree, err, errlen) != 0) {
		pm_ffs_tree_free(tree);
		return -1;
	}
	if (tree->count > 1)
		qsort(tree->items, tree->count, sizeof *tree->items,
		    ffs_tree_entry_cmp);
	for (i = 0; i < tree->count; i++) {
		if (tree->items[i].nlink <= 1)
			continue;
		for (j = 0; j < i; j++) {
			if (tree->items[j].nlink > 1 &&
			    tree->items[j].dev == tree->items[i].dev &&
			    tree->items[j].ino == tree->items[i].ino) {
				tree->items[i].hardlink_ref =
				    strdup(tree->items[j].relpath);
				if (tree->items[i].hardlink_ref == NULL) {
					pm_ffs_tree_free(tree);
					snprintf(err, errlen,
					    "Weryfikacja FFS: brak pamięci");
					return -1;
				}
				break;
			}
		}
	}
	return 0;
}

int
pm_ffs_tree_compare(const PmFfsTree *before, const PmFfsTree *after,
    char *err, size_t errlen)
{
	size_t i;

	if (before == NULL || after == NULL) {
		snprintf(err, errlen, "Weryfikacja FFS: brak migawki drzewa");
		return -1;
	}
	if (before->count != after->count) {
		snprintf(err, errlen,
		    "Weryfikacja FFS: niezgodna liczba obiektów "
		    "(przed=%zu, po=%zu)", before->count, after->count);
		return -1;
	}
	for (i = 0; i < before->count; i++) {
		const PmFfsTreeEntry *a = &before->items[i];
		const PmFfsTreeEntry *b = &after->items[i];
		int is_root = strcmp(a->relpath, ".") == 0;

		if (strcmp(a->relpath, b->relpath) != 0) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodna hierarchia "
			    "(oczekiwano '%s', wykryto '%s')",
			    a->relpath, b->relpath);
			return -1;
		}
		if (a->mode != b->mode) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodny typ/uprawnienia dla "
			    "'%s' (0%o != 0%o)", a->relpath,
			    (unsigned int)a->mode, (unsigned int)b->mode);
			return -1;
		}
		if (a->uid != b->uid || a->gid != b->gid) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodny właściciel dla '%s' "
			    "(%u:%u != %u:%u)", a->relpath,
			    (unsigned int)a->uid, (unsigned int)a->gid,
			    (unsigned int)b->uid, (unsigned int)b->gid);
			return -1;
		}
		if (a->flags != b->flags) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodne flagi BSD dla '%s' "
			    "(0x%x != 0x%x)", a->relpath,
			    (unsigned int)a->flags, (unsigned int)b->flags);
			return -1;
		}
		if (a->rdev != b->rdev) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodny węzeł specjalny '%s'",
			    a->relpath);
			return -1;
		}
		if (a->size != b->size) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodny rozmiar '%s' "
			    "(%llu != %llu)", a->relpath,
			    (unsigned long long)a->size,
			    (unsigned long long)b->size);
			return -1;
		}
		if (!is_root && a->mtime_sec != b->mtime_sec) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodny mtime dla '%s' "
			    "(%lld != %lld)", a->relpath,
			    (long long)a->mtime_sec, (long long)b->mtime_sec);
			return -1;
		}
		if (a->nlink != b->nlink) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodna liczba dowiązań "
			    "twardych dla '%s' (%u != %u)", a->relpath,
			    (unsigned int)a->nlink, (unsigned int)b->nlink);
			return -1;
		}
		if ((a->hardlink_ref == NULL) != (b->hardlink_ref == NULL) ||
		    (a->hardlink_ref != NULL &&
		    strcmp(a->hardlink_ref, b->hardlink_ref) != 0)) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodna topologia dowiązań "
			    "twardych dla '%s'", a->relpath);
			return -1;
		}
		if ((a->link_target == NULL) != (b->link_target == NULL) ||
		    (a->link_target != NULL &&
		    strcmp(a->link_target, b->link_target) != 0)) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodny cel symlinku '%s'",
			    a->relpath);
			return -1;
		}
		if (a->has_sha256 != b->has_sha256 ||
		    (a->has_sha256 && memcmp(a->sha256, b->sha256, 32) != 0)) {
			snprintf(err, errlen,
			    "Weryfikacja FFS: niezgodny SHA-256 pliku '%s'",
			    a->relpath);
			return -1;
		}
	}
	return 0;
}

int
pm_ffs_tree_restore_symlink_times(const char *root, const PmFfsTree *before,
    char *err, size_t errlen)
{
	size_t i;

	if (root == NULL || root[0] == '\0' || before == NULL) {
		snprintf(err, errlen,
		    "SHRINK FFS: brak parametrów przywracania czasów symlinków");
		return -1;
	}
	for (i = 0; i < before->count; i++) {
		const PmFfsTreeEntry *e = &before->items[i];
		char full[PATH_MAX];
		struct stat st;
		struct timespec ts[2];

		if (!S_ISLNK(e->mode))
			continue;
		if (e->relpath == NULL || e->relpath[0] == '\0' ||
		    e->relpath[0] == '/' || strcmp(e->relpath, ".") == 0) {
			snprintf(err, errlen,
			    "SHRINK FFS: nieprawidłowa ścieżka symlinku w migawce");
			return -1;
		}
		if (snprintf(full, sizeof full, "%s/%s", root, e->relpath) >=
		    (int)sizeof full) {
			snprintf(err, errlen,
			    "SHRINK FFS: ścieżka symlinku '%s' jest zbyt długa",
			    e->relpath);
			return -1;
		}
		if (lstat(full, &st) != 0) {
			snprintf(err, errlen,
			    "SHRINK FFS: brak odtworzonego symlinku '%s': %s",
			    e->relpath, strerror(errno));
			return -1;
		}
		if (!S_ISLNK(st.st_mode)) {
			snprintf(err, errlen,
			    "SHRINK FFS: obiekt '%s' po restore nie jest symlinkiem",
			    e->relpath);
			return -1;
		}
		ts[0].tv_sec = (time_t)e->atime_sec;
		ts[0].tv_nsec = e->atime_nsec;
		ts[1].tv_sec = (time_t)e->mtime_sec;
		ts[1].tv_nsec = e->mtime_nsec;
		if (utimensat(AT_FDCWD, full, ts, AT_SYMLINK_NOFOLLOW) != 0) {
			snprintf(err, errlen,
			    "SHRINK FFS: nie można przywrócić mtime symlinku '%s': %s",
			    e->relpath, strerror(errno));
			return -1;
		}
	}
	return 0;
}

static int
ffs_restore_output_has_error(const char *out)
{
	static const char *const markers[] = {
		"read error",
		"tape read",
		"resync",
		"checksum",
		"corrupt",
		"missing",
		"premature end",
		"bad block",
		"cannot open",
		"cannot create",
		"write failed",
		"no space left"
	};
	size_t i;

	if (out == NULL || out[0] == '\0')
		return 0;
	for (i = 0; i < sizeof markers / sizeof markers[0]; i++) {
		if (contains_ci(out, markers[i]))
			return 1;
	}
	return 0;
}

static int
ffs_shrink_run_tool_dispatch(const PmFfsShrinkHooks *hooks, char *const argv[],
    const char *cwd, char *out, size_t outlen, char *err, size_t errlen)
{
	if (hooks != NULL && hooks->run_tool != NULL)
		return hooks->run_tool(argv, cwd, out, outlen, err, errlen,
		    hooks->ctx);
	return run_tool_checked_out_cwd(argv, cwd, out, outlen, err, errlen);
}

static const char *
ffs_shrink_stage_state(PmFfsShrinkStage stage)
{
	switch (stage) {
	case PM_FFS_STAGE_DUMP_VERIFIED:
		return "tablica partycji niezmieniona; źródłowy FFS nienaruszony";
	case PM_FFS_STAGE_TABLE_WRITING:
		return "tablica partycji w nieznanym stanie (możliwy częściowy zapis); "
		    "newfs nieuruchomiony";
	case PM_FFS_STAGE_TABLE_WRITTEN:
		return "tablica partycji zapisana; newfs nieuruchomiony";
	case PM_FFS_STAGE_NEWFS_STARTED:
		return "newfs rozpoczęty; stan nowego FFS niepewny (możliwy częściowy zapis)";
	case PM_FFS_STAGE_NEWFS_DONE:
		return "newfs zakończony pomyślnie; pusty FFS utworzony, restore nieuruchomiony";
	case PM_FFS_STAGE_RESTORE_STARTED:
		return "restore rozpoczęty, ale nieukończony; stan odtworzonych danych częściowy lub niepewny";
	case PM_FFS_STAGE_RESTORED:
		return "odtwarzanie zakończone, ale weryfikacja integralności/SHA-256 nie powiodła się";
	case PM_FFS_STAGE_VERIFIED:
		return "pełna weryfikacja danych zakończona pomyślnie, ale ponowny odczyt granic nie powiódł się";
	default:
		return "operacja przerwana przed pełną weryfikacją";
	}
}

static void
ffs_shrink_preserve_on_error(PmFfsShrinkCtx *ctx, const PmFfsShrinkHooks *hooks,
    const char *orig_err, char *err, size_t errlen)
{
	char saved[256];
	char uerr[128];

	if (ctx == NULL || !ctx->active)
		return;
	if (ctx->mounted_tmp) {
		char *uargv[] = { (char *)"/sbin/umount", ctx->mntdir, NULL };

		(void)ffs_shrink_run_tool_dispatch(hooks, uargv, NULL, NULL, 0,
		    uerr, sizeof uerr);
		ctx->mounted_tmp = 0;
	}
	if (ctx->mntdir[0] != '\0')
		(void)rmdir(ctx->mntdir);
	strlcpy(saved, orig_err != NULL && orig_err[0] != '\0' ?
	    orig_err : "błąd operacji", sizeof saved);
	snprintf(err, errlen,
	    "SHRINK FFS nie powiódł się (%s); stan: %s; "
	    "brak automatycznego cofania — zweryfikowana kopia dump "
	    "zachowana w %s",
	    saved, ffs_shrink_stage_state(ctx->stage), ctx->dump_path);
}

static void
ffs_shrink_cleanup_on_success(PmFfsShrinkCtx *ctx)
{
	if (ctx == NULL)
		return;
	if (ctx->mntdir[0] != '\0')
		(void)rmdir(ctx->mntdir);
	if (ctx->dump_path[0] != '\0')
		(void)unlink(ctx->dump_path);
	if (ctx->info_path[0] != '\0')
		(void)unlink(ctx->info_path);
	if (ctx->work_dir[0] != '\0')
		(void)rmdir(ctx->work_dir);
	pm_ffs_tree_free(&ctx->before_snap);
	ctx->active = 0;
}

static void
ffs_shrink_cleanup_pre_destructive(PmFfsShrinkCtx *ctx,
    const PmFfsShrinkHooks *hooks)
{
	char uerr[128];

	if (ctx == NULL)
		return;
	if (ctx->mounted_tmp) {
		char *uargv[] = { (char *)"/sbin/umount", ctx->mntdir, NULL };

		(void)ffs_shrink_run_tool_dispatch(hooks, uargv, NULL, NULL, 0,
		    uerr, sizeof uerr);
		ctx->mounted_tmp = 0;
	}
	ffs_shrink_cleanup_on_success(ctx);
}

static int
ffs_shrink_write_info(const PmFfsShrinkCtx *ctx, char *err, size_t errlen)
{
	int fd;
	char buf[1024];
	int n;

	fd = open(ctx->info_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, 0600);
	if (fd < 0) {
		snprintf(err, errlen,
		    "SHRINK FFS: nie można zapisać metadanych kopii: %s",
		    strerror(errno));
		return -1;
	}
	n = snprintf(buf, sizeof buf,
	    "OPENPARTED FFS RECOVERY INFO\n"
	    "dump=%s\n"
	    "dump_sha256=%s\n"
	    "ffs_version=%d\n"
	    "before_bytes=%llu\n"
	    "target_bytes=%llu\n"
	    "entries=%zu\n"
	    "recovery_hint=newfs -O %d %s && mount -o nodev,nosuid %s /mnt && "
	    "(cd /mnt && restore -r -f %s) && umount /mnt && fsck_ffs -fn %s\n",
	    ctx->dump_path, ctx->dump_sha, ctx->ffs2 ? 2 : 1,
	    (unsigned long long)ctx->before_bytes,
	    (unsigned long long)ctx->target_bytes, ctx->before_snap.count,
	    ctx->ffs2 ? 2 : 1, ctx->partpath, ctx->blockpath, ctx->dump_path,
	    ctx->partpath);
	if (n < 0 || (size_t)n >= sizeof buf ||
	    write(fd, buf, (size_t)n) != n || fsync(fd) != 0) {
		snprintf(err, errlen,
		    "SHRINK FFS: błąd trwałego zapisu metadanych kopii: %s",
		    strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

/*
 * Etap przygotowania (przed jakąkolwiek zmianą destrukcyjną):
 *   1. trwały katalog kopii poza /tmp i mfs z wymaganym miejscem,
 *   2. montaż RO źródła i migawka drzewa (SHA-256 + pełne metadane),
 *   3. dump -0 -a + fsync pliku i katalogu + pełny odczyt SHA-256 kopii,
 *   4. weryfikacja katalogu kopii przez restore -t.
 */
static int
ffs_shrink_prepare_ctx(PmFfsShrinkCtx *ctx, const char *bdir,
    const PmDisk *disk, const PmPartition *part, const char *partpath,
    const char *blockpath, int ffs2, uint64_t before_bytes,
    uint64_t target_bytes, uint64_t used_bytes, const PmFfsShrinkHooks *hooks,
    char *err, size_t errlen)
{
	uint64_t need_bytes, need_tmp, avail_b = 0;
	int same_disk = 0;
	struct stat dst;
	unsigned char digest[32];
	char clean_bdir[PM_TEXT_LEN];
	char *argv[8];
	size_t blen;

	memset(ctx, 0, sizeof *ctx);
	ctx->ffs2 = ffs2;
	ctx->before_bytes = before_bytes;
	ctx->target_bytes = target_bytes;
	strlcpy(ctx->partpath, partpath, sizeof ctx->partpath);
	strlcpy(ctx->blockpath, blockpath, sizeof ctx->blockpath);

	need_bytes = (used_bytes / 4) * 5 + 4ULL * 1024 * 1024;
	if (need_bytes < 8ULL * 1024 * 1024)
		need_bytes = 8ULL * 1024 * 1024;
	need_tmp = (used_bytes / 2) * 3 + 16ULL * 1024 * 1024;
	if (target_bytes < need_bytes) {
		snprintf(err, errlen,
		    "SHRINK FFS: cel (%llu B) zbyt mały dla danych (%llu B) "
		    "i narzutu FFS (wymagane >= %llu B)",
		    (unsigned long long)target_bytes,
		    (unsigned long long)used_bytes,
		    (unsigned long long)need_bytes);
		return -1;
	}
	if (pm_ffs_shrink_validate_backup_dir(bdir, disk, part, need_tmp,
	    &avail_b, &same_disk, err, errlen) != 0)
		return -1;
	strlcpy(clean_bdir, bdir, sizeof clean_bdir);
	blen = strlen(clean_bdir);
	while (blen > 1 && clean_bdir[blen - 1] == '/')
		clean_bdir[--blen] = '\0';
	{
		char resolved_bdir[PATH_MAX], wresolved[PATH_MAX];
		char wname[32], d1[PM_NAME_LEN], l1[4], d2[PM_NAME_LEN], l2[4];
		struct stat bst_dir, bst_dev, wst;
		struct statfs bsfs, wsfs;
		struct statvfs bsvfs;
		uint64_t pinned_avail;
		int bdir_fd, wfd, attempt, created = 0;

		if (realpath(clean_bdir, resolved_bdir) == NULL) {
			snprintf(err, errlen,
			    "SHRINK FFS: nie można utworzyć katalogu kopii: %s",
			    strerror(errno));
			return -1;
		}
		if (strcmp(resolved_bdir, "/tmp") == 0 ||
		    strncmp(resolved_bdir, "/tmp/", 5) == 0 ||
		    strcmp(resolved_bdir, "/var/tmp") == 0 ||
		    strncmp(resolved_bdir, "/var/tmp/", 9) == 0) {
			snprintf(err, errlen,
			    "SHRINK FFS: katalog kopii (%s) prowadzi przez "
			    "dowiązanie do katalogu tymczasowego (%s); "
			    "wybierz trwały katalog poza /tmp i /var/tmp",
			    clean_bdir, resolved_bdir);
			return -1;
		}
		/*
		 * Przypinamy deskryptor kanonicznego katalogu z O_NOFOLLOW,
		 * powtarzamy kontrole na deskryptorze (fstat/fstatfs/fstatvfs)
		 * i tworzymy katalog roboczy przez mkdirat(bdir_fd, ...),
		 * eliminując okno TOCTOU podmiany symlinku przed utworzeniem.
		 */
		bdir_fd = open(resolved_bdir,
		    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (bdir_fd < 0) {
			if (errno == ELOOP)
				snprintf(err, errlen,
				    "SHRINK FFS: ścieżka katalogu kopii "
				    "zmieniła się w trakcie walidacji (%s); "
				    "przerwano przed zmianami", clean_bdir);
			else
				snprintf(err, errlen,
				    "SHRINK FFS: nie można utworzyć katalogu "
				    "kopii: %s", strerror(errno));
			return -1;
		}
		if (fstat(bdir_fd, &bst_dir) != 0 || !S_ISDIR(bst_dir.st_mode) ||
		    fstatfs(bdir_fd, &bsfs) != 0 ||
		    fstatvfs(bdir_fd, &bsvfs) != 0) {
			int saved_e = errno;

			close(bdir_fd);
			snprintf(err, errlen,
			    "SHRINK FFS: nie można sprawdzić systemu plików "
			    "%s: %s", clean_bdir, strerror(saved_e));
			return -1;
		}
		if (strcasecmp(bsfs.f_fstypename, "mfs") == 0 ||
		    strcasecmp(bsfs.f_fstypename, "tmpfs") == 0 ||
		    strcasecmp(bsfs.f_fstypename, "procfs") == 0 ||
		    strcasecmp(bsfs.f_fstypename, "kernfs") == 0 ||
		    strcasecmp(bsfs.f_fstypename, "fdesc") == 0 ||
		    strcasecmp(bsfs.f_fstypename, "cd9660") == 0) {
			close(bdir_fd);
			snprintf(err, errlen,
			    "SHRINK FFS: katalog kopii (%s) leży na ulotnym "
			    "systemie plików %s; wymagany trwały nośnik",
			    clean_bdir, bsfs.f_fstypename);
			return -1;
		}
		if ((bsfs.f_flags & MNT_RDONLY) != 0) {
			close(bdir_fd);
			snprintf(err, errlen,
			    "SHRINK FFS: katalog kopii (%s) leży na systemie "
			    "plików zamontowanym tylko do odczytu", clean_bdir);
			return -1;
		}
		if (strcmp(bsfs.f_mntonname, "/tmp") == 0 ||
		    strncmp(bsfs.f_mntonname, "/tmp/", 5) == 0 ||
		    strcmp(bsfs.f_mntonname, "/var/tmp") == 0 ||
		    strncmp(bsfs.f_mntonname, "/var/tmp/", 9) == 0) {
			close(bdir_fd);
			snprintf(err, errlen,
			    "SHRINK FFS: ścieżka katalogu kopii zmieniła się "
			    "w trakcie walidacji (%s); przerwano przed "
			    "zmianami", clean_bdir);
			return -1;
		}
		if (blockpath != NULL && blockpath[0] == '/' &&
		    (strcmp(bsfs.f_mntfromname, blockpath) == 0 ||
		    (stat(blockpath, &bst_dev) == 0 &&
		    S_ISBLK(bst_dev.st_mode) &&
		    bst_dev.st_rdev == bst_dir.st_dev) ||
		    (strncmp(bsfs.f_mntfromname, "/dev/", 5) == 0 &&
		    pm_dev_to_disk(bsfs.f_mntfromname, d1, sizeof d1, l1,
		    sizeof l1) == 0 &&
		    pm_dev_to_disk(blockpath, d2, sizeof d2, l2,
		    sizeof l2) == 0 &&
		    strcmp(d1, d2) == 0 && l1[0] == l2[0]))) {
			close(bdir_fd);
			snprintf(err, errlen,
			    "Katalog kopii dump (%s) nie może znajdować się "
			    "na zmniejszanej partycji (%s)",
			    clean_bdir, blockpath);
			return -1;
		}
		pinned_avail = (uint64_t)bsvfs.f_bavail *
		    (uint64_t)bsvfs.f_frsize;
		if (pinned_avail < need_tmp) {
			char have_h[32], need_h[32];

			close(bdir_fd);
			pm_human_iec(pinned_avail, have_h, sizeof have_h);
			pm_human_iec(need_tmp, need_h, sizeof need_h);
			snprintf(err, errlen,
			    "SHRINK FFS: za mało wolnego miejsca w %s na "
			    "bezpieczną kopię dump (%s dostępne, wymagane >= %s)",
			    clean_bdir, have_h, need_h);
			return -1;
		}
		for (attempt = 0; attempt < 64; attempt++) {
			uint32_t r = arc4random();

			snprintf(wname, sizeof wname, "pm-ffs-shrink.%06x",
			    (unsigned int)(r & 0xffffffU));
			if (mkdirat(bdir_fd, wname, 0700) == 0) {
				created = 1;
				break;
			}
			if (errno != EEXIST)
				break;
		}
		if (!created) {
			int saved_e = errno;

			close(bdir_fd);
			snprintf(err, errlen,
			    "SHRINK FFS: nie można utworzyć katalogu kopii: %s",
			    strerror(saved_e));
			return -1;
		}
		if (snprintf(ctx->work_dir, sizeof ctx->work_dir, "%s/%s",
		    resolved_bdir, wname) >= (int)sizeof ctx->work_dir) {
			(void)unlinkat(bdir_fd, wname, AT_REMOVEDIR);
			close(bdir_fd);
			ctx->work_dir[0] = '\0';
			snprintf(err, errlen,
			    "SHRINK FFS: nie można utworzyć katalogu kopii: %s",
			    strerror(ENAMETOOLONG));
			return -1;
		}
		wfd = open(ctx->work_dir,
		    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (wfd < 0 || fstat(wfd, &wst) != 0 || !S_ISDIR(wst.st_mode) ||
		    wst.st_dev != bst_dir.st_dev || wst.st_uid != geteuid() ||
		    (wst.st_mode & 0777) != 0700 ||
		    fstatfs(wfd, &wsfs) != 0 ||
		    memcmp(&wsfs.f_fsid, &bsfs.f_fsid, sizeof wsfs.f_fsid) != 0 ||
		    realpath(ctx->work_dir, wresolved) == NULL ||
		    strcmp(wresolved, ctx->work_dir) != 0) {
			if (wfd >= 0)
				close(wfd);
			(void)unlinkat(bdir_fd, wname, AT_REMOVEDIR);
			close(bdir_fd);
			ctx->work_dir[0] = '\0';
			snprintf(err, errlen,
			    "SHRINK FFS: ścieżka katalogu kopii zmieniła się "
			    "w trakcie walidacji (%s); przerwano przed "
			    "zmianami", clean_bdir);
			return -1;
		}
		close(wfd);
		close(bdir_fd);
	}
	snprintf(ctx->mntdir, sizeof ctx->mntdir, "%s/mnt", ctx->work_dir);
	snprintf(ctx->dump_path, sizeof ctx->dump_path, "%s/backup.dump",
	    ctx->work_dir);
	snprintf(ctx->info_path, sizeof ctx->info_path, "%s/backup.info",
	    ctx->work_dir);
	if (mkdir(ctx->mntdir, 0700) != 0) {
		snprintf(err, errlen,
		    "SHRINK FFS: nie można utworzyć punktu montowania: %s",
		    strerror(errno));
		goto pre_fail;
	}

	/* 1. Montaż źródłowego FFS wyłącznie do odczytu i migawka SHA-256. */
	argv[0] = (char *)"/sbin/mount";
	argv[1] = (char *)"-r";
	argv[2] = (char *)"-o";
	argv[3] = (char *)"nodev,nosuid,noexec";
	argv[4] = ctx->blockpath;
	argv[5] = ctx->mntdir;
	argv[6] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		goto pre_fail;
	ctx->mounted_tmp = 1;
	if (pm_ffs_tree_snapshot(ctx->mntdir, &ctx->before_snap, err,
	    errlen) != 0)
		goto pre_fail;
	argv[0] = (char *)"/sbin/umount";
	argv[1] = ctx->mntdir;
	argv[2] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		goto pre_fail;
	ctx->mounted_tmp = 0;

	/* 2. Utworzenie kopii dump i trwały zapis na nośniku (fsync). */
	argv[0] = (char *)"/sbin/dump";
	argv[1] = (char *)"-0";
	argv[2] = (char *)"-a";
	argv[3] = (char *)"-f";
	argv[4] = ctx->dump_path;
	argv[5] = ctx->partpath;
	argv[6] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0 ||
	    stat(ctx->dump_path, &dst) != 0 || dst.st_size == 0) {
		if (err[0] == '\0')
			snprintf(err, errlen,
			    "SHRINK FFS: utworzenie kopii dump nie powiodło się");
		goto pre_fail;
	}
	if (ffs_fsync_path(ctx->dump_path, 0) != 0 ||
	    ffs_fsync_path(ctx->work_dir, 1) != 0) {
		snprintf(err, errlen,
		    "SHRINK FFS: fsync kopii dump nie powiódł się: %s",
		    strerror(errno));
		goto pre_fail;
	}
	/* Pełny odczyt zapisanej kopii z nośnika + obliczenie SHA-256. */
	if (ffs_sha256_file(ctx->dump_path, digest, err, errlen) != 0)
		goto pre_fail;
	pm_sha256_hex(digest, ctx->dump_sha, sizeof ctx->dump_sha);

	/* 3. Weryfikacja struktury archiwum dump (restore -t). */
	argv[0] = (char *)"/sbin/restore";
	argv[1] = (char *)"-t";
	argv[2] = (char *)"-f";
	argv[3] = ctx->dump_path;
	argv[4] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		goto pre_fail;
	if (ffs_shrink_write_info(ctx, err, errlen) != 0 ||
	    ffs_fsync_path(ctx->work_dir, 1) != 0)
		goto pre_fail;

	ctx->active = 1;
	ctx->stage = PM_FFS_STAGE_DUMP_VERIFIED;
	(void)same_disk;
	return 0;

pre_fail:
	ffs_shrink_cleanup_pre_destructive(ctx, hooks);
	return -1;
}

/*
 * Etap po zapisaniu zmniejszonych granic tablicy partycji:
 *   1. newfs -O <1|2>
 *   2. mount + restore -r (BEZ -y!) + wykrycie błędów w wyjściu
 *   3. umount + niezależne fsck_ffs -fn + kontrola rozmiaru FFS
 *   4. ponowny montaż RO + pełna weryfikacja drzewa (SHA-256 + metadane)
 * Kopia dump NIE jest usuwana tutaj — dopiero po końcowym pm_verify_reload().
 */
static int
ffs_shrink_restore_and_verify_ctx(PmFfsShrinkCtx *ctx,
    const PmFfsShrinkHooks *hooks, uint64_t *after_out, char *err,
    size_t errlen)
{
	char fver[4], symtab[600], rout[2048] = "";
	char *argv[8];
	uint64_t ffs_after = 0;
	PmFfsTree after_snap;

	memset(&after_snap, 0, sizeof after_snap);
	snprintf(fver, sizeof fver, "%d", ctx->ffs2 ? 2 : 1);
	snprintf(symtab, sizeof symtab, "%s/restoresymtable", ctx->mntdir);

	/* 1. newfs — ustawiamy NEWFS_STARTED przed startem zapisu na partycji */
	argv[0] = (char *)"/sbin/newfs";
	argv[1] = (char *)"-O";
	argv[2] = fver;
	argv[3] = ctx->partpath;
	argv[4] = NULL;
	ctx->stage = PM_FFS_STAGE_NEWFS_STARTED;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		return -1;
	ctx->stage = PM_FFS_STAGE_NEWFS_DONE;

	/* 2. mount RW + restore -r (bez -y, aby nie akceptować błędów odczytu) */
	argv[0] = (char *)"/sbin/mount";
	argv[1] = (char *)"-o";
	argv[2] = (char *)"nodev,nosuid";
	argv[3] = ctx->blockpath;
	argv[4] = ctx->mntdir;
	argv[5] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		return -1;
	ctx->mounted_tmp = 1;

	argv[0] = (char *)"/sbin/restore";
	argv[1] = (char *)"-r";
	argv[2] = (char *)"-f";
	argv[3] = ctx->dump_path;
	argv[4] = NULL;
	ctx->stage = PM_FFS_STAGE_RESTORE_STARTED;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, ctx->mntdir, rout,
	    sizeof rout, err, errlen) != 0)
		return -1;
	if (ffs_restore_output_has_error(rout)) {
		snprintf(err, errlen,
		    "SHRINK FFS: restore zgłosił ostrzeżenie lub błąd odczytu "
		    "mimo kodu wyjścia 0");
		return -1;
	}
	(void)unlink(symtab);

	/*
	 * OpenBSD restore(8) tworzy symlinki przez symlink(2) + lchown +
	 * fchmodat(AT_SYMLINK_NOFOLLOW), ale nie przywraca ich atime/mtime.
	 * Przywracamy dokładne czasy symlinków z migawki przed odmontowaniem,
	 * zachowując pełną weryfikację mtime w pm_ffs_tree_compare().
	 */
	if (pm_ffs_tree_restore_symlink_times(ctx->mntdir, &ctx->before_snap,
	    err, errlen) != 0)
		return -1;

	argv[0] = (char *)"/sbin/umount";
	argv[1] = ctx->mntdir;
	argv[2] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		return -1;
	ctx->mounted_tmp = 0;
	ctx->stage = PM_FFS_STAGE_RESTORED;

	/* 3. Niezależne fsck_ffs -fn i weryfikacja rzeczywistego rozmiaru FFS. */
	argv[0] = (char *)"/sbin/fsck_ffs";
	argv[1] = (char *)"-fn";
	argv[2] = ctx->partpath;
	argv[3] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		return -1;
	if (hooks != NULL && hooks->measure_fs != NULL) {
		if (hooks->measure_fs(&ffs_after, hooks->ctx, err, errlen) != 0)
			return -1;
	} else {
		ffs_after = ffs_size_path(ctx->partpath, ctx->target_bytes);
	}
	if (ffs_after == 0 || ffs_after > ctx->target_bytes ||
	    ffs_after >= ctx->before_bytes) {
		snprintf(err, errlen,
		    "SHRINK FFS: weryfikacja rozmiaru po restore nie powiodła się "
		    "(przed=%llu B, po=%llu B, limit=%llu B)",
		    (unsigned long long)ctx->before_bytes,
		    (unsigned long long)ffs_after,
		    (unsigned long long)ctx->target_bytes);
		return -1;
	}

	/* 4. Ponowny montaż RO i pełne porównanie drzewa (SHA-256 + metadane). */
	argv[0] = (char *)"/sbin/mount";
	argv[1] = (char *)"-r";
	argv[2] = (char *)"-o";
	argv[3] = (char *)"nodev,nosuid,noexec";
	argv[4] = ctx->blockpath;
	argv[5] = ctx->mntdir;
	argv[6] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		return -1;
	ctx->mounted_tmp = 1;
	if (pm_ffs_tree_snapshot(ctx->mntdir, &after_snap, err, errlen) != 0) {
		pm_ffs_tree_free(&after_snap);
		return -1;
	}
	if (pm_ffs_tree_compare(&ctx->before_snap, &after_snap, err,
	    errlen) != 0) {
		pm_ffs_tree_free(&after_snap);
		return -1;
	}
	pm_ffs_tree_free(&after_snap);

	argv[0] = (char *)"/sbin/umount";
	argv[1] = ctx->mntdir;
	argv[2] = NULL;
	if (ffs_shrink_run_tool_dispatch(hooks, argv, NULL, NULL, 0, err,
	    errlen) != 0)
		return -1;
	ctx->mounted_tmp = 0;
	ctx->stage = PM_FFS_STAGE_VERIFIED;
	if (after_out != NULL)
		*after_out = ffs_after;
	return 0;
}

int
pm_ffs_shrink_run_simulated(const char *bdir, const char *partpath,
    const char *blockpath, int ffs2, uint64_t before_bytes,
    uint64_t target_bytes, uint64_t used_bytes,
    const PmFfsShrinkHooks *hooks, char *preserved_dump,
    size_t preserved_len, char *err, size_t errlen)
{
	PmFfsShrinkCtx ctx;
	uint64_t after_bytes = 0;

	if (preserved_dump != NULL && preserved_len > 0)
		preserved_dump[0] = '\0';
	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (ffs_shrink_prepare_ctx(&ctx, bdir, NULL, NULL, partpath, blockpath,
	    ffs2, before_bytes, target_bytes, used_bytes, hooks, err,
	    errlen) != 0)
		return -1;
	ctx.stage = PM_FFS_STAGE_TABLE_WRITING;
	if (hooks != NULL && hooks->write_table != NULL) {
		if (hooks->write_table(hooks->ctx, err, errlen) != 0)
			goto fail;
	}
	ctx.stage = PM_FFS_STAGE_TABLE_WRITTEN;
	if (ffs_shrink_restore_and_verify_ctx(&ctx, hooks, &after_bytes, err,
	    errlen) != 0)
		goto fail;
	if (hooks != NULL && hooks->verify_reload != NULL) {
		if (hooks->verify_reload(hooks->ctx, err, errlen) != 0)
			goto fail;
	}
	ffs_shrink_cleanup_on_success(&ctx);
	return 0;

fail:
	if (preserved_dump != NULL && preserved_len > 0)
		strlcpy(preserved_dump, ctx.dump_path, preserved_len);
	ffs_shrink_preserve_on_error(&ctx, hooks, err, err, errlen);
	pm_ffs_tree_free(&ctx.before_snap);
	return -1;
}

int
pm_device_apply(const char *plan_path, int check_only, char *err,
    size_t errlen)
{
	PmDevicePlan dp;
	PmBackendCaps caps;
	PmDisk current, final, reloaded, live;
	PmPartition *part = NULL;
	char dir[PATH_MAX], base[NAME_MAX + 1];
	char raw[64], partpath[64];
	char where[128];
	char letters[PM_MAX_OPS];
	char refresh_note[256];
	char kernel_diag[384];
	char blocksbuf[32];
	char ssbuf[16];
	char startbuf[32];
	uint64_t fs_size_bytes[PM_MAX_OPS];
	uint64_t ffs_before, ffs_after;
	char ffs_result[256] = "";
	struct FsMountGuard mount_guard;
	uid_t owner;
	struct stat st;
	dev_t node_rdev = 0;
	char *tool_argv[16];
	char blockpath[64];
	PmFfsShrinkCtx ffs_shrink;
	uint64_t ffs_shrink_after = 0;
	int mounted, fd = -1, rc = -1, fail_rc = 6, refresh_rc = 0;
	int has_format = 0, started_written = 0;
	size_t i;

	memset(&ffs_shrink, 0, sizeof ffs_shrink);
	memset(&current, 0, sizeof current);
	memset(&final, 0, sizeof final);
	memset(&reloaded, 0, sizeof reloaded);
	memset(&live, 0, sizeof live);
	memset(letters, 0, sizeof letters);
	memset(fs_size_bytes, 0, sizeof fs_size_bytes);
	refresh_note[0] = '\0';
	apply_partial = 0;
	apply_partial_note = NULL;
	snprintf(apply_stage, sizeof apply_stage, "walidacja planu");
	if (check_plan_security(plan_path, dir, sizeof dir, base,
	    sizeof base, &owner, err, errlen) != 0)
		return 2;
	/*
	 * Znacznik musi powstać PRZED jakimkolwiek otwarciem urządzenia.
	 * Jeśli GUI go nie znajdzie po braku wyniku, wie, że backend nie
	 * wystartował i nie ma potrzeby odświeżania stanu dysku.
	 */
	if (!check_only) {
		if (write_started(plan_path, owner, err, errlen) != 0)
			return 2;
		started_written = 1;
	}
	if (pm_plan_load(plan_path, &dp, err, errlen) != 0) {
		if (!check_only)
			(void)write_result(plan_path, owner, 0, err);
		return 2;
	}
	if (!pm_device_name_valid(dp.device)) {
		snprintf(err, errlen, "Nieprawidłowa nazwa urządzenia");
		if (!check_only)
			(void)write_result(plan_path, owner, 0, err);
		return 2;
	}
	if (pm_device_raw_path(dp.device, raw, sizeof raw) != 0 ||
	    stat(raw, &st) != 0 || !S_ISCHR(st.st_mode)) {
		snprintf(err, errlen,
		    "Urządzenie %s nie jest surowym urządzeniem znakowym",
		    dp.device);
		if (!check_only)
			(void)write_result(plan_path, owner, 0, err);
		return 2;
	}
	/*
	 * Zachowujemy rdev węzła, aby po otwarciu deskryptora potwierdzić,
	 * że to nadal ten sam węzeł (K-02). Samo otwarcie wiąże deskryptor
	 * z konkretnym urządzeniem, więc późniejsza podmiana nazwy nie
	 * przekieruje zapisu.
	 */
	node_rdev = st.st_rdev;
	/*
	 * Tryb --check działa także bez uprawnień root, więc nie może
	 * wczytać modelu i sprawdzić, której partycji dotyczy plan.
	 * Dlatego w --check każdy mount na dysku jest konserwatywną
	 * odmową. Rzeczywisty zapis (root) sprawdza mounty per partycja
	 * po wczytaniu modelu — patrz collect_model_mounts().
	 */
	if (check_only) {
		mounted = pm_device_mounted(dp.device, where, sizeof where);
		if (mounted < 0) {
			snprintf(err, errlen, "Nie można odczytać listy mountów");
			return 2;
		}
		if (mounted) {
			snprintf(err, errlen,
			    "Dysk %s ma zamontowaną partycję (%s). "
			    "Zamontowane partycje blokują operacje na "
			    "tablicy do czasu odmontowania.",
			    dp.device, where);
			return 4;
		}
	}
	if (check_only) {
		if (geteuid() == 0) {
			char fp[17];
			int cfd;

			if (pm_device_load(dp.device, &current, err,
			    errlen) != 0 || !current.write_allowed) {
				if (err[0] == '\0')
					snprintf(err, errlen,
					    "Niepełny odczyt urządzenia — zapis zablokowany");
				pm_disk_free(&current);
				return 5;
			}
			if (current.size != dp.size ||
			    current.sector_size != dp.sector_size ||
			    current.scheme != dp.scheme ||
			    current.total_sectors != dp.total_sectors) {
				snprintf(err, errlen,
				    "Urządzenie zmieniło się od przygotowania planu");
				pm_disk_free(&current);
				return 5;
			}
			snprintf(fp, sizeof fp, "%016llx",
			    (unsigned long long)pm_disk_fingerprint(&current));
			if (strcmp(fp, dp.fingerprint) != 0) {
				snprintf(err, errlen,
				    "Odcisk tablicy partycji nie odpowiada planowi");
				pm_disk_free(&current);
				return 5;
			}
			pm_backend_caps_probe(&caps);
			caps.device_backend = 1;
			caps.device_writable = 1;
			caps.image_backend = 0;
			if (pm_plan_validate(&current, &dp.plan, &caps, err,
			    errlen) != 0) {
				pm_disk_free(&current);
				return 5;
			}
			/*
			 * Pełna kontrola obejmuje tożsamość nośnika i geometrię
			 * odczytane z tego samego deskryptora, na którym
			 * później wykonywany byłby zapis (K-02).
			 */
			cfd = open(raw, O_RDONLY | O_CLOEXEC);
			if (cfd < 0) {
				snprintf(err, errlen,
				    "Nie można otworzyć %s do weryfikacji: %s",
				    raw, strerror(errno));
				pm_disk_free(&current);
				return 5;
			}
			if (verify_device_fd(cfd, &dp, &current, node_rdev,
			    err, errlen) != 0) {
				close(cfd);
				pm_disk_free(&current);
				return 5;
			}
			close(cfd);
			pm_disk_free(&current);
			printf("PMCHECK full=ok device=%s size=%llu scheme=%d "
			    "identity=%s\n", dp.device,
			    (unsigned long long)dp.size, (int)dp.scheme,
			    dp.identity_source);
			printf("PMCHECK auth=required (doas + tty)\n");
			return 0;
		}
		/*
		 * Bez root nie da się odczytać tablicy ani tożsamości
		 * nośnika. To wyłącznie kontrola wstępna (składnia planu,
		 * istnienie urządzenia, mounty) - nie wolno jej ogłaszać
		 * jako pełnego bezpieczeństwa (S-01).
		 */
		printf("PMCHECK precheck=ok full=no reason=no-root\n");
		printf("PMCHECK auth=required (doas + tty)\n");
		printf("PMCHECK note=kontrola wstepna: plan, urzadzenie i "
		    "mounty; pelna walidacja wymaga doas\n");
		return 0;
	}
	if (geteuid() != 0) {
		snprintf(err, errlen,
		    "Zapis wymaga uprawnień root — uruchom pm-device-backend "
		    "przez doas. Nie obchodzono uprawnień.");
		return 3;
	}
	if (pm_device_load(dp.device, &current, err, errlen) != 0 ||
	    !current.write_allowed) {
		if (err[0] == '\0')
			snprintf(err, errlen,
			    "Niepełny odczyt urządzenia — zapis zablokowany");
		(void)write_result(plan_path, owner, 0, err);
		return 5;
	}
	if (collect_model_mounts(&current, err, errlen) != 0) {
		pm_disk_free(&current);
		(void)write_result(plan_path, owner, 0, err);
		return 4;
	}
	if (current.size != dp.size ||
	    current.sector_size != dp.sector_size ||
	    current.scheme != dp.scheme ||
	    current.total_sectors != dp.total_sectors) {
		snprintf(err, errlen,
		    "Urządzenie zmieniło się od przygotowania planu "
		    "(rozmiar/sektory/schemat)");
		pm_disk_free(&current);
		(void)write_result(plan_path, owner, 0, err);
		return 5;
	}
	{
		char fp[17];

		snprintf(fp, sizeof fp, "%016llx",
		    (unsigned long long)pm_disk_fingerprint(&current));
		if (strcmp(fp, dp.fingerprint) != 0) {
			snprintf(err, errlen,
			    "Odcisk tablicy partycji nie odpowiada planowi — "
			    "urządzenie zmieniło się lub plan jest nieaktualny");
			pm_disk_free(&current);
			(void)write_result(plan_path, owner, 0, err);
			return 5;
		}
	}
	pm_backend_caps_probe(&caps);
	caps.device_backend = 1;
	caps.device_writable = 1;
	caps.image_backend = 0;
	if (pm_plan_validate(&current, &dp.plan, &caps, err, errlen) != 0) {
		pm_disk_free(&current);
		(void)write_result(plan_path, owner, 0, err);
		return 5;
	}
	if (pm_disk_clone(&final, &current) != 0) {
		snprintf(err, errlen, "Brak pamięci");
		pm_disk_free(&current);
		(void)write_result(plan_path, owner, 0, err);
		return 5;
	}
	/*
	 * Ponowne sprawdzenie tuż przed O_RDWR: mount mógł pojawić się
	 * w trakcie walidacji. Sprawdzamy plan per partycja, a nie cały
	 * dysk, aby nie blokować niezamontowanego celu.
	 */
	if (collect_model_mounts(&current, err, errlen) != 0 ||
	    pm_plan_mount_conflict(&current, &dp.plan, err, errlen) != 0) {
		pm_disk_free(&current);
		pm_disk_free(&final);
		(void)write_result(plan_path, owner, 0, err);
		return 4;
	}
	snprintf(apply_stage, sizeof apply_stage,
	    "otwarcie urządzenia i weryfikacja tożsamości");
	fd = open(raw, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		snprintf(err, errlen, "Nie można otworzyć %s do zapisu: %s",
		    raw, strerror(errno));
		pm_disk_free(&current);
		pm_disk_free(&final);
		(void)write_result(plan_path, owner, 0, err);
		return 6;
	}
	/*
	 * K-02: od tej chwili wszystkie zapisy idą przez TEN deskryptor.
	 * Weryfikujemy na nim tożsamość nośnika i geometrię jądra, więc
	 * podmiana nazwy urządzenia między walidacją a zapisem nie
	 * przekieruje operacji na inny dysk.
	 */
	if (verify_device_fd(fd, &dp, &current, node_rdev, err, errlen) != 0) {
		close(fd);
		pm_disk_free(&current);
		pm_disk_free(&final);
		(void)write_result(plan_path, owner, 0, err);
		return 5;
	}
	/* Mount mógł pojawić się po otwarciu deskryptora. */
	if (collect_model_mounts(&current, err, errlen) != 0 ||
	    pm_plan_mount_conflict(&current, &dp.plan, err, errlen) != 0) {
		close(fd);
		pm_disk_free(&current);
		pm_disk_free(&final);
		(void)write_result(plan_path, owner, 0, err);
		return 4;
	}
	/* Bind original slots and GUIDs before DELETE, MOVE or reuse of a slot. */
	if (current.scheme == PM_SCHEME_GPT &&
	    pm_image_gpt_metadata_fd(fd, &current, &final, err, errlen) != 0) {
		close(fd);
		pm_disk_free(&current);
		pm_disk_free(&final);
		(void)write_result(plan_path, owner, 0, err);
		return 5;
	}
	for (i = 0; i < dp.plan.count; i++) {
		if (pm_op_apply_model(&final, &dp.plan.ops[i], err,
		    errlen) != 0) {
			pm_disk_free(&current);
			pm_disk_free(&final);
			(void)write_result(plan_path, owner, 0, err);
			close(fd);
			return 5;
		}
	}
	if (pm_disk_validate(&final, err, errlen) != 0) {
		pm_disk_free(&current);
		pm_disk_free(&final);
		(void)write_result(plan_path, owner, 0, err);
		close(fd);
		return 5;
	}
	for (i = 0; i < dp.plan.count; i++) {
		const PmOperation *go = &dp.plan.ops[i];
		PmPartition *old = NULL, *np = NULL;
		char gletter = '\0';

		if (!((go->kind == PM_OP_RESIZE && go->grow_fs) ||
		    go->kind == PM_OP_GROWFS))
			continue;
		(void)find_part(current.parts, current.part_count,
		    go->target_id, &old);
		(void)find_part(final.parts, final.part_count,
		    go->target_id, &np);
		if (old == NULL || np == NULL || np->size <= old->size)
			continue;
		if (strcasecmp(old->fs, "ufs1") != 0 &&
		    strcasecmp(old->fs, "ufs2") != 0)
			continue;
		snprintf(apply_stage, sizeof apply_stage,
		    "walidacja superbloku UFS przed zapisem tablicy");
		if (pm_device_resolve_letter(&current, old, &gletter,
		    err, errlen) != 0 ||
		    pm_device_part_path(dp.device, gletter, partpath,
		    sizeof partpath) != 0 ||
		    pm_external_grow_check(partpath, old->fs, np->size, 0,
		    err, errlen) != 0) {
			pm_disk_free(&current);
			pm_disk_free(&final);
			(void)write_result(plan_path, owner, 0, err);
			close(fd);
			return 5;
		}
	}
	{
		int left_resize = pm_plan_has_left_resize(&current, &dp.plan);

		if (pm_plan_has_data_move(&dp.plan) || left_resize) {
			int moved = 0;

			snprintf(apply_stage, sizeof apply_stage,
			    left_resize ?
			    "RESIZE w lewo — etap 1/2: przenoszenie i weryfikacja danych (MOVE)" :
			    "kopiowanie i weryfikacja danych partycji (MOVE)");
			apply_partial = 1;
			if (left_resize)
				apply_partial_note =
				    "Stan częściowy: przerwano w etapie 1/2 (MOVE); "
				    "tablica partycji nie została zmieniona, "
				    "etap 2/2 (GROW) nie został uruchomiony";
			if (pm_plan_exec_moves(fd, &current, &dp.plan,
			    device_move_progress, NULL, &moved, err, errlen) != 0) {
				if (left_resize)
					append_note(err, errlen, apply_partial_note);
				close(fd);
				fail_rc = 6;
				goto fail;
			}
			if (left_resize)
				apply_partial_note =
				    "Stan częściowy: etap 1/2 (MOVE — dane przeniesione i zweryfikowane) "
				    "zakończony; przerwano przed ukończeniem zapisu tablicy, "
				    "etap 2/2 (GROW) nie został uruchomiony (brak automatycznego cofania)";
		}
	}
	/* All shrink work happens before the partition table. Failure after
	 * resize starts is partial, even if the table is unchanged. */
	pm_format_set_progress(device_format_progress, NULL);
	pm_tool_set_heartbeat(device_tool_heartbeat, NULL);
	for (i = 0; i < dp.plan.count; i++) {
		const PmOperation *ro = &dp.plan.ops[i];
		PmPartition *old = NULL, *np = NULL;
		char actual[32] = "";
		int bad = 0;
		if (ro->kind != PM_OP_RESIZE) continue;
		(void)find_part(current.parts, current.part_count, ro->target_id, &old);
		(void)find_part(final.parts, final.part_count, ro->target_id, &np);
		if (old == NULL || np == NULL || np->size >= old->size ||
		    pm_is_mbr_extended(old)) continue;
		snprintf(apply_stage, sizeof apply_stage, "sprawdzenie danych / zmniejszanie FS przed tablicą");
		pm_image_probe_fs_fd(fd, old, actual, sizeof actual);
		if (is_ext_fs(old->fs)) {
			if (check_shrink_target(&current, dp.device, raw, old,
			    actual, "ext", partpath, sizeof partpath, err,
			    errlen) != 0) {
				bad = 1;
			} else {
				apply_partial = 1;
				mount_guard.disk = &current; mount_guard.part = old;
				bad = pm_ext_resize_guarded(partpath, np->size, fs_mount_guard, &mount_guard, err, errlen) != 0 ||
				    verify_ext_super(raw, np, old->fs, np->size / 4096, err, errlen) != 0;
			}
		} else if (strcasecmp(old->fs, "NTFS") == 0) {
			if (check_shrink_target(&current, dp.device, raw, old,
			    actual, "NTFS", partpath, sizeof partpath, err,
			    errlen) != 0) {
				bad = 1;
			} else {
				apply_partial = 1;
				mount_guard.disk = &current; mount_guard.part = old;
				bad = pm_ntfs_resize_guarded(partpath, np->size, fs_mount_guard, &mount_guard, err, errlen) != 0;
			}
		} else if (pm_fs_is_fat(old->fs) && strcasecmp(old->fs, "FAT12") != 0) {
			if (check_shrink_target(&current, dp.device, raw, old,
			    actual, "FAT", partpath, sizeof partpath, err,
			    errlen) != 0) {
				bad = 1;
			} else {
				apply_partial = 1;
				mount_guard.disk = &current; mount_guard.part = old;
				bad = pm_fat_resize_guarded(partpath, np->size, fs_mount_guard, &mount_guard, err, errlen) != 0;
			}
		} else if (strcasecmp(old->fs, "ffsv1") == 0) {
			if (check_shrink_target(&current, dp.device, raw, old,
			    actual, "ffsv1", partpath, sizeof partpath, err,
			    errlen) != 0) {
				bad = 1;
			} else {
				uint32_t ss = old->sector_size != 0 ? old->sector_size : 512;
				apply_partial = 1;
				mount_guard.disk = &current; mount_guard.part = old;
				bad = pm_ffsv1_shrink_guarded(partpath, old->size, np->size, ss, 0,
				    fs_mount_guard, &mount_guard, err, errlen) != 0;
				if (!bad)
					pm_format_progress(PM_SHRINK_BOUNDS, 88);
			}
		} else if (pm_fs_can_shrink_offline(old->fs, 0)) {
			char recovery[PATH_MAX];
			recovery[0] = '\0';
			if (check_shrink_target(&current, dp.device, raw, old,
			    actual, old->fs, partpath, sizeof partpath, err,
			    errlen) != 0) {
				bad = 1;
			} else {
				uint32_t ss = old->sector_size != 0 ? old->sector_size : 512;
				mount_guard.disk = &current; mount_guard.part = old;
				bad = pm_bsd_migrate_shrink_guarded(partpath, 0, old->size,
				    np->size, old->fs, ss, 0, partpath, 0, ro->backup_dir,
				    recovery, sizeof recovery, fs_mount_guard, &mount_guard,
				    err, errlen) != 0;
				if (!bad || recovery[0] != '\0')
					apply_partial = 1;
				if (!bad)
					pm_format_progress(PM_SHRINK_BOUNDS, 90);
			}
		} else if (strcasecmp(old->fs, "ffs") == 0 && old->kind == PM_KIND_LABEL) {
			uint64_t ffs_used = 0, ffs_before_sz = 0;
			int ffs_is_v2 = 0;

			if (!pm_ffs_shrink_available()) {
				snprintf(err, errlen,
				    "SHRINK FFS wymaga /sbin/dump, /sbin/restore, /sbin/newfs, /sbin/fsck_ffs, /sbin/mount i /sbin/umount");
				bad = 1;
			} else if (check_shrink_target(&current, dp.device, raw, old,
			    actual, "ffs", partpath, sizeof partpath, err, errlen) != 0 ||
			    device_block_part_path(partpath, blockpath, sizeof blockpath,
			    err, errlen) != 0) {
				bad = 1;
			} else {
				mount_guard.disk = &current;
				mount_guard.part = old;
				if (fs_mount_guard(&mount_guard, err, errlen) != 0) {
					bad = 1;
				} else {
					tool_argv[0] = (char *)"/sbin/fsck_ffs";
					tool_argv[1] = (char *)"-fn";
					tool_argv[2] = partpath;
					tool_argv[3] = NULL;
					if (run_tool_checked(tool_argv, err, errlen) != 0) {
						bad = 1;
					} else if (ffs_inspect_path(partpath, old->size,
					    &ffs_is_v2, &ffs_before_sz, &ffs_used) != 0 ||
					    ffs_before_sz == 0) {
						snprintf(err, errlen,
						    "SHRINK FFS: brak potwierdzonego superbloku FFS");
						bad = 1;
					} else if (ffs_shrink_prepare_ctx(&ffs_shrink,
					    ro->backup_dir, &current, old, partpath,
					    blockpath, ffs_is_v2, ffs_before_sz,
					    np->size, ffs_used, NULL, err, errlen) != 0) {
						bad = 1;
					} else {
						ffs_shrink.op_idx = i;
					}
				}
			}
		} else if (actual[0] != '\0') {
			snprintf(err, errlen, "Wykryto FS %s: odmowa przycięcia danych", actual);
			bad = 1;
		} else {
			bad = pm_partition_zero_fd(fd, old, err, errlen) != 0;
		}
		if (bad || collect_model_mounts(&current, err, errlen) != 0 ||
		    pm_plan_mount_conflict(&current, &dp.plan, err, errlen) != 0 ||
		    verify_device_fd(fd, &dp, &current, node_rdev, err, errlen) != 0) {
			fail_rc = apply_partial ? 6 : 5;
			goto fail;
		}
	}
	if (pm_plan_has_data_move(&dp.plan) ||
	    pm_plan_has_left_resize(&current, &dp.plan))
		device_move_progress(PM_MOVE_GEOMETRY, 1, 1, NULL);
	snprintf(apply_stage, sizeof apply_stage,
	    pm_plan_has_left_resize(&current, &dp.plan) ?
	    "RESIZE w lewo — zapis tablicy partycji po etapie 1/2 (MOVE)" :
	    "zapis tablicy partycji i etykiet disklabel");
	/*
	 * Od tego miejsca każde wyjście może oznaczać częściowy zapis:
	 * funkcja zapisuje kolejno tablicę i etykiety. Nawet jeśli pierwszy
	 * zapis się nie udał, stan nośnika trzeba uznać za niepewny.
	 */
	apply_partial = 1;
	if (ffs_shrink.active)
		ffs_shrink.stage = PM_FFS_STAGE_TABLE_WRITING;
	if (pm_image_write_fd(fd, &final, final.size, err, errlen) != 0) {
		fail_rc = 6;
		goto fail;
	}
	if (ffs_shrink.active)
		ffs_shrink.stage = PM_FFS_STAGE_TABLE_WRITTEN;
	/*
	 * Nie ufamy wyłącznie jądrowej kopii etykiety: bezpośrednio czytamy
	 * sektor disklabel z nośnika. To odróżnia błąd zapisu od sytuacji,
	 * w której zapis się udał, ale jądro nie odświeżyło etykiety.
	 */
	snprintf(apply_stage, sizeof apply_stage,
	    "bezpośrednia weryfikacja sektora disklabel");
	for (i = 0; i < final.part_count; i++) {
		const PmPartition *cp = &final.parts[i];
		char verr[512];

		if (!pm_is_openbsd_container(cp))
			continue;
		if (cp->child_count == 0 && !cp->has_label)
			continue;
		verr[0] = '\0';
		if (pm_image_verify_label_fd(fd, cp, cp->children,
		    cp->child_count, verr, sizeof verr) != 0) {
			snprintf(err, errlen,
			    "Zapis tablicy wykonany, ale weryfikacja disklabel "
			    "na nośniku nie powiodła się: %s", verr);
			fail_rc = 6;
			goto fail;
		}
		/*
		 * Partycje spoza kontenera (FAT32/NTFS) muszą mieć wpis
		 * aliasu i-p, inaczej jądro nie utworzy dla nich urządzenia
		 * i newfs_msdos nie ma na czym pracować. Sprawdzamy to
		 * przed formatowaniem.
		 */
		if (pm_image_verify_foreign_fd(fd, &final, cp, verr,
		    sizeof verr) != 0) {
			snprintf(err, errlen,
			    "Zapis tablicy wykonany, ale weryfikacja aliasów "
			    "disklabel na nośniku nie powiodła się: %s", verr);
			fail_rc = 6;
			goto fail;
		}
	}
	close(fd);
	fd = -1;
	/*
	 * Po każdym zapisie tablicy odświeżamy jądrową kopię etykiety
	 * i weryfikujemy odczyt. Jest to konieczne także dla planów bez
	 * operacji FS: disklabel wypisuje etykietę z pamięci jądra, więc
	 * bez disklabel -c weryfikacja widziałaby stan sprzed zapisu.
	 */
	{
		/*
		 * Jądro nie zna jeszcze nowej tablicy. disklabel -c odświeża
		 * wyłącznie jego kopię etykiety na podstawie zapisu; nie
		 * modyfikuje nośnika. Dopiero potem można bezpiecznie
		 * rozwiązać litery urządzeń i uruchomić newfs/growfs.
		 */
		snprintf(apply_stage, sizeof apply_stage,
		    "odświeżenie etykiety jądra po zapisie tablicy");
		refresh_rc = refresh_kernel_label(dp.device, refresh_note,
		    sizeof refresh_note);
		if (refresh_rc != 0) {
			snprintf(kernel_diag, sizeof kernel_diag,
			    "sektor disklabel na nośniku zweryfikowany "
			    "bezpośrednio, ale jądro go nie przyjęło: %s",
			    refresh_note[0] ? refresh_note : "nieznany błąd");
		} else {
			snprintf(kernel_diag, sizeof kernel_diag,
			    "sektor disklabel na nośniku zweryfikowany "
			    "bezpośrednio; jądro odświeżyło etykietę");
		}
		snprintf(apply_stage, sizeof apply_stage,
		    "odczyt po zapisie tablicy");
		if (device_load(dp.device, &live, err, errlen, 0) != 0 ||
		    pm_verify_reload(&final, &live, 1, err, errlen) != 0) {
			append_note(err, errlen, kernel_diag);
			fail_rc = 6;
			goto fail;
		}
		/*
		 * Rozwiąż litery WSZYSTKICH celów FS przed pierwszym
		 * newfs/growfs. Dzięki temu brak wpisu w etykiecie kończy
		 * się przed operacją na systemie plików, a nie w połowie.
		 */
		for (i = 0; i < dp.plan.count; i++) {
			const PmOperation *op = &dp.plan.ops[i];
			char letter = '\0';

			if (op->kind != PM_OP_FORMAT &&
			    !(op->kind == PM_OP_RESIZE && op->grow_fs) &&
			    op->kind != PM_OP_GROWFS)
				continue;
			part = NULL;
			if (find_part(final.parts, final.part_count,
			    op->target_id, &part) != 0 || part == NULL) {
				snprintf(err, errlen,
				    "Nie znaleziono partycji %s po zapisie "
				    "tablicy", op->target_id);
				append_note(err, errlen, kernel_diag);
				fail_rc = 6;
				goto fail;
			}
			if (op->kind != PM_OP_FORMAT && !is_ext_fs(part->fs) &&
			    strcasecmp(part->fs, "NTFS") != 0 &&
			    !pm_fs_is_fat(part->fs) &&
			    !(op->kind == PM_OP_RESIZE && op->grow_fs && pm_fs_can_grow(part->fs, 0)) &&
			    part->kind != PM_KIND_LABEL) {
				snprintf(err, errlen,
				    "growfs działa tylko na partycjach "
				    "disklabel a-p");
				fail_rc = 6;
				goto fail;
			}
			if (pm_device_resolve_letter(&live, part, &letter, err,
			    errlen) != 0) {
				/* Non-label FORMAT and offset-capable GROW (swap/exFAT) can use raw. */
				if ((op->kind == PM_OP_FORMAT && part->kind != PM_KIND_LABEL) ||
				    (op->kind == PM_OP_RESIZE && op->grow_fs && part->kind != PM_KIND_LABEL &&
				    (strcasecmp(part->fs, "linux-swap") == 0 || strcasecmp(part->fs, "exFAT") == 0))) {
					err[0] = '\0';
					letters[i] = '\0';
					fs_size_bytes[i] = part->size;
				} else {
					append_note(err, errlen, kernel_diag);
					fail_rc = 6;
					goto fail;
				}
			} else {
				letters[i] = letter;
				fs_size_bytes[i] = live_part_size_bytes(&live,
				    letter, part);
			}
			if (fs_size_bytes[i] == 0) {
				snprintf(err, errlen,
				    "Nie można ustalić rzeczywistego "
				    "rozmiaru partycji %s (litera %c) "
				    "po zapisie tablicy", part->id, letter);
				append_note(err, errlen, kernel_diag);
				fail_rc = 6;
				goto fail;
			}
			if (fs_size_bytes[i] != part->size) {
				snprintf(err, errlen,
				    "Geometria %s po zapisie różni się od "
				    "modelu (%llu B != %llu B)", part->id,
				    (unsigned long long)fs_size_bytes[i],
				    (unsigned long long)part->size);
				append_note(err, errlen, kernel_diag);
				fail_rc = 6;
				goto fail;
			}
			if (op->kind == PM_OP_FORMAT && is_ext_fs(op->fs) &&
			    fs_size_bytes[i] < 4096) {
				snprintf(err, errlen,
				    "Partycja %s jest za mała na system %s "
				    "z blokiem 4096 B", part->id, op->fs);
				fail_rc = 6;
				goto fail;
			}
		}
		pm_disk_free(&live);
		memset(&live, 0, sizeof live);
	}
	if (ffs_shrink.active) {
		const PmOperation *fop = &dp.plan.ops[ffs_shrink.op_idx];
		PmPartition *fpart = NULL;
		char fletter;

		snprintf(apply_stage, sizeof apply_stage,
		    "odtwarzanie i weryfikacja zmniejszonego FFS (newfs + restore + SHA-256 + fsck)");
		if (find_part(final.parts, final.part_count, fop->target_id, &fpart) != 0 ||
		    fpart == NULL ||
		    (fletter = pm_partition_device_letter(fpart)) == '\0' ||
		    pm_device_part_path(dp.device, fletter, ffs_shrink.partpath,
		    sizeof ffs_shrink.partpath) != 0 ||
		    device_block_part_path(ffs_shrink.partpath, ffs_shrink.blockpath,
		    sizeof ffs_shrink.blockpath, err, errlen) != 0) {
			if (err[0] == '\0')
				snprintf(err, errlen,
				    "SHRINK FFS: brak potwierdzonej ścieżki partycji po zapisie tablicy");
			fail_rc = 6;
			goto fail;
		}
		ffs_shrink.target_bytes = fpart->size;
		if (ffs_shrink_restore_and_verify_ctx(&ffs_shrink, NULL,
		    &ffs_shrink_after, err, errlen) != 0) {
			fail_rc = 6;
			goto fail;
		}
		snprintf(ffs_result, sizeof ffs_result,
		    "SHRINK FFS %s: %llu → %llu B; dane SHA-256, metadane i fsck_ffs -fn zweryfikowane.",
		    fpart->id, (unsigned long long)ffs_shrink.before_bytes,
		    (unsigned long long)ffs_shrink_after);
	}
	if (pm_plan_has_left_resize(&current, &dp.plan)) {
		snprintf(apply_stage, sizeof apply_stage,
		    "RESIZE w lewo — etap 2/2: powiększanie systemu plików (GROW)");
		apply_partial_note =
		    "Stan częściowy: etap 1/2 (MOVE) i zapis nowych granic zakończone; "
		    "etap 2/2 (GROW — powiększanie systemu plików) nie powiódł się "
		    "(brak automatycznego cofania)";
	} else {
		snprintf(apply_stage, sizeof apply_stage,
		    "formatowanie / powiększanie systemów plików");
	}

	/* Operacje na systemach plików w kolejności planu. */
	for (i = 0; i < dp.plan.count; i++) {
		const PmOperation *op = &dp.plan.ops[i];

		if (op->kind != PM_OP_FORMAT &&
		    !(op->kind == PM_OP_RESIZE && op->grow_fs) &&
		    op->kind != PM_OP_GROWFS)
			continue;
		part = NULL;
		if (find_part(final.parts, final.part_count, op->target_id,
		    &part) != 0 || part == NULL) {
			snprintf(err, errlen,
			    "Nie znaleziono partycji %s po zapisie tablicy",
			    op->target_id);
			fail_rc = 6;
			goto fail;
		}
		{
			char letter = letters[i];

			if (letter == '\0') {
				int raw_grow = op->kind == PM_OP_RESIZE && op->grow_fs &&
				    part->kind != PM_KIND_LABEL &&
				    (strcasecmp(part->fs, "linux-swap") == 0 || strcasecmp(part->fs, "exFAT") == 0);
				if ((op->kind != PM_OP_FORMAT && !raw_grow) || part->kind == PM_KIND_LABEL) {
					snprintf(err, errlen,
					    "Nie ustalono litery urządzenia dla "
					    "partycji %s", part->id);
					fail_rc = 6;
					goto fail;
				}
				snprintf(partpath, sizeof partpath, "%s", raw);
			} else if (pm_device_part_path(dp.device, letter, partpath,
			    sizeof partpath) != 0) {
				snprintf(err, errlen, "Nieprawidłowa ścieżka partycji");
				fail_rc = 6;
				goto fail;
			}
		}
		if (op->kind == PM_OP_FORMAT) {
			const char *ftool = pm_fs_tool_path(op->fs, 0);
			char ferr[384] = "";

			has_format = 1;
			pm_format_set_progress(device_format_progress, NULL);
			pm_format_progress(PM_FMT_CREATE, 10);
			snprintf(apply_stage, sizeof apply_stage,
			    "formatowanie systemu plików");
			if (pm_format_type(op->fs) || letters[i] == '\0') {
				struct FormatGuard g = { { &final, part }, dp.device, letters[i] };

				if (pm_format_staged(partpath, part, op->fs,
				    format_guard, &g, err, errlen) == 0)
					continue;
				fail_rc = 6;
				goto fail;
			}
			if (ftool == NULL) {
				snprintf(err, errlen,
				    "FORMAT FAILED (%s na %s): brak narzędzia do formatowania",
				    op->fs, part->id);
				fail_rc = 6;
				goto fail;
			}
			if (pm_fs_is_ffs(op->fs) || pm_fs_is_fat(op->fs)) {
				int n = 0;

				tool_argv[n++] = (char *)ftool;
				if (op->fs[3] != '\0') {
					tool_argv[n++] = pm_fs_is_ffs(op->fs) ? "-O" : "-F";
					tool_argv[n++] = (char *)op->fs + 3;
				}
				if (strcasecmp(op->fs, "FAT32") == 0 &&
				    pm_partition_size_lba(part) < 270 * 2048) {
					tool_argv[n++] = "-c";
					tool_argv[n++] = "1";
				}
				tool_argv[n++] = partpath;
				tool_argv[n] = NULL;
			} else if (is_ext_fs(op->fs)) {
				uint64_t blocks = fs_size_bytes[i] / 4096;
				/*
				 * e2fsprogs 1.47.x na OpenBSD rozpoznaje
				 * rozmiar przez DIOCGDINFO tylko dla liter
				 * a-h. Dla partycji i-p (typowy alias MBR
				 * pierwszej partycji Linux) odczyt rozmiaru
				 * kończy się zerem, mimo poprawnej partycji.
				 * Podajemy jawną liczbę bloków wyliczoną z
				 * geometrii odczytanej z jądrowego disklabla
				 * po zapisie tablicy. Urządzenie pozostaje
				 * partycją /dev/r<dysk><litera>, więc jądro
				 * nadal ogranicza zapis do jej granic.
				 */
				if (blocks == 0) {
					snprintf(err, errlen,
					    "Partycja %s ma zerowy rozmiar "
					    "bloków dla %s", part->id,
					    op->fs);
					fail_rc = 6;
					goto fail;
				}
				snprintf(blocksbuf, sizeof blocksbuf, "%llu",
				    (unsigned long long)blocks);
				tool_argv[0] = (char *)ftool;
				tool_argv[1] = (char *)"-F";
				tool_argv[2] = (char *)"-q";
				tool_argv[3] = (char *)"-b";
				tool_argv[4] = (char *)"4096";
				tool_argv[5] = partpath;
				tool_argv[6] = blocksbuf;
				tool_argv[7] = NULL;
			} else if (strcasecmp(op->fs, "NTFS") == 0) {
				uint32_t ss = part->sector_size != 0 ?
				    part->sector_size :
				    (final.sector_size != 0 ? final.sector_size : 512);
				uint64_t sectors = fs_size_bytes[i] / ss;

				if (sectors == 0) {
					snprintf(err, errlen,
					    "FORMAT FAILED (NTFS na %s): zerowa liczba sektorów",
					    part->id);
					fail_rc = 6;
					goto fail;
				}
				/* mkntfs (libntfs-3g) na OpenBSD wymaga urządzenia
				 * blokowego (/dev/sdXj), a nie surowego (/dev/rsdXj). */
				if (device_block_part_path(partpath, blockpath,
				    sizeof blockpath, ferr, sizeof ferr) != 0) {
					snprintf(err, errlen, "FORMAT FAILED (NTFS na %s): %s",
					    part->id, ferr);
					fail_rc = 6;
					goto fail;
				}
				snprintf(ssbuf, sizeof ssbuf, "%u", ss);
				snprintf(startbuf, sizeof startbuf, "%llu",
				    (unsigned long long)pm_partition_start_lba(part));
				snprintf(blocksbuf, sizeof blocksbuf, "%llu",
				    (unsigned long long)sectors);
				tool_argv[0] = (char *)ftool;
				tool_argv[1] = (char *)"-F";
				tool_argv[2] = (char *)"-q";
				tool_argv[3] = (char *)"-Q";
				tool_argv[4] = (char *)"-s";
				tool_argv[5] = ssbuf;
				tool_argv[6] = (char *)"-p";
				tool_argv[7] = startbuf;
				tool_argv[8] = (char *)"-H";
				tool_argv[9] = (char *)"255";
				tool_argv[10] = (char *)"-S";
				tool_argv[11] = (char *)"63";
				tool_argv[12] = blockpath;
				tool_argv[13] = blocksbuf;
				tool_argv[14] = NULL;
			} else {
				tool_argv[0] = (char *)ftool;
				tool_argv[1] = (char *)"-F";
				tool_argv[2] = (char *)"-q";
				tool_argv[3] = partpath;
				tool_argv[4] = NULL;
			}
			if (run_tool_checked(tool_argv, ferr, sizeof ferr) != 0) {
				snprintf(err, errlen, "FORMAT FAILED (%s na %s): %s",
				    op->fs, part->id,
				    ferr[0] != '\0' ? ferr : "błąd formatera");
				fail_rc = 6;
				goto fail;
			}
		} else if (is_ext_fs(part->fs)) {
			mount_guard.disk = &final; mount_guard.part = part;
			if (pm_ext_resize_guarded(partpath, part->size, fs_mount_guard, &mount_guard, err, errlen) != 0 ||
			    verify_ext_super(raw, part, part->fs, part->size / 4096, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			snprintf(ffs_result, sizeof ffs_result,
			    "GROW %s (%s): granice i system plików powiększone do %llu B oraz zweryfikowane ponownym odczytem.",
			    part->id, part->fs, (unsigned long long)part->size);
		} else if (strcasecmp(part->fs, "NTFS") == 0) {
			mount_guard.disk = &final; mount_guard.part = part;
			if (pm_ntfs_resize_guarded(partpath, part->size, fs_mount_guard, &mount_guard, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			snprintf(ffs_result, sizeof ffs_result,
			    "GROW %s (NTFS): granice i system plików powiększone do %llu B oraz zweryfikowane ponownym odczytem.",
			    part->id, (unsigned long long)part->size);
		} else if (pm_fs_is_fat(part->fs)) {
			mount_guard.disk = &final; mount_guard.part = part;
			if (pm_fat_resize_guarded(partpath, part->size, fs_mount_guard, &mount_guard, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			snprintf(ffs_result, sizeof ffs_result,
			    "GROW %s (%s): granice i system plików powiększone do %llu B oraz zweryfikowane ponownym odczytem.",
			    part->id, part->fs, (unsigned long long)part->size);
		} else if (strcasecmp(part->fs, "linux-swap") == 0) {
			uint64_t off = letters[i] == '\0' ? part->start : 0;
			mount_guard.disk = &final; mount_guard.part = part;
			if (pm_swap_grow_guarded(partpath, off, part->size, fs_mount_guard, &mount_guard, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			snprintf(ffs_result, sizeof ffs_result,
			    "GROW %s (linux-swap): granice i nagłówek swap powiększone do %llu B oraz zweryfikowane ponownym odczytem.",
			    part->id, (unsigned long long)part->size);
		} else if (strcasecmp(part->fs, "exFAT") == 0) {
			uint64_t off = letters[i] == '\0' ? part->start : 0;
			mount_guard.disk = &final; mount_guard.part = part;
			if (pm_exfat_grow_guarded(partpath, off, part->size, fs_mount_guard, &mount_guard, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			snprintf(ffs_result, sizeof ffs_result,
			    "GROW %s (exFAT): granice i system plików powiększone do %llu B oraz zweryfikowane ponownym odczytem.",
			    part->id, (unsigned long long)part->size);
		} else if (pm_grow_tool_path(part->fs, 0) != NULL) {
			uint32_t ss = part->sector_size != 0 ? part->sector_size : 512;
			mount_guard.disk = &final; mount_guard.part = part;
			if (pm_external_grow_guarded(partpath, part->fs, part->size, ss, 0,
			    fs_mount_guard, &mount_guard, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			snprintf(ffs_result, sizeof ffs_result,
			    "GROW %s (%s): granice i system plików powiększone do %llu B oraz zweryfikowane ponownym odczytem.",
			    part->id, part->fs, (unsigned long long)part->size);
		} else {
			/* growfs leaves the primary superblock dirty; preen completes it. */
			mount_guard.disk = &final; mount_guard.part = part;
			if (fs_mount_guard(&mount_guard, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			tool_argv[0] = (char *)"/sbin/fsck_ffs";
			tool_argv[1] = (char *)"-pf";
			tool_argv[2] = partpath;
			tool_argv[3] = NULL;
			if (run_tool_checked(tool_argv, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			{
				PmPartition measured = *part;
				uint64_t target;
				char target_sectors[32];
				uint32_t ss = part->sector_size != 0 ? part->sector_size : 512;
				int ffd = open(partpath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

				measured.start = 0;
				if (pm_ffs_probe_fd(ffd, &measured) != 0) {
					if (ffd >= 0) close(ffd);
					snprintf(err, errlen, "Brak potwierdzonej geometrii FFS przed growfs");
					fail_rc = 6;
					goto fail;
				}
				close(ffd);
				ffs_before = measured.ffs_size_bytes;
				target = pm_ffs_grow_size(&measured, part->size);
				if (target > ffs_before) {
					mount_guard.disk = &final; mount_guard.part = part;
					if (fs_mount_guard(&mount_guard, err, errlen) != 0) {
						pm_disk_free(&current); pm_disk_free(&final);
						(void)write_result(plan_path, owner, 0, err); return 6;
					}
					snprintf(target_sectors, sizeof target_sectors, "%llu",
					    (unsigned long long)(target / ss));
					tool_argv[0] = (char *)"/sbin/growfs";
					tool_argv[1] = (char *)"-y";
					tool_argv[2] = (char *)"-s";
					tool_argv[3] = target_sectors;
					tool_argv[4] = partpath;
					tool_argv[5] = NULL;
					if (run_tool_checked(tool_argv, err, errlen) != 0) {
						pm_disk_free(&current); pm_disk_free(&final);
						(void)write_result(plan_path, owner, 0, err); return 6;
					}
					ffs_after = ffs_size_path(partpath, part->size);
					if (ffs_after != target || ffs_after <= ffs_before) {
						snprintf(err, errlen,
						    "Weryfikacja GROW FFS: przed=%llu B, po=%llu B, cel=%llu B",
						    (unsigned long long)ffs_before,
						    (unsigned long long)ffs_after, (unsigned long long)target);
						pm_disk_free(&current); pm_disk_free(&final);
						(void)write_result(plan_path, owner, 0, err); return 6;
					}
					snprintf(ffs_result, sizeof ffs_result,
					    "FFS GROW %s: %llu → %llu B; partycja %llu B. Rozmiar superbloku i fsck zweryfikowane.",
					    part->id, (unsigned long long)ffs_before,
					    (unsigned long long)ffs_after, (unsigned long long)part->size);
					(void)refresh_kernel_label(dp.device, refresh_note, sizeof refresh_note);
				}
			}
			tool_argv[0] = (char *)"/sbin/fsck_ffs";
			tool_argv[1] = (char *)"-pf";
			tool_argv[2] = partpath;
			tool_argv[3] = NULL;
			if (run_tool_checked(tool_argv, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
			tool_argv[1] = (char *)"-fn";
			if (run_tool_checked(tool_argv, err, errlen) != 0) {
				fail_rc = 6;
				goto fail;
			}
		}
	}

	if (has_format)
		pm_format_progress(PM_FMT_RELOAD, 92);
	/* Ponowny odczyt i weryfikacja. */
	if (pm_plan_has_data_move(&dp.plan) ||
	    pm_plan_has_left_resize(&current, &dp.plan))
		device_move_progress(PM_MOVE_FINISH, 1, 1, NULL);
	snprintf(apply_stage, sizeof apply_stage,
	    "ponowny odczyt i weryfikacja");
	if (pm_device_load(dp.device, &reloaded, err, errlen) != 0 ||
	    pm_verify_reload(&final, &reloaded, 1, err, errlen) != 0) {
		fail_rc = 6;
		goto fail;
	}
	if (has_format)
		snprintf(apply_stage, sizeof apply_stage,
		    "weryfikacja systemu plików po formatowaniu");
	for (i = 0; i < dp.plan.count; i++) {
		char fsdet[32];

		if (dp.plan.ops[i].kind != PM_OP_FORMAT)
			continue;
		pm_format_progress(PM_FMT_VERIFY, 98);
		part = NULL;
		if (find_part(reloaded.parts, reloaded.part_count,
		    dp.plan.ops[i].target_id, &part) != 0 || part == NULL) {
			snprintf(err, errlen,
			    "FORMAT FAILED: nie znaleziono partycji %s po ponownym odczycie",
			    dp.plan.ops[i].target_id);
			pm_disk_free(&reloaded);
			fail_rc = 6;
			goto fail;
		}
		if (is_ext_fs(dp.plan.ops[i].fs)) {
			char verr[384] = "";

			/*
			 * Dla ext nie polegamy na ogólnym wykrywaniu
			 * typu przez disklabel (OpenBSD może pokazać
			 * ext2fs dla każdego z nich). Czytamy superblok
			 * i sprawdzamy magic, blok 4096, dokładną liczbę
			 * bloków oraz flagi charakteryzujące
			 * ext2/ext3/ext4.
			 */
			if (verify_ext_super(raw, part, dp.plan.ops[i].fs,
			    fs_size_bytes[i] / 4096, verr, sizeof verr) != 0) {
				snprintf(err, errlen, "FORMAT FAILED (%s na %s): %s",
				    dp.plan.ops[i].fs, part->id,
				    verr[0] != '\0' ? verr : "błąd weryfikacji superbloku ext");
				pm_disk_free(&reloaded);
				fail_rc = 6;
				goto fail;
			}
		} else {
			fsdet[0] = '\0';
			if (pm_image_verify_format(raw, part, dp.plan.ops[i].fs,
			    fsdet, sizeof fsdet) != 0) {
				snprintf(err, errlen,
				    "FORMAT FAILED: weryfikacja systemu plików na %s nie powiodła się "
				    "(oczekiwano %s, wykryto %s)",
				    part->id, dp.plan.ops[i].fs,
				    fsdet[0] ? fsdet : "brak");
				pm_disk_free(&reloaded);
				fail_rc = 6;
				goto fail;
			}
			if (strcasecmp(dp.plan.ops[i].fs, "NTFS") == 0) {
				char nletter = pm_partition_device_letter(part);
				char npath[64], nerr[256] = "";
				if (nletter != '\0' &&
				    pm_device_part_path(dp.device, nletter, npath, sizeof npath) == 0 &&
				    verify_ntfs_boot_path(npath, part->size, nerr, sizeof nerr) != 0) {
					snprintf(err, errlen, "FORMAT FAILED (NTFS na %s): %s",
					    part->id, nerr);
					pm_disk_free(&reloaded);
					fail_rc = 6;
					goto fail;
				}
			}
		}
	}
	/* Ponowna weryfikacja FS i granic po operacjach RESIZE (NTFS / FFS). */
	for (i = 0; i < dp.plan.count; i++) {
		const PmOperation *rop = &dp.plan.ops[i];
		char fsdet[32] = "";
		char rletter, rpath[64], rerr[256] = "";

		if (rop->kind != PM_OP_RESIZE && rop->kind != PM_OP_GROWFS)
			continue;
		part = NULL;
		if (find_part(reloaded.parts, reloaded.part_count, rop->target_id, &part) != 0 ||
		    part == NULL)
			continue;
		if (strcasecmp(part->fs, "NTFS") == 0 && part->fs_confirmed) {
			pm_image_probe_fs(raw, part, fsdet, sizeof fsdet);
			rletter = pm_partition_device_letter(part);
			if (!pm_fs_matches(fsdet, "NTFS") ||
			    (rletter != '\0' &&
			    pm_device_part_path(dp.device, rletter, rpath, sizeof rpath) == 0 &&
			    verify_ntfs_boot_path(rpath, part->size, rerr, sizeof rerr) != 0)) {
				snprintf(err, errlen, "RESIZE NTFS: ponowna weryfikacja na %s nie powiodła się (%s)",
				    part->id, rerr[0] ? rerr : (fsdet[0] ? fsdet : "brak NTFS"));
				pm_disk_free(&reloaded);
				fail_rc = 6;
				goto fail;
			}
		} else if (strcasecmp(part->fs, "ffs") == 0 && part->kind == PM_KIND_LABEL &&
		    (rop->kind == PM_OP_GROWFS || rop->grow_fs || ffs_shrink.active)) {
			pm_image_probe_fs(raw, part, fsdet, sizeof fsdet);
			if (!pm_fs_matches(fsdet, "ffs") ||
			    ((rop->kind == PM_OP_GROWFS || rop->grow_fs) &&
			    (part->ffs_size_bytes == 0 ||
			    part->ffs_size_bytes != pm_ffs_grow_size(part, part->size)))) {
				snprintf(err, errlen, "RESIZE FFS: ponowna weryfikacja na %s nie potwierdziła FFS (wykryto %s)",
				    part->id, fsdet[0] ? fsdet : "brak");
				fail_rc = 6;
				goto fail;
			}
		}
	}
	if (ffs_result[0] == '\0' && !has_format) {
		for (i = 0; i < dp.plan.count; i++) {
			const PmOperation *rop = &dp.plan.ops[i];
			PmPartition *opart = NULL, *npart = NULL;

			if (rop->kind != PM_OP_RESIZE || rop->grow_fs)
				continue;
			if (find_part(current.parts, current.part_count, rop->target_id, &opart) == 0 &&
			    find_part(reloaded.parts, reloaded.part_count, rop->target_id, &npart) == 0 &&
			    opart != NULL && npart != NULL && npart->size > opart->size &&
			    npart->fs[0] != '\0' && !pm_is_mbr_extended(npart) &&
			    !pm_is_openbsd_container(npart)) {
				snprintf(ffs_result, sizeof ffs_result,
				    "Granice partycji %s powiększone i zweryfikowane ponownym odczytem. "
				    "Ograniczenie: system plików %s nie został powiększony (brak bezpiecznego narzędzia GROW w OpenBSD).",
				    npart->id, npart->fs);
				break;
			}
		}
	}
	/* Kopię dump usuwamy dopiero po pełnej pozytywnej weryfikacji danych,
	 * systemu plików oraz granic partycji. */
	if (ffs_shrink.active)
		ffs_shrink_cleanup_on_success(&ffs_shrink);
	apply_partial_note = NULL;
	pm_disk_free(&reloaded);
	pm_disk_free(&current);
	pm_disk_free(&final);
	if (write_result(plan_path, owner, 1, ffs_result[0] ? ffs_result : has_format ?
	    "FORMAT SUCCESS: tablica partycji zapisana, formatowanie wykonane "
	    "i potwierdzone ponownym odczytem z nośnika" :
	    "Tablica partycji zapisana i zweryfikowana ponownym odczytem") != 0) {
		snprintf(err, errlen, "Nie można zapisać wyniku planu");
		return 6;
	}
	rc = 0;
	(void)dir;
	(void)base;
	return rc;

fail:
	if (fd >= 0)
		close(fd);
	if (ffs_shrink.active) {
		ffs_shrink_preserve_on_error(&ffs_shrink, NULL, err, err,
		    errlen);
		pm_ffs_tree_free(&ffs_shrink.before_snap);
	}
	if (live.parts != NULL)
		pm_disk_free(&live);
	if (reloaded.parts != NULL)
		pm_disk_free(&reloaded);
	if (current.parts != NULL)
		pm_disk_free(&current);
	if (final.parts != NULL)
		pm_disk_free(&final);
	if (!check_only && started_written)
		(void)write_result(plan_path, owner, 0, err);
	(void)dir;
	(void)base;
	return fail_rc;
}
