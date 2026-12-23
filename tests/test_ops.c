/*
 * test_ops.c - testy jednostkowe geometrii i planowania (0.2).
 * Nie dotyka żadnych plików ani urządzeń.
 */
#include "pm_model.h"
#include "pm_ops.h"
#include "pm_types.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond) {
		printf("OPS OK   %s\n", msg);
	} else {
		printf("OPS FAIL %s\n", msg);
		failures++;
	}
}

static void
make_disk(PmDisk *d)
{
	PmPartition *p;

	memset(d, 0, sizeof *d);
	snprintf(d->name, sizeof d->name, "img0");
	d->scheme = PM_SCHEME_GPT;
	d->sector_size = 512;
	d->total_sectors = 200000;
	d->size = d->total_sectors * 512;
	d->size_known = 1;
	d->first_usable_lba = 34;
	d->last_usable_lba = 199966;
	d->gpt_entry_count = 128;
	d->gpt_entry_size = 128;
	d->image_backed = 1;
	d->write_allowed = 1;

	p = pm_disk_add_part(d, PM_KIND_GPT);
	snprintf(p->id, sizeof p->id, "GPT 1");
	snprintf(p->type, sizeof p->type, "OpenBSD");
	p->index = 1;
	p->sector_size = 512;
	p->start = 2048ULL * 512;
	p->size = 20480ULL * 512;
	p->start_known = 1;
	p->size_known = 1;

	p = pm_disk_add_part(d, PM_KIND_GPT);
	snprintf(p->id, sizeof p->id, "GPT 2");
	snprintf(p->type, sizeof p->type, "EFI Sys");
	p->index = 2;
	p->sector_size = 512;
	p->start = 40960ULL * 512;
	p->size = 20480ULL * 512;
	p->start_known = 1;
	p->size_known = 1;
}

static void
test_move_unaligned(void)
{
	PmDisk d;
	PmMoveOption options[8];
	int n, i, found = 0;

	make_disk(&d);
	/* A legacy partition ends 63 sectors before a MiB boundary. */
	d.parts[1].start = 61440ULL * 512;
	d.parts[1].size = (61440ULL - 63) * 512;
	d.last_usable_lba = 150000;
	n = pm_move_options(&d, &d.parts[1], options, 8);
	for (i = 0; i < n; i++)
		if (options[i].start_lba > 61440 && options[i].overlap)
			found = 1;
	check(found, "MOVE offers overlapping right shift for unaligned partition end");
	pm_disk_free(&d);
}

int
main(void)
{
	PmDisk disk, clone;
	PmFreeRegion fr[8], largest;
	PmBackendCaps caps;
	PmPlan plan;
	PmOperation op;
	char err[512], text[128];
	int n;

	setvbuf(stdout, NULL, _IONBF, 0);
	check(pm_align_up(2049, 2048) == 4096, "align_up do 1 MiB");
	check(pm_align_down(4095, 2048) == 2048, "align_down do 1 MiB");
	check(pm_align_up(4096, 2048) == 4096, "align_up bez zmiany");
	check(pm_align_up(UINT64_MAX - 1, 2048) == UINT64_MAX,
	    "align_up wykrywa przepełnienie");

	pm_human_iec(1048576, text, sizeof text);
	check(strstr(text, "MiB") != NULL, "pm_human_iec używa MiB");
	pm_size_details(16ULL * 1024 * 1024, 512, text, sizeof text);
	check(strstr(text, "MiB") != NULL && strstr(text, "B") != NULL &&
	    strstr(text, "sektor") != NULL, "pm_size_details zawiera jednostki");

	test_move_unaligned();
	make_disk(&disk);
	check(pm_partition_start_lba(&disk.parts[0]) == 2048,
	    "start LBA partycji");
	check(pm_partition_size_lba(&disk.parts[0]) == 20480,
	    "rozmiar LBA partycji");
	check(pm_disk_alignment_lba(&disk) == 2048,
	    "wyrównanie 1 MiB dla sektora 512");

	n = pm_disk_free_regions(&disk, fr, 8, err, sizeof err);
	check(n == 2, "dwa wolne obszary");
	if (n == 2) {
		check(fr[0].start_lba == 22528 && fr[0].size_lba == 18432,
		    "pierwsza przerwa między partycjami");
		check(fr[1].start_lba == 61440 && fr[1].size_lba == 137216,
		    "druga przerwa do końca obszaru użytecznego");
	}
	check(pm_plan_largest_free(&disk, NULL, &largest, err,
	    sizeof err) == 0 && largest.start_lba == 61440,
	    "największy wolny obszar");

	check(pm_disk_clone(&clone, &disk) == 0, "głęboka kopia modelu");
	check(clone.part_count == 2 && clone.parts != disk.parts &&
	    clone.parts[0].start == disk.parts[0].start,
	    "kopia ma niezależną pamięć");
	pm_disk_free(&clone);

	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	caps.device_writable = 0;

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	op.start_lba = 61440;
	op.size_lba = 4096;
	snprintf(op.name, sizeof op.name, "test");
	check(pm_plan_add(&plan, &op, err, sizeof err) == 0,
	    "dodanie operacji do planu");
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "plan CREATE w wolnym obszarze jest poprawny");
	pm_op_describe(&op, text, sizeof text);
	check(strstr(text, "LBA 61440") != NULL, "opis operacji zawiera LBA");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	op.start_lba = 20480;	/* nakłada się na GPT 1 */
	op.size_lba = 2048;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "nakłada") != NULL, "wykryto nakładanie partycji");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	op.start_lba = 61441;	/* niewyrównane */
	op.size_lba = 2048;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "wyrównana") != NULL, "wykryto brak wyrównania");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	op.start_lba = 198656;
	op.size_lba = 2048;	/* koniec 201728 > dysk */
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "wykracza") != NULL, "wykryto wyjście poza dysk");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	pm_plan_add(&plan, &op, err, sizeof err);
	snprintf(disk.parts[0].mount, sizeof disk.parts[0].mount, "/mnt");
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "zamontowane") != NULL,
	    "odrzucono operację na dysku z mountem");
	disk.parts[0].mount[0] = '\0';
	pm_plan_clear(&plan);

	/* same metadane mountów (nowa ścieżka) też blokują plan */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 2");
	pm_plan_add(&plan, &op, err, sizeof err);
	snprintf(disk.mounts, sizeof disk.mounts, "a:/");
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "zamontowane") != NULL,
	    "metadane mountów blokują operacje");
	disk.mounts[0] = '\0';
	pm_plan_clear(&plan);

	/*
	 * Zamontowana GPT 2 nie blokuje usunięcia niezamontowanej GPT 1,
	 * ale nadal blokuje operację na samej GPT 2.
	 */
	disk.parts[1].dev_letter = 'i';
	snprintf(disk.mounts, sizeof disk.mounts, "i:/mnt");
	pm_plan_init(&plan);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "mount innej partycji nie blokuje niezamontowanego celu");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 2");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "zamontowane") != NULL,
	    "mount blokuje operację na tej samej partycji");
	pm_plan_clear(&plan);
	disk.mounts[0] = '\0';
	disk.parts[1].dev_letter = '\0';

	/* INIT na dysku z istniejącą tablicą zastępuje model. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_INIT_TABLE;
	op.level = PM_KIND_MBR;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "INIT nowej tablicy na dysku z partycjami jest dozwolony");
	check(pm_disk_clone(&clone, &disk) == 0 &&
	    pm_op_apply_model(&clone, &op, err, sizeof err) == 0 &&
	    clone.part_count == 0 && clone.scheme == PM_SCHEME_MBR,
	    "INIT usuwa dotychczasowe partycje z modelu");
	pm_disk_free(&clone);
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "GPT 2");
	snprintf(op.fs, sizeof op.fs, "unknownFS");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "nieznany") != NULL,
	    "odrzucono nieznany system plików");
	pm_plan_clear(&plan);

	if (pm_fs_available("ext4", 1)) {
		pm_plan_init(&plan);
		op.kind = PM_OP_FORMAT;
		snprintf(op.target_id, sizeof op.target_id, "GPT 2");
		snprintf(op.fs, sizeof op.fs, "ext4");
		pm_plan_add(&plan, &op, err, sizeof err);
		check(pm_plan_validate(&disk, &plan, &caps, err,
		    sizeof err) == 0,
		    "ext4 dostępny dla obrazu: plan dozwolony");
		pm_plan_clear(&plan);
	}

	pm_plan_init(&plan);
	op.kind = PM_OP_GROWFS;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "growfs odrzucony dla obrazu");
	pm_plan_clear(&plan);

	pm_plan_init(&plan);
	op.kind = PM_OP_CREATE;
	op.start_lba = 61440;
	op.size_lba = 4096;
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_execute_device("/dev/null", &disk, &plan, &clone, err,
	    sizeof err) != 0 && strstr(err, "pm-device-backend") != NULL,
	    "zapis na urządzenie wymaga zewnętrznego backendu");
	pm_plan_clear(&plan);


	/* Regresja: podwójny DELETE i CREATE LABEL w nie-OpenBSD */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	pm_plan_add(&plan, &op, err, sizeof err);
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "odrzucono podwójny DELETE tej samej partycji");
	pm_plan_clear(&plan);

	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_LABEL;
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 2");
	op.start_lba = 40960;
	op.size_lba = 2048;
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0,
	    "odrzucono CREATE LABEL wewnątrz partycji niebędącej OpenBSD");
	pm_plan_clear(&plan);

	/*
	 * Zależne planowanie na urządzeniu: FORMAT partycji disklabel
	 * utworzonej wcześniej w tej samej kolejce. Litera jest znana
	 * z modelu, a backend odświeży etykietę jądra przed newfs.
	 */
	caps.image_backend = 0;
	caps.device_backend = 1;
	caps.device_writable = 1;
	caps.newfs_available = 1;
	caps.newfs_msdos_available = 1;
	caps.growfs_available = 1;

	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_LABEL;
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	op.start_lba = 4096;
	op.size_lba = 16384;
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "urządzenie: CREATE LABEL + FORMAT w jednym planie dozwolone");
	pm_plan_clear(&plan);

	/* Pełna przebudowa: DELETE starego kontenera -> CREATE nowego
	 * -> wpis disklabel -> FORMAT w jednej kolejce. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "GPT 1");
	pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	snprintf(op.name, sizeof op.name, "chain");
	op.start_lba = 61440;
	op.size_lba = 40960;
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_LABEL;
	snprintf(op.parent_id, sizeof op.parent_id, "GPT 1");
	op.start_lba = pm_align_up(61440 + 1, pm_disk_alignment_lba(&disk));
	op.size_lba = pm_align_down(102400 - op.start_lba,
	    pm_disk_alignment_lba(&disk));
	snprintf(op.type, sizeof op.type, "disklabel");
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "a");
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "urządzenie: DELETE->CREATE kontenera->disklabel->FORMAT");
	pm_plan_clear(&plan);

	/* Drugi kontener OpenBSD bez usunięcia istniejącego: odmowa. */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	op.start_lba = 61440;
	op.size_lba = 8192;
	snprintf(op.fs, sizeof op.fs, "ffs");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0 &&
	    strstr(err, "kontener") != NULL,
	    "urządzenie: odmowa drugiego kontenera OpenBSD");
	pm_plan_clear(&plan);

	/*
	 * Nowa partycja poza kontenerem OpenBSD przy istniejącym disklablu:
	 * backend dopisuje wpis aliasu i-p (tak jak instalator na dyskach
	 * dual-boot), więc FORMAT musi być dozwolony w tej samej kolejce.
	 * Bez tego nie da się utworzyć FFS + FAT32 na jednym nośniku.
	 */
	pm_plan_init(&plan);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_GPT;
	snprintf(op.type, sizeof op.type, "FAT32");
	snprintf(op.name, sizeof op.name, "outside");
	op.start_lba = 61440;
	op.size_lba = 8192;
	snprintf(op.fs, sizeof op.fs, "FAT");
	pm_plan_add(&plan, &op, err, sizeof err);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "GPT 3");
	snprintf(op.fs, sizeof op.fs, "FAT");
	pm_plan_add(&plan, &op, err, sizeof err);
	check(pm_plan_validate(&disk, &plan, &caps, err, sizeof err) == 0,
	    "urządzenie: FORMAT nowej partycji poza kontenerem przez "
	    "alias i-p dozwolony");
	pm_plan_clear(&plan);


/* REGRESJA CLANG: NULL can_shrink/can_grow */
{
uint64_t minimum = 0, maximum = 0;
int shrink = 0, grow = 0;
char why[256];

/*
 * Brakujące wskaźniki wynikowe mają być odrzucone
 * niezależnie od tego, czy model zawiera partycje.
 */
check(disk.part_count > 0 &&
    pm_partition_resize_limits(
    &disk, &disk.parts[0],
    &minimum, &maximum, &shrink, &grow,
    why, sizeof why) == 0,
    "regresja NULL: poprawna partycja");

check(pm_partition_resize_limits(
    &disk, &disk.parts[0], &minimum, &maximum,
    NULL, &grow, why, sizeof why) == -1,
    "regresja NULL: can_shrink odrzucony");

check(pm_partition_resize_limits(
    &disk, &disk.parts[0], &minimum, &maximum,
    &shrink, NULL, why, sizeof why) == -1,
    "regresja NULL: can_grow odrzucony");
}

	pm_disk_free(&disk);
	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_OPS FAIL\n");
		return 1;
	}
	printf("TEST_OPS PASS\n");
	return 0;
}
