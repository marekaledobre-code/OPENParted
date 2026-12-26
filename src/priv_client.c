/*
 * priv_client.c - klient pomocnika tylko do odczytu.
 *
 * Uruchamia bin/pm-priv-helper (opcjonalnie setgid operator), odbiera
 * sekcje z wynikami disklabel/fdisk i parsuje je tymi samymi, odpornymi
 * parserami co tryb bezpośredni. Brak uprawnień nie jest obchodzony:
 * klient zwraca błąd, a GUI pokazuje ograniczenie.
 */
#include "pm_priv.h"
#include "pm_types.h"

#include "pm_identity.h"

#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HELPER_OUT_MAX (1024 * 1024)

int
pm_priv_helper_path(char *out, size_t outlen)
{
	const char *env = getenv("PM_PRIV_HELPER");
	/*
	 * Najpierw zainstalowany pomocnik (może być setgid operator), dopiero
	 * potem lokalna kopia z katalogu projektu. Odwrotna kolejność
	 * powodowałaby, że setgid-owa instalacja nigdy nie zostałaby użyta.
	 */
	const char *paths[] = {
		"/usr/local/libexec/openbsd-partition-manager/pm-priv-helper",
		"/usr/local/libexec/pm-priv-helper",
		"bin/pm-priv-helper",
	};
	size_t i;

	if (env != NULL && env[0] != '\0' && access(env, X_OK) == 0) {
		snprintf(out, outlen, "%s", env);
		return 0;
	}
	for (i = 0; i < sizeof paths / sizeof paths[0]; i++) {
		if (access(paths[i], X_OK) == 0) {
			snprintf(out, outlen, "%s", paths[i]);
			return 0;
		}
	}
	return -1;
}

static int
run_helper(const char *helper, const char *device, char *out, size_t outlen,
    int *exit_status)
{
	int pipefd[2];
	pid_t pid;
	size_t used = 0;
	int status, timed_out = 0;
	char *argv[4];

	*exit_status = -1;
	out[0] = '\0';
	if (pipe2(pipefd, O_CLOEXEC) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		argv[0] = (char *)helper;
		argv[1] = (char *)"--read";
		argv[2] = (char *)device;
		argv[3] = NULL;
		execv(helper, argv);
		_exit(127);
	}
	close(pipefd[1]);
	for (;;) {
		struct pollfd pfd;
		int pr;
		ssize_t n;

		pfd.fd = pipefd[0];
		pfd.events = POLLIN;
		pr = poll(&pfd, 1, 20000);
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

/* Wycina sekcję pomiędzy markerem a następnym "@@" (bez samego markera). */
static char *
extract_section(const char *buf, const char *marker)
{
	const char *p, *end;
	char *out;
	size_t len;

	p = strstr(buf, marker);
	if (p == NULL)
		return NULL;
	p += strlen(marker);
	while (*p == '\n' || *p == '\r')
		p++;
	end = strstr(p, "\n@@");
	if (end == NULL)
		end = p + strlen(p);
	len = (size_t)(end - p);
	out = calloc(1, len + 1);
	if (out == NULL)
		return NULL;
	memcpy(out, p, len);
	return out;
}

static void
apply_ext_probe(PmPartition *parts, size_t count, uint64_t start, uint64_t size,
    const char *fs, int ready)
{
	size_t i;
	for (i = 0; i < count; i++) {
		PmPartition *p = &parts[i];
		if (!p->has_label && p->child_count == 0 && p->start_known && p->size_known &&
		    p->start == start && p->size == size) {
			snprintf(p->fs, sizeof p->fs, "%s", fs);
			p->fs_confirmed = 1;
			p->ext_resize_ready = ready;
		}
		if (p->child_count) apply_ext_probe(p->children, p->child_count, start, size, fs, ready);
	}
}

static int
valid_fs_probe_token(const char *fs)
{
	static const char *const allowed[] = {
		"NTFS", "FAT", "FAT12", "FAT16", "FAT32", "ffs", "ffs1", "ffs2", "ext2", "ext3", "ext4",
		"cd9660", "xfs", "apfs", "hfsplus", "btrfs",
		"linux-swap", "exFAT", "hfs", "udf", "nilfs2", "f2fs", "none"
	};
	size_t i;

	for (i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
		if (strcmp(fs, allowed[i]) == 0)
			return 1;
	}
	return 0;
}

static void
apply_fs_probe(PmPartition *parts, size_t count, uint64_t start, uint64_t size,
    const char *fs, uint64_t ffs_size, uint64_t ffs_group)
{
	size_t i;

	for (i = 0; i < count; i++) {
		PmPartition *p = &parts[i];

		if (!p->has_label && p->child_count == 0 && p->start_known &&
		    p->size_known && p->start == start && p->size == size &&
		    (strcasecmp(p->fs, "swap") != 0 || strcmp(fs, "linux-swap") == 0)) {
			const char *id = fs;

			if (!strncmp(fs, "ffs", 3)) {
				const char *def = pm_type_default_fs(p->type);
				if (def == NULL || def[0] == '\0') {
					const PmPartitionType *pt = pm_type_by_guid(p->type_guid);
					if (pt == NULL && p->mbr_type != 0)
						pt = pm_type_by_mbr(p->mbr_type);
					if (pt != NULL)
						def = pt->default_fs;
				}
				id = "ffs";
				if (pm_fs_foreign_ufs(def)) {
					id = "none";
					if (fs[3] && ffs_size > 0 && ffs_size <= size)
						id = def[0] == 'u' ?
						    (fs[3] == '1' ? "ufs1" : "ufs2") :
						    (fs[3] == '1' ? "ffsv1" : "ffsv2");
				}
			}
			if (strcmp(id, "none") == 0) {
				p->fs_confirmed = 0;
			} else {
				snprintf(p->fs, sizeof p->fs, "%s", id);
				p->fs_confirmed = 1;
				if (strcmp(id, "ffs") == 0 && ffs_size <= size &&
				    ffs_size > 0 && ffs_group > 0 && ffs_group <= INT64_MAX) {
					p->ffs_size_bytes = ffs_size;
					p->ffs_group_bytes = ffs_group;
				}
			}
		}
		if (p->child_count)
			apply_fs_probe(p->children, p->child_count, start, size, fs, ffs_size, ffs_group);
	}
}

static void
parse_fs_probes(const char *output, PmDisk *disk)
{
	char *section = extract_section(output, "@@FS@@"), *next, *line;

	if (section == NULL)
		return;
	next = section;
	while ((line = strsep(&next, "\n")) != NULL) {
		unsigned long long start, size, ffs_size = 0, ffs_group = 0;
		char fs[16], extra;
		int n = sscanf(line, "%llu %llu %15s %llu %llu %c", &start, &size,
		    fs, &ffs_size, &ffs_group, &extra);

		if ((n != 3 && n != 5) || !valid_fs_probe_token(fs))
			continue;
		apply_fs_probe(disk->parts, disk->part_count, start, size, fs, ffs_size, ffs_group);
	}
	free(section);
}

static void
parse_ext_probes(const char *output, PmDisk *disk)
{
	char *section = extract_section(output, "@@EXT@@"), *next, *line;
	if (section == NULL) return; /* Old helpers are compatible, fail closed for ext shrink. */
	next = section;
	while ((line = strsep(&next, "\n")) != NULL) {
		unsigned long long start, size;
		char fs[16], extra;
		int ready;
		if (sscanf(line, "%llu %llu %15s %d %c", &start, &size, fs, &ready, &extra) != 4 ||
		    (strcmp(fs, "ext2") && strcmp(fs, "ext3") && strcmp(fs, "ext4")) ||
		    (ready != 0 && ready != 1)) continue;
		apply_ext_probe(disk->parts, disk->part_count, start, size, fs, ready);
	}
	free(section);
}

static int
status_value(const char *buf, const char *key)
{
	const char *p = strstr(buf, key);
	char *end = NULL;
	long v;

	if (p == NULL)
		return -1;
	p += strlen(key);
	v = strtol(p, &end, 10);
	if (end == p || v < 0 || v > 255)
		return -1;
	return (int)v;
}

int
pm_priv_read(const char *device, PmDisk *disk, char *err, size_t errlen)
{
	char helper[512];
	char *out, *dl = NULL, *fd_out = NULL;
	PmDisk tmp;
	int status = -1;
	int dl_rc = -1, fd_rc = -1;
	char perr[256];

	if (device == NULL || disk == NULL)
		return -1;
	if (pm_priv_helper_path(helper, sizeof helper) != 0) {
		snprintf(err, errlen,
		    "Brak pm-priv-helper (nie zainstalowany lub brak prawa "
		    "wykonania)");
		return -1;
	}
	out = calloc(1, HELPER_OUT_MAX);
	if (out == NULL) {
		snprintf(err, errlen, "Brak pamięci");
		return -1;
	}
	if (run_helper(helper, device, out, HELPER_OUT_MAX, &status) != 0) {
		snprintf(err, errlen, "Pomocnik nie odpowiedział");
		free(out);
		return -1;
	}
	if (strncmp(out, "PM_PRIV_HELPER 1", 16) != 0) {
		snprintf(err, errlen, "Nieprawidłowa odpowiedź pomocnika");
		free(out);
		return -1;
	}
	if (status != 0) {
		char line[200];
		const char *p;
		size_t n = 0;

		/*
		 * Nie pokazuj surowych znaczników protokołu. Wybierz pierwszą
		 * linię komunikatu narzędzia i utnij wszystko od "@@".
		 */
		line[0] = '\0';
		p = strstr(out, "@@DISKLABEL@@");
		if (p != NULL) {
			p += strlen("@@DISKLABEL@@");
			while (*p == '\n' || *p == '\r' || *p == ' ' ||
			    *p == '\t')
				p++;
			while (*p != '\0' && *p != '\n' && *p != '\r' &&
			    n + 1 < sizeof line) {
				if (p[0] == '@' && p[1] == '@')
					break;
				line[n++] = *p++;
			}
			line[n] = '\0';
		}
		if (line[0] == '\0')
			snprintf(line, sizeof line,
			    "brak szczegółów (kod %d)", status);
		snprintf(err, errlen,
		    "Pomocnik nie ma uprawnień do odczytu %s (kod %d): %s",
		    device, status, line);
		free(out);
		return -1;
	}
	dl = extract_section(out, "@@DISKLABEL@@");
	fd_out = extract_section(out, "@@FDISK@@");
	if (dl == NULL || fd_out == NULL) {
		snprintf(err, errlen, "Pomocnik zwrócił niepełne sekcje");
		free(out);
		free(dl);
		free(fd_out);
		return -1;
	}

	/* Parsujemy do kopii metadanych bez starych partycji. */
	tmp = *disk;
	tmp.parts = NULL;
	tmp.part_count = tmp.part_cap = 0;
	tmp.has_disklabel = 0;
	tmp.scheme = PM_SCHEME_NONE;
	fd_rc = pm_parse_fdisk(fd_out, &tmp, perr, sizeof perr);
	{
		char *ebr_sec = extract_section(out, "@@EBR@@");
		if (ebr_sec != NULL) {
			char *next = ebr_sec, *line;
			uint32_t ess = tmp.sector_size != 0 ? tmp.sector_size : 512;
			int cleared_slot[4] = { 0, 0, 0, 0 };
			while ((line = strsep(&next, "\n")) != NULL) {
				int slot, log_idx;
				unsigned int mtype;
				unsigned long long start_s, size_s;
				size_t pi;
				if (sscanf(line, "%d %d %u %llu %llu", &slot, &log_idx,
				    &mtype, &start_s, &size_s) != 5 ||
				    slot < 0 || slot > 3 || log_idx < 4 || size_s == 0)
					continue;
				for (pi = 0; pi < tmp.part_count; pi++) {
					if (pm_is_mbr_extended(&tmp.parts[pi]) &&
					    tmp.parts[pi].index == (uint64_t)slot) {
						PmPartition *lp;
						if (!cleared_slot[slot]) {
							size_t ci;
							for (ci = 0; ci < tmp.parts[pi].child_count; ci++) {
								free(tmp.parts[pi].children[ci].children);
								tmp.parts[pi].children[ci].children = NULL;
							}
							tmp.parts[pi].child_count = 0;
							cleared_slot[slot] = 1;
						}
						lp = pm_part_add_child(&tmp.parts[pi], PM_KIND_LOGICAL);
						if (lp != NULL) {
							snprintf(lp->id, sizeof lp->id, "MBR %d", log_idx);
							pm_mbr_type_name(mtype, lp->type, sizeof lp->type);
							lp->mbr_type = mtype;
							lp->index = (uint64_t)log_idx;
							lp->sector_size = ess;
							lp->start = (uint64_t)start_s * ess;
							lp->size = (uint64_t)size_s * ess;
							lp->start_known = 1;
							lp->size_known = 1;
						}
						break;
					}
				}
			}
			free(ebr_sec);
		}
	}
	dl_rc = pm_parse_disklabel(dl, &tmp, perr, sizeof perr);
	if (fd_rc < 0 && dl_rc < 0) {
		snprintf(err, errlen,
		    "Pomocnik odczytał dane, ale nie udało się ich rozpoznać");
		free(out);
		free(dl);
		free(fd_out);
		return -1;
	}
	(void)pm_attach_disklabel(&tmp);
	parse_fs_probes(out, &tmp);
	parse_ext_probes(out, &tmp);
	if (strstr(out, "@@EXT@@") == NULL)
		snprintf(tmp.note, sizeof tmp.note,
		    "Pomocnik nie udostępnia metadanych EXT; zainstaluj pomocnik "
		    "z tego samego wydania OPENParted.");
	if (pm_disk_validate(&tmp, perr, sizeof perr) != 0) {
		snprintf(err, errlen, "Model z pomocnika niespójny: %s", perr);
		pm_disk_free(&tmp);
		free(out);
		free(dl);
		free(fd_out);
		return -1;
	}
	{
		int dl_st = status_value(out, "disklabel_status=");
		int fd_st = status_value(out, "fdisk_status=");
		int full_ok = (dl_st == 0 && fd_st == 0 &&
		    dl_rc >= 0 && fd_rc >= 0);

		/*
		 * Tozsamosc nosnika z nowego pomocnika (K-02). Stary
		 * pomocnik jej nie zwraca; wtedy pozostaje tozsamosc
		 * modelowa, ktora wykrywanie uzupelnia osobno.
		 */
		{
			const char *ip = strstr(out, "identity=");
			const char *sp = strstr(out,
			    "identity_source=");

			if (ip != NULL && strncmp(ip, "identity=", 9) == 0) {
				char idbuf[PM_IDENTITY_LEN];
				size_t k = 0;

				ip += 9;
				while (k + 1 < sizeof idbuf &&
				    ip[k] != '\n' && ip[k] != '\r' &&
				    ip[k] != '\0') {
					idbuf[k] = ip[k];
					k++;
				}
				idbuf[k] = '\0';
				if (pm_identity_valid(idbuf)) {
					snprintf(tmp.identity,
					    sizeof tmp.identity, "%s", idbuf);
					snprintf(tmp.identity_source,
					    sizeof tmp.identity_source,
					    "%s",
					    (sp != NULL &&
					    strncmp(sp, "identity_source=raw", 19)
					    == 0) ? PM_IDENTITY_SRC_RAW :
					    PM_IDENTITY_SRC_MODEL);
				}
			}
		}
		pm_disk_free(disk);
		*disk = tmp;
		disk->write_allowed = full_ok ? 1 : 0;
		if (full_ok) {
			size_t used = strlen(disk->note);
			snprintf(disk->note + used, sizeof disk->note - used,
			    "%sOdczyt pełnej tablicy przez pm-priv-helper; "
			    "zapis wymaga doas i osobnego backendu.",
			    used ? " " : "");
		} else {
			snprintf(disk->note + strlen(disk->note),
			    sizeof disk->note - strlen(disk->note),
			    "%s%s",
			    disk->note[0] != '\0' ? " " : "",
			    "Odczyt częściowy przez pm-priv-helper — disklabel_status/"
			    "fdisk_status niezerowy; zapis zablokowany.");
		}
	}
	free(out);
	free(dl);
	free(fd_out);
	return 0;
}
