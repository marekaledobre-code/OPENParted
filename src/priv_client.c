/*
 * priv_client.c - klient pomocnika tylko do odczytu.
 *
 * Uruchamia bin/pm-priv-helper (opcjonalnie setgid operator), odbiera
 * sekcje z wynikami disklabel/fdisk i parsuje je tymi samymi, odpornymi
 * parserami co tryb bezpośredni. Brak uprawnień nie jest obchodzony:
 * klient zwraca błąd, a GUI pokazuje ograniczenie.
 */
#include "pm_identity.h"
#include "pm_priv.h"
#include "pm_types.h"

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

#define HELPER_OUT_MAX		(1024 * 1024)
#define HELPER_TIMEOUT_MS	20000
#define MAX_LEAF_PARTS		512

int
pm_priv_helper_path(char *out, size_t outlen)
{
	const char *env = getenv("PM_PRIV_HELPER");
	/*
	 * Najpierw zainstalowany pomocnik (może być setgid operator), dopiero
	 * potem lokalna kopia z katalogu projektu. Odwrotna kolejność
	 * powodowałaby, że setgid-owa instalacja nigdy nie zostałaby użyta.
	 */
	static const char *const paths[] = {
		"/usr/local/libexec/openbsd-partition-manager/pm-priv-helper",
		"/usr/local/libexec/pm-priv-helper",
		"bin/pm-priv-helper",
	};
	size_t i;

	if (env != NULL && env[0] != '\0' && access(env, X_OK) == 0) {
		strlcpy(out, env, outlen);
		return 0;
	}
	for (i = 0; i < sizeof paths / sizeof paths[0]; i++) {
		if (access(paths[i], X_OK) == 0) {
			strlcpy(out, paths[i], outlen);
			return 0;
		}
	}
	return -1;
}

static int
run_helper(const char *helper, const char *device, char *out, size_t outlen,
    int *exit_status)
{
	int pipefd[2], status, timed_out = 0;
	pid_t pid;
	size_t used = 0;
	char *argv[4];

	*exit_status = -1;
	out[0] = '\0';
	if (pipe2(pipefd, O_CLOEXEC) != 0)
		return -1;
	if ((pid = fork()) < 0) {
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
		struct pollfd pfd = { pipefd[0], POLLIN, 0 };
		int pr = poll(&pfd, 1, HELPER_TIMEOUT_MS);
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

/* Zwraca początek treści sekcji po znaczniku bez kopiowania i alokacji. */
static const char *
section_body(const char *buf, const char *marker)
{
	const char *p;

	if (buf == NULL || (p = strstr(buf, marker)) == NULL)
		return NULL;
	p += strlen(marker);
	while (*p == '\n' || *p == '\r')
		p++;
	return p;
}

static int
next_section_line(const char **cursor, char *buf, size_t buflen)
{
	const char *p = *cursor, *nl;
	size_t len;

	if (p == NULL || *p == '\0' || (p[0] == '@' && p[1] == '@'))
		return 0;
	nl = strchr(p, '\n');
	len = nl != NULL ? (size_t)(nl - p) : strlen(p);
	*cursor = nl != NULL ? nl + 1 : p + len;
	if (len >= buflen)
		len = buflen - 1;
	memcpy(buf, p, len);
	buf[len] = '\0';
	return 1;
}

static int
parse_tool_section(char *p,
    int (*parser)(const char *, PmDisk *, char *, size_t),
    PmDisk *disk, char *err, size_t errlen)
{
	char *end;
	int rc;

	if (p[0] == '@' && p[1] == '@')
		return parser("", disk, err, errlen);
	end = strstr(p, "\n@@");
	if (end != NULL)
		*end = '\0';
	rc = parser(p, disk, err, errlen);
	if (end != NULL)
		*end = '\n';
	return rc;
}

static void
collect_leaves(PmPartition *parts, size_t count, PmPartition **out,
    size_t *out_count, size_t max)
{
	size_t i;

	for (i = 0; i < count; i++) {
		PmPartition *p = &parts[i];

		if (!p->has_label && p->child_count == 0 && p->start_known &&
		    p->size_known && *out_count < max)
			out[(*out_count)++] = p;
		if (p->child_count != 0)
			collect_leaves(p->children, p->child_count, out,
			    out_count, max);
	}
}

static int
valid_fs_probe_token(const char *fs)
{
	static const char *const allowed[] = {
		"NTFS", "FAT", "FAT12", "FAT16", "FAT32", "ffs", "ffs1",
		"ffs2", "ext2", "ext3", "ext4", "cd9660", "xfs", "apfs",
		"hfsplus", "btrfs", "linux-swap", "exFAT", "hfs", "udf",
		"nilfs2", "f2fs", "none"
	};
	size_t i;

	for (i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
		if (strcmp(fs, allowed[i]) == 0)
			return 1;
	}
	return 0;
}

static const char *
resolve_ffs_id(const PmPartition *p, const char *fs, uint64_t size,
    uint64_t ffs_size)
{
	const char *def = pm_type_default_fs(p->type);

	if (def == NULL || def[0] == '\0') {
		const PmPartitionType *pt = pm_type_by_guid(p->type_guid);

		if (pt == NULL && p->mbr_type != 0)
			pt = pm_type_by_mbr(p->mbr_type);
		if (pt != NULL)
			def = pt->default_fs;
	}
	if (!pm_fs_foreign_ufs(def))
		return "ffs";
	if (fs[3] != '\0' && ffs_size > 0 && ffs_size <= size)
		return def[0] == 'u' ?
		    (fs[3] == '1' ? "ufs1" : "ufs2") :
		    (fs[3] == '1' ? "ffsv1" : "ffsv2");
	return "none";
}

static void
apply_probes(const char *output, const char *marker, PmDisk *disk, int is_ext)
{
	const char *cur = section_body(output, marker);
	PmPartition *leaves[MAX_LEAF_PARTS];
	size_t nleaves = 0, i;
	char line[256];

	if (cur == NULL || *cur == '\0' || (cur[0] == '@' && cur[1] == '@'))
		return;
	collect_leaves(disk->parts, disk->part_count, leaves, &nleaves,
	    MAX_LEAF_PARTS);
	while (next_section_line(&cur, line, sizeof line)) {
		unsigned long long start, size, ffs_size = 0, ffs_group = 0;
		char fs[16], extra;
		int ready = 0;

		if (is_ext) {
			if (sscanf(line, "%llu %llu %15s %d %c", &start, &size,
			    fs, &ready, &extra) != 4 ||
			    (strcmp(fs, "ext2") != 0 &&
			    strcmp(fs, "ext3") != 0 &&
			    strcmp(fs, "ext4") != 0) ||
			    (ready != 0 && ready != 1))
				continue;
		} else {
			int n = sscanf(line, "%llu %llu %15s %llu %llu %c",
			    &start, &size, fs, &ffs_size, &ffs_group, &extra);

			if ((n != 3 && n != 5) || !valid_fs_probe_token(fs))
				continue;
		}
		for (i = 0; i < nleaves; i++) {
			PmPartition *pt = leaves[i];
			const char *id;

			if (pt->start != start || pt->size != size)
				continue;
			if (is_ext) {
				strlcpy(pt->fs, fs, sizeof pt->fs);
				pt->fs_confirmed = 1;
				pt->ext_resize_ready = ready;
				continue;
			}
			if (strcasecmp(pt->fs, "swap") == 0 &&
			    strcmp(fs, "linux-swap") != 0)
				continue;
			id = strncmp(fs, "ffs", 3) == 0 ?
			    resolve_ffs_id(pt, fs, size, ffs_size) : fs;
			if (strcmp(id, "none") == 0) {
				pt->fs_confirmed = 0;
			} else {
				strlcpy(pt->fs, id, sizeof pt->fs);
				pt->fs_confirmed = 1;
				if (strcmp(id, "ffs") == 0 && ffs_size > 0 &&
				    ffs_size <= size && ffs_group > 0 &&
				    ffs_group <= INT64_MAX) {
					pt->ffs_size_bytes = ffs_size;
					pt->ffs_group_bytes = ffs_group;
				}
			}
		}
	}
}

static void
parse_fs_probes(const char *output, PmDisk *disk)
{
	apply_probes(output, "@@FS@@", disk, 0);
}

static void
parse_ext_probes(const char *output, PmDisk *disk)
{
	/* Old helpers are compatible, fail closed for ext shrink. */
	apply_probes(output, "@@EXT@@", disk, 1);
}

static void
parse_ebr_section(const char *output, PmDisk *disk)
{
	const char *cur = section_body(output, "@@EBR@@");
	uint32_t ess = disk->sector_size != 0 ? disk->sector_size : 512;
	int cleared_slot[4] = { 0, 0, 0, 0 };
	char line[256];

	while (next_section_line(&cur, line, sizeof line)) {
		int slot, log_idx;
		unsigned int mtype;
		unsigned long long start_s, size_s;
		size_t pi;

		if (sscanf(line, "%d %d %u %llu %llu", &slot, &log_idx, &mtype,
		    &start_s, &size_s) != 5 ||
		    slot < 0 || slot > 3 || log_idx < 4 || size_s == 0)
			continue;
		for (pi = 0; pi < disk->part_count; pi++) {
			PmPartition *ext = &disk->parts[pi], *lp;

			if (!pm_is_mbr_extended(ext) ||
			    ext->index != (uint64_t)slot)
				continue;
			if (!cleared_slot[slot]) {
				size_t ci;

				for (ci = 0; ci < ext->child_count; ci++) {
					free(ext->children[ci].children);
					ext->children[ci].children = NULL;
				}
				ext->child_count = 0;
				cleared_slot[slot] = 1;
			}
			lp = pm_part_add_child(ext, PM_KIND_LOGICAL);
			if (lp != NULL) {
				snprintf(lp->id, sizeof lp->id, "MBR %d",
				    log_idx);
				pm_mbr_type_name(mtype, lp->type,
				    sizeof lp->type);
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

static void
parse_identity(const char *out, PmDisk *disk)
{
	const char *ip = strstr(out, "identity=");
	const char *sp;
	char idbuf[PM_IDENTITY_LEN];
	size_t k = 0;

	if (ip == NULL)
		return;
	ip += 9;
	while (k + 1 < sizeof idbuf && ip[k] != '\n' && ip[k] != '\r' &&
	    ip[k] != '\0') {
		idbuf[k] = ip[k];
		k++;
	}
	idbuf[k] = '\0';
	if (!pm_identity_valid(idbuf))
		return;
	strlcpy(disk->identity, idbuf, sizeof disk->identity);
	sp = strstr(out, "identity_source=");
	strlcpy(disk->identity_source,
	    (sp != NULL && strncmp(sp, "identity_source=raw", 19) == 0) ?
	    PM_IDENTITY_SRC_RAW : PM_IDENTITY_SRC_MODEL,
	    sizeof disk->identity_source);
}

static void
format_helper_error(const char *out, const char *device, int status,
    char *err, size_t errlen)
{
	const char *p = section_body(out, "@@DISKLABEL@@");
	char line[200];
	size_t n = 0;

	/*
	 * Nie pokazuj surowych znaczników protokołu. Wybierz pierwszą linię
	 * komunikatu narzędzia i utnij wszystko od "@@".
	 */
	line[0] = '\0';
	if (p != NULL) {
		while (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t')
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
		snprintf(line, sizeof line, "brak szczegółów (kod %d)", status);
	snprintf(err, errlen,
	    "Pomocnik nie ma uprawnień do odczytu %s (kod %d): %s",
	    device, status, line);
}

int
pm_priv_read(const char *device, PmDisk *disk, char *err, size_t errlen)
{
	char helper[512], perr[256];
	char *out, *dl, *fd_out;
	PmDisk tmp;
	int status = -1, dl_st, fd_st, dl_rc, fd_rc, full_ok;

	if (device == NULL || disk == NULL)
		return -1;
	if (pm_priv_helper_path(helper, sizeof helper) != 0) {
		snprintf(err, errlen,
		    "Brak pm-priv-helper (nie zainstalowany lub brak prawa "
		    "wykonania)");
		return -1;
	}
	out = malloc(HELPER_OUT_MAX);
	if (out == NULL) {
		snprintf(err, errlen, "Brak pamięci");
		return -1;
	}
	memset(&tmp, 0, sizeof tmp);
	if (run_helper(helper, device, out, HELPER_OUT_MAX, &status) != 0) {
		snprintf(err, errlen, "Pomocnik nie odpowiedział");
		goto fail;
	}
	if (strncmp(out, "PM_PRIV_HELPER 1", 16) != 0) {
		snprintf(err, errlen, "Nieprawidłowa odpowiedź pomocnika");
		goto fail;
	}
	if (status != 0) {
		format_helper_error(out, device, status, err, errlen);
		goto fail;
	}
	dl = (char *)section_body(out, "@@DISKLABEL@@");
	fd_out = (char *)section_body(out, "@@FDISK@@");
	if (dl == NULL || fd_out == NULL) {
		snprintf(err, errlen, "Pomocnik zwrócił niepełne sekcje");
		goto fail;
	}

	/* Parsujemy do kopii metadanych bez starych partycji. */
	tmp = *disk;
	tmp.parts = NULL;
	tmp.part_count = tmp.part_cap = 0;
	tmp.has_disklabel = 0;
	tmp.scheme = PM_SCHEME_NONE;

	fd_rc = parse_tool_section(fd_out, pm_parse_fdisk, &tmp, perr,
	    sizeof perr);
	parse_ebr_section(out, &tmp);
	dl_rc = parse_tool_section(dl, pm_parse_disklabel, &tmp, perr,
	    sizeof perr);
	if (fd_rc < 0 && dl_rc < 0) {
		snprintf(err, errlen,
		    "Pomocnik odczytał dane, ale nie udało się ich rozpoznać");
		goto fail;
	}
	(void)pm_attach_disklabel(&tmp);
	parse_fs_probes(out, &tmp);
	parse_ext_probes(out, &tmp);
	if (strstr(out, "@@EXT@@") == NULL)
		strlcpy(tmp.note,
		    "Pomocnik nie udostępnia metadanych EXT; zainstaluj "
		    "pomocnik z tego samego wydania OPENParted.",
		    sizeof tmp.note);
	if (pm_disk_validate(&tmp, perr, sizeof perr) != 0) {
		snprintf(err, errlen, "Model z pomocnika niespójny: %s", perr);
		goto fail;
	}

	dl_st = status_value(out, "disklabel_status=");
	fd_st = status_value(out, "fdisk_status=");
	full_ok = (dl_st == 0 && fd_st == 0 && dl_rc >= 0 && fd_rc >= 0);
	parse_identity(out, &tmp);
	pm_disk_free(disk);
	*disk = tmp;
	disk->write_allowed = full_ok ? 1 : 0;
	if (disk->note[0] != '\0')
		strlcat(disk->note, " ", sizeof disk->note);
	strlcat(disk->note, full_ok ?
	    "Odczyt pełnej tablicy przez pm-priv-helper; "
	    "zapis wymaga doas i osobnego backendu." :
	    "Odczyt częściowy przez pm-priv-helper — disklabel_status/"
	    "fdisk_status niezerowy; zapis zablokowany.",
	    sizeof disk->note);
	free(out);
	return 0;

fail:
	pm_disk_free(&tmp);
	free(out);
	return -1;
}
