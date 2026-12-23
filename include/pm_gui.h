/*
 * pm_gui.h - interfejs warstwy GUI.
 */
#ifndef PM_GUI_H
#define PM_GUI_H

#include <gtk/gtk.h>

#include "pm_model.h"

typedef enum {
	PM_MODE_DEMO = 0,
	PM_MODE_READONLY,	/* jawny tryb diagnostyczny, bez operacji */
	PM_MODE_IMAGE,
	PM_MODE_DEVICE,
	PM_MODE_MANAGER		/* domyślny: wszystkie dyski, pełne operacje */
} PmMode;

typedef struct PmApp PmApp;

/* Wskazówka o katalogu binarki (argv[0]) — pozwala znaleźć
 * pm-device-backend obok uruchomionego GUI niezależnie od cwd. */
void pm_app_set_program_path(const char *argv0);

PmApp *pm_app_new(PmMode mode, const char *image_path);
GtkWidget *pm_app_window(PmApp *app);
void pm_app_load_data(PmApp *app);
void pm_app_free(PmApp *app);

/* Test funkcjonalny GUI: zaznacza dyski, sprawdza mapę i tabelę, klika
 * odświeżanie, po czym kończy pętlę GTK. */
void pm_app_schedule_selftest(PmApp *app);
int pm_app_selftest_status(const PmApp *app);

#endif /* PM_GUI_H */
