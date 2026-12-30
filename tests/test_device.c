/*
 * test_device.c - testy backendu urządzeń (0.3).
 *
 * Nie wykonuje żadnego zapisu na urządzenie. Sprawdza plan, mount,
 * odmowę euid!=0, ścieżki planu, doas -C/-n oraz walidację formatowania
 * partycji disklabel.
 */
#include "pm_device.h"
#include "pm_identity.h"
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;
static int failures;

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond) {
		printf("DEV OK   %s\n", msg);
	} else {
		printf("DEV FAIL %s\n", msg);
		failures++;
	}
}

static int
run_capture(char *const argv[], char *out, size_t outlen, int *status)
{
	int pipefd[2];
	pid_t pid;
	size_t used = 0;
	int st;

	out[0] = '\0';
	if (pipe(pipefd) != 0)
		return -1;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		execv(argv[0], argv);
		_exit(127);
	}
	close(pipefd[1]);
	while (used + 1 < outlen) {
		ssize_t n = read(pipefd[0], out + used, outlen - 1 - used);

		if (n <= 0)
			break;
		used += (size_t)n;
	}
	out[used] = '\0';
	close(pipefd[0]);
	if (waitpid(pid, &st, 0) < 0)
		return -1;
	*status = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
	return 0;
}

static void
make_disk(PmDisk *d, const char *name)
{
	PmPartition *p, *c;

	memset(d, 0, sizeof *d);
	snprintf(d->name, sizeof d->name, "%s", name);
	d->scheme = PM_SCHEME_GPT;
	d->sector_size = 512;
	d->total_sectors = 200000;
	d->size = d->total_sectors * 512;
	d->size_known = 1;
	d->first_usable_lba = 34;
	d->last_usable_lba = 199966;
	d->gpt_entry_count = 128;
	d->gpt_entry_size = 128;
	p = pm_disk_add_part(d, PM_KIND_GPT);
	snprintf(p->id, sizeof p->id, "GPT 1");
	snprintf(p->type, sizeof p->type, "OpenBSD");
	p->index = 1;
	p->sector_size = 512;
	p->start = 2048ULL * 512;
	p->size = 40960ULL * 512;
	p->start_known = 1;
	p->size_known = 1;
	p->has_label = 1;
	c = pm_part_add_child(p, PM_KIND_LABEL);
	snprintf(c->id, sizeof c->id, "a");
	snprintf(c->type, sizeof c->type, "disklabel");
	snprintf(c->fs, sizeof c->fs, "ffs");
	c->index = 0;
	c->sector_size = 512;
	c->start = 4096ULL * 512;
	c->size = 32768ULL * 512;
	c->start_known = 1;
	c->size_known = 1;
}

static void
make_plan(PmPlan *plan, PmOpKind kind, const char *target)
{
	memset(plan, 0, sizeof *plan);
	plan->ops[0].kind = kind;
	plan->ops[0].level = PM_KIND_LABEL;
	if (target != NULL)
		snprintf(plan->ops[0].target_id,
		    sizeof plan->ops[0].target_id, "%s", target);
	plan->count = 1;
}

/*
 * Docelowy układ PQI: rozwiązanie liter urządzenia po zapisie.
 * Model z kolejki ma partycję disklabel o id "a"; model odczytany
 * z urządzenia ma id "sd1a". Backend musi znaleźć obie litery
 * (a dla FFS i i dla aliasu FAT32) po geometrii.
 */
static void
check_pqi_letters(void)
{
	const char *fdisk_txt =
	    "Disk: sd1\tgeometry: 245/255/63 [3948544 Sectors]\n"
	    "Offset: 0\tSignature: 0xAA55\n"
	    "            Starting         Ending         LBA Info:\n"
	    " #: id      C   H  S -      C   H  S [       start:        size ]\n"
	    "------------------------------------------------------------------------\n"
	    " 0: A6      0   2  1 -    130 221 63 [        2048:     1048576 ] OpenBSD\n"
	    " 1: 0C    130 222  1 -    245  84 18 [     1050624:     2897920 ] Win95 FAT32L\n";
	const char *dl_txt =
	    "# /dev/rsd1c:\n"
	    "bytes/sector: 512\n"
	    "total sectors: 3948544\n"
	    "16 partitions:\n"
	    "  a:          1048576             2048  4.2BSD\n"
	    "  c:          3948544                0  unused\n"
	    "  i:          2897920          1050624   MSDOS\n";
	PmDisk target, live;
	PmPartition *p, *c;
	char err[512] = "";
	char letter = '\0';

	/* Model po zapisie (identyfikatory z kolejki). */
	memset(&target, 0, sizeof target);
	snprintf(target.name, sizeof target.name, "sd1");
	target.scheme = PM_SCHEME_MBR;
	target.sector_size = 512;
	target.total_sectors = 3948544;
	target.size = 3948544ULL * 512;
	target.size_known = 1;
	target.first_usable_lba = 2048;
	target.last_usable_lba = 3948543;
	p = pm_disk_add_part(&target, PM_KIND_MBR);
	snprintf(p->id, sizeof p->id, "MBR 0");
	snprintf(p->type, sizeof p->type, "OpenBSD");
	p->mbr_type = 0xA6;
	p->index = 0;
	p->sector_size = 512;
	p->start = 2048ULL * 512;
	p->size = 1048576ULL * 512;
	p->start_known = 1;
	p->size_known = 1;
	p->has_label = 1;
	c = pm_part_add_child(p, PM_KIND_LABEL);
	snprintf(c->id, sizeof c->id, "a");
	snprintf(c->fs, sizeof c->fs, "ffs");
	c->index = 0;
	c->sector_size = 512;
	c->start = 2048ULL * 512;
	c->size = 1048576ULL * 512;
	c->start_known = 1;
	c->size_known = 1;
	p = pm_disk_add_part(&target, PM_KIND_MBR);
	snprintf(p->id, sizeof p->id, "MBR 1");
	snprintf(p->type, sizeof p->type, "FAT32");
	snprintf(p->fs, sizeof p->fs, "FAT32");
	p->mbr_type = 0x0C;
	p->index = 1;
	p->sector_size = 512;
	p->start = 1050624ULL * 512;
	p->size = 2897920ULL * 512;
	p->start_known = 1;
	p->size_known = 1;

	/* Model odczytany z urządzenia (id "sd1a", alias "i"). */
	memset(&live, 0, sizeof live);
	snprintf(live.name, sizeof live.name, "sd1");
	live.sector_size = 512;
	check(pm_parse_fdisk(fdisk_txt, &live, err, sizeof err) == 2,
	    "PQI: fdisk docelowego układu");
	check(pm_parse_disklabel(dl_txt, &live, err, sizeof err) == 2,
	    "PQI: disklabel z wpisem aliasu i");
	(void)pm_attach_disklabel(&live);
	pm_disk_finalize_geometry(&live);
	check(live.part_count == 2 && live.parts[0].child_count == 1 &&
	    strcmp(live.parts[0].children[0].id, "sd1a") == 0,
	    "PQI: etykieta urządzenia ma id sd1a (inny niż a)");
	check(live.part_count == 2 &&
	    pm_partition_device_letter(&live.parts[1]) == 'i',
	    "PQI: alias FAT32 ma literę i");

	check(pm_device_resolve_letter(&live, &target.parts[0].children[0],
	    &letter, err, sizeof err) == 0 && letter == 'a',
	    "PQI: rozwiązano literę a mimo id sd1a");
	check(pm_device_resolve_letter(&live, &target.parts[1], &letter,
	    err, sizeof err) == 0 && letter == 'i',
	    "PQI: rozwiązano literę i dla FAT32 po geometrii");

	pm_disk_free(&target);
	pm_disk_free(&live);
}


/*
 * K-02: tozsamosc nosnika musi byc liczona z zawartosci, byc powtarzalna
 * i zmieniac sie po zmianie danych. Model bez DUID/GUID jest niejednoznaczny.
 */
static void
identity_tests(void)
{
	unsigned char d[32];
	char hex[65], id1[65], id2[65], id3[65];
	char err[128];
	char path[] = "/tmp/pmid.XXXXXX";
	static const char zeros[65] =
	    "0000000000000000000000000000000000000000000000000000000000000000";
	PmDisk disk;
	int fd;
	uint64_t total = 2ULL * 1024 * 1024;

	/* SHA-256: wektor FIPS 180-4 dla "abc". */
	pm_sha256("abc", 3, d);
	pm_sha256_hex(d, hex, sizeof hex);
	check(strcmp(hex,
	    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
	    == 0, "SHA-256 zgodny z wektorem FIPS");
	check(pm_identity_valid(hex), "tozsamosc 64 hex jest poprawna");
	check(!pm_identity_valid("abc") && !pm_identity_valid(zeros + 1),
	    "odrzucono nieprawidlowa dlugosc tozsamosci");
	check(pm_identity_equal(hex, hex), "rowne tozsamosci sa rowne");
	check(!pm_identity_equal(hex, zeros),
	    "rozne tozsamosci nie sa rowne");

	fd = mkstemp(path);
	check(fd >= 0, "utworzono plik testowy tozsamosci");
	if (fd >= 0) {
		unsigned char mbr[512];

		memset(mbr, 0, sizeof mbr);
		mbr[510] = 0x55;
		mbr[511] = 0xaa;
		check(ftruncate(fd, (off_t)total) == 0, "rozmiar pliku testowego");
		check(pwrite(fd, mbr, sizeof mbr, 0) == (ssize_t)sizeof mbr,
		    "zapisano sektor 0");
		/* Regresja: granice sprawdza pełny sektor, nie 1 bajt raw c. */
		check(pm_identity_check_capacity_fd(fd, total, 512,
		    err, sizeof err) == 0,
		    "pojemnosc MBR potwierdzona na granicy sektorow");
		check(pm_identity_check_capacity_fd(fd, total + 512, 512,
		    err, sizeof err) != 0 &&
		    strstr(err, "mniejszy") != NULL,
		    "mniejszy nosnik jest odrzucony");
		check(pm_identity_check_capacity_fd(fd, total - 512, 512,
		    err, sizeof err) != 0 &&
		    strstr(err, "większy") != NULL,
		    "wiekszy nosnik jest odrzucony");
		check(pm_identity_medium_fd(fd, total, 512, id1, sizeof id1,
		    err, sizeof err) == 0, "liczenie tozsamosci nosnika");
		check(pm_identity_medium_fd(fd, total, 512, id2, sizeof id2,
		    err, sizeof err) == 0 && strcmp(id1, id2) == 0,
		    "tozsamosc jest powtarzalna");
		/* Zmiana jednego bajtu kodu rozruchowego zmienia tozsamosc. */
		check(pwrite(fd, "X", 1, 440) == 1, "zmiana bajtu nosnika");
		check(pm_identity_medium_fd(fd, total, 512, id3, sizeof id3,
		    err, sizeof err) == 0 && strcmp(id1, id3) != 0,
		    "zmiana zawartosci zmienia tozsamosc");
		close(fd);
		unlink(path);
	}

	/* Model z DUID: tozsamosc modelowa dozwolona i powtarzalna. */
	memset(&disk, 0, sizeof disk);
	disk.scheme = PM_SCHEME_MBR;
	disk.sector_size = 512;
	disk.total_sectors = 4096;
	disk.size = 4096ULL * 512;
	disk.size_known = 1;
	snprintf(disk.duid, sizeof disk.duid, "0123456789abcdef");
	check(pm_identity_model(&disk, id1, sizeof id1) == 0 &&
	    pm_identity_model(&disk, id2, sizeof id2) == 0 &&
	    strcmp(id1, id2) == 0,
	    "model z DUID ma powtarzalna tozsamosc");

	/* Model bez jakiegokolwiek identyfikatora jest niejednoznaczny. */
	memset(&disk, 0, sizeof disk);
	disk.scheme = PM_SCHEME_MBR;
	disk.sector_size = 512;
	disk.total_sectors = 4096;
	disk.size = 4096ULL * 512;
	disk.size_known = 1;
	check(pm_identity_model(&disk, id1, sizeof id1) != 0,
	    "model bez DUID/GUID jest odrzucany jako niejednoznaczny");

	/*
	 * Format disklabel(8) uzywa "bytes/sector:", a nie "sectorsize:".
	 * Ten test pilnuje, ze pomocnik i backend czytaja realny format.
	 */
	{
		uint32_t lss = 0;
		uint64_t ltotal = 0;
		const char *label =
		    "type: SCSI\ndisk: test\nbytes/sector: 512\n"
		    "total sectors: 3948544\n";

		check(pm_identity_label_geometry(label, &lss, &ltotal) == 0 &&
		    lss == 512 && ltotal == 3948544ULL,
		    "geometria z realnego formatu disklabel");
		check(pm_identity_label_geometry("type: SCSI\n", &lss,
		    &ltotal) != 0,
		    "brak geometrii w tekscie jest wykrywany");
	}
}


static int
write_small_file(const char *path, const char *data, mode_t mode)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
	size_t len = strlen(data);

	if (fd < 0)
		return -1;
	if (len > 0 && write(fd, data, len) != (ssize_t)len) {
		close(fd);
		return -1;
	}
	close(fd);
	return chmod(path, mode);
}

static void
populate_sample_tree(const char *root, int corrupt_byte, int bad_mode,
    int bad_symlink, int break_hardlink, int bad_mtime, int bad_flag,
    int drop_file)
{
	char p1[512], p2[512], p3[512], p4[512], p5[512], p6[512];
	struct timespec ts[2];

	snprintf(p1, sizeof p1, "%s/sub", root);
	mkdir(p1, 0750);
	snprintf(p2, sizeof p2, "%s/sub/a.txt", root);
	write_small_file(p2, corrupt_byte ? "hello-openparted!" : "hello-openparted.",
	    bad_mode ? 0600 : 0640);
	snprintf(p3, sizeof p3, "%s/empty", root);
	if (!drop_file)
		write_small_file(p3, "", 0644);
	snprintf(p4, sizeof p4, "%s/hl1", root);
	snprintf(p5, sizeof p5, "%s/hl2", root);
	write_small_file(p4, "shared-hardlink-data", 0644);
	if (break_hardlink)
		write_small_file(p5, "shared-hardlink-data", 0644);
	else
		(void)link(p4, p5);
	snprintf(p6, sizeof p6, "%s/sym", root);
	(void)symlink(bad_symlink ? "sub/wrong.txt" : "sub/a.txt", p6);

	ts[0].tv_sec = 1700000000;
	ts[0].tv_nsec = 0;
	ts[1].tv_sec = bad_mtime ? 1700000123 : 1700000000;
	ts[1].tv_nsec = 0;
	(void)utimensat(AT_FDCWD, p2, ts, 0);
	ts[1].tv_sec = 1700000000;
	if (!drop_file)
		(void)utimensat(AT_FDCWD, p3, ts, 0);
	(void)utimensat(AT_FDCWD, p4, ts, 0);
	if (break_hardlink)
		(void)utimensat(AT_FDCWD, p5, ts, 0);
	(void)utimensat(AT_FDCWD, p6, ts, AT_SYMLINK_NOFOLLOW);
	(void)utimensat(AT_FDCWD, p1, ts, 0);
	if (bad_flag)
		(void)chflags(p4, UF_NODUMP);
}

static void
cleanup_sample_tree(const char *root)
{
	char p[512];

	snprintf(p, sizeof p, "%s/hl1", root);
	(void)chflags(p, 0);
	(void)unlink(p);
	snprintf(p, sizeof p, "%s/hl2", root);
	(void)unlink(p);
	snprintf(p, sizeof p, "%s/sym", root);
	(void)unlink(p);
	snprintf(p, sizeof p, "%s/empty", root);
	(void)unlink(p);
	snprintf(p, sizeof p, "%s/sub/a.txt", root);
	(void)unlink(p);
	snprintf(p, sizeof p, "%s/sub", root);
	(void)rmdir(p);
}

struct SimFfsState {
	const char *fail_at;
	int restore_warn_on_ok;
	int corrupt_after_restore;
	int bad_after_size;
	int skip_restore_sym;
	int saw_restore_no_y;
	int umount_calls;
	int64_t restored_sym_mtime;
	char last_mnt[512];
};

static int
sim_run_tool(char *const argv[], const char *cwd, char *out, size_t outlen,
    char *err, size_t errlen, void *vctx)
{
	struct SimFfsState *st = vctx;
	const char *tool = argv[0];

	if (out != NULL && outlen > 0)
		out[0] = '\0';
	if (strcmp(tool, "/sbin/mount") == 0) {
		const char *mnt = argv[1][1] == 'r' ? argv[5] : argv[4];
		strlcpy(st->last_mnt, mnt, sizeof st->last_mnt);
		if (st->fail_at != NULL &&
		    (strcmp(st->fail_at, "mount") == 0 ||
		    (strcmp(st->fail_at, "mount_rw") == 0 && argv[1][1] != 'r'))) {
			snprintf(err, errlen, "symulowany błąd mount");
			return -1;
		}
		if (argv[1][1] == 'r') {
			/* RO mount: before_snap (first) or after_snap (second) */
			cleanup_sample_tree(mnt);
			populate_sample_tree(mnt,
			    st->umount_calls > 0 && st->corrupt_after_restore,
			    0, 0, 0, 0, 0, 0);
		}
		return 0;
	}
	if (strcmp(tool, "/sbin/umount") == 0) {
		if (st->umount_calls == 1) {
			char sp[560];
			struct stat sst;

			snprintf(sp, sizeof sp, "%s/sym", argv[1]);
			if (lstat(sp, &sst) == 0 && S_ISLNK(sst.st_mode))
				st->restored_sym_mtime = (int64_t)sst.st_mtim.tv_sec;
		}
		st->umount_calls++;
		cleanup_sample_tree(argv[1]);
		return 0;
	}
	if (strcmp(tool, "/sbin/dump") == 0) {
		if (st->fail_at != NULL && strcmp(st->fail_at, "dump") == 0) {
			snprintf(err, errlen, "symulowany błąd dump (EIO)");
			return -1;
		}
		return write_small_file(argv[4], "SIMULATED-FFS-DUMP-STREAM-V1",
		    0600);
	}
	if (strcmp(tool, "/sbin/restore") == 0 && strcmp(argv[1], "-t") == 0) {
		if (st->fail_at != NULL && strcmp(st->fail_at, "restore_t") == 0) {
			snprintf(err, errlen, "symulowany uszkodzony dump (restore -t)");
			return -1;
		}
		return 0;
	}
	if (strcmp(tool, "/sbin/newfs") == 0) {
		if (st->fail_at != NULL && strcmp(st->fail_at, "newfs") == 0) {
			snprintf(err, errlen, "symulowany błąd newfs (ENOSPC)");
			return -1;
		}
		return 0;
	}
	if (strcmp(tool, "/sbin/restore") == 0 && strcmp(argv[1], "-r") == 0) {
		int k, has_y = 0;

		for (k = 1; argv[k] != NULL; k++)
			if (strcmp(argv[k], "-y") == 0)
				has_y = 1;
		if (!has_y)
			st->saw_restore_no_y = 1;
		if (st->fail_at != NULL && strcmp(st->fail_at, "restore") == 0) {
			snprintf(err, errlen, "symulowany błąd restore (bad block)");
			return -1;
		}
		if (st->restore_warn_on_ok && out != NULL && outlen > 0)
			strlcpy(out, "Tape read error while trying to resync\n",
			    outlen);
		if (cwd != NULL) {
			char sym[560];
			snprintf(sym, sizeof sym, "%s/restoresymtable", cwd);
			(void)write_small_file(sym, "sym", 0600);
			if (!st->skip_restore_sym) {
				snprintf(sym, sizeof sym, "%s/sym", cwd);
				(void)unlink(sym);
				/* Symuluje restore(8) OpenBSD: symlink z bieżącym mtime. */
				(void)symlink("sub/a.txt", sym);
			}
		}
		return 0;
	}
	if (strcmp(tool, "/sbin/fsck_ffs") == 0) {
		if (st->fail_at != NULL && strcmp(st->fail_at, "fsck") == 0) {
			snprintf(err, errlen, "symulowany błąd fsck_ffs -fn");
			return -1;
		}
		return 0;
	}
	return 0;
}

static int
sim_write_table(void *vctx, char *err, size_t errlen)
{
	struct SimFfsState *st = vctx;

	if (st->fail_at != NULL && strcmp(st->fail_at, "table") == 0) {
		snprintf(err, errlen, "symulowany błąd zapisu tablicy");
		return -1;
	}
	return 0;
}

static int
sim_measure_fs(uint64_t *after_bytes, void *vctx, char *err, size_t errlen)
{
	struct SimFfsState *st = vctx;
	(void)err;
	(void)errlen;

	*after_bytes = st->bad_after_size ? (64ULL << 20) : (32ULL << 20);
	return 0;
}

static int
sim_verify_reload(void *vctx, char *err, size_t errlen)
{
	struct SimFfsState *st = vctx;

	if (st->fail_at != NULL && strcmp(st->fail_at, "reload") == 0) {
		snprintf(err, errlen, "symulowany błąd ponownego odczytu granic");
		return -1;
	}
	return 0;
}

static void
cleanup_preserved_dump(const char *dump_path)
{
	char dir[560], info[560];
	char *slash;

	if (dump_path == NULL || dump_path[0] == '\0')
		return;
	strlcpy(dir, dump_path, sizeof dir);
	slash = strrchr(dir, '/');
	if (slash == NULL)
		return;
	*slash = '\0';
	snprintf(info, sizeof info, "%s/backup.info", dir);
	(void)unlink(dump_path);
	(void)unlink(info);
	(void)rmdir(dir);
}

static void
ffs_shrink_recovery_tests(void)
{
	char err[512] = "", preserved[560] = "";
	uint64_t avail = 0;
	int same_disk = 0;
	char cwd[PATH_MAX], pbase[PATH_MAX], pdir[PATH_MAX];
	char d1[PATH_MAX], d2[PATH_MAX];
	char link_tmp[PATH_MAX], link_tmp_sub[PATH_MAX], link_vartmp[PATH_MAX];
	char real_persist[PATH_MAX], link_persist[PATH_MAX], noperm[PATH_MAX];
	char tmp_sub[] = "/tmp/pm-ffs-tmpsub.XXXXXX";
	char def_dir[PM_TEXT_LEN], saved_home[PATH_MAX];
	const char *orig_home;
	int had_home = 0;
	struct statfs psfs;
	PmDisk test_disk, other_disk;
	PmPartition test_part, other_part;
	PmFfsTree t1, t2;
	struct stat st;
	struct SimFfsState sim;
	PmFfsShrinkHooks hooks;

	(void)mkdir("tests/out", 0700);
	if (getcwd(cwd, sizeof cwd) == NULL)
		strlcpy(cwd, ".", sizeof cwd);
	snprintf(pbase, sizeof pbase, "%s/tests/out", cwd);
	snprintf(pdir, sizeof pdir, "%s/pm-ffs-persist.XXXXXX", pbase);
	check(mkdtemp(pdir) != NULL,
	    "ffs-rec: utworzono trwały roboczy katalog testowy poza /tmp i /var/tmp");
	snprintf(d1, sizeof d1, "%s/pm-ffs-t1.XXXXXX", pdir);
	snprintf(d2, sizeof d2, "%s/pm-ffs-t2.XXXXXX", pdir);

	/* 1. Walidacja trwałego katalogu kopii (zakaz /tmp, /var/tmp, dowiązań, braku miejsca i uprawnień) */
	check(pm_ffs_shrink_validate_backup_dir("", NULL, NULL, 1024, &avail,
	    &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate("", NULL, NULL, &avail, err, sizeof err) != 0,
	    "ffs-rec: odrzucono pusty katalog kopii (brak fallbacku na /tmp i /var/tmp)");
	check(pm_ffs_shrink_validate_backup_dir("/tmp", NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate("/tmp", NULL, NULL, &avail, err, sizeof err) != 0,
	    "ffs-rec: odrzucono /tmp jako miejsce kopii odzyskiwania");
	check(pm_ffs_shrink_validate_backup_dir("/tmp/sub", NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate("/tmp/sub", NULL, NULL, &avail, err, sizeof err) != 0,
	    "ffs-rec: odrzucono nieistniejący podkatalog /tmp/sub");
	if (mkdtemp(tmp_sub) != NULL) {
		check(pm_ffs_shrink_validate_backup_dir(tmp_sub, NULL, NULL,
		    1024, &avail, &same_disk, err, sizeof err) != 0 &&
		    pm_backup_dir_validate(tmp_sub, NULL, NULL, &avail, err,
		    sizeof err) != 0,
		    "ffs-rec: odrzucono istniejący podkatalog w /tmp");
	}
	check(pm_ffs_shrink_validate_backup_dir("/var/tmp", NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate("/var/tmp", NULL, NULL, &avail, err,
	    sizeof err) != 0,
	    "ffs-rec: odrzucono /var/tmp (automatyczne czyszczenie / symlink do /tmp)");
	check(pm_ffs_shrink_validate_backup_dir("/var/tmp/sub", NULL, NULL,
	    1024, &avail, &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate("/var/tmp/sub", NULL, NULL, &avail, err,
	    sizeof err) != 0,
	    "ffs-rec: odrzucono podkatalog /var/tmp/sub");

	/* Dowiązania symboliczne prowadzące do /tmp i /var/tmp */
	snprintf(link_tmp, sizeof link_tmp, "%s/link-to-tmp", pdir);
	snprintf(link_tmp_sub, sizeof link_tmp_sub, "%s/link-to-tmp/child", pdir);
	snprintf(link_vartmp, sizeof link_vartmp, "%s/link-to-vartmp", pdir);
	check(symlink("/tmp", link_tmp) == 0 &&
	    symlink("/var/tmp", link_vartmp) == 0,
	    "ffs-rec: utworzono testowe symlinki do /tmp i /var/tmp");
	check(pm_ffs_shrink_validate_backup_dir(link_tmp, NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate(link_tmp, NULL, NULL, &avail, err,
	    sizeof err) != 0,
	    "ffs-rec: odrzucono symlink prowadzący do /tmp");
	check(pm_ffs_shrink_validate_backup_dir(link_tmp_sub, NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) != 0 &&
	    strstr(err, "tymczasowego") != NULL,
	    "ffs-rec: odrzucono podścieżkę pod symlinkiem do /tmp");
	check(pm_ffs_shrink_validate_backup_dir(link_vartmp, NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate(link_vartmp, NULL, NULL, &avail, err,
	    sizeof err) != 0,
	    "ffs-rec: odrzucono symlink prowadzący do /var/tmp");
	if (tmp_sub[0] == '/' && stat(tmp_sub, &st) == 0) {
		char link_existing_sub[PATH_MAX];

		snprintf(link_existing_sub, sizeof link_existing_sub,
		    "%s/link-to-tmpsub", pdir);
		if (symlink(tmp_sub, link_existing_sub) == 0) {
			check(pm_ffs_shrink_validate_backup_dir(
			    link_existing_sub, NULL, NULL, 1024, &avail,
			    &same_disk, err, sizeof err) != 0,
			    "ffs-rec: odrzucono symlink do podkatalogu /tmp");
			(void)unlink(link_existing_sub);
		}
		(void)rmdir(tmp_sub);
	}
	(void)unlink(link_tmp);
	(void)unlink(link_vartmp);

	/* Brak miejsca i brak uprawnień */
	check(pm_ffs_shrink_validate_backup_dir(pdir, NULL, NULL,
	    UINT64_MAX / 2, &avail, &same_disk, err, sizeof err) != 0,
	    "ffs-rec: brak miejsca zatrzymuje operację przed zmianami");
	snprintf(noperm, sizeof noperm, "%s/noperm", pdir);
	check(mkdir(noperm, 0500) == 0,
	    "ffs-rec: utworzono katalog bez uprawnień zapisu (0500)");
	check(pm_ffs_shrink_validate_backup_dir(noperm, NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) != 0 &&
	    pm_backup_dir_validate(noperm, NULL, NULL, &avail, err,
	    sizeof err) != 0,
	    "ffs-rec: odrzucono katalog bez uprawnień zapisu");
	(void)chmod(noperm, 0700);
	(void)rmdir(noperm);

	/* Prawidłowy trwały katalog oraz symlink do trwałego katalogu */
	snprintf(real_persist, sizeof real_persist, "%s/real-backup", pdir);
	snprintf(link_persist, sizeof link_persist, "%s/link-backup", pdir);
	check(mkdir(real_persist, 0700) == 0 &&
	    symlink(real_persist, link_persist) == 0,
	    "ffs-rec: utworzono trwały katalog i symlink do niego");
	check(pm_ffs_shrink_validate_backup_dir(pdir, NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) == 0 && avail >= 1024,
	    "ffs-rec: prawidłowy trwały katalog zaakceptowany");
	check(pm_ffs_shrink_validate_backup_dir(link_persist, NULL, NULL, 1024,
	    &avail, &same_disk, err, sizeof err) == 0 && avail >= 1024,
	    "ffs-rec: symlink prowadzący do trwałego katalogu zaakceptowany");

	/* Katalog kopii na zmniejszanym systemie plików + polityka wyboru domyślnego */
	if (statfs(pdir, &psfs) == 0) {
		char pdisk[PM_NAME_LEN] = "", plet[4] = "";

		memset(&test_disk, 0, sizeof test_disk);
		memset(&test_part, 0, sizeof test_part);
		test_part.kind = PM_KIND_LABEL;
		strlcpy(test_part.mount, psfs.f_mntonname,
		    sizeof test_part.mount);
		check(pm_ffs_shrink_validate_backup_dir(pdir, NULL, &test_part,
		    1024, &avail, &same_disk, err, sizeof err) != 0 &&
		    pm_backup_dir_validate(pdir, NULL, &test_part, &avail,
		    err, sizeof err) != 0,
		    "ffs-rec: odrzucono backup na zmniejszanym punkcie montowania");
		if (strncmp(psfs.f_mntfromname, "/dev/", 5) == 0 &&
		    pm_dev_to_disk(psfs.f_mntfromname, pdisk, sizeof pdisk,
		    plet, sizeof plet) == 0) {
			memset(&test_part, 0, sizeof test_part);
			test_part.kind = PM_KIND_LABEL;
			strlcpy(test_disk.name, pdisk, sizeof test_disk.name);
			snprintf(test_part.id, sizeof test_part.id, "%s%s",
			    pdisk, plet);
			check(pm_ffs_shrink_validate_backup_dir(pdir,
			    &test_disk, &test_part, 1024, &avail, &same_disk,
			    err, sizeof err) != 0,
			    "ffs-rec: odrzucono backup na zmniejszanej partycji urządzenia");
		}
	}
	orig_home = getenv("HOME");
	if (orig_home != NULL) {
		strlcpy(saved_home, orig_home, sizeof saved_home);
		had_home = 1;
	}
	memset(&other_disk, 0, sizeof other_disk);
	memset(&other_part, 0, sizeof other_part);
	strlcpy(other_disk.name, "sd9", sizeof other_disk.name);
	other_part.kind = PM_KIND_LABEL;
	strlcpy(other_part.id, "sd9a", sizeof other_part.id);
	(void)setenv("HOME", "/var/tmp", 1);
	(void)pm_backup_dir_pick_default(&other_disk, &other_part, 1024,
	    def_dir, sizeof def_dir);
	check(strcmp(def_dir, "/var/tmp") != 0 && strcmp(def_dir, "/tmp") != 0,
	    "ffs-rec: domyślny wybór nigdy nie zwraca /var/tmp ani /tmp");
	(void)pm_backup_dir_pick_default(&other_disk, &other_part,
	    UINT64_MAX / 2, def_dir, sizeof def_dir);
	check(def_dir[0] == '\0',
	    "ffs-rec: brak cichego fallbacku gdy żaden trwały katalog nie spełnia wymagań");
	(void)setenv("HOME", pdir, 1);
	check(pm_backup_dir_pick_default(&other_disk, &other_part, 1024,
	    def_dir, sizeof def_dir) == 0 && strcmp(def_dir, pdir) == 0,
	    "ffs-rec: domyślny wybór wskazuje trwały katalog na osobnym dysku");
	if (had_home)
		(void)setenv("HOME", saved_home, 1);
	else
		(void)unsetenv("HOME");

	/* 2. Weryfikacja drzewa SHA-256 i pełnych metadanych */
	check(mkdtemp(d1) != NULL && mkdtemp(d2) != NULL,
	    "ffs-rec: utworzono katalogi testowe drzewa");
	populate_sample_tree(d1, 0, 0, 0, 0, 0, 0, 0);
	populate_sample_tree(d2, 0, 0, 0, 0, 0, 0, 0);
	check(pm_ffs_tree_snapshot(d1, &t1, err, sizeof err) == 0 &&
	    pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) == 0,
	    "ffs-rec: identyczne drzewa (SHA-256, uprawnienia, linki, mtime) PASS");
	pm_ffs_tree_free(&t2);

	/* 1-byte content mutation -> SHA-256 mismatch */
	cleanup_sample_tree(d2);
	populate_sample_tree(d2, 1, 0, 0, 0, 0, 0, 0);
	check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0 &&
	    strstr(err, "SHA-256") != NULL,
	    "ffs-rec: wykryto zmianę 1 bajtu przez SHA-256");
	pm_ffs_tree_free(&t2);

	/* mode mismatch */
	cleanup_sample_tree(d2);
	populate_sample_tree(d2, 0, 1, 0, 0, 0, 0, 0);
	check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0,
	    "ffs-rec: wykryto niezgodne uprawnienia");
	pm_ffs_tree_free(&t2);

	/* symlink target mismatch */
	cleanup_sample_tree(d2);
	populate_sample_tree(d2, 0, 0, 1, 0, 0, 0, 0);
	check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0,
	    "ffs-rec: wykryto niezgodny cel symlinku");
	pm_ffs_tree_free(&t2);

	/* broken hardlink topology */
	cleanup_sample_tree(d2);
	populate_sample_tree(d2, 0, 0, 0, 1, 0, 0, 0);
	check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0,
	    "ffs-rec: wykryto zerwane dowiązanie twarde");
	pm_ffs_tree_free(&t2);

	/* mtime mismatch */
	cleanup_sample_tree(d2);
	populate_sample_tree(d2, 0, 0, 0, 0, 1, 0, 0);
	check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0,
	    "ffs-rec: wykryto niezgodny mtime");
	pm_ffs_tree_free(&t2);

	/* BSD chflags mismatch */
	cleanup_sample_tree(d2);
	populate_sample_tree(d2, 0, 0, 0, 0, 0, 1, 0);
	check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0,
	    "ffs-rec: wykryto niezgodne flagi BSD (chflags)");
	pm_ffs_tree_free(&t2);

	/* missing file */
	cleanup_sample_tree(d2);
	populate_sample_tree(d2, 0, 0, 0, 0, 0, 0, 1);
	check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
	    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0,
	    "ffs-rec: wykryto brakujący plik");
	pm_ffs_tree_free(&t2);

	/* Regresja OpenBSD restore(8): symlink po restore ma bieżący mtime */
	{
		char sp[560], tp[560];
		struct stat st_sym, st_tgt, st_dir_before, st_dir_after;

		cleanup_sample_tree(d2);
		populate_sample_tree(d2, 0, 0, 0, 0, 0, 0, 0);
		snprintf(sp, sizeof sp, "%s/sym", d2);
		snprintf(tp, sizeof tp, "%s/sub/a.txt", d2);
		(void)unlink(sp);
		(void)symlink("sub/a.txt", sp);
		(void)stat(d2, &st_dir_before);
		/* Bez przywrócenia czasu symlinku porównanie musi odrzucić mtime. */
		check(pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
		    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) != 0 &&
		    strstr(err, "mtime") != NULL,
		    "ffs-rec: ścisła kontrola mtime wykrywa bieżący mtime symlinku");
		pm_ffs_tree_free(&t2);
		/* Przywrócenie czasów symlinków z migawki (AT_SYMLINK_NOFOLLOW). */
		check(pm_ffs_tree_restore_symlink_times(d2, &t1, err,
		    sizeof err) == 0 &&
		    lstat(sp, &st_sym) == 0 && st_sym.st_mtim.tv_sec == 1700000000 &&
		    lstat(tp, &st_tgt) == 0 && st_tgt.st_mtim.tv_sec == 1700000000 &&
		    stat(d2, &st_dir_after) == 0 &&
		    st_dir_after.st_mtim.tv_sec == st_dir_before.st_mtim.tv_sec &&
		    pm_ffs_tree_snapshot(d2, &t2, err, sizeof err) == 0 &&
		    pm_ffs_tree_compare(&t1, &t2, err, sizeof err) == 0,
		    "ffs-rec: przywrócenie mtime symlinku bez ruszania celu i katalogu PASS");
		pm_ffs_tree_free(&t2);
		/* Odmowa gdy symlink zniknął lub został zastąpiony zwykłym plikiem. */
		(void)unlink(sp);
		check(pm_ffs_tree_restore_symlink_times(d2, &t1, err,
		    sizeof err) != 0,
		    "ffs-rec: brak odtworzonego symlinku zgłasza błąd");
		(void)write_small_file(sp, "not-a-symlink", 0644);
		check(pm_ffs_tree_restore_symlink_times(d2, &t1, err,
		    sizeof err) != 0,
		    "ffs-rec: odmowa utimensat gdy cel nie jest symlinkiem");
	}
	pm_ffs_tree_free(&t1);
	cleanup_sample_tree(d1);
	cleanup_sample_tree(d2);
	(void)rmdir(d1);
	(void)rmdir(d2);

	/* 3. Symulowane awarie na kolejnych etapach SHRINK FFS */
	hooks.run_tool = sim_run_tool;
	hooks.write_table = sim_write_table;
	hooks.measure_fs = sim_measure_fs;
	hooks.verify_reload = sim_verify_reload;
	hooks.ctx = &sim;

	/* 3.0. Odrzucenie /var/tmp i tego samego FS przed uruchomieniem narzędzi */
	memset(&sim, 0, sizeof sim);
	check(pm_ffs_shrink_run_simulated("/var/tmp", "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 && preserved[0] == '\0',
	    "ffs-sim: /var/tmp odrzucony przed utworzeniem kopii i zmianą tablicy");
	if (statfs(pdir, &psfs) == 0 &&
	    strncmp(psfs.f_mntfromname, "/dev/", 5) == 0) {
		memset(&sim, 0, sizeof sim);
		check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a",
		    psfs.f_mntfromname, 1, 64ULL << 20, 32ULL << 20,
		    4ULL << 20, &hooks, preserved, sizeof preserved, err,
		    sizeof err) != 0 && preserved[0] == '\0',
		    "ffs-sim: backup na zmniejszanym urządzeniu blokowym odrzucony przed zmianami");
	}
	/* Błąd po zapisie na symlinku do trwałego katalogu zachowuje dump pod kanoniczną ścieżką (odporną na podmianę symlinku) */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "newfs";
	check(pm_ffs_shrink_run_simulated(link_persist, "/dev/rsd9a",
	    "/dev/sd9a", 1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks,
	    preserved, sizeof preserved, err, sizeof err) != 0 &&
	    strncmp(preserved, real_persist, strlen(real_persist)) == 0 &&
	    stat(preserved, &st) == 0 && strstr(err, preserved) != NULL,
	    "ffs-sim: awaria przy symlinku do trwałego katalogu zachowuje dump pod kanoniczną ścieżką bez symlinków");
	cleanup_preserved_dump(preserved);

	/* TOCTOU: współbieżna podmiana symlinku backup_dir <-> /tmp nie może zapisać kopii w /tmp */
	{
		char race_link[PATH_MAX], race_tmp[PATH_MAX];
		pid_t rpid;
		int iter, escaped_to_tmp = 0, rstatus = 0;

		snprintf(race_link, sizeof race_link, "%s/toctou-bdir", pdir);
		snprintf(race_tmp, sizeof race_tmp, "%s/toctou-bdir.tmp", pdir);
		(void)unlink(race_link);
		(void)unlink(race_tmp);
		(void)symlink(real_persist, race_link);
		rpid = fork();
		if (rpid == 0) {
			int k;

			for (k = 0; k < 400; k++) {
				(void)unlink(race_tmp);
				if (symlink((k & 1) ? "/tmp" : real_persist,
				    race_tmp) == 0)
					(void)rename(race_tmp, race_link);
			}
			_exit(0);
		}
		for (iter = 0; iter < 30; iter++) {
			memset(&sim, 0, sizeof sim);
			sim.fail_at = "newfs";
			preserved[0] = '\0';
			(void)pm_ffs_shrink_run_simulated(race_link,
			    "/dev/rsd9a", "/dev/sd9a", 1, 64ULL << 20,
			    32ULL << 20, 4ULL << 20, &hooks, preserved,
			    sizeof preserved, err, sizeof err);
			if (preserved[0] != '\0') {
				if (strncmp(preserved, "/tmp/", 5) == 0 ||
				    strncmp(preserved, real_persist,
				    strlen(real_persist)) != 0)
					escaped_to_tmp = 1;
				cleanup_preserved_dump(preserved);
			}
		}
		if (rpid > 0)
			(void)waitpid(rpid, &rstatus, 0);
		(void)unlink(race_link);
		(void)unlink(race_tmp);
		check(rpid > 0 && escaped_to_tmp == 0,
		    "ffs-sim: TOCTOU podmiana symlinku backup_dir <-> /tmp nigdy nie zapisuje kopii w /tmp");
	}

	/* 3a. Błąd dump (przed zmianami destrukcyjnymi) */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "dump";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 && preserved[0] == '\0',
	    "ffs-sim: błąd dump zatrzymuje przed zmianami bez osieroconej kopii");

	/* 3b. Błąd weryfikacji dump (restore -t) */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "restore_t";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 && preserved[0] == '\0',
	    "ffs-sim: błąd restore -t zatrzymuje przed zmianami");

	/* 3c. Błąd zapisu tablicy po dump -> kopia zachowana, brak fikcyjnego rollbacku */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "table";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0 &&
	    strstr(err, preserved) != NULL &&
	    strstr(err, "brak automatycznego cofania") != NULL,
	    "ffs-sim: błąd zapisu tablicy zachowuje dump i podaje dokładną ścieżkę");
	check(strstr(err, "tablica partycji w nieznanym stanie") != NULL &&
	    strstr(err, "niezmieniona") == NULL,
	    "ffs-sim: błąd zapisu tablicy zgłasza nieznany stan tablicy");
	cleanup_preserved_dump(preserved);

	/* 3d. Błąd newfs -> stan NEWFS_STARTED (niepewny/częściowy), kopia zachowana */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "newfs";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0 &&
	    strstr(err, preserved) != NULL &&
	    strstr(err, "brak automatycznego cofania") != NULL,
	    "ffs-sim: błąd newfs zachowuje kopię dump i podaje ścieżkę odzyskiwania");
	check(strstr(err, "newfs rozpoczęty; stan nowego FFS niepewny") != NULL &&
	    strstr(err, "nieuruchomiony") == NULL &&
	    strstr(err, "nieutworzony") == NULL,
	    "ffs-sim: błąd newfs zgłasza NEWFS_STARTED (możliwy częściowy zapis, nie 'nieuruchomiony')");
	cleanup_preserved_dump(preserved);

	/* 3d2. Błąd mount RW po udanym newfs -> stan NEWFS_DONE (restore nieuruchomiony) */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "mount_rw";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0 &&
	    strstr(err, preserved) != NULL &&
	    strstr(err, "newfs zakończony pomyślnie; pusty FFS utworzony, restore nieuruchomiony") != NULL,
	    "ffs-sim: błąd mount RW po newfs zgłasza NEWFS_DONE (restore nieuruchomiony) i zachowuje dump");
	cleanup_preserved_dump(preserved);

	/* 3e. Błąd restore (bez -y) -> kopia zachowana, mnt odmontowany */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "restore";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    sim.saw_restore_no_y == 1 && sim.umount_calls >= 2 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0 &&
	    strstr(err, preserved) != NULL &&
	    strstr(err, "restore rozpoczęty, ale nieukończony") != NULL,
	    "ffs-sim: restore bez -y przy błędzie zgłasza RESTORE_STARTED, zachowuje dump i odmontowuje mnt");
	cleanup_preserved_dump(preserved);

	/* 3f. Ostrzeżenie błędu odczytu z restore mimo kodu wyjścia 0 */
	memset(&sim, 0, sizeof sim);
	sim.restore_warn_on_ok = 1;
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0 &&
	    strstr(err, preserved) != NULL,
	    "ffs-sim: ostrzeżenie read error w restore (exit 0) odrzucone i dump zachowany");
	cleanup_preserved_dump(preserved);

	/* 3g. Błąd niezależnego fsck_ffs -fn -> stan RESTORED, kopia zachowana */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "fsck";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0 &&
	    strstr(err, "odtwarzanie zakończone, ale weryfikacja integralności/SHA-256 nie powiodła się") != NULL,
	    "ffs-sim: błąd fsck_ffs -fn zgłasza RESTORED i zachowuje kopię dump");
	cleanup_preserved_dump(preserved);

	/* 3h. Zły rozmiar FFS po restore -> kopia zachowana */
	memset(&sim, 0, sizeof sim);
	sim.bad_after_size = 1;
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0,
	    "ffs-sim: błędny rozmiar FFS po restore zachowuje kopię dump");
	cleanup_preserved_dump(preserved);

	/* 3i. Uszkodzony plik po restore -> wykryty SHA-256 i kopia zachowana */
	memset(&sim, 0, sizeof sim);
	sim.corrupt_after_restore = 1;
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    strstr(err, "SHA-256") != NULL &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0,
	    "ffs-sim: niezgodny SHA-256 po restore zachowuje kopię dump");
	cleanup_preserved_dump(preserved);

	/* 3j. Błąd końcowej weryfikacji granic (reload) -> stan VERIFIED, kopia nadal zachowana */
	memset(&sim, 0, sizeof sim);
	sim.fail_at = "reload";
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0 &&
	    strstr(err, "pełna weryfikacja danych zakończona pomyślnie") != NULL,
	    "ffs-sim: błąd weryfikacji granic (reload) zgłasza VERIFIED i zachowuje kopię dump");
	cleanup_preserved_dump(preserved);

	/* 3k. Pełny sukces -> czasy symlinków przywrócone przed umount, dump usunięty */
	memset(&sim, 0, sizeof sim);
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) == 0 &&
	    sim.saw_restore_no_y == 1 &&
	    sim.restored_sym_mtime == 1700000000 &&
	    preserved[0] == '\0',
	    "ffs-sim: pełny sukces przywraca mtime symlinku i usuwa dump dopiero po weryfikacji");

	/* 3l. Brak symlinku po restore -> błąd przywracania mtime zachowuje dump */
	memset(&sim, 0, sizeof sim);
	sim.skip_restore_sym = 1;
	check(pm_ffs_shrink_run_simulated(pdir, "/dev/rsd9a", "/dev/sd9a",
	    1, 64ULL << 20, 32ULL << 20, 4ULL << 20, &hooks, preserved,
	    sizeof preserved, err, sizeof err) != 0 &&
	    preserved[0] != '\0' && stat(preserved, &st) == 0,
	    "ffs-sim: brak odtworzonego symlinku zachowuje kopię dump");
	cleanup_preserved_dump(preserved);
	(void)unlink(link_persist);
	(void)rmdir(real_persist);
	(void)rmdir(pdir);
}


static void
tool_timeout_policy_tests(void)
{
	char out[256];
	int status = -128, rc;
	char *sleep_long[] = { (char *)"/bin/sleep", (char *)"5", NULL };
	char *sleep_short[] = { (char *)"/bin/sleep", (char *)"1", NULL };

	/* 1. Operacja odczytu przekracza krótki limit i kończy się ETIMEDOUT */
	rc = pm_device_run_tool_ex(sleep_long, NULL, PM_TOOL_READONLY, 250,
	    100, out, sizeof out, 0, &status);
	check(rc != 0 && errno == ETIMEDOUT,
	    "timeout: operacja READONLY przerywana po przekroczeniu limitu czasu");

	/* 2. Operacja modyfikująca NIE jest zabijana mimo ciszy > 200 ms */
	rc = pm_device_run_tool_ex(sleep_short, NULL, PM_TOOL_MODIFYING, 200,
	    250, out, sizeof out, 1, &status);
	check(rc == 0 && status == 0,
	    "timeout: operacja MODIFYING nie jest zabijana przy ciszy stdout i kończy się czysto");
}

int
main(void)
{
	PmDisk disk, changed;
	PmDevicePlan dp;
	PmPlan plan;
	PmBackendCaps caps;
	char tmpl[] = "/tmp/pmdevtest.XXXXXX";
	char dir[PATH_MAX], path[PATH_MAX], path2[PATH_MAX], path3[PATH_MAX];
	char path4[PATH_MAX], backend[PATH_MAX], out[4096], err[512];
	char cwd[PATH_MAX];
	int status, rc;
	uint64_t fp1, fp2;

	setvbuf(stdout, NULL, _IONBF, 0);
	check(pm_device_name_valid("sd0") == 1, "nazwa sd0 poprawna");
	check(pm_device_name_valid("vnd1") == 1, "nazwa vnd1 poprawna");
	check(pm_device_name_valid("../sd0") == 0, "odrzucono traversal");
	check(pm_device_name_valid("sd0/../sd1") == 0,
	    "odrzucono separator w nazwie");
	check(pm_device_name_valid("SD0") == 0, "odrzucono wielkie litery");
	check(pm_device_raw_path("sd1", path, sizeof path) == 0 &&
	    strcmp(path, "/dev/rsd1c") == 0, "ścieżka raw sd1");
	check(pm_device_part_path("sd1", 'a', path, sizeof path) == 0 &&
	    strcmp(path, "/dev/rsd1a") == 0, "ścieżka partycji sd1a");
	check(pm_device_part_path("sd1", 'c', path, sizeof path) != 0,
	    "partycja c niedozwolona dla formatowania");

	make_disk(&disk, "sd0");
	check(pm_device_mounted("sd0", out, sizeof out) == 1,
	    "sd0 rozpoznany jako zamontowany");
	check(pm_device_mounted("sd1", out, sizeof out) == 0,
	    "sd1 nie jest zamontowany");

	fp1 = pm_disk_fingerprint(&disk);
	pm_disk_clone(&changed, &disk);
	changed.parts[0].size += 512;
	fp2 = pm_disk_fingerprint(&changed);
	check(fp1 != fp2, "fingerprint zmienia się po zmianie partycji");
	pm_disk_free(&changed);

	make_plan(&plan, PM_OP_DELETE, "GPT 1");
	if (mkdtemp(tmpl) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(dir, sizeof dir, "%s", tmpl);
	snprintf(path, sizeof path, "%s/plan", dir);
	snprintf(path2, sizeof path2, "%s/plan2", dir);
	snprintf(path3, sizeof path3, "%s/plan3", dir);
	snprintf(path4, sizeof path4, "%s/plan4", dir);
	snprintf(err, sizeof err, ".");
	check(pm_plan_save(path, "sd1", &disk, &plan, err, sizeof err) == 0,
	    "zapis planu urządzenia");
	check(pm_plan_load(path, &dp, err, sizeof err) == 0,
	    "odczyt planu urządzenia");
	check(strcmp(dp.device, "sd1") == 0 && dp.plan.count == 1 &&
	    dp.plan.ops[0].kind == PM_OP_DELETE,
	    "plan zachowuje urządzenie i operację");
	check(strtoull(dp.fingerprint, NULL, 16) == fp1,
	    "fingerprint w planie zgodny z modelem");

	if (getcwd(cwd, sizeof cwd) != NULL)
		snprintf(backend, sizeof backend, "%s/bin/pm-device-backend",
		    cwd);
	else
		snprintf(backend, sizeof backend, "./bin/pm-device-backend");

	{
		char *argv[] = { backend, (char *)"--check", path, NULL };

		if (run_capture(argv, out, sizeof out, &status) == 0) {
			/*
			 * Bez root backend nie ma dostepu do tablicy ani
			 * tozsamosci nosnika. Moze jedynie potwierdzic
			 * kontrole wstepna - i musi to powiedziec wprost (S-01).
			 */
			check(status == 0 &&
			    strstr(out, "PMCHECK precheck=ok") != NULL &&
			    strstr(out, "full=no") != NULL,
			    "check sd1 bez root: jawnie precheck, bez zapisu");
			check(strstr(out, "PMCHECK ok") == NULL,
			    "check bez root nie oglasza pelnego PMCHECK ok");
		} else {
			check(0, "check sd1: uruchomienie backendu");
		}
	}
	check(access("result", F_OK) != 0, "check nie tworzy wyniku w cwd");
	{
		char result[PATH_MAX];

		snprintf(result, sizeof result, "%s/result", dir);
		check(access(result, F_OK) != 0,
		    "check nie tworzy pliku wyniku");
	}

	/* sd0 jest zamontowany — check musi odmówić kodem 4. */
	check(pm_plan_save(path2, "sd0", &disk, &plan, err, sizeof err) == 0,
	    "zapis planu dla sd0");
	{
		char *argv[] = { backend, (char *)"--check", path2, NULL };

		run_capture(argv, out, sizeof out, &status);
		check(status == 4 && strstr(out, "zamontowan") != NULL,
		    "check sd0: odmowa z powodu mountu");
	}

	/* Apply jako zwykły użytkownik musi odmówić przed otwarciem /dev. */
	{
		char *argv[] = { backend, (char *)"--apply", path, NULL };

		run_capture(argv, out, sizeof out, &status);
		check(status == 3 && strstr(out, "doas") != NULL,
		    "apply jako user: odmowa, wymagane doas");
	}

	/* Stary plan bez tozsamosci nosnika musi byc odrzucony (K-02). */
	{
		char oldplan[PATH_MAX];
		int fd;

		snprintf(oldplan, sizeof oldplan, "%s/plan_legacy", dir);
		fd = open(oldplan, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd >= 0) {
			dprintf(fd, "PMPLAN 1\ndevice=sd1\nsize=1024\n"
			    "total=2\nfirst=0\nlast=1\nsector=512\n"
			    "scheme=1\nfingerprint=0000000000000000\n"
			    "count=1\nop=kind=2|level=0|target=GPT 1|"
			    "parent=|start=0|size=0|type=|fs=|name=|grow=0\n");
			close(fd);
			(void)chmod(oldplan, 0600);
			{
				char *argv[] = { backend, (char *)"--check",
				    oldplan, NULL };

				run_capture(argv, out, sizeof out, &status);
				check(status == 2 &&
				    strstr(out, "format planu") != NULL,
				    "odrzucono plan PMPLAN 1 bez tozsamosci");
			}
		}
	}

	/* Niebezpieczna nazwa urządzenia w planie. */
	{
		int fd = open(path3, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (fd >= 0) {
			dprintf(fd, "PMPLAN 1\ndevice=sd0/../sd1\n"
			    "size=1024\ntotal=2\nfirst=0\nlast=1\n"
			    "sector=512\nscheme=1\nfingerprint=0000000000000000\n"
			    "count=1\nop=kind=2|level=0|target=GPT 1|parent=|"
			    "start=0|size=0|type=|fs=|name=|grow=0\n");
			close(fd);
			check(chmod(path3, 0600) == 0, "uprawnienia planu");
			{
				char *argv[] = { backend, (char *)"--check",
				    path3, NULL };

				run_capture(argv, out, sizeof out, &status);
				check(status == 2, "odrzucono traversal w planie");
			}
		}
	}

	/* Katalog planu 0755 jest zbyt szeroki. */
	{
		char sub[PATH_MAX], p5[PATH_MAX];
		int fd;

		snprintf(sub, sizeof sub, "%s/sub", dir);
		mkdir(sub, 0755);
		snprintf(p5, sizeof p5, "%s/plan", sub);
		fd = open(p5, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			dprintf(fd, "PMPLAN 1\ndevice=sd1\nsize=1024\n"
			    "total=2\nfirst=0\nlast=1\nsector=512\nscheme=1\n"
			    "fingerprint=0000000000000000\ncount=1\n"
			    "op=kind=2|level=0|target=GPT 1|parent=|start=0|"
			    "size=0|type=|fs=|name=|grow=0\n");
			close(fd);
			check(chmod(p5, 0644) == 0, "uprawnienia planu w sub");
			{
				char *argv[] = { backend, (char *)"--check",
				    p5, NULL };

				run_capture(argv, out, sizeof out, &status);
				check(status == 2,
				    "odrzucono zbyt szeroki katalog planu");
			}
		}
	}

	/* Walidacja formatowania: tylko disklabel na urządzeniu. */
	memset(&caps, 0, sizeof caps);
	caps.device_backend = 1;
	caps.device_writable = 1;
	caps.newfs_available = 1;
	caps.newfs_msdos_available = 1;
	caps.growfs_available = 1;
	pm_plan_init(&plan);
	plan.ops[0].kind = PM_OP_FORMAT;
	plan.ops[0].target_id[0] = '\0';
	snprintf(plan.ops[0].target_id, sizeof plan.ops[0].target_id,
	    "GPT 1");
	snprintf(plan.ops[0].fs, sizeof plan.ops[0].fs, "ffs");
	plan.count = 1;
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    (strstr(err, "OpenBSD") != NULL ||
	    strstr(err, "kontener") != NULL),
	    "odrzucono format kontenera OpenBSD na urządzeniu");

	plan.ops[0].target_id[0] = '\0';
	snprintf(plan.ops[0].target_id, sizeof plan.ops[0].target_id, "a");
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "format partycji disklabel na urządzeniu dozwolony");

	/* PARTYCJA GPT/MBR z ustaloną literą urządzenia (np. EFI/FAT). */
	disk.parts[0].has_label = 0;
	disk.parts[0].child_count = 0;
	snprintf(disk.parts[0].type, sizeof disk.parts[0].type, "EFI Sys");
	disk.parts[0].dev_letter = 'i';
	plan.ops[0].target_id[0] = '\0';
	snprintf(plan.ops[0].target_id, sizeof plan.ops[0].target_id, "GPT 1");
	snprintf(plan.ops[0].fs, sizeof plan.ops[0].fs, "FAT");
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "format partycji GPT przez literę urządzenia dozwolony");
	disk.parts[0].dev_letter = '\0';
	/*
	 * Bez kontenera OpenBSD jądro po disklabel -c zbuduje domyślną
	 * etykietę i nada literę partycji GPT/MBR. Walidacja nie może tego
	 * blokować przed zapisem.
	 */
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "format GPT bez litery dozwolony, gdy brak kontenera OpenBSD");

	/* Z kontenerem OpenBSD nowa partycja dostaje wpis aliasu i-p. */
	{
		PmPartition *cont = pm_disk_add_part(&disk, PM_KIND_GPT);

		if (cont != NULL) {
			snprintf(cont->id, sizeof cont->id, "GPT 3");
			snprintf(cont->type, sizeof cont->type, "OpenBSD");
			cont->index = 3;
			cont->sector_size = 512;
			cont->start = 61440ULL * 512;
			cont->size = 8192ULL * 512;
			cont->start_known = 1;
			cont->size_known = 1;
			cont->has_label = 1;
		}
		check(cont != NULL &&
		    pm_plan_validate(&disk, &plan, &caps, err,
		    sizeof err) == 0,
		    "format GPT bez litery dozwolony przy disklablu "
		    "(backend dopisze alias i-p)");
	}

	/* Rozwiązywanie litery na modelu po zapisie (bez urządzenia). */
	{
		PmDisk live;
		PmPartition target;
		PmPartition *p, *c;
		char letter = '\0';

		memset(&live, 0, sizeof live);
		snprintf(live.name, sizeof live.name, "sd9");
		live.scheme = PM_SCHEME_GPT;
		live.sector_size = 512;
		live.total_sectors = 200000;
		live.size = live.total_sectors * 512;
		live.size_known = 1;
		p = pm_disk_add_part(&live, PM_KIND_GPT);
		snprintf(p->id, sizeof p->id, "GPT 1");
		snprintf(p->type, sizeof p->type, "OpenBSD");
		p->index = 1;
		p->sector_size = 512;
		p->start = 2048ULL * 512;
		p->size = 40960ULL * 512;
		p->start_known = 1;
		p->size_known = 1;
		p->has_label = 1;
		c = pm_part_add_child(p, PM_KIND_LABEL);
		snprintf(c->id, sizeof c->id, "a");
		c->index = 0;
		c->sector_size = 512;
		c->start = 4096ULL * 512;
		c->size = 32768ULL * 512;
		c->start_known = 1;
		c->size_known = 1;
		p = pm_disk_add_part(&live, PM_KIND_GPT);
		snprintf(p->id, sizeof p->id, "GPT 2");
		snprintf(p->type, sizeof p->type, "EFI Sys");
		p->index = 2;
		p->sector_size = 512;
		p->start = 40960ULL * 512;
		p->size = 20480ULL * 512;
		p->start_known = 1;
		p->size_known = 1;
		p->dev_letter = 'i';

		memset(&target, 0, sizeof target);
		p = &target;
		p->kind = PM_KIND_LABEL;
		snprintf(p->id, sizeof p->id, "a");
		p->index = 0;
		p->sector_size = 512;
		p->start = 4096ULL * 512;
		p->size = 32768ULL * 512;
		p->start_known = 1;
		p->size_known = 1;
		check(pm_device_resolve_letter(&live, p, &letter, err,
		    sizeof err) == 0 && letter == 'a',
		    "rozwiązano literę partycji disklabel po geometrii");

		letter = '\0';
		p->kind = PM_KIND_GPT;
		snprintf(p->id, sizeof p->id, "GPT 2");
		p->index = 2;
		p->start = 40960ULL * 512;
		p->size = 20480ULL * 512;
		check(pm_device_resolve_letter(&live, p, &letter, err,
		    sizeof err) == 0 && letter == 'i',
		    "rozwiązano literę partycji GPT przez geometrię");

		p->size = 4096ULL * 512;
		check(pm_device_resolve_letter(&live, p, &letter, err,
		    sizeof err) != 0,
		    "odrzucono literę przy niezgodnej geometrii");
		pm_disk_free(&live);
	}

	/* doas */
	if (access("/usr/bin/doas", X_OK) == 0) {
		char *argv[7] = { (char *)"/usr/bin/doas", (char *)"-C",
		    (char *)"/etc/doas.conf", backend, NULL, NULL, NULL };

		run_capture(argv, out, sizeof out, &status);
		check(status == 0 && strstr(out, "permit") != NULL,
		    "doas -C: backend dozwolony przez politykę");
		argv[1] = (char *)"-n";
		argv[2] = backend;
		argv[3] = (char *)"--check";
		argv[4] = path;
		argv[5] = NULL;
		run_capture(argv, out, sizeof out, &status);
		check(status != 0 && strstr(out, "Authentication") != NULL,
		    "doas -n: brak autoryzacji, backend nieuruchomiony");
	}

	/* Pomocnik: protokół tylko-do-odczytu i brak znaczników w błędzie. */
	{
		char *argv1[] = { (char *)"./bin/pm-priv-helper",
		    (char *)"--capabilities", NULL };
		char *argv2[] = { (char *)"./bin/pm-priv-helper",
		    (char *)"--check", (char *)"sd0", NULL };

		if (run_capture(argv1, out, sizeof out, &status) == 0) {
			check(status == 0 && strstr(out, "read_only=1") != NULL &&
			    strstr(out, "version=0.5") != NULL,
			    "pomocnik deklaruje tylko odczyt i wersję");
		} else {
			check(0, "uruchomienie pomocnika --capabilities");
		}
		if (run_capture(argv2, out, sizeof out, &status) == 0) {
			check((status == 0 && strstr(out,
			    "device_read=yes") != NULL) ||
			    (status == 3 && strstr(out,
			    "device_read=no") != NULL),
			    "pomocnik --check zwraca jednoznaczny wynik");
			check(strstr(out, "@@") == NULL,
			    "pomocnik --check bez znaczników protokołu");
		} else {
			check(0, "uruchomienie pomocnika --check");
		}
		{
			char *argv3[] = { (char *)"./bin/pm-priv-helper",
			    (char *)"--read", (char *)"sd0", NULL };

			if (run_capture(argv3, out, sizeof out,
			    &status) == 0) {
				check(strstr(out, "disklabel_status=-1") == NULL &&
				    strstr(out, "fdisk_status=-1") == NULL,
				    "narzędzia działają pod execpromises");
				check(strstr(out,
				    "pledge: Operation not permitted") == NULL,
				    "brak błędu pledge w disklabel");
				check(strstr(out, "/usr/mdec/mbr") == NULL,
				    "fdisk widzi /usr/mdec/mbr (unveil)");
			} else {
				check(0, "uruchomienie pomocnika --read");
			}
		}
	}


	/* Regresja: niepełny/nieudany odczyt urządzenia blokuje write_allowed */
	memset(&changed, 0, sizeof changed);
	rc = pm_device_load("sd99", &changed, err, sizeof err);
	check(rc != 0 && changed.write_allowed == 0,
	    "niepełny odczyt urządzenia odmawia write_allowed");

	rc = pm_plan_execute_device("/dev/rsd1c", &disk, &plan, &changed,
	    err, sizeof err);
	check(rc != 0 && strstr(err, "pm-device-backend") != NULL,
	    "in-process device write wymaga zewnętrznego backendu");

	check_pqi_letters();
	identity_tests();
	ffs_shrink_recovery_tests();
	tool_timeout_policy_tests();

	pm_disk_free(&disk);
	unlink(path);
	unlink(path2);
	unlink(path3);
	unlink(path4);
	rmdir(dir);
	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_DEVICE FAIL\n");
		return 1;
	}
	printf("TEST_DEVICE PASS\n");
	return 0;
}
