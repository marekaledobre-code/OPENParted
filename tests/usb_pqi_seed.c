/*
 * usb_pqi_seed.c - odtwarza w obrazie AKTUALNY stan pendrive'a PQI.
 *
 * Stan odczytany 2026-11-15 przez pm-priv-helper (tylko odczyt):
 *   MBR 0: A6 OpenBSD, LBA 2048, 524288 sektorów (256 MiB), nieaktywna
 *   disklabel: boundstart 2048, boundend 526336, tylko partycja c
 *              (brak partycji a-p), total sectors 3948544
 *   reszta nośnika: nieprzydzielona (1.63 GB)
 *
 * Obraz powstaje przez ten sam pm_image_write(), którego używa backend,
 * więc układ binarny MBR + etykiety odpowiada temu, co pokazuje jądro.
 * Bajty 0..445 (boot code) są zachowywane z pliku wejściowego.
 *
 * Użycie: usb_pqi_seed <obraz>
 */
#include "pm_image.h"
#include "pm_model.h"

#include <stdio.h>
#include <string.h>

#define TOTAL_SECTORS	3948544ULL
#define CONT_START	2048ULL
#define CONT_SIZE	524288ULL	/* 256 MiB - stan zastany */
#define CONT_END	(CONT_START + CONT_SIZE)

int
main(int argc, char **argv)
{
	char err[512] = "";
	PmDisk disk;
	PmPartition *p;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <obraz>\n", argv[0]);
		return 2;
	}
	memset(&disk, 0, sizeof disk);
	snprintf(disk.name, sizeof disk.name, "sd1");
	disk.scheme = PM_SCHEME_MBR;
	disk.sector_size = 512;
	disk.total_sectors = TOTAL_SECTORS;
	disk.size = TOTAL_SECTORS * 512;
	disk.size_known = 1;
	disk.first_usable_lba = 2048;
	disk.last_usable_lba = TOTAL_SECTORS - 1;

	p = pm_disk_add_part(&disk, PM_KIND_MBR);
	if (p == NULL)
		return 1;
	snprintf(p->id, sizeof p->id, "MBR 0");
	snprintf(p->type, sizeof p->type, "OpenBSD");
	p->mbr_type = 0xA6;
	p->index = 0;
	p->sector_size = 512;
	p->start = CONT_START * 512;
	p->size = CONT_SIZE * 512;
	p->start_known = 1;
	p->size_known = 1;
	p->bootable = 0;
	p->has_label = 1;	/* etykieta istnieje, ale bez partycji a-p */

	if (pm_disk_validate(&disk, err, sizeof err) != 0) {
		fprintf(stderr, "model: %s\n", err);
		pm_disk_free(&disk);
		return 1;
	}
	if (pm_image_write(argv[1], &disk, err, sizeof err) != 0) {
		fprintf(stderr, "zapis obrazu: %s\n", err);
		pm_disk_free(&disk);
		return 1;
	}
	printf("seed: MBR 0 A6 %llu+%llu, disklabel boundstart=%llu "
	    "boundend=%llu bez partycji a-p\n",
	    (unsigned long long)CONT_START, (unsigned long long)CONT_SIZE,
	    (unsigned long long)CONT_START, (unsigned long long)CONT_END);
	pm_disk_free(&disk);
	return 0;
}
