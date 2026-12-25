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
	if (strcmp(message, "The tool ended with an error: EIO") != 0)
		return 10;
	g_free(message);
	message = pm_tr_message("Partycja sd0a jest zamontowana (/). Odmontuj ją przed growfs.");
	if (strcmp(message, "The sd0a partition is mounted (/). Unmount it before growfs.") != 0)
		return 11;
	g_free(message);
	operation.kind = PM_OP_DELETE;
	snprintf(operation.target_id, sizeof operation.target_id, "sd0a");
	pm_op_describe_translated(&operation, description, sizeof description, pm_tr);
	if (strcmp(description, "Delete the sd0a partition") != 0 ||
	    strcmp(pm_tr("Nowa partycja"), "New partition") != 0 ||
	    strcmp(pm_tr("Kolejka operacji"), "Operation queue") != 0 ||
	    strcmp(pm_tr("Wykonywanie planu"), "Executing plan") != 0 ||
	    strstr(pm_tr("Wersja 0.5.0 · urządzenie · doas"), "doas") == NULL)
		return 8;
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
