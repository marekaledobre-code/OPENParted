/*
 * test_image.c - testy integracyjne backendu obrazów (0.2).
 *
 * Każdy test operuje wyłącznie na plikach w tests/out. Nie dotyka urządzeń
 * ani dysków systemowych.
 */
#include "pm_image.h"
#include "pm_model.h"
#include "pm_ops.h"
#include "pm_types.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/disklabel.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;
static int failures;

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

static uint64_t
le64(const unsigned char *p)
{
	return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static uint32_t
crc32_ref(const unsigned char *p, size_t len)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	int b;

	for (i = 0; i < len; i++) {
		crc ^= p[i];
		for (b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
	}
	return crc ^ 0xffffffffU;
}

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond) {
		printf("IMAGE OK   %s\n", msg);
	} else {
		printf("IMAGE FAIL %s\n", msg);
		failures++;
	}
}

static int
make_image(const char *path, uint64_t size)
{
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)size) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int
load_disk(const char *path, PmDisk *disk, char *err, size_t errlen)
{
	PmDiskList list;

	pm_disklist_init(&list);
	if (pm_image_load(path, &list, err, errlen) != 0)
		return -1;
	if (list.count != 1) {
		pm_disklist_clear(&list);
		return -1;
	}
	if (pm_disk_clone(disk, &list.disks[0]) != 0) {
		pm_disklist_clear(&list);
		return -1;
	}
	pm_disklist_clear(&list);
	return 0;
}

static int
execute(const char *path, PmDisk *disk, PmPlan *plan, const char *what)
{
	PmDisk out;
	PmBackendCaps caps;
	char err[512];

	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	if (pm_plan_validate(disk, plan, &caps, err, sizeof err) != 0) {
		printf("IMAGE FAIL %s: walidacja: %s\n", what, err);
		failures++;
		return -1;
	}
	if (pm_plan_execute_image(path, disk, plan, &out, err,
	    sizeof err) != 0) {
		printf("IMAGE FAIL %s: wykonanie: %s\n", what, err);
		failures++;
		return -1;
	}
	pm_disk_free(disk);
	*disk = out;
	return 0;
}

static int
validate_fails(const PmDisk *disk, const PmPlan *plan, const char *what)
{
	PmBackendCaps caps;
	char err[512];

	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	if (pm_plan_validate(disk, plan, &caps, err, sizeof err) == 0) {
		printf("IMAGE FAIL %s: walidacja nie wykryła błędu\n", what);
		failures++;
		return 0;
	}
	printf("IMAGE OK   %s: %s\n", what, err);
	checks++;
	return 1;
}

static int
run_cmd(char *const argv[])
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDWR);

		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		execv(argv[0], argv);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void
set_create(PmOperation *op, PmKind level, const char *type, uint64_t start,
    uint64_t size, const char *fs, const char *parent, const char *name)
{
	memset(op, 0, sizeof *op);
	op->kind = PM_OP_CREATE;
	op->level = level;
	op->start_lba = start;
	op->size_lba = size;
	snprintf(op->type, sizeof op->type, "%s", type);
	snprintf(op->fs, sizeof op->fs, "%s", fs);
	if (parent != NULL)
		snprintf(op->parent_id, sizeof op->parent_id, "%s", parent);
	if (name != NULL)
		snprintf(op->name, sizeof op->name, "%s", name);
}


/* --- S-02: integralnosc GPT ------------------------------------------ */

static void
put32le(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
}

static int
gpt_fresh(const char *path, PmDisk *disk)
{
	char err[256];

	unlink(path);
	if (make_image(path, 64ULL * 1024 * 1024) != 0)
		return -1;
	if (pm_image_init(path, PM_SCHEME_GPT, disk, err, sizeof err) != 0)
		return -1;
	pm_disk_free(disk);
	return 0;
}

static int
poke_byte(const char *path, uint64_t off)
{
	unsigned char b;
	int fd;

	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	if (pread(fd, &b, 1, (off_t)off) != 1) {
		close(fd);
		return -1;
	}
	b ^= 0xff;
	if (pwrite(fd, &b, 1, (off_t)off) != 1) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}


/*
 * W-03: ext2/ext3/ext4 rozroznia sie wylacznie po superbloku i jego
 * flagach. Ten test sprawdza wykrywanie na spreparowanych superblokach
 * (bez mkfs, bez urzadzen).
 */
static void
ext_probe_test(void)
{
	const char *path = "tests/out/extprobe.img";
	uint64_t size = 8ULL * 1024 * 1024;
	unsigned char sb[1024];
	char det[32];
	PmPartition part;
	struct {
		uint32_t compat;
		uint32_t incompat;
		uint32_t rocompat;
		const char *expect;
	} cases[] = {
		{ 0, 0, 0, "ext2" },
		{ 0x4, 0, 0, "ext3" },
		{ 0, 0x40, 0, "ext4" },
		{ 0, 0x80, 0, "ext4" },
		{ 0, 0, 0x400, "ext4" },
	};
	int fd;
	size_t i;

	check(make_image(path, size) == 0, "W-03: utworzono obraz testowy");
	fd = open(path, O_RDWR);
	check(fd >= 0, "W-03: otwarto obraz testowy");
	if (fd < 0) {
		unlink(path);
		return;
	}
	memset(&part, 0, sizeof part);
	part.start = 0;
	part.size = size;
	part.start_known = 1;
	part.size_known = 1;

	/* Brak superbloku: GUI musi pokazac brak typu, nie zgadywac. */
	det[0] = '\0';
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(det[0] == '\0', "W-03: brak superbloku to brak typu");

	for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		memset(sb, 0, sizeof sb);
		sb[56] = 0x53;
		sb[57] = 0xef;
		put32le(sb + 24, 2);	/* 1024 << 2 = 4096 */
		put32le(sb + 92, cases[i].compat);
		put32le(sb + 96, cases[i].incompat);
		put32le(sb + 100, cases[i].rocompat);
		check(pwrite(fd, sb, sizeof sb, 1024) == (ssize_t)sizeof sb,
		    "W-03: zapis superbloku testowego");
		det[0] = '\0';
		pm_image_probe_fs(path, &part, det, sizeof det);
		check(strcmp(det, cases[i].expect) == 0,
		    cases[i].expect);
	}
	close(fd);
	unlink(path);
}

static void
gpt_integrity_test(void)
{
	const char *path = "tests/out/gpt_integrity.img";
	PmDisk disk, loaded;
	char err[512];
	int fd;
	uint64_t total = 64ULL * 1024 * 1024 / 512;

	/* Poprawny GPT: zapis dozwolony, model spojny. */
	check(gpt_fresh(path, &disk) == 0, "S-02: utworzono poprawny GPT");
	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.write_allowed == 1 && loaded.gpt_valid == 1,
	    "S-02: poprawny GPT dozwala zapis");
	if (loaded.parts != NULL)
		pm_disk_free(&loaded);
	fd = open(path, O_RDONLY);
	check(fd >= 0 && pm_image_integrity_fd(fd, 64ULL * 1024 * 1024,
	    err, sizeof err) == 0, "S-02: kontrola integralnosci GPT = OK");
	if (fd >= 0)
		close(fd);

	/* Uszkodzone CRC naglowka glownego. */
	check(poke_byte(path, 512 + 56) == 0,
	    "S-02: uszkodzono pole naglowka GPT");
	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.write_allowed == 0 && loaded.gpt_valid == 0,
	    "S-02: bledne CRC naglowka blokuje zapis");
	if (loaded.parts != NULL)
		pm_disk_free(&loaded);
	fd = open(path, O_RDONLY);
	check(fd >= 0 && pm_image_integrity_fd(fd, 64ULL * 1024 * 1024,
	    err, sizeof err) != 0,
	    "S-02: kontrola wykrywa uszkodzony naglowek");
	if (fd >= 0)
		close(fd);

	/* Uszkodzona kopia zapasowa tablicy wpisow. */
	check(gpt_fresh(path, &disk) == 0, "S-02: odtworzono GPT");
	check(poke_byte(path, (total - 1 - 32) * 512) == 0,
	    "S-02: uszkodzono kopie tablicy wpisow");
	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.write_allowed == 0,
	    "S-02: niezgodna kopia wpisow blokuje zapis");
	if (loaded.parts != NULL)
		pm_disk_free(&loaded);

	/* Kopia naglowka z poprawnym CRC, ale innym GUID dysku. */
	check(gpt_fresh(path, &disk) == 0, "S-02: odtworzono GPT (2)");
	fd = open(path, O_RDWR);
	if (fd >= 0) {
		unsigned char bh[512];
		uint32_t hsize;

		check(pread(fd, bh, sizeof bh, (off_t)((total - 1) * 512)) ==
		    (ssize_t)sizeof bh, "S-02: odczyt kopii naglowka");
		hsize = le32(bh + 12);
		bh[56] ^= 0xff;
		put32le(bh + 16, 0);
		put32le(bh + 16, crc32_ref(bh, hsize));
		check(pwrite(fd, bh, sizeof bh,
		    (off_t)((total - 1) * 512)) == (ssize_t)sizeof bh,
		    "S-02: zapis niespojnej kopii naglowka");
		close(fd);
	}
	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.write_allowed == 0,
	    "S-02: niespojna kopia naglowka blokuje zapis");
	if (loaded.parts != NULL)
		pm_disk_free(&loaded);

	/* Protective MBR bez czytelnego naglowka GPT. */
	check(gpt_fresh(path, &disk) == 0, "S-02: odtworzono GPT (3)");
	check(poke_byte(path, 512) == 0, "S-02: uszkodzono sygnature GPT");
	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.write_allowed == 0,
	    "S-02: protective MBR bez GPT blokuje zapis");
	if (loaded.parts != NULL)
		pm_disk_free(&loaded);

	unlink(path);
}

static void
gpt_test(void)
{
	const char *path = "tests/out/gpt.img";
	PmDisk disk, loaded;
	PmPlan plan;
	PmOperation op;
	char err[512];
	unsigned char sig[8];
	unsigned char sec[512];
	char openbsd_guid[40];
	int fd;

	check(make_image(path, 64ULL * 1024 * 1024) == 0, "utworzono obraz GPT 64 MiB");
	check(pm_image_init(path, PM_SCHEME_GPT, &disk, err, sizeof err) == 0,
	    "zainicjalizowano GPT");
	check(disk.scheme == PM_SCHEME_GPT && disk.part_count == 0,
	    "pusta tablica GPT");
	check(disk.first_usable_lba > 0 && disk.last_usable_lba > 0,
	    "GPT ma obszar użyteczny");
	check(disk.gpt_valid == 1, "nagłówek GPT rozpoznany");

	pm_plan_init(&plan);
	set_create(&op, PM_KIND_GPT, "OpenBSD", 2048, 65536, "", NULL, "openbsd");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "dodano CREATE GPT");
	check(execute(path, &disk, &plan, "CREATE GPT OpenBSD") == 0,
	    "zapis CREATE GPT OpenBSD");
	check(disk.part_count == 1, "po zapisie jedna partycja GPT");
	snprintf(openbsd_guid, sizeof openbsd_guid, "%s",
	    disk.parts[0].unique_guid);
	check(openbsd_guid[0] != '\0', "OpenBSD ma unique GUID");
	pm_plan_clear(&plan);

	/* Ponowny odczyt z pliku, nie z modelu w pamięci. */
	check(load_disk(path, &loaded, err, sizeof err) == 0,
	    "ponowny odczyt GPT z pliku");
	check(loaded.part_count == 1 &&
	    strcmp(loaded.parts[0].type, "OpenBSD") == 0 &&
	    loaded.parts[0].start == 2048ULL * 512 &&
	    loaded.parts[0].size == 65536ULL * 512,
	    "odczyt GPT: OpenBSD 32 MiB od LBA 2048");
	pm_disk_free(&loaded);

	fd = open(path, O_RDONLY);
	check(fd >= 0 && pread(fd, sig, sizeof sig, 512) == (ssize_t)sizeof sig &&
	    memcmp(sig, "EFI PART", 8) == 0, "nagłówek GPT w pliku");
	if (fd >= 0) {
		unsigned char hdr[512], bak[512], ent[16];
		uint32_t stored_crc;
		uint64_t total = 64ULL * 1024 * 1024 / 512;

		check(pread(fd, sec, sizeof sec, 0) == (ssize_t)sizeof sec &&
		    sec[446 + 4] == 0xee, "protective MBR w pliku");
		check(pread(fd, hdr, sizeof hdr, 512) ==
		    (ssize_t)sizeof hdr && memcmp(hdr, "EFI PART", 8) == 0 &&
		    le64(hdr + 24) == 1 && le64(hdr + 32) == total - 1 &&
		    le64(hdr + 72) == 2 && le32(hdr + 80) == 128,
		    "niezależny odczyt nagłówka GPT");
		stored_crc = le32(hdr + 16);
		hdr[16] = hdr[17] = hdr[18] = hdr[19] = 0;
		check(crc32_ref(hdr, 92) == stored_crc,
		    "CRC32 nagłówka GPT zgodne z niezależnym obliczeniem");
		check(pread(fd, bak, sizeof bak, (total - 1) * 512) ==
		    (ssize_t)sizeof bak && memcmp(bak, "EFI PART", 8) == 0 &&
		    le64(bak + 24) == total - 1 && le64(bak + 32) == 1,
		    "kopia nagłówka GPT na końcu dysku");
		check(pread(fd, ent, sizeof ent, 2 * 512) ==
		    (ssize_t)sizeof ent &&
		    ent[0] == 0xa0 && ent[1] == 0xc7 && ent[2] == 0x4c &&
		    ent[3] == 0x82, "GUID OpenBSD w pierwszym wpisie GPT");
		close(fd);
	}

	/* Symuluj model z fdisk: brak GUID-ów w pamięci. */
	disk.parts[0].type_guid[0] = '\0';
	disk.parts[0].unique_guid[0] = '\0';

	/* Druga partycja: EFI 8 MiB. */
	pm_plan_init(&plan);
	set_create(&op, PM_KIND_GPT, "EFI Sys", 67584, 16384, "FAT", NULL,
	    "efi");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "CREATE GPT EFI") == 0,
	    "zapis CREATE GPT EFI");
	check(disk.part_count == 2, "po zapisie dwie partycje GPT");
	check(strcmp(disk.parts[0].unique_guid, openbsd_guid) == 0,
	    "unique GUID istniejącej partycji zachowany");
	pm_plan_clear(&plan);

	/* Usunięcie EFI. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 2");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "DELETE GPT EFI") == 0,
	    "zapis DELETE GPT EFI");
	check(disk.part_count == 1, "po usunięciu jedna partycja GPT");
	pm_plan_clear(&plan);

	/* Powiększenie OpenBSD do 40 MiB. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	op.size_lba = 81920;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "RESIZE GPT 1") == 0,
	    "zapis RESIZE GPT 1");
	check(disk.parts[0].size == 81920ULL * 512,
	    "rozmiar GPT 1 po powiększeniu");
	pm_plan_clear(&plan);

	/* Partycja disklabel wewnątrz OpenBSD: 8 MiB od LBA 4096. */
	pm_plan_init(&plan);
	set_create(&op, PM_KIND_LABEL, "disklabel", 4096, 16384, "ffs",
	    "GPT 1", NULL);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "CREATE LABEL") == 0,
	    "zapis CREATE partycji disklabel");
	check(disk.parts[0].child_count == 1 &&
	    strcmp(disk.parts[0].children[0].id, "a") == 0,
	    "partycja disklabel a w modelu");
	pm_plan_clear(&plan);

	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.parts[0].child_count == 1,
	    "ponowny odczyt partycji disklabel");
	pm_disk_free(&loaded);
	{
		unsigned char lb[512];
		uint16_t stored, sum = 0;
		size_t i;
		uint64_t off = 1048576 + 512;

		fd = open(path, O_RDONLY);
		check(fd >= 0 && pread(fd, lb, sizeof lb, off) ==
		    (ssize_t)sizeof lb &&
		    le32(lb) == 0x82564557U && le16(lb + 138) == 16,
		    "binarny nagłówek disklabel w obrazie");
		if (fd >= 0) {
			stored = le16(lb + 136);
			/* suma XOR do końca 16 wpisów, bez pola sumy */
			lb[136] = lb[137] = 0;
			for (i = 0; i < 148 + 16 * 16; i += 2)
				sum ^= le16(lb + i);
			check(sum == stored,
			    "suma kontrolna disklabel zgodna z niezależnym "
			    "obliczeniem");
			check(le32(lb + 152) == 4096 &&
			    le32(lb + 148) == 16384,
			    "partycja a: offset 4096, rozmiar 16384");
			close(fd);
		}
	}

	/* Format FFS partycji a + weryfikacja dumpfs. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "FORMAT ffs") == 0,
	    "zapis FORMAT ffs na partycji a");
	pm_plan_clear(&plan);
	{
		char fstype[32];
		PmPartition *p = &disk.parts[0].children[0];

		pm_image_probe_fs(path, p, fstype, sizeof fstype);
		check(strcmp(fstype, "ffs") == 0,
		    "sygnał FFS odczytany po formatowaniu");
		check(pm_image_extract_partition(path, p,
		    "tests/out/part_a.img", err, sizeof err) == 0,
		    "ekstrakcja partycji a");
		{
			char *argv[] = { (char *)"/sbin/dumpfs",
			    (char *)"tests/out/part_a.img", NULL };

			check(run_cmd(argv) == 0,
			    "dumpfs akceptuje FFS z partycji a");
		}
	}

	/* Formaty negatywne. */
	pm_plan_init(&plan);
	set_create(&op, PM_KIND_GPT, "OpenBSD", 2049, 2048, "", NULL, NULL);
	pm_plan_add(&plan, &op, err, sizeof err);
	validate_fails(&disk, &plan, "odrzucono niewyrównany start");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	set_create(&op, PM_KIND_GPT, "OpenBSD", 2048, 2048, "", NULL, NULL);
	pm_plan_add(&plan, &op, err, sizeof err);
	validate_fails(&disk, &plan, "odrzucono nakładanie partycji");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	set_create(&op, PM_KIND_GPT, "OpenBSD", 131072, 2048, "", NULL, NULL);
	pm_plan_add(&plan, &op, err, sizeof err);
	validate_fails(&disk, &plan, "odrzucono wyjście poza dysk");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	op.size_lba = 4096;
	pm_plan_add(&plan, &op, err, sizeof err);
	validate_fails(&disk, &plan, "odrzucono zmniejszanie");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	validate_fails(&disk, &plan, "odrzucono format kontenera OpenBSD");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_GROWFS;
	snprintf(op.target_id, sizeof op.target_id, "a");
	pm_plan_add(&plan, &op, err, sizeof err);
	validate_fails(&disk, &plan, "odrzucono growfs na obrazie");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	validate_fails(&disk, &plan, "odrzucono pustą kolejkę");

	pm_disk_free(&disk);
}

static void
mbr_test(void)
{
	const char *path = "tests/out/mbr.img";
	PmDisk disk, loaded;
	PmPlan plan;
	PmOperation op;
	char err[512];
	unsigned char sec[512];
	int fd;

	check(make_image(path, 32ULL * 1024 * 1024) == 0,
	    "utworzono obraz MBR 32 MiB");
	check(pm_image_init(path, PM_SCHEME_MBR, &disk, err, sizeof err) == 0,
	    "zainicjalizowano MBR");
	check(disk.scheme == PM_SCHEME_MBR && disk.part_count == 0,
	    "pusta tablica MBR");
	{
		unsigned char boot[16];
		int bfd;

		memset(boot, 0xa5, sizeof boot);
		bfd = open(path, O_RDWR);
		check(bfd >= 0 && pwrite(bfd, boot, sizeof boot, 0) ==
		    (ssize_t)sizeof boot, "zapis znacznika boot code MBR");
		if (bfd >= 0)
			close(bfd);
	}

	pm_plan_init(&plan);
	set_create(&op, PM_KIND_MBR, "OpenBSD", 2048, 16384, "", NULL, NULL);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "CREATE MBR OpenBSD") == 0,
	    "zapis CREATE MBR OpenBSD");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_RESIZE;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	op.size_lba = 24576;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "RESIZE MBR 0") == 0,
	    "zapis RESIZE MBR 0");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	set_create(&op, PM_KIND_MBR, "FAT32", 26624, 8192, "FAT", NULL, NULL);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "CREATE MBR FAT") == 0,
	    "zapis CREATE MBR FAT");
	check(disk.part_count == 2 && disk.parts[1].mbr_type == 0x0c,
	    "typ MBR 0x0C zapisany w modelu");
	pm_plan_clear(&plan);

	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.part_count == 2 &&
	    loaded.parts[0].mbr_type == 0xa6 &&
	    loaded.parts[1].mbr_type == 0x0c,
	    "ponowny odczyt MBR: OpenBSD + FAT32");
	pm_disk_free(&loaded);

	fd = open(path, O_RDONLY);
	check(fd >= 0 && pread(fd, sec, sizeof sec, 0) == (ssize_t)sizeof sec &&
	    sec[510] == 0x55 && sec[511] == 0xaa,
	    "sygnatura MBR w pliku");
	check(sec[0] == 0xa5 && sec[15] == 0xa5,
	    "boot code MBR zachowany przy zapisie tablicy");
	if (fd >= 0)
		close(fd);

	/* Format FAT na partycji 2. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "MBR 1");
	snprintf(op.fs, sizeof op.fs, "FAT");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(execute(path, &disk, &plan, "FORMAT FAT") == 0,
	    "zapis FORMAT FAT na partycji MBR");
	pm_plan_clear(&plan);
	{
		char fstype[32];

		pm_image_probe_fs(path, &disk.parts[1], fstype,
		    sizeof fstype);
		check(strcmp(fstype, "FAT") == 0,
		    "sygnał FAT odczytany po formatowaniu");
	}

	pm_disk_free(&disk);
}

static void
none_test(void)
{
	const char *path = "tests/out/none.img";
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	char err[512];

	check(make_image(path, 16ULL * 1024 * 1024) == 0,
	    "utworzono obraz bez tablicy");
	check(load_disk(path, &disk, err, sizeof err) == 0,
	    "odczyt obrazu bez tablicy");
	check(disk.scheme == PM_SCHEME_NONE && disk.part_count == 0,
	    "obraz bez tablicy rozpoznany jako NONE");

	pm_plan_init(&plan);
	set_create(&op, PM_KIND_GPT, "OpenBSD", 2048, 2048, "", NULL, NULL);
	pm_plan_add(&plan, &op, err, sizeof err);
	validate_fails(&disk, &plan, "odrzucono CREATE bez tablicy");
	pm_plan_clear(&plan);

	check(pm_image_write("/dev/null", &disk, err, sizeof err) != 0 &&
	    strstr(err, "pliku") != NULL,
	    "zapis obrazu odrzuca urządzenie /dev/null");
	check(pm_image_extract_partition("/dev/null", &disk.parts[0],
	    "tests/out/niepowinno.img", err, sizeof err) != 0,
	    "ekstrakcja odrzuca urządzenie");
	pm_disk_free(&disk);
}


static void
regression_safety_test(void)
{
	const char *mbr_img = "tests/out/reg_mbr.img";
	const char *gpt_img = "tests/out/reg_gpt.img";
	PmDisk disk, loaded;
	PmDiskList list;
	PmPlan plan;
	PmOperation op;
	PmPartition *p;
	char err[512];
	uint64_t lba2048 = 2048ULL * 512ULL;
	int fd;
	unsigned char sec[512];

	/* 1. Blokada zapisu disklabel do partycji FAT32 */
	check(make_image(mbr_img, 32ULL * 1024ULL * 1024ULL) == 0,
	    "reg: utworzono obraz MBR 32 MiB");
	check(pm_image_init(mbr_img, PM_SCHEME_MBR, &disk, err, sizeof err) == 0,
	    "reg: zainicjalizowano MBR");
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	op.start_lba = 2048;
	op.size_lba = 16384;
	snprintf(op.type, sizeof op.type, "FAT32");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_execute_image(mbr_img, &disk, &plan, &loaded, err,
	    sizeof err) == 0, "reg: utworzono FAT32");
	pm_disk_free(&disk);
	loaded.parts[0].has_label = 1;
	check(pm_image_write(mbr_img, &loaded, err, sizeof err) != 0,
	    "reg: odmowa zapisu disklabel do FAT32");
	/* Sprawdź, że w sektorze 2049 nie zapisano magic disklabel (0x82564557) */
	fd = open(mbr_img, O_RDONLY);
	check(fd >= 0 && pread(fd, sec, sizeof sec, lba2048 + 512) == 512 &&
	    !(sec[0] == 0x57 && sec[1] == 0x45 && sec[2] == 0x56 &&
	    sec[3] == 0x82), "reg: sektor FAT32 wolny od magic disklabel");
	if (fd >= 0)
		close(fd);
	pm_disk_free(&loaded);
	pm_plan_clear(&plan);

	/* 2. Zachowanie numeru slotu MBR 1 po usunięciu MBR 0 */
	pm_disklist_init(&list);
	check(pm_image_load(mbr_img, &list, err, sizeof err) == 0,
	    "reg: wczytano obraz MBR");
	disk = list.disks[0];
	list.disks[0].parts = NULL;
	list.disks[0].part_count = 0;
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	op.start_lba = 20480;
	op.size_lba = 16384;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_execute_image(mbr_img, &disk, &plan, &loaded, err,
	    sizeof err) == 0, "reg: dodano MBR 1 OpenBSD");
	pm_disk_free(&disk);
	pm_plan_clear(&plan);
	/* Teraz usuń MBR 0 (FAT32) i sprawdź, że OpenBSD zostaje w slocie MBR 1 */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "MBR 0");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_execute_image(mbr_img, &loaded, &plan, &disk, err,
	    sizeof err) == 0, "reg: usunięto MBR 0");
	check(disk.part_count == 1 && disk.parts[0].index == 1 &&
	    strcmp(disk.parts[0].id, "MBR 1") == 0,
	    "reg: MBR 1 zachował slot 1 po usunięciu MBR 0");
	pm_plan_clear(&plan);
	pm_disk_free(&loaded);

	/* 3. Zapis litery disklabel z pełnej nazwy sd1i -> slot i (8) */
	p = pm_part_add_child(&disk.parts[0], PM_KIND_LABEL);
	check(p != NULL, "reg: dodano dziecko disklabel");
	if (p != NULL) {
		snprintf(p->id, sizeof p->id, "sd1i");
		snprintf(p->fs, sizeof p->fs, "ffs");
		p->index = 8;
		p->sector_size = 512;
		p->start = 22528ULL * 512ULL;
		p->size = 8192ULL * 512ULL;
		p->start_known = 1;
		p->size_known = 1;
		disk.parts[0].has_label = 1;
	}
	check(pm_image_write(mbr_img, &disk, err, sizeof err) == 0,
	    "reg: zapisano disklabel sd1i");
	pm_disk_free(&disk);
	pm_disklist_init(&list);
	check(pm_image_load(mbr_img, &list, err, sizeof err) == 0 &&
	    list.disks[0].part_count == 1 &&
	    list.disks[0].parts[0].child_count == 1 &&
	    list.disks[0].parts[0].children[0].index == 8 &&
	    strcmp(list.disks[0].parts[0].children[0].id, "i") == 0,
	    "reg: roundtrip zachował literę disklabel i (slot 8)");
	pm_disklist_clear(&list);

	/* 4. Zachowanie numeru slotu GPT 2 po usunięciu GPT 1 */
	check(make_image(gpt_img, 64ULL * 1024ULL * 1024ULL) == 0,
	    "reg: utworzono obraz GPT 64 MiB");
	check(pm_image_init(gpt_img, PM_SCHEME_GPT, &disk, err, sizeof err) == 0,
	    "reg: zainicjalizowano GPT");
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	op.start_lba = 2048;
	op.size_lba = 8192;
	snprintf(op.type, sizeof op.type, "EFI Sys");
	pm_plan_add(&plan, &op, err, sizeof err);
	op.start_lba = 12288;
	op.size_lba = 16384;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_execute_image(gpt_img, &disk, &plan, &loaded, err,
	    sizeof err) == 0, "reg: utworzono GPT 1 i GPT 2");
	pm_disk_free(&disk);
	pm_plan_clear(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_execute_image(gpt_img, &loaded, &plan, &disk, err,
	    sizeof err) == 0, "reg: usunięto GPT 1");
	check(disk.part_count == 1 && disk.parts[0].index == 2 &&
	    strcmp(disk.parts[0].id, "GPT 2") == 0,
	    "reg: GPT 2 zachował slot 2 po usunięciu GPT 1");
	pm_disk_free(&loaded);
	pm_disk_free(&disk);
	pm_plan_clear(&plan);
	unlink(mbr_img);
	unlink(gpt_img);
}


static void
raw_label_sector_test(void)
{
	const char *path = "tests/out/raw-label.img";
	PmDisk disk;
	PmPlan plan;
	PmOperation op;
	char err[512];
	unsigned char marker[2048];
	uint64_t label_off = 2048ULL * 512ULL + 512ULL;
	uint64_t marker_off = label_off + 512ULL;
	int fd, i, ok = 1;

	check(make_image(path, 1024ULL * 1024 * 1024) == 0,
	    "label512: utworzono obraz 1 GiB");
	check(pm_image_init(path, PM_SCHEME_MBR, &disk, err, sizeof err) == 0,
	    "label512: zainicjalizowano MBR");
	memset(marker, 0xA5, sizeof marker);
	fd = open(path, O_RDWR);
	check(fd >= 0 && pwrite(fd, marker, sizeof marker,
	    (off_t)marker_off) == (ssize_t)sizeof marker,
	    "label512: znacznik po sektorze etykiety zapisany");
	if (fd >= 0)
		close(fd);

	pm_plan_init(&plan);
	set_create(&op, PM_KIND_MBR, "OpenBSD", 2048, 524288, "", NULL,
	    "obsd");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "label512: CREATE kontenera OpenBSD");
	set_create(&op, PM_KIND_LABEL, "disklabel", 4096, 522240, "ffs",
	    "MBR 0", NULL);
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "label512: CREATE partycji a");
	check(execute(path, &disk, &plan, "label512 APPLY") == 0,
	    "label512: zapis tablicy i etykiety");

	check(disk.part_count == 1 && disk.parts[0].child_count == 1 &&
	    strcmp(disk.parts[0].children[0].id, "a") == 0 &&
	    disk.parts[0].children[0].start == 4096ULL * 512ULL &&
	    disk.parts[0].children[0].size == 522240ULL * 512ULL,
	    "label512: ponowny odczyt widzi partycję a");

	fd = open(path, O_RDONLY);
	check(fd >= 0, "label512: otwarcie obrazu do weryfikacji");
	if (fd >= 0) {
		memset(marker, 0, sizeof marker);
		check(pread(fd, marker, sizeof marker, (off_t)marker_off) ==
		    (ssize_t)sizeof marker,
		    "label512: odczyt znacznika po etykiecie");
		for (i = 0; i < (int)sizeof marker; i++) {
			if (marker[i] != 0xA5) {
				ok = 0;
				break;
			}
		}
		check(ok, "label512: zapis etykiety nie wyszedł poza 512 B");
		if (disk.part_count == 1) {
			char verr[512];

			verr[0] = '\0';
			PmPartition fake;

			check(pm_image_verify_label_fd(fd, &disk.parts[0],
			    disk.parts[0].children,
			    disk.parts[0].child_count, verr,
			    sizeof verr) == 0,
			    "label512: bezpośrednia weryfikacja sektora etykiety");
			fake = disk.parts[0].children[0];
			fake.start += 512;
			verr[0] = '\0';
			check(pm_image_verify_label_fd(fd, &disk.parts[0],
			    &fake, 1, verr, sizeof verr) != 0,
			    "label512: wykryto niezgodny wpis partycji a");
		}
		close(fd);
	}
	pm_disk_free(&disk);
	pm_plan_clear(&plan);
	unlink(path);
}


static void
raw_label_4k_test(void)
{
	const char *path = "tests/out/raw-label4k.img";
	PmDisk disk, loaded;
	PmPartition outer, *p;
	char err[512];
	unsigned char marker[3072], got[3072];
	int fd, i, ok = 1;

	check(make_image(path, 1024ULL * 1024) == 0,
	    "label4k: utworzono obraz 1 MiB");
	memset(marker, 0x5A, sizeof marker);
	fd = open(path, O_RDWR);
	check(fd >= 0 && pwrite(fd, marker, sizeof marker, 1024) ==
	    (ssize_t)sizeof marker,
	    "label4k: znacznik po sektorze etykiety zapisany");

	memset(&disk, 0, sizeof disk);
	disk.scheme = PM_SCHEME_NONE;
	disk.has_disklabel = 1;
	disk.sector_size = 4096;
	disk.total_sectors = 256;
	disk.size = 256ULL * 4096ULL;
	disk.size_known = 1;
	p = pm_disk_add_part(&disk, PM_KIND_LABEL);
	check(p != NULL, "label4k: model partycji a");
	if (p != NULL) {
		snprintf(p->id, sizeof p->id, "a");
		snprintf(p->type, sizeof p->type, "disklabel");
		snprintf(p->fs, sizeof p->fs, "ffs");
		p->index = 0;
		p->sector_size = 4096;
		p->start = 4096;
		p->size = 128ULL * 4096ULL;
		p->start_known = 1;
		p->size_known = 1;
	}
	err[0] = '\0';
	check(pm_image_write_fd(fd, &disk, disk.size, err,
	    sizeof err) == 0, "label4k: zapis etykiety w sektorze 4K");
	if (fd >= 0)
		close(fd);

	fd = open(path, O_RDONLY);
	check(fd >= 0, "label4k: otwarcie obrazu");
	if (fd >= 0) {
		memset(&outer, 0, sizeof outer);
		snprintf(outer.id, sizeof outer.id, "dysk");
		outer.start_known = 1;
		outer.size_known = 1;
		outer.sector_size = 4096;
		outer.start = 0;
		outer.size = 256ULL * 4096ULL;
		err[0] = '\0';
		check(pm_image_verify_label_fd(fd, &outer, disk.parts,
		    disk.part_count, err, sizeof err) == 0,
		    "label4k: bezpośrednia weryfikacja etykiety");
		memset(got, 0, sizeof got);
		check(pread(fd, got, sizeof got, 1024) ==
		    (ssize_t)sizeof got, "label4k: odczyt znacznika");
		for (i = 0; i < (int)sizeof got; i++) {
			if (got[i] != 0x5A) {
				ok = 0;
				break;
			}
		}
		check(ok, "label4k: zapis nie uszkodził reszty sektora 4K");
		close(fd);
	}
	pm_disk_free(&disk);
	check(load_disk(path, &loaded, err, sizeof err) == 0 &&
	    loaded.sector_size == 4096 && loaded.part_count == 1 &&
	    strcmp(loaded.parts[0].id, "a") == 0 &&
	    loaded.parts[0].start == 4096,
	    "label4k: odczyt obrazu widzi partycję a");
	if (loaded.parts != NULL)
		pm_disk_free(&loaded);
	unlink(path);
}

/* fsck_msdos requires a device disklabel. Check the extracted image directly. */
static int
check_fat_image(const char *path, const char *fs)
{
	unsigned char boot[512], a[512], b[512];
	uint32_t start, size, i;
	int fd = open(path, O_RDONLY), ok = 0;

	if (fd < 0)
		return 0;
	if (read(fd, boot, sizeof boot) != sizeof boot || le16(boot + 11) != 512 ||
	    boot[16] != 2 || le16(boot + 510) != 0xaa55 ||
	    memcmp(boot + (strcmp(fs, "FAT32") == 0 ? 82 : 54), fs, 5) != 0)
		goto out;
	start = le16(boot + 14);
	size = le16(boot + 22);
	if (size == 0)
		size = le32(boot + 36);
	for (i = 0; i < size; i++) {
		if (pread(fd, a, 512, (start + i) * 512ULL) != 512 ||
		    pread(fd, b, 512, (start + size + i) * 512ULL) != 512 ||
		    memcmp(a, b, 512) != 0 || (i == 0 && a[0] != boot[21]))
			goto out;
	}
	ok = size != 0 && pread(fd, a, 512, (start + 2 * size) * 512ULL) == 512 &&
	    a[0] == 0;
out:
	close(fd);
	return ok;
}

static void
quick_udf_test(void)
{
	const char *path = "tests/out/quick-udf.img";
	PmPartition p = {0};
	char err[512], det[32], c;
	int fd;

	if (!pm_fs_available("udf", 1))
		return;
	p.start_known = p.size_known = 1;
	p.start = 1ULL << 20;
	p.size = 128ULL << 20;
	p.sector_size = 512;
	snprintf(p.type, sizeof p.type, "%s", pm_format_type("udf")->name);
	if (make_image(path, p.size + 2 * p.start) ||
	    (fd = open(path, O_RDWR)) < 0) {
		check(0, "UDF: obraz testowy");
		return;
	}
	check(pwrite(fd, "A", 1, p.start - 1) == 1 &&
	    pwrite(fd, "Z", 1, p.start + p.size) == 1 &&
	    pwrite(fd, "XFSB", 4, p.start) == 4 &&
	    pwrite(fd, "_BHRfS_M", 8, p.start + (64ULL << 20) + 64) == 8 &&
	    pwrite(fd, "K", 1, p.start + (32ULL << 20)) == 1 &&
	    pm_image_format_partition(path, &p, "udf", err, sizeof err) == 0 &&
	    pm_image_verify_format(path, &p, "udf", det, sizeof det) == 0,
	    "UDF: szybki FORMAT");
	check(pread(fd, &c, 1, p.start) == 1 && c == 0 &&
	    pread(fd, &c, 1, p.start + (64ULL << 20) + 64) == 1 && c == 0 &&
	    pread(fd, &c, 1, p.start + (32ULL << 20)) == 1 && c == 'K',
	    "UDF: usunięte sygnatury i pominięte wolne bloki");
	check(pread(fd, &c, 1, p.start - 1) == 1 && c == 'A' &&
	    pread(fd, &c, 1, p.start + p.size) == 1 && c == 'Z',
	    "UDF: granice partycji");
	close(fd);
	unlink(path);
}

static void
format_variants_test(void)
{
	static const struct {
		char *fs, *tool, *flags;
		unsigned int mib;
	} cases[] = {
		{ "FFS1", "/sbin/fsck_ffs", "-fn", 32 },
		{ "FFS2", "/sbin/fsck_ffs", "-fn", 32 },
		{ "FAT12", NULL, NULL, 4 },
		{ "FAT16", NULL, NULL, 16 },
		{ "FAT32", NULL, NULL, 64 },
		{ "ext2", "/usr/local/sbin/e2fsck", "-fn", 32 },
		{ "ext3", "/usr/local/sbin/e2fsck", "-fn", 32 },
		{ "ext4", "/usr/local/sbin/e2fsck", "-fn", 32 },
		{ "NTFS", "/usr/local/bin/ntfsfix", "-n", 32 },
		{ "ufs1", NULL, NULL, 64 },
		{ "ufs2", NULL, NULL, 64 },
		{ "ffsv1", NULL, NULL, 64 },
		{ "ffsv2", NULL, NULL, 64 },
		{ "xfs", NULL, NULL, 384 },
		{ "exFAT", NULL, NULL, 32 },
		{ "linux-swap", NULL, NULL, 32 },
		{ "hfs", NULL, NULL, 32 },
		{ "hfsplus", NULL, NULL, 32 },
		{ "udf", NULL, NULL, 32 },
		{ "btrfs", NULL, NULL, 128 },
		{ "f2fs", NULL, NULL, 128 },
		{ "nilfs2", NULL, NULL, 256 },
	};
	const char *path = "tests/out/format.img";
	char slice[] = "tests/out/format-part.img", err[512], det[32];
	size_t i;

	for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		const char *fs = cases[i].fs;
		char *argv[] = { cases[i].tool, cases[i].flags, slice, NULL };
		uint64_t sectors = cases[i].mib * 2048;
		PmDisk disk;
		PmOperation op;
		PmPlan plan;
		PmPartition *p;
		int ffs = pm_fs_is_ffs(fs);
		int gpt = pm_fs_foreign_ufs(fs);
		const PmPartitionType *type = pm_format_type(fs);

		if (!pm_fs_available(fs, 1))
			continue;
		if (make_image(path, (cases[i].mib + 4ULL) << 20) != 0 ||
		    pm_image_init(path, gpt ? PM_SCHEME_GPT : PM_SCHEME_MBR,
		     &disk, err, sizeof err) != 0) {
			check(0, "FORMAT: obraz");
			return;
		}
		pm_plan_init(&plan);
		set_create(&op, gpt ? PM_KIND_GPT : PM_KIND_MBR,
		    type ? type->name : ffs ? "OpenBSD" :
		    (strncmp(fs, "ext", 3) == 0 ? "Linux" : "Microsoft Basic Data"),
		    2048, sectors + (ffs ? 2048 : 0), "", NULL, NULL);
		check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "CREATE");
		if (ffs) {
			set_create(&op, PM_KIND_LABEL, "disklabel", 4096,
			    sectors, fs, "MBR 0", NULL);
			check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "disklabel");
		}
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_FORMAT;
		snprintf(op.target_id, sizeof op.target_id, "%s",
		    ffs ? "a" : gpt ? "GPT 1" : "MBR 0");
		snprintf(op.fs, sizeof op.fs, "%s", fs);
		check(pm_plan_add(&plan, &op, err, sizeof err) == 0, "FORMAT");
		if (execute(path, &disk, &plan, fs) == 0) {
			p = ffs ? &disk.parts[0].children[0] : &disk.parts[0];
			check(p->size == sectors * 512 && p->fs_confirmed &&
			    pm_image_verify_format(path, p, fs, det, sizeof det) == 0 &&
			    strcmp(det, fs) == 0 && pm_image_extract_partition(path,
			    p, slice, err, sizeof err) == 0 && (pm_fs_is_fat(fs) ?
			    check_fat_image(slice, fs) : type ? strcmp(p->fs, fs) == 0 :
			    run_cmd(argv) == 0), fs);
			unlink(slice);
		}
		pm_disk_free(&disk);
		unlink(path);
	}
}

static void
foreign_partition_test(void)
{
	static const struct { const char *type, *fs; unsigned int mbr; } cases[] = {
		{ "FreeBSD UFS", "ufs1", 0xA5 },
		{ "FreeBSD UFS", "ufs2", 0xA5 },
		{ "NetBSD FFS", "ffsv1", 0xA9 },
		{ "NetBSD FFS", "ffsv2", 0xA9 },
		{ "Apple HFS+", "hfsplus", 0xAF },
		{ "Apple APFS", "apfs", 0 },
		{ "Linux filesystem", "btrfs", 0x83 },
		{ "Linux filesystem", "xfs", 0x83 },
	};
	const char *path = "tests/out/foreign-partition.img";
	PmDisk disk, loaded;
	PmPlan plan;
	PmOperation op;
	char err[512];
	size_t i;
	int mbr;

	for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		for (mbr = 0; mbr <= 1; mbr++) {
			if (mbr && cases[i].mbr == 0)
				continue;
			check(make_image(path, 32ULL * 1024 * 1024) == 0,
			    "foreign: obraz testowy");
			check(pm_image_init(path,
			    mbr ? PM_SCHEME_MBR : PM_SCHEME_GPT,
			    &disk, err, sizeof err) == 0,
			    "foreign: inicjalizacja tablicy");
			pm_disk_free(&disk);
			if (load_disk(path, &disk, err, sizeof err) != 0) {
				check(0, "foreign: odczyt pustej tablicy");
				unlink(path);
				return;
			}
			pm_plan_init(&plan);
			set_create(&op, mbr ? PM_KIND_MBR : PM_KIND_GPT,
			    cases[i].type, 2048, 16384, "", NULL, "foreign");
			check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
			    "foreign: CREATE w kolejce");
			memset(&op, 0, sizeof op);
			op.kind = PM_OP_FORMAT;
			snprintf(op.target_id, sizeof op.target_id,
			    "%s", mbr ? "MBR 0" : "GPT 1");
			snprintf(op.fs, sizeof op.fs, "%s", cases[i].fs);
			check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
			    "foreign: FORMAT w kolejce testowej");
			if (!pm_fs_available(cases[i].fs, 1))
				validate_fails(&disk, &plan,
				    "foreign: FORMAT bez narzędzia odrzucony");
			pm_plan_clear(&plan);
			pm_plan_init(&plan);
			set_create(&op, mbr ? PM_KIND_MBR : PM_KIND_GPT,
			    cases[i].type, 2048, 16384, "", NULL, "foreign");
			pm_plan_add(&plan, &op, err, sizeof err);
			check(execute(path, &disk, &plan,
			    "foreign: CREATE bez FORMAT") == 0,
			    "foreign: zapis samej partycji");
			pm_plan_clear(&plan);
			check(load_disk(path, &loaded, err, sizeof err) == 0,
			    "foreign: ponowny odczyt obrazu");
			check(loaded.part_count == 1 &&
			    strcmp(loaded.parts[0].type, cases[i].type) == 0 &&
			    loaded.parts[0].fs[0] == '\0' &&
			    (!mbr ? strcmp(loaded.parts[0].type_guid,
			    pm_type_by_name(cases[i].type)->gpt_guid) == 0 :
			    loaded.parts[0].mbr_type == cases[i].mbr),
			    "foreign: typ zapisany, FS nieudawany");
			pm_disk_free(&loaded);
			pm_disk_free(&disk);
			unlink(path);
		}
	}
}

static void
foreign_signature_test(void)
{
	const char *path = "tests/out/foreign-signature.img";
	PmPartition part;
	unsigned char buf[512];
	char det[32];
	int fd;

	check(make_image(path, 4ULL * 1024 * 1024) == 0,
	    "foreign: obraz sygnatur");
	fd = open(path, O_RDWR);
	check(fd >= 0, "foreign: otwarcie sygnatur");
	if (fd < 0)
		return;
	memset(&part, 0, sizeof part);
	part.start_known = part.size_known = 1;
	part.size = 4ULL * 1024 * 1024;
	memset(buf, 0, sizeof buf);
	memcpy(buf, "XFSB", 4); buf[6] = 0x10;
	check(pwrite(fd, buf, sizeof buf, 0) == sizeof buf,
	    "foreign: sygnatura XFS");
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(strcmp(det, "xfs") == 0, "foreign: detekcja XFS");
	memset(buf, 0, sizeof buf);
	memcpy(buf + 32, "NXSB", 4); buf[37] = 0x10;
	check(pwrite(fd, buf, sizeof buf, 0) == sizeof buf,
	    "foreign: sygnatura APFS");
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(strcmp(det, "apfs") == 0, "foreign: detekcja APFS");
	memset(buf, 0, sizeof buf);
	check(pwrite(fd, buf, sizeof buf, 0) == sizeof buf,
	    "foreign: usunięcie APFS");
	buf[0] = 'H'; buf[1] = '+'; buf[3] = 4;
	check(pwrite(fd, buf, 4, 1024) == 4,
	    "foreign: sygnatura HFS+");
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(strcmp(det, "hfsplus") == 0, "foreign: detekcja HFS+");
	memset(buf, 0, sizeof buf);
	check(pwrite(fd, buf, 4, 1024) == 4,
	    "foreign: usunięcie HFS+");
	check(pwrite(fd, "_BHRfS_M", 8, 0x10040) == 8,
	    "foreign: sygnatura Btrfs");
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(strcmp(det, "btrfs") == 0, "foreign: detekcja Btrfs");
	part.size = 0x10040;
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(det[0] == '\0', "foreign: brak odczytu poza partycją");
	part.size = 4ULL * 1024 * 1024;
	check(pwrite(fd, buf, 8, 0x10040) == 8,
	    "foreign: usunięcie Btrfs");
	put32le(buf, 0x19540119U);
	check(pwrite(fd, buf, 4, 65536 + 1372) == 4,
	    "foreign: wspólny magic UFS2/FFS2");
	snprintf(part.type, sizeof part.type, "FreeBSD UFS");
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(det[0] == '\0',
	    "foreign: magic UFS2 nie udaje OpenBSD FFS");
	snprintf(part.type, sizeof part.type, "OpenBSD");
	pm_image_probe_fs(path, &part, det, sizeof det);
	check(strcmp(det, "ffs") == 0,
	    "foreign: OpenBSD FFS zachowany");
	close(fd);
	unlink(path);
}


static uint32_t
test_crc32(const void *data, size_t len)
{
	const unsigned char *p = data;
	uint32_t crc = 0xffffffffU;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= p[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
	}
	return crc ^ 0xffffffffU;
}

static void
put64le(unsigned char *p, uint64_t v)
{
	put32le(p, (uint32_t)v);
	put32le(p + 4, (uint32_t)(v >> 32));
}

static void
security_regression_test(void)
{
	const char *bad_dl = "tests/out/sec_bad_dl.img";
	const char *bad_gpt = "tests/out/sec_bad_gpt.img";
	const char *bad_gpt4k = "tests/out/sec_bad_gpt4k.img";
	const char *bad_mbr = "tests/out/sec_bad_mbr.img";
	const char *init_img = "tests/out/sec_init_gpt.img";
	const char *sym_img = "tests/out/sec_symlink.img";
	const char *fifo_img = "tests/out/sec_fifo";
	const char *ext_out = "tests/out/sec_ext_out.bin";
	unsigned char buf[65536];
	struct disklabel dl;
	PmDiskList list;
	PmDisk d;
	PmPartition dummy;
	char err[256] = "";
	int fd, i;

	/* 1. Corrupted disklabel d_npartitions=65535 (raw + inside MBR OpenBSD) */
	memset(buf, 0, 8192);
	memset(&dl, 0, sizeof dl);
	dl.d_magic = DISKMAGIC;
	dl.d_magic2 = DISKMAGIC;
	dl.d_secsize = 512;
	dl.d_npartitions = 65535;
	memcpy(buf + 512, &dl, 512);
	fd = open(bad_dl, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0 && write(fd, buf, 8192) == 8192, "sec: utworzono raw dl 65535");
	if (fd >= 0)
		close(fd);
	pm_disklist_init(&list);
	check(pm_image_load(bad_dl, &list, err, sizeof err) == 0 &&
	    list.count == 1 && !list.disks[0].write_allowed,
	    "sec: raw disklabel d_npartitions=65535 nie crashuje i blokuje zapis");
	pm_disklist_clear(&list);
	/* Sprawdź także pm_image_verify_label_fd() z d_npartitions=65535 */
	fd = open(bad_dl, O_RDONLY);
	check(fd >= 0, "sec: otwarcie bad_dl dla pm_image_verify_label_fd");
	if (fd >= 0) {
		PmPartition outer;

		memset(&outer, 0, sizeof outer);
		strlcpy(outer.id, "GPT 1", sizeof outer.id);
		outer.start = 0;
		outer.size = 8192;
		outer.sector_size = 512;
		outer.start_known = 1;
		outer.size_known = 1;
		check(pm_image_verify_label_fd(fd, &outer, NULL, 0, err,
		    sizeof err) != 0,
		    "sec: pm_image_verify_label_fd odrzuca d_npartitions=65535 bez crasha");
		close(fd);
	}

	/* Corrupted disklabel inside MBR OpenBSD container + invalid d_secsize */
	memset(buf, 0, 8192);
	buf[510] = 0x55;
	buf[511] = 0xaa;
	buf[446 + 4] = 0xa6;
	put32le(buf + 446 + 8, 2);
	put32le(buf + 446 + 12, 12);
	dl.d_npartitions = 17;
	memcpy(buf + 3 * 512, &dl, 512);
	fd = open(bad_dl, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0 && write(fd, buf, 8192) == 8192, "sec: utworzono MBR dl 17");
	if (fd >= 0)
		close(fd);
	pm_disklist_init(&list);
	check(pm_image_load(bad_dl, &list, err, sizeof err) == 0 &&
	    list.count == 1 && !list.disks[0].write_allowed,
	    "sec: MBR OpenBSD dl d_npartitions=17 odrzucony bez crasha");
	pm_disklist_clear(&list);

	memset(buf, 0, 8192);
	memset(&dl, 0, sizeof dl);
	dl.d_magic = DISKMAGIC;
	dl.d_magic2 = DISKMAGIC;
	dl.d_secsize = 0xffffffffU;
	dl.d_npartitions = 16;
	dl.d_partitions[0].p_offset = 0xffffffffU;
	dl.d_partitions[0].p_offseth = 0xffffU;
	dl.d_partitions[0].p_size = 0xffffffffU;
	dl.d_partitions[0].p_sizeh = 0xffffU;
	dl.d_partitions[0].p_fstype = FS_BSDFFS;
	memcpy(buf + 512, &dl, 512);
	fd = open(bad_dl, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0 && write(fd, buf, 8192) == 8192, "sec: utworzono dl overflow");
	if (fd >= 0)
		close(fd);
	pm_disklist_init(&list);
	check(pm_image_load(bad_dl, &list, err, sizeof err) == 0 &&
	    list.count == 1 && list.disks[0].sector_size == 512 &&
	    !list.disks[0].write_allowed,
	    "sec: disklabel z d_secsize=UINT32_MAX i przepełnieniem LBA bezpieczny");
	pm_disklist_clear(&list);

	/* 2. Corrupted GPT: valid-CRC bentries_lba underflow & UINT64_MAX LBA */
	memset(buf, 0, sizeof buf);
	memcpy(buf + 512, "EFI PART", 8);
	put32le(buf + 512 + 8, 0x00010000U);
	put32le(buf + 512 + 12, 92);
	put64le(buf + 512 + 24, 1);
	put64le(buf + 512 + 32, 20); /* alternate_lba < 32 sectors */
	put64le(buf + 512 + 40, 2);
	put64le(buf + 512 + 48, 19);
	put64le(buf + 512 + 72, 2);
	put32le(buf + 512 + 80, 128);
	put32le(buf + 512 + 84, 128);
	buf[1024] = 0x01;
	put64le(buf + 1024 + 32, 0);
	put64le(buf + 1024 + 40, UINT64_MAX);
	put32le(buf + 512 + 88, test_crc32(buf + 1024, 128 * 128));
	put32le(buf + 512 + 16, test_crc32(buf + 512, 92));
	fd = open(bad_gpt, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0 && write(fd, buf, sizeof buf) == (ssize_t)sizeof buf,
	    "sec: utworzono GPT z underflow bentries_lba");
	if (fd >= 0)
		close(fd);
	pm_disklist_init(&list);
	check(pm_image_load(bad_gpt, &list, err, sizeof err) == 0 &&
	    list.count == 1 && !list.disks[0].gpt_valid &&
	    !list.disks[0].write_allowed &&
	    list.disks[0].part_count == 1 && !list.disks[0].parts[0].size_known,
	    "sec: GPT underflow bentries_lba i UINT64_MAX odrzucone bez wraparound");
	pm_disklist_clear(&list);

	/* 3. list->count cleanup on load_gpt + load_mbr failure (corrupt 4K GPT) */
	memset(buf, 0, 16384);
	memcpy(buf + 4096, "EFI PART", 8);
	put32le(buf + 4096 + 8, 0x00010000U);
	put32le(buf + 4096 + 12, 92);
	put32le(buf + 4096 + 80, 0); /* invalid entry_count -> load_gpt -1, load_mbr -1 (ss=4096) */
	put32le(buf + 4096 + 84, 128);
	fd = open(bad_gpt4k, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0 && write(fd, buf, 16384) == 16384,
	    "sec: utworzono uszkodzony GPT 4K");
	if (fd >= 0)
		close(fd);
	pm_disklist_init(&list);
	check(pm_image_load(bad_gpt4k, &list, err, sizeof err) != 0 &&
	    list.count == 0,
	    "sec: błąd load_gpt/load_mbr nie zostawia wpisu w pustym list->count");
	check(pm_image_load(bad_gpt, &list, err, sizeof err) == 0 &&
	    list.count == 1,
	    "sec: załadowano poprawny wpis przed testem list->count");
	check(pm_image_load(bad_gpt4k, &list, err, sizeof err) != 0 &&
	    list.count == 1,
	    "sec: błąd load_gpt/load_mbr zachowuje niezmienione list->count=1");
	pm_disklist_clear(&list);

	/* 4. Corrupted MBR Extended overflow + EBR loop */
	memset(buf, 0, 16384);
	buf[510] = 0x55;
	buf[511] = 0xaa;
	buf[446 + 4] = 0x05;
	put32le(buf + 446 + 8, 0xffffffffU);
	put32le(buf + 446 + 12, 0xffffffffU);
	fd = open(bad_mbr, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0 && write(fd, buf, 16384) == 16384, "sec: utworzono MBR overflow");
	if (fd >= 0)
		close(fd);
	pm_disklist_init(&list);
	check(pm_image_load(bad_mbr, &list, err, sizeof err) == 0 &&
	    list.count == 1 && !list.disks[0].write_allowed,
	    "sec: MBR Extended UINT32_MAX overflow zablokowany");
	pm_disklist_clear(&list);

	/* 5. pm_image_init() over-read regression (min GPT size + clean zeroing) */
	check(make_image(init_img, 68ULL * 512) == 0,
	    "sec: utworzono minimalny obraz 68 sektorów dla GPT");
	memset(&d, 0, sizeof d);
	check(pm_image_init(init_img, PM_SCHEME_GPT, &d, err, sizeof err) == 0 &&
	    d.scheme == PM_SCHEME_GPT && d.gpt_valid,
	    "sec: pm_image_init GPT na minimalnym rozmiarze (brak over-read ze stosu)");
	fd = open(init_img, O_RDONLY);
	check(fd >= 0, "sec: otwarcie zainicjalizowanego GPT");
	if (fd >= 0) {
		unsigned char ent[32 * 512];
		int nz = 0;

		check(pread(fd, ent, sizeof ent, 2 * 512) == (ssize_t)sizeof ent,
		    "sec: odczyt tablicy wpisów po pm_image_init");
		for (i = 0; i < (int)sizeof ent; i++)
			if (ent[i] != 0)
				nz = 1;
		check(nz == 0, "sec: puste sektory głównych wpisów GPT wyzerowane czysto");
		nz = 0;
		check(pread(fd, ent, sizeof ent, (68 - 33) * 512) == (ssize_t)sizeof ent,
		    "sec: odczyt zapasowej tablicy wpisów po pm_image_init");
		for (i = 0; i < (int)sizeof ent; i++)
			if (ent[i] != 0)
				nz = 1;
		check(nz == 0, "sec: puste sektory zapasowych wpisów GPT wyzerowane czysto");
		close(fd);
	}

	/* 6. write_gpt() old_entries leak regression (O_RDONLY fd error path) */
	fd = open(init_img, O_RDONLY);
	check(fd >= 0, "sec: otwarcie O_RDONLY dla testu ścieżki błędu write_gpt");
	if (fd >= 0) {
		int all_fail = 1;

		for (i = 0; i < 32; i++) {
			if (pm_image_write_fd(fd, &d, 68ULL * 512, err,
			    sizeof err) == 0)
				all_fail = 0;
		}
		check(all_fail == 1,
		    "sec: write_gpt ścieżka błędu O_RDONLY czysta (bez wycieku old_entries)");
		close(fd);
	}

	/* 7. TOCTOU / non-regular target checks (symlink, FIFO, /dev/null, dir) */
	unlink(sym_img);
	unlink(fifo_img);
	check(symlink("sec_init_gpt.img", sym_img) == 0, "sec: utworzono symlink");
	check(mkfifo(fifo_img, 0600) == 0, "sec: utworzono FIFO");
	memset(&dummy, 0, sizeof dummy);
	dummy.start = 0;
	dummy.size = 512;
	dummy.start_known = 1;
	dummy.size_known = 1;

	check(pm_image_write(sym_img, &d, err, sizeof err) != 0,
	    "sec: pm_image_write odrzuca symlink (O_NOFOLLOW)");
	check(pm_image_write(fifo_img, &d, err, sizeof err) != 0,
	    "sec: pm_image_write odrzuca FIFO bez blokowania");
	check(pm_image_write("/dev/null", &d, err, sizeof err) != 0,
	    "sec: pm_image_write odrzuca /dev/null");
	check(pm_image_write("tests/out", &d, err, sizeof err) != 0,
	    "sec: pm_image_write odrzuca katalog");

	check(pm_image_init(sym_img, PM_SCHEME_MBR, &d, err, sizeof err) != 0,
	    "sec: pm_image_init odrzuca symlink");
	check(pm_image_init(fifo_img, PM_SCHEME_MBR, &d, err, sizeof err) != 0,
	    "sec: pm_image_init odrzuca FIFO bez blokowania");
	check(pm_image_init("/dev/null", PM_SCHEME_MBR, &d, err, sizeof err) != 0,
	    "sec: pm_image_init odrzuca /dev/null");

	check(pm_image_extract_partition(sym_img, &dummy, ext_out,
	    err, sizeof err) != 0,
	    "sec: pm_image_extract_partition odrzuca symlink");
	check(pm_image_extract_partition(fifo_img, &dummy, ext_out,
	    err, sizeof err) != 0,
	    "sec: pm_image_extract_partition odrzuca FIFO bez blokowania");
	check(pm_image_extract_partition("/dev/null", &dummy, ext_out,
	    err, sizeof err) != 0,
	    "sec: pm_image_extract_partition odrzuca /dev/null");

	pm_disk_free(&d);
	unlink(bad_dl);
	unlink(bad_gpt);
	unlink(bad_gpt4k);
	unlink(bad_mbr);
	unlink(init_img);
	unlink(sym_img);
	unlink(fifo_img);
	unlink(ext_out);
}


static void
ntfs_gap_regression_test(void)
{
	const char *p2t = "tests/out/sec_ntfs_2t.img";
	const char *pdirty = "tests/out/sec_ntfs_dirty.img";
	uint32_t secs[2] = { 512, 4096 };
	PmDisk d;
	PmPartition *p, part;
	struct stat st;
	unsigned char blk[4096], chk[4096];
	char err[256] = "", det[32] = "";
	size_t si, i;
	int fd;

	if (!pm_fs_available("NTFS", 1))
		return;

	/* 1. Dirty-partition overwrite test (512 B & 4096 B): head, tail, 64 MiB mirror */
	for (si = 0; si < 2; si++) {
		uint32_t ss = secs[si];
		uint64_t pstart = 1ULL << 20;
		uint64_t psize = 256ULL << 20;
		int stale = 0;

		check(make_image(pdirty, pstart + psize + (1ULL << 20)) == 0,
		    "ntfs_gap: utworzono obraz dirty 256 MiB");
		fd = open(pdirty, O_RDWR);
		check(fd >= 0, "ntfs_gap: otwarcie obrazu dirty");
		if (fd >= 0) {
			unsigned char extm[2] = { 0x53, 0xef };

			memset(blk, 0xa5, sizeof blk);
			(void)pwrite(fd, blk, sizeof blk,
			    (off_t)(pstart + 1024));
			(void)pwrite(fd, extm, sizeof extm,
			    (off_t)(pstart + 1024 + 56));
			(void)pwrite(fd, "_BHRfS_M", 8,
			    (off_t)(pstart + 0x10040));
			(void)pwrite(fd, blk, sizeof blk,
			    (off_t)(pstart + (64ULL << 20)));
			(void)pwrite(fd, "_BHRfS_M", 8,
			    (off_t)(pstart + (64ULL << 20) + 0x40));
			(void)pwrite(fd, blk, sizeof blk,
			    (off_t)(pstart + psize - 8192));
			close(fd);
		}
		memset(&part, 0, sizeof part);
		strlcpy(part.id, "GPT 1", sizeof part.id);
		strlcpy(part.type, "NTFS", sizeof part.type);
		part.sector_size = ss;
		part.start = pstart;
		part.size = psize;
		part.start_known = 1;
		part.size_known = 1;
		check(pm_image_format_partition(pdirty, &part, "NTFS", err,
		    sizeof err) == 0,
		    "ntfs_gap: formatowanie NTFS na dirty 256 MiB");
		check(pm_image_verify_format(pdirty, &part, "NTFS", det,
		    sizeof det) == 0 && strcmp(det, "NTFS") == 0,
		    "ntfs_gap: weryfikacja NTFS po nadpisaniu");
		fd = open(pdirty, O_RDONLY);
		if (fd >= 0) {
			if (pread(fd, chk, sizeof chk,
			    (off_t)(pstart + (64ULL << 20))) !=
			    (ssize_t)sizeof chk)
				stale = 1;
			for (i = 0; i < sizeof chk; i++)
				if (chk[i] != 0)
					stale = 1;
			if (pread(fd, chk, 8, (off_t)(pstart + 0x10040)) != 8 ||
			    memcmp(chk, "_BHRfS_M", 8) == 0)
				stale = 1;
			if (pread(fd, chk, sizeof chk,
			    (off_t)(pstart + psize - 8192)) !=
			    (ssize_t)sizeof chk)
				stale = 1;
			for (i = 0; i < sizeof chk; i++)
				if (chk[i] == 0xa5)
					stale = 1;
			close(fd);
		} else {
			stale = 1;
		}
		check(stale == 0,
		    "ntfs_gap: usunięte stare sygnatury (head/tail/64 MiB Btrfs)");
		unlink(pdirty);
	}

	/* 2. 100 GiB NTFS @ 1.8 TiB inside 2 TiB sparse GPT image */
	check(make_image(p2t, 2ULL << 40) == 0,
	    "ntfs_gap: utworzono obraz 2 TiB sparse");
	memset(&d, 0, sizeof d);
	d.scheme = PM_SCHEME_GPT;
	d.sector_size = 512;
	d.total_sectors = (2ULL << 40) / 512;
	d.size = 2ULL << 40;
	d.size_known = 1;
	d.first_usable_lba = 34;
	d.last_usable_lba = d.total_sectors - 34;
	d.gpt_entry_count = 128;
	d.gpt_entry_size = 128;
	strlcpy(d.gpt_disk_guid, "99999999-8888-4777-8666-555555555555",
	    sizeof d.gpt_disk_guid);
	p = pm_disk_add_part(&d, PM_KIND_GPT);
	check(p != NULL, "ntfs_gap: dodano partycję 100 GiB NTFS");
	if (p != NULL) {
		strlcpy(p->id, "GPT 1", sizeof p->id);
		strlcpy(p->type, "NTFS", sizeof p->type);
		strlcpy(p->fs, "NTFS", sizeof p->fs);
		strlcpy(p->unique_guid,
		    "22222222-2222-4222-8222-222222222222",
		    sizeof p->unique_guid);
		p->index = 1;
		p->sector_size = 512;
		p->start = 1800ULL << 30;
		p->size = 100ULL << 30;
		p->start_known = 1;
		p->size_known = 1;
		check(pm_image_write(p2t, &d, err, sizeof err) == 0,
		    "ntfs_gap: zapis GPT 2 TiB");
		check(pm_image_format_partition(p2t, &d.parts[0], "NTFS", err,
		    sizeof err) == 0,
		    "ntfs_gap: formatowanie 100 GiB NTFS @ 1.8 TiB");
		check(pm_image_verify_format(p2t, &d.parts[0], "NTFS", det,
		    sizeof det) == 0 && strcmp(det, "NTFS") == 0,
		    "ntfs_gap: weryfikacja 100 GiB NTFS @ 1.8 TiB");
		check(stat(p2t, &st) == 0 && (st.st_blocks / 2048) < 128,
		    "ntfs_gap: zachowanie sparse 2 TiB (< 128 MiB na dysku)");
	}
	pm_disk_free(&d);
	unlink(p2t);
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	mkdir("tests/out", 0755);
	gpt_test();
	gpt_integrity_test();
	ext_probe_test();
	mbr_test();
	none_test();
	regression_safety_test();
	raw_label_sector_test();
	raw_label_4k_test();
	quick_udf_test();
	format_variants_test();
	foreign_partition_test();
	foreign_signature_test();
	security_regression_test();
	ntfs_gap_regression_test();
	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_IMAGE FAIL\n");
		return 1;
	}
	printf("TEST_IMAGE PASS\n");
	return 0;
}
