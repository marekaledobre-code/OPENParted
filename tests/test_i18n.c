#include "pm_i18n.h"
#include "pm_ops.h"

#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
	char dir[] = "/tmp/openparted-i18n-XXXXXX";
	char path[256], parent[256];
	char *message;
	char description[256];
	PmOperation operation = { 0 };
	PmDisk disk = { 0 };
	PmFreeRegion free_region = { 0 };
	char actions[512], size_text[64];

	if (mkdtemp(dir) == NULL || setenv("XDG_CONFIG_HOME", dir, 1) != 0 ||
	    unsetenv("PM_LANG") != 0)
		return 1;
	pm_i18n_init();
	if (pm_language() != PM_LANG_EN ||
	    strcmp(pm_tr("Anuluj"), "Cancel") != 0 ||
	    strcmp(pm_tr("ufs2"), "ufs2") != 0)
		return 2;
	message = pm_tr_message("Usuń partycję sd0a");
	if (strcmp(message, "Delete the sd0a partition") != 0) {
		fprintf(stderr, "translated message: %s\n", message);
		return 3;
	}
	g_free(message);
	message = pm_tr_message("Narzędzie zakończyło się błędem: EIO");
	{
		char *m1 = pm_tr_message("Narzędzie zakończyło się kodem 36: ENOSPC");
		char *m2 = pm_tr_message("Narzędzie przerwane sygnałem 9: killed");
		char *m3 = pm_tr_message("/sbin/newfs: kod wyjścia 1: disk full");
		char *m4 = pm_tr_message("/sbin/newfs: przerwane sygnałem 15: term");
		int ok = strcmp(m1, "The tool exited with code 36: ENOSPC") == 0 &&
		    strcmp(m2, "The tool was killed by signal 9: killed") == 0 &&
		    strcmp(m3, "/sbin/newfs: exit code 1: disk full") == 0 &&
		    strcmp(m4, "/sbin/newfs: killed by signal 15: term") == 0;
		g_free(m1); g_free(m2); g_free(m3); g_free(m4);
		if (!ok) { g_free(message); return 17; }
	}
	if (strcmp(message, "The tool ended with an error: EIO") != 0)
		return 10;
	{
		char *s1 = pm_tr_message("SHRINK ffsv1: brak miejsca na dane po zmniejszeniu (zajęte 100 B, pojemność celu 50 B)");
		char *s2 = pm_tr_message("FFSv1: uszkodzony nagłówek grupy cylindrów 2");
		const char *s3 = pm_tr("Relokacja danych i zmniejszanie systemu plików");
		int ok = strcmp(s1, "SHRINK ffsv1: insufficient space for data after shrink (used 100 B, target capacity 50 B)") == 0 &&
		    strcmp(s2, "FFSv1: corrupted cylinder group 2 header") == 0 &&
		    strcmp(s3, "Data relocation and shrinking filesystem") == 0;
		g_free(s1); g_free(s2);
		if (!ok) { g_free(message); return 18; }
	}
	g_free(message);
	message = pm_tr_message("Partycja sd0a jest zamontowana (/). Odmontuj ją przed growfs.");
	if (strcmp(message, "The sd0a partition is mounted (/). Unmount it before growfs.") != 0)
		return 11;
	g_free(message);
	message = pm_tr_message("Odczyt pełnej tablicy przez pm-priv-helper; zapis wymaga doas i osobnego backendu. Odczyt kompletny — operacje zapisu możliwe po autoryzacji doas.");
	if (strcmp(message, "Full partition table read by pm-priv-helper; writing requires doas and a separate backend. Read complete — write operations are available after doas authorization.") != 0 ||
	    strcmp(pm_tr("Kopiowanie danych"), "Copying data") != 0)
		return 16;
	g_free(message);
	message = pm_tr_message("Przenieś sd0a (1.0 MiB) na początek wolnego obszaru: LBA 2048–4095 [kopiowanie w miejscu]");
	if (strcmp(message, "Move sd0a (1.0 MiB) to the start of the free space: LBA 2048–4095 [in-place copy]") != 0) {
		fprintf(stderr, "move option: %s\n", message);
		return 12;
	}
	g_free(message);
	snprintf(size_text, sizeof size_text, "1.0 MiB (1048576 B, 2048 sektorów)");
	pm_tr_buffer(size_text, sizeof size_text);
	if (strcmp(size_text, "1.0 MiB (1048576 B, 2048 sectors)") != 0)
		return 13;
	disk.scheme = PM_SCHEME_GPT;
	disk.sector_size = 512;
	free_region.start_lba = 2048;
	free_region.size_lba = 2048;
	free_region.size_bytes = 1048576;
	if (pm_free_region_actions_translated(&disk, &free_region, "", actions,
	    sizeof actions, pm_tr) != 0 ||
	    strstr(actions, "Free space 1.0 MiB. Possible operations:") == NULL ||
	    strstr(actions, "create a GPT partition") == NULL)
		return 14;
	if (strcmp(pm_tr("<prywatna kopia FS w /tmp>"),
	    "<private FS copy in /tmp>") != 0 ||
	    strcmp(pm_tr("\nWalidacja: %s\n"), "\nValidation: %s\n") != 0 ||
	    strcmp(pm_tr("Koniec"), "End") != 0 ||
	    strcmp(pm_tr("Zapis tablicy/disklabel"),
	    "Write partition table/disklabel") != 0)
		return 15;
	operation.kind = PM_OP_DELETE;
	snprintf(operation.target_id, sizeof operation.target_id, "sd0a");
	pm_op_describe_translated(&operation, description, sizeof description, pm_tr);
	if (strcmp(description, "Delete the sd0a partition") != 0 ||
	    strcmp(pm_tr("Nowa partycja"), "New partition") != 0 ||
	    strcmp(pm_tr("Kolejka operacji"), "Operation queue") != 0 ||
	    strcmp(pm_tr("Wykonywanie planu"), "Executing plan") != 0 ||
	    strstr(pm_tr("Wersja 0.6.0-dev · urządzenie · doas"), "0.6.0-dev") == NULL ||
	    strcmp(pm_tr("Menedżer partycji OpenBSD 0.6.0-dev"),
	        "OpenBSD Partition Manager 0.6.0-dev") != 0 ||
	    strcmp(pm_tr("Powiększanie w lewo"), "Grow left") != 0 ||
	    strstr(pm_tr("%s\nAktualny rozmiar: %s\nMinimum geometryczne: %s\n"
	        "Maksymalny dostępny rozmiar: %s\n%s\n"
	        "Początek: LBA %llu → min. LBA %llu (przesuwany w lewo; koniec LBA %llu stały)\n"
	        "Wolne przed partycją: %s"), "moved left; end LBA %llu fixed") == NULL)
		return 8;
	{
		char left_msg[256];
		snprintf(left_msg, sizeof left_msg,
		    "System plików hfsplus nie obsługuje powiększania w lewo "
		    "(wymagane wsparcie MOVE i GROW)");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "The hfsplus filesystem does not support growing left "
		    "(requires both MOVE and GROW support)") != 0)
			return 16;
		snprintf(left_msg, sizeof left_msg,
		    "RESIZE FAT: brak zgodnego blokowego urządzenia partycji "
		    "dla /dev/rsd1i");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "RESIZE FAT: no compatible block partition device for "
		    "/dev/rsd1i") != 0)
			return 17;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS: /tmp nie może być jedynym miejscem kopii "
		    "odzyskiwania; wybierz trwały katalog poza /tmp");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS: /tmp cannot be the sole recovery backup "
		    "location; choose a persistent directory outside /tmp") != 0)
			return 18;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS nie powiódł się (EIO); stan: newfs; "
		    "brak automatycznego cofania — zweryfikowana kopia dump "
		    "zachowana w /var/tmp/backup.dump");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS failed (EIO); state: newfs; no automatic "
		    "rollback — verified dump copy preserved in "
		    "/var/tmp/backup.dump") != 0)
			return 19;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS nie powiódł się (EIO); stan: "
		    "tablica partycji w nieznanym stanie (możliwy częściowy zapis); "
		    "newfs nieuruchomiony; "
		    "brak automatycznego cofania — zweryfikowana kopia dump "
		    "zachowana w /var/tmp/backup.dump");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS failed (EIO); state: "
		    "partition table in unknown state (write may be partial); "
		    "newfs not started; "
		    "no automatic rollback — verified dump copy preserved in "
		    "/var/tmp/backup.dump") != 0)
			return 20;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS nie powiódł się (EIO); stan: "
		    "tablica partycji zapisana; nowy FFS nieutworzony; "
		    "brak automatycznego cofania — zweryfikowana kopia dump "
		    "zachowana w /var/tmp/backup.dump");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS failed (EIO); state: "
		    "partition table written; new FFS not created; "
		    "no automatic rollback — verified dump copy preserved in "
		    "/var/tmp/backup.dump") != 0 ||
		    strcmp(pm_tr("tablica partycji niezmieniona; źródłowy FFS nienaruszony"),
		    "partition table unchanged; source FFS intact") != 0 ||
		    strcmp(pm_tr("utworzono pusty FFS (newfs); odtwarzanie nieukończone"),
		    "empty FFS created (newfs); restore incomplete") != 0 ||
		    strcmp(pm_tr("odtwarzanie zakończone, ale weryfikacja integralności/SHA-256 nie powiodła się"),
		    "restore completed, but integrity/SHA-256 verification failed") != 0 ||
		    strcmp(pm_tr("dane zweryfikowane, ale ponowny odczyt granic nie powiódł się"),
		    "data verified, but re-reading boundaries failed") != 0 ||
		    strcmp(pm_tr("operacja przerwana przed pełną weryfikacją"),
		    "operation interrupted before full verification") != 0)
			return 21;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS: /tmp i /var/tmp podlegają automatycznemu "
		    "czyszczeniu w OpenBSD (rc(8)/daily(8)); wybierz trwały "
		    "katalog poza /tmp i /var/tmp");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS: /tmp and /var/tmp are automatically cleaned "
		    "on OpenBSD (rc(8)/daily(8)); choose a persistent directory "
		    "outside /tmp and /var/tmp") != 0)
			return 22;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS: katalog kopii (/mnt/link) prowadzi przez "
		    "dowiązanie do katalogu tymczasowego (/tmp); wybierz trwały "
		    "katalog poza /tmp i /var/tmp");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS: backup directory (/mnt/link) resolves via "
		    "symlink to temporary directory (/tmp); choose a persistent "
		    "directory outside /tmp and /var/tmp") != 0)
			return 23;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS: brak uprawnień zapisu w katalogu kopii /mnt/ro");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS: no write permission in backup directory /mnt/ro") != 0 ||
		    strcmp(pm_tr("Wybierz trwały katalog poza /tmp i /var/tmp…"),
		    "Choose a persistent directory outside /tmp and /var/tmp…") != 0)
			return 24;
		snprintf(left_msg, sizeof left_msg,
		    "SHRINK FFS nie powiódł się (EIO); stan: "
		    "newfs rozpoczęty; stan nowego FFS niepewny (możliwy częściowy zapis); "
		    "brak automatycznego cofania — zweryfikowana kopia dump "
		    "zachowana w /mnt/backup/backup.dump");
		pm_tr_buffer(left_msg, sizeof left_msg);
		if (strcmp(left_msg,
		    "SHRINK FFS failed (EIO); state: "
		    "newfs started; new FFS state uncertain (write may be partial); "
		    "no automatic rollback — verified dump copy preserved in "
		    "/mnt/backup/backup.dump") != 0 ||
		    strcmp(pm_tr("tablica partycji zapisana; newfs nieuruchomiony"),
		    "partition table written; newfs not started") != 0 ||
		    strcmp(pm_tr("newfs zakończony pomyślnie; pusty FFS utworzony, restore nieuruchomiony"),
		    "newfs completed successfully; empty FFS created, restore not started") != 0 ||
		    strcmp(pm_tr("restore rozpoczęty, ale nieukończony; stan odtworzonych danych częściowy lub niepewny"),
		    "restore started but incomplete; restored data state is partial or uncertain") != 0 ||
		    strcmp(pm_tr("pełna weryfikacja danych zakończona pomyślnie, ale ponowny odczyt granic nie powiódł się"),
		    "full data verification completed successfully, but re-reading boundaries failed") != 0)
			return 25;
	}
	if (pm_language_save(PM_LANG_PL) != 0)
		return 4;
	pm_i18n_init();
	if (pm_language() != PM_LANG_PL || strcmp(pm_tr("Anuluj"), "Anuluj") != 0)
		return 5;
	pm_op_describe(&operation, description, sizeof description);
	if (strcmp(description, "Usuń partycję sd0a") != 0)
		return 9;
	if (setenv("PM_LANG", "en", 1) != 0)
		return 6;
	pm_i18n_init();
	if (pm_language() != PM_LANG_EN)
		return 7;
	snprintf(parent, sizeof parent, "%s/openbsd-partition-manager", dir);
	snprintf(path, sizeof path, "%s/language.conf", parent);
	unlink(path);
	rmdir(parent);
	rmdir(dir);
	puts("TEST_I18N PASS");
	return 0;
}
