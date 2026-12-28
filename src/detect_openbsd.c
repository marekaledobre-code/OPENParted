/*
 * detect_openbsd.c - rzeczywiste wykrywanie dysków w trybie tylko do odczytu.
 *
 * Źródła danych (wszystkie bez uprawnień administratora i bez zapisu):
 *   1. /var/run/dmesg.boot     - lista dołączonych dysków, modele, rozmiary,
 *   2. getmntinfo(3)           - zamontowane systemy plików (typ, punkt),
 *   3. /sbin/disklabel <dysk>  - etykieta OpenBSD (tylko odczyt),
 *   4. /sbin/fdisk <dysk>      - tablica GPT/MBR (tylko odczyt).
 *
 * Program NIGDY nie otwiera urządzeń blokowych do zapisu i nie uruchamia
 * poleceń modyfikujących. Wywołania zewnętrzne przechodzą przez
 * pm_command_allowed(), która dopuszcza wyłącznie wymienione wyżej polecenia
 * bez flag zapisu. Dzięki temu można uruchamiać aplikację pod pledge(2)
 * z obietnicami bez wpath/cpath.
 *
 * Uwaga: bezpośrednie wywołanie sysctl(2) dla hw.disknames w procesie
 * objętym pledge(2) kończy się naruszeniem (syscall 202, pledge "").
 * Dlatego lista dysków z hw.disknames jest odczytywana przez dozwolone
 * wywołanie potomne /sbin/sysctl -n hw.disknames (pm_command_allowed).
 */
#include "pm_detect.h"

#include "pm_identity.h"
#include "pm_priv.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PM_CMD_TIMEOUT_MS 3000
#define PM_CMD_OUT_SIZE (128 * 1024)
#define PM_CMD_ERR_SIZE 4096
#define PM_BOOT_LOG "/var/run/dmesg.boot"
#define PM_BOOT_LOG_MAX (4 * 1024 * 1024)

/* ------------------------------------------------------------------ */
/* pomocnicze                                                         */
/* ------------------------------------------------------------------ */

static void
note_append(char *note, size_t notelen, const char *fmt, ...)
{
	va_list ap;
	size_t used;

	if (note == NULL || notelen == 0)
		return;
	used = strlen(note);
	if (used > 0 && used + 2 < notelen) {
		note[used++] = ' ';
		note[used] = '\0';
	}
	if (used + 1 >= notelen)
		return;
	va_start(ap, fmt);
	(void)vsnprintf(note + used, notelen - used, fmt, ap);
	va_end(ap);
}

static int
valid_disk_arg(const char *arg)
{
	size_t i, len;
	int digits = 0;

	if (arg == NULL)
		return 0;
	len = strlen(arg);
	if (len < 2 || len > 12)
		return 0;
	for (i = 0; i < len; i++) {
		if (isdigit((unsigned char)arg[i]))
			digits++;
		else if (!isalpha((unsigned char)arg[i]))
			return 0;
	}
	return digits > 0;
}

static void
first_line(const char *text, char *out, size_t outlen)
{
	size_t i = 0;

	if (out == NULL || outlen == 0)
		return;
	out[0] = '\0';
	if (text == NULL)
		return;
	while (text[i] != '\0' && text[i] != '\n' && text[i] != '\r' &&
	    i + 1 < outlen) {
		out[i] = text[i];
		i++;
	}
	out[i] = '\0';
	if (out[0] == '\0')
		snprintf(out, outlen, "brak komunikatu");
}

static char *
read_text_file(const char *path, size_t maxlen)
{
	FILE *fp;
	char *buf;
	size_t used = 0, got;

	fp = fopen(path, "r");
	if (fp == NULL)
		return NULL;
	buf = malloc(maxlen + 1);
	if (buf == NULL) {
		(void)fclose(fp);
		return NULL;
	}
	while (used < maxlen) {
        size_t want = maxlen - used;

        got = fread(buf + used, 1, want, fp);
        used += got;

        if (got < want) {
            if (ferror(fp)) {
                free(buf);
                (void)fclose(fp);
                return NULL;
            }
            break;
        }
    }
	buf[used] = '\0';
	(void)fclose(fp);
	return buf;
}

/* ------------------------------------------------------------------ */
/* bezpieczne uruchamianie poleceń tylko do odczytu                   */
/* ------------------------------------------------------------------ */

int
pm_command_allowed(const char *path, char *const argv[])
{
	if (path == NULL || argv == NULL || argv[0] == NULL)
		return 0;
	if (strcmp(argv[0], path) != 0)
		return 0;

	if (strcmp(path, "/sbin/disklabel") == 0) {
		/* dozwolone: disklabel <dysk> oraz disklabel -h <dysk> */
		if (argv[1] == NULL)
			return 0;
		if (argv[1][0] == '-') {
			if (strcmp(argv[1], "-h") != 0)
				return 0;
			if (argv[2] == NULL || argv[3] != NULL)
				return 0;
			return valid_disk_arg(argv[2]);
		}
		return argv[2] == NULL && valid_disk_arg(argv[1]);
	}
	if (strcmp(path, "/sbin/fdisk") == 0) {
		/* dozwolone: fdisk <dysk> oraz fdisk -v <dysk> */
		if (argv[1] == NULL)
			return 0;
		if (strcmp(argv[1], "-v") == 0)
			return argv[2] != NULL && argv[3] == NULL &&
			    valid_disk_arg(argv[2]);
		return argv[2] == NULL && valid_disk_arg(argv[1]);
	}
	if (strcmp(path, "/sbin/dmesg") == 0)
		return argv[1] == NULL;
	if (strcmp(path, "/sbin/sysctl") == 0) {
		/* dozwolone wyłącznie: sysctl -n hw.disknames */
		return argv[1] != NULL && strcmp(argv[1], "-n") == 0 &&
		    argv[2] != NULL && strcmp(argv[2], "hw.disknames") == 0 &&
		    argv[3] == NULL;
	}
	return 0;
}

static int
run_capture(const char *path, char *const argv[], char *out, size_t outsz,
    char *err, size_t errsz, int *exitstatus)
{
	int outp[2], errp[2], status = 0;
	pid_t pid;
	size_t outused = 0, errused = 0;
	int outopen, erropen;
	struct timespec start, now;

	if (exitstatus != NULL)
		*exitstatus = -1;
	if (out != NULL && outsz > 0)
		out[0] = '\0';
	if (err != NULL && errsz > 0)
		err[0] = '\0';
	if (!pm_command_allowed(path, argv))
		return -1;
	if (pipe2(outp, O_CLOEXEC) == -1)
		return -1;
	if (pipe2(errp, O_CLOEXEC) == -1) {
		(void)close(outp[0]);
		(void)close(outp[1]);
		return -1;
	}
	pid = fork();
	if (pid == -1) {
		(void)close(outp[0]);
		(void)close(outp[1]);
		(void)close(errp[0]);
		(void)close(errp[1]);
		return -1;
	}
	if (pid == 0) {
		(void)close(outp[0]);
		(void)close(errp[0]);
		if (dup2(outp[1], STDOUT_FILENO) == -1)
			_exit(126);
		if (dup2(errp[1], STDERR_FILENO) == -1)
			_exit(126);
		(void)close(outp[1]);
		(void)close(errp[1]);
		execv(path, argv);
		_exit(127);
	}
	(void)close(outp[1]);
	(void)close(errp[1]);
	outopen = 1;
	erropen = 1;
	(void)clock_gettime(CLOCK_MONOTONIC, &start);
	while (outopen || erropen) {
		struct pollfd fds[2];
		int nfds = 0, idx_out = -1, idx_err = -1, rc;
		long elapsed;

		if (outopen) {
			fds[nfds].fd = outp[0];
			fds[nfds].events = POLLIN;
			fds[nfds].revents = 0;
			idx_out = nfds++;
		}
		if (erropen) {
			fds[nfds].fd = errp[0];
			fds[nfds].events = POLLIN;
			fds[nfds].revents = 0;
			idx_err = nfds++;
		}
		rc = poll(fds, (nfds_t)nfds, 200);
		if (rc == -1 && errno != EINTR)
			break;
		(void)clock_gettime(CLOCK_MONOTONIC, &now);
		elapsed = (long)((now.tv_sec - start.tv_sec) * 1000 +
		    (now.tv_nsec - start.tv_nsec) / 1000000);
		if (elapsed > PM_CMD_TIMEOUT_MS) {
			(void)kill(pid, SIGKILL);
			break;
		}
		if (rc <= 0)
			continue;
		if (idx_out >= 0 && (fds[idx_out].revents & (POLLIN | POLLHUP))) {
			char chunk[1024];
			ssize_t got = read(outp[0], chunk, sizeof chunk);

			if (got > 0) {
				size_t room = outsz > 0 ? outsz - 1 - outused : 0;
				size_t take = (size_t)got < room ? (size_t)got : room;

				if (out != NULL && take > 0) {
					memcpy(out + outused, chunk, take);
					outused += take;
					out[outused] = '\0';
				}
			} else if (got == 0) {
				(void)close(outp[0]);
				outopen = 0;
			}
		}
		if (idx_err >= 0 && (fds[idx_err].revents & (POLLIN | POLLHUP))) {
			char chunk[512];
			ssize_t got = read(errp[0], chunk, sizeof chunk);

			if (got > 0) {
				size_t room = errsz > 0 ? errsz - 1 - errused : 0;
				size_t take = (size_t)got < room ? (size_t)got : room;

				if (err != NULL && take > 0) {
					memcpy(err + errused, chunk, take);
					errused += take;
					err[errused] = '\0';
				}
			} else if (got == 0) {
				(void)close(errp[0]);
				erropen = 0;
			}
		}
	}
	if (outopen)
		(void)close(outp[0]);
	if (erropen)
		(void)close(errp[0]);
	while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
		;
	if (exitstatus != NULL)
		*exitstatus = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	return 0;
}

/* ------------------------------------------------------------------ */
/* wykrywanie                                                         */
/* ------------------------------------------------------------------ */

static int
probe_disklabel(PmDisk *disk)
{
	char *out, *errtxt;
	char perr[PM_TEXT_LEN] = "";
	char *argv[3];
	int status = 0, rc = 0;

	out = calloc(1, PM_CMD_OUT_SIZE);
	errtxt = calloc(1, PM_CMD_ERR_SIZE);
	if (out == NULL || errtxt == NULL) {
		free(out);
		free(errtxt);
		return -1;
	}
	argv[0] = (char *)"/sbin/disklabel";
	argv[1] = disk->name;
	argv[2] = NULL;
	if (run_capture("/sbin/disklabel", argv, out, PM_CMD_OUT_SIZE, errtxt,
	    PM_CMD_ERR_SIZE, &status) == 0 && status == 0) {
		rc = pm_parse_disklabel(out, disk, perr, sizeof perr);
		if (rc < 0)
			note_append(disk->note, sizeof disk->note,
			    "Nie udało się odczytać disklabel: %s.", perr);
	} else {
		char line[160];

		first_line(errtxt, line, sizeof line);
		note_append(disk->note, sizeof disk->note,
		    "Brak dostępu do disklabel (%s) — wymagane uprawnienia "
		    "administratora; nie obchodzono zabezpieczeń.", line);
		rc = -1;
	}
	free(out);
	free(errtxt);
	return rc;
}

static int
probe_fdisk(PmDisk *disk)
{
	char *out, *errtxt;
	char perr[PM_TEXT_LEN] = "";
	char *argv[3];
	int status = 0, rc = 0;

	out = calloc(1, PM_CMD_OUT_SIZE);
	errtxt = calloc(1, PM_CMD_ERR_SIZE);
	if (out == NULL || errtxt == NULL) {
		free(out);
		free(errtxt);
		return -1;
	}
	argv[0] = (char *)"/sbin/fdisk";
	argv[1] = disk->name;
	argv[2] = NULL;
	if (run_capture("/sbin/fdisk", argv, out, PM_CMD_OUT_SIZE, errtxt,
	    PM_CMD_ERR_SIZE, &status) == 0 && status == 0) {
		rc = pm_parse_fdisk(out, disk, perr, sizeof perr);
		if (rc < 0)
			note_append(disk->note, sizeof disk->note,
			    "Nie udało się odczytać tablicy GPT/MBR: %s.", perr);
	} else {
		char line[160];

		first_line(errtxt, line, sizeof line);
		note_append(disk->note, sizeof disk->note,
		    "Brak dostępu do tablicy GPT/MBR (fdisk: %s) — wymagane "
		    "uprawnienia administratora.", line);
		rc = -1;
	}
	free(out);
	free(errtxt);
	return rc;
}

/* Read tables and filesystem evidence together, even when the caller can
 * read disklabel directly. Table access alone does not identify ext2/3/4.
 * The helper is read-only; APPLY still rereads independently under doas. */
static int
probe_layout(PmDisk *disk)
{
	char herr[PM_TEXT_LEN];
	int helper = pm_priv_read(disk->name, disk, herr, sizeof herr) == 0;

	if (!helper) {
		int dl_rc = probe_disklabel(disk);
		int fd_rc = probe_fdisk(disk);

		disk->write_allowed = dl_rc >= 0 && fd_rc >= 0;
		note_append(disk->note, sizeof disk->note,
		    "Metadane systemu plików z pomocnika niedostępne: %s.", herr);
	}
	if (!disk->write_allowed && disk->part_count == 0 &&
	    disk->scheme == PM_SCHEME_UNKNOWN)
		note_append(disk->note, sizeof disk->note,
		    "Brak rzeczywistej tablicy partycji w wyniku odczytu.");
	return helper;
}

static void
add_sysctl_disknames(PmDiskList *list)
{
	char *argv[] = { "/sbin/sysctl", "-n", "hw.disknames", NULL };
	char out[4096];
	int rc = -1;

	if (run_capture("/sbin/sysctl", argv, out, sizeof out,
	    NULL, 0, &rc) == 0 && rc == 0 && out[0] != '\0') {
		(void)pm_parse_disknames(out, list);
	}
}

static int
apply_mounts(PmDiskList *list, int allow_add)
{
	struct statfs *mnt = NULL;
	int count, i, applied = 0;
	size_t d;

	count = getmntinfo(&mnt, MNT_NOWAIT);
	if (count <= 0)
		return -1;
	if (!allow_add) {
		for (d = 0; d < list->count; d++)
			pm_disk_clear_mounts(&list->disks[d]);
	}
	for (i = 0; i < count; i++) {
		char dname[PM_NAME_LEN], letter[4];
		PmDisk *disk;
		uint64_t size = 0;

		if (strncmp(mnt[i].f_mntfromname, "/dev/", 5) != 0)
			continue;
		if (pm_dev_to_disk(mnt[i].f_mntfromname, dname, sizeof dname,
		    letter, sizeof letter) != 0)
			continue;
		disk = pm_disklist_find(list, dname);
		if (disk == NULL && allow_add)
			disk = pm_disklist_add_named(list, dname);
		if (disk == NULL)
			continue;
		if (mnt[i].f_blocks > 0)
			size = mnt[i].f_blocks * (uint64_t)mnt[i].f_bsize;
		if (pm_apply_mount_info(disk, mnt[i].f_mntfromname,
		    mnt[i].f_fstypename, mnt[i].f_mntonname, size))
			applied++;
	}
	return applied;
}


/*
 * K-02: jezeli pomocnik nie dostarczyl tozsamosci surowej, plan moze
 * opierac sie wylacznie na DUID/GUID. Brak jakiegokolwiek identyfikatora
 * oznacza nosnik niejednoznaczny - GUI nie pozwoli na zapis.
 */
static void
finalize_identity(PmDisk *disk)
{
	char id[PM_IDENTITY_LEN];

	if (disk == NULL || disk->identity[0] != '\0')
		return;
	if (pm_identity_model(disk, id, sizeof id) == 0) {
		snprintf(disk->identity, sizeof disk->identity, "%s", id);
		snprintf(disk->identity_source,
		    sizeof disk->identity_source, "%s",
		    PM_IDENTITY_SRC_MODEL);
		return;
	}
	snprintf(disk->identity, sizeof disk->identity, "none");
	snprintf(disk->identity_source, sizeof disk->identity_source, "%s",
	    PM_IDENTITY_SRC_NONE);
	disk->write_allowed = 0;
	note_append(disk->note, sizeof disk->note,
	    "Brak trwalej tozsamosci nosnika (DUID/GUID) - zapis zablokowany.");
}

static void *
probe_worker(void *arg)
{
	return probe_layout(arg) ? arg : NULL;
}

int
pm_detect_real(PmDiskList *list, char *err, size_t errlen)
{
	char *bootlog = NULL;
	size_t i;
	int parsed = 0;
	int helper_used = 0;

	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (list == NULL)
		return -1;
	pm_disklist_clear(list);

	bootlog = read_text_file(PM_BOOT_LOG, PM_BOOT_LOG_MAX);
	if (bootlog != NULL) {
		parsed = pm_parse_dmesg(bootlog, list);
		free(bootlog);
		if (parsed <= 0)
			note_append(list->note, sizeof list->note,
			    "Nie rozpoznano dysków w %s.", PM_BOOT_LOG);
	} else {
		note_append(list->note, sizeof list->note,
		    "Nie udało się odczytać %s (%s) — wykrywanie oparte na "
		    "punktach montowania.", PM_BOOT_LOG, strerror(errno));
	}

	add_sysctl_disknames(list);

	if (apply_mounts(list, 1) < 0)
		note_append(list->note, sizeof list->note,
		    "Nie udało się odczytać listy mountów: %s.",
		    strerror(errno));

	for (i = 0; i < list->count; i++) {
		pthread_t worker;
		void *result;

		/* Each probe owns one slot. Finish both before attaching labels. */
		if (i + 1 < list->count && pthread_create(&worker, NULL,
		    probe_worker, &list->disks[i + 1]) == 0) {
			helper_used |= probe_layout(&list->disks[i]);
			pthread_join(worker, &result);
			helper_used |= result != NULL;
			i++;
		} else {
			helper_used |= probe_layout(&list->disks[i]);
		}
	}
	(void)helper_used;

	for (i = 0; i < list->count; i++) {
		PmDisk *disk = &list->disks[i];

		(void)pm_attach_disklabel(disk);
		pm_disk_finalize_geometry(disk);
	}
	/* Mapuj rzeczywiste punkty montowania po podpięciu disklabel i aliasów. */
	(void)apply_mounts(list, 0);

	for (i = 0; i < list->count; i++) {
		PmDisk *disk = &list->disks[i];
		size_t j;
		int mount_only = 1;
		for (j = 0; j < disk->part_count; j++) {
			if (!disk->parts[j].from_mount) {
				mount_only = 0;
				break;
			}
		}
		if (mount_only && disk->part_count > 0)
			note_append(disk->note, sizeof disk->note,
			    "Brak rzeczywistej tablicy partycji — pominięto "
			    "wpisy z mountów. Wymagany odczyt disklabel/fdisk.");
		if (disk->part_count == 0 && disk->mounts[0] != '\0')
			note_append(disk->note, sizeof disk->note,
			    "Punkty montowania (bez tablicy): %s.",
			    disk->mounts);
		if (!disk->size_known)
			note_append(disk->note, sizeof disk->note,
			    "Rozmiar dysku nieznany.");
		{
			char verr[PM_NOTE_LEN];

			if (pm_disk_validate(disk, verr, sizeof verr) != 0) {
				note_append(disk->note, sizeof disk->note,
				    "Uwaga: %s.", verr);
				disk->write_allowed = 0;
			}
			if (disk->scheme == PM_SCHEME_UNKNOWN ||
			    !disk->size_known)
				disk->write_allowed = 0;
			finalize_identity(disk);
			if (disk->write_allowed)
				note_append(disk->note, sizeof disk->note,
				    "Odczyt kompletny — operacje zapisu możliwe "
				    "po autoryzacji doas.");
		}
	}

	if (list->count == 0)
		note_append(list->note, sizeof list->note,
		    "System nie zgłosił żadnych dysków.");
	else
		note_append(list->note, sizeof list->note,
		    "Odczytano %zu dysk(ów). Operacje zapisu wymagają "
		    "kompletnego odczytu i autoryzacji doas.", list->count);
	return (int)list->count;
}

int
pm_detect_device(const char *name, PmDiskList *list, char *err, size_t errlen)
{
	PmDiskList boot;
	PmDisk *disk, *src;
	char *bootlog;
	struct statfs *mnt = NULL;
	int count, i;

	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (list == NULL || name == NULL || name[0] == '\0')
		return -1;
	pm_disklist_clear(list);
	disk = pm_disklist_add_named(list, name);
	if (disk == NULL) {
		snprintf(err, errlen, "Nieprawidłowa nazwa urządzenia");
		return -1;
	}
	snprintf(disk->dev, sizeof disk->dev, "/dev/%sc", name);
	snprintf(disk->bus, sizeof disk->bus, "urządzenie wskazane");
	disk->sector_size = 512;

	/* Metadane z dmesg.boot, jeśli urządzenie tam występuje. */
	pm_disklist_init(&boot);
	bootlog = read_text_file(PM_BOOT_LOG, PM_BOOT_LOG_MAX);
	if (bootlog != NULL) {
		(void)pm_parse_dmesg(bootlog, &boot);
		free(bootlog);
	}
	src = pm_disklist_find(&boot, name);
	if (src != NULL) {
		disk->size = src->size;
		disk->size_known = src->size_known;
		disk->sector_size = src->sector_size != 0 ?
		    src->sector_size : 512;
		snprintf(disk->model, sizeof disk->model, "%s", src->model);
	}
	pm_disklist_clear(&boot);

	(void)probe_layout(disk);
	(void)pm_attach_disklabel(disk);
	pm_disk_finalize_geometry(disk);

	/* Mounty dokładnie tego dysku (po podpięciu disklabel i aliasów). */
	count = getmntinfo(&mnt, MNT_NOWAIT);
	if (count >= 0) {
		pm_disk_clear_mounts(disk);
		for (i = 0; i < count; i++) {
			char dname[PM_NAME_LEN], letter[4];
			uint64_t size = 0;

			if (strncmp(mnt[i].f_mntfromname, "/dev/", 5) != 0)
				continue;
			if (pm_dev_to_disk(mnt[i].f_mntfromname, dname,
			    sizeof dname, letter, sizeof letter) != 0 ||
			    strcmp(dname, name) != 0)
				continue;
			if (mnt[i].f_blocks > 0)
				size = mnt[i].f_blocks * (uint64_t)mnt[i].f_bsize;
			(void)pm_apply_mount_info(disk, mnt[i].f_mntfromname,
			    mnt[i].f_fstypename, mnt[i].f_mntonname, size);
		}
	}
	{
		char verr[PM_NOTE_LEN];

		if (pm_disk_validate(disk, verr, sizeof verr) != 0) {
			note_append(disk->note, sizeof disk->note,
			    "Uwaga: %s.", verr);
			disk->write_allowed = 0;
		}
		if (disk->scheme == PM_SCHEME_UNKNOWN || !disk->size_known)
			disk->write_allowed = 0;
		finalize_identity(disk);
	}
	if (!disk->size_known && disk->part_count == 0)
		note_append(disk->note, sizeof disk->note,
		    "Brak dostępu do urządzenia — zamontuj pm-priv-helper "
		    "jako setgid operator lub użyj doas w backendzie.");
	return 1;
}
