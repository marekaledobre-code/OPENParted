/*
 * main.c - punkt wejścia menedżera partycji OpenBSD.
 *
 * Tryby:
 *   (bez opcji)  pełny menedżer wszystkich wykrytych dysków,
 *   --demo       dane przykładowe (bez odczytu dysków systemu),
 *   --image      operacje atomowo na pliku obrazu,
 *   --device     pełny menedżer wskazanego urządzenia,
 *   --read-only  wyłącznie diagnostyczny podgląd,
 *   --self-test  test funkcjonalny GUI (zaznaczanie, mapa, odświeżanie).
 *
 * Bezpieczeństwo: na OpenBSD program używa pledge(2). Przed gtk_init
 * obietnice obejmują zapis (GTK potrzebuje go na cache fontów), ale zaraz
 * po inicjalizacji są nieodwracalnie zwężane. Tryby zapisujące zachowują
 * wpath/cpath wyłącznie do prywatnego planu w /tmp; zapis urządzenia
 * wykonuje osobny pm-device-backend pod doas. Tryb --read-only nie dostaje
 * wpath/cpath. Gdy DISPLAY wskazuje serwer X przez TCP (SSH X11 Forwarding,
 * np. localhost:10.0), do obu zestawów dodawana jest warunkowo obietnica
 * "inet"; dla lokalnego gniazda unix (:99) nie jest dodawana wcale.
 */
#include "pm_gui.h"
#include "pm_i18n.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int theme_warnings;

static int
ui_fprintf(FILE *out, const char *fmt, ...)
{
	va_list args;
	int n;

	va_start(args, fmt);
	n = vfprintf(out, pm_tr(fmt), args);
	va_end(args);
	return n;
}

#define fprintf ui_fprintf

/*
 * Motyw systemowy GTK 3.24 generuje setki ostrzeżeń parsera CSS o Wycofanych
 * właściwościach. Nie dotyczą one tego programu, więc je liczymy i pomijamy.
 * GTK korzysta z ustrukturyzowanego logowania GLib, dlatego filtrujemy
 * przez własny writer, a nie klasyczny handler.
 */
static GLogWriterOutput
log_writer(GLogLevelFlags log_level, const GLogField *fields, gsize n_fields,
    gpointer user_data)
{
	gsize i;

	for (i = 0; i < n_fields; i++) {
		if (fields[i].key != NULL && fields[i].value != NULL &&
		    strcmp(fields[i].key, "MESSAGE") == 0 &&
		    strstr((const char *)fields[i].value,
		    "Theme parsing error") != NULL) {
			theme_warnings++;
			return G_LOG_WRITER_HANDLED;
		}
	}
	return g_log_writer_default(log_level, fields, n_fields, user_data);
}

/*
 * Czy DISPLAY wymaga połączenia TCP do serwera X?
 *
 *   :99, unix:99              -> gniazdo AF_UNIX (Xvfb lokalny),
 *   localhost:10.0, host:0    -> TCP (SSH X11 Forwarding),
 *   tcp/localhost:10.0        -> TCP,
 *   [::1]:10.0                -> TCP.
 *
 * Dla TCP Xlib wywołuje socket(AF_INET)/connect(2), co wymaga obietnicy
 * pledge "inet". Dla gniazd unixowych nie dodajemy jej wcale.
 */
static int
display_uses_tcp(const char *display)
{
	const char *colon;

	if (display == NULL || display[0] == '\0')
		return 0;
	/* jawne wymuszenie gniazda unixowego: unix:0 lub unix/host:0 */
	if (strncmp(display, "unix:", 5) == 0 ||
	    strncmp(display, "unix/", 5) == 0)
		return 0;
	colon = strrchr(display, ':');
	if (colon == NULL)
		return 0;
	/* puste pole hosta (":99") oznacza lokalne gniazdo unixowe */
	return colon != display;
}

/*
 * Wspólna konfiguracja pledge(2). "inet" dodajemy wyłącznie wtedy, gdy
 * DISPLAY wskazuje serwer X osiągany przez TCP (np. tunel SSH X11).
 * Tryby obrazu i urządzeń potrzebują wpath/cpath wyłącznie do planu
 * w /tmp; zapis tablicy wykonuje oddzielny backend. Demo pozostaje bez
 * wpath/cpath.
 */
static int
pledge_for_display(int initialization, int write_mode)
{
#ifdef __OpenBSD__
	char promises[256];
	const char *base;
	int tcp;
	int written;

	tcp = display_uses_tcp(getenv("DISPLAY"));
	if (initialization)
		base = "stdio rpath wpath cpath unix proc exec prot_exec disklabel tty";
	else if (write_mode)
		/* Plan jest zapisywany w prywatnym katalogu /tmp.
		 * Urządzenia zapisuje wyłącznie pm-device-backend pod doas. */
		base = "stdio rpath wpath cpath unix proc exec prot_exec disklabel tty";
	else
		base = "stdio rpath unix proc exec prot_exec disklabel";
	written = snprintf(promises, sizeof promises, "%s%s", base,
	    tcp ? " inet" : "");
	if (written < 0 || (size_t)written >= sizeof promises) {
		fprintf(stderr, "pledge: zbyt długi zestaw obietnic\n");
		return -1;
	}
	if (pledge(promises, NULL) == -1) {
		fprintf(stderr, "pledge (%s): %s\n",
		    initialization ? "inicjalizacja" : "tryb pracy",
		    strerror(errno));
		return -1;
	}
#else
	(void)initialization;
	(void)write_mode;
#endif
	return 0;
}

static void
usage(FILE *out)
{
	fprintf(out,
	    "Menedżer partycji OpenBSD 0.6.0-dev\n"
	    "Użycie: openbsd-partition-manager [OPCJA]\n"
	    "\n"
	    "Bez opcji: pełny menedżer wszystkich wykrytych dysków.\n"
	    "Operacje CREATE, DELETE, RESIZE, FORMAT i APPLY są dostępne\n"
	    "po dodaniu do kolejki; zapis wykonuje uprzywilejowany backend\n"
	    "po autoryzacji doas (GUI nie działa jako root).\n"
	    "\n"
	    "  --demo         tryb demonstracyjny z przykładowymi dyskami\n"
	    "  --image PLIK   obraz dysku; operacje zapisywane atomowo\n"
	    "  --device NAZWA tylko wskazane urządzenie (np. sd1)\n"
	    "  --read-only    podgląd diagnostyczny, operacje wyłączone\n"
	    "  --self-test    test funkcjonalny GUI i zakończenie\n"
	    "  --version      informacja o wersji\n"
	    "  --help         ta pomoc\n"
	    "\n"
	    "Zabezpieczenia pozostają aktywne: kompletny odczyt, blokada\n"
	    "dysku z zamontowanymi partycjami, walidacja planu, weryfikacja\n"
	    "urządzenia i ponowny odczyt po zapisie.\n");
}

int
main(int argc, char **argv)
{
	PmMode mode = PM_MODE_MANAGER;
	int demo = 0, readonly = 0, selftest = 0, imagemode = 0;
	int devicemode = 0;
	const char *image_path = NULL;
	const char *device_name = NULL;
	int write_mode;
	int i, status = 0;
	PmApp *app;
	char *gtk_argv[2];
	char **gtk_argv_p = gtk_argv;
	int gtk_argc = 1;

	pm_i18n_init();
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--demo") == 0) {
			demo = 1;
		} else if (strcmp(argv[i], "--read-only") == 0) {
			readonly = 1;
		} else if (strcmp(argv[i], "--self-test") == 0) {
			selftest = 1;
		} else if (strcmp(argv[i], "--image") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "Opcja --image wymaga ścieżki\n");
				return 2;
			}
			image_path = argv[++i];
			imagemode = 1;
		} else if (strcmp(argv[i], "--device") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr,
				    "Opcja --device wymaga nazwy (np. sd1)\n");
				return 2;
			}
			device_name = argv[++i];
			devicemode = 1;
		} else if (strcmp(argv[i], "--version") == 0) {
			printf("%s\n", pm_tr("Menedżer partycji OpenBSD 0.6.0-dev"));
			return 0;
		} else if (strcmp(argv[i], "--help") == 0 ||
		    strcmp(argv[i], "-h") == 0) {
			usage(stdout);
			return 0;
		} else {
			fprintf(stderr, "Nieznany argument: %s\n\n", argv[i]);
			usage(stderr);
			return 2;
		}
	}
	if ((demo && readonly) || (imagemode && (demo || readonly)) ||
	    (devicemode && (demo || readonly || imagemode))) {
		fprintf(stderr,
		    "Opcje --demo, --read-only, --image i --device "
		    "wykluczają się.\n");
		return 2;
	}
	if (imagemode && (image_path == NULL || image_path[0] == '\0')) {
		fprintf(stderr, "Opcja --image wymaga niepustej ścieżki.\n");
		return 2;
	}
	if (devicemode && (device_name == NULL || device_name[0] == '\0')) {
		fprintf(stderr, "Opcja --device wymaga niepustej nazwy.\n");
		return 2;
	}
	if (imagemode)
		mode = PM_MODE_IMAGE;
	else if (devicemode)
		mode = PM_MODE_DEVICE;
	else if (demo)
		mode = PM_MODE_DEMO;
	else if (readonly)
		mode = PM_MODE_READONLY;
	else
		mode = PM_MODE_MANAGER;
	/* wpath/cpath wyłącznie w trybach, które zapisują plan lub obraz. */
	write_mode = mode == PM_MODE_IMAGE || mode == PM_MODE_DEVICE ||
	    mode == PM_MODE_MANAGER;
	pm_app_set_program_path(argv[0]);

	g_log_set_writer_func(log_writer, NULL, NULL);
	if (pledge_for_display(1, write_mode) != 0)
		return 1;

	gtk_argv[0] = argv[0];
	gtk_argv[1] = NULL;
	if (!gtk_init_check(&gtk_argc, &gtk_argv_p)) {
		fprintf(stderr,
		    "Nie można uruchomić GUI: brak dostępnego ekranu X "
		    "(sprawdź DISPLAY).\n");
		return 1;
	}
	if (pledge_for_display(0, write_mode) != 0)
		return 1;

	g_object_set(gtk_settings_get_default(),
	    "gtk-application-prefer-dark-theme", TRUE, NULL);
	gtk_window_set_default_icon_name("drive-harddisk");

	app = pm_app_new(mode, mode == PM_MODE_DEVICE ? device_name :
	    image_path);
	if (app == NULL) {
		fprintf(stderr, "Nie udało się utworzyć interfejsu.\n");
		return 1;
	}
	pm_app_load_data(app);
	gtk_widget_show_all(pm_app_window(app));
	if (selftest)
		pm_app_schedule_selftest(app);
	gtk_main();

	if (selftest) {
		int result = pm_app_selftest_status(app);

		if (result != 1) {
			fprintf(stderr, "SELFTEST: brak zaliczonego testu.\n");
			status = 1;
		}
	}
	pm_app_free(app);
	if (theme_warnings > 0) {
		fprintf(stderr,
		    "Info: pominięto %d ostrzeżeń parsera motywu GTK "
		    "(motyw systemowy).\n", theme_warnings);
	}
	return status;
}
