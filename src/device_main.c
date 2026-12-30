/*
 * device_main.c - pm-device-backend: uprzywilejowany backend urządzeń.
 *
 * Uruchamiany przez doas z PTY utworzonego przez GUI, np.:
 *   doas /path/bin/pm-device-backend --apply /tmp/pm-plan.X/plan
 *
 * Nie zawiera GTK. Nie pobiera hasła — robi to doas na kontrolującym tty.
 */
#include "pm_device.h"
#include "pm_ops.h"
#include "pm_image.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
usage(FILE *out)
{
	fprintf(out,
	    "pm-device-backend 0.6.0-dev\n"
	    "Użycie:\n"
	    "  pm-device-backend --apply <plan>\n"
	    "  pm-device-backend --check <plan>\n"
	    "  pm-device-backend --version\n"
	    "\n"
	    "Zapis wymaga uruchomienia przez doas (euid 0). Hasło obsługuje\n"
	    "doas na terminalu; backend go nie widzi.\n");
}

int
main(int argc, char **argv)
{
	char plan[PATH_MAX];
	char dir[PATH_MAX];
	char *slash;
	char *real;
	int check_only, rc;
	char err[512] = "";

	if (argc == 2 && strcmp(argv[1], "--version") == 0) {
		printf("pm-device-backend 0.6.0-dev\n");
		return 0;
	}
	if (argc == 2 && (strcmp(argv[1], "--help") == 0 ||
	    strcmp(argv[1], "-h") == 0)) {
		usage(stdout);
		return 0;
	}
	if (argc != 3 || (strcmp(argv[1], "--apply") != 0 &&
	    strcmp(argv[1], "--check") != 0)) {
		usage(stderr);
		return 2;
	}
	check_only = strcmp(argv[1], "--check") == 0;
	if (argv[2][0] != '/') {
		fprintf(stderr, "Plan musi mieć ścieżkę bezwzględną\n");
		return 2;
	}
	if (pm_device_validate_plan_path(argv[2], err, sizeof err) != 0) {
		fprintf(stderr, "%s\n", err);
		return 2;
	}
	real = realpath(argv[2], plan);
	if (real == NULL) {
		fprintf(stderr, "Nie można rozwiązać ścieżki planu: %s\n",
		    strerror(errno));
		return 2;
	}
	slash = strrchr(plan, '/');
	if (slash == NULL || slash == plan || slash[1] == '\0') {
		fprintf(stderr, "Nieprawidłowa ścieżka planu\n");
		return 2;
	}
	if ((size_t)(slash - plan) >= sizeof dir) {
		fprintf(stderr, "Ścieżka planu jest zbyt długa\n");
		return 2;
	}
	memcpy(dir, plan, (size_t)(slash - plan));
	dir[slash - plan] = '\0';
#ifdef __OpenBSD__
	/* Retain directory metadata access without expanding unveil. */
	pm_ext_resize_prepare();
	/*
	 * Backend widzi tylko katalog planu, /dev i narzędzia systemowe.
	 * Nie ma dostępu do dowolnego systemu plików.
	 */
	{
		PmDevicePlan pre;
		char perr[128] = "";
		size_t pi;

		if (pm_plan_load(plan, &pre, perr, sizeof perr) == 0) {
			for (pi = 0; pi < pre.plan.count; pi++) {
				const char *bd = pre.plan.ops[pi].backup_dir;

				if (bd[0] == '/' &&
				    pm_backup_dir_validate(bd, NULL, NULL, NULL,
				    perr, sizeof perr) == 0) {
					char rbd[PATH_MAX];

					if (realpath(bd, rbd) != NULL) {
						if (strcmp(rbd, bd) != 0)
							unveil(bd, "r");
						unveil(rbd, "rwc");
					} else {
						unveil(bd, "rwc");
					}
				}
			}
		}
	}
	unveil(dir, "rwc");
	unveil("/tmp", "rwc");
	unveil("/dev", "rw");
	unveil("/etc", "r");
	unveil("/usr/lib", "r");
	unveil("/usr/libexec", "r");
	unveil("/usr/share", "r");
	unveil("/sbin", "rx");
	unveil("/usr/sbin", "rx");
	unveil("/usr/local/sbin", "rx");
	unveil("/usr/local/lib", "r");
	unveil("/usr/local/share", "r");
	unveil(NULL, NULL);
	if (pledge("stdio rpath wpath cpath proc exec disklabel fattr", NULL) == -1) {
		fprintf(stderr, "pledge: %s\n", strerror(errno));
		return 1;
	}
#endif
	rc = pm_device_apply(plan, check_only, err, sizeof err);
	if (rc != 0 && err[0] != '\0')
		fprintf(stderr, "%s\n", err);
	/*
	 * Poziom kontroli (precheck/full) raportuje pm_device_apply().
	 * Nie dodajemy tutaj ogolnego "result=ok", ktore sugerowaloby
	 * pelna walidacje urzadzenia bez uprawnien root (S-01).
	 */
	return rc;
}
