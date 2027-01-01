#include "pm_ffs.h"
/*
 * gui_app.c - główne okno GTK3 menedżera partycji OpenBSD.
 *
 * Układ: lista dysków | mapa partycji + tabela + panel szczegółów.
 * Interfejs ma język angielski i polski oraz jasny i ciemny motyw.
 * Domyślnie (bez parametrów) GUI jest pełnym menedżerem: wykrywa dyski,
 * pozwala planować operacje i wykonuje je przez doas + pm-device-backend.
 * Tryb obrazu (--image) zapisuje atomowo do pliku obrazu. Jawny
 * --read-only jest wyłącznie diagnostycznym podglądem.
 */
#include "pm_gui.h"
#include "pm_auth.h"
#include "pm_detect.h"
#include "pm_gui_map.h"
#include "pm_image.h"
#include "pm_i18n.h"
#include "pm_ops.h"
#include "pm_priv.h"
#include "pm_types.h"
#include "pm_theme.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

/* Translate presentation text at its GTK/formatting boundary. Unmapped
 * identifiers, paths and backend protocol strings pass through unchanged. */
static int
ui_snprintf(char *out, size_t size, const char *fmt, ...)
{
	va_list args;
	int n;

	va_start(args, fmt);
	n = vsnprintf(out, size, pm_tr(fmt), args);
	va_end(args);
	return n;
}

static char *
ui_strdup_printf(const char *fmt, ...)
{
	va_list args;
	char *text;

	va_start(args, fmt);
	text = g_strdup_vprintf(pm_tr(fmt), args);
	va_end(args);
	return text;
}

static void
ui_string_append_printf(GString *out, const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	g_string_append_vprintf(out, pm_tr(fmt), args);
	va_end(args);
}

static char *
ui_markup_printf_escaped(const char *fmt, ...)
{
	va_list args;
	char *text;

	va_start(args, fmt);
	text = g_markup_vprintf_escaped(pm_tr(fmt), args);
	va_end(args);
	return text;
}

static GString *
ui_string_append(GString *out, const char *text)
{
	const char *translated = pm_tr(text);

	return g_string_append_len(out, translated, -1);
}

static void
ui_label_set_text(GtkLabel *label, const char *text)
{
	char *display = pm_tr_message(text);

	gtk_label_set_text(label, display);
	g_free(display);
}

#define snprintf ui_snprintf
#define g_strdup_printf ui_strdup_printf
#define g_markup_printf_escaped ui_markup_printf_escaped
#define g_string_append_printf ui_string_append_printf
static GtkWidget *
ui_label_new(const char *text)
{
	char *display = pm_tr_message(text);
	GtkWidget *label = gtk_label_new(display);

	g_free(display);
	return label;
}

#define gtk_label_new(text) ui_label_new(text)
#define gtk_label_set_text(label, text) ui_label_set_text(label, text)
#define gtk_label_set_markup(label, text) gtk_label_set_markup(label, pm_tr(text))
#define gtk_button_new_with_label(text) gtk_button_new_with_label(pm_tr(text))
#define gtk_button_set_label(button, text) gtk_button_set_label(button, pm_tr(text))
#define gtk_check_button_new_with_label(text) gtk_check_button_new_with_label(pm_tr(text))
#define gtk_toggle_button_new_with_label(text) gtk_toggle_button_new_with_label(pm_tr(text))
#define gtk_menu_item_new_with_label(text) gtk_menu_item_new_with_label(pm_tr(text))
#define gtk_menu_item_set_label(item, text) gtk_menu_item_set_label(item, pm_tr(text))
#define gtk_widget_set_tooltip_text(widget, text) gtk_widget_set_tooltip_text(widget, pm_tr(text))
#define gtk_window_set_title(window, text) gtk_window_set_title(window, pm_tr(text))
#define gtk_header_bar_set_title(bar, text) gtk_header_bar_set_title(bar, pm_tr(text))
#define gtk_header_bar_set_subtitle(bar, text) gtk_header_bar_set_subtitle(bar, pm_tr(text))
#define gtk_tree_view_column_set_title(column, text) gtk_tree_view_column_set_title(column, pm_tr(text))
#define gtk_entry_set_placeholder_text(entry, text) gtk_entry_set_placeholder_text(entry, pm_tr(text))
#define gtk_text_buffer_set_text(buffer, text, length) gtk_text_buffer_set_text(buffer, pm_tr(text), length)
#define gtk_combo_box_text_append(combo, id, text) gtk_combo_box_text_append(combo, id, pm_tr(text))
#define gtk_dialog_add_button(dialog, text, response) gtk_dialog_add_button(dialog, pm_tr(text), response)

static void
ui_combo_append_text(GtkComboBoxText *combo, const char *text)
{
	char *display = pm_tr_message(text);

	gtk_combo_box_text_append_text(combo, display);
	g_free(display);
}
#define gtk_combo_box_text_append_text ui_combo_append_text

enum {
	DCOL_NAME = 0,
	DCOL_SIZE,
	DCOL_SCHEME,
	DCOL_INDEX,
	DCOL_TOOLTIP,
	DCOL_N
};

enum {
	PCOL_ID = 0,
	PCOL_TYPE,
	PCOL_START,
	PCOL_END,
	PCOL_SIZE,
	PCOL_FS,
	PCOL_MOUNT,
	PCOL_KIND,
	PCOL_FLAGS,
	PCOL_TOOLTIP,
	PCOL_N
};

enum {
	DET_OBJECT = 0,
	DET_ID,
	DET_TYPE,
	DET_SCHEME,
	DET_START,
	DET_END,
	DET_SIZE,
	DET_FS,
	DET_MOUNT,
	DET_FLAGS,
	DET_N
};

static const char *detail_keys[DET_N] = {
	"Obiekt", "Identyfikator", "Typ", "Układ", "Początek", "Koniec",
	"Rozmiar", "System plików", "Punkt montowania", "Flagi"
};

struct PmApp {
	PmMode mode;
	char image_path[PM_TEXT_LEN * 2];
	char device_name[PM_NAME_LEN];
	PmPlan plan;
	PmBackendCaps caps;
	PmDiskList disks;
	int current;
	PmDisk view;		/* dysk po zastosowaniu kolejki (podgląd) */
	int view_valid;
	gboolean loading;
	GThread *detect_thread;
	gpointer detect_job;
	gboolean detect_running;

	GtkWidget *window;
	gulong window_destroy_handler;
	GtkWidget *header;
	GtkWidget *refresh_btn;
	GtkWidget *theme_btn;
	GtkWidget *language_combo;
	guint language_idle_id;
	GtkWidget *banner;
	GtkWidget *banner_label;
	GtkWidget *disk_view;
	GtkWidget *part_view;
	GtkWidget *ops_btn;
	GtkWidget *ops_menu;
	GtkWidget *menu_create;
	GtkWidget *menu_delete;
	GtkWidget *menu_resize;
	GtkWidget *menu_move;
	GtkWidget *menu_reorg;
	GtkWidget *menu_format;
	GtkWidget *menu_growfs;
	GtkWidget *menu_queue;
	GtkWidget *menu_init_gpt;
	GtkWidget *menu_init_mbr;
	GtkWidget *queue_window;
	GtkWidget *queue_text;
	GtkWidget *queue_status;
	GtkWidget *queue_apply;
	GtkWidget *plan_bar;
	GtkWidget *plan_label;
	GtkWidget *plan_apply_btn;
	GtkWidget *plan_undo_btn;
	GtkWidget *plan_clear_btn;
	GThread *apply_thread;
	gpointer apply_job;
	gboolean apply_running;
	GtkWidget *progress_dialog;
	GtkWidget *progress_bar;
	GtkWidget *progress_label;
	GtkWidget *progress_title_label;
	gulong progress_delete_handler;
	guint pulse_id;
	GtkWidget *result_dialog;
	guint result_idle_id;
	gpointer result_job;
	GPid auth_pid;
	int auth_pty_fd;
	GIOChannel *auth_channel;
	guint auth_watch_id;
	char auth_password[512];
	size_t auth_password_len;
	int auth_password_ready;
	int auth_password_sent;
	PmAuthOutcome auth_failure;
	char auth_detail[256];
	char auth_tail[64];
	char move_line[512];
	size_t move_line_len;
	guint64 move_last_bytes;
	gint64 move_last_usec;
	gboolean move_progress_active;
	gboolean format_progress_active;
	gint format_progress;
	gint64 progress_start_usec;
	gint64 progress_last_sec;
	char progress_base[384];
	int auth_test_mode;
	int auth_test_result;
	int auth_test_started;
	int auth_test_probe_tries;
	char pending_backend[PATH_MAX];
	char pending_plan_dir[PATH_MAX];
	char pending_plan_path[PATH_MAX];
	char pending_result_path[PATH_MAX];
	char pending_started_path[PATH_MAX];
	GtkWidget *map_widget;
	GtkWidget *map_title;
	GtkWidget *table_title;
	GtkWidget *details_title;
	GtkWidget *legend_box;
	GtkWidget *map_caption;
	GtkWidget *disk_note;
	GtkWidget *statusbar;
	GtkWidget *detail_values[DET_N];
	GtkListStore *disk_store;
	GtkTreeStore *part_store;

	PmMap *map;
	int has_selected_free;
	PmFreeRegion selected_free;
	char selected_free_parent[PM_NAME_LEN];

	guint status_ctx;
	char status_text[PM_TEXT_LEN];
	char last_error[PM_NOTE_LEN];

	gboolean selftest;
	gboolean selftest_ran;
	gboolean selftest_ok;
};

static char program_dir[PATH_MAX];

static void selftest_foreign_form(int *failures);
static void build_window(PmApp *app);
static void app_connect_ui(PmApp *app);
static void app_fill_disk_store(PmApp *app, const char *keep);

void
pm_app_set_program_path(const char *argv0)
{
	char resolved[PATH_MAX];
	char cwd[PATH_MAX];
	char *slash;

	program_dir[0] = '\0';
	if (argv0 == NULL || argv0[0] == '\0')
		return;
	if (realpath(argv0, resolved) == NULL) {
		if (argv0[0] == '/' || getcwd(cwd, sizeof cwd) == NULL)
			return;
		if (snprintf(resolved, sizeof resolved, "%s/%s", cwd,
		    argv0) >= (int)sizeof resolved)
			return;
		if (realpath(resolved, resolved) == NULL)
			return;
	}
	slash = strrchr(resolved, '/');
	if (slash == NULL)
		return;
	*slash = '\0';
	if (slash == resolved)
		snprintf(program_dir, sizeof program_dir, "/");
	else
		snprintf(program_dir, sizeof program_dir, "%s", resolved);
}

/* ------------------------------------------------------------------ */
/* pomocnicze                                                         */
/* ------------------------------------------------------------------ */


static void app_select_disk(PmApp *app, int idx);
static void app_update_ops_sensitivity(PmApp *app);
static void app_queue_changed(PmApp *app);
static void on_create_clicked(GtkWidget *w, gpointer data);
static void on_delete_clicked(GtkWidget *w, gpointer data);
static void on_resize_clicked(GtkWidget *w, gpointer data);
static void on_move_clicked(GtkWidget *w, gpointer data);
static void on_reorg_clicked(GtkWidget *w, gpointer data);
static char *resize_dry_run(PmApp *app);
static void on_format_clicked(GtkWidget *w, gpointer data);
static void on_growfs_clicked(GtkWidget *w, gpointer data);
static void on_queue_clicked(GtkWidget *w, gpointer data);
static void on_init_gpt_clicked(GtkWidget *w, gpointer data);
static void on_init_mbr_clicked(GtkWidget *w, gpointer data);
static void on_apply_clicked(GtkWidget *w, gpointer data);
static void on_plan_undo_clicked(GtkWidget *w, gpointer data);
static void on_plan_clear_clicked(GtkWidget *w, gpointer data);
static void on_plan_apply_clicked(GtkWidget *w, gpointer data);
static void on_clear_queue_clicked(GtkWidget *w, gpointer data);
static void app_update_plan_bar(PmApp *app);
static void app_update_queue_window(PmApp *app);
static int app_apply_plan(PmApp *app, int confirm, int show_info);
static int app_apply_plan_sync(PmApp *app, int confirm, int show_info);
static int app_apply_via_doas(PmApp *app);
static int app_launch_doas(PmApp *app, const char *reason);
static void app_clear_password(PmApp *app);
static int app_prompt_password(PmApp *app, const char *reason, char *out,
    size_t outlen);
static void app_cleanup_pty(PmApp *app);
static void on_auth_child_exit(GPid pid, gint status, gpointer data);
static void app_finish_apply(PmApp *app, gint status);
static void app_destroy_modal(PmApp *app, GtkWidget *dialog);
static GtkWidget *attach_movable_titlebar(GtkWidget *dialog, const char *title);
static void app_close_queue_window(PmApp *app);
static void app_cancel_result_dialog(PmApp *app);
static void app_show_result_async(PmApp *app, GtkMessageType type,
    const char *title, const char *msg);
static void app_error(PmApp *app, const char *title, const char *msg);
static void app_info(PmApp *app, const char *title, const char *msg);
static void app_set_status(PmApp *app, const char *fmt, ...);
static gboolean selftest_password_dialog_probe(gpointer data);
static int doas_preflight(const char *backend, char *out, size_t outlen);
static int doas_needs_password(void);
static gboolean pulse_progress(gpointer data);
static void pending_cleanup(PmApp *app);
static PmDisk *app_current_disk(PmApp *app);
static PmDisk *app_display_disk(PmApp *app);
static void app_rebuild_view(PmApp *app);
static void app_select_part_by_id(PmApp *app, const char *id);
static void app_queue_ops(PmApp *app, const PmOperation *ops, size_t count);
static void app_queue_create(PmApp *app, const PmOperation *create,
    int do_format, const char *fs);
static int app_validate_plan(PmApp *app, const PmPlan *plan, char *err,
    size_t errlen);
static uint64_t mib_sectors(const PmDisk *disk);
static void on_queue_destroyed(GtkWidget *w, gpointer data);
static gboolean on_part_button_press(GtkWidget *w, GdkEventButton *ev,
    gpointer data);

static GtkWidget *
ops_item(PmApp *app, const char *label, GCallback cb)
{
	GtkWidget *item = gtk_menu_item_new_with_label(label);

	g_signal_connect(item, "activate", cb, app);
	gtk_menu_shell_append(GTK_MENU_SHELL(app->ops_menu), item);
	return item;
}

static void
build_ops_menu(PmApp *app)
{
	GtkWidget *sep;

	app->ops_menu = gtk_menu_new();
	app->menu_create = ops_item(app, "Nowa partycja…",
	    G_CALLBACK(on_create_clicked));
	app->menu_delete = ops_item(app, "Usuń partycję…",
	    G_CALLBACK(on_delete_clicked));
	app->menu_resize = ops_item(app, "Zmień rozmiar…",
	    G_CALLBACK(on_resize_clicked));
	app->menu_move = ops_item(app, "Przenieś partycję…",
	    G_CALLBACK(on_move_clicked));
	app->menu_reorg = ops_item(app, "Reorganizuj MBR…",
	    G_CALLBACK(on_reorg_clicked));
	app->menu_format = ops_item(app, "Formatuj…",
	    G_CALLBACK(on_format_clicked));
	app->menu_growfs = ops_item(app, "Powiększ system plików…",
	    G_CALLBACK(on_growfs_clicked));
	gtk_widget_set_tooltip_text(app->menu_growfs,
	    "growfs wymaga surowego urządzenia; dla obrazu niedostępne");
	sep = gtk_separator_menu_item_new();
	gtk_menu_shell_append(GTK_MENU_SHELL(app->ops_menu), sep);
	app->menu_init_gpt = ops_item(app, "Utwórz tablicę GPT",
	    G_CALLBACK(on_init_gpt_clicked));
	app->menu_init_mbr = ops_item(app, "Utwórz tablicę MBR",
	    G_CALLBACK(on_init_mbr_clicked));
	sep = gtk_separator_menu_item_new();
	gtk_menu_shell_append(GTK_MENU_SHELL(app->ops_menu), sep);
	app->menu_queue = ops_item(app, "Kolejka operacji…",
	    G_CALLBACK(on_queue_clicked));
	gtk_widget_show_all(app->ops_menu);
}
static void app_update_banner(PmApp *app);

static void
add_class(GtkWidget *widget, const char *name)
{
	gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

static void
set_detail(PmApp *app, int row, const char *text)
{
	if (row < 0 || row >= DET_N || app->detail_values[row] == NULL)
		return;
	gtk_label_set_text(GTK_LABEL(app->detail_values[row]),
	    text != NULL ? text : "—");
}

static void
set_title_text(GtkWidget *label, const char *prefix, const char *name)
{
	char *markup;

	if (label == NULL)
		return;
	markup = g_markup_printf_escaped(
	    "<span weight='600' size='small'>%s</span>", pm_tr(prefix));
	if (name != NULL && name[0] != '\0') {
		char *full = g_strdup_printf(
		    "<span weight='600' size='small'>%s</span>"
		    "<span size='small' alpha='65%%'> · %s</span>",
		    pm_tr(prefix), name);
		g_free(markup);
		markup = full;
	}
	gtk_label_set_markup(GTK_LABEL(label), markup);
	g_free(markup);
}

static void
format_value(uint64_t bytes, int known, char *out, size_t outlen)
{
	if (!known) {
		snprintf(out, outlen, "nieznany");
		return;
	}
	pm_human_size(bytes, out, outlen);
}

static int
disk_is_absolute(const PmDisk *disk)
{
	size_t i;

	if (disk == NULL || !disk->size_known || disk->size == 0)
		return 0;
	for (i = 0; i < disk->part_count; i++) {
		if (disk->parts[i].start_known && disk->parts[i].size_known)
			return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* budowa interfejsu                                                  */
/* ------------------------------------------------------------------ */

static GtkWidget *
make_card(const char *title, GtkWidget *child, GtkWidget **title_out,
    gboolean expand)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *label = gtk_label_new(NULL);
	char *markup = g_markup_printf_escaped(
	    "<span weight='600' size='small'>%s</span>", pm_tr(title));

	add_class(box, "card");
	gtk_label_set_markup(GTK_LABEL(label), markup);
	g_free(markup);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	add_class(label, "card-title");
	gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(box), child, expand, TRUE, 0);
	if (title_out != NULL)
		*title_out = label;
	return box;
}

static GtkWidget *
make_scrolled(GtkWidget *child)
{
	GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
	    GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
	gtk_container_add(GTK_CONTAINER(scrolled), child);
	return scrolled;
}

static GtkTreeViewColumn *
add_column(GtkTreeView *view, const char *title, int model_col, int minwidth,
    gboolean bold, gboolean mono, gboolean expand)
{
	GtkTreeViewColumn *col;
	GtkCellRenderer *renderer;

	col = gtk_tree_view_column_new();
	gtk_tree_view_column_set_title(col, pm_tr(title));
	gtk_tree_view_column_set_resizable(col, TRUE);
	gtk_tree_view_column_set_min_width(col, minwidth);
	gtk_tree_view_column_set_expand(col, expand);
	renderer = gtk_cell_renderer_text_new();
	g_object_set(renderer, "ellipsize", PANGO_ELLIPSIZE_END, "ypad", 4,
	    "xalign", 0.0f, NULL);
	if (bold)
		g_object_set(renderer, "weight", PANGO_WEIGHT_BOLD, NULL);
	if (mono)
		g_object_set(renderer, "family", "DejaVu Sans Mono", NULL);
	gtk_tree_view_column_pack_start(col, renderer, TRUE);
	gtk_tree_view_column_add_attribute(col, renderer, "text", model_col);
	gtk_tree_view_append_column(view, col);
	return col;
}

static void
build_disk_view(PmApp *app)
{
	GtkTreeView *view;
	GtkTreeSelection *sel;

	app->disk_store = gtk_list_store_new(DCOL_N, G_TYPE_STRING,
	    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING);
	view = GTK_TREE_VIEW(gtk_tree_view_new_with_model(
	    GTK_TREE_MODEL(app->disk_store)));
	gtk_tree_view_set_headers_visible(view, TRUE);
	gtk_tree_view_set_enable_search(view, FALSE);
	add_column(view, "Dysk", DCOL_NAME, 76, TRUE, TRUE, FALSE);
	add_column(view, "Rozmiar", DCOL_SIZE, 70, FALSE, FALSE, FALSE);
	add_column(view, "Układ", DCOL_SCHEME, 54, FALSE, FALSE, FALSE);
	gtk_tree_view_set_tooltip_column(view, DCOL_TOOLTIP);
	sel = gtk_tree_view_get_selection(view);
	gtk_tree_selection_set_mode(sel, GTK_SELECTION_SINGLE);
	app->disk_view = GTK_WIDGET(view);
}

static void
build_part_view(PmApp *app)
{
	GtkTreeView *view;
	GtkTreeSelection *sel;

	app->part_store = gtk_tree_store_new(PCOL_N, G_TYPE_STRING,
	    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
	    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
	    G_TYPE_STRING);
	view = GTK_TREE_VIEW(gtk_tree_view_new_with_model(
	    GTK_TREE_MODEL(app->part_store)));
	gtk_tree_view_set_headers_visible(view, TRUE);
	gtk_tree_view_set_enable_search(view, FALSE);
	gtk_tree_view_set_grid_lines(view, GTK_TREE_VIEW_GRID_LINES_HORIZONTAL);
	add_column(view, "Identyfikator", PCOL_ID, 92, TRUE, TRUE, FALSE);
	add_column(view, "Typ", PCOL_TYPE, 130, FALSE, FALSE, TRUE);
	add_column(view, "Początek", PCOL_START, 82, FALSE, TRUE, FALSE);
	add_column(view, "Koniec", PCOL_END, 82, FALSE, TRUE, FALSE);
	add_column(view, "Rozmiar", PCOL_SIZE, 82, FALSE, TRUE, FALSE);
	add_column(view, "System plików", PCOL_FS, 92, FALSE, FALSE, FALSE);
	add_column(view, "Punkt montowania", PCOL_MOUNT, 118, FALSE, FALSE, TRUE);
	add_column(view, "Układ", PCOL_KIND, 72, FALSE, FALSE, FALSE);
	gtk_tree_view_set_tooltip_column(view, PCOL_TOOLTIP);
	sel = gtk_tree_view_get_selection(view);
	gtk_tree_selection_set_mode(sel, GTK_SELECTION_SINGLE);
	app->part_view = GTK_WIDGET(view);
}

static void
build_details(PmApp *app, GtkWidget *grid)
{
	int i;
	const int rows_per_column = 5;

	gtk_grid_set_row_spacing(GTK_GRID(grid), 2);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 14);
	/* dwie pary kolumn, aby panel szczegółów był niski i mieścił się na ekranie */
	for (i = 0; i < DET_N; i++) {
		int pair = i < rows_per_column ? 0 : 1;
		int row = i < rows_per_column ? i : i - rows_per_column;
		GtkWidget *key = gtk_label_new(detail_keys[i]);
		GtkWidget *value = gtk_label_new("—");

		gtk_label_set_xalign(GTK_LABEL(key), 0.0f);
		add_class(key, "detail-key");
		gtk_label_set_xalign(GTK_LABEL(value), 0.0f);
		gtk_label_set_selectable(GTK_LABEL(value), TRUE);
		gtk_label_set_ellipsize(GTK_LABEL(value), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars(GTK_LABEL(value), 40);
		add_class(value, "detail-value");
		gtk_grid_attach(GTK_GRID(grid), key, pair * 2, row, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), value, pair * 2 + 1, row, 1, 1);
		app->detail_values[i] = value;
	}
}

/* ------------------------------------------------------------------ */
/* preferencja wyglądu (wyłącznie plik użytkownika, bez urządzeń)     */
/* ------------------------------------------------------------------ */

#define PM_CFG_DIR	"openbsd-partition-manager"
#define PM_CFG_FILE	"theme.conf"

/*
 * Ścieżka pliku preferencji motywu:
 *   $XDG_CONFIG_HOME/openbsd-partition-manager/theme.conf
 *   albo ~/.config/openbsd-partition-manager/theme.conf.
 * Zwraca 0, gdy ścieżkę udało się ustalić.
 */
static int
theme_config_path(char *out, size_t outlen)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	int n;

	if (out == NULL || outlen == 0)
		return -1;
	out[0] = '\0';
	if (xdg != NULL && xdg[0] == '/') {
		n = snprintf(out, outlen, "%s/%s/%s", xdg, PM_CFG_DIR,
		    PM_CFG_FILE);
	} else if (home != NULL && home[0] == '/') {
		n = snprintf(out, outlen, "%s/.config/%s/%s", home, PM_CFG_DIR,
		    PM_CFG_FILE);
	} else {
		return -1;
	}
	if (n < 0 || (size_t)n >= outlen) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

/* "jasny"/"light"/"ciemny"/"dark" -> identyfikator motywu; -1 = nieznany. */
static int
theme_parse_name(const char *value)
{
	if (value == NULL)
		return -1;
	if (strcmp(value, "jasny") == 0 || strcmp(value, "light") == 0)
		return PM_THEME_LIGHT;
	if (strcmp(value, "ciemny") == 0 || strcmp(value, "dark") == 0)
		return PM_THEME_DARK;
	return -1;
}

/* Odczyt preferencji. -1 oznacza brak pliku lub niepoprawną zawartość. */
static int
theme_load_preference(void)
{
	char path[PATH_MAX];
	char line[128];
	FILE *fp;
	int result = -1;

	if (theme_config_path(path, sizeof path) != 0)
		return -1;
	fp = fopen(path, "r");
	if (fp == NULL)
		return -1;
	while (fgets(line, sizeof line, fp) != NULL) {
		char *eq, *val, *end;

		eq = strchr(line, '=');
		if (eq == NULL)
			continue;
		*eq++ = '\0';
		if (strcmp(line, "theme") != 0)
			continue;
		val = eq;
		while (*val == ' ' || *val == '\t')
			val++;
		end = val + strlen(val);
		while (end > val && (end[-1] == '\n' || end[-1] == '\r' ||
		    end[-1] == ' ' || end[-1] == '\t'))
			end--;
		*end = '\0';
		result = theme_parse_name(val);
		break;
	}
	(void)fclose(fp);
	return result;
}

/*
 * Zapis preferencji: plik tymczasowy, fflush, atomowa podmiana. Prawa 0600.
 * Zwraca 0 przy sukcesie; porażka zapisu nie jest błędem krytycznym.
 */
static int
theme_save_preference(PmThemeId id)
{
	char path[PATH_MAX], tmp[PATH_MAX], dir[PATH_MAX];
	char *slash;
	FILE *fp;
	int n, ok, fd;

	if (theme_config_path(path, sizeof path) != 0)
		return -1;
	snprintf(dir, sizeof dir, "%s", path);
	slash = strrchr(dir, '/');
	if (slash == NULL)
		return -1;
	*slash = '\0';
	if (mkdir(dir, 0700) == -1 && errno != EEXIST)
		return -1;
	n = snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
	if (n < 0 || (size_t)n >= sizeof tmp)
		return -1;
	fd = mkstemp(tmp);
	if (fd == -1)
		return -1;
	fp = fdopen(fd, "w");
	if (fp == NULL) {
		(void)close(fd);
		(void)unlink(tmp);
		return -1;
	}
	ok = fprintf(fp, "theme=%s\n",
	    id == PM_THEME_LIGHT ? "jasny" : "ciemny") > 0;
	if (ok && fflush(fp) != 0)
		ok = 0;
	if (fclose(fp) != 0)
		ok = 0;
	if (!ok || rename(tmp, path) == -1) {
		(void)unlink(tmp);
		return -1;
	}
	return 0;
}

/*
 * Motyw początkowy: PM_THEME (podgląd i testy), potem zapisana preferencja,
 * na końcu dotychczasowy motyw ciemny.
 */
static PmThemeId
theme_initial(void)
{
	const char *env = getenv("PM_THEME");
	int id;

	if (env != NULL) {
		id = theme_parse_name(env);
		if (id != -1)
			return (PmThemeId)id;
	}
	id = theme_load_preference();
	if (id != -1)
		return (PmThemeId)id;
	return PM_THEME_DARK;
}

/*
 * Zapis preferencji tylko w trybach z prawem zapisu w pledge(2): menedżer,
 * obraz i urządzenie. W --read-only i --demo zapis pomijamy, aby nie
 * rozszerzać obietnic pledge(2).
 */
static int
app_can_save_preference(const PmApp *app)
{
	return app->mode == PM_MODE_MANAGER || app->mode == PM_MODE_IMAGE ||
	    app->mode == PM_MODE_DEVICE;
}

/*
 * Przełącznik wyglądu. Etykieta pokazuje motyw aktualnie używany, a stan
 * przycisku odpowiada motywowi jasnemu.
 */
static void
app_update_theme_button(PmApp *app)
{
	char label[64];

	if (app->theme_btn == NULL)
		return;
	snprintf(label, sizeof label, "Motyw: %s",
	    pm_tr(pm_theme_name(pm_theme_current())));
	gtk_button_set_label(GTK_BUTTON(app->theme_btn), label);
	gtk_widget_set_tooltip_text(app->theme_btn,
	    pm_theme_current() == PM_THEME_LIGHT ?
	    "Włącz ciemny motyw" : "Włącz jasny motyw");
}

/*
 * Zmiana motywu działa natychmiast: podmieniany jest arkusz CSS oraz paleta
 * rysowania mapy. Preferencja jest zapisywana w katalogu konfiguracyjnym
 * użytkownika tylko wtedy, gdy tryb pracy pozwala na zapis.
 */
static void
on_theme_toggled(GtkToggleButton *btn, gpointer data)
{
	PmApp *app = data;
	PmThemeId want = gtk_toggle_button_get_active(btn) ?
	    PM_THEME_LIGHT : PM_THEME_DARK;
	int saved;

	if (want == pm_theme_current()) {
		app_update_theme_button(app);
		return;
	}
	pm_theme_select(want);
	saved = app_can_save_preference(app) ? theme_save_preference(want) : -1;
	if (app->map_widget != NULL)
		gtk_widget_queue_draw(app->map_widget);
	app_update_theme_button(app);
	if (saved == 0)
		app_set_status(app, "Motyw %s — ustawienie zapamiętane",
		    pm_tr(pm_theme_name(want)));
	else
		app_set_status(app,
		    "Motyw %s — ten tryb pracy nie zapisuje konfiguracji",
		    pm_tr(pm_theme_name(want)));
}

static gboolean
language_rebuild_idle(gpointer data)
{
	PmApp *app = data;
	GtkWidget *old_window = app->window;
	PmDisk *selected = app_current_disk(app);
	char keep[PM_NAME_LEN] = "";

	app->language_idle_id = 0;
	if (selected != NULL)
		snprintf(keep, sizeof keep, "%s", selected->name);
	app_cancel_result_dialog(app);
	app_close_queue_window(app);
	g_signal_handler_disconnect(old_window, app->window_destroy_handler);
	gtk_widget_destroy(old_window);
	build_window(app);
	app_update_theme_button(app);
	app_connect_ui(app);
	app_fill_disk_store(app, keep);
	app_update_banner(app);
	app_set_status(app, app_can_save_preference(app) ?
	    "Zmieniono język" :
	    "Zmieniono język — ten tryb nie zapisuje preferencji");
	gtk_widget_show_all(app->window);
	return G_SOURCE_REMOVE;
}

static void
on_language_changed(GtkComboBox *combo, gpointer data)
{
	PmApp *app = data;
	const char *id = gtk_combo_box_get_active_id(combo);
	PmLanguage want = id != NULL && strcmp(id, "pl") == 0 ?
	    PM_LANG_PL : PM_LANG_EN;

	if (want == pm_language() || app->language_idle_id != 0)
		return;
	if (app->plan.count != 0 || app->apply_running || app->detect_running) {
		gtk_combo_box_set_active_id(combo,
		    pm_language() == PM_LANG_PL ? "pl" : "en");
		app_info(app, "Język",
		    "Zakończ bieżącą operację lub wyczyść kolejkę przed zmianą języka.");
		return;
	}
	if (app_can_save_preference(app) && pm_language_save(want) != 0) {
		gtk_combo_box_set_active_id(combo,
		    pm_language() == PM_LANG_PL ? "pl" : "en");
		app_info(app, "Język",
		    "Nie można zapisać ustawienia języka.");
		return;
	}
	pm_language_set(want);
	app->language_idle_id = g_idle_add(language_rebuild_idle, app);
}

static void
build_window(PmApp *app)
{
	GtkWidget *root, *paned, *left_box, *right_box;
	GtkWidget *disk_scroll, *part_scroll, *map_area, *details_grid;
	GtkWidget *banner_box, *status_box;
	GtkWidget *left_card, *map_card, *table_card, *details_card;
	GtkWidget *map_child, *table_child;

	app->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title(GTK_WINDOW(app->window),
	    "Menedżer partycji OpenBSD");
	gtk_window_set_default_size(GTK_WINDOW(app->window), 1200, 730);
	gtk_widget_set_size_request(app->window, 980, 600);
	if (gtk_icon_theme_has_icon(gtk_icon_theme_get_default(),
	    "drive-harddisk"))
		gtk_window_set_icon_name(GTK_WINDOW(app->window),
		    "drive-harddisk");

	app->header = gtk_header_bar_new();
	gtk_header_bar_set_title(GTK_HEADER_BAR(app->header),
	    "Menedżer partycji OpenBSD");
	gtk_header_bar_set_subtitle(GTK_HEADER_BAR(app->header),
	    app->mode == PM_MODE_DEMO ? "Wersja 0.6.2 · tryb demonstracyjny" :
	    app->mode == PM_MODE_IMAGE ? "Wersja 0.6.2 · obraz pliku · operacje" :
	    app->mode == PM_MODE_DEVICE ? "Wersja 0.6.2 · urządzenie · doas" :
	    app->mode == PM_MODE_READONLY ? "Wersja 0.6.2 · podgląd diagnostyczny" :
	    "Wersja 0.6.2 · menedżer partycji · zapis przez doas");
	gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(app->header), TRUE);
	gtk_window_set_titlebar(GTK_WINDOW(app->window), app->header);

	app->refresh_btn = gtk_button_new_with_label("Odśwież");
	add_class(app->refresh_btn, "primary");
	if (gtk_icon_theme_has_icon(gtk_icon_theme_get_default(),
	    "view-refresh-symbolic")) {
		GtkWidget *img = gtk_image_new_from_icon_name(
		    "view-refresh-symbolic", GTK_ICON_SIZE_BUTTON);

		gtk_button_set_image(GTK_BUTTON(app->refresh_btn), img);
		gtk_button_set_always_show_image(GTK_BUTTON(app->refresh_btn),
		    TRUE);
	}
	gtk_widget_set_tooltip_text(app->refresh_btn,
	    "Ponownie odczytuje dane dysków; nie zmienia żadnej tablicy");
	gtk_header_bar_pack_end(GTK_HEADER_BAR(app->header), app->refresh_btn);
	build_ops_menu(app);
	app->ops_btn = gtk_menu_button_new();
	gtk_button_set_label(GTK_BUTTON(app->ops_btn), "Operacje");
	gtk_menu_button_set_popup(GTK_MENU_BUTTON(app->ops_btn),
	    app->ops_menu);
	gtk_widget_set_tooltip_text(app->ops_btn,
	    "Dodaj operacje do kolejki; zapis dopiero po Zastosuj zmiany");
	gtk_header_bar_pack_end(GTK_HEADER_BAR(app->header), app->ops_btn);

	/* przełącznik wyglądu w górnym pasku */
	app->theme_btn = gtk_toggle_button_new_with_label("");
	gtk_widget_set_valign(app->theme_btn, GTK_ALIGN_CENTER);
	add_class(app->theme_btn, "theme-toggle");
	/* Initial state before connecting toggled; recovered from original object. */
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->theme_btn),
	    pm_theme_current() == PM_THEME_LIGHT);
	g_signal_connect(app->theme_btn, "toggled",
	    G_CALLBACK(on_theme_toggled), app);
	gtk_header_bar_pack_start(GTK_HEADER_BAR(app->header), app->theme_btn);

	app->language_combo = gtk_combo_box_text_new();
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(app->language_combo), "en", "EN");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(app->language_combo), "pl", "PL");
	gtk_combo_box_set_active_id(GTK_COMBO_BOX(app->language_combo),
	    pm_language() == PM_LANG_PL ? "pl" : "en");
	gtk_widget_set_tooltip_text(app->language_combo, "Język");
	g_signal_connect(app->language_combo, "changed",
	    G_CALLBACK(on_language_changed), app);
	gtk_header_bar_pack_start(GTK_HEADER_BAR(app->header), app->language_combo);

	root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_container_add(GTK_CONTAINER(app->window), root);

	banner_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	add_class(banner_box, "banner");
	add_class(banner_box, "info");
	app->banner = banner_box;
	app->banner_label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(app->banner_label), 0.0f);
	gtk_label_set_line_wrap(GTK_LABEL(app->banner_label), TRUE);
	gtk_box_pack_start(GTK_BOX(banner_box), app->banner_label, TRUE, TRUE, 0);

	paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_paned_set_position(GTK_PANED(paned), 268);
	gtk_box_pack_start(GTK_BOX(root), paned, TRUE, TRUE, 0);

	/* lewa kolumna: lista dysków */
	left_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_size_request(left_box, 250, -1);
	gtk_widget_set_margin_start(left_box, 8);
	gtk_widget_set_margin_top(left_box, 8);
	gtk_widget_set_margin_bottom(left_box, 8);
	build_disk_view(app);
	disk_scroll = make_scrolled(app->disk_view);
	left_card = make_card("Dyski fizyczne", disk_scroll, NULL, TRUE);
	gtk_box_pack_start(GTK_BOX(left_box), left_card, TRUE, TRUE, 0);
	gtk_paned_pack1(GTK_PANED(paned), left_box, FALSE, FALSE);

	/* prawa kolumna */
	right_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_margin_start(right_box, 8);
	gtk_widget_set_margin_end(right_box, 8);
	gtk_widget_set_margin_top(right_box, 8);
	gtk_widget_set_margin_bottom(right_box, 8);
	gtk_box_pack_start(GTK_BOX(right_box), banner_box, FALSE, FALSE, 0);

	/* pasek planu: wyraźne oddzielenie "dodaj do kolejki" od "zastosuj" */
	app->plan_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	add_class(app->plan_bar, "planbar");
	app->plan_label = gtk_label_new("Plan zmian: 0 operacji");
	gtk_label_set_xalign(GTK_LABEL(app->plan_label), 0.0f);
	gtk_label_set_line_wrap(GTK_LABEL(app->plan_label), TRUE);
	gtk_box_pack_start(GTK_BOX(app->plan_bar), app->plan_label, TRUE,
	    TRUE, 0);
	app->plan_undo_btn = gtk_button_new_with_label("Cofnij ostatnią");
	gtk_widget_set_tooltip_text(app->plan_undo_btn,
	    "Usuwa ostatnią operację z kolejki; dysk nie jest zmieniany");
	g_signal_connect(app->plan_undo_btn, "clicked",
	    G_CALLBACK(on_plan_undo_clicked), app);
	gtk_box_pack_start(GTK_BOX(app->plan_bar), app->plan_undo_btn,
	    FALSE, FALSE, 0);
	app->plan_clear_btn = gtk_button_new_with_label("Wyczyść");
	gtk_widget_set_tooltip_text(app->plan_clear_btn,
	    "Czyści całą kolejkę bez wykonywania operacji");
	g_signal_connect(app->plan_clear_btn, "clicked",
	    G_CALLBACK(on_plan_clear_clicked), app);
	gtk_box_pack_start(GTK_BOX(app->plan_bar), app->plan_clear_btn,
	    FALSE, FALSE, 0);
	app->plan_apply_btn = gtk_button_new_with_label("Zastosuj zmiany");
	add_class(app->plan_apply_btn, "primary");
	gtk_widget_set_tooltip_text(app->plan_apply_btn,
	    "Wykonuje całą kolejkę po walidacji i autoryzacji doas");
	g_signal_connect(app->plan_apply_btn, "clicked",
	    G_CALLBACK(on_plan_apply_clicked), app);
	gtk_box_pack_start(GTK_BOX(app->plan_bar), app->plan_apply_btn,
	    FALSE, FALSE, 0);
	gtk_widget_set_no_show_all(app->plan_bar, TRUE);
	gtk_box_pack_start(GTK_BOX(right_box), app->plan_bar, FALSE, FALSE, 0);

	gtk_paned_pack2(GTK_PANED(paned), right_box, TRUE, FALSE);

	/* karta mapy */
	map_area = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	app->map = pm_map_new();
	app->map_widget = pm_map_widget(app->map);
	gtk_box_pack_start(GTK_BOX(map_area), app->map_widget, FALSE, FALSE, 0);
	app->map_caption = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(app->map_caption), 0.0f);
	gtk_label_set_line_wrap(GTK_LABEL(app->map_caption), TRUE);
	add_class(app->map_caption, "caption");
	gtk_box_pack_start(GTK_BOX(map_area), app->map_caption, FALSE, FALSE, 0);
	app->legend_box = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(app->legend_box),
	    GTK_SELECTION_NONE);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(app->legend_box), 14);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(app->legend_box), 2);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(app->legend_box),
	    8);
	gtk_box_pack_start(GTK_BOX(map_area), app->legend_box, FALSE, FALSE, 0);
	app->disk_note = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(app->disk_note), 0.0f);
	gtk_label_set_line_wrap(GTK_LABEL(app->disk_note), TRUE);
	gtk_label_set_lines(GTK_LABEL(app->disk_note), 3);
	gtk_label_set_ellipsize(GTK_LABEL(app->disk_note), PANGO_ELLIPSIZE_END);
	gtk_widget_set_no_show_all(app->disk_note, TRUE);
	add_class(app->disk_note, "note");
	gtk_box_pack_start(GTK_BOX(map_area), app->disk_note, FALSE, FALSE, 0);
	map_child = map_area;
	map_card = make_card("Mapa partycji", map_child, &app->map_title,
	    FALSE);
	gtk_box_pack_start(GTK_BOX(right_box), map_card, FALSE, FALSE, 0);

	/* karta tabeli */
	build_part_view(app);
	part_scroll = make_scrolled(app->part_view);
	gtk_widget_set_size_request(part_scroll, -1, 120);
	table_child = part_scroll;
	table_card = make_card("Partycje", table_child, &app->table_title, TRUE);
	gtk_box_pack_start(GTK_BOX(right_box), table_card, TRUE, TRUE, 0);

	/* karta szczegółów */
	details_grid = gtk_grid_new();
	build_details(app, details_grid);
	details_card = make_card("Szczegóły", details_grid,
	    &app->details_title, FALSE);
	gtk_box_pack_start(GTK_BOX(right_box), details_card, FALSE, FALSE, 0);

	/* pasek stanu */
	status_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	add_class(status_box, "statusbar");
	app->statusbar = gtk_statusbar_new();
	app->status_ctx = gtk_statusbar_get_context_id(
	    GTK_STATUSBAR(app->statusbar), "pm");
	gtk_box_pack_start(GTK_BOX(status_box), app->statusbar, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(root), status_box, FALSE, FALSE, 0);

	app->window_destroy_handler = g_signal_connect(app->window, "destroy",
	    G_CALLBACK(gtk_main_quit), NULL);
}

/* ------------------------------------------------------------------ */
/* dane                                                               */
/* ------------------------------------------------------------------ */

static void
app_set_status(PmApp *app, const char *fmt, ...)
{
	va_list ap;
	char buf[PM_TEXT_LEN];

	va_start(ap, fmt);
	(void)vsnprintf(buf, sizeof buf, pm_tr(fmt), ap);
	va_end(ap);
	char *display = pm_tr_message(buf);
	snprintf(app->status_text, sizeof app->status_text, "%s", display);
	if (app->statusbar != NULL) {
		gtk_statusbar_pop(GTK_STATUSBAR(app->statusbar), app->status_ctx);
		gtk_statusbar_push(GTK_STATUSBAR(app->statusbar), app->status_ctx,
		    display);
	}
	g_free(display);
}

static void
app_fill_disk_store(PmApp *app, const char *keep)
{
	GtkTreeIter iter;
	GtkTreeSelection *sel;
	GtkTreePath *path;
	size_t i;
	int select_index = 0, found = 0;

	gtk_list_store_clear(app->disk_store);
	for (i = 0; i < app->disks.count; i++) {
		const PmDisk *d = &app->disks.disks[i];
		char size[64], scheme[64], tip[512];

		format_value(d->size, d->size_known, size, sizeof size);
		snprintf(scheme, sizeof scheme, "%s",
		    d->size_known ? pm_tr(pm_scheme_name(d->scheme)) : "?");
		snprintf(tip, sizeof tip, "%s · %s · %s%s%s", d->name,
		    d->model[0] ? d->model : pm_tr("model nieznany"), size,
		    d->has_disklabel ? " · disklabel" : "",
		    d->note[0] ? "\n" : "");
		if (d->note[0]) {
			char *display_note = pm_tr_message(d->note);
			strlcat(tip, display_note, sizeof tip);
			g_free(display_note);
		}
		gtk_list_store_append(app->disk_store, &iter);
		gtk_list_store_set(app->disk_store, &iter,
		    DCOL_NAME, d->name,
		    DCOL_SIZE, size,
		    DCOL_SCHEME, scheme,
		    DCOL_INDEX, (int)i,
		    DCOL_TOOLTIP, tip,
		    -1);
		if (keep != NULL && keep[0] != '\0' &&
		    strcmp(keep, d->name) == 0 && !found) {
			select_index = (int)i;
			found = 1;
		}
	}
	sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->disk_view));
	if (app->disks.count == 0) {
		gtk_tree_selection_unselect_all(sel);
		app_select_disk(app, -1);
		return;
	}
	path = gtk_tree_path_new_from_indices(select_index, -1);
	gtk_tree_selection_select_path(sel, path);
	gtk_tree_path_free(path);
	app_select_disk(app, select_index);
}

static void
app_fill_part_store(PmApp *app, const PmDisk *disk)
{
	GtkTreeIter iter, child;
	size_t i, j;
	char tip[1024];

	gtk_tree_store_clear(app->part_store);
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		char start[64], end[64], size[64], flags[PM_TEXT_LEN] = "";
		uint64_t endv = 0;
		int end_known = p->start_known && p->size_known &&
		    p->size <= UINT64_MAX - p->start;

		if (end_known)
			endv = p->start + p->size;
		format_value(p->start, p->start_known, start, sizeof start);
		format_value(endv, end_known, end, sizeof end);
		format_value(p->size, p->size_known, size, sizeof size);
		if (p->bootable)
			strlcat(flags, "bootable", sizeof flags);
		if (p->has_label) {
			if (flags[0] != '\0')
				strlcat(flags, ", ", sizeof flags);
			strlcat(flags, pm_tr("zawiera disklabel"), sizeof flags);
		}
		if (p->from_mount) {
			if (flags[0] != '\0')
				strlcat(flags, ", ", sizeof flags);
			strlcat(flags, pm_tr("z mountu"), sizeof flags);
		}
		snprintf(tip, sizeof tip, "%s · %s · %s · rozmiar: %s%s%s",
		    p->id, p->type[0] ? pm_tr(p->type) : "—",
		    pm_kind_name(p->kind), size,
		    p->mount[0] ? " · " : "", p->mount);
		gtk_tree_store_append(app->part_store, &iter, NULL);
		gtk_tree_store_set(app->part_store, &iter,
		    PCOL_ID, p->id,
		    PCOL_TYPE, p->type[0] ? pm_tr(p->type) : "—",
		    PCOL_START, start,
		    PCOL_END, end,
		    PCOL_SIZE, size,
		    PCOL_FS, pm_tr(pm_partition_fs_display(p)),
		    PCOL_MOUNT, p->mount[0] ? p->mount : "—",
		    PCOL_KIND, pm_kind_name(p->kind),
		    PCOL_FLAGS, flags[0] ? flags : "—",
		    PCOL_TOOLTIP, tip,
		    -1);
		for (j = 0; j < p->child_count; j++) {
			const PmPartition *c = &p->children[j];
			char cstart[64], cend[64], csize[64];
			char cflags[PM_TEXT_LEN] = "";
			uint64_t cendv = 0;

			if (c->from_mount)
				continue;
			int cend_known = c->start_known && c->size_known &&
			    c->size <= UINT64_MAX - c->start;

			if (cend_known)
				cendv = c->start + c->size;
			format_value(c->start, c->start_known, cstart,
			    sizeof cstart);
			format_value(cendv, cend_known, cend, sizeof cend);
			format_value(c->size, c->size_known, csize,
			    sizeof csize);
			if (c->from_mount)
				strlcat(cflags, pm_tr("z mountu"), sizeof cflags);
			snprintf(tip, sizeof tip, "%s · %s · %s · rozmiar: %s%s%s",
			    c->id, c->type[0] ? pm_tr(c->type) : "—",
			    pm_kind_name(c->kind), csize,
			    c->mount[0] ? " · " : "", c->mount);
			gtk_tree_store_append(app->part_store, &child, &iter);
			gtk_tree_store_set(app->part_store, &child,
			    PCOL_ID, c->id,
			    PCOL_TYPE, c->type[0] ? pm_tr(c->type) : "—",
			    PCOL_START, cstart,
			    PCOL_END, cend,
			    PCOL_SIZE, csize,
			    PCOL_FS, pm_tr(pm_partition_fs_display(c)),
			    PCOL_MOUNT, c->mount[0] ? c->mount : "—",
			    PCOL_KIND, pm_kind_name(c->kind),
			    PCOL_FLAGS, cflags[0] ? cflags : "—",
			    PCOL_TOOLTIP, tip,
			    -1);
		}
	}
	gtk_tree_view_expand_all(GTK_TREE_VIEW(app->part_view));
}

static void
app_update_details_disk(PmApp *app, const PmDisk *d)
{
	char size[64], type[PM_TEXT_LEN], flags[PM_TEXT_LEN];

	format_value(d->size, d->size_known, size, sizeof size);
	if (d->model[0] != '\0')
		snprintf(type, sizeof type, "%s (%s)", pm_tr(d->model), pm_tr(d->bus));
	else
		snprintf(type, sizeof type, "%s", d->bus);
	snprintf(flags, sizeof flags, "%s · %zu partycji", d->dev,
	    pm_partition_total(d));
	if (d->duid[0] != '\0') {
		strlcat(flags, " · DUID: ", sizeof flags);
		strlcat(flags, d->duid, sizeof flags);
	}
	if (d->label[0] != '\0') {
		strlcat(flags, pm_tr(" · etykieta: "), sizeof flags);
		strlcat(flags, d->label, sizeof flags);
	}
	set_detail(app, DET_OBJECT, d->virtual_disk ? "Dysk wirtualny"
	    : "Dysk fizyczny");
	set_detail(app, DET_ID, d->name);
	set_detail(app, DET_TYPE, type);
	set_detail(app, DET_SCHEME, pm_tr(pm_scheme_name(d->scheme)));
	set_detail(app, DET_START, "0");
	set_detail(app, DET_END, size);
	set_detail(app, DET_SIZE, size);
	set_detail(app, DET_FS, "—");
	set_detail(app, DET_MOUNT, d->mounts[0] ? d->mounts : "—");
	set_detail(app, DET_FLAGS, flags);
	set_title_text(app->details_title, "Szczegóły", d->name);
}

static void
app_update_details_part(PmApp *app, GtkTreeModel *model,
    GtkTreeIter *iter)
{
	gchar *id = NULL, *type = NULL, *start = NULL, *end = NULL;
	gchar *size = NULL, *fs = NULL, *mount = NULL, *kind = NULL;
	gchar *flags = NULL;
	char flags2[PM_TEXT_LEN];

	gtk_tree_model_get(model, iter,
	    PCOL_ID, &id, PCOL_TYPE, &type, PCOL_START, &start,
	    PCOL_END, &end, PCOL_SIZE, &size, PCOL_FS, &fs,
	    PCOL_MOUNT, &mount, PCOL_KIND, &kind, PCOL_FLAGS, &flags, -1);
	set_detail(app, DET_OBJECT, kind != NULL && strcmp(kind, "disklabel") == 0
	    ? "Partycja disklabel" : "Partycja GPT/MBR");
	set_detail(app, DET_ID, id);
	set_detail(app, DET_TYPE, type);
	set_detail(app, DET_SCHEME, kind);
	set_detail(app, DET_START, start);
	set_detail(app, DET_END, end);
	set_detail(app, DET_SIZE, size);
	set_detail(app, DET_FS, fs);
	set_detail(app, DET_MOUNT, mount);
	snprintf(flags2, sizeof flags2, "%s", flags != NULL ? flags : "—");
	set_detail(app, DET_FLAGS, flags2);
	set_title_text(app->details_title, "Szczegóły", id);
	g_free(id);
	g_free(type);
	g_free(start);
	g_free(end);
	g_free(size);
	g_free(fs);
	g_free(mount);
	g_free(kind);
	g_free(flags);
}

static void
legend_add(PmApp *app, const char *seen[], int *nseen, const char *cat)
{
	double r, g, b;
	char *markup, *esc;
	GtkWidget *lbl;
	int k;

	for (k = 0; k < *nseen; k++) {
		if (strcmp(seen[k], cat) == 0)
			return;
	}
	if (*nseen >= 24)
		return;
	seen[(*nseen)++] = cat;
	pm_category_color(cat, &r, &g, &b);
	esc = g_markup_escape_text(pm_tr(cat), -1);
	markup = g_strdup_printf(
	    "<span foreground='#%02x%02x%02x'>■</span>"
	    " <span size='small'>%s</span>",
	    (unsigned)(r * 255), (unsigned)(g * 255), (unsigned)(b * 255), esc);
	lbl = gtk_label_new(NULL);
	gtk_label_set_markup(GTK_LABEL(lbl), markup);
	gtk_widget_set_valign(lbl, GTK_ALIGN_CENTER);
	gtk_flow_box_insert(GTK_FLOW_BOX(app->legend_box), lbl, -1);
	g_free(markup);
	g_free(esc);
}

static void
app_update_legend(PmApp *app, const PmDisk *disk)
{
	GList *children, *l;
	const char *seen[24];
	int nseen = 0;
	size_t i, j;

	children = gtk_container_get_children(GTK_CONTAINER(app->legend_box));
	for (l = children; l != NULL; l = l->next)
		gtk_widget_destroy(GTK_WIDGET(l->data));
	g_list_free(children);
	if (disk == NULL)
		return;
	for (i = 0; i < disk->part_count; i++) {
		if (!disk->parts[i].from_mount)
			legend_add(app, seen, &nseen,
			    pm_part_category(&disk->parts[i]));
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (!disk->parts[i].children[j].from_mount)
				legend_add(app, seen, &nseen,
				    pm_part_category(
				    &disk->parts[i].children[j]));
		}
	}
	gtk_widget_show_all(app->legend_box);
}

static void
app_update_caption(PmApp *app, const PmDisk *disk)
{
	char caption[PM_NOTE_LEN];
	uint64_t used = 0;
	size_t i;

	if (disk == NULL) {
		gtk_label_set_text(GTK_LABEL(app->map_caption),
		    "Brak wybranego dysku.");
		return;
	}
	if (disk->part_count == 0) {
		if (strstr(disk->note, "Brak dostępu") != NULL ||
		    strstr(disk->note, "Brak rzeczywistej tablicy") != NULL)
			snprintf(caption, sizeof caption,
			    "Brak rzeczywistej tablicy partycji — pokazano "
			    "tylko rozmiar dysku i punkty montowania.");
		else
			snprintf(caption, sizeof caption,
			    "Tablica partycji nie zawiera wpisów.");
		gtk_label_set_text(GTK_LABEL(app->map_caption), caption);
		return;
	}
	if (!disk->size_known) {
		snprintf(caption, sizeof caption,
		    "Rozmiar dysku nieznany — brak wiarygodnej skali.");
	} else if (disk_is_absolute(disk)) {
		int has_outer = 0;

		for (i = 0; i < disk->part_count; i++) {
			const PmPartition *p = &disk->parts[i];

			if (p->kind != PM_KIND_LABEL && p->size_known) {
				has_outer = 1;
				if (p->size <= UINT64_MAX - used)
					used += p->size;
			}
		}
		if (!has_outer) {
			/* np. nośnik ISO9660 bez tablicy partycji */
			for (i = 0; i < disk->part_count; i++) {
				const PmPartition *p = &disk->parts[i];

				if (p->size_known &&
				    p->size <= UINT64_MAX - used)
					used += p->size;
			}
		}
		{
			char total[64], freebuf[64];

			pm_human_size(disk->size, total, sizeof total);
			pm_human_size(disk->size > used ? disk->size - used : 0,
			    freebuf, sizeof freebuf);
			if (has_outer)
				snprintf(caption, sizeof caption,
				    "Skala: 0 – %s · poza kontenerami: %s\nKreskowanie: wolne miejsce dostępne dla Utwórz (po wyrównaniu i rezerwie na metadane).",
				    total, freebuf);
			else
				snprintf(caption, sizeof caption,
				    "Skala: 0 – %s · cały nośnik bez tablicy "
				    "partycji", total);
		}
	} else {
		snprintf(caption, sizeof caption,
		    "Położenie partycji nieznane (brak dostępu do disklabel) — "
		    "pasek pokazuje wyłącznie proporcje rozmiarów.");
	}
	gtk_label_set_text(GTK_LABEL(app->map_caption), caption);
	if (disk->note[0] != '\0') {
		gtk_label_set_text(GTK_LABEL(app->disk_note), disk->note);
		gtk_widget_show(app->disk_note);
	} else {
		gtk_widget_hide(app->disk_note);
	}
}

static void
app_select_disk(PmApp *app, int idx)
{
	const PmDisk *disk = NULL;
	char title[PM_TEXT_LEN];

	if (idx < 0 || (size_t)idx >= app->disks.count) {
		app->current = -1;
		if (app->view_valid) {
			pm_disk_free(&app->view);
			app->view_valid = 0;
		}
		pm_map_set_disk(app->map, NULL);
		gtk_tree_store_clear(app->part_store);
		set_title_text(app->map_title, "Mapa partycji", NULL);
		set_title_text(app->table_title, "Partycje", NULL);
		gtk_label_set_text(GTK_LABEL(app->map_caption),
		    "Brak wybranego dysku.");
		gtk_widget_hide(app->disk_note);
		app_update_legend(app, NULL);
		{
			int i;

			for (i = 0; i < DET_N; i++)
				set_detail(app, i, "—");
		}
		set_title_text(app->details_title, "Szczegóły", NULL);
		return;
	}
	if (idx != app->current && app->plan.count > 0) {
		pm_plan_clear(&app->plan);
		app_set_status(app,
		    "Zmieniono dysk — kolejka operacji została wyczyszczona.");
	}
	app->current = idx;
	app->has_selected_free = 0;
	app->selected_free_parent[0] = '\0';
	app_rebuild_view(app);
	disk = app_display_disk(app);
	if (disk == NULL)
		return;
	pm_map_set_disk(app->map, disk);
	app_fill_part_store(app, disk);
	app_update_legend(app, disk);
	app_update_caption(app, disk);
	app_update_details_disk(app, disk);
	snprintf(title, sizeof title, "%s · %zu pozycji%s", disk->name,
	    pm_partition_total(disk),
	    app->plan.count > 0 ? " · PODGLĄD PO PLANIE" : "");
	set_title_text(app->map_title,
	    app->plan.count > 0 ? "Mapa partycji (po planie)" :
	    "Mapa partycji", disk->name);
	set_title_text(app->table_title,
	    app->plan.count > 0 ? "Partycje (po planie)" : "Partycje",
	    title);
}

static void
app_update_banner(PmApp *app)
{
	GtkStyleContext *ctx;
	const char *cls = "info";
	char *escaped_note = NULL, *escaped_err = NULL, *markup;
	char *display_note = pm_tr_message(app->disks.note);
	int denied = 0;
	int any_writable = 0;
	size_t i;

	ctx = gtk_widget_get_style_context(app->banner);
	gtk_style_context_remove_class(ctx, "info");
	gtk_style_context_remove_class(ctx, "warn");
	gtk_style_context_remove_class(ctx, "error");
	for (i = 0; i < app->disks.count; i++) {
		if (strstr(app->disks.disks[i].note, "Brak dostępu") != NULL ||
		    strstr(app->disks.disks[i].note, "Permission denied") != NULL)
			denied = 1;
		if (app->disks.disks[i].write_allowed)
			any_writable = 1;
	}
	if (app->mode == PM_MODE_DEVICE) {
		char *dev = g_markup_escape_text(app->device_name, -1);

		if (denied)
			cls = "warn";
		markup = g_markup_printf_escaped(
		    "<b>Urządzenie: %s</b>  Pełny menedżer: zaplanuj zmiany "
		    "w kolejce, a następnie użyj „Zastosuj zmiany”. Zapis "
		    "wykonuje pm-device-backend po autoryzacji doas w oknie "
		    "OPENParted; hasło jest przekazywane przez PTY.%s%s",
		    dev, display_note[0] ? "\n" : "",
		    display_note);
		g_free(dev);
	} else if (app->mode == PM_MODE_IMAGE) {
		char *path = g_markup_escape_text(app->image_path, -1);

		if (denied)
			cls = "warn";
		markup = g_markup_printf_escaped(
		    "<b>Tryb obrazu</b>  %s\n"
		    "<span size='small'>Operacje są zapisywane atomowo do "
		    "pliku obrazu (kopia robocza + weryfikacja ponownym "
		    "odczytem). Urządzenia fizyczne nie są używane.</span>",
		    path);
		g_free(path);
	} else if (app->mode == PM_MODE_DEMO) {
		markup = g_markup_printf_escaped(
		    "<b>Tryb demonstracyjny</b>  Dane są przykładowe i nie "
		    "pochodzą z tego komputera. Program nie odczytuje ani nie "
		    "modyfikuje dysków.%s%s",
		    display_note[0] ? "\n" : "",
		    display_note);
	} else if (app->mode == PM_MODE_READONLY) {
		escaped_note = g_markup_escape_text(display_note, -1);
		cls = "warn";
		markup = g_markup_printf_escaped(
		    "<b>Podgląd diagnostyczny</b>  Operacje są wyłączone. "
		    "Uruchom program bez --read-only, aby zarządzać "
		    "partycjami.%s%s",
		    escaped_note[0] ? "\n" : "", escaped_note);
		g_free(escaped_note);
	} else {
		escaped_note = g_markup_escape_text(display_note, -1);
		if (denied && !any_writable)
			cls = "warn";
		markup = g_markup_printf_escaped(
		    "<b>Menedżer partycji</b>  %s\n"
		    "<span size='small'>Zaplanuj operacje w kolejce, sprawdź "
		    "podgląd przed/po, a następnie użyj „Zastosuj zmiany”. "
		    "Zapis na fizycznym dysku wykonuje uprzywilejowany backend "
		    "po autoryzacji doas.</span>%s%s",
		    denied && !any_writable ?
		    pm_tr("Żaden dysk nie ma kompletnego odczytu — operacje "
		    "pozostają zablokowane.")
		    : denied ?
		    pm_tr("Niektóre dyski mają niepełny odczyt — dla nich "
		    "operacje są zablokowane, pozostałe działają.")
		    : pm_tr("Wszystkie operacje są dostępne po zatwierdzeniu "
		    "kolejki."),
		    escaped_note[0] ? "\n" : "", escaped_note);
		g_free(escaped_note);
	}
	if (app->last_error[0] != '\0') {
		cls = "error";
		char *display_err = pm_tr_message(app->last_error);
		escaped_err = g_markup_escape_text(display_err, -1);
		g_free(display_err);
		{
			char *with_err = g_strdup_printf(
			    "<b>Błąd wykrywania</b>  %s\n<span size='small'>%s</span>",
			    escaped_err, markup);

			g_free(markup);
			markup = with_err;
		}
		g_free(escaped_err);
	}
	gtk_style_context_add_class(ctx, cls);
	gtk_label_set_markup(GTK_LABEL(app->banner_label), markup);
	g_free(markup);
	g_free(display_note);
}

struct DetectJob {
	PmApp *app;
	PmMode mode;
	char image_path[PM_TEXT_LEN * 2];
	char device_name[PM_NAME_LEN];
	char keep[PM_NAME_LEN];
	char target[PM_NAME_LEN];
	PmDiskList disks;
	char err[PM_NOTE_LEN];
	int count;
	int manual;
	guint idle_id;
};

static void app_load_data(PmApp *app, const char *target, int manual);

static gboolean
detect_done(gpointer data)
{
	struct DetectJob *job = data;
	PmApp *app = job->app;
	PmDisk *target = NULL;

	g_thread_unref(app->detect_thread);
	app->detect_thread = NULL;
	app->detect_job = NULL;
	app->detect_running = FALSE;
	app->last_error[0] = '\0';

	if (job->target[0] != '\0') {
		if (job->count == 1 && job->disks.count == 1)
			target = pm_disklist_find(&app->disks, job->target);
		if (target == NULL) {
			pm_disklist_clear(&job->disks);
			g_free(job);
			app_load_data(app, NULL, 0);
			return G_SOURCE_REMOVE;
		}
		pm_disk_free(target);
		*target = job->disks.disks[0];
		memset(&job->disks.disks[0], 0, sizeof job->disks.disks[0]);
		job->disks.count = 0;
	} else {
		pm_disklist_clear(&app->disks);
		app->disks = job->disks;
		pm_disklist_init(&job->disks);
	}
	if (job->err[0] != '\0')
		snprintf(app->last_error, sizeof app->last_error, "%s", job->err);
	if (app->mode == PM_MODE_IMAGE) {
		pm_backend_caps_probe(&app->caps);
		app->caps.image_backend = 1;
	}

	app->loading = TRUE;
	app_fill_disk_store(app, job->keep);
	app->loading = FALSE;
	app_update_banner(app);
	app_update_queue_window(app);
	app_update_ops_sensitivity(app);
	app_update_plan_bar(app);
	gtk_widget_set_sensitive(app->refresh_btn, TRUE);

	if (job->manual) {
		time_t now = time(NULL);
		struct tm tmv;
		char stamp[32] = "";

		if (localtime_r(&now, &tmv) != NULL)
			strftime(stamp, sizeof stamp, "%H:%M:%S", &tmv);
		if (app->mode == PM_MODE_READONLY)
			app_set_status(app,
			    "Odświeżono o %s (podgląd diagnostyczny).",
			    stamp[0] ? stamp : "—");
		else
			app_set_status(app,
			    "Odświeżono o %s. Kolejka wyczyszczona; dane odczytane "
			    "ponownie.", stamp[0] ? stamp : "—");
	} else if (job->target[0] == '\0') {
		if (app->mode == PM_MODE_IMAGE)
			app_set_status(app,
			    "Obraz %s: %zu dysk(ów). Operacje zapisywane atomowo.",
			    app->image_path, app->disks.count);
		else if (app->mode == PM_MODE_DEVICE)
			app_set_status(app,
			    "Urządzenie %s: odczyt %zu dysk(ów). Zapis przez doas.",
			    app->device_name, app->disks.count);
		else if (app->mode == PM_MODE_READONLY)
			app_set_status(app,
			    "Podgląd diagnostyczny: %zu dysk(ów), operacje "
			    "wyłączone.", app->disks.count);
		else
			app_set_status(app,
			    "Gotowe. %zu dysk(ów). Planuj zmiany w kolejce, potem "
			    "„Zastosuj zmiany” (doas).", app->disks.count);
	}
	pm_disklist_clear(&job->disks);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer
detect_dispatch(gpointer data)
{
	struct DetectJob *job = data;

	pm_disklist_init(&job->disks);
	if (job->mode == PM_MODE_IMAGE) {
		job->count = pm_image_load(job->image_path, &job->disks,
		    job->err, sizeof job->err);
	} else if (job->mode == PM_MODE_DEVICE || job->target[0] != '\0') {
		job->count = pm_detect_device(job->target[0] ? job->target :
		    job->device_name, &job->disks, job->err, sizeof job->err);
	} else if (job->mode == PM_MODE_DEMO) {
		job->count = pm_detect_demo(&job->disks);
		if (job->count < 0)
			snprintf(job->err, sizeof job->err,
			    "Nie udało się przygotować danych demonstracyjnych.");
	} else {
		job->count = pm_detect_real(&job->disks, job->err,
		    sizeof job->err);
	}
	job->idle_id = g_idle_add(detect_done, job);
	return NULL;
}

static void
app_load_data(PmApp *app, const char *target, int manual)
{
	struct DetectJob *job;

	if (app == NULL || app->detect_running)
		return;
	job = g_new0(struct DetectJob, 1);
	job->app = app;
	job->mode = app->mode;
	job->manual = manual;
	snprintf(job->image_path, sizeof job->image_path, "%s", app->image_path);
	snprintf(job->device_name, sizeof job->device_name, "%s", app->device_name);
	if (target != NULL)
		snprintf(job->target, sizeof job->target, "%s", target);
	if (app->current >= 0 && (size_t)app->current < app->disks.count)
		snprintf(job->keep, sizeof job->keep, "%s",
		    app->disks.disks[app->current].name);
	app->last_error[0] = '\0';
	if (app->mode == PM_MODE_IMAGE || app->mode == PM_MODE_DEVICE ||
	    app->mode == PM_MODE_MANAGER)
		pm_plan_clear(&app->plan);
	app->detect_running = TRUE;
	app->detect_job = job;
	gtk_widget_set_sensitive(app->refresh_btn, FALSE);
	app_update_ops_sensitivity(app);
	app_update_plan_bar(app);
	app_set_status(app, "Wykrywanie urządzeń…");
	app->detect_thread = g_thread_new("pm-detect", detect_dispatch, job);
}

void
pm_app_load_data(PmApp *app)
{
	app_load_data(app, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* sygnały                                                            */
/* ------------------------------------------------------------------ */

static gboolean
find_iter_by_id(GtkTreeModel *model, GtkTreeIter *out, const char *id)
{
	GtkTreeIter iter;
	gboolean ok = gtk_tree_model_get_iter_first(model, &iter);

	while (ok) {
		gchar *value = NULL;
		GtkTreeIter child;
		gboolean child_ok;

		gtk_tree_model_get(model, &iter, PCOL_ID, &value, -1);
		if (value != NULL && strcmp(value, id) == 0) {
			*out = iter;
			g_free(value);
			return TRUE;
		}
		g_free(value);
		child_ok = gtk_tree_model_iter_children(model, &child, &iter);
		while (child_ok) {
			gchar *cvalue = NULL;

			gtk_tree_model_get(model, &child, PCOL_ID, &cvalue, -1);
			if (cvalue != NULL && strcmp(cvalue, id) == 0) {
				*out = child;
				g_free(cvalue);
				return TRUE;
			}
			g_free(cvalue);
			child_ok = gtk_tree_model_iter_next(model, &child);
		}
		ok = gtk_tree_model_iter_next(model, &iter);
	}
	return FALSE;
}

static void
on_map_select(const char *id, gpointer user_data)
{
	PmApp *app = user_data;
	GtkTreeIter iter;
	GtkTreePath *path;
	GtkTreeSelection *sel;

	if (id == NULL)
		return;
	if (strncmp(id, "FREE:", 5) == 0) {
		char human[64], msg[256];
		pm_map_set_selected(app->map, id);
		if (pm_map_get_selected_free(app->map, &app->selected_free,
		    app->selected_free_parent, sizeof app->selected_free_parent) == 0) {
			app->has_selected_free = 1;
			sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->part_view));
			gtk_tree_selection_unselect_all(sel);
			pm_map_set_selected(app->map, id);
			{
				PmDisk *dd = app_display_disk(app);
				char acts[512] = "";
				if (dd != NULL && pm_free_region_actions_translated(dd,
				    &app->selected_free, app->selected_free_parent,
				    acts, sizeof acts, pm_tr) == 0 && acts[0] != '\0') {
					app_set_status(app, "%s", acts);
				} else {
					pm_human_iec(app->selected_free.size_bytes, human, sizeof human);
					snprintf(msg, sizeof msg,
					    "Zaznaczono wolne miejsce: %s (LBA %llu..%llu%s%s) — kliknij Utwórz",
					    human, (unsigned long long)app->selected_free.start_lba,
					    (unsigned long long)(app->selected_free.start_lba +
					    app->selected_free.size_lba - 1),
					    app->selected_free_parent[0] ? ", wewnątrz " : "",
					    app->selected_free_parent);
					app_set_status(app, "%s", pm_tr(msg));
				}
			}
			app_update_ops_sensitivity(app);
		}
		return;
	}
	app->has_selected_free = 0;
	if (!find_iter_by_id(GTK_TREE_MODEL(app->part_store), &iter, id))
		return;
	path = gtk_tree_model_get_path(GTK_TREE_MODEL(app->part_store), &iter);
	sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->part_view));
	gtk_tree_selection_select_path(sel, path);
	gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(app->part_view), path, NULL,
	    FALSE, 0, 0);
	gtk_tree_path_free(path);
}

static void
on_disk_selection_changed(GtkTreeSelection *sel, gpointer user_data)
{
	PmApp *app = user_data;
	GtkTreeModel *model;
	GtkTreeIter iter;
	int idx = -1;
	int cleared = 0;

	if (app->loading)
		return;
	if (!gtk_tree_selection_get_selected(sel, &model, &iter))
		return;
	gtk_tree_model_get(model, &iter, DCOL_INDEX, &idx, -1);
	if (idx >= 0) {
		if (idx != app->current && app->plan.count > 0) {
			pm_plan_clear(&app->plan);
			cleared = 1;
		}
		app_select_disk(app, idx);
		if (cleared) {
			app_update_plan_bar(app);
			app_update_queue_window(app);
			app_set_status(app,
			    "Zmieniono dysk — kolejka operacji została "
			    "wyczyszczona.");
		}
	}
}

static void
on_part_selection_changed(GtkTreeSelection *sel, gpointer user_data)
{
	PmApp *app = user_data;
	GtkTreeModel *model;
	GtkTreeIter iter;
	gchar *id = NULL;

	if (!gtk_tree_selection_get_selected(sel, &model, &iter)) {
		PmDisk *disk = app_display_disk(app);

		if (disk != NULL)
			app_update_details_disk(app, disk);
		if (!app->has_selected_free)
			pm_map_set_selected(app->map, "");
		app_update_ops_sensitivity(app);
		return;
	}
	app->has_selected_free = 0;
	gtk_tree_model_get(model, &iter, PCOL_ID, &id, -1);
	app_update_details_part(app, model, &iter);
	pm_map_set_selected(app->map, id != NULL ? id : "");
	gtk_label_set_ellipsize(GTK_LABEL(app->detail_values[DET_ID]),
	    PANGO_ELLIPSIZE_END);
	g_free(id);
	app_update_ops_sensitivity(app);
}

static void
on_refresh_clicked(GtkButton *button, gpointer user_data)
{
	PmApp *app = user_data;

	(void)button;
	if (app->apply_running)
		return;
	app_load_data(app, NULL, 1);
}

/* ------------------------------------------------------------------ */
/* test funkcjonalny                                                  */
/* ------------------------------------------------------------------ */

static void
selftest_flush(void)
{
	int i, j;

	/* Rysowanie jest planowane przez zegar klatek, więc samo opróżnienie
	 * kolejki zdarzeń nie wystarcza - kilka krótkich iteracji zapewnia,
	 * że mapa zdąży się przerysować przed sprawdzeniem. */
	for (i = 0; i < 30; i++) {
		for (j = 0; j < 50 && gtk_events_pending(); j++)
			gtk_main_iteration();
		g_usleep(10 * 1000);
	}
}

static void
selftest_wait_detect(PmApp *app)
{
	int guard = 0;

	while (app->detect_running && guard++ < 2000) {
		while (gtk_events_pending())
			gtk_main_iteration();
		g_usleep(10000);
	}
}

static void
selftest_wait_apply(PmApp *app)
{
	int guard = 0;

	while (app->apply_running && guard++ < 12000) {
		while (gtk_events_pending())
			gtk_main_iteration();
		g_usleep(5 * 1000);
	}
}

/*
 * Test GUI na obrazie odtwarzającym pendrive PQI: DELETE kontenera,
 * CREATE FFS 512 MiB + FORMAT, CREATE FAT32 na reszcie + FORMAT, jedno
 * APPLY. Sprawdza też, że FORMAT nowej partycji FAT (jeszcze bez litery)
 * jest aktywny w GUI, bo backend dopisze alias i-p.
 */
static void
selftest_pqi_image(PmApp *app, int *failures)
{
	PmDisk *disk;
	PmPartition *old = NULL, *fat = NULL;
	PmPartition *fresh_fat = NULL, *fresh_cont = NULL;
	PmOperation op;
	PmDisk *vd;
	char err[512];
	char fsdet[32];
	char fat_id[PM_NAME_LEN] = "";
	size_t i;

#define PQI_CHECK(cond, msg) do {					\
	if (cond) {							\
		printf("SELFTEST OK   %s\n", msg);			\
	} else {							\
		(*failures)++;						\
		printf("SELFTEST FAIL %s\n", msg);			\
	}								\
} while (0)

	disk = app_current_disk(app);
	PQI_CHECK(disk != NULL && disk->scheme == PM_SCHEME_MBR &&
	    disk->part_count == 1 && strcmp(disk->parts[0].id, "MBR 0") == 0,
	    "PQI-GUI: obraz ma stan wyjściowy MBR 0");
	if (disk == NULL || disk->part_count != 1)
		return;
	old = &disk->parts[0];

	pm_plan_clear(&app->plan);
	app_queue_changed(app);
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "%s", old->id);
	app_queue_ops(app, &op, 1);
	PQI_CHECK(app->plan.count == 1, "PQI-GUI: DELETE w kolejce");

	/* OpenBSD 512 MiB + partycja a + FORMAT ffs. */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	snprintf(op.type, sizeof op.type, "OpenBSD");
	op.start_lba = 2048;
	op.size_lba = 1048576;
	app_queue_create(app, &op, 1, "ffs");
	PQI_CHECK(app->plan.count == 4,
	    "PQI-GUI: CREATE OpenBSD tworzy kontener, wpis a i FORMAT");

	/* FAT32 na pozostałym miejscu + FORMAT. */
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = PM_KIND_MBR;
	snprintf(op.type, sizeof op.type, "FAT32");
	op.start_lba = 1050624;
	op.size_lba = 2897920;
	app_queue_create(app, &op, 1, "FAT32");
	PQI_CHECK(app->plan.count == 6,
	    "PQI-GUI: CREATE FAT32 dodaje CREATE i FORMAT");
	PQI_CHECK(app_validate_plan(app, &app->plan, err, sizeof err) == 0,
	    "PQI-GUI: walidacja pełnego planu");

	vd = app_display_disk(app);
	for (i = 0; vd != NULL && i < vd->part_count; i++) {
		if (vd->parts[i].kind == PM_KIND_MBR &&
		    pm_partition_start_lba(&vd->parts[i]) == 1050624)
			fat = &vd->parts[i];
	}
	PQI_CHECK(fat != NULL, "PQI-GUI: nowy FAT32 widoczny w podglądzie");
	if (fat != NULL) {
		snprintf(fat_id, sizeof fat_id, "%s", fat->id);
		app_select_part_by_id(app, fat_id);
		selftest_flush();
		app_update_ops_sensitivity(app);
		PQI_CHECK(app->menu_format != NULL &&
		    gtk_widget_get_sensitive(app->menu_format),
		    "PQI-GUI: FORMAT nowej partycji FAT jest aktywny");
	}

	PQI_CHECK(app_apply_plan(app, 0, 0) == 0,
	    "PQI-GUI: jedno APPLY wykonuje cały plan");
	if (app->apply_running)
		selftest_wait_apply(app);
	PQI_CHECK(app->plan.count == 0, "PQI-GUI: kolejka pusta po zapisie");

	disk = app_current_disk(app);
	for (i = 0; disk != NULL && i < disk->part_count; i++) {
		if (pm_is_openbsd_container(&disk->parts[i]))
			fresh_cont = &disk->parts[i];
		if (disk->parts[i].kind == PM_KIND_MBR &&
		    pm_partition_start_lba(&disk->parts[i]) == 1050624)
			fresh_fat = &disk->parts[i];
	}
	PQI_CHECK(fresh_cont != NULL && fresh_cont->mbr_type == 0xa6 &&
	    pm_partition_start_lba(fresh_cont) == 2048 &&
	    pm_partition_size_lba(fresh_cont) == 1048576,
	    "PQI-GUI: odczyt MBR 0 = OpenBSD 512 MiB");
	PQI_CHECK(fresh_cont != NULL && fresh_cont->child_count == 1,
	    "PQI-GUI: kontener ma jedną partycję disklabel");
	PQI_CHECK(fresh_fat != NULL && fresh_fat->mbr_type == 0x0c &&
	    pm_partition_start_lba(fresh_fat) == 1050624 &&
	    pm_partition_size_lba(fresh_fat) == 2897920,
	    "PQI-GUI: odczyt MBR 1 = FAT32 na pozostałym miejscu");
	PQI_CHECK(fresh_fat != NULL &&
	    pm_partition_device_letter(fresh_fat) == 'i',
	    "PQI-GUI: FAT32 ma literę urządzenia i");
	if (fresh_cont != NULL && fresh_cont->child_count == 1) {
		PmPartition *a = &fresh_cont->children[0];

		PQI_CHECK(pm_label_letter(a) == 'a' &&
		    strcasecmp(a->fs, "ffs") == 0,
		    "PQI-GUI: partycja a jest FFS");
		fsdet[0] = '\0';
		pm_image_probe_fs(app->image_path, a, fsdet, sizeof fsdet);
		PQI_CHECK(strcmp(fsdet, "ffs") == 0,
		    "PQI-GUI: FFS ma sygnaturę po zapisie");
	}
	if (fresh_fat != NULL) {
		fsdet[0] = '\0';
		pm_image_probe_fs(app->image_path, fresh_fat, fsdet,
		    sizeof fsdet);
		PQI_CHECK(strcmp(fsdet, "FAT") == 0,
		    "PQI-GUI: FAT32 ma sygnaturę po zapisie");
	}

#undef PQI_CHECK
}

/*
 * Test GUI → kolejka → backend obrazu dla partycji Linux + ext4.
 * Tworzy partycję Linux w wolnym obszarze obrazu, wybiera ext4,
 * dodaje CREATE+FORMAT do kolejki i wykonuje jedno APPLY.
 */
static void
selftest_linux_image(PmApp *app, int *failures)
{
	PmDisk *disk;
	PmFreeRegion fr;
	PmOperation op;
	PmPartition *created = NULL;
	char err[512];
	char fsdet[32];
	uint64_t ms, size_lba;
	size_t i;

#define LIN_CHECK(cond, msg) do {					\
	if (cond) {							\
		printf("SELFTEST OK   %s\n", msg);			\
	} else {							\
		(*failures)++;						\
		printf("SELFTEST FAIL %s\n", msg);			\
	}								\
} while (0)

	disk = app_current_disk(app);
	pm_plan_clear(&app->plan);
	app_queue_changed(app);
	if (disk == NULL) {
		LIN_CHECK(0, "LINUX-GUI: brak dysku");
		return;
	}
	ms = mib_sectors(disk);
	if (pm_plan_largest_free(disk, NULL, &fr, err, sizeof err) != 0 ||
	    fr.size_lba < 16 * ms) {
		LIN_CHECK(0, "LINUX-GUI: brak 16 MiB wolnego miejsca");
		return;
	}
	size_lba = 16 * ms;
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_CREATE;
	op.level = disk->scheme == PM_SCHEME_GPT ? PM_KIND_GPT : PM_KIND_MBR;
	snprintf(op.type, sizeof op.type, "Linux filesystem");
	snprintf(op.name, sizeof op.name, "linux-ext4");
	snprintf(op.fs, sizeof op.fs, "ext4");
	op.start_lba = fr.start_lba;
	op.size_lba = size_lba;
	app_queue_create(app, &op, 1, "ext4");
	selftest_flush();
	LIN_CHECK(app->plan.count == 2,
	    "LINUX-GUI: CREATE Linux + FORMAT ext4 w kolejce");
	LIN_CHECK(app_validate_plan(app, &app->plan, err, sizeof err) == 0,
	    "LINUX-GUI: walidacja planu ext4");
	LIN_CHECK(app_apply_plan(app, 0, 0) == 0,
	    "LINUX-GUI: jedno APPLY tworzy ext4");
	if (app->apply_running)
		selftest_wait_apply(app);
	LIN_CHECK(app->plan.count == 0, "LINUX-GUI: kolejka pusta po zapisie");
	disk = app_current_disk(app);
	for (i = 0; disk != NULL && i < disk->part_count; i++) {
		if (pm_partition_start_lba(&disk->parts[i]) == fr.start_lba &&
		    pm_partition_size_lba(&disk->parts[i]) == size_lba)
			created = &disk->parts[i];
	}
	LIN_CHECK(created != NULL, "LINUX-GUI: partycja Linux po odczycie");
	if (created != NULL) {
		fsdet[0] = '\0';
		pm_image_probe_fs(app->image_path, created, fsdet,
		    sizeof fsdet);
		LIN_CHECK(strcmp(fsdet, "ext4") == 0,
		    "LINUX-GUI: ext4 rozpoznany po zapisie");
	}
#undef LIN_CHECK
}

static gboolean
selftest_run(gpointer user_data)
{
	PmApp *app = user_data;
	int failures = 0;
	int disks;
	int i;
	GtkTreeSelection *dsel, *psel;

#define ST_CHECK(cond, msg) do {					\
		if (cond) {						\
			printf("SELFTEST OK   %s\n", msg);		\
		} else {						\
			failures++;					\
			printf("SELFTEST FAIL %s\n", msg);		\
		}							\
	} while (0)

	selftest_wait_detect(app);
	selftest_flush();
	ST_CHECK(strcmp(gtk_window_get_title(GTK_WINDOW(app->window)),
	    pm_language() == PM_LANG_EN ? "OpenBSD Partition Manager" :
	    "Menedżer partycji OpenBSD") == 0, "I18N window title");
	ST_CHECK(strcmp(gtk_button_get_label(GTK_BUTTON(app->refresh_btn)),
	    pm_language() == PM_LANG_EN ? "Refresh" : "Odśwież") == 0,
	    "I18N refresh button");
	ST_CHECK(strcmp(gtk_menu_item_get_label(GTK_MENU_ITEM(app->menu_queue)),
	    pm_language() == PM_LANG_EN ? "Queue of operations…" :
	    "Kolejka operacji…") == 0, "I18N operations menu");
	ST_CHECK(strcmp(gtk_combo_box_get_active_id(GTK_COMBO_BOX(
	    app->language_combo)), pm_language() == PM_LANG_EN ? "en" : "pl") == 0,
	    "I18N language selection");
	if (app->mode == PM_MODE_DEMO)
		ST_CHECK(strstr(gtk_label_get_text(GTK_LABEL(app->banner_label)),
		    pm_language() == PM_LANG_EN ?
		    "Demo mode - sample data" : "Tryb demonstracyjny — dane przykładowe") != NULL,
		    "I18N demo message");
	if (getenv("PM_SELFTEST_LANG_SWITCH") != NULL) {
		PmLanguage original = pm_language();
		gtk_combo_box_set_active_id(GTK_COMBO_BOX(app->language_combo),
		    original == PM_LANG_EN ? "pl" : "en");
		selftest_flush();
		ST_CHECK(pm_language() != original &&
		    strcmp(gtk_window_get_title(GTK_WINDOW(app->window)),
		    original == PM_LANG_EN ? "Menedżer partycji OpenBSD" :
		    "OpenBSD Partition Manager") == 0, "I18N live switch");
		gtk_combo_box_set_active_id(GTK_COMBO_BOX(app->language_combo),
		    original == PM_LANG_EN ? "en" : "pl");
		selftest_flush();
		ST_CHECK(pm_language() == original, "I18N switch back");
	}
	printf("SELFTEST tryb=%s\n",
	    app->mode == PM_MODE_DEMO ? "demo" :
	    app->mode == PM_MODE_IMAGE ? "image" :
	    app->mode == PM_MODE_DEVICE ? "device" :
	    app->mode == PM_MODE_READONLY ? "read-only" : "manager");
	ST_CHECK(gtk_widget_get_visible(app->window), "okno widoczne");
	ST_CHECK(gtk_widget_get_mapped(app->window), "okno zmapowane");
	ST_CHECK(gtk_widget_get_allocated_width(app->window) >= 900,
	    "szerokość okna >= 900");
	ST_CHECK(gtk_widget_get_allocated_height(app->window) >= 600,
	    "wysokość okna >= 600");
	ST_CHECK(gtk_widget_get_allocated_height(app->window) <= 800,
	    "wysokość okna <= 800 (mieści się na ekranie)");
	{
		int mapped = 1;

		for (i = 0; i < DET_N; i++) {
			if (!gtk_widget_get_mapped(app->detail_values[i]))
				mapped = 0;
		}
		ST_CHECK(mapped, "wszystkie pola panelu szczegółów widoczne");
		printf("SELFTEST heights: okno=%d mapa=%d tabela=%d legenda=%d\n",
		    gtk_widget_get_allocated_height(app->window),
		    gtk_widget_get_allocated_height(app->map_widget),
		    gtk_widget_get_allocated_height(app->part_view),
		    gtk_widget_get_allocated_height(app->legend_box));
	}
	disks = (int)app->disks.count;
	ST_CHECK(disks > 0, "wykryto co najmniej jeden dysk");
	printf("SELFTEST dyski=%d\n", disks);

	dsel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->disk_view));
	psel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->part_view));
	for (i = 0; i < disks; i++) {
		GtkTreePath *path = gtk_tree_path_new_from_indices(i, -1);
		const PmDisk *disk = &app->disks.disks[i];
		int rows, segs;
		char msg[256];

		gtk_tree_selection_select_path(dsel, path);
		gtk_tree_path_free(path);
		selftest_flush();
		rows = gtk_tree_model_iter_n_children(
		    GTK_TREE_MODEL(app->part_store), NULL);
		segs = pm_map_segment_count(app->map);

		if (!pm_map_proportional(app->map) && disk->part_count > 0) {
			size_t visible = 0;
			int si;

			for (si = 0; si < app->map->nsegs; si++) {
				const PmMapSeg *seg = &app->map->segs[si];

				if (!seg->is_free) {
					visible++;
					continue;
				}
				pm_map_simulate_click(app->map, si);
				ST_CHECK(app->has_selected_free &&
				    app->selected_free.start_lba == seg->free_region.start_lba &&
				    app->selected_free.size_lba == seg->free_region.size_lba &&
				    strcmp(app->selected_free_parent, seg->parent_id) == 0,
				    "mapa: klik przekazuje zakres i kontener do CREATE");
			}
			ST_CHECK(visible == pm_partition_total(disk),
			    "mapa: wszystkie partycje i dzieci widoczne jednocześnie");
			app_select_disk(app, app->current);
			selftest_flush();
			ST_CHECK(gtk_widget_get_allocated_height(app->window) <= 800,
			    "mapa: wszystkie wiersze mieszczą się w oknie 800 px");
			ST_CHECK(!app->has_selected_free && app->map->selected[0] == '\0',
			    "mapa: odświeżenie usuwa stary zakres CREATE");
		}

		/* Regression: selection and deselection on each disk. */
		{
			int ri;
			for (ri = -1; ri < rows; ri++) {
				if (ri >= 0) {
					GtkTreePath *rp = gtk_tree_path_new_from_indices(ri, -1);
					gtk_tree_selection_select_path(psel, rp);
					gtk_tree_path_free(rp);
				} else
					gtk_tree_selection_unselect_all(psel);
				selftest_flush();
				if (ri >= 0 && app->mode == PM_MODE_IMAGE &&
				    getenv("PM_SELFTEST_RESIZE") != NULL && gtk_widget_get_sensitive(app->menu_resize)) {
					size_t queued_before = app->plan.count;
					app->last_error[0] = '\0';
					on_resize_clicked(NULL, app);
					ST_CHECK(app->last_error[0] == '\0' && app->plan.count == queued_before,
					    "RESIZE dialog preserves queue on cancel");
				}

				ST_CHECK(gtk_widget_get_visible(app->ops_btn),
				    "regression: operations visible after selection change");
				if (app->mode == PM_MODE_DEMO || app->mode == PM_MODE_READONLY) {
					ST_CHECK(!gtk_widget_get_sensitive(app->menu_create) &&
					    !gtk_widget_get_sensitive(app->menu_delete) &&
					    !gtk_widget_get_sensitive(app->menu_format) &&
					    !gtk_widget_get_sensitive(app->menu_resize) &&
					    !gtk_widget_get_sensitive(app->menu_growfs) &&
					    !gtk_widget_get_sensitive(app->menu_queue),
					    "regression: restricted mode keeps operations disabled");
				}
				gtk_tree_selection_unselect_all(psel);
				selftest_flush();
				ST_CHECK(gtk_widget_get_visible(app->ops_btn) &&
				    !gtk_widget_get_sensitive(app->menu_delete) &&
				    !gtk_widget_get_sensitive(app->menu_format) &&
				    !gtk_widget_get_sensitive(app->menu_resize),
				    "regression: deselection refreshes operation availability");
			}
		}

		snprintf(msg, sizeof msg,
		    "dysk %s: wiersze tabeli=%d segmenty mapy=%d", disk->name,
		    rows, segs);
		if ((app->mode == PM_MODE_READONLY ||
		    app->mode == PM_MODE_DEVICE ||
		    app->mode == PM_MODE_MANAGER) && disk->part_count == 0) {
			ST_CHECK(rows == 0 && segs == 0 &&
			    (strstr(disk->note, "Brak dostępu") != NULL ||
			    strstr(disk->note, "Brak rzeczywistej tablicy") != NULL),
			    "brak tabeli: zero fałszywych wierszy/mapy, jawny komunikat");
		} else {
			ST_CHECK(rows > 0 && segs > 0, msg);
		}
		printf("SELFTEST   %s: schema=%s size_known=%d disklabel=%d "
		    "pozycje=%zu draw=%d proportional=%d\n", disk->name,
		    pm_scheme_name(disk->scheme), disk->size_known,
		    disk->has_disklabel, pm_partition_total(disk),
		    pm_map_draw_count(app->map),
		    pm_map_proportional(app->map));
		printf("SELFTEST   %s caption=\"%s\"\n", disk->name,
		    gtk_label_get_text(GTK_LABEL(app->map_caption)));
		printf("SELFTEST   %s note=\"%s\"\n", disk->name,
		    disk->note);
		{
			size_t pi, cj;

			for (pi = 0; pi < disk->part_count; pi++) {
				PmPartition *pp = &disk->parts[pi];
				char dl = pm_partition_device_letter(pp);

				printf("SELFTEST   %s part=%s kind=%s "
				    "dev_letter=%c write_ok=%d\n",
				    disk->name, pp->id,
				    pm_kind_name(pp->kind),
				    dl != '\0' ? dl : '-',
				    disk->write_allowed);
				for (cj = 0; cj < pp->child_count; cj++) {
					PmPartition *cc = &pp->children[cj];
					char cl = pm_partition_device_letter(cc);

					printf("SELFTEST   %s part=%s kind=%s "
					    "dev_letter=%c\n", disk->name,
					    cc->id, pm_kind_name(cc->kind),
					    cl != '\0' ? cl : '-');
				}
			}
		}
	}
	printf("SELFTEST banner=\"%s\"\n",
	    gtk_label_get_label(GTK_LABEL(app->banner_label)));

	/* zaznaczenie zagnieżdżonej partycji disklabel */
	{
		GtkTreeIter top, child;
		GtkTreeModel *model = GTK_TREE_MODEL(app->part_store);
		GtkTreePath *dpath = gtk_tree_path_new_from_indices(0, -1);
		gboolean ok;
		int found = 0;

		/* wróć do pierwszego dysku (np. sd0 z GPT + disklabel) */
		gtk_tree_selection_select_path(dsel, dpath);
		gtk_tree_path_free(dpath);
		selftest_flush();
		ok = gtk_tree_model_get_iter_first(model, &top);
		while (ok) {
			if (gtk_tree_model_iter_has_child(model, &top)) {
				GtkTreePath *path;

				gtk_tree_model_iter_nth_child(model, &child,
				    &top, 0);
				path = gtk_tree_model_get_path(model, &child);
				gtk_tree_selection_select_path(psel, path);
				gtk_tree_path_free(path);
				selftest_flush();
				found = 1;
				break;
			}
			ok = gtk_tree_model_iter_next(model, &top);
		}
		if (found) {
			const char *shown = gtk_label_get_text(
			    GTK_LABEL(app->detail_values[DET_ID]));
			char msg[256];

			snprintf(msg, sizeof msg,
			    "szczegóły partycji disklabel: %s", shown);
			ST_CHECK(shown[0] != '\0' && strcmp(shown, "—") != 0, msg);
			printf("SELFTEST   zagnieżdżenie: wybrano %s\n", shown);
		} else {
			printf("SELFTEST   zagnieżdżenie: brak partycji disklabel "
			    "w danych (pominięto)\n");
		}
	}

	/* kliknięcie w mapę */
	if (pm_map_segment_count(app->map) > 0) {
		const char *shown;

		(void)pm_map_simulate_click(app->map, 0);
		selftest_flush();
		shown = gtk_label_get_text(GTK_LABEL(app->detail_values[DET_ID]));
		ST_CHECK(shown[0] != '\0' && strcmp(shown, "—") != 0,
		    "kliknięcie segmentu mapy wybiera partycję");
		printf("SELFTEST   klik w mapę: %s\n", shown);
	}

	/* odświeżanie */
	{
		int before = (int)app->disks.count;

		g_signal_emit_by_name(app->refresh_btn, "clicked");
		selftest_wait_detect(app);
		selftest_flush();
		ST_CHECK((int)app->disks.count == before,
		    "przycisk Odśwież zachowuje liczbę dysków");
		ST_CHECK(strstr(app->status_text, pm_language() == PM_LANG_EN ?
		    "Refreshed" : "Odświeżono") != NULL,
		    "pasek stanu potwierdza odświeżenie");
		printf("SELFTEST   status=\"%s\"\n", app->status_text);
	}

	if (app->mode == PM_MODE_IMAGE) {
		PmDisk *idisk = app_current_disk(app);

		ST_CHECK(idisk != NULL, "tryb obrazu: dysk wczytany");
		if (idisk != NULL)
			printf("SELFTEST image parts=%zu\n",
			    pm_partition_total(idisk));
		ST_CHECK(app->ops_btn != NULL &&
		    gtk_widget_get_visible(app->ops_btn),
		    "tryb obrazu: menu Operacje widoczne");
		ST_CHECK(app->menu_init_gpt != NULL &&
		    gtk_widget_get_visible(app->menu_init_gpt) &&
		    app->menu_init_mbr != NULL &&
		    gtk_widget_get_visible(app->menu_init_mbr),
		    "tryb obrazu: INIT tablicy dostępny przy istniejącej tablicy");
		on_queue_clicked(NULL, app);
		selftest_flush();
		ST_CHECK(app->queue_window != NULL &&
		    gtk_widget_get_visible(app->queue_window),
		    "tryb obrazu: okno kolejki operacji widoczne");
		if (app->queue_window != NULL) {
			gtk_widget_destroy(app->queue_window);
			selftest_flush();
		}
		/*
		 * Widok symulowany: kolejka musi natychmiast pokazać
		 * nową partycję i usunąć logicznie usuniętą, bez
		 * zapisu pliku obrazu.
		 */
		if (idisk != NULL && app->plan.count == 0) {
			PmFreeRegion sfr;
			PmOperation cop;
			PmPlan cand;
			PmDisk *vd;
			PmPartition *created = NULL;
			GtkTreeIter siter;
			char serr[512];
			uint64_t sms = mib_sectors(idisk);
			int rows_before, rows_after, segs_before, segs_after;
			size_t si;

			rows_before = gtk_tree_model_iter_n_children(
			    GTK_TREE_MODEL(app->part_store), NULL);
			segs_before = pm_map_segment_count(app->map);
			if (pm_plan_largest_free(app_display_disk(app),
			    NULL, &sfr, serr, sizeof serr) == 0 &&
			    sfr.size_lba >= 8 * sms) {
				memset(&cop, 0, sizeof cop);
				cop.kind = PM_OP_CREATE;
				cop.level = idisk->scheme == PM_SCHEME_GPT ?
				    PM_KIND_GPT : PM_KIND_MBR;
				snprintf(cop.type, sizeof cop.type, "Linux");
				snprintf(cop.name, sizeof cop.name, "simtest");
				cop.start_lba = sfr.start_lba;
				cop.size_lba = 8 * sms;
				pm_plan_init(&cand);
				if (pm_plan_add(&cand, &cop, serr,
				    sizeof serr) == 0 &&
				    app_validate_plan(app, &cand, serr,
				    sizeof serr) == 0) {
					app->plan = cand;
					app_queue_changed(app);
					selftest_flush();
					rows_after = gtk_tree_model_iter_n_children(
					    GTK_TREE_MODEL(app->part_store),
					    NULL);
					segs_after = pm_map_segment_count(
					    app->map);
					ST_CHECK(rows_after == rows_before + 1,
					    "symulacja: nowa partycja widoczna "
					    "w tabeli przed zapisem");
					ST_CHECK(segs_after > segs_before,
					    "symulacja: mapa pokazuje nowy "
					    "obszar");
					vd = app_display_disk(app);
					for (si = 0; vd != NULL &&
					    si < vd->part_count; si++) {
						if (vd->parts[si].start ==
						    sfr.start_lba * 512 &&
						    vd->parts[si].size ==
						    8 * sms * 512)
							created =
							    &vd->parts[si];
					}
					ST_CHECK(created != NULL &&
					    find_iter_by_id(GTK_TREE_MODEL(
					    app->part_store), &siter,
					    created->id),
					    "symulacja: nową partycję można "
					    "wybrać");
					memset(&cop, 0, sizeof cop);
					cop.kind = PM_OP_DELETE;
					if (created != NULL)
						snprintf(cop.target_id,
						    sizeof cop.target_id, "%s",
						    created->id);
					cand = app->plan;
					if (created != NULL &&
					    pm_plan_add(&cand, &cop, serr,
					    sizeof serr) == 0 &&
					    app_validate_plan(app, &cand, serr,
					    sizeof serr) == 0) {
						app->plan = cand;
						app_queue_changed(app);
						selftest_flush();
						rows_after = gtk_tree_model_iter_n_children(
						    GTK_TREE_MODEL(
						    app->part_store), NULL);
						ST_CHECK(rows_after ==
						    rows_before,
						    "symulacja: DELETE w "
						    "kolejce usuwa partycję "
						    "z tabeli");
					} else {
						ST_CHECK(0, "symulacja: "
						    "walidacja DELETE w "
						    "podglądzie");
					}
				} else {
					ST_CHECK(0, "symulacja: walidacja "
					    "CREATE w podglądzie");
				}
			}
			pm_plan_clear(&app->plan);
			app_queue_changed(app);
			selftest_flush();
		}

		/*
		 * Połączone CREATE+FORMAT dla OpenBSD: kolejka ma
		 * zawierać kontener, wpis disklabel i FORMAT, a widok
		 * pokazać partycję wewnętrzną.
		 */
		if (idisk != NULL && app->plan.count == 0) {
			PmFreeRegion sfr;
			PmOperation cop;
			PmDisk *vd;
			PmPartition *cont = NULL;
			char serr[512];
			uint64_t sms = mib_sectors(idisk);
			size_t si;

			if (pm_plan_largest_free(app_display_disk(app),
			    NULL, &sfr, serr, sizeof serr) == 0 &&
			    sfr.size_lba >= 16 * sms) {
				memset(&cop, 0, sizeof cop);
				cop.kind = PM_OP_CREATE;
				cop.level = idisk->scheme == PM_SCHEME_GPT ?
				    PM_KIND_GPT : PM_KIND_MBR;
				snprintf(cop.type, sizeof cop.type, "OpenBSD");
				snprintf(cop.name, sizeof cop.name, "simcont");
				cop.start_lba = sfr.start_lba;
				cop.size_lba = 16 * sms;
				app_queue_create(app, &cop, 1, "ffs");
				selftest_flush();
				ST_CHECK(app->plan.count == 3,
				    "połączone CREATE+FORMAT: trzy operacje "
				    "w kolejce");
				vd = app_display_disk(app);
				for (si = 0; vd != NULL &&
				    si < vd->part_count; si++) {
					if (strcasecmp(vd->parts[si].type,
					    "OpenBSD") == 0 &&
					    vd->parts[si].start ==
					    sfr.start_lba * 512)
						cont = &vd->parts[si];
				}
				ST_CHECK(cont != NULL &&
				    cont->child_count == 1,
				    "połączone CREATE+FORMAT: wpis "
				    "disklabel widoczny w podglądzie");
			}
			pm_plan_clear(&app->plan);
			app_queue_changed(app);
			selftest_flush();
		}

		if (getenv("PM_SELFTEST_WRITE") != NULL && idisk != NULL) {
			PmFreeRegion fr;
			PmOperation op;
			PmPlan cand;
			char err[512];
			uint64_t ms = mib_sectors(idisk);
			size_t before = idisk->part_count;

			if (pm_plan_largest_free(idisk, NULL, &fr, err,
			    sizeof err) != 0 || fr.size_lba < 8 * ms) {
				ST_CHECK(0, "image-write: brak 8 MiB wolnego "
				    "miejsca");
			} else {
				memset(&op, 0, sizeof op);
				op.kind = PM_OP_CREATE;
				op.level = idisk->scheme == PM_SCHEME_GPT ?
				    PM_KIND_GPT : PM_KIND_MBR;
				snprintf(op.type, sizeof op.type, "EFI Sys");
				snprintf(op.name, sizeof op.name, "pmtest");
				op.start_lba = fr.start_lba;
				op.size_lba = 8 * ms;
				pm_plan_init(&cand);
				if (pm_plan_add(&cand, &op, err, sizeof err) != 0 ||
				    app_validate_plan(app, &cand, err,
				    sizeof err) != 0) {
					ST_CHECK(0, "image-write: walidacja CREATE");
				} else {
					app->plan = cand;
					app_queue_changed(app);
					ST_CHECK(app->plan_apply_btn != NULL &&
					    gtk_widget_get_sensitive(
					    app->plan_apply_btn),
					    "image-write: przycisk "
					    "Zastosuj zmiany aktywny");
					{
						gboolean apply_failed = FALSE;

						if (app->plan_apply_btn != NULL &&
						    getenv("PM_SELFTEST_CONFIRM")
						    != NULL) {
							gtk_button_clicked(
							    GTK_BUTTON(
							    app->plan_apply_btn));
						} else if (app_apply_plan(app,
						    0, 0) != 0) {
							ST_CHECK(0,
							    "image-write: "
							    "zastosowanie CREATE");
							apply_failed = TRUE;
						}
						if (!apply_failed) {
						if (app->apply_running)
							selftest_wait_apply(app);
						gboolean found = FALSE;
						PmPartition *np = NULL;
						size_t j;

						idisk = app_current_disk(app);
						ST_CHECK(idisk->part_count ==
						    before + 1,
						    "image-write: partycja "
						    "utworzona i odczytana");
						for (j = 0; j < idisk->part_count;
						    j++) {
							if (strcmp(idisk->parts[j].name,
							    "pmtest") == 0) {
								np = &idisk->parts[j];
								found = TRUE;
							}
						}
						ST_CHECK(found, "image-write: "
						    "odnaleziono pmtest");
						if (found) {
							memset(&op, 0, sizeof op);
							op.kind = PM_OP_FORMAT;
							snprintf(op.target_id,
							    sizeof op.target_id,
							    "%s", np->id);
							snprintf(op.fs,
							    sizeof op.fs, "FAT");
							pm_plan_init(&cand);
							if (pm_plan_add(&cand,
							    &op, err,
							    sizeof err) != 0 ||
							    app_validate_plan(app,
							    &cand, err,
							    sizeof err) != 0) {
								ST_CHECK(0,
								    "image-write: walidacja FORMAT");
							} else {
								app->plan = cand;
								app_queue_changed(app);
								if (app_apply_plan(app, 0,
								    0) != 0) {
									ST_CHECK(0,
									    "image-write: zastosowanie FORMAT");
								} else {
									if (app->apply_running)
										selftest_wait_apply(app);
									char fsdet[32];
									size_t k;

									idisk = app_current_disk(app);
									np = NULL;
									for (k = 0;
									    k < idisk->part_count;
									    k++) {
										if (strcmp(idisk->parts[k].name,
										    "pmtest") == 0)
											np = &idisk->parts[k];
									}
									fsdet[0] = '\0';
									if (np != NULL)
										pm_image_probe_fs(
										    app->image_path,
										    np, fsdet,
										    sizeof fsdet);
									ST_CHECK(np != NULL &&
									    strcmp(fsdet,
									    "FAT") == 0,
									    "image-write: FAT zapisany i odczytany");
								}
							}
						}
					}
					}
				}
			}
		}
	}

	if (app->mode == PM_MODE_IMAGE &&
	    getenv("PM_SELFTEST_PQI") != NULL)
		selftest_pqi_image(app, &failures);

	if (app->mode == PM_MODE_IMAGE &&
	    getenv("PM_SELFTEST_LINUX") != NULL)
		selftest_linux_image(app, &failures);

	if (getenv("PM_SELFTEST_MOVE") != NULL) {
		PmDisk *md = app_current_disk(app);
		PmPartition *mp = md && md->part_count ? &md->parts[0] : NULL;
		if (mp && mp->child_count) mp = &mp->children[0];
		uint64_t dest = 0, size = mp ? mp->size : 0;

		ST_CHECK(mp != NULL, "MOVE GUI target exists");
		if (mp != NULL) {
			app_select_part_by_id(app, mp->id);
			selftest_flush();
			ST_CHECK(gtk_widget_get_sensitive(app->menu_move), "MOVE GUI action enabled");
			on_move_clicked(NULL, app);
			ST_CHECK(app->plan.count == 1 &&
			    app->plan.ops[0].kind == PM_OP_MOVE,
			    "MOVE GUI dialog queued destination");
			if (app->plan.count == 1) {
				dest = app->plan.ops[0].start_lba;
				int result = app_apply_plan(app, 1, 0);
				if (app->apply_running) selftest_wait_apply(app);
				ST_CHECK(result == 0 && !app->apply_running && !*app->last_error &&
				    app->plan.count == 0, "MOVE GUI APPLY completed");
				md = app_current_disk(app);
				mp = md && md->part_count ? &md->parts[0] : NULL;
				if (mp && mp->child_count) mp = &mp->children[0];
				ST_CHECK(mp && pm_partition_start_lba(mp) == dest &&
				    mp->size == size, "MOVE GUI reread confirms destination");
			}
		}
	}


	/* Explicit image-only regression: actual dialog -> queue -> async APPLY. */
	if (app->mode == PM_MODE_IMAGE &&
	    getenv("PM_SELFTEST_RESIZE_APPLY_MIB") != NULL) {
		PmDisk *rd = app_current_disk(app);
		PmPartition *rp = rd && rd->part_count ? &rd->parts[0] : NULL;
		char rid[PM_NAME_LEN] = "";
		uint64_t rstart = 0, mib, per, wanted = 0;
		uint32_t rss;
		if (rp != NULL && rp->child_count) rp = &rp->children[0];
		ST_CHECK(rp != NULL, "RESIZE GUI target exists");
		if (rp != NULL) {
			rss = rp->sector_size != 0 ? rp->sector_size :
			    (rd->sector_size != 0 ? rd->sector_size : 512);
			mib = strtoull(getenv("PM_SELFTEST_RESIZE_APPLY_MIB"),
			    NULL, 10);
			per = 1048576ULL / rss;
			wanted = per != 0 && mib <= UINT64_MAX / per ?
			    mib * per : 0;
			snprintf(rid, sizeof rid, "%s", rp->id);
			rstart = pm_partition_start_lba(rp);
			app_select_part_by_id(app, rid);
			selftest_flush();
			app->last_error[0] = '\0';
			on_resize_clicked(NULL, app);
			ST_CHECK(app->last_error[0] == '\0' && app->plan.count == 1 &&
			    app->plan.ops[0].kind == PM_OP_RESIZE &&
			    app->plan.ops[0].size_lba == wanted,
			    "RESIZE GUI dialog queued requested size");
			if (app->plan.count == 1) {
				char *dry = resize_dry_run(app);
				const char *check = strstr(dry, "/usr/local/sbin/e2fsck -fn");
				const char *resize = check ? strstr(check, "/usr/local/sbin/resize2fs") : NULL;
				const char *post = resize ? strstr(resize, "/usr/local/sbin/e2fsck -fn") : NULL;
				int fs_seq_ok = (check && resize && post) != 0 ||
				    strstr(dry, "/usr/local/sbin/ntfsresize") != NULL ||
				    strstr(dry, "BPB/FSInfo") != NULL;
				ST_CHECK(fs_seq_ok && strstr(dry, "DRY RUN") &&
				    strstr(dry, pm_tr("Zapis tablicy/disklabel")),
				    "RESIZE GUI Dry Run contains FS and table sequence");
				g_free(dry);
				int result = app_apply_plan(app, 1, 0);
				if (app->apply_running) selftest_wait_apply(app);
				ST_CHECK(result == 0 && !app->apply_running && !*app->last_error && app->plan.count == 0,
				    "RESIZE GUI APPLY completed and cleared queue");
				rd = app_current_disk(app);
				rp = rd && rd->part_count ? &rd->parts[0] : NULL;
				if (rp != NULL && rp->child_count) rp = &rp->children[0];
				ST_CHECK(rp != NULL && strcmp(rp->id, rid) == 0 &&
				    pm_partition_start_lba(rp) == rstart &&
				    pm_partition_size_lba(rp) == wanted,
				    "RESIZE GUI reread confirms geometry");
			}
		}
	}

	/* The write regression is restricted to an explicitly selected vnd. */
	if (app->mode == PM_MODE_DEVICE && getenv("PM_SELFTEST_FFS_GROW") != NULL &&
	    app_current_disk(app) != NULL &&
	    strncmp(app_current_disk(app)->name, "vnd", 3) == 0) {
		PmDisk *fdisk = app_current_disk(app);
		PmPartition *fp = fdisk->part_count && fdisk->parts[0].child_count ?
		    &fdisk->parts[0].children[0] : NULL;
		uint64_t before = fp != NULL ? fp->ffs_size_bytes : 0;
		uint64_t minimum = 0, maximum = 0;
		int shrink = 0, growth = 0;

		ST_CHECK(fp != NULL && before > 0, "FFS GUI primary superblock read");
		if (fp != NULL && before > 0) {
			ST_CHECK(pm_partition_resize_limits(fdisk, fp, &minimum, &maximum,
			    &shrink, &growth, NULL, 0) == 0 && growth,
			    "FFS GUI reread offers adjacent free space");
			app_select_part_by_id(app, fp->id);
			selftest_flush();
			on_resize_clicked(NULL, app);
			ST_CHECK(app->plan.count == 1 && app->plan.ops[0].grow_fs &&
			    app->plan.ops[0].size_lba == maximum,
			    "FFS GUI dialog queued reachable growth");
			if (app->plan.count == 1) {
				int result = app_apply_plan(app, 1, 0);
				if (app->apply_running) selftest_wait_apply(app);
				ST_CHECK(result == 0 && !app->apply_running && !*app->last_error && app->plan.count == 0,
				    "FFS GUI APPLY completed");
				fdisk = app_current_disk(app);
				fp = fdisk && fdisk->part_count && fdisk->parts[0].child_count ?
				    &fdisk->parts[0].children[0] : NULL;
				ST_CHECK(fp != NULL && fp->ffs_size_bytes > before &&
				    fp->ffs_size_bytes == pm_ffs_grow_size(fp, fp->size) &&
				    pm_partition_size_lba(fp) == maximum,
				    "FFS GUI reread confirms increased filesystem capacity");
			}
		}
	}

	if (getenv("PM_SELFTEST_FOREIGN") != NULL)
		selftest_foreign_form(&failures);

	if (app->mode == PM_MODE_READONLY) {
		ST_CHECK(app->ops_btn == NULL ||
		    gtk_widget_get_visible(app->ops_btn),
		    "tryb diagnostyczny: menu Operacje widoczne (zapis wyłączony)");
	} else if (app->mode == PM_MODE_DEVICE ||
	    app->mode == PM_MODE_MANAGER) {
		PmDisk *cd = app_current_disk(app);
		int should = cd != NULL && cd->write_allowed &&
		    !pm_disk_whole_mounted(cd) &&
		    !pm_disk_mounts_unresolved(cd) &&
		    (cd->scheme == PM_SCHEME_GPT ||
		    cd->scheme == PM_SCHEME_MBR);
		const char *tip;

		ST_CHECK(app->ops_btn != NULL &&
		    gtk_widget_get_visible(app->ops_btn),
		    "tryb menedżera: menu Operacje widoczne");
		ST_CHECK(app->menu_create != NULL &&
		    gtk_widget_get_sensitive(app->menu_create) == should,
		    "tryb menedżera: dostępność CREATE zgodna z odczytem "
		    "i mountami");
		tip = app->menu_create != NULL ?
		    gtk_widget_get_tooltip_text(app->menu_create) : NULL;
		ST_CHECK(tip != NULL && tip[0] != '\0',
		    "tryb menedżera: tooltip wyjaśnia stan operacji");
		{
			char backend[PATH_MAX], pf[512];
			const char *env = getenv("PM_DEVICE_BACKEND");

			if (env != NULL && access(env, X_OK) == 0)
				snprintf(backend, sizeof backend, "%s", env);
			else if (program_dir[0] != '\0')
				snprintf(backend, sizeof backend,
				    "%s/pm-device-backend", program_dir);
			else
				snprintf(backend, sizeof backend,
				    "bin/pm-device-backend");
			ST_CHECK(access(backend, X_OK) == 0,
			    "autoryzacja: backend pm-device-backend istnieje");
			ST_CHECK(doas_preflight(backend, pf, sizeof pf) == 0,
			    "autoryzacja: doas -C zezwala na backend");
			ST_CHECK(access("/dev/ptm", R_OK | W_OK) == 0,
			    "autoryzacja: PTY /dev/ptm dostępny bez xterm");
		}
	} else if (app->mode == PM_MODE_DEMO) {
		ST_CHECK(app->ops_btn == NULL ||
		    gtk_widget_get_visible(app->ops_btn),
		    "tryb demo: menu Operacje widoczne (zapis wyłączony)");
	}
	if ((app->mode == PM_MODE_DEVICE ||
	    app->mode == PM_MODE_MANAGER) && app_current_disk(app) != NULL) {
		char tmpl[] = "/tmp/pm-selftest.XXXXXX";
		char backend[PATH_MAX], resolved[PATH_MAX], perr[256];
		const char *envb = getenv("PM_DEVICE_BACKEND");
		const char *authtest = getenv("PM_SELFTEST_AUTH");
		PmPlan p;
		size_t idx = 0;

		memset(&p, 0, sizeof p);
		p.count = 1;
		p.ops[0].kind = PM_OP_DELETE;
		if (app->disks.count > 0 &&
		    app->disks.disks[0].part_count > 0)
			snprintf(p.ops[0].target_id,
			    sizeof p.ops[0].target_id, "%s",
			    app->disks.disks[0].parts[idx].id);
		if (envb != NULL && access(envb, X_OK) == 0)
			snprintf(backend, sizeof backend, "%s", envb);
		else if (program_dir[0] != '\0')
			snprintf(backend, sizeof backend,
			    "%s/pm-device-backend", program_dir);
		else
			snprintf(backend, sizeof backend,
			    "bin/pm-device-backend");
		if (realpath(backend, resolved) == NULL)
			snprintf(resolved, sizeof resolved, "%s", backend);
		if (mkdtemp(tmpl) != NULL) {
			snprintf(app->pending_plan_dir,
			    sizeof app->pending_plan_dir, "%s", tmpl);
			snprintf(app->pending_plan_path,
			    sizeof app->pending_plan_path, "%s/plan", tmpl);
			snprintf(app->pending_result_path,
			    sizeof app->pending_result_path, "%s/result",
			    tmpl);
			snprintf(app->pending_started_path,
			    sizeof app->pending_started_path, "%s/started",
			    tmpl);
			snprintf(app->pending_backend,
			    sizeof app->pending_backend, "%s", resolved);
			ST_CHECK(pm_plan_save(app->pending_plan_path,
			    app->disks.disks[0].name,
			    &app->disks.disks[0], &p, perr,
			    sizeof perr) == 0 &&
			    access(app->pending_plan_path, F_OK) == 0,
			    "tryb urządzeń: prywatny plan w /tmp zapisany");
			if (authtest != NULL &&
			    strcmp(authtest, "cancel") == 0) {
				app->auth_test_mode = 2;
				ST_CHECK(app_launch_doas(app, NULL) != 0,
				    "autoryzacja: anulowanie okna nie "
				    "uruchamia backendu");
				ST_CHECK(!app->apply_running &&
				    app->pending_plan_path[0] == '\0',
				    "autoryzacja: anulowanie usuwa plan "
				    "tymczasowy i zachowuje kolejkę");
				ST_CHECK(strstr(app->status_text,
				    "Anulowano") != NULL,
				    "autoryzacja: status informuje o "
				    "anulowaniu");
				app->auth_test_mode = 0;
			} else if (authtest != NULL &&
			    strcmp(authtest, "dialog-cancel") == 0) {
				app->auth_test_mode = 3;
				app->auth_test_result = 0;
				ST_CHECK(app_launch_doas(app, NULL) != 0,
				    "okno hasła: anulowanie zamyka okno "
				    "bez uruchamiania backendu");
				ST_CHECK(app->auth_test_result == 1,
				    "okno hasła: pole ukrywa znaki i ma "
				    "ograniczoną długość");
				ST_CHECK(!app->apply_running &&
				    app->pending_plan_path[0] == '\0',
				    "okno hasła: anulowanie czyści plan "
				    "tymczasowy");
				app->auth_test_mode = 0;
			} else if (authtest != NULL &&
			    strcmp(authtest, "dialog-ok") == 0) {
				char pw[64];

				app->auth_test_mode = 4;
				app->auth_test_result = 0;
				memset(pw, 0, sizeof pw);
				ST_CHECK(app_prompt_password(app, NULL, pw,
				    sizeof pw) == 0 &&
				    strcmp(pw, "dialog-test-value") == 0,
				    "okno hasła: Autoryzuj przekazuje wpisane "
				    "hasło do pamięci GUI");
				ST_CHECK(app->auth_test_result == 1,
				    "okno hasła: pole pozostaje ukryte przy "
				    "Autoryzuj");
				explicit_bzero(pw, sizeof pw);
				app->auth_test_mode = 0;
				pending_cleanup(app);
			} else if (authtest != NULL &&
			    strcmp(authtest, "wrong") == 0) {
				if (!doas_needs_password()) {
					printf("SELFTEST INFO auth: doas nie "
					    "wymaga hasła; test złego hasła "
					    "pominięty\n");
					pending_cleanup(app);
				} else {
					int spins = 0;
					int launched;

					app->auth_test_mode = 1;
					app->auth_test_result = 0;
					app->auth_test_started = 0;
					launched = app_launch_doas(app,
					    NULL);
					ST_CHECK(launched == 0,
					    "autoryzacja: uruchomiono PTY "
					    "z doas bez xterm");
					while (app->apply_running &&
					    spins++ < 2000) {
						while (gtk_events_pending())
							gtk_main_iteration();
						g_usleep(10000);
					}
					ST_CHECK(!app->apply_running,
					    "autoryzacja: proces doas "
					    "zakończony");
					ST_CHECK(app->auth_test_result == 1,
					    "autoryzacja: złe hasło "
					    "rozpoznane przez PTY/doas");
					ST_CHECK(app->auth_test_started == 0,
					    "autoryzacja: backend nie "
					    "wystartował przy złym haśle");
					app->auth_test_mode = 0;
					pending_cleanup(app);
				}
			} else {
				pending_cleanup(app);
			}
		} else {
			ST_CHECK(0, "tryb urządzeń: mkdtemp planu");
		}
	}

	/* Brak wyniku po starcie backendu: obowiązkowy ponowny odczyt. */
	if (getenv("PM_SELFTEST_NO_RESULT") != NULL) {
		char tmpl[] = "/tmp/pm-selftest-res.XXXXXX";
		char spath[PATH_MAX];
		PmPlan p;

		memset(&p, 0, sizeof p);
		p.count = 1;
		p.ops[0].kind = PM_OP_DELETE;
		if (mkdtemp(tmpl) != NULL) {
			snprintf(app->pending_plan_dir,
			    sizeof app->pending_plan_dir, "%s", tmpl);
			snprintf(spath, sizeof spath, "%s/started", tmpl);
			snprintf(app->pending_started_path,
			    sizeof app->pending_started_path, "%s", spath);
			app->pending_result_path[0] = '\0';
			app->pending_plan_path[0] = '\0';
			app->auth_failure = PM_AUTH_NONE;
			(void)g_file_set_contents(spath, "PMSTARTED 1\n", -1,
			    NULL);
			app->plan = p;
			app_finish_apply(app, 0);
			ST_CHECK(app->plan.count == 0,
			    "brak wyniku: kolejka wyczyszczona");
			if (strstr(app->status_text,
			    "nie zwrócił wyniku") == NULL)
				printf("SELFTEST INFO status=%s\n",
				    app->status_text);
			ST_CHECK(strstr(app->status_text,
			    "nie zwrócił wyniku") != NULL,
			    "brak wyniku: jawny komunikat o stanie "
			    "nieznanym");
			ST_CHECK(access(spath, F_OK) != 0,
			    "brak wyniku: znacznik startu usunięty");
		} else {
			ST_CHECK(0, "brak wyniku: mkdtemp");
		}
	}

	/* Awaria uruchomienia procesu (np. exec 127): bez zapisu. */
	if (getenv("PM_SELFTEST_EXEC_FAIL") != NULL) {
		char tmpl[] = "/tmp/pm-selftest-fail.XXXXXX";
		PmPlan p;

		memset(&p, 0, sizeof p);
		p.count = 1;
		p.ops[0].kind = PM_OP_DELETE;
		if (mkdtemp(tmpl) != NULL) {
			snprintf(app->pending_plan_dir,
			    sizeof app->pending_plan_dir, "%s", tmpl);
			app->pending_plan_path[0] = '\0';
			app->pending_result_path[0] = '\0';
			app->pending_started_path[0] = '\0';
			app->auth_failure = PM_AUTH_NONE;
			app->plan = p;
			app_finish_apply(app, 127 << 8);
			ST_CHECK(app->plan.count == 1,
			    "awaria procesu: kolejka zachowana");
			ST_CHECK(strstr(app->last_error,
			    "Nie można uruchomić doas") != NULL,
			    "awaria procesu: jawny komunikat");
			pm_plan_clear(&app->plan);
		} else {
			ST_CHECK(0, "awaria procesu: mkdtemp");
		}
	}

	/* Wynik backendu: sukces tylko przy status=ok i kodzie 0. */
	if (getenv("PM_SELFTEST_RESULT") != NULL) {
		const char *which = getenv("PM_SELFTEST_RESULT");
		char tmpl[] = "/tmp/pm-selftest-result.XXXXXX";
		char rpath[PATH_MAX], spath[PATH_MAX];
		char content[512];
		char other_name[PM_NAME_LEN] = "";
		size_t disk_count = app->disks.count;
		int code = 0;
		PmPlan p;

		if (disk_count > 1 && app->current != 0)
			snprintf(other_name, sizeof other_name, "%s",
			    app->disks.disks[0].name);
		else if (disk_count > 1)
			snprintf(other_name, sizeof other_name, "%s",
			    app->disks.disks[1].name);

		memset(&p, 0, sizeof p);
		p.count = 1;
		p.ops[0].kind = PM_OP_DELETE;
		if (strcmp(which, "ok") == 0) {
			code = 0;
			snprintf(content, sizeof content,
			    "PMRESULT 1\nstatus=ok\npartial=1\n"
			    "stage=koniec\nmessage=test backendu\n");
		} else if (strcmp(which, "partial") == 0) {
			code = 6;
			snprintf(content, sizeof content,
			    "PMRESULT 1\nstatus=error\npartial=1\n"
			    "stage=formatowanie / powiększanie systemów "
			    "plików\nmessage=test częściowy\n");
		} else if (strcmp(which, "validation") == 0) {
			code = 5;
			snprintf(content, sizeof content,
			    "PMRESULT 1\nstatus=error\npartial=0\n"
			    "stage=walidacja planu\nmessage=test walidacji\n");
		} else {
			code = 1;
			snprintf(content, sizeof content,
			    "PMRESULT 1\nstatus=ok\npartial=0\n"
			    "stage=koniec\nmessage=niespójny test\n");
		}
		if (mkdtemp(tmpl) != NULL) {
			snprintf(app->pending_plan_dir,
			    sizeof app->pending_plan_dir, "%s", tmpl);
			snprintf(rpath, sizeof rpath, "%s/result", tmpl);
			snprintf(spath, sizeof spath, "%s/started", tmpl);
			snprintf(app->pending_result_path,
			    sizeof app->pending_result_path, "%s", rpath);
			snprintf(app->pending_started_path,
			    sizeof app->pending_started_path, "%s", spath);
			app->pending_plan_path[0] = '\0';
			app->auth_failure = PM_AUTH_NONE;
			(void)g_file_set_contents(rpath, content, -1, NULL);
			(void)g_file_set_contents(spath, "PMSTARTED 1\n", -1,
			    NULL);
			app->plan = p;
			app_finish_apply(app, code << 8);
			if (strcmp(which, "ok") == 0) {
				ST_CHECK(app->plan.count == 0 &&
				    strstr(app->status_text,
				    "zakończone i zweryfikowane") != NULL,
				    "wynik ok+kod 0: sukces i odczyt dysku");
			} else if (strcmp(which, "partial") == 0) {
				ST_CHECK(app->plan.count == 0 &&
				    strstr(app->status_text,
				    "Wykonanie częściowe") != NULL,
				    "wynik partial: odczyt dysku i czyszczenie");
			} else if (strcmp(which, "validation") == 0) {
				ST_CHECK(app->plan.count == 1 &&
				    strstr(app->last_error,
				    "Plan odrzucony przez backend") != NULL,
				    "walidacja: kolejka zachowana");
			} else {
				ST_CHECK(app->plan.count == 0 &&
				    strstr(app->status_text,
				    "Niespójny wynik") != NULL,
				    "wynik niespójny: brak fałszywego sukcesu");
			}
			selftest_wait_detect(app);
			ST_CHECK(app->disks.count == disk_count &&
			    (other_name[0] == '\0' ||
			    pm_disklist_find(&app->disks, other_name) != NULL),
			    "APPLY odświeża dysk bez usuwania pozostałych");
			pm_plan_clear(&app->plan);
			pending_cleanup(app);
		} else {
			ST_CHECK(0, "wynik backendu: mkdtemp");
		}
	}

	app->selftest_ran = TRUE;
	app->selftest_ok = (failures == 0);
	printf("SELFTEST %s\n", failures == 0 ? "PASS" : "FAIL");
	fflush(stdout);
	gtk_main_quit();
	return G_SOURCE_REMOVE;
#undef ST_CHECK
}


/* ------------------------------------------------------------------ */
/* operacje na obrazie (0.2)                                          */
/* ------------------------------------------------------------------ */

static PmDisk *
app_current_disk(PmApp *app)
{
	if (app == NULL || app->current < 0 ||
	    (size_t)app->current >= app->disks.count)
		return NULL;
	return &app->disks.disks[app->current];
}

/*
 * Dysk widoczny w GUI: po zastosowaniu całej kolejki do kopii modelu.
 * Dzięki temu nowe partycje są widoczne i wybieralne przed zapisem,
 * a usunięte logicznie znikają z tabeli i mapy.
 */
static void
app_rebuild_view(PmApp *app)
{
	PmDisk *base;
	char err[256];
	size_t i;

	if (app == NULL)
		return;
	if (app->view_valid) {
		pm_disk_free(&app->view);
		app->view_valid = 0;
	}
	base = app_current_disk(app);
	if (base == NULL)
		return;
	if (pm_disk_clone(&app->view, base) != 0) {
		app_set_status(app, "Brak pamięci na podgląd planu.");
		return;
	}
	app->view_valid = 1;
	for (i = 0; i < app->plan.count; i++) {
		if (pm_op_apply_model(&app->view, &app->plan.ops[i], err,
		    sizeof err) != 0) {
			app_set_status(app,
			    "Nie można zbudować podglądu planu: %s", err);
			pm_disk_free(&app->view);
			app->view_valid = 0;
			return;
		}
	}
}

static PmDisk *
app_display_disk(PmApp *app)
{
	PmDisk *base = app_current_disk(app);

	if (base == NULL)
		return NULL;
	return app->view_valid ? &app->view : base;
}

static PmPartition *
find_part_ref(PmPartition *parts, size_t count, const char *id,
    PmPartition **parent)
{
	size_t i, j;

	for (i = 0; i < count; i++) {
		if (strcmp(parts[i].id, id) == 0) {
			if (parent != NULL)
				*parent = NULL;
			return &parts[i];
		}
		for (j = 0; j < parts[i].child_count; j++) {
			if (strcmp(parts[i].children[j].id, id) == 0) {
				if (parent != NULL)
					*parent = &parts[i];
				return &parts[i].children[j];
			}
		}
	}
	return NULL;
}

static int
app_selected_part(PmApp *app, PmPartition **part, PmPartition **parent)
{
	PmDisk *disk = app_display_disk(app);
	GtkTreeSelection *sel;
	GtkTreeModel *model;
	GtkTreeIter iter;
	gchar *id = NULL;

	*part = NULL;
	if (parent != NULL)
		*parent = NULL;
	if (disk == NULL)
		return -1;
	sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->part_view));
	if (!gtk_tree_selection_get_selected(sel, &model, &iter))
		return -1;
	gtk_tree_model_get(model, &iter, PCOL_ID, &id, -1);
	if (id != NULL) {
		*part = find_part_ref(disk->parts, disk->part_count, id,
		    parent);
		g_free(id);
	}
	return *part != NULL ? 0 : -1;
}

struct ResultDialogJob {
	PmApp *app;
	GtkMessageType type;
	char title[256];
	char msg[1200];
};

static void
app_destroy_modal(PmApp *app, GtkWidget *dialog)
{
	int guard;

	if (dialog != NULL) {
		gtk_window_set_modal(GTK_WINDOW(dialog), FALSE);
		gtk_grab_remove(dialog);
		gtk_widget_hide(dialog);
		gtk_widget_destroy(dialog);
	}
	for (guard = 0; guard < 16; guard++) {
		GtkWidget *grab = gtk_grab_get_current();

		if (grab == NULL ||
		    (app != NULL && (grab == app->window ||
		    grab == app->queue_window)))
			break;
		gtk_grab_remove(grab);
		if (gtk_grab_get_current() == grab)
			break;
	}
	if (app != NULL && app->window != NULL) {
		GdkDisplay *dpy = gtk_widget_get_display(app->window);

		if (dpy != NULL)
			gdk_display_flush(dpy);
	}
}

static void
on_result_dialog_destroyed(GtkWidget *w, gpointer data)
{
	PmApp *app = data;

	if (app->result_dialog == w)
		app->result_dialog = NULL;
}

static void
on_result_dialog_response(GtkDialog *dialog, gint response_id, gpointer data)
{
	PmApp *app = data;

	(void)response_id;
	if (app->result_dialog == GTK_WIDGET(dialog))
		app->result_dialog = NULL;
	app_destroy_modal(app, GTK_WIDGET(dialog));
	if (app->window != NULL) {
		gtk_widget_set_sensitive(app->window, TRUE);
		gtk_window_present(GTK_WINDOW(app->window));
	}
	app_update_ops_sensitivity(app);
	app_update_plan_bar(app);
}

static void
app_cancel_result_dialog(PmApp *app)
{
	if (app == NULL)
		return;
	if (app->result_idle_id != 0) {
		g_source_remove(app->result_idle_id);
		app->result_idle_id = 0;
	}
	if (app->result_job != NULL) {
		g_free(app->result_job);
		app->result_job = NULL;
	}
	if (app->result_dialog != NULL) {
		GtkWidget *dlg = app->result_dialog;

		app->result_dialog = NULL;
		app_destroy_modal(app, dlg);
	}
}

static gboolean
show_result_dialog_idle(gpointer data)
{
	struct ResultDialogJob *job = data;
	PmApp *app = job->app;
	GtkWidget *dialog;
	char *display;

	app->result_idle_id = 0;
	app->result_job = NULL;
	if (app->window == NULL || !gtk_widget_get_visible(app->window)) {
		g_free(job);
		return G_SOURCE_REMOVE;
	}
	if (app->result_dialog != NULL) {
		GtkWidget *old = app->result_dialog;

		app->result_dialog = NULL;
		app_destroy_modal(app, old);
	}
	dialog = gtk_message_dialog_new(
	    GTK_WINDOW(app->window), GTK_DIALOG_MODAL |
	    GTK_DIALOG_DESTROY_WITH_PARENT, job->type,
	    GTK_BUTTONS_OK, "%s", pm_tr(job->title));
	(void)attach_movable_titlebar(dialog, job->title);
	display = pm_tr_message(job->msg);
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
	    "%s", display);
	g_free(display);
	app->result_dialog = dialog;
	g_signal_connect(dialog, "destroy",
	    G_CALLBACK(on_result_dialog_destroyed), app);
	g_signal_connect(dialog, "response",
	    G_CALLBACK(on_result_dialog_response), app);
	gtk_widget_show_all(dialog);
	gtk_window_present(GTK_WINDOW(dialog));
	g_free(job);
	return G_SOURCE_REMOVE;
}

static void
app_show_result_async(PmApp *app, GtkMessageType type, const char *title,
    const char *msg)
{
	struct ResultDialogJob *job;

	if (app->selftest) {
		if (type == GTK_MESSAGE_ERROR)
			app_error(app, title, msg);
		else
			app_info(app, title, msg);
		return;
	}
	app_cancel_result_dialog(app);
	job = g_new0(struct ResultDialogJob, 1);
	job->app = app;
	job->type = type;
	strlcpy(job->title, title != NULL ? title : "", sizeof job->title);
	strlcpy(job->msg, msg != NULL ? msg : "", sizeof job->msg);
	app->result_job = job;
	app->result_idle_id = g_idle_add(show_result_dialog_idle, job);
}

static void
app_error(PmApp *app, const char *title, const char *msg)
{
	GtkWidget *dialog;

	if (app->selftest) {
		snprintf(app->last_error, sizeof app->last_error,
		    "%s: %s", title, msg);
		printf("SELFTEST INFO error: %s: %s\n", title, msg);
		fflush(stdout);
		return;
	}
	dialog = gtk_message_dialog_new(
	    GTK_WINDOW(app->window), GTK_DIALOG_MODAL |
	    GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR,
	    GTK_BUTTONS_OK, "%s", pm_tr(title));
	(void)attach_movable_titlebar(dialog, title);

	char *display = pm_tr_message(msg);
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
	    "%s", display);
	g_free(display);
	gtk_dialog_run(GTK_DIALOG(dialog));
	app_destroy_modal(app, dialog);
}

static void
app_info(PmApp *app, const char *title, const char *msg)
{
	GtkWidget *dialog;

	if (app->selftest) {
		printf("SELFTEST INFO info: %s: %s\n", title, msg);
		fflush(stdout);
		return;
	}
	dialog = gtk_message_dialog_new(
	    GTK_WINDOW(app->window), GTK_DIALOG_MODAL |
	    GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_INFO,
	    GTK_BUTTONS_OK, "%s", pm_tr(title));
	(void)attach_movable_titlebar(dialog, title);
	char *display = pm_tr_message(msg);
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
	    "%s", display);
	g_free(display);
	gtk_dialog_run(GTK_DIALOG(dialog));
	app_destroy_modal(app, dialog);
}


static char *
resize_dry_run(PmApp *app)
{
	GString *text = g_string_new("");
	PmDisk *disk = app_current_disk(app);
	size_t i;
	if (disk == NULL) return g_string_free(text, FALSE);
	for (i = 0; i < app->plan.count; i++) {
		const PmOperation *op = &app->plan.ops[i];
		PmPartition *p;
		int shrink, ext;
		uint32_t ss;
		char path[128];
		char letter;
		if (op->kind != PM_OP_RESIZE) continue;
		p = find_part_ref(disk->parts, disk->part_count, op->target_id, NULL);
		if (p == NULL) continue;
		shrink = op->size_lba < pm_partition_size_lba(p);
		ss = p->sector_size != 0 ? p->sector_size :
		    (disk->sector_size != 0 ? disk->sector_size : 512);
		ext = strcasecmp(p->fs, "ext2") == 0 || strcasecmp(p->fs, "ext3") == 0 || strcasecmp(p->fs, "ext4") == 0;
		letter = pm_partition_device_letter(p);
		if (app->mode == PM_MODE_IMAGE)
			snprintf(path, sizeof path, "%s",
			    pm_tr("<prywatna kopia FS w /tmp>"));
		else if (letter != '\0')
			snprintf(path, sizeof path, ext ? "/dev/%s%c" : "/dev/r%s%c",
			    disk->name, letter);
		else
			snprintf(path, sizeof path, "<partycja %s; litera wymaga weryfikacji jądra>", p->id);
		if (pm_op_is_left_resize(disk, op)) {
			uint64_t old_start = pm_partition_start_lba(p);
			uint64_t old_size = pm_partition_size_lba(p);
			uint64_t old_end = old_start + old_size;
			int overlap = op->start_lba + old_size > old_start;

			g_string_append_printf(text,
			    "\nDRY RUN %s (powiększanie w lewo): początek LBA %llu → %llu (koniec LBA %llu stały), %llu → %llu sektorów.\n",
			    p->id, (unsigned long long)old_start,
			    (unsigned long long)op->start_lba,
			    (unsigned long long)old_end,
			    (unsigned long long)old_size,
			    (unsigned long long)op->size_lba);
			g_string_append_printf(text,
			    "Etap 1/2 (MOVE): kopiowanie %llu sektorów z LBA %llu na LBA %llu (%s), fsync i weryfikacja sum kontrolnych.\n",
			    (unsigned long long)old_size,
			    (unsigned long long)old_start,
			    (unsigned long long)op->start_lba,
			    pm_tr(overlap ? "obszar nakładający się" : "bez nakładania"));
			ui_string_append(text,
			    "Etap 2/2 (GROW): zapis nowych granic i powiększenie systemu plików:\n");
		} else {
			g_string_append_printf(text, "\nDRY RUN %s: początek LBA %llu (stały), %llu → %llu sektorów.\n",
			    p->id, (unsigned long long)pm_partition_start_lba(p),
			    (unsigned long long)pm_partition_size_lba(p), (unsigned long long)op->size_lba);
		}
		if (ext && (shrink || op->grow_fs)) {
			if (!shrink && app->mode != PM_MODE_IMAGE)
				ui_string_append(text, "Najpierw zapis większych granic i weryfikacja jądra.\n");
			g_string_append_printf(text,
			    "/usr/local/sbin/e2fsck -fn %s\n/usr/local/sbin/resize2fs %s %llu\n"
			    "/usr/local/sbin/e2fsck -fn %s\nOdczyt superbloku: dokładny rozmiar i granice FS.\n",
			    path, path, (unsigned long long)(op->size_lba * ss / 4096), path);
			if (shrink) ui_string_append(text, "Dopiero potem zmniejszenie granic partycji.\n");
		} else if (strcasecmp(p->fs, "NTFS") == 0 && p->fs_confirmed && (shrink || op->grow_fs)) {
			if (!shrink && app->mode != PM_MODE_IMAGE)
				ui_string_append(text, "Najpierw zapis większych granic i weryfikacja jądra.\n");
			g_string_append_printf(text,
			    "/usr/local/sbin/ntfsresize -f -P -n -s %llu %s\n"
			    "/usr/local/sbin/ntfsresize -f -P -s %llu %s\n"
			    "Odczyt sektora rozruchowego NTFS: weryfikacja rozmiaru FS.\n",
			    (unsigned long long)(op->size_lba * ss), path,
			    (unsigned long long)(op->size_lba * ss), path);
			if (shrink) ui_string_append(text, "Dopiero potem zmniejszenie granic partycji.\n");
		} else if (pm_fs_is_fat(p->fs) && (shrink || op->grow_fs)) {
			if (!shrink && app->mode != PM_MODE_IMAGE)
				ui_string_append(text, "Najpierw zapis większych granic i weryfikacja jądra.\n");
			g_string_append_printf(text,
			    "Weryfikacja tablicy alokacji klastrów FAT i aktualizacja BPB/FSInfo (%s → %llu B).\n",
			    path, (unsigned long long)(op->size_lba * ss));
			if (shrink) ui_string_append(text, "Dopiero potem zmniejszenie granic partycji.\n");
		} else if (shrink && strcasecmp(p->fs, "ffsv1") == 0) {
			const char *tool = pm_shrink_tool_path(p->fs, app->mode == PM_MODE_IMAGE);
			if (tool != NULL)
				g_string_append_printf(text,
				    "Kontrola integralności i miejsca → %s -y -s %llu %s → weryfikacja FS → zmniejszenie granic partycji.\n",
				    tool, (unsigned long long)op->size_lba, path);
			else
				ui_string_append(text, "Brak zaufanego narzędzia SHRINK dla ffsv1.\n");
		} else if (shrink && pm_fs_can_shrink_offline(p->fs, app->mode == PM_MODE_IMAGE)) {
			g_string_append_printf(text,
			    "Migracja offline %s: fsck → utworzenie mniejszego FS (%llu B) → migracja danych i metadanych → weryfikacja SHA-256 i fsck → zapis zweryfikowanego FS → zmniejszenie granic partycji.\n",
			    p->fs, (unsigned long long)(op->size_lba * ss));
		} else if (op->grow_fs &&
		    (strcasecmp(p->fs, "ufs1") == 0 || strcasecmp(p->fs, "ufs2") == 0 ||
		    strcasecmp(p->fs, "ffsv1") == 0 || strcasecmp(p->fs, "ffsv2") == 0)) {
			const char *tool = pm_grow_tool_path(p->fs, app->mode == PM_MODE_IMAGE);
			uint64_t sectors = op->size_lba * (uint64_t)ss /
			    ((strcasecmp(p->fs, "ufs1") == 0 || strcasecmp(p->fs, "ufs2") == 0) ? 512 : ss);
			if (tool != NULL)
				g_string_append_printf(text,
				    "Granice → %s -y -s %llu %s; ponowny odczyt i weryfikacja FS.\n",
				    tool, (unsigned long long)sectors, path);
			else
				g_string_append_printf(text,
				    "Brak zaufanego narzędzia GROW dla %s.\n", p->fs);
		} else if (op->grow_fs)
			g_string_append_printf(text, "Granice → /sbin/fsck_ffs -fn %s → /sbin/growfs -y %s → /sbin/fsck_ffs -fn %s; odczyt rozmiaru FFS.\n", path, path, path);
		else if (shrink)
			ui_string_append(text, "Pełny odczyt i potwierdzenie pustego obszaru → zmniejszenie granic.\n");
		else
			ui_string_append(text, "Powiększenie samych granic; FS zachowuje dotychczasowy rozmiar.\n");
		ui_string_append(text, app->mode == PM_MODE_IMAGE ?
		    "Zapis tablicy/disklabel w kopii obrazu → ponowny odczyt → atomowa podmiana.\n" :
		    "Zapis tablicy/disklabel bezpośrednio przez backend doas → ponowny odczyt i weryfikacja.\n");
		if (pm_op_is_left_resize(disk, op))
			ui_string_append(text,
			    "W razie błędu dalsze etapy zostaną zatrzymane z raportem rzeczywistego stanu częściowego (bez fikcyjnego cofania).\n");
	}
	return g_string_free(text, FALSE);
}

static gboolean
app_confirm(PmApp *app, gboolean preview, const char *title, const char *msg)
{
	GtkWidget *dialog;

	/* Automatyczny test może kliknąć prawdziwy przycisk bez okna dialogu. */
	if (app->selftest && getenv("PM_SELFTEST_CONFIRM") != NULL)
		return TRUE;
	dialog = gtk_message_dialog_new(
	    GTK_WINDOW(app->window), GTK_DIALOG_MODAL |
	    GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_QUESTION,
	    GTK_BUTTONS_YES_NO, "%s", pm_tr(title));
	(void)attach_movable_titlebar(dialog, title);
	gint response;

	{
		char *dry = preview ? resize_dry_run(app) : g_strdup("");
		gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s%s", pm_tr(msg), dry);
		g_free(dry);
	}
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	app_destroy_modal(app, dialog);
	return response == GTK_RESPONSE_YES;
}

static int
app_validate_plan(PmApp *app, const PmPlan *plan, char *err, size_t errlen)
{
	PmDisk *disk = app_current_disk(app);

	if (disk == NULL) {
		snprintf(err, errlen, "Brak wybranego dysku");
		return -1;
	}
	pm_backend_caps_probe(&app->caps);
	if (app->mode == PM_MODE_IMAGE) {
		app->caps.image_backend = disk->write_allowed;
		app->caps.device_backend = 0;
		app->caps.device_writable = 0;
	} else if (app->mode == PM_MODE_DEVICE ||
	    app->mode == PM_MODE_MANAGER) {
		if (!disk->write_allowed) {
			snprintf(err, errlen,
			    "Niepełny lub niezweryfikowany odczyt dysku %s — "
			    "planowanie zapisu jest zablokowane. Odśwież dysk "
			    "albo sprawdź pm-priv-helper.", disk->name);
			return -1;
		}
		app->caps.image_backend = 0;
		app->caps.device_backend = 1;
		/* Planowanie jest dozwolone; realny zapis wymaga doas. */
		app->caps.device_writable = 1;
	} else if (app->mode == PM_MODE_READONLY) {
		snprintf(err, errlen,
		    "Podgląd diagnostyczny (--read-only) nie wykonuje operacji");
		return -1;
	} else {
		snprintf(err, errlen,
		    "Operacje są niedostępne w trybie demonstracyjnym");
		return -1;
	}
	return pm_plan_validate(disk, plan, &app->caps, err, errlen);
}

static void app_update_queue_window(PmApp *app);

static void
app_select_part_by_id(PmApp *app, const char *id)
{
	GtkTreeIter iter;
	GtkTreePath *path;
	GtkTreeSelection *sel;

	if (app == NULL || app->part_store == NULL || id == NULL ||
	    id[0] == '\0')
		return;
	if (!find_iter_by_id(GTK_TREE_MODEL(app->part_store), &iter, id))
		return;
	path = gtk_tree_model_get_path(GTK_TREE_MODEL(app->part_store),
	    &iter);
	sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->part_view));
	gtk_tree_selection_select_path(sel, path);
	gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(app->part_view), path,
	    NULL, FALSE, 0, 0);
	gtk_tree_path_free(path);
}

static void
app_queue_ops(PmApp *app, const PmOperation *ops, size_t count)
{
	PmPlan candidate;
	char err[512];
	size_t i;

	if (app->mode == PM_MODE_DEMO) {
		app_error(app, "Operacje niedostępne",
		    "Tryb demonstracyjny nie wykonuje operacji.");
		return;
	}
	if (count == 0)
		return;
	candidate = app->plan;
	for (i = 0; i < count; i++) {
		if (pm_plan_add(&candidate, &ops[i], err, sizeof err) != 0) {
			app_error(app, "Nie można dodać operacji", err);
			return;
		}
	}
	if (app_validate_plan(app, &candidate, err, sizeof err) != 0) {
		app_error(app, "Operacja odrzucona przez walidację", err);
		return;
	}
	app->plan = candidate;
	app_queue_changed(app);
	app_set_status(app, "Dodano %zu operacji do kolejki (%zu).",
	    count, app->plan.count);
}

static void
app_queue_op(PmApp *app, const PmOperation *op)
{
	app_queue_ops(app, op, 1);
}

static void
app_queue_changed(PmApp *app)
{
	char label[96];
	char keep[PM_NAME_LEN] = "";
	PmPartition *sel = NULL;

	if (app_selected_part(app, &sel, NULL) == 0 && sel != NULL)
		snprintf(keep, sizeof keep, "%s", sel->id);
	snprintf(label, sizeof label, "Kolejka operacji (%zu)…",
	    app->plan.count);
	if (app->menu_queue != NULL)
		gtk_menu_item_set_label(GTK_MENU_ITEM(app->menu_queue), label);
	app_update_plan_bar(app);
	if (app->current >= 0)
		app_select_disk(app, app->current);
	if (keep[0] != '\0')
		app_select_part_by_id(app, keep);
	app_update_queue_window(app);
	app_update_ops_sensitivity(app);
}

static uint64_t
mib_sectors(const PmDisk *disk)
{
	uint32_t ss = disk->sector_size != 0 ? disk->sector_size : 512;
	uint64_t n = 1048576ULL / ss;

	return n != 0 ? n : 2048;
}

static PmPartition *
find_created_top(PmDisk *disk, PmKind kind, uint64_t start_lba,
    uint64_t size_lba)
{
	ssize_t i;

	for (i = (ssize_t)disk->part_count - 1; i >= 0; i--) {
		PmPartition *p = &disk->parts[i];

		if (p->kind == kind &&
		    pm_partition_start_lba(p) == start_lba &&
		    pm_partition_size_lba(p) == size_lba)
			return p;
	}
	return NULL;
}

static PmPartition *
find_created_child(PmDisk *disk, const char *parent_id, uint64_t start_lba,
    uint64_t size_lba)
{
	size_t i, j;

	for (i = 0; i < disk->part_count; i++) {
		if (strcmp(disk->parts[i].id, parent_id) != 0)
			continue;
		for (j = 0; j < disk->parts[i].child_count; j++) {
			PmPartition *c = &disk->parts[i].children[j];

			if (pm_partition_start_lba(c) == start_lba &&
			    pm_partition_size_lba(c) == size_lba)
				return c;
		}
	}
	return NULL;
}

/*
 * Dodaje CREATE do kolejki, a gdy użytkownik wybrał formatowanie, także
 * wynikający z niego FORMAT. Dla nowej partycji OpenBSD w tablicy GPT/MBR
 * OpenBSD wymaga wpisu disklabel, dlatego najpierw powstaje partycja
 * wewnętrzna a-p obejmująca kontener, a FORMAT dotyczy właśnie jej.
 * Wszystkie powiązane operacje są walidowane razem, przed dodaniem.
 */
static void
app_queue_create(PmApp *app, const PmOperation *create, int do_format,
    const char *fs)
{
	PmOperation ops[3];
	PmDisk sim;
	PmPartition *created = NULL, *child = NULL;
	char err[512];
	size_t n = 0, i;

	ops[n++] = *create;
	/*
	 * Kontener OpenBSD nie jest systemem plików. FS wybiera się dla
	 * wpisu disklabel, więc w opisie planu kontener pozostaje pusty.
	 */
	if (do_format && create->level != PM_KIND_LABEL &&
	    create->level != PM_KIND_LOGICAL &&
	    pm_type_is_openbsd(create->type, create->type_guid,
	    create->mbr_type))
		ops[0].fs[0] = '\0';
	if (do_format) {
		PmDisk *base = app_display_disk(app);

		if (base == NULL ||
		    pm_disk_clone(&sim, base) != 0) {
			app_error(app, "Brak dysku",
			    "Nie można zbudować podglądu operacji.");
			return;
		}
		if (pm_op_apply_model(&sim, create, err, sizeof err) != 0) {
			app_error(app, "Nie można zaplanować partycji", err);
			pm_disk_free(&sim);
			return;
		}
		if (create->level == PM_KIND_LABEL ||
		    create->level == PM_KIND_LOGICAL) {
			created = find_created_child(&sim,
			    create->parent_id, create->start_lba,
			    create->size_lba);
		} else {
			created = find_created_top(&sim, create->level,
			    create->start_lba, create->size_lba);
		}
		if (created == NULL) {
			app_error(app, "Nie można zaplanować formatowania",
			    "Nie odnaleziono nowo utworzonej partycji w "
			    "modelu podglądu.");
			pm_disk_free(&sim);
			return;
		}
		if (create->level != PM_KIND_LABEL &&
		    create->level != PM_KIND_LOGICAL &&
		    pm_type_is_openbsd(create->type, create->type_guid,
		    create->mbr_type)) {
			uint64_t align = pm_disk_alignment_lba(&sim);
			uint64_t cstart = pm_partition_start_lba(created);
			uint64_t cend = cstart +
			    pm_partition_size_lba(created);
			uint64_t lstart = pm_align_up(cstart + 1, align);
			uint64_t lsize;

			if (lstart >= cend ||
			    cend - lstart < align) {
				app_error(app,
				    "Kontener OpenBSD jest za mały",
				    "Po odjęciu obszaru etykiety nie "
				    "pozostaje co najmniej 1 MiB na "
				    "partycję disklabel.");
				pm_disk_free(&sim);
				return;
			}
			lsize = pm_align_down(cend - lstart, align);
			memset(&ops[n], 0, sizeof ops[n]);
			ops[n].kind = PM_OP_CREATE;
			ops[n].level = PM_KIND_LABEL;
			snprintf(ops[n].parent_id,
			    sizeof ops[n].parent_id, "%s", created->id);
			snprintf(ops[n].type, sizeof ops[n].type,
			    "disklabel");
			snprintf(ops[n].fs, sizeof ops[n].fs, "%s",
			    fs != NULL ? fs : "ffs");
			ops[n].start_lba = lstart;
			ops[n].size_lba = lsize;
			if (pm_op_apply_model(&sim, &ops[n], err,
			    sizeof err) != 0) {
				app_error(app,
				    "Nie można utworzyć partycji disklabel",
				    err);
				pm_disk_free(&sim);
				return;
			}
			child = find_created_child(&sim, created->id,
			    lstart, lsize);
			if (child == NULL) {
				app_error(app,
				    "Nie można utworzyć partycji disklabel",
				    "Brak wpisu w modelu podglądu.");
				pm_disk_free(&sim);
				return;
			}
			n++;
			created = child;
		}
		memset(&ops[n], 0, sizeof ops[n]);
		ops[n].kind = PM_OP_FORMAT;
		snprintf(ops[n].target_id, sizeof ops[n].target_id, "%s",
		    created->id);
		snprintf(ops[n].fs, sizeof ops[n].fs, "%s",
		    fs != NULL ? fs : "ffs");
		n++;
		pm_disk_free(&sim);
	}
	/* walidacja całej trójki (CREATE [+ disklabel] + FORMAT) */
	{
		PmPlan candidate = app->plan;

		for (i = 0; i < n; i++) {
			if (pm_plan_add(&candidate, &ops[i], err,
			    sizeof err) != 0) {
				app_error(app, "Nie można dodać operacji",
				    err);
				return;
			}
		}
		if (app_validate_plan(app, &candidate, err,
		    sizeof err) != 0) {
			app_error(app, "Operacja odrzucona przez walidację",
			    err);
			return;
		}
		app->plan = candidate;
	}
	app_queue_changed(app);
	app_set_status(app, "Dodano %zu operacji do kolejki (%zu).",
	    n, app->plan.count);
}

struct CreateCtx {
	GtkWidget *start;
	GtkWidget *size;
	uint64_t free_start_lba;
	uint64_t free_size_lba;
	uint64_t mib_lba;
	GtkWidget *purpose;
	GtkWidget *level;
	GtkWidget *type;
	GtkWidget *fs;
	GtkWidget *format;
	GtkWidget *guid_entry;
	GtkWidget *guid_label;
	GtkWidget *mbr_entry;
	GtkWidget *mbr_label;
	GtkWidget *fs_note;
	PmScheme scheme;
	GtkWidget *dialog;
	int label_mode;
	int image_backend;
	int format_was_available;
};

static void
create_start_changed(GtkSpinButton *spin, gpointer data)
{
	struct CreateCtx *ctx = data;
	uint64_t start_lba, offset_mib, free_mib, avail_mib;

	if (ctx == NULL || ctx->size == NULL)
		return;
	start_lba = (uint64_t)gtk_spin_button_get_value(spin) * ctx->mib_lba;
	offset_mib = start_lba > ctx->free_start_lba ?
	    (start_lba - ctx->free_start_lba) / ctx->mib_lba : 0;
	free_mib = ctx->free_size_lba / ctx->mib_lba;
	if (offset_mib >= free_mib) {
		gtk_spin_button_set_range(GTK_SPIN_BUTTON(ctx->size), 1.0, 1.0);
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(ctx->size), 1.0);
		return;
	}
	avail_mib = free_mib - offset_mib;
	gtk_spin_button_set_range(GTK_SPIN_BUTTON(ctx->size), 1.0,
	    (double)avail_mib);
	if (gtk_spin_button_get_value(GTK_SPIN_BUTTON(ctx->size)) >
	    (double)avail_mib)
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(ctx->size),
		    (double)avail_mib);
}

static const char *
format_reason(const char *type, PmScheme scheme)
{
	if (scheme == PM_SCHEME_MBR) {
		if (!strcmp(type, "FreeBSD UFS"))
			return "MBR 0xA5 to kontener FreeBSD. UFS1/UFS2 wymagają w OPENParted typu FreeBSD UFS na GPT.";
		if (!strcmp(type, "NetBSD FFS"))
			return "MBR 0xA9 to kontener NetBSD. FFSv1/FFSv2 wymagają w OPENParted typu NetBSD FFS na GPT.";
	}
	if (!strcmp(type, "OpenBSD"))
		return "Dla FFS utwórz podstawowy kontener OpenBSD z disklabel.";
	if (!strcmp(type, "FreeBSD"))
		return "Kontener FreeBSD nie jest partycją FreeBSD UFS. Wybierz typ FreeBSD UFS na GPT.";
	if (!strcmp(type, "Apple APFS"))
		return "Brak formatera APFS. Dla HFS lub HFS+ wybierz typ Apple HFS+.";
	return "Brak obsługi formatowania dla tego typu partycji.";
}

static int
format_matches(const char *type, PmScheme scheme, const char *fs)
{
	const PmPartitionType *required = pm_format_type(fs);

	if (pm_fs_is_ffs(fs))
		return !strcmp(type, "OpenBSD") || !strcmp(type, "__label_ffs__");
	if (pm_fs_is_fat(fs)) {
		if (!strcmp(type, "__label_fat__"))
			return 1;
		if (!strcmp(type, "EFI System"))
			return !strcmp(fs, "FAT32");
		if (scheme == PM_SCHEME_GPT)
			return !strcmp(type, "Microsoft Basic Data");
		return !strcmp(type, fs);
	}
	if (!strcmp(fs, "NTFS"))
		return !strcmp(type, "Microsoft Basic Data") ||
		    !strcmp(type, "Windows Recovery") || !strcmp(type, "NTFS");
	if (!strcmp(fs, "ext2") || !strcmp(fs, "ext3") || !strcmp(fs, "ext4"))
		return !strcmp(type, "Linux filesystem") ||
		    !strcmp(type, "__label_ext__") ||
		    !strcmp(type, "Linux home") || !strcmp(type, "Linux root");
	return required && !strcmp(type, required->name) &&
	    (!pm_fs_foreign_ufs(fs) || scheme == PM_SCHEME_GPT);
}

static void
create_format_update(struct CreateCtx *ctx)
{
	const char *fsid = gtk_combo_box_get_active_id(GTK_COMBO_BOX(ctx->fs));
	const char *type = gtk_combo_box_get_active_id(GTK_COMBO_BOX(ctx->type));
	int active, available = fsid && *fsid && pm_fs_available(fsid, ctx->image_backend);

	if (!available) {
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->format),
		    FALSE);
		ctx->format_was_available = 0;
	} else if (!ctx->format_was_available) {
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->format),
		    TRUE);
		ctx->format_was_available = 1;
	}
	gtk_widget_set_sensitive(ctx->format, available);
	active = available && gtk_toggle_button_get_active(
	    GTK_TOGGLE_BUTTON(ctx->format));
	if (ctx->dialog) {
		int valid = !active || !pm_format_type(fsid) ||
		    pm_format_geometry(fsid, (uint64_t)gtk_spin_button_get_value(
		    GTK_SPIN_BUTTON(ctx->size)) << 20, (1U << 20) / ctx->mib_lba);

		gtk_dialog_set_response_sensitive(GTK_DIALOG(ctx->dialog), GTK_RESPONSE_OK, valid);
		if (!valid) {
			gtk_label_set_text(GTK_LABEL(ctx->fs_note),
			    !strcmp(fsid, "xfs") ? "XFS wymaga co najmniej 300 MiB." :
			    pm_fs_foreign_ufs(fsid) ? "UFS/FFS wymaga co najmniej 8 MiB." :
			    "Format nie obsługuje tego rozmiaru partycji lub sektora.");
			return;
		}
	}
	if (ctx->fs_note != NULL) {
		if (type && gtk_tree_model_iter_n_children(
		    gtk_combo_box_get_model(GTK_COMBO_BOX(ctx->fs)), NULL) == 1) {
			const char *def = pm_type_default_fs(type);
			gtk_label_set_text(GTK_LABEL(ctx->fs_note),
			    *def && !pm_fs_available(def, ctx->image_backend) &&
			    format_matches(type, ctx->scheme, def) ?
			    "Brak narzędzia do formatowania. Można utworzyć samą partycję." :
			    format_reason(type, ctx->scheme));
		} else if (active) {
			gtk_label_set_text(GTK_LABEL(ctx->fs_note),
			    "Formatowanie zostanie wykonane w kolejce po "
			    "utworzeniu partycji (CREATE + FORMAT).");
		} else if (available) {
			gtk_label_set_text(GTK_LABEL(ctx->fs_note),
			    "Partycja zostanie utworzona bez formatowania "
			    "(tylko wpis tablicy).");
		} else {
			gtk_label_set_text(GTK_LABEL(ctx->fs_note),
			    "Partycja zostanie utworzona bez formatowania.");
		}
	}
}

static void
create_fs_fill(struct CreateCtx *ctx, const char *type, const char *suggested)
{
	GtkComboBoxText *combo = GTK_COMBO_BOX_TEXT(ctx->fs);
	const PmFsType *fs;
	size_t n, i;

	gtk_combo_box_text_remove_all(combo);
	gtk_combo_box_text_append(combo, "", "brak (niesformatowana)");
	fs = pm_fs_table(&n);
	if (!strcmp(type, "OpenBSD") && ctx->level &&
	    !g_strcmp0(gtk_combo_box_get_active_id(GTK_COMBO_BOX(ctx->level)), "logical"))
		n = 0;
	for (i = 0; i < n; i++)
		if (format_matches(type, ctx->scheme, fs[i].id) &&
		    pm_fs_available(fs[i].id, ctx->image_backend))
			gtk_combo_box_text_append(combo, fs[i].id, fs[i].label);
	if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), suggested))
		gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
	create_format_update(ctx);
}

static void
create_custom_update(struct CreateCtx *ctx)
{
	const char *id;
	int guid = 0, mbr = 0;

	if (ctx == NULL || ctx->type == NULL)
		return;
	id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(ctx->type));
	if (id != NULL && strcmp(id, "__custom_gpt__") == 0)
		guid = 1;
	if (id != NULL && strcmp(id, "__custom_mbr__") == 0)
		mbr = 1;
	if (ctx->guid_label != NULL)
		gtk_widget_set_visible(ctx->guid_label, guid);
	if (ctx->guid_entry != NULL)
		gtk_widget_set_visible(ctx->guid_entry, guid);
	if (ctx->mbr_label != NULL)
		gtk_widget_set_visible(ctx->mbr_label, mbr);
	if (ctx->mbr_entry != NULL)
		gtk_widget_set_visible(ctx->mbr_entry, mbr);
}

static void
create_type_changed(GtkComboBox *combo, gpointer data)
{
	struct CreateCtx *ctx = data;
	const char *id;
	const char *suggested;

	if (ctx == NULL)
		return;
	id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(combo));
	create_custom_update(ctx);
	if (!id)
		return;
	if (!strcmp(id, "__label_ffs__"))
		suggested = "ffs";
	else
		suggested = pm_type_default_fs(id);
	create_fs_fill(ctx, id, suggested);
}

static int
purpose_matches(const char *purpose, const char *type)
{
	if (!strcmp(purpose, "custom"))
		return 1;
	if (!strcmp(purpose, "windows") || !strcmp(purpose, "data"))
		return !strcmp(type, "Microsoft Basic Data") ||
		    g_str_has_prefix(type, "FAT") ||
		    (!strcmp(purpose, "windows") && (!strcmp(type, "Microsoft Reserved") ||
		    !strcmp(type, "Windows Recovery")));
	if (!strcmp(purpose, "macos"))
		return g_str_has_prefix(type, "Apple ");
	return !strncasecmp(type, purpose, strlen(purpose));
}

static void
create_fill_types(struct CreateCtx *ctx, const char *purpose)
{
	const PmPartitionType *t;
	size_t n, i;

	if (ctx == NULL || ctx->type == NULL)
		return;
	gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(ctx->type));
	if (ctx->label_mode) {
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ctx->type),
		    "__label_ffs__", "OpenBSD FFS (a-p)");
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ctx->type),
		    "__label_swap__", "OpenBSD swap (a-p)");
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ctx->type),
		    "__label_unused__", "OpenBSD unused (a-p)");
		gtk_combo_box_set_active(GTK_COMBO_BOX(ctx->type), 0);
		return;
	}
	t = pm_type_table(&n);
	for (i = 0; i < n; i++) {
		if (ctx->level && !g_strcmp0(gtk_combo_box_get_active_id(
		    GTK_COMBO_BOX(ctx->level)), "logical") &&
		    !strcmp(t[i].name, "Extended"))
			continue;
		if (!t[i].gui_visible || !purpose_matches(purpose, t[i].name) ||
		    (ctx->scheme == PM_SCHEME_GPT && !strcmp(t[i].name, "FAT32")))
			continue;
		if (ctx->scheme == PM_SCHEME_GPT && t[i].gpt_guid[0] == '\0')
			continue;
		if (ctx->scheme == PM_SCHEME_MBR && t[i].mbr_type == 0)
			continue;
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ctx->type),
		    t[i].name, t[i].name);
	}
	if (!strcmp(purpose, "custom"))
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(ctx->type),
		    ctx->scheme == PM_SCHEME_GPT ? "__custom_gpt__" : "__custom_mbr__",
		    ctx->scheme == PM_SCHEME_GPT ? "Własny GPT (GUID)…" : "Własny MBR (kod)…");
	gtk_combo_box_set_active(GTK_COMBO_BOX(ctx->type), 0);
}

static void
create_apply_purpose(struct CreateCtx *ctx, const char *purpose)
{
	create_fill_types(ctx, purpose);
	if (ctx->label_mode)
		return;
	if (!strcmp(purpose, "data")) {
		if (ctx->scheme == PM_SCHEME_MBR)
			gtk_combo_box_set_active_id(GTK_COMBO_BOX(ctx->type), "FAT32");
		else
			gtk_combo_box_set_active_id(GTK_COMBO_BOX(ctx->fs), "FAT32");
	} else if (!strcmp(purpose, "windows"))
		gtk_combo_box_set_active_id(GTK_COMBO_BOX(ctx->fs), "NTFS");
}

static void
create_purpose_changed(GtkComboBox *combo, gpointer data)
{
	struct CreateCtx *ctx = data;
	const char *id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(combo));

	create_apply_purpose(ctx, id);
}

static void
create_level_changed(GtkComboBox *combo, gpointer data)
{
	struct CreateCtx *ctx = data;

	ctx->label_mode = g_strcmp0(gtk_combo_box_get_active_id(combo), "label") == 0;
	gtk_widget_set_sensitive(ctx->purpose, !ctx->label_mode);
	if (ctx->label_mode)
		gtk_combo_box_set_active_id(GTK_COMBO_BOX(ctx->purpose), "openbsd");
	create_apply_purpose(ctx,
	    gtk_combo_box_get_active_id(GTK_COMBO_BOX(ctx->purpose)));
}


static void
selftest_foreign_form(int *failures)
{
	struct CreateCtx ctx = {0};
	static const struct {
		const char *purpose, *type, *formats;
	} cases[] = {
		{ "freebsd", "FreeBSD UFS", "ufs1 ufs2" },
		{ "netbsd", "NetBSD FFS", "ffsv1 ffsv2" },
		{ "macos", "Apple HFS+", "hfs hfsplus" },
		{ "openbsd", "OpenBSD", "ffs FFS1 FFS2" },
		{ "linux", "Linux filesystem", "ext2 ext3 ext4 f2fs nilfs2 btrfs xfs" },
		{ "linux", "Linux swap", "linux-swap" },
		{ "windows", "Microsoft Basic Data", "NTFS exFAT udf" },
		{ "efi", "EFI System", "FAT32" },
		{ "data", "FAT12", "FAT12" },
		{ "data", "FAT16", "FAT16" },
		{ "data", "FAT32", "FAT32" },
	};
	size_t i;
	int gpt;

	ctx.image_backend = 1;
	ctx.type = gtk_combo_box_text_new();
	ctx.fs = gtk_combo_box_text_new();
	ctx.format = gtk_check_button_new();
	ctx.fs_note = gtk_label_new(NULL);
	g_signal_connect(ctx.type, "changed", G_CALLBACK(create_type_changed), &ctx);
	g_signal_connect_swapped(ctx.fs, "changed", G_CALLBACK(create_format_update), &ctx);
	for (gpt = 0; gpt <= 1; gpt++) {
		ctx.scheme = gpt ? PM_SCHEME_GPT : PM_SCHEME_MBR;
		for (i = 0; i < G_N_ELEMENTS(cases); i++) {
			const char *type = cases[i].type, *ids = cases[i].formats;
			char **list;
			int ok, count = 1, j;

			if (gpt && g_str_has_prefix(type, "FAT"))
				continue;
			if (gpt && !strcmp(type, "Microsoft Basic Data"))
				ids = "NTFS exFAT udf FAT12 FAT16 FAT32 FAT";
			create_apply_purpose(&ctx, cases[i].purpose);
			ok = gtk_combo_box_set_active_id(GTK_COMBO_BOX(ctx.type), type);
			if (!gpt && (i == 0 || i == 1)) {
				ids = "";
				ok &= strstr(gtk_label_get_text(GTK_LABEL(ctx.fs_note)), "GPT") != NULL;
			}
			list = g_strsplit(ids, " ", -1);
			for (j = 0; list[j]; j++) {
				int enabled = pm_fs_available(list[j], 1);
				count += enabled;
				ok &= gtk_combo_box_set_active_id(GTK_COMBO_BOX(ctx.fs),
				    list[j]) == enabled;
				if (enabled)
					ok &= gtk_widget_get_sensitive(ctx.format);
			}
			g_strfreev(list);
			ok &= gtk_tree_model_iter_n_children(gtk_combo_box_get_model(
			    GTK_COMBO_BOX(ctx.fs)), NULL) == count;
			ok &= gtk_combo_box_set_active_id(GTK_COMBO_BOX(ctx.fs), "") &&
			    !gtk_widget_get_sensitive(ctx.format);
			printf("SELFTEST %s FOREIGN-GUI: %s %s\n",
			    ok ? "OK  " : "FAIL", gpt ? "GPT" : "MBR", type);
			if (!ok)
				(*failures)++;
		}
	}
	gtk_widget_destroy(ctx.type);
	gtk_widget_destroy(ctx.fs);
	gtk_widget_destroy(ctx.format);
	gtk_widget_destroy(ctx.fs_note);
}

static void
on_create_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;
	PmDisk *disk = app_display_disk(app);
	PmPartition *sel = NULL, *sel_parent = NULL;
	PmFreeRegion free_reg;
	char err[512];
	char fsbuf[PM_TYPE_LEN] = "";
	char chosen_fs[PM_TYPE_LEN] = "";
	uint64_t ms, free_mib, max_mib;
	int do_format = 0;
	GtkWidget *dialog, *grid, *purpose_combo, *level_combo = NULL;
	GtkWidget *type_combo, *fs_combo, *format_check;
	GtkWidget *guid_label, *guid_entry, *mbr_label, *mbr_entry;
	GtkWidget *fs_note;
	GtkWidget *start_spin, *size_spin, *name_entry, *free_label;
	GtkWidget *label;
	struct CreateCtx ctx;
	char *parent_label_id = NULL;
	char *parent_ext_id = NULL;
	int can_label = 0, label_default = 0;
	int can_logical = 0, logical_default = 0, logical_mode = 0;
	int label_mode = 0, custom_gpt = 0, custom_mbr = 0;
	unsigned int mbr_code = 0;
	gint response;
	PmOperation op;

	(void)w;
	if (disk == NULL)
		return;
	if (disk->scheme == PM_SCHEME_NONE) {
		app_error(app, "Brak tablicy partycji",
		    "Najpierw utwórz tablicę GPT albo MBR (menu Operacje).");
		return;
	}
	ms = mib_sectors(disk);
	(void)app_selected_part(app, &sel, &sel_parent);
	if (app->has_selected_free && app->selected_free_parent[0] != '\0') {
		size_t pi;
		for (pi = 0; pi < disk->part_count; pi++) {
			if (strcmp(disk->parts[pi].id, app->selected_free_parent) == 0) {
				if (pm_is_mbr_extended(&disk->parts[pi])) {
					parent_ext_id = disk->parts[pi].id;
					can_logical = 1;
					logical_default = 1;
				} else if (pm_is_openbsd_container(&disk->parts[pi])) {
					parent_label_id = disk->parts[pi].id;
					can_label = 1;
					label_default = 1;
				}
				break;
			}
		}
	} else if (sel != NULL) {
		if ((sel->kind == PM_KIND_GPT || sel->kind == PM_KIND_MBR) &&
		    pm_type_is_openbsd(sel->type, sel->type_guid,
		    sel->mbr_type)) {
			parent_label_id = sel->id;
			can_label = 1;
			label_default = 1;
		} else if (sel_parent != NULL &&
		    pm_type_is_openbsd(sel_parent->type,
		    sel_parent->type_guid, sel_parent->mbr_type)) {
			parent_label_id = sel_parent->id;
			can_label = 1;
			label_default = 1;
		} else if (pm_is_mbr_extended(sel)) {
			parent_ext_id = sel->id;
			can_logical = 1;
			logical_default = 1;
		} else if (sel_parent != NULL && pm_is_mbr_extended(sel_parent)) {
			parent_ext_id = sel_parent->id;
			can_logical = 1;
			logical_default = 1;
		}
	}
	if (app->has_selected_free && app->selected_free.size_lba >= ms) {
		free_reg = app->selected_free;
	} else if (pm_plan_largest_free(disk,
	    label_default ? parent_label_id :
	    (logical_default ? parent_ext_id : NULL),
	    &free_reg, err, sizeof err) != 0) {
		app_error(app, "Brak wolnego miejsca", err);
		return;
	}
	if (disk->scheme == PM_SCHEME_MBR && !label_default && !logical_default &&
	    pm_mbr_primary_count(disk) >= 4) {
		int has_ext = 0;
		size_t pi;
		for (pi = 0; pi < disk->part_count; pi++) {
			if (pm_is_mbr_extended(&disk->parts[pi])) {
				has_ext = 1;
				break;
			}
		}
		if (!has_ext) {
			GtkWidget *md = gtk_message_dialog_new(GTK_WINDOW(app->window),
			    GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
			    GTK_MESSAGE_INFO, GTK_BUTTONS_NONE,
			    "%s", pm_tr("Wszystkie 4 sloty podstawowe MBR są zajęte"));
			(void)attach_movable_titlebar(md,
			    "Wszystkie 4 sloty podstawowe MBR są zajęte");
			gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(md),
			    "%s", pm_tr("Na tym dysku nie ma jeszcze partycji rozszerzonej (Extended), "
			    "więc nie można bezpośrednio utworzyć piątej partycji MBR.\n\n"
			    "Możesz uruchomić świadomą reorganizację MBR, aby bezpiecznie "
			    "skonwertować jedną z partycji podstawowych w logiczną (z kopią "
			    "i weryfikacją danych) oraz utworzyć kontener Extended obejmujący "
			    "wolne miejsce."));
			gtk_dialog_add_button(GTK_DIALOG(md), pm_tr("Anuluj"), GTK_RESPONSE_CANCEL);
			gtk_dialog_add_button(GTK_DIALOG(md), "Reorganizuj MBR…", GTK_RESPONSE_ACCEPT);
			response = gtk_dialog_run(GTK_DIALOG(md));
			gtk_widget_destroy(md);
			if (response == GTK_RESPONSE_ACCEPT)
				on_reorg_clicked(NULL, app);
			return;
		}
		app_error(app, "Sloty podstawowe MBR są zajęte",
		    "Wszystkie 4 sloty podstawowe MBR są zajęte, ale dysk posiada już "
		    "kontener Extended. Zaznacz wolne miejsce wewnątrz Extended (albo "
		    "powiększ Extended przez „Zmień rozmiar…”), aby utworzyć partycję logiczną.");
		return;
	}
	/* CREATE uses MiB fields; the map retains exact disklabel edge sectors. */
	{
		uint64_t end = pm_align_down(free_reg.start_lba + free_reg.size_lba, ms);
		free_reg.start_lba = pm_align_up(free_reg.start_lba, ms);
		free_reg.size_lba = end > free_reg.start_lba ? end - free_reg.start_lba : 0;
		free_reg.start_bytes = free_reg.start_lba * disk->sector_size;
		free_reg.size_bytes = free_reg.size_lba * disk->sector_size;
	}
	free_mib = free_reg.size_lba / ms;
	if (free_mib == 0) {
		app_error(app, "Brak wolnego miejsca",
		    "Wolny obszar jest mniejszy niż 1 MiB.");
		return;
	}
	max_mib = free_mib;
	memset(&ctx, 0, sizeof ctx);
	ctx.scheme = disk->scheme;
	ctx.label_mode = label_default;
	ctx.image_backend = disk->image_backed ||
	    app->mode == PM_MODE_IMAGE;

	ctx.dialog = dialog = gtk_dialog_new_with_buttons(pm_tr("Nowa partycja"),
	    GTK_WINDOW(app->window), GTK_DIALOG_MODAL |
	    GTK_DIALOG_DESTROY_WITH_PARENT,
	    pm_tr("Anuluj"), GTK_RESPONSE_CANCEL, pm_tr("Dodaj do kolejki"),
	    GTK_RESPONSE_OK, NULL);
	(void)attach_movable_titlebar(dialog, "Nowa partycja");
	grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
	gtk_container_set_border_width(GTK_CONTAINER(grid), 10);

	label = gtk_label_new("Przeznaczenie:");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 0, 1, 1);
	purpose_combo = gtk_combo_box_text_new();
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "custom", "Własne zastosowanie");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "linux", "Linux");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "windows", "Windows");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "openbsd", "OpenBSD");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "freebsd", "FreeBSD");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "netbsd", "NetBSD");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "macos", "macOS");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "efi", "EFI");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(purpose_combo),
	    "data", "Wymiana danych");
	gtk_combo_box_set_active(GTK_COMBO_BOX(purpose_combo), 0);
	gtk_grid_attach(GTK_GRID(grid), purpose_combo, 1, 0, 1, 1);
	ctx.purpose = purpose_combo;

	if (can_label || can_logical) {
		label = gtk_label_new("Poziom:");
		gtk_widget_set_halign(label, GTK_ALIGN_START);
		gtk_grid_attach(GTK_GRID(grid), label, 0, 1, 1, 1);
		level_combo = gtk_combo_box_text_new();
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(level_combo),
		    "top", "Partycja podstawowa GPT/MBR");
		if (can_label) {
			char text[128];

			snprintf(text, sizeof text,
			    "Partycja disklabel w %s", parent_label_id);
			gtk_combo_box_text_append(
			    GTK_COMBO_BOX_TEXT(level_combo), "label", text);
		}
		if (can_logical) {
			char text[128];

			snprintf(text, sizeof text,
			    "Partycja logiczna w %s (EBR)", parent_ext_id);
			gtk_combo_box_text_append(
			    GTK_COMBO_BOX_TEXT(level_combo), "logical", text);
		}
		gtk_combo_box_set_active_id(GTK_COMBO_BOX(level_combo),
		    label_default ? "label" : (logical_default ? "logical" : "top"));
		gtk_grid_attach(GTK_GRID(grid), level_combo, 1, 1, 1, 1);
	}
	ctx.level = level_combo;

	label = gtk_label_new("Typ partycji:");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 2, 1, 1);
	type_combo = gtk_combo_box_text_new();
	gtk_grid_attach(GTK_GRID(grid), type_combo, 1, 2, 1, 1);
	ctx.type = type_combo;

	label = gtk_label_new("System plików:");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 3, 1, 1);
	fs_combo = gtk_combo_box_text_new();
	gtk_grid_attach(GTK_GRID(grid), fs_combo, 1, 3, 1, 1);
	ctx.fs = fs_combo;

	label = gtk_label_new("Początek (MiB):");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 4, 1, 1);
	start_spin = gtk_spin_button_new_with_range(
	    (double)(free_reg.start_lba / ms),
	    (double)(free_reg.start_lba / ms + free_mib), 1.0);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(start_spin),
	    (double)(free_reg.start_lba / ms));
	gtk_grid_attach(GTK_GRID(grid), start_spin, 1, 4, 1, 1);

	label = gtk_label_new("Rozmiar (MiB):");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 5, 1, 1);
	size_spin = gtk_spin_button_new_with_range(1.0, (double)max_mib, 1.0);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(size_spin),
	    (double)(max_mib < 256 ? max_mib : 256));
	gtk_grid_attach(GTK_GRID(grid), size_spin, 1, 5, 1, 1);
	ctx.start = start_spin;
	ctx.size = size_spin;
	ctx.free_start_lba = free_reg.start_lba;
	ctx.free_size_lba = free_reg.size_lba;
	ctx.mib_lba = ms;

	fs_note = gtk_label_new(NULL);
	gtk_label_set_line_wrap(GTK_LABEL(fs_note), TRUE);
	gtk_label_set_xalign(GTK_LABEL(fs_note), 0.0f);
	gtk_widget_set_sensitive(fs_note, FALSE);
	gtk_grid_attach(GTK_GRID(grid), fs_note, 0, 6, 2, 1);
	ctx.fs_note = fs_note;

	format_check = gtk_check_button_new_with_label(
	    "Formatuj po utworzeniu (dodaj FORMAT do kolejki)");
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(format_check), TRUE);
	gtk_grid_attach(GTK_GRID(grid), format_check, 0, 7, 2, 1);
	ctx.format = format_check;

	label = gtk_label_new("Nazwa (GPT):");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 8, 1, 1);
	name_entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(name_entry), "opcjonalna");
	gtk_grid_attach(GTK_GRID(grid), name_entry, 1, 8, 1, 1);

	guid_label = gtk_label_new("GUID typu GPT:");
	gtk_widget_set_halign(guid_label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), guid_label, 0, 9, 1, 1);
	guid_entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(guid_entry),
	    "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX");
	gtk_grid_attach(GTK_GRID(grid), guid_entry, 1, 9, 1, 1);
	ctx.guid_label = guid_label;
	ctx.guid_entry = guid_entry;

	mbr_label = gtk_label_new("Kod MBR (hex):");
	gtk_widget_set_halign(mbr_label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), mbr_label, 0, 10, 1, 1);
	mbr_entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(mbr_entry), "np. 0x83");
	gtk_grid_attach(GTK_GRID(grid), mbr_entry, 1, 10, 1, 1);
	ctx.mbr_label = mbr_label;
	ctx.mbr_entry = mbr_entry;

	free_label = gtk_label_new(NULL);
	{
		char human[64], acts[512] = "";
		const char *par_id = label_default ? parent_label_id :
		    (logical_default ? parent_ext_id : "");

		pm_human_iec(free_reg.size_bytes, human, sizeof human);
		(void)pm_free_region_actions_translated(disk, &free_reg,
		    par_id, acts, sizeof acts, pm_tr);
		gtk_label_set_markup(GTK_LABEL(free_label),
		    g_markup_printf_escaped(
		    "<span size='small'>Wolne miejsce: %s, LBA %llu–%llu. "
		    "Start i rozmiar są wyrównane do 1 MiB.\n%s</span>",
		    human, (unsigned long long)free_reg.start_lba,
		    (unsigned long long)(free_reg.start_lba +
		    free_reg.size_lba - 1), acts));
	}
	gtk_label_set_line_wrap(GTK_LABEL(free_label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(free_label), 0.0f);
	gtk_grid_attach(GTK_GRID(grid), free_label, 0, 11, 2, 1);

	g_signal_connect_swapped(size_spin, "value-changed",
	    G_CALLBACK(create_format_update), &ctx);
	g_signal_connect(start_spin, "value-changed",
	    G_CALLBACK(create_start_changed), &ctx);
	g_signal_connect(purpose_combo, "changed",
	    G_CALLBACK(create_purpose_changed), &ctx);
	if (level_combo != NULL)
		g_signal_connect(level_combo, "changed",
		    G_CALLBACK(create_level_changed), &ctx);
	g_signal_connect(type_combo, "changed",
	    G_CALLBACK(create_type_changed), &ctx);
	g_signal_connect_swapped(fs_combo, "changed",
	    G_CALLBACK(create_format_update), &ctx);
	g_signal_connect_swapped(format_check, "toggled",
	    G_CALLBACK(create_format_update), &ctx);
	if (level_combo)
		create_level_changed(GTK_COMBO_BOX(level_combo), &ctx);
	else
		create_apply_purpose(&ctx, "custom");

	gtk_container_add(GTK_CONTAINER(
	    gtk_dialog_get_content_area(GTK_DIALOG(dialog))), grid);
	gtk_widget_set_size_request(dialog, 540, -1);
	gtk_widget_show_all(dialog);
	create_custom_update(&ctx);

	for (;;) {
		const char *type_id, *fs_id;

		response = gtk_dialog_run(GTK_DIALOG(dialog));
		if (response != GTK_RESPONSE_OK) {
			gtk_widget_destroy(dialog);
			return;
		}
		type_id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(type_combo));
		fs_id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(fs_combo));
		if (type_id == NULL)
			type_id = "";
		if (fs_id == NULL)
			fs_id = "";
		label_mode = level_combo != NULL &&
		    g_strcmp0(gtk_combo_box_get_active_id(GTK_COMBO_BOX(level_combo)), "label") == 0;
		logical_mode = level_combo != NULL &&
		    g_strcmp0(gtk_combo_box_get_active_id(GTK_COMBO_BOX(level_combo)), "logical") == 0;
		custom_gpt = !label_mode &&
		    strcmp(type_id, "__custom_gpt__") == 0;
		custom_mbr = !label_mode &&
		    strcmp(type_id, "__custom_mbr__") == 0;
		if (custom_gpt) {
			const char *g = gtk_entry_get_text(
			    GTK_ENTRY(guid_entry));

			if (!pm_type_guid_valid(g)) {
				app_error(app, "Nieprawidłowy GUID",
				    "Wpisz GUID typu GPT w formacie "
				    "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX.");
				continue;
			}
			snprintf(fsbuf, sizeof fsbuf, "%s", g);
		}
		if (custom_mbr) {
			const char *s = gtk_entry_get_text(
			    GTK_ENTRY(mbr_entry));
			char *end = NULL;
			unsigned long v;

			if (s == NULL || s[0] == '\0') {
				app_error(app, "Nieprawidłowy kod MBR",
				    "Wpisz kod typu MBR, np. 0x83.");
				continue;
			}
			v = strtoul(s, &end, 16);
			if (end == s || *end != '\0' || v == 0 ||
			    v > 255) {
				app_error(app, "Nieprawidłowy kod MBR",
				    "Kod MBR musi być liczbą 0x01-0xFF.");
				continue;
			}
			mbr_code = (unsigned int)v;
		}
		do_format = gtk_toggle_button_get_active(
		    GTK_TOGGLE_BUTTON(format_check)) &&
		    fs_id[0] != '\0' && strcasecmp(fs_id, "swap") != 0 &&
		    strcmp(type_id, "Extended") != 0 &&
		    !(custom_mbr && (mbr_code == 0x05 || mbr_code == 0x0F || mbr_code == 0x85)) &&
		    pm_fs_available(fs_id, ctx.image_backend) &&
		    !(label_mode && strcmp(type_id,
		    "__label_swap__") == 0);
		snprintf(chosen_fs, sizeof chosen_fs, "%s", fs_id);
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_CREATE;
		if (label_mode) {
			op.level = PM_KIND_LABEL;
			snprintf(op.parent_id, sizeof op.parent_id, "%s",
			    parent_label_id != NULL ? parent_label_id : "");
			snprintf(op.type, sizeof op.type, "disklabel");
			if (strcmp(type_id, "__label_swap__") == 0)
				snprintf(op.fs, sizeof op.fs, "swap");
			else if (strcmp(type_id, "__label_unused__") == 0)
				op.fs[0] = '\0';
			else
				snprintf(op.fs, sizeof op.fs, "ffs");
		} else if (logical_mode) {
			op.level = PM_KIND_LOGICAL;
			snprintf(op.parent_id, sizeof op.parent_id, "%s",
			    parent_ext_id != NULL ? parent_ext_id : "");
			if (custom_mbr) {
				snprintf(op.type, sizeof op.type, "Custom MBR");
				op.mbr_type = mbr_code;
			} else {
				snprintf(op.type, sizeof op.type, "%s", type_id);
			}
			if (do_format)
				snprintf(op.fs, sizeof op.fs, "%s", fs_id);
		} else {
			op.level = disk->scheme == PM_SCHEME_GPT ?
			    PM_KIND_GPT : PM_KIND_MBR;
			if (custom_gpt) {
				snprintf(op.type, sizeof op.type,
				    "Custom GPT");
				snprintf(op.type_guid,
				    sizeof op.type_guid, "%s", fsbuf);
			} else if (custom_mbr) {
				snprintf(op.type, sizeof op.type,
				    "Custom MBR");
				op.mbr_type = mbr_code;
			} else {
				snprintf(op.type, sizeof op.type, "%s",
				    type_id);
			}
			if (do_format)
				snprintf(op.fs, sizeof op.fs, "%s", fs_id);
		}
		op.start_lba = (uint64_t)gtk_spin_button_get_value(
		    GTK_SPIN_BUTTON(start_spin)) * ms;
		op.size_lba = (uint64_t)gtk_spin_button_get_value(
		    GTK_SPIN_BUTTON(size_spin)) * ms;
		snprintf(op.name, sizeof op.name, "%s",
		    gtk_entry_get_text(GTK_ENTRY(name_entry)));
		break;
	}
	gtk_widget_destroy(dialog);
	app->has_selected_free = 0;
	app_queue_create(app, &op, do_format,
	    do_format ? chosen_fs : op.fs);
}

static int
part_exists_in_disk(const PmDisk *disk, const char *id)
{
	size_t i, j;

	if (disk == NULL || id == NULL || id[0] == '\0')
		return 0;
	for (i = 0; i < disk->part_count; i++) {
		if (strcmp(disk->parts[i].id, id) == 0)
			return 1;
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (strcmp(disk->parts[i].children[j].id, id) == 0)
				return 1;
		}
	}
	return 0;
}

static int
app_part_exists_after_plan(PmApp *app, const char *id)
{
	PmDisk *base = app_current_disk(app);
	PmDisk sim;
	char err[256];
	size_t i;
	int exists;

	if (base == NULL)
		return 0;
	if (app->plan.count == 0)
		return part_exists_in_disk(base, id);
	if (pm_disk_clone(&sim, base) != 0)
		return 1;
	for (i = 0; i < app->plan.count; i++) {
		if (pm_op_apply_model(&sim, &app->plan.ops[i], err,
		    sizeof err) != 0)
			break;
	}
	exists = part_exists_in_disk(&sim, id);
	pm_disk_free(&sim);
	return exists;
}

static void
on_delete_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;
	PmDisk *disk = app_display_disk(app);
	PmPartition *part = NULL;
	PmOperation op;
	char msg[256];
	char details[64];
	char where[PM_TEXT_LEN];

	(void)w;
	if (app_selected_part(app, &part, NULL) != 0 || part == NULL) {
		app_error(app, "Brak wyboru", "Wybierz partycję do usunięcia.");
		return;
	}
	if (disk != NULL && pm_partition_mounted(disk, part, where,
	    sizeof where)) {
		snprintf(msg, sizeof msg,
		    "Partycja %s jest zamontowana%s%s. Odmontuj ją przed "
		    "usunięciem; operacje na innych partycjach pozostają "
		    "możliwe.", part->id, where[0] ? " w " : "",
		    where[0] ? where : "");
		app_error(app, "Partycja zamontowana", msg);
		return;
	}
	if (disk != NULL && pm_partition_has_mounted_child(disk, part,
	    where, sizeof where)) {
		snprintf(msg, sizeof msg,
		    "Partycja %s zawiera zamontowaną partycję %s. Odmontuj "
		    "ją przed usunięciem kontenera.", part->id,
		    where[0] ? where : "disklabel");
		app_error(app, "Partycja zamontowana", msg);
		return;
	}
	if (!app_part_exists_after_plan(app, part->id)) {
		snprintf(msg, sizeof msg,
		    "Partycja %s została już usunięta w bieżącej kolejce operacji.",
		    part->id);
		app_error(app, "Partycja już usunięta", msg);
		return;
	}
	pm_human_iec(part->size, details, sizeof details);
	snprintf(msg, sizeof msg,
	    "Usunięcie wpisu partycji %s (%s) z tablicy. Operacja zostanie "
	    "wykonana dopiero po zatwierdzeniu kolejki.", part->id, details);
	if (!app_confirm(app, FALSE, "Usunąć partycję?", msg))
		return;
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_DELETE;
	snprintf(op.target_id, sizeof op.target_id, "%s", part->id);
	app_queue_op(app, &op);
}


struct ResizeCtx {
	GtkWidget *grow, *after, *after_label, *warning, *dialog, *spin, *summary;
	GtkWidget *newsizelabel, *direction, *left_check, *right_btn, *minlabel, *maxlabel;
	GtkWidget *bdir_label, *bdir_box, *bdir_entry, *bdir_info;
	PmApp *app;
	PmDisk *disk;
	PmPartition *part;
	uint64_t start_lba, current_lba, min_lba, max_lba, align_lba;
	uint64_t left_min_start, left_max_lba, free_before_lba;
	uint32_t sector_size;
	int fs_resize, can_left, left_mode;
	int ext, ffs, offline_bsd, fat, ntfs, mounted;
	int updating, last_growing;
};

static void resize_sync_buttons(struct ResizeCtx *ctx);

static void
pick_default_ffs_backup_dir(const PmDisk *disk, const PmPartition *part,
    char *out, size_t outlen)
{
	(void)pm_backup_dir_pick_default(disk, part, 0, out, outlen);
}

static void
resize_update_backup_info(struct ResizeCtx *ctx)
{
	struct statfs sfs;
	const char *dir;
	uint64_t avail = 0;
	int separate_disk = 0;
	char resolved[PATH_MAX], bdisk[PM_NAME_LEN], blet[4];
	char err[320] = "", human[32], msg[384];

	if (ctx->bdir_entry == NULL || ctx->bdir_info == NULL)
		return;
	dir = gtk_entry_get_text(GTK_ENTRY(ctx->bdir_entry));
	if (dir == NULL || dir[0] == '\0') {
		gtk_label_set_text(GTK_LABEL(ctx->bdir_info),
		    pm_tr("Brak bezpiecznego katalogu domyślnego — wybierz "
		    "trwały katalog poza /tmp, /var/tmp i zmniejszanym "
		    "systemem plików (najlepiej na osobnym dysku)."));
		return;
	}
	if (pm_backup_dir_validate(dir, ctx->disk, ctx->part, &avail,
	    err, sizeof err) != 0) {
		pm_tr_buffer(err, sizeof err);
		gtk_label_set_text(GTK_LABEL(ctx->bdir_info), err);
		return;
	}
	if (realpath(dir, resolved) == NULL)
		strlcpy(resolved, dir, sizeof resolved);
	if (access(resolved, W_OK | X_OK) != 0) {
		snprintf(msg, sizeof msg,
		    "Brak uprawnień zapisu dla użytkownika w %s (backend użyje root, sprawdź katalog).",
		    dir);
		pm_tr_buffer(msg, sizeof msg);
		gtk_label_set_text(GTK_LABEL(ctx->bdir_info), msg);
		return;
	}
	if (statfs(resolved, &sfs) == 0 &&
	    strncmp(sfs.f_mntfromname, "/dev/", 5) == 0 &&
	    pm_dev_to_disk(sfs.f_mntfromname, bdisk, sizeof bdisk, blet,
	    sizeof blet) == 0 && ctx->disk != NULL &&
	    ctx->disk->name[0] != '\0') {
		if (strcmp(bdisk, ctx->disk->name) != 0 &&
		    strncmp(bdisk, "vnd", 3) != 0 &&
		    strncmp(bdisk, "svnd", 4) != 0 &&
		    strncmp(bdisk, "rd", 2) != 0)
			separate_disk = 1;
	}
	pm_human_iec(avail, human, sizeof human);
	snprintf(msg, sizeof msg,
	    separate_disk ?
	    "Dostępne miejsce w %s: %s (osobny dysk — zalecane)" :
	    "Dostępne miejsce w %s: %s (ten sam dysk — zalecany osobny dysk fizyczny)",
	    dir, human);
	pm_tr_buffer(msg, sizeof msg);
	gtk_label_set_text(GTK_LABEL(ctx->bdir_info), msg);
}

static void
resize_bdir_changed(GtkEditable *ed, gpointer data)
{
	(void)ed;
	resize_update_backup_info((struct ResizeCtx *)data);
}

static void
resize_bdir_browse(GtkButton *btn, gpointer data)
{
	struct ResizeCtx *ctx = data;
	GtkWidget *fc;
	const char *cur;

	(void)btn;
	fc = gtk_file_chooser_dialog_new(pm_tr("Wybierz katalog kopii dump (SHRINK FFS)"),
	    GTK_WINDOW(ctx->dialog), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
	    pm_tr("Anuluj"), GTK_RESPONSE_CANCEL,
	    pm_tr("Wybierz"), GTK_RESPONSE_ACCEPT, NULL);
	cur = gtk_entry_get_text(GTK_ENTRY(ctx->bdir_entry));
	if (cur != NULL && cur[0] == '/')
		gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(fc), cur);
	if (gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT) {
		char *folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(fc));
		if (folder != NULL) {
			gtk_entry_set_text(GTK_ENTRY(ctx->bdir_entry), folder);
			g_free(folder);
		}
	}
	gtk_widget_destroy(fc);
}

static void
resize_spin_changed(GtkSpinButton *spin, gpointer data)
{
	struct ResizeCtx *ctx = data;
	uint64_t n, snapped, delta, lo, hi;
	char space[128], details[192], direction[256];
	int growing;

	if (ctx->updating)
		return;
	lo = ctx->left_mode ? ctx->current_lba : ctx->min_lba;
	hi = ctx->left_mode ? ctx->left_max_lba : ctx->max_lba;
	n = (uint64_t)gtk_spin_button_get_value(spin);
	if (n != ctx->current_lba) {
		snapped = pm_partition_resize_snap(ctx->disk, ctx->part, n,
		    lo, hi);
		if (snapped != n) {
			ctx->updating = 1;
			gtk_spin_button_set_value(spin, (double)snapped);
			ctx->updating = 0;
			n = snapped;
		}
	}
	growing = n > ctx->current_lba;
	delta = n > ctx->current_lba ? n - ctx->current_lba :
	    (n < ctx->current_lba ? ctx->current_lba - n : 0);

	pm_size_details(n * ctx->sector_size, ctx->sector_size, details,
	    sizeof details);
	pm_tr_buffer(details, sizeof details);
	gtk_label_set_text(GTK_LABEL(ctx->newsizelabel), details);
	if (ctx->left_mode) {
		uint64_t new_start = ctx->start_lba - delta;
		uint64_t old_end = ctx->start_lba + ctx->current_lba;
		uint64_t rem = new_start > ctx->left_min_start ?
		    new_start - ctx->left_min_start : 0;

		if (growing)
			snprintf(direction, sizeof direction,
			    "Powiększenie w lewo o %llu sektorów (start LBA %llu, koniec LBA %llu stały)",
			    (unsigned long long)delta,
			    (unsigned long long)new_start,
			    (unsigned long long)old_end);
		else
			snprintf(direction, sizeof direction, "Bez zmian");
		gtk_label_set_text(GTK_LABEL(ctx->direction), direction);
		pm_size_details(rem * ctx->sector_size, ctx->sector_size,
		    space, sizeof space);
		pm_tr_buffer(space, sizeof space);
		gtk_label_set_text(GTK_LABEL(ctx->after), space);
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->grow), TRUE);
		gtk_widget_set_sensitive(ctx->grow, FALSE);
		resize_sync_buttons(ctx);
		ctx->last_growing = growing;
		if (ctx->bdir_label != NULL && ctx->bdir_box != NULL &&
		    ctx->bdir_info != NULL) {
			gtk_widget_set_visible(ctx->bdir_label, FALSE);
			gtk_widget_set_visible(ctx->bdir_box, FALSE);
			gtk_widget_set_visible(ctx->bdir_info, FALSE);
		}
		if (growing) {
			char wmsg[512];
			int overlap = new_start + ctx->current_lba > ctx->start_lba;

			snprintf(wmsg, sizeof wmsg,
			    "RESIZE w lewo (2 etapy, jedno APPLY): 1) MOVE — przeniesienie danych na LBA %llu z weryfikacją sum kontrolnych (%s); 2) GROW — zapis granic i powiększenie %s. W razie błędu dalsze etapy zostaną zatrzymane bez fikcyjnego cofania.",
			    (unsigned long long)new_start,
			    pm_tr(overlap ? "obszar nakładający się" : "bez nakładania"),
			    ctx->part->fs);
			gtk_label_set_text(GTK_LABEL(ctx->warning), wmsg);
		} else {
			gtk_label_set_text(GTK_LABEL(ctx->warning),
			    "Wybierz większy rozmiar, aby powiększyć partycję w lewo (etap 1/2 MOVE, etap 2/2 GROW).");
		}
		return;
	}
	if (growing && ctx->ffs && ctx->part->ffs_group_bytes != 0) {
		char fs_size[64];
		pm_human_iec(pm_ffs_grow_size(ctx->part, n * ctx->sector_size),
		    fs_size, sizeof fs_size);
		snprintf(direction, sizeof direction,
		    "Powiększenie o %llu sektorów; docelowy FFS: %s",
		    (unsigned long long)delta, fs_size);
	} else if (growing)
		snprintf(direction, sizeof direction, "Powiększenie o %llu sektorów",
		    (unsigned long long)delta);
	else if (n < ctx->current_lba)
		snprintf(direction, sizeof direction,
		    "Zmniejszenie o %llu sektorów", (unsigned long long)delta);
	else
		snprintf(direction, sizeof direction, "Bez zmian");
	gtk_label_set_text(GTK_LABEL(ctx->direction), direction);

	pm_size_details((ctx->max_lba > n ? ctx->max_lba - n : 0) *
	    ctx->sector_size, ctx->sector_size, space, sizeof space);
	pm_tr_buffer(space, sizeof space);
	gtk_label_set_text(GTK_LABEL(ctx->after), space);

	/* Powiększenie domyślnie obejmuje obsługiwany FS. Jawne odznaczenie
	 * przez użytkownika jest zachowane, dopóki zmienia on ten sam
	 * kierunek. */
	if (ctx->fs_resize && growing && !ctx->last_growing)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->grow), TRUE);
	gtk_widget_set_sensitive(ctx->grow, ctx->fs_resize && growing);
	if (!growing || !ctx->fs_resize)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->grow), FALSE);
	resize_sync_buttons(ctx);
	ctx->last_growing = growing;
	if (ctx->bdir_label != NULL && ctx->bdir_box != NULL && ctx->bdir_info != NULL) {
		gboolean show_bdir = (ctx->ffs || ctx->offline_bsd) && n < ctx->current_lba;
		gtk_widget_set_visible(ctx->bdir_label, show_bdir);
		gtk_widget_set_visible(ctx->bdir_box, show_bdir);
		gtk_widget_set_visible(ctx->bdir_info, show_bdir);
		if (show_bdir)
			resize_update_backup_info(ctx);
	}

	if (ctx->ext && n < ctx->current_lba)
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "Wymagane: e2fsck -fn → resize2fs (FS) → e2fsck -fn → "
		    "granica partycji.\nMinimum FS nieustalone. Zbyt mały cel "
		    "zostanie odrzucony; nie wolno ucinać FS.");
	else if (ctx->ffs && growing)
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "FFS (GROW): disklabel powiększy granice, a następnie /sbin/growfs "
		    "powiększy system plików do pełnych grup cylindrów odczytanych z superbloku. "
		    "Partycja musi być odmontowana.");
	else if (ctx->ffs && n < ctx->current_lba)
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "FFS (SHRINK): bezpieczne zmniejszanie z zachowaniem danych przez "
		    "pełną kopię dump w wybranym katalogu → nowy mniejszy FFS (newfs) → "
		    "restore z automatycznym rollbackiem w razie błędu.");
	else if (ctx->part != NULL && strcasecmp(ctx->part->fs, "NTFS") == 0 &&
	    !ctx->part->fs_confirmed)
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "Niepotwierdzony NTFS (NTFS?): brak potwierdzonego sektora "
		    "rozruchowego NTFS na nośniku. Zmniejszanie i ntfsresize "
		    "są zablokowane.");
	else if (ctx->ntfs && (n < ctx->current_lba || (growing && ctx->fs_resize)))
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "NTFS: weryfikacja ntfsresize -n, zmiana rozmiaru ntfsresize "
		    "oraz niezależna weryfikacja sektora rozruchowego NTFS.\n"
		    "Przy zmniejszaniu najpierw zmniejszany jest system plików.");
	else if (ctx->part != NULL && strcasecmp(ctx->part->fs, "ffsv1") == 0 && n < ctx->current_lba)
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "FFSv1 (SHRINK): kontrola integralności i miejsca → relokacja danych przez resize_netbsd → "
		    "weryfikacja integralności i rozmiaru → zmniejszenie granic partycji.");
	else if (ctx->part != NULL &&
	    pm_fs_can_shrink_offline(ctx->part->fs, ctx->disk != NULL && ctx->disk->image_backed) &&
	    n < ctx->current_lba)
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "BSD SHRINK (migracja offline): fsck źródła → utworzenie mniejszego FS → migracja danych i metadanych → "
		    "niezależna weryfikacja SHA-256 i fsck → zapis zweryfikowanego FS → zmniejszenie granic partycji.");
	else if (ctx->fat && (n < ctx->current_lba || (growing && ctx->fs_resize)))
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "FAT16/FAT32: weryfikacja wolnych klastrów w tablicy FAT oraz "
		    "aktualizacja BPB i FSInfo w ramach dostępnej tablicy FAT.\n"
		    "Zajęte klastry powyżej nowej granicy blokują zmniejszenie.");
	else if (ctx->ext && growing && ctx->fs_resize)
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "ext: po zmianie granic zostanie wykonane e2fsck -fn, "
		    "resize2fs i ponowny e2fsck -fn. Wynik jest weryfikowany "
		    "odczytem superbloku.");
	else if (growing && ctx->part != NULL && ctx->part->fs[0] != '\0' &&
	    ctx->fs_resize) {
		char wmsg[256];
		snprintf(wmsg, sizeof wmsg,
		    "%s (GROW): granice partycji oraz system plików zostaną powiększone "
		    "z zachowaniem danych i zweryfikowane ponownym odczytem.",
		    ctx->part->fs);
		gtk_label_set_text(GTK_LABEL(ctx->warning), wmsg);
	} else if (growing && ctx->part != NULL && ctx->part->fs[0] != '\0' &&
	    !ctx->fs_resize) {
		char wmsg[256];
		snprintf(wmsg, sizeof wmsg,
		    "System plików %s nie obsługuje bezpiecznego powiększania w OpenBSD — "
		    "zostaną powiększone wyłącznie granice partycji (rozmiar samego FS pozostanie bez zmian).",
		    ctx->part->fs);
		gtk_label_set_text(GTK_LABEL(ctx->warning), wmsg);
	} else
		gtk_label_set_text(GTK_LABEL(ctx->warning),
		    "Początek jest stały. Powiększenie samych granic nie "
		    "zwiększa systemu plików.\nZmniejszanie bez FS wymaga "
		    "potwierdzenia pustej zawartości całego obszaru.");
}


static void
resize_update_summary(const struct ResizeCtx *ctx)
{
	char text[1400], now[128], minb[192], maxb[192], free_before[128], align_info[160];
	uint64_t lo, hi;

	if (ctx->summary == NULL)
		return;
	lo = ctx->left_mode ? ctx->current_lba : ctx->min_lba;
	hi = ctx->left_mode ? ctx->left_max_lba : ctx->max_lba;
	pm_size_details(ctx->part->size, ctx->sector_size, now, sizeof now);
	pm_tr_buffer(now, sizeof now);
	pm_size_details(lo * ctx->sector_size, ctx->sector_size, minb, sizeof minb);
	pm_tr_buffer(minb, sizeof minb);
	pm_size_details(hi * ctx->sector_size, ctx->sector_size, maxb, sizeof maxb);
	pm_tr_buffer(maxb, sizeof maxb);
	pm_size_details(ctx->free_before_lba * ctx->sector_size,
	    ctx->sector_size, free_before, sizeof free_before);
	pm_tr_buffer(free_before, sizeof free_before);
	snprintf(align_info, sizeof align_info,
	    "Zakres: %llu..%llu sektorów, wyrównanie %llu sektorów%s",
	    (unsigned long long)lo, (unsigned long long)hi,
	    (unsigned long long)ctx->align_lba,
	    ctx->align_lba == 1 ? " (disklabel)" : " (1 MiB)");
	if (ctx->left_mode)
		snprintf(text, sizeof text,
		    "%s\nAktualny rozmiar: %s\nMinimum geometryczne: %s\n"
		    "Maksymalny dostępny rozmiar: %s\n%s\n"
		    "Początek: LBA %llu → min. LBA %llu (przesuwany w lewo; koniec LBA %llu stały)\n"
		    "Wolne przed partycją: %s",
		    ctx->part->id, now, minb, maxb, align_info,
		    (unsigned long long)ctx->start_lba,
		    (unsigned long long)ctx->left_min_start,
		    (unsigned long long)(ctx->start_lba + ctx->current_lba),
		    free_before);
	else
		snprintf(text, sizeof text,
		    "%s\nAktualny rozmiar: %s\nMinimum geometryczne: %s\n"
		    "Maksymalny dostępny rozmiar: %s\n%s\n"
		    "Początek: LBA %llu (stały podczas RESIZE; dla miejsca przed partycją użyj „Przenieś…”, APPLY, potem RESIZE)\n"
		    "Wolne przed partycją: %s",
		    ctx->part->id, now, minb, maxb, align_info,
		    (unsigned long long)ctx->start_lba, free_before);
	gtk_label_set_text(GTK_LABEL(ctx->summary), text);
}

static void
resize_sync_buttons(struct ResizeCtx *ctx)
{
	char lbl[128];

	if (ctx->right_btn != NULL && ctx->left_check != NULL) {
		GtkStyleContext *rctx = gtk_widget_get_style_context(ctx->right_btn);
		GtkStyleContext *lctx = gtk_widget_get_style_context(ctx->left_check);

		if (ctx->left_mode) {
			gtk_style_context_remove_class(rctx, "primary");
			gtk_style_context_add_class(lctx, "primary");
			snprintf(lbl, sizeof lbl, "%s", pm_tr("Zmień rozmiar w prawo"));
			gtk_button_set_label(GTK_BUTTON(ctx->right_btn), lbl);
			snprintf(lbl, sizeof lbl, "● %s", pm_tr("Powiększ w lewo"));
			gtk_button_set_label(GTK_BUTTON(ctx->left_check), lbl);
		} else {
			gtk_style_context_add_class(rctx, "primary");
			gtk_style_context_remove_class(lctx, "primary");
			snprintf(lbl, sizeof lbl, "● %s", pm_tr("Zmień rozmiar w prawo"));
			gtk_button_set_label(GTK_BUTTON(ctx->right_btn), lbl);
			snprintf(lbl, sizeof lbl, "%s", pm_tr("Powiększ w lewo"));
			gtk_button_set_label(GTK_BUTTON(ctx->left_check), lbl);
		}
	}
	if (ctx->grow != NULL) {
		gboolean on = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ctx->grow));
		GtkStyleContext *gctx = gtk_widget_get_style_context(ctx->grow);

		if (on)
			gtk_style_context_add_class(gctx, "primary");
		else
			gtk_style_context_remove_class(gctx, "primary");
		snprintf(lbl, sizeof lbl, "[%s] %s", on ? "ON" : "OFF",
		    pm_tr("Powiększ także system plików"));
		gtk_button_set_label(GTK_BUTTON(ctx->grow), lbl);
	}
}

static void
resize_grow_toggled(GtkToggleButton *btn, gpointer data)
{
	struct ResizeCtx *ctx = data;

	(void)btn;
	resize_sync_buttons(ctx);
}

static void resize_left_toggled(GtkToggleButton *btn, gpointer data);

static void
resize_right_toggled(GtkToggleButton *btn, gpointer data)
{
	struct ResizeCtx *ctx = data;

	if (ctx->updating)
		return;
	if (!gtk_toggle_button_get_active(btn)) {
		if (!ctx->left_mode) {
			ctx->updating = 1;
			gtk_toggle_button_set_active(btn, TRUE);
			ctx->updating = 0;
		}
		return;
	}
	if (ctx->left_mode && ctx->left_check != NULL)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->left_check), FALSE);
}

static void
resize_left_toggled(GtkToggleButton *btn, gpointer data)
{
	struct ResizeCtx *ctx = data;
	char minb[192], maxb[192];
	uint64_t lo, hi;

	if (ctx->updating)
		return;
	if (!gtk_toggle_button_get_active(btn) && ctx->right_btn != NULL &&
	    !gtk_widget_get_sensitive(ctx->right_btn)) {
		ctx->updating = 1;
		gtk_toggle_button_set_active(btn, TRUE);
		ctx->updating = 0;
		return;
	}
	ctx->left_mode = gtk_toggle_button_get_active(btn) ? 1 : 0;
	if (ctx->right_btn != NULL) {
		ctx->updating = 1;
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->right_btn),
		    !ctx->left_mode);
		ctx->updating = 0;
	}
	lo = ctx->left_mode ? ctx->current_lba : ctx->min_lba;
	hi = ctx->left_mode ? ctx->left_max_lba : ctx->max_lba;
	ctx->updating = 1;
	gtk_spin_button_set_range(GTK_SPIN_BUTTON(ctx->spin),
	    (double)lo, (double)hi);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(ctx->spin),
	    (double)ctx->current_lba);
	ctx->updating = 0;
	gtk_spin_button_update(GTK_SPIN_BUTTON(ctx->spin));
	gtk_widget_queue_draw(ctx->spin);
	if (ctx->after_label != NULL)
		gtk_label_set_text(GTK_LABEL(ctx->after_label),
		    ctx->left_mode ?
		    "Dostępne wolne przed partycją po zmianie:" :
		    "Dostępne wolne za partycją po zmianie:");
	if (ctx->minlabel != NULL && ctx->maxlabel != NULL) {
		pm_size_details(lo * ctx->sector_size, ctx->sector_size,
		    minb, sizeof minb);
		pm_tr_buffer(minb, sizeof minb);
		pm_size_details(hi * ctx->sector_size, ctx->sector_size,
		    maxb, sizeof maxb);
		pm_tr_buffer(maxb, sizeof maxb);
		gtk_label_set_text(GTK_LABEL(ctx->minlabel), minb);
		gtk_label_set_text(GTK_LABEL(ctx->maxlabel), maxb);
	}
	resize_update_summary(ctx);
	resize_spin_changed(GTK_SPIN_BUTTON(ctx->spin), ctx);
	resize_sync_buttons(ctx);
}

static gboolean
resize_selftest_probe(gpointer data)
{
	struct ResizeCtx *ctx = data;
	const char *shot = getenv("PM_SELFTEST_RESIZE_SCREENSHOT");
	int good = gtk_widget_get_visible(ctx->dialog) &&
	    (uint64_t)gtk_spin_button_get_value(GTK_SPIN_BUTTON(ctx->spin)) == ctx->current_lba;
	if (ctx->max_lba > ctx->current_lba) {
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(ctx->spin), (double)ctx->max_lba);
		good = good && gtk_widget_get_sensitive(ctx->grow) == ctx->fs_resize &&
		    gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ctx->grow)) == ctx->fs_resize;
		if (ctx->fs_resize) {
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->grow), FALSE);
			resize_spin_changed(GTK_SPIN_BUTTON(ctx->spin), ctx);
			good = good && !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ctx->grow));
		}
	}
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(ctx->spin), (double)ctx->current_lba);
	good = good && !gtk_widget_get_sensitive(ctx->grow) &&
	    (ctx->left_mode || !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ctx->grow)));
	if (shot != NULL && shot[0] == '/') {
		GdkWindow *win = gtk_widget_get_window(ctx->dialog);
		GdkPixbuf *pix = win ? gdk_pixbuf_get_from_window(win, 0, 0,
		    gtk_widget_get_allocated_width(ctx->dialog), gtk_widget_get_allocated_height(ctx->dialog)) : NULL;
		good = good && pix != NULL;
		if (pix) {
			good = good && gdk_pixbuf_save(pix, shot, "png", NULL, NULL);
			g_object_unref(pix);
		}
	}
	if (good && ctx->can_left && ctx->left_check != NULL &&
	    getenv("PM_SELFTEST_RESIZE_LEFT") != NULL) {
		gdouble rlo = 0, rhi = 0;
		uint64_t before_val, after_val;
		const char *sum_txt, *dir_txt;

		good = good && gtk_widget_get_visible(ctx->left_check);
		if (gtk_widget_get_sensitive(ctx->left_check)) {
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->left_check), FALSE);
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->left_check), TRUE);
		}
		gtk_spin_button_get_range(GTK_SPIN_BUTTON(ctx->spin), &rlo, &rhi);
		before_val = (uint64_t)gtk_spin_button_get_value(GTK_SPIN_BUTTON(ctx->spin));
		gtk_spin_button_spin(GTK_SPIN_BUTTON(ctx->spin), GTK_SPIN_STEP_FORWARD, 1);
		after_val = (uint64_t)gtk_spin_button_get_value(GTK_SPIN_BUTTON(ctx->spin));
		sum_txt = gtk_label_get_text(GTK_LABEL(ctx->summary));
		dir_txt = gtk_label_get_text(GTK_LABEL(ctx->direction));
		printf("RESIZE_LEFT_UI mode=%d lo=%llu hi=%llu before=%llu after=%llu\n",
		    ctx->left_mode, (unsigned long long)rlo, (unsigned long long)rhi,
		    (unsigned long long)before_val, (unsigned long long)after_val);
		printf("RESIZE_LEFT_DIR %s\n", dir_txt ? dir_txt : "");
		good = good && ctx->left_mode == 1 &&
		    (uint64_t)rlo == ctx->current_lba &&
		    (uint64_t)rhi == ctx->left_max_lba &&
		    after_val > before_val &&
		    sum_txt != NULL && dir_txt != NULL && dir_txt[0] != '\0';
	}
	if (!good) snprintf(ctx->app->last_error, sizeof ctx->app->last_error, "RESIZE UI validation failed");
	printf("RESIZE_UI %s\n", good ? "PASS" : "FAIL");
	if (good && ctx->app->mode == PM_MODE_DEVICE &&
	    strncmp(ctx->disk->name, "vnd", 3) == 0 &&
	    getenv("PM_SELFTEST_FFS_GROW") != NULL) {
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(ctx->spin), (double)ctx->max_lba);
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->grow), TRUE);
		gtk_dialog_response(GTK_DIALOG(ctx->dialog), GTK_RESPONSE_OK);
		return G_SOURCE_REMOVE;
	}
	if (good && ctx->app->mode == PM_MODE_IMAGE &&
	    getenv("PM_SELFTEST_RESIZE_APPLY_MIB") != NULL) {
		char *end = NULL;
		unsigned long long mib = strtoull(getenv("PM_SELFTEST_RESIZE_APPLY_MIB"), &end, 10);
		uint64_t per = ctx->sector_size != 0 ?
		    1048576ULL / ctx->sector_size : 0;
		uint64_t sectors = per != 0 && mib <= UINT64_MAX / per ?
		    (uint64_t)mib * per : 0;
		if (end != NULL && *end == '\0' && sectors >= ctx->min_lba && sectors <= ctx->max_lba) {
			gtk_spin_button_set_value(GTK_SPIN_BUTTON(ctx->spin), (double)sectors);
			if (ctx->fs_resize && sectors > ctx->current_lba)
				gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->grow), TRUE);
			gtk_dialog_response(GTK_DIALOG(ctx->dialog), GTK_RESPONSE_OK);
			return G_SOURCE_REMOVE;
		}
		snprintf(ctx->app->last_error, sizeof ctx->app->last_error, "Invalid RESIZE test size");
	}
	gtk_dialog_response(GTK_DIALOG(ctx->dialog), GTK_RESPONSE_CANCEL);
	return G_SOURCE_REMOVE;
}

static void
on_resize_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;
	PmDisk *disk = app_display_disk(app);
	PmPartition *part = NULL, *parent = NULL;
	const PmPartition *siblings;
	GtkWidget *dialog, *grid, *spin, *grow, *label;
	GtkWidget *minlabel, *maxlabel;
	uint64_t minimum, maximum, before, lower, start, current, align, step;
	uint64_t selected, left_min_start = 0, left_max_lba = 0;
	uint32_t ss;
	size_t i, count;
	int shrink = 0, growth = 0, can_left = 0, ext, ffs, fat, mounted, growing;
	char reason[768], left_reason[512] = "", min[192], max[192];
	char where[PM_TEXT_LEN];
	PmOperation op;
	PmBackendCaps caps;
	struct ResizeCtx ctx;
	gint response;

	(void)w;
	if (disk == NULL || app_selected_part(app, &part, &parent) != 0 || part == NULL)
		return;
	if ((part->has_label || part->child_count > 0 || pm_is_openbsd_container(part)) &&
	    !pm_is_mbr_extended(part)) {
		uint64_t tmin = 0, tmax = 0;
		int tsh = 0, tgr = 0;
		if (!pm_is_openbsd_container(part) ||
		    pm_partition_resize_limits(disk, part, &tmin, &tmax, &tsh, &tgr,
		    NULL, 0) != 0 || !tgr) {
			app_error(app, "Kontener OpenBSD",
			    "Wybierz partycję wewnętrzną disklabel (brak wolnego miejsca za kontenerem do powiększenia).");
			return;
		}
	}
	if (pm_partition_resize_limits(disk, part, &minimum, &maximum,
	    &shrink, &growth, reason, sizeof reason) != 0) {
		app_error(app, "Brak dostępnej zmiany rozmiaru", reason);
		return;
	}
	pm_backend_caps_probe(&caps);
	caps.image_backend = app->mode == PM_MODE_IMAGE;
	caps.device_backend = app->mode == PM_MODE_DEVICE || app->mode == PM_MODE_MANAGER;
	can_left = pm_partition_can_resize_left(disk, part, &caps,
	    &left_min_start, &left_max_lba, left_reason, sizeof left_reason) == 0;
	if (!shrink && !growth && !can_left) {
		if (left_reason[0] != '\0') {
			char combined[1400];

			pm_tr_buffer(reason, sizeof reason);
			pm_tr_buffer(left_reason, sizeof left_reason);
			snprintf(combined, sizeof combined, "%s\n%s: %s",
			    reason, pm_tr("Powiększanie w lewo"), left_reason);
			app_error(app, "Brak dostępnej zmiany rozmiaru", combined);
		} else {
			app_error(app, "Brak dostępnej zmiany rozmiaru", reason);
		}
		return;
	}
	start = pm_partition_start_lba(part);
	current = pm_partition_size_lba(part);
	ss = part->sector_size != 0 ? part->sector_size : disk->sector_size;
	align = pm_partition_resize_alignment(disk, part);
	/* doubles represent all sector counts exactly up to 2^53. */
	if (maximum > 9007199254740991ULL ||
	    (can_left && left_max_lba > 9007199254740991ULL)) {
		app_error(app, "Rozmiar poza zakresem GUI", "Użyj narzędzia z dokładną arytmetyką całkowitą.");
		return;
	}
	ext = strcasecmp(part->fs, "ext2") == 0 || strcasecmp(part->fs, "ext3") == 0 ||
	    strcasecmp(part->fs, "ext4") == 0;
	ffs = strcasecmp(part->fs, "ffs") == 0;
	fat = strcasecmp(part->fs, "FAT") == 0 ||
	    strcasecmp(part->fs, "FAT12") == 0 ||
	    strcasecmp(part->fs, "FAT16") == 0 ||
	    strcasecmp(part->fs, "FAT32") == 0;
	mounted = pm_partition_mounted(disk, part, where, sizeof where);
	lower = parent != NULL ? pm_partition_start_lba(parent) : disk->first_usable_lba;
	siblings = parent != NULL ? parent->children : disk->parts;
	count = parent != NULL ? parent->child_count : disk->part_count;
	for (i = 0; i < count; i++) {
		uint64_t end = pm_partition_start_lba(&siblings[i]) + pm_partition_size_lba(&siblings[i]);
		if (&siblings[i] != part && end <= start && end > lower)
			lower = end;
	}
	before = start >= lower ? start - lower : 0;
	pm_size_details(maximum * ss, ss, max, sizeof max);
	pm_tr_buffer(max, sizeof max);
	pm_size_details(minimum * ss, ss, min, sizeof min);
	pm_tr_buffer(min, sizeof min);
	dialog = gtk_dialog_new_with_buttons(pm_tr("Zmień rozmiar partycji"), GTK_WINDOW(app->window),
	    GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
	    pm_tr("Anuluj"), GTK_RESPONSE_CANCEL, pm_tr("Dodaj do kolejki"), GTK_RESPONSE_OK, NULL);
	(void)attach_movable_titlebar(dialog, "Zmień rozmiar partycji");
	grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
	gtk_container_set_border_width(GTK_CONTAINER(grid), 12);
	label = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 0, 2, 1);
	gtk_grid_attach(GTK_GRID(grid), gtk_label_new("Nowy rozmiar (sektory):"), 0, 1, 1, 1);
	step = pm_disk_alignment_lba(disk);
	if (step == 0)
		step = align != 0 ? align : 1;
	memset(&ctx, 0, sizeof ctx);
	ctx.can_left = can_left;
	ctx.left_mode = can_left && !shrink && !growth;
	ctx.summary = label;
	ctx.start_lba = start;
	ctx.left_min_start = left_min_start;
	ctx.left_max_lba = left_max_lba;
	ctx.free_before_lba = before;
	spin = gtk_spin_button_new_with_range(
	    ctx.left_mode ? (double)current : (double)minimum,
	    ctx.left_mode ? (double)left_max_lba : (double)maximum,
	    (double)step);
	gtk_spin_button_set_digits(GTK_SPIN_BUTTON(spin), 0);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), (double)current);
	gtk_grid_attach(GTK_GRID(grid), spin, 1, 1, 1, 1);
	ctx.spin = spin;
	ctx.newsizelabel = gtk_label_new("");
	gtk_grid_attach(GTK_GRID(grid), ctx.newsizelabel, 0, 2, 2, 1);
	gtk_grid_attach(GTK_GRID(grid), gtk_label_new("Kierunek:"), 0, 3, 1, 1);
	ctx.direction = gtk_label_new("");
	gtk_grid_attach(GTK_GRID(grid), ctx.direction, 1, 3, 1, 1);
	ctx.after_label = gtk_label_new(ctx.left_mode ?
	    "Dostępne wolne przed partycją po zmianie:" :
	    "Dostępne wolne za partycją po zmianie:");
	gtk_grid_attach(GTK_GRID(grid), ctx.after_label, 0, 4, 1, 1);
	ctx.after = gtk_label_new("");
	gtk_grid_attach(GTK_GRID(grid), ctx.after, 1, 4, 1, 1);
	grow = gtk_toggle_button_new_with_label(pm_tr("Powiększ także system plików"));
	add_class(grow, "theme-toggle");
	ctx.ntfs = strcasecmp(part->fs, "NTFS") == 0 && part->fs_confirmed;
	ctx.fs_resize = (ext && part->ext_resize_ready && pm_ext_resize_available()) ||
	    (ctx.ntfs && pm_ntfs_resize_available()) ||
	    (fat && pm_fat_resize_available()) ||
	    pm_fs_can_grow(part->fs, app->mode == PM_MODE_IMAGE) ||
	    (app->mode != PM_MODE_IMAGE && part->kind == PM_KIND_LABEL && ffs &&
	    caps.growfs_available && !mounted);
	ctx.grow = grow;
	ctx.current_lba = current; ctx.min_lba = minimum;
	ctx.max_lba = maximum;
	ctx.align_lba = align;
	ctx.sector_size = ss;
	ctx.ext = ext;
	ctx.ffs = ffs;
	ctx.offline_bsd = app->mode != PM_MODE_IMAGE &&
	    pm_fs_can_shrink_offline(part->fs, 0);
	ctx.fat = fat;
	ctx.mounted = mounted;
	ctx.disk = disk;
	ctx.part = part;
	ctx.updating = 0;
	ctx.last_growing = 0;
	ctx.dialog = dialog;
	ctx.bdir_label = NULL;
	ctx.bdir_box = NULL;
	ctx.bdir_entry = NULL;
	ctx.bdir_info = NULL;
	if (can_left) {
		GtkWidget *dir_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

		ctx.right_btn = gtk_toggle_button_new_with_label(
		    pm_tr("Zmień rozmiar w prawo"));
		ctx.left_check = gtk_toggle_button_new_with_label(
		    pm_tr("Powiększ w lewo"));
		add_class(ctx.right_btn, "theme-toggle");
		add_class(ctx.left_check, "theme-toggle");
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx.right_btn),
		    !ctx.left_mode);
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx.left_check),
		    ctx.left_mode);
		if (!shrink && !growth)
			gtk_widget_set_sensitive(ctx.right_btn, FALSE);
		gtk_box_pack_start(GTK_BOX(dir_box), ctx.right_btn, TRUE, TRUE, 0);
		gtk_box_pack_start(GTK_BOX(dir_box), ctx.left_check, TRUE, TRUE, 0);
		gtk_grid_attach(GTK_GRID(grid), dir_box, 0, 5, 2, 1);
		g_signal_connect(ctx.left_check, "toggled",
		    G_CALLBACK(resize_left_toggled), &ctx);
		g_signal_connect(ctx.right_btn, "toggled",
		    G_CALLBACK(resize_right_toggled), &ctx);
	}
	if (ctx.fs_resize) {
		g_signal_connect(grow, "toggled",
		    G_CALLBACK(resize_grow_toggled), &ctx);
		gtk_grid_attach(GTK_GRID(grid), grow, 0, 6, 2, 1);
	}
	if (((ffs && part->kind == PM_KIND_LABEL) || ctx.offline_bsd) &&
	    app->mode != PM_MODE_IMAGE && shrink) {
		char def_bdir[PM_TEXT_LEN];
		GtkWidget *browse_btn;

		pick_default_ffs_backup_dir(disk, part, def_bdir, sizeof def_bdir);
		ctx.bdir_label = gtk_label_new(ctx.offline_bsd ?
		    "Katalog roboczy (BSD SHRINK):" :
		    "Katalog kopii dump (SHRINK FFS):");
		gtk_label_set_xalign(GTK_LABEL(ctx.bdir_label), 0.0f);
		ctx.bdir_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		ctx.bdir_entry = gtk_entry_new();
		gtk_entry_set_placeholder_text(GTK_ENTRY(ctx.bdir_entry),
		    pm_tr("Wybierz trwały katalog poza /tmp i /var/tmp…"));
		gtk_entry_set_text(GTK_ENTRY(ctx.bdir_entry), def_bdir);
		gtk_widget_set_hexpand(ctx.bdir_entry, TRUE);
		browse_btn = gtk_button_new_with_label("Wybierz…");
		gtk_box_pack_start(GTK_BOX(ctx.bdir_box), ctx.bdir_entry, TRUE, TRUE, 0);
		gtk_box_pack_start(GTK_BOX(ctx.bdir_box), browse_btn, FALSE, FALSE, 0);
		ctx.bdir_info = gtk_label_new("");
		gtk_label_set_xalign(GTK_LABEL(ctx.bdir_info), 0.0f);
		gtk_label_set_line_wrap(GTK_LABEL(ctx.bdir_info), TRUE);
		gtk_grid_attach(GTK_GRID(grid), ctx.bdir_label, 0, 10, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), ctx.bdir_box, 1, 10, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), ctx.bdir_info, 0, 11, 2, 1);
		g_signal_connect(ctx.bdir_entry, "changed",
		    G_CALLBACK(resize_bdir_changed), &ctx);
		g_signal_connect(browse_btn, "clicked",
		    G_CALLBACK(resize_bdir_browse), &ctx);
		resize_update_backup_info(&ctx);
	}
	ctx.warning = gtk_label_new("");
	gtk_label_set_line_wrap(GTK_LABEL(ctx.warning), TRUE);
	gtk_label_set_xalign(GTK_LABEL(ctx.warning), 0.0f);
	gtk_grid_attach(GTK_GRID(grid), ctx.warning, 0, 7, 2, 1);
	if (!can_left && before > 0 && left_reason[0] != '\0') {
		char info[1400];

		pm_tr_buffer(reason, sizeof reason);
		pm_tr_buffer(left_reason, sizeof left_reason);
		snprintf(info, sizeof info, "%s\n%s: %s",
		    reason, pm_tr("Powiększanie w lewo"), left_reason);
		label = gtk_label_new(info);
	} else {
		label = gtk_label_new(reason);
	}
	gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 8, 2, 1);
	/* Dodatkowe, czytelne etykiety zakresu obok pól liczbowych. */
	if (ctx.left_mode) {
		pm_size_details(current * ss, ss, min, sizeof min);
		pm_tr_buffer(min, sizeof min);
		pm_size_details(left_max_lba * ss, ss, max, sizeof max);
		pm_tr_buffer(max, sizeof max);
	}
	minlabel = gtk_label_new(min);
	maxlabel = gtk_label_new(max);
	ctx.minlabel = minlabel;
	ctx.maxlabel = maxlabel;
	gtk_widget_set_tooltip_text(minlabel, "Minimum geometryczne; dla ext nie jest to minimum zawartości FS.");
	gtk_widget_set_tooltip_text(maxlabel, "Najbliższa przeszkoda lub koniec kontenera.");
	gtk_grid_attach(GTK_GRID(grid), minlabel, 0, 9, 1, 1);
	gtk_grid_attach(GTK_GRID(grid), maxlabel, 1, 9, 1, 1);
	resize_update_summary(&ctx);
	g_signal_connect(spin, "value-changed", G_CALLBACK(resize_spin_changed), &ctx);
	resize_spin_changed(GTK_SPIN_BUTTON(spin), &ctx);
	resize_sync_buttons(&ctx);
	gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), grid);
	gtk_widget_show_all(dialog);
	if (ctx.bdir_label != NULL) {
		gboolean show_bdir = (ctx.ffs || ctx.offline_bsd) && current > minimum &&
		    (uint64_t)gtk_spin_button_get_value(GTK_SPIN_BUTTON(spin)) < current;
		gtk_widget_set_visible(ctx.bdir_label, show_bdir);
		gtk_widget_set_visible(ctx.bdir_box, show_bdir);
		gtk_widget_set_visible(ctx.bdir_info, show_bdir);
	}
	if (app->selftest && (getenv("PM_SELFTEST_RESIZE") != NULL ||
	    (app->mode == PM_MODE_DEVICE && getenv("PM_SELFTEST_FFS_GROW") != NULL) ||
	    (app->mode == PM_MODE_IMAGE && getenv("PM_SELFTEST_RESIZE_APPLY_MIB") != NULL))) {
		ctx.dialog = dialog; ctx.spin = spin; ctx.app = app;
		g_timeout_add(250, resize_selftest_probe, &ctx);
	}
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	if (response == GTK_RESPONSE_OK) {
		uint64_t lo = ctx.left_mode ? current : minimum;
		uint64_t hi = ctx.left_mode ? left_max_lba : maximum;

		selected = (uint64_t)gtk_spin_button_get_value(GTK_SPIN_BUTTON(spin));
		selected = pm_partition_resize_snap(disk, part, selected,
		    lo, hi);
		growing = selected > current;
		if (selected == current) {
			gtk_widget_destroy(dialog);
			return;
		}
		if (growing && mounted) {
			gtk_widget_destroy(dialog);
			app_error(app, "Partycja zamontowana",
			    "Zmiana rozmiaru wymaga odmontowania. growfs(8) w "
			    "OpenBSD 8.0 nie obsługuje zamontowanych FFS.");
			return;
		}
		if (!growing && !shrink) {
			gtk_widget_destroy(dialog);
			app_error(app, "Zmniejszanie niedostępne",
			    reason[0] != '\0' ? reason :
			    "Zmniejszanie tego systemu plików nie jest "
			    "obsługiwane w OpenBSD 8.0; nie wolno ucinać FS.");
			return;
		}
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_RESIZE;
		op.level = part->kind;
		snprintf(op.target_id, sizeof op.target_id, "%s", part->id);
		snprintf(op.fs, sizeof op.fs, "%s", part->fs);
		op.start_lba = ctx.left_mode ? (start + current) - selected : start;
		op.size_lba = selected;
		op.grow_fs = ctx.left_mode ? 1 : (ctx.fs_resize && growing &&
		    gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(grow)));
		if ((ffs || ctx.offline_bsd) && !growing && ctx.bdir_entry != NULL) {
			const char *bdir = gtk_entry_get_text(GTK_ENTRY(ctx.bdir_entry));
			char berr[256] = "";

			if (pm_backup_dir_validate(bdir, disk, part, NULL,
			    berr, sizeof berr) != 0) {
				gtk_widget_destroy(dialog);
				app_error(app, ctx.offline_bsd ?
				    "Nieprawidłowy katalog roboczy" :
				    "Nieprawidłowy katalog kopii dump", berr);
				return;
			}
			snprintf(op.backup_dir, sizeof op.backup_dir, "%s", bdir);
		}
		gtk_widget_destroy(dialog);
		app_queue_op(app, &op);
	} else
		gtk_widget_destroy(dialog);
	if (!ctx.fs_resize) {
		g_object_ref_sink(grow);
		g_object_unref(grow);
	}
}

struct MoveDlgCtx {
	PmMoveOption opts[32];
	int count;
	GtkWidget *detail;
};

static void
move_combo_changed(GtkComboBox *combo, gpointer data)
{
	struct MoveDlgCtx *ctx = data;
	int idx = gtk_combo_box_get_active(combo);

	if (idx >= 0 && idx < ctx->count)
		gtk_label_set_text(GTK_LABEL(ctx->detail), ctx->opts[idx].detail);
}

static gboolean
move_selftest_accept(gpointer data)
{
	gtk_dialog_response(GTK_DIALOG(data), GTK_RESPONSE_OK);
	return G_SOURCE_REMOVE;
}

static void
on_move_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;
	PmDisk *disk = app_display_disk(app);
	PmPartition *part = NULL;
	struct MoveDlgCtx ctx;
	GtkWidget *dialog, *box, *combo, *hdr;
	PmOperation op;
	gint response;
	int i, idx;

	(void)w;
	if (disk == NULL || app_selected_part(app, &part, NULL) != 0 || part == NULL)
		return;
	memset(&ctx, 0, sizeof ctx);
	ctx.count = pm_move_options(disk, part, ctx.opts, 32);
	if (ctx.count <= 0) {
		app_error(app, "Brak miejsca do przeniesienia",
		    "Brak odpowiedniego wolnego obszaru (o wystarczającym rozmiarze), "
		    "w który można przenieść tę partycję.");
		return;
	}
	dialog = gtk_dialog_new_with_buttons(pm_tr("Przenieś partycję wraz z danymi"),
	    GTK_WINDOW(app->window),
	    GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
	    pm_tr("Anuluj"), GTK_RESPONSE_CANCEL,
	    pm_tr("Dodaj do kolejki"), GTK_RESPONSE_OK, NULL);
	(void)attach_movable_titlebar(dialog, "Przenieś partycję wraz z danymi");
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_container_set_border_width(GTK_CONTAINER(box), 12);
	hdr = gtk_label_new(NULL);
	gtk_label_set_markup(GTK_LABEL(hdr), g_markup_printf_escaped(
	    "<b>Wybierz docelowe położenie dla %s</b>", part->id));
	gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
	gtk_box_pack_start(GTK_BOX(box), hdr, FALSE, FALSE, 0);
	combo = gtk_combo_box_text_new();
	for (i = 0; i < ctx.count; i++)
		gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo),
		    ctx.opts[i].text);
	gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
	gtk_box_pack_start(GTK_BOX(box), combo, FALSE, FALSE, 0);
	ctx.detail = gtk_label_new(ctx.opts[0].detail);
	gtk_label_set_line_wrap(GTK_LABEL(ctx.detail), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(ctx.detail), 78);
	gtk_label_set_xalign(GTK_LABEL(ctx.detail), 0.0f);
	gtk_box_pack_start(GTK_BOX(box), ctx.detail, FALSE, FALSE, 0);
	g_signal_connect(combo, "changed", G_CALLBACK(move_combo_changed), &ctx);
	gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), box);
	gtk_widget_set_size_request(dialog, 580, -1);
	gtk_widget_show_all(dialog);
	if (app->selftest &&
	    getenv("PM_SELFTEST_MOVE") != NULL)
		g_timeout_add(100, move_selftest_accept, dialog);
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	idx = gtk_combo_box_get_active(GTK_COMBO_BOX(combo));
	gtk_widget_destroy(dialog);
	if (response != GTK_RESPONSE_OK || idx < 0 || idx >= ctx.count)
		return;
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_MOVE;
	op.level = part->kind;
	snprintf(op.target_id, sizeof op.target_id, "%s", part->id);
	op.start_lba = ctx.opts[idx].start_lba;
	app_queue_op(app, &op);
}

struct ReorgDlgCtx {
	PmReorgOption opts[32];
	int count;
	GtkWidget *detail;
	GtkWidget *dest_check;
	GtkWidget *ok_btn;
};

static void
reorg_update_ui(struct ReorgDlgCtx *ctx, int idx)
{
	int dest;

	if (idx < 0 || idx >= ctx->count)
		return;
	gtk_label_set_text(GTK_LABEL(ctx->detail), ctx->opts[idx].detail);
	dest = ctx->opts[idx].destructive;
	gtk_widget_set_visible(ctx->dest_check, dest);
	if (!dest) {
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ctx->dest_check), FALSE);
		gtk_widget_set_sensitive(ctx->ok_btn, TRUE);
	} else {
		gtk_widget_set_sensitive(ctx->ok_btn,
		    gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ctx->dest_check)));
	}
}

static void
reorg_combo_changed(GtkComboBox *combo, gpointer data)
{
	struct ReorgDlgCtx *ctx = data;

	reorg_update_ui(ctx, gtk_combo_box_get_active(combo));
}

static void
reorg_check_toggled(GtkToggleButton *btn, gpointer data)
{
	struct ReorgDlgCtx *ctx = data;

	gtk_widget_set_sensitive(ctx->ok_btn, gtk_toggle_button_get_active(btn));
}

static void
on_reorg_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;
	PmDisk *disk = app_display_disk(app);
	struct ReorgDlgCtx ctx;
	GtkWidget *dialog, *box, *combo, *hdr;
	gint response;
	int i, idx;

	(void)w;
	if (disk == NULL)
		return;
	memset(&ctx, 0, sizeof ctx);
	ctx.count = pm_reorg_options(disk, ctx.opts, 32);
	if (ctx.count <= 0) {
		app_error(app, "Reorganizacja MBR niedostępna",
		    "Brak dostępnego wariantu reorganizacji (wymagana pełna tablica "
		    "4 partycji podstawowych MBR bez Extended oraz wolne miejsce).");
		return;
	}
	dialog = gtk_dialog_new_with_buttons(pm_tr("Reorganizacja pełnej tablicy MBR"),
	    GTK_WINDOW(app->window),
	    GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
	    pm_tr("Anuluj"), GTK_RESPONSE_CANCEL,
	    pm_tr("Dodaj plan do kolejki"), GTK_RESPONSE_OK, NULL);
	(void)attach_movable_titlebar(dialog, "Reorganizacja pełnej tablicy MBR");
	ctx.ok_btn = gtk_dialog_get_widget_for_response(GTK_DIALOG(dialog),
	    GTK_RESPONSE_OK);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_container_set_border_width(GTK_CONTAINER(box), 12);
	hdr = gtk_label_new(NULL);
	gtk_label_set_markup(GTK_LABEL(hdr),
	    "<b>Wybierz wariant zwolnienia slotu MBR i utworzenia kontenera Extended:</b>");
	gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
	gtk_box_pack_start(GTK_BOX(box), hdr, FALSE, FALSE, 0);
	combo = gtk_combo_box_text_new();
	for (i = 0; i < ctx.count; i++)
		gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo),
		    ctx.opts[i].text);
	gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
	gtk_box_pack_start(GTK_BOX(box), combo, FALSE, FALSE, 0);
	ctx.detail = gtk_label_new("");
	gtk_label_set_line_wrap(GTK_LABEL(ctx.detail), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(ctx.detail), 82);
	gtk_label_set_xalign(GTK_LABEL(ctx.detail), 0.0f);
	gtk_box_pack_start(GTK_BOX(box), ctx.detail, FALSE, FALSE, 0);
	ctx.dest_check = gtk_check_button_new_with_label(
	    "Potwierdzam operację DESTRUKCYJNĄ: dane wybranej partycji zostaną bezpowrotnie usunięte");
	gtk_box_pack_start(GTK_BOX(box), ctx.dest_check, FALSE, FALSE, 0);
	g_signal_connect(combo, "changed", G_CALLBACK(reorg_combo_changed), &ctx);
	g_signal_connect(ctx.dest_check, "toggled", G_CALLBACK(reorg_check_toggled), &ctx);
	gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), box);
	gtk_widget_set_size_request(dialog, 660, -1);
	gtk_widget_show_all(dialog);
	reorg_update_ui(&ctx, 0);
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	idx = gtk_combo_box_get_active(GTK_COMBO_BOX(combo));
	gtk_widget_destroy(dialog);
	if (response != GTK_RESPONSE_OK || idx < 0 || idx >= ctx.count)
		return;
	if (!ctx.opts[idx].destructive) {
		PmOperation op;
		memset(&op, 0, sizeof op);
		op.kind = PM_OP_TO_LOGICAL;
		op.level = PM_KIND_MBR;
		snprintf(op.target_id, sizeof op.target_id, "%s",
		    ctx.opts[idx].target_id);
		op.start_lba = ctx.opts[idx].ext_start;
		op.size_lba = ctx.opts[idx].ext_size;
		app_queue_op(app, &op);
	} else {
		PmOperation ops[2];
		memset(ops, 0, sizeof ops);
		ops[0].kind = PM_OP_DELETE;
		ops[0].level = PM_KIND_MBR;
		snprintf(ops[0].target_id, sizeof ops[0].target_id, "%s",
		    ctx.opts[idx].target_id);
		ops[1].kind = PM_OP_CREATE;
		ops[1].level = PM_KIND_MBR;
		snprintf(ops[1].type, sizeof ops[1].type, "Extended");
		ops[1].start_lba = ctx.opts[idx].ext_start;
		ops[1].size_lba = ctx.opts[idx].ext_size;
		app_queue_ops(app, ops, 2);
	}
}

static void
on_format_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;
	PmDisk *disk = app_display_disk(app);
	PmPartition *part = NULL;
	GtkWidget *dialog, *grid, *combo, *label, *note;
	gint response;
	PmOperation op;
	const PmFsType *fs;
	const char *preferred, *type;
	const PmPartitionType *pt;
	GString *unavailable;
	char where[PM_TEXT_LEN];
	size_t n, i;
	int image;

	(void)w;
	if (disk == NULL || app_selected_part(app, &part, NULL) != 0 ||
	    part == NULL)
		return;
	if (part->child_count > 0 || part->has_label ||
	    pm_type_is_openbsd(part->type, part->type_guid, part->mbr_type)) {
		app_error(app, "Nie można formatować",
		    "To kontener OpenBSD z disklabel. Wybierz partycję "
		    "wewnętrzną.");
		return;
	}
	if (pm_partition_mounted(disk, part, where, sizeof where)) {
		char msg[256];

		snprintf(msg, sizeof msg,
		    "Partycja %s jest zamontowana%s%s. Odmontuj ją przed "
		    "formatowaniem.", part->id, where[0] ? " w " : "",
		    where[0] ? where : "");
		app_error(app, "Partycja zamontowana", msg);
		return;
	}
	image = disk->image_backed || app->mode == PM_MODE_IMAGE;
	dialog = gtk_dialog_new_with_buttons(pm_tr("Formatowanie partycji"),
	    GTK_WINDOW(app->window), GTK_DIALOG_MODAL |
	    GTK_DIALOG_DESTROY_WITH_PARENT,
	    pm_tr("Anuluj"), GTK_RESPONSE_CANCEL, pm_tr("Dodaj do kolejki"),
	    GTK_RESPONSE_OK, NULL);
	(void)attach_movable_titlebar(dialog, "Formatowanie partycji");
	grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
	gtk_container_set_border_width(GTK_CONTAINER(grid), 10);
	label = gtk_label_new(NULL);
	{
		char human[64];

		pm_human_iec(part->size, human, sizeof human);
		gtk_label_set_markup(GTK_LABEL(label),
		    g_markup_printf_escaped(
		    "<b>%s</b> · %s · %s", part->id,
		    part->type[0] ? part->type : "typ nieznany", human));
	}
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 0, 2, 1);

	label = gtk_label_new("System plików:");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 1, 1, 1);
	combo = gtk_combo_box_text_new();
	fs = pm_fs_table(&n);
	unavailable = g_string_new(NULL);
	pt = part->kind == PM_KIND_GPT ? pm_type_by_guid(part->type_guid) :
	    pm_type_by_mbr(part->mbr_type);
	type = pt ? pt->name : part->type;
	if (part->kind == PM_KIND_MBR || part->kind == PM_KIND_LOGICAL) {
		if (part->mbr_type == 0x04 || part->mbr_type == 0x0e)
			type = "FAT16";
		else if (part->mbr_type == 0x0b)
			type = "FAT32";
	}
	if (part->kind == PM_KIND_LABEL) {
		if (pm_fs_is_ffs(part->fs) || !strcasecmp(part->fs, "4.2BSD"))
			type = "__label_ffs__";
		else if (pm_fs_is_fat(part->fs))
			type = "__label_fat__";
		else if (!strncasecmp(part->fs, "ext", 3))
			type = "__label_ext__";
		else if (!strcasecmp(part->fs, "NTFS"))
			type = "NTFS";
		else
			type = "disklabel";
	}
	preferred = part->fs[0] ? part->fs : pm_type_default_fs(type);
	for (i = 0; i < n; i++) {
		int tool;

		if (!format_matches(type, disk->scheme, fs[i].id))
			continue;
		tool = pm_fs_available(fs[i].id, image);
		if (!tool || (pm_format_type(fs[i].id) &&
		    !pm_format_geometry(fs[i].id, part->size, part->sector_size))) {
			if (unavailable->len > 0)
				ui_string_append(unavailable, ", ");
			g_string_append_printf(unavailable, "%s (%s)", fs[i].label,
			    pm_tr(!tool ? "brak narzędzia" : !strcmp(fs[i].id, "xfs") ?
			    "minimum 300 MiB" : pm_fs_foreign_ufs(fs[i].id) ?
			    "minimum 8 MiB, wielokrotność 4 KiB" :
			    "nieobsługiwany rozmiar partycji lub sektora"));
			continue;
		}
		gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo),
		    fs[i].id, fs[i].label);
	}
	if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), preferred) &&
	    !gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), "NTFS"))
		gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
	if (gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) < 0)
		gtk_dialog_set_response_sensitive(GTK_DIALOG(dialog), GTK_RESPONSE_OK, FALSE);
	gtk_grid_attach(GTK_GRID(grid), combo, 1, 1, 1, 1);

	label = gtk_label_new(NULL);
	gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	if (image)
		gtk_label_set_markup(GTK_LABEL(label),
		    "<span size='small'>Formatowanie nieodwracalnie usuwa "
		    "zawartość partycji w obrazie. Zapis jest atomowy: "
		    "najpierw kopia robocza i weryfikacja.</span>");
	else
		gtk_label_set_markup(GTK_LABEL(label),
		    "<span size='small'>Formatowanie nieodwracalnie usuwa "
		    "zawartość partycji. Backend użyje urządzenia "
		    "partycji ustalonego z aktualnego disklabel.</span>");
	gtk_grid_attach(GTK_GRID(grid), label, 0, 2, 2, 1);

	note = gtk_label_new(NULL);
	gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
	gtk_label_set_xalign(GTK_LABEL(note), 0.0f);
	gtk_widget_set_sensitive(note, FALSE);
	if (unavailable->len == 0)
		ui_string_append(unavailable,
		    gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) < 0 ?
		    format_reason(type, disk->scheme) :
		    "Dostępne formaty odpowiadają typowi partycji.");
	else
		g_string_prepend(unavailable, pm_tr("Niedostępne: "));
	gtk_label_set_text(GTK_LABEL(note), unavailable->str);
	g_string_free(unavailable, TRUE);
	gtk_grid_attach(GTK_GRID(grid), note, 0, 3, 2, 1);

	gtk_container_add(GTK_CONTAINER(
	    gtk_dialog_get_content_area(GTK_DIALOG(dialog))), grid);
	gtk_widget_set_size_request(dialog, 540, -1);
	gtk_widget_show_all(dialog);
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	if (response != GTK_RESPONSE_OK) {
		gtk_widget_destroy(dialog);
		return;
	}
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_FORMAT;
	snprintf(op.target_id, sizeof op.target_id, "%s", part->id);
	{
		const char *id = gtk_combo_box_get_active_id(
		    GTK_COMBO_BOX(combo));

		if (id == NULL || id[0] == '\0') {
			gtk_widget_destroy(dialog);
			app_error(app, "Brak systemu plików",
			    "Nie wybrano systemu plików do formatowania.");
			return;
		}
		snprintf(op.fs, sizeof op.fs, "%s", id);
	}
	gtk_widget_destroy(dialog);
	app_queue_op(app, &op);
}

static void
on_growfs_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;
	PmDisk *disk = app_display_disk(app);
	PmPartition *part = NULL;
	PmOperation op;
	char where[PM_TEXT_LEN];

	(void)w;
	if (app->mode == PM_MODE_IMAGE) {
		app_error(app, "Niedostępne w trybie obrazu",
		    "growfs wymaga surowego urządzenia i nie jest wykonywany "
		    "na obrazie pliku. Możesz zmienić samą tablicę partycji.");
		return;
	}
	if (app_selected_part(app, &part, NULL) != 0 || part == NULL) {
		app_error(app, "Brak wyboru",
		    "Wybierz partycję disklabel z systemem plików ffs.");
		return;
	}
	if (part->kind != PM_KIND_LABEL ||
	    strcasecmp(part->fs, "ffs") != 0) {
		app_error(app, "Nie można powiększyć",
		    "growfs działa tylko na partycjach disklabel z ffs.");
		return;
	}
	if (pm_partition_mounted(disk, part, where, sizeof where)) {
		char msg[256];

		snprintf(msg, sizeof msg,
		    "Partycja %s jest zamontowana%s%s. Odmontuj ją przed "
		    "growfs.", part->id, where[0] ? " w " : "",
		    where[0] ? where : "");
		app_error(app, "Partycja zamontowana", msg);
		return;
	}
	{
		uint64_t rmin = 0, rmax = 0;
		int rsh = 0, rgr = 0;

		if (pm_partition_resize_limits(disk, part, &rmin, &rmax, &rsh,
		    &rgr, NULL, 0) == 0 && rgr) {
			uint32_t ss = part->sector_size != 0 ? part->sector_size :
			    (disk->sector_size != 0 ? disk->sector_size : 512);
			uint64_t cur = pm_partition_size_lba(part);
			char free_h[32];
			GtkWidget *md;
			gint resp;

			pm_human_iec((rmax - cur) * ss, free_h, sizeof free_h);
			md = gtk_message_dialog_new(GTK_WINDOW(app->window),
			    GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
			    GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
			    pm_tr("Powiększ partycję i system plików FFS (%s)"), part->id);
			(void)attach_movable_titlebar(md, "Powiększ FFS");
			gtk_message_dialog_format_secondary_text(
			    GTK_MESSAGE_DIALOG(md),
			    pm_tr("Za partycją %s dostępne jest %s wolnego miejsca.\n\n"
			    "Samo growfs(8) powiększa FFS tylko do obecnych granic "
			    "partycji w disklabel. Wybierz „Powiększ partycję + FFS…”, "
			    "aby w jednym planie zaktualizować disklabel i powiększyć FFS, "
			    "albo „Tylko growfs”, jeśli granice partycji zostały już "
			    "wcześniej powiększone."), part->id, free_h);
			gtk_dialog_add_button(GTK_DIALOG(md), "Anuluj",
			    GTK_RESPONSE_CANCEL);
			gtk_dialog_add_button(GTK_DIALOG(md), "Tylko growfs",
			    GTK_RESPONSE_NO);
			gtk_dialog_add_button(GTK_DIALOG(md), "Powiększ partycję + FFS…",
			    GTK_RESPONSE_YES);
			gtk_dialog_set_default_response(GTK_DIALOG(md),
			    GTK_RESPONSE_YES);
			resp = gtk_dialog_run(GTK_DIALOG(md));
			gtk_widget_destroy(md);
			if (resp == GTK_RESPONSE_YES) {
				on_resize_clicked(w, app);
				return;
			}
			if (resp != GTK_RESPONSE_NO)
				return;
		} else if (!app_confirm(app, FALSE, "Powiększyć system plików ffs?",
		    "growfs powiększy system plików do aktualnego rozmiaru "
		    "partycji w disklabel (przydatne, gdy granice partycji zostały "
		    "już wcześniej powiększone, a FFS jeszcze nie). "
		    "Operacja zostanie dodana do kolejki.")) {
			return;
		}
	}
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_GROWFS;
	snprintf(op.target_id, sizeof op.target_id, "%s", part->id);
	app_queue_op(app, &op);
}

static void
on_init_table(PmApp *app, PmScheme scheme)
{
	PmDisk *disk = app_display_disk(app);
	PmPlan candidate;
	PmOperation op;
	char err[512];
	char msg[512];

	if (app->mode == PM_MODE_READONLY || app->mode == PM_MODE_DEMO)
		return;
	if (disk == NULL) {
		app_error(app, "Brak dysku", "Nie wybrano dysku.");
		return;
	}
	if (pm_disk_has_mounts(disk) || pm_disk_whole_mounted(disk) ||
	    pm_disk_mounts_unresolved(disk)) {
		app_error(app, "Dysk ma zamontowane partycje",
		    "Utworzenie nowej tablicy usuwa wszystkie wpisy, więc "
		    "wymaga odmontowania wszystkich partycji tego dysku. "
		    "Po odmontowaniu odśwież dysk i spróbuj ponownie.");
		return;
	}
	snprintf(msg, sizeof msg,
	    "Utworzenie nowej tablicy %s usunie wszystkie obecne wpisy "
	    "partycji (%zu pozycji) i obszary disklabel tego dysku. "
	    "Operacja jest nieodwracalna i wykona się dopiero po "
	    "„Zastosuj zmiany”. Bieżąca kolejka zostanie zastąpiona.",
	    scheme == PM_SCHEME_GPT ? "GPT" : "MBR", disk->part_count);
	if (!app_confirm(app, FALSE, "Utworzyć nową tablicę partycji?", msg))
		return;
	memset(&op, 0, sizeof op);
	op.kind = PM_OP_INIT_TABLE;
	op.level = scheme == PM_SCHEME_GPT ? PM_KIND_GPT : PM_KIND_MBR;
	pm_plan_init(&candidate);
	if (pm_plan_add(&candidate, &op, err, sizeof err) != 0 ||
	    app_validate_plan(app, &candidate, err, sizeof err) != 0) {
		app_error(app, "Nie można utworzyć tablicy", err);
		return;
	}
	app->plan = candidate;
	app_queue_changed(app);
	app_set_status(app, "Dodano utworzenie nowej tablicy %s.",
	    scheme == PM_SCHEME_GPT ? "GPT" : "MBR");
}

static void
on_init_gpt_clicked(GtkWidget *w, gpointer data)
{
	(void)w;
	on_init_table(data, PM_SCHEME_GPT);
}

static void
on_init_mbr_clicked(GtkWidget *w, gpointer data)
{
	(void)w;
	on_init_table(data, PM_SCHEME_MBR);
}

static gboolean
on_part_button_press(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
	PmApp *app = data;
	GtkTreePath *path = NULL;

	if ((app->mode != PM_MODE_IMAGE && app->mode != PM_MODE_MANAGER &&
	    app->mode != PM_MODE_DEVICE) ||
	    ev->button != 3)
		return FALSE;
	if (gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(w), (gint)ev->x,
	    (gint)ev->y, &path, NULL, NULL, NULL)) {
		GtkTreeSelection *sel = gtk_tree_view_get_selection(
		    GTK_TREE_VIEW(w));

		gtk_tree_selection_select_path(sel, path);
		gtk_tree_path_free(path);
	}
	app_update_ops_sensitivity(app);
	gtk_widget_show_all(app->ops_menu);
	gtk_menu_popup_at_pointer(GTK_MENU(app->ops_menu), (GdkEvent *)ev);
	return TRUE;
}

static void
app_update_plan_bar(PmApp *app)
{
	char text[PM_NOTE_LEN];
	char err[512];
	int valid = 0;

	if (app == NULL || app->plan_bar == NULL)
		return;
	if (app->plan.count == 0 || app->mode == PM_MODE_DEMO ||
	    app->mode == PM_MODE_READONLY) {
		gtk_widget_hide(app->plan_bar);
		return;
	}
	valid = app_validate_plan(app, &app->plan, err, sizeof err) == 0;
	if (!valid)
		pm_tr_buffer(err, sizeof err);
	if (valid)
		snprintf(text, sizeof text,
		    "Plan zmian: %zu operacji · walidacja OK · zapis po "
		    "„Zastosuj zmiany”", app->plan.count);
	else
		snprintf(text, sizeof text,
		    "Plan zmian: %zu operacji · wymaga poprawy: %s",
		    app->plan.count, err);
	gtk_label_set_text(GTK_LABEL(app->plan_label), text);
	gtk_widget_set_sensitive(app->plan_undo_btn,
	    !app->apply_running && app->plan.count > 0);
	gtk_widget_set_sensitive(app->plan_clear_btn,
	    !app->apply_running && app->plan.count > 0);
	gtk_widget_set_sensitive(app->plan_apply_btn,
	    !app->apply_running && valid);
	gtk_widget_show(app->plan_bar);
}

static void
on_plan_undo_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;

	(void)w;
	if (app->apply_running || app->plan.count == 0)
		return;
	app->plan.count--;
	app_queue_changed(app);
	app_set_status(app, "Cofnięto ostatnią operację; kolejka: %zu.",
	    app->plan.count);
}

static void
on_plan_clear_clicked(GtkWidget *w, gpointer data)
{
	on_clear_queue_clicked(w, data);
}

static void
on_plan_apply_clicked(GtkWidget *w, gpointer data)
{
	on_apply_clicked(w, data);
}

static void
on_clear_queue_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;

	(void)w;
	if (app->apply_running)
		return;
	pm_plan_clear(&app->plan);
	app_queue_changed(app);
	app_set_status(app, "Kolejka operacji wyczyszczona.");
}

static void
app_close_queue_window(PmApp *app)
{
	GtkWidget *w;

	if (app == NULL || app->queue_window == NULL)
		return;
	w = app->queue_window;
	app->queue_window = NULL;
	app->queue_text = NULL;
	app->queue_status = NULL;
	app->queue_apply = NULL;
	if (gtk_widget_get_visible(w))
		gtk_widget_hide(w);
	gtk_widget_destroy(w);
	if (app->window != NULL) {
		GdkDisplay *dpy = gtk_widget_get_display(app->window);

		if (dpy != NULL)
			gdk_display_flush(dpy);
	}
}

static void
on_queue_response(GtkDialog *dialog, gint response_id, gpointer data)
{
	PmApp *app = data;

	(void)dialog;
	(void)response_id;
	app_close_queue_window(app);
	if (app->window != NULL)
		gtk_window_present(GTK_WINDOW(app->window));
}

static void
on_queue_clicked(GtkWidget *w, gpointer data)
{
	PmApp *app = data;

	(void)w;
	if (app->queue_window != NULL) {
		gtk_window_present(GTK_WINDOW(app->queue_window));
		return;
	}
	app->queue_window = gtk_dialog_new_with_buttons(pm_tr("Kolejka operacji"),
	    GTK_WINDOW(app->window), GTK_DIALOG_DESTROY_WITH_PARENT,
	    pm_tr("Zamknij"), GTK_RESPONSE_CLOSE, NULL);
	(void)attach_movable_titlebar(app->queue_window, "Kolejka operacji");
	gtk_window_set_default_size(GTK_WINDOW(app->queue_window), 760, 480);
	{
		GtkWidget *content = gtk_dialog_get_content_area(
		    GTK_DIALOG(app->queue_window));
		GtkWidget *scroll, *view, *box, *clear, *undo;

		scroll = gtk_scrolled_window_new(NULL, NULL);
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
		    GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
		view = gtk_text_view_new();
		gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
		gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
		gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view),
		    GTK_WRAP_WORD_CHAR);
		gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
		gtk_container_add(GTK_CONTAINER(scroll), view);
		gtk_box_pack_start(GTK_BOX(content), scroll, TRUE, TRUE, 6);
		app->queue_text = view;
		app->queue_status = gtk_label_new("");
		gtk_label_set_xalign(GTK_LABEL(app->queue_status), 0.0f);
		gtk_label_set_line_wrap(GTK_LABEL(app->queue_status), TRUE);
		gtk_box_pack_start(GTK_BOX(content), app->queue_status,
		    FALSE, FALSE, 6);
		box = gtk_button_box_new(GTK_ORIENTATION_HORIZONTAL);
		gtk_button_box_set_layout(GTK_BUTTON_BOX(box),
		    GTK_BUTTONBOX_END);
		gtk_box_set_spacing(GTK_BOX(box), 8);
		undo = gtk_button_new_with_label("Cofnij ostatnią");
		g_signal_connect(undo, "clicked",
		    G_CALLBACK(on_plan_undo_clicked), app);
		gtk_container_add(GTK_CONTAINER(box), undo);
		clear = gtk_button_new_with_label("Wyczyść kolejkę");
		g_signal_connect(clear, "clicked",
		    G_CALLBACK(on_clear_queue_clicked), app);
		gtk_container_add(GTK_CONTAINER(box), clear);
		app->queue_apply = gtk_button_new_with_label(
		    app->mode == PM_MODE_IMAGE ?
		    "Zastosuj zmiany (obraz)" :
		    "Zastosuj zmiany (doas)");
		g_signal_connect(app->queue_apply, "clicked",
		    G_CALLBACK(on_apply_clicked), app);
		gtk_container_add(GTK_CONTAINER(box), app->queue_apply);
		gtk_box_pack_start(GTK_BOX(content), box, FALSE, FALSE, 6);
	}
	g_signal_connect(app->queue_window, "destroy",
	    G_CALLBACK(on_queue_destroyed), app);
	g_signal_connect(app->queue_window, "response",
	    G_CALLBACK(on_queue_response), app);
	gtk_widget_show_all(app->queue_window);
	app_update_queue_window(app);
}

static void
pending_cleanup(PmApp *app)
{
	app_clear_password(app);
	if (app->pending_started_path[0] != '\0')
		unlink(app->pending_started_path);
	if (app->pending_result_path[0] != '\0')
		unlink(app->pending_result_path);
	if (app->pending_plan_path[0] != '\0')
		unlink(app->pending_plan_path);
	if (app->pending_plan_dir[0] != '\0')
		rmdir(app->pending_plan_dir);
	app->pending_backend[0] = '\0';
	app->pending_plan_dir[0] = '\0';
	app->pending_plan_path[0] = '\0';
	app->pending_result_path[0] = '\0';
	app->pending_started_path[0] = '\0';
}

static void
app_clear_password(PmApp *app)
{
	explicit_bzero(app->auth_password, sizeof app->auth_password);
	app->auth_password_len = 0;
	app->auth_password_ready = 0;
}

static void
app_cleanup_pty(PmApp *app)
{
	if (app->auth_watch_id != 0) {
		g_source_remove(app->auth_watch_id);
		app->auth_watch_id = 0;
	}
	if (app->auth_channel != NULL) {
		g_io_channel_unref(app->auth_channel);
		app->auth_channel = NULL;
	}
	if (app->auth_pty_fd >= 0) {
		close(app->auth_pty_fd);
		app->auth_pty_fd = -1;
	}
	explicit_bzero(app->auth_tail, sizeof app->auth_tail);
}

/*
 * Sprawdza, czy doas w ogóle potrzebuje hasła (reguła nopass albo ważna
 * pamięć podręczna). Nie uruchamia backendu i nie dotyka dysku.
 */
static int
doas_needs_password(void)
{
	gchar *argv[4];
	GError *gerr = NULL;
	gint wait_status = 0;
	int needed = 1;

	argv[0] = (gchar *)"/usr/bin/doas";
	argv[1] = (gchar *)"-n";
	argv[2] = (gchar *)"/usr/bin/true";
	argv[3] = NULL;
	if (g_spawn_sync(NULL, argv, NULL,
	    G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
	    NULL, NULL, NULL, NULL, &wait_status, &gerr)) {
		if (WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0)
			needed = 0;
	}
	g_clear_error(&gerr);
	return needed;
}

static int
pty_write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);

		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfd;

			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			if (poll(&pfd, 1, 1000) > 0)
				continue;
		}
		return -1;
	}
	return 0;
}

/*
 * Modalne okno hasła. Hasło jest tylko w pamięci GUI: nie trafia do
 * argumentów, środowiska, plików ani logów. Po skopiowaniu czyścimy
 * bufor GtkEntry i niszczymy okno.
 */
typedef struct {
	GtkWidget *window;
	gboolean active;
	gdouble start_x;
	gdouble start_y;
	gint win_x;
	gint win_y;
} DialogDragState;

static gboolean
on_titlebar_button_press(GtkWidget *widget, GdkEventButton *event,
    gpointer data)
{
	DialogDragState *st = data;

	(void)widget;
	if (event->type == GDK_BUTTON_PRESS && event->button == 1 &&
	    st->window != NULL) {
		st->active = TRUE;
		st->start_x = event->x_root;
		st->start_y = event->y_root;
		gtk_window_get_position(GTK_WINDOW(st->window),
		    &st->win_x, &st->win_y);
		return TRUE;
	}
	return FALSE;
}

static gboolean
on_titlebar_motion(GtkWidget *widget, GdkEventMotion *event, gpointer data)
{
	DialogDragState *st = data;

	(void)widget;
	if (st->active && (event->state & GDK_BUTTON1_MASK) &&
	    st->window != NULL) {
		gint nx = st->win_x + (gint)(event->x_root - st->start_x);
		gint ny = st->win_y + (gint)(event->y_root - st->start_y);

		gtk_window_move(GTK_WINDOW(st->window), nx, ny);
		return TRUE;
	}
	return FALSE;
}

static gboolean
on_titlebar_button_release(GtkWidget *widget, GdkEventButton *event,
    gpointer data)
{
	DialogDragState *st = data;

	(void)widget;
	if (event->button == 1)
		st->active = FALSE;
	return FALSE;
}

static void
on_titlebar_realize(GtkWidget *widget, gpointer data)
{
	GdkWindow *gw = gtk_widget_get_window(widget);
	GdkCursor *cur;

	(void)data;
	if (gw != NULL) {
		cur = gdk_cursor_new_from_name(gdk_window_get_display(gw),
		    "move");
		if (cur != NULL) {
			gdk_window_set_cursor(gw, cur);
			g_object_unref(cur);
		}
	}
}

static GtkWidget *
attach_movable_titlebar(GtkWidget *dialog, const char *title)
{
	GtkWidget *content, *evbox, *hbox, *grip, *lbl, *sep;
	DialogDragState *st;

	content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
	evbox = gtk_event_box_new();
	gtk_event_box_set_visible_window(GTK_EVENT_BOX(evbox), TRUE);
	gtk_widget_add_events(evbox,
	    GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
	    GDK_POINTER_MOTION_MASK);
	gtk_style_context_add_class(gtk_widget_get_style_context(evbox),
	    "header-bar");

	hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_container_set_border_width(GTK_CONTAINER(hbox), 8);
	grip = gtk_label_new("⋮⋮");
	lbl = gtk_label_new(title != NULL ? title : "");
	gtk_style_context_add_class(gtk_widget_get_style_context(lbl),
	    "title");
	gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
	gtk_box_pack_start(GTK_BOX(hbox), grip, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(hbox), lbl, TRUE, TRUE, 0);
	gtk_container_add(GTK_CONTAINER(evbox), hbox);

	st = g_new0(DialogDragState, 1);
	st->window = dialog;
	g_object_set_data_full(G_OBJECT(evbox), "pm-drag-state", st, g_free);
	g_signal_connect(evbox, "realize",
	    G_CALLBACK(on_titlebar_realize), NULL);
	g_signal_connect(evbox, "button-press-event",
	    G_CALLBACK(on_titlebar_button_press), st);
	g_signal_connect(evbox, "motion-notify-event",
	    G_CALLBACK(on_titlebar_motion), st);
	g_signal_connect(evbox, "button-release-event",
	    G_CALLBACK(on_titlebar_button_release), st);

	sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_box_pack_start(GTK_BOX(content), evbox, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(content), sep, FALSE, FALSE, 0);
	gtk_box_reorder_child(GTK_BOX(content), evbox, 0);
	gtk_box_reorder_child(GTK_BOX(content), sep, 1);
	gtk_widget_show_all(evbox);
	gtk_widget_show(sep);
	return lbl;
}

static int
app_prompt_password(PmApp *app, const char *reason, char *out,
    size_t outlen)
{
	GtkWidget *dialog, *content, *grid, *label, *entry;
	gint response;

	if (app->auth_test_mode == 2)
		return -1;
	out[0] = '\0';
	dialog = gtk_dialog_new_with_buttons(
	    pm_tr("Autoryzacja administratora"), GTK_WINDOW(app->window),
	    GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
	    pm_tr("_Anuluj"), GTK_RESPONSE_CANCEL,
	    pm_tr("_Autoryzuj"), GTK_RESPONSE_OK, NULL);
	gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_OK);
	content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
	(void)attach_movable_titlebar(dialog, "Autoryzacja administratora");
	grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
	gtk_container_set_border_width(GTK_CONTAINER(grid), 12);
	label = gtk_label_new(reason != NULL && reason[0] != '\0' ? reason :
	    "Podaj hasło administratora. Hasło jest przekazywane "
	    "bezpośrednio do systemowego doas przez PTY.");
	gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_grid_attach(GTK_GRID(grid), label, 0, 0, 1, 1);
	entry = gtk_entry_new();
	gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
	gtk_entry_set_invisible_char(GTK_ENTRY(entry), '*');
	gtk_entry_set_max_length(GTK_ENTRY(entry),
	    outlen > 1 ? (gint)outlen - 1 : 1);
	gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
	gtk_grid_attach(GTK_GRID(grid), entry, 0, 1, 1, 1);
	gtk_container_add(GTK_CONTAINER(content), grid);
	gtk_widget_set_size_request(dialog, 460, -1);
	gtk_widget_show_all(dialog);
	if (app->auth_test_mode == 3 || app->auth_test_mode == 4) {
		app->auth_test_probe_tries = 0;
		g_timeout_add(100, selftest_password_dialog_probe, app);
	}
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	if (response == GTK_RESPONSE_OK) {
		const char *text = gtk_entry_get_text(GTK_ENTRY(entry));

		if (text != NULL && strlen(text) >= outlen) {
			out[0] = '\0';
			gtk_entry_set_text(GTK_ENTRY(entry), "");
			app_destroy_modal(app, dialog);
			return -2;
		}
		snprintf(out, outlen, "%s", text != NULL ? text : "");
	}
	gtk_entry_set_text(GTK_ENTRY(entry), "");
	app_destroy_modal(app, dialog);
	return response == GTK_RESPONSE_OK ? 0 : -1;
}

/* Test GUI: znajduje pole hasła, sprawdza ukrywanie znaków i anuluje okno. */
static GtkWidget *
find_gtk_entry(GtkWidget *widget)
{
	if (widget == NULL)
		return NULL;
	if (GTK_IS_ENTRY(widget))
		return widget;
	if (GTK_IS_CONTAINER(widget)) {
		GList *children, *l;
		GtkWidget *found = NULL;

		children = gtk_container_get_children(GTK_CONTAINER(widget));
		for (l = children; l != NULL && found == NULL; l = l->next)
			found = find_gtk_entry(GTK_WIDGET(l->data));
		g_list_free(children);
		return found;
	}
	return NULL;
}

static gboolean
selftest_password_dialog_probe(gpointer data)
{
	PmApp *app = data;
	GList *tops;
	GtkWidget *dialog = NULL;

	app->auth_test_probe_tries++;
	for (tops = gtk_window_list_toplevels(); tops != NULL;
	    tops = tops->next) {
		GtkWidget *w = GTK_WIDGET(tops->data);
		const char *title;

		if (!GTK_IS_WINDOW(w) || !gtk_widget_get_visible(w))
			continue;
		title = gtk_window_get_title(GTK_WINDOW(w));
		if (title != NULL &&
		    strstr(title, "Autoryzacja administratora") != NULL) {
			dialog = w;
			break;
		}
	}
	if (dialog != NULL) {
		GtkWidget *entry = find_gtk_entry(dialog);

		app->auth_test_result = entry != NULL &&
		    gtk_entry_get_visibility(GTK_ENTRY(entry)) == FALSE &&
		    gtk_entry_get_invisible_char(GTK_ENTRY(entry)) == '*' &&
		    gtk_entry_get_max_length(GTK_ENTRY(entry)) > 0;
		if (app->auth_test_mode == 4 && entry != NULL) {
			gtk_entry_set_text(GTK_ENTRY(entry),
			    "dialog-test-value");
			gtk_dialog_response(GTK_DIALOG(dialog),
			    GTK_RESPONSE_OK);
		} else {
			gtk_dialog_response(GTK_DIALOG(dialog),
			    GTK_RESPONSE_CANCEL);
		}
		return G_SOURCE_REMOVE;
	}
	if (app->auth_test_probe_tries > 50) {
		/* Awaryjnie zamknij modalne okno, żeby test nie zawisł. */
		for (tops = gtk_window_list_toplevels(); tops != NULL;
		    tops = tops->next) {
			GtkWidget *w = GTK_WIDGET(tops->data);

			if (GTK_IS_DIALOG(w) && gtk_widget_get_visible(w)) {
				gtk_dialog_response(GTK_DIALOG(w),
				    GTK_RESPONSE_CANCEL);
				break;
			}
		}
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static gboolean
on_progress_delete(GtkWidget *widget, GdkEvent *event, gpointer data)
{
	(void)widget;
	(void)event;
	(void)data;
	/* Nie pozwól zamknąć okna w trakcie wykonywania planu. */
	return TRUE;
}

static void app_progress_hide(PmApp *app);

static void
on_progress_destroyed(GtkWidget *widget, gpointer data)
{
	PmApp *app = data;

	if (app->progress_dialog == widget) {
		app->progress_dialog = NULL;
		app->progress_bar = NULL;
		app->progress_label = NULL;
		app->progress_title_label = NULL;
		app->progress_delete_handler = 0;
	}
}

static void
app_progress_show(PmApp *app, const char *text)
{
	GtkWidget *content, *label, *bar;

	if (app->progress_dialog != NULL)
		app_progress_hide(app);
	app->progress_dialog = gtk_dialog_new();
	gtk_window_set_title(GTK_WINDOW(app->progress_dialog),
	    "Autoryzacja administratora");
	gtk_window_set_transient_for(GTK_WINDOW(app->progress_dialog),
	    GTK_WINDOW(app->window));
	gtk_window_set_modal(GTK_WINDOW(app->progress_dialog), TRUE);
	gtk_window_set_destroy_with_parent(GTK_WINDOW(app->progress_dialog),
	    TRUE);
	app->progress_delete_handler = g_signal_connect(app->progress_dialog,
	    "delete-event", G_CALLBACK(on_progress_delete), app);
	g_signal_connect(app->progress_dialog, "destroy",
	    G_CALLBACK(on_progress_destroyed), app);
	content = gtk_dialog_get_content_area(
	    GTK_DIALOG(app->progress_dialog));
	app->progress_title_label = attach_movable_titlebar(
	    app->progress_dialog, "Autoryzacja administratora");
	label = gtk_label_new(text);
	bar = gtk_progress_bar_new();
	gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_progress_bar_set_pulse_step(GTK_PROGRESS_BAR(bar), 0.1);
	gtk_box_pack_start(GTK_BOX(content), label, FALSE, FALSE, 8);
	gtk_box_pack_start(GTK_BOX(content), bar, FALSE, FALSE, 8);
	gtk_widget_set_size_request(app->progress_dialog, 460, -1);
	app->progress_bar = bar;
	app->progress_label = label;
	app->move_line_len = 0;
	app->move_last_bytes = 0;
	app->move_last_usec = 0;
	app->move_progress_active = FALSE;
	app->format_progress_active = FALSE;
	app->progress_start_usec = g_get_monotonic_time();
	app->progress_last_sec = 0;
	snprintf(app->progress_base, sizeof app->progress_base, "%s",
	    text != NULL ? pm_tr(text) : "");
	g_atomic_int_set(&app->format_progress, 0);
	gtk_widget_show_all(app->progress_dialog);
	if (app->pulse_id != 0)
		g_source_remove(app->pulse_id);
	app->pulse_id = g_timeout_add(100, pulse_progress, app);
}

static void
app_progress_hide(PmApp *app)
{
	GtkWidget *dlg;
	gulong del_id;

	if (app->pulse_id != 0) {
		g_source_remove(app->pulse_id);
		app->pulse_id = 0;
	}
	if (app->progress_dialog != NULL) {
		dlg = app->progress_dialog;
		del_id = app->progress_delete_handler;
		app->progress_dialog = NULL;
		app->progress_bar = NULL;
		app->progress_label = NULL;
		app->progress_title_label = NULL;
		app->progress_delete_handler = 0;
		if (del_id != 0 && g_signal_handler_is_connected(dlg, del_id))
			g_signal_handler_disconnect(dlg, del_id);
		app_destroy_modal(app, dlg);
	}
}

static int
plan_has_format(const PmPlan *plan)
{
	size_t i;

	for (i = 0; i < plan->count; i++)
		if (plan->ops[i].kind == PM_OP_FORMAT)
			return 1;
	return 0;
}

static void
format_elapsed(guint64 sec, char *buf, size_t len)
{
	guint64 h = sec / 3600, m = (sec % 3600) / 60, s = sec % 60;

	if (h > 0)
		snprintf(buf, len, "%llu:%02llu:%02llu",
		    (unsigned long long)h, (unsigned long long)m,
		    (unsigned long long)s);
	else
		snprintf(buf, len, "%02llu:%02llu",
		    (unsigned long long)m, (unsigned long long)s);
}

static void
app_progress_refresh_label(PmApp *app)
{
	char elapsed[32], full[460];
	gint64 now;
	guint64 sec = 0;

	if (app->progress_label == NULL || app->move_progress_active)
		return;
	now = g_get_monotonic_time();
	if (app->progress_start_usec > 0 && now > app->progress_start_usec)
		sec = (guint64)((now - app->progress_start_usec) / 1000000);
	format_elapsed(sec, elapsed, sizeof elapsed);
	snprintf(full, sizeof full, "%s\n%s: %s",
	    app->progress_base, pm_tr("Czas pracy"), elapsed);
	gtk_label_set_text(GTK_LABEL(app->progress_label), full);
}

static void
show_heartbeat_progress(PmApp *app, const char *line)
{
	unsigned long long tool_sec = 0;
	char tool[64] = "", telapsed[32];
	const char *stage;
	int n = 0;

	if (app->progress_bar == NULL ||
	    sscanf(line, "PMHEARTBEAT %llu %63s %n", &tool_sec, tool, &n) < 2 ||
	    n <= 0)
		return;
	stage = line + n;
	while (*stage == ' ')
		stage++;
	app->move_progress_active = FALSE;
	app->format_progress_active = FALSE;
	format_elapsed((guint64)tool_sec, telapsed, sizeof telapsed);
	if (stage[0] != '\0')
		snprintf(app->progress_base, sizeof app->progress_base,
		    "%s: %s (%s, %s)", pm_tr("Etap"), pm_tr(stage),
		    tool, telapsed);
	else
		snprintf(app->progress_base, sizeof app->progress_base,
		    "%s: %s (%s)", pm_tr("Etap"), tool, telapsed);
	app->progress_last_sec = -1;
	app_progress_refresh_label(app);
}

static void
show_format_progress(PmApp *app, unsigned stage, unsigned percent)
{
	static const char *names[] = {
		"Kopiowanie pozostałych danych obrazu", "Tworzenie systemu plików",
		"Zapis struktur systemu plików", "Synchronizacja zapisu",
		"Weryfikacja systemu plików", "Ponowny odczyt geometrii",
		"Kontrola integralności i dostępnego miejsca",
		"Relokacja danych i zmniejszanie systemu plików",
		"Weryfikacja integralności i rozmiaru systemu plików",
		"Zapis zweryfikowanego systemu plików",
		"Zmniejszanie granic partycji",
		"Ponowny odczyt i aktualizacja wolnego miejsca"
	};

	if (stage >= G_N_ELEMENTS(names) || percent > 99 || !app->progress_bar)
		return;
	app->move_progress_active = FALSE;
	app->format_progress_active = TRUE;
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->progress_bar),
	    percent / 100.0);
	snprintf(app->progress_base, sizeof app->progress_base, "%s — %s (%u%%)",
	    stage >= PM_SHRINK_CHECK ? "SHRINK" : "FORMAT",
	    pm_tr(names[stage]), percent);
	app->progress_last_sec = -1;
	app_progress_refresh_label(app);
}

static void
image_format_progress(unsigned stage, unsigned percent, void *arg)
{
	PmApp *app = arg;

	g_atomic_int_set(&app->format_progress, 1 + 100 * stage + percent);
}

static void
app_scan_move_progress(PmApp *app, const char *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if (buf[i] == '\n') {
			unsigned long long done, total;
			static const char *names[] = {
				"Kopiowanie danych", "Synchronizacja zapisu",
				"Weryfikacja danych", "Aktualizacja geometrii",
				"Końcowa kontrola geometrii"
			};
			char label[320];
			unsigned fmt, pct;
			int stage = PM_MOVE_COPY;
			gint64 now;
			gdouble rate = 0, percent;

			app->move_line[app->move_line_len] = '\0';
			if (sscanf(app->move_line, "PMFORMAT %u %u", &fmt, &pct) == 2)
				show_format_progress(app, fmt, pct);
			else if (strncmp(app->move_line, "PMHEARTBEAT ", 12) == 0)
				show_heartbeat_progress(app, app->move_line);
			else if (sscanf(app->move_line, "PMMOVE %llu %llu %d", &done,
			    &total, &stage) >= 2 && total != 0 && done <= total &&
			    stage >= 0 && stage <= PM_MOVE_FINISH &&
			    app->progress_bar != NULL) {
				now = g_get_monotonic_time();
				if (app->move_last_usec > 0 &&
				    now > app->move_last_usec &&
				    done >= app->move_last_bytes)
					rate = (gdouble)(done - app->move_last_bytes) *
					    1000000.0 / (now - app->move_last_usec) /
					    1048576.0;
				app->move_last_bytes = done;
				app->move_last_usec = now;
				app->move_progress_active = TRUE;
				/* Two transfers for copy, one for verification. */
				percent = 65.0 * done / total;
				if (stage == PM_MOVE_VERIFY)
					percent = 65.0 + 32.0 * done / total;
				else if (stage == PM_MOVE_GEOMETRY)
					percent = 98;
				else if (stage == PM_MOVE_FINISH)
					percent = 99;
				gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(
				    app->progress_bar), percent / 100);
				const PmDisk *cur = app_current_disk(app);
				const char *lr_pfx = (cur != NULL &&
				    pm_plan_has_left_resize(cur, &app->plan)) ?
				    pm_tr("RESIZE w lewo — etap 1/2: przenoszenie i weryfikacja danych (MOVE)") :
				    NULL;
				if (rate > 0 && (stage == PM_MOVE_COPY ||
				    stage == PM_MOVE_VERIFY))
					snprintf(label, sizeof label,
					    lr_pfx != NULL ? "%s\n%s: %.1f%% (%.1f MiB/s)" :
					    "%s%s: %.1f%% (%.1f MiB/s)",
					    lr_pfx != NULL ? lr_pfx : "",
					    pm_tr(names[stage]), percent, rate);
				else
					snprintf(label, sizeof label,
					    lr_pfx != NULL ? "%s\n%s: %.1f%%" :
					    "%s%s: %.1f%%",
					    lr_pfx != NULL ? lr_pfx : "",
					    pm_tr(names[stage]), percent);
				if (app->progress_label != NULL)
					gtk_label_set_text(GTK_LABEL(
					    app->progress_label), label);
			}
			app->move_line_len = 0;
		} else if (buf[i] != '\r' &&
		    app->move_line_len + 1 < sizeof app->move_line) {
			app->move_line[app->move_line_len++] = buf[i];
		} else if (app->move_line_len + 1 >= sizeof app->move_line) {
			app->move_line_len = 0;
		}
	}
}

/*
 * Skanuje wyłącznie tekst od doas. Nie wyświetla i nie loguje surowego
 * wyjścia. Prompt powoduje jednorazowe przesłanie hasła na PTY; błąd
 * autoryzacji natychmiast kończy proces, żeby doas nie ponawiał prób
 * bez wiedzy użytkownika.
 */
static void
app_scan_auth_output(PmApp *app, const char *buf, size_t len)
{
	char scan[sizeof app->auth_tail + 512 + 1];
	size_t tlen = strlen(app->auth_tail);
	size_t copy = len < 512 ? len : 512;
	size_t keep;
	size_t start;
	int recognized = 0;
	PmAuthOutcome outcome;

	if (tlen + copy >= sizeof scan)
		copy = sizeof scan - tlen - 1;
	memcpy(scan, app->auth_tail, tlen);
	memcpy(scan + tlen, buf, copy);
	scan[tlen + copy] = '\0';

	/*
	 * Najpierw błąd autoryzacji. Dzięki temu fragment zawierający
	 * jednocześnie "Authentication failed" i ponowny prompt nie
	 * zostanie błędnie uznany za zwykłe ponowienie hasła.
	 */
	outcome = pm_auth_classify_output(scan);
	if (outcome != PM_AUTH_NONE) {
		recognized = 1;
	}
	if (outcome != PM_AUTH_NONE && app->auth_failure == PM_AUTH_NONE) {
		app->auth_failure = outcome;
		snprintf(app->auth_detail, sizeof app->auth_detail,
		    "%s", pm_auth_outcome_text(outcome));
		if (app->auth_pid > 0)
			(void)kill(app->auth_pid, SIGTERM);
	}

	if (app->auth_failure == PM_AUTH_NONE &&
	    strcasestr(scan, "password:") != NULL) {
		recognized = 1;
		if (!app->auth_password_sent) {
			if (!app->auth_password_ready) {
				app->auth_failure = PM_AUTH_UNKNOWN;
				snprintf(app->auth_detail,
				    sizeof app->auth_detail,
				    "doas zażądał hasła, ale GUI go nie "
				    "posiada");
				if (app->auth_pid > 0)
					(void)kill(app->auth_pid,
					    SIGTERM);
			} else {
				char line[sizeof app->auth_password + 2];
				size_t n = app->auth_password_len;

				memcpy(line, app->auth_password, n);
				line[n++] = '\n';
				if (pty_write_all(app->auth_pty_fd, line,
				    n) != 0) {
					app->auth_failure = PM_AUTH_UNKNOWN;
					snprintf(app->auth_detail,
					    sizeof app->auth_detail,
					    "Nie można przekazać hasła "
					    "do PTY");
					if (app->auth_pid > 0)
						(void)kill(app->auth_pid,
						    SIGTERM);
				} else {
					app->auth_password_sent = 1;
					app->progress_start_usec =
					    g_get_monotonic_time();
					app->progress_last_sec = -1;
					snprintf(app->progress_base,
					    sizeof app->progress_base, "%s",
					    pm_tr("Hasło przekazane. "
					    "Trwa wykonywanie planu przez "
					    "uprzywilejowany backend…"));
					app_progress_refresh_label(app);
				}
				explicit_bzero(line, sizeof line);
				app_clear_password(app);
			}
		} else {
			app->auth_failure = PM_AUTH_UNKNOWN;
			snprintf(app->auth_detail, sizeof app->auth_detail,
			    "doas ponownie zażądał hasła");
			if (app->auth_pid > 0)
				(void)kill(app->auth_pid, SIGTERM);
		}
	}
	explicit_bzero(app->auth_tail, sizeof app->auth_tail);
	keep = tlen + copy;
	if (keep > 0 && !recognized) {
		start = keep > sizeof app->auth_tail - 1 ?
		    keep - (sizeof app->auth_tail - 1) : 0;
		memcpy(app->auth_tail, scan + start, keep - start);
		app->auth_tail[keep - start] = '\0';
	}
	explicit_bzero(scan, sizeof scan);
}

static gboolean
on_auth_pty_event(GIOChannel *channel, GIOCondition cond, gpointer data)
{
	PmApp *app = data;
	char buf[512];
	gsize n;
	GIOStatus st;

	(void)channel;
	for (;;) {
		n = 0;
		st = g_io_channel_read_chars(channel, buf, sizeof buf, &n,
		    NULL);
		if (st != G_IO_STATUS_NORMAL || n == 0)
			break;
		app_scan_move_progress(app, buf, (size_t)n);
		app_scan_auth_output(app, buf, (size_t)n);
		explicit_bzero(buf, sizeof buf);
	}
	if ((cond & G_IO_ERR) && app->auth_failure == PM_AUTH_NONE) {
		app->auth_failure = PM_AUTH_UNKNOWN;
		snprintf(app->auth_detail, sizeof app->auth_detail,
		    "Błąd odczytu PTY");
		if (app->auth_pid > 0)
			(void)kill(app->auth_pid, SIGTERM);
	}
	if (cond & (G_IO_HUP | G_IO_ERR)) {
		app->auth_watch_id = 0;
		return FALSE;
	}
	return TRUE;
}

static void
app_cancel_pending_auth(PmApp *app)
{
	pending_cleanup(app);
	app_set_status(app,
	    "Anulowano autoryzację. Plan operacji pozostał w kolejce.");
	app_info(app, "Autoryzacja anulowana",
	    "Backend nie został uruchomiony i żadna operacja nie została "
	    "wykonana. Plan operacji pozostaje w kolejce.");
	app_update_queue_window(app);
	app_update_ops_sensitivity(app);
	app_update_plan_bar(app);
}

static int
app_launch_doas(PmApp *app, const char *reason)
{
	char password[512];
	char err[512];
	int need;
	int master = -1;
	pid_t pid;

	password[0] = '\0';
	if (app->pending_backend[0] == '\0' ||
	    app->pending_plan_path[0] == '\0') {
		app_error(app, "Brak planu autoryzacji",
		    "Nie przygotowano planu lub ścieżki backendu.");
		return -1;
	}
	need = doas_needs_password();
	if (app->auth_test_mode == 1 || app->auth_test_mode == 3)
		need = 1;
	if (need) {
		if (app->auth_test_mode == 1) {
			snprintf(password, sizeof password,
			    "definitely-wrong-password");
		} else if (app->auth_test_mode == 2) {
			app_cancel_pending_auth(app);
			return -1;
		} else {
			int prc = app_prompt_password(app, reason, password,
			    sizeof password);

			if (prc == -2) {
				explicit_bzero(password, sizeof password);
				pending_cleanup(app);
				app_error(app, "Hasło jest zbyt długie",
				    "Hasło przekracza bufor GUI. Backend nie "
				    "został uruchomiony; plan pozostaje w "
				    "kolejce.");
				return -1;
			}
			if (prc != 0) {
				explicit_bzero(password, sizeof password);
				app_cancel_pending_auth(app);
				return -1;
			}
		}
	}
	app_clear_password(app);
	if (need) {
		snprintf(app->auth_password, sizeof app->auth_password,
		    "%s", password);
		app->auth_password_len = strlen(app->auth_password);
		app->auth_password_ready = 1;
	}
	explicit_bzero(password, sizeof password);

	pid = forkpty(&master, NULL, NULL, NULL);
	if (pid < 0) {
		app_clear_password(app);
		snprintf(err, sizeof err, "forkpty: %s", strerror(errno));
		pending_cleanup(app);
		app_error(app, "Nie można uruchomić autoryzacji", err);
		return -1;
	}
	if (pid == 0) {
		char *argv[5];

		/* W procesie potomnym nie zostawiamy kopii hasła. */
		app_clear_password(app);
		explicit_bzero(password, sizeof password);
		/*
		 * Proces doas/backend nie dziedziczy gniazda X11 ani innych
		 * deskryptorów GUI. Zostają tylko stdio PTY.
		 */
		closefrom(3);
		argv[0] = (char *)"/usr/bin/doas";
		argv[1] = app->pending_backend;
		argv[2] = (char *)"--apply";
		argv[3] = app->pending_plan_path;
		argv[4] = NULL;
		execv(argv[0], argv);
		_exit(127);
	}
	{
		int flags = fcntl(master, F_GETFL, 0);

		if (flags < 0 || fcntl(master, F_SETFL,
		    flags | O_NONBLOCK) < 0) {
			app_clear_password(app);
			close(master);
			(void)kill(pid, SIGTERM);
			snprintf(err, sizeof err, "fcntl(PTY): %s",
			    strerror(errno));
			pending_cleanup(app);
			app_error(app, "Nie można ustawić PTY", err);
			return -1;
		}
	}
	app->auth_pty_fd = master;
	app->auth_password_sent = 0;
	app->auth_failure = PM_AUTH_NONE;
	app->auth_detail[0] = '\0';
	explicit_bzero(app->auth_tail, sizeof app->auth_tail);
	app->auth_pid = pid;
	app->apply_running = TRUE;
	app->auth_channel = g_io_channel_unix_new(master);
	if (app->auth_channel == NULL) {
		app_clear_password(app);
		close(master);
		app->auth_pty_fd = -1;
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		pending_cleanup(app);
		app_error(app, "Nie można utworzyć kanału PTY",
		    "Zamknięto proces doas; backend nie został uruchomiony.");
		return -1;
	}
	g_io_channel_set_encoding(app->auth_channel, NULL, NULL);
	g_io_channel_set_buffered(app->auth_channel, FALSE);
	app->auth_watch_id = g_io_add_watch(app->auth_channel,
	    G_IO_IN | G_IO_HUP | G_IO_ERR, on_auth_pty_event, app);
	if (app->auth_watch_id == 0) {
		app_clear_password(app);
		app_cleanup_pty(app);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		pending_cleanup(app);
		app_error(app, "Nie można obserwować PTY",
		    "Zamknięto proces doas; backend nie został uruchomiony.");
		return -1;
	}
	app_close_queue_window(app);
	app_progress_show(app,
	    "Autoryzacja administratora przez doas.\n"
	    "Po autoryzacji backend wykona plan i zweryfikuje wynik "
	    "ponownym odczytem dysku. Nie zamykaj tego okna.");
	app_update_ops_sensitivity(app);
	app_update_plan_bar(app);
	g_child_watch_add(pid, on_auth_child_exit, app);
	app_set_status(app,
	    "Oczekiwanie na autoryzację doas i wykonanie planu…");
	return 0;
}


static gboolean
pulse_progress(gpointer data)
{
	PmApp *app = data;

	gint fmt = g_atomic_int_exchange(&app->format_progress, 0);

	if (fmt > 0)
		show_format_progress(app, (fmt - 1) / 100, (fmt - 1) % 100);
	if (app->progress_bar != NULL && !app->move_progress_active &&
	    !app->format_progress_active)
		gtk_progress_bar_pulse(GTK_PROGRESS_BAR(app->progress_bar));
	if (app->progress_label != NULL && !app->move_progress_active &&
	    app->progress_start_usec > 0) {
		gint64 now = g_get_monotonic_time();
		gint64 sec = now > app->progress_start_usec ?
		    (now - app->progress_start_usec) / 1000000 : 0;
		if (sec != app->progress_last_sec) {
			app->progress_last_sec = sec;
			app_progress_refresh_label(app);
		}
	}
	return G_SOURCE_CONTINUE;
}

static int
read_doas_result(PmApp *app, int *ok, int *partial, char *stage,
    size_t stagelen, char *message, size_t msglen)
{
	FILE *fp;
	char line[512];
	struct stat st;
	int fd, have_status = 0;

	*ok = 0;
	*partial = 0;
	stage[0] = '\0';
	message[0] = '\0';
	if (app->pending_result_path[0] == '\0')
		return -1;
	if (lstat(app->pending_result_path, &st) != 0 ||
	    !S_ISREG(st.st_mode) || S_ISLNK(st.st_mode))
		return -1;
	fd = open(app->pending_result_path, O_RDONLY | O_NOFOLLOW);
	if (fd < 0)
		return -1;
	fp = fdopen(fd, "r");
	if (fp == NULL) {
		close(fd);
		return -1;
	}
	while (fgets(line, sizeof line, fp) != NULL) {
		size_t len = strlen(line);

		while (len > 0 && (line[len - 1] == '\n' ||
		    line[len - 1] == '\r'))
			line[--len] = '\0';
		if (strncmp(line, "status=", 7) == 0) {
			*ok = strcmp(line + 7, "ok") == 0;
			have_status = 1;
		} else if (strncmp(line, "partial=", 8) == 0) {
			*partial = atoi(line + 8) != 0;
		} else if (strncmp(line, "stage=", 6) == 0) {
			snprintf(stage, stagelen, "%s", line + 6);
		} else if (strncmp(line, "message=", 8) == 0) {
			snprintf(message, msglen, "%s", line + 8);
		}
	}
	fclose(fp);
	return have_status ? 0 : -1;
}

static int
backend_started_marker(const PmApp *app)
{
	struct stat st;

	if (app->pending_started_path[0] == '\0')
		return 0;
	return lstat(app->pending_started_path, &st) == 0 &&
	    S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode);
}

/*
 * Po zakończeniu procesu odczytujemy wynik i podejmujemy decyzję.
 * Sukces jest zgłaszany wyłącznie wtedy, gdy backend zapisał status=ok
 * i proces zakończył się kodem 0. Brak wyniku po starcie backendu
 * oznacza stan nieznany: dysk jest ponownie odczytywany, a kolejka
 * czyszczona, żeby nie powtórzyć operacji na zmienionym układzie.
 */
static void
app_finish_apply(PmApp *app, gint status)
{
	char message[512];
	char stage[128];
	char full[1200];
	char diskname[PM_NAME_LEN] = "";
	int partial = 0;
	int ok = 0;
	int have_result;
	int started;
	int code;
	int need_reload = 0;
	PmResultKind kind;

	code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	have_result = read_doas_result(app, &ok, &partial, stage,
	    sizeof stage, message, sizeof message) == 0;
	started = backend_started_marker(app);
	kind = pm_result_classify(have_result, ok, partial, stage, code,
	    started);

	if (app->current >= 0 && (size_t)app->current < app->disks.count)
		snprintf(diskname, sizeof diskname, "%s",
		    app->disks.disks[app->current].name);

	if (kind == PM_RESULT_NONE) {
		if (app->auth_failure == PM_AUTH_WRONG_PASSWORD) {
			if (app->auth_test_mode == 1) {
				app->auth_test_result = 1;
				app->auth_test_started = started;
				pending_cleanup(app);
				app_set_status(app,
				    "Test autoryzacji: złe hasło rozpoznane.");
				return;
			}
			/*
			 * doas nie uruchomił backendu. Plan i katalog
			 * zostają, żeby ponowna próba nie wymagała
			 * układania kolejki od nowa.
			 */
			app_set_status(app,
			    "Nieprawidłowe hasło. Spróbuj ponownie.");
			(void)app_launch_doas(app,
			    "Nieprawidłowe hasło administratora. "
			    "Wpisz hasło ponownie.");
			return;
		}
		pending_cleanup(app);
		if (app->auth_failure != PM_AUTH_NONE) {
			snprintf(full, sizeof full, "%s%s%s",
			    pm_auth_outcome_text(app->auth_failure),
			    app->auth_detail[0] ? "\n" : "",
			    app->auth_detail);
			app_show_result_async(app, GTK_MESSAGE_ERROR,
			    "Autoryzacja nie powiodła się", full);
		} else if (code == 127) {
			app_show_result_async(app, GTK_MESSAGE_ERROR,
			    "Nie można uruchomić doas",
			    "Proces doas zakończył się kodem 127. "
			    "Backend nie został uruchomiony, więc żadna "
			    "operacja nie została wykonana. Plan pozostaje "
			    "w kolejce.");
		} else {
			snprintf(full, sizeof full,
			    "doas zakończył się kodem %d i nie uruchomił "
			    "backendu. Żadna operacja nie została wykonana. "
			    "Plan pozostaje w kolejce.", code);
			app_show_result_async(app, GTK_MESSAGE_ERROR,
			    "Autoryzacja nie ukończyła planu", full);
		}
		app_update_queue_window(app);
		app_update_ops_sensitivity(app);
		app_update_plan_bar(app);
		return;
	}

	pending_cleanup(app);

	if (kind == PM_RESULT_OK) {
		int formatted = plan_has_format(&app->plan);

		pm_plan_clear(&app->plan);
		app_close_queue_window(app);
		app_load_data(app, diskname[0] ? diskname : NULL, 0);
		app_queue_changed(app);
		app_set_status(app, formatted ? "FORMAT 100% — zweryfikowano urządzenie." :
		    "Operacje na urządzeniu zakończone i zweryfikowane.");
		app_show_result_async(app, GTK_MESSAGE_INFO,
		    "Operacje zastosowane",
		    message[0] ? message :
		    "Backend zapisał zmiany i potwierdził je ponownym "
		    "odczytem.");
	} else if (kind == PM_RESULT_VALIDATION) {
		snprintf(full, sizeof full,
		    "%s%s%s\n\nBackend odrzucił plan przed zapisem. "
		    "Kolejka pozostaje do poprawienia.",
		    stage[0] ? stage : "walidacja planu",
		    message[0] ? ": " : "",
		    message[0] ? message : "brak opisu");
		app_show_result_async(app, GTK_MESSAGE_ERROR,
		    "Plan odrzucony przez backend", full);
	} else if (kind == PM_RESULT_PARTIAL) {
		need_reload = 1;
		snprintf(full, sizeof full,
		    "WYKONANIE CZĘŚCIOWE (etap: %s): %s\n\n"
		    "Dysk został ponownie odczytany. Sprawdź aktualny "
		    "stan; kolejka została wyczyszczona, aby nie powtórzyć "
		    "operacji na zmienionym układzie.",
		    stage[0] ? stage : "zapis",
		    message[0] ? message : "backend zwrócił błąd");
		app_show_result_async(app, GTK_MESSAGE_ERROR,
		    "Operacje nie zostały w pełni wykonane", full);
	} else if (kind == PM_RESULT_WRITE_ERROR) {
		need_reload = 1;
		snprintf(full, sizeof full,
		    "Błąd zapisu (etap: %s): %s\n\n"
		    "Dysk został ponownie odczytany na wypadek częściowego "
		    "zapisu tablicy. Kolejka została wyczyszczona.",
		    stage[0] ? stage : "zapis tablicy partycji",
		    message[0] ? message : "backend zwrócił błąd");
		app_show_result_async(app, GTK_MESSAGE_ERROR,
		    "Operacje nie zostały wykonane", full);
	} else if (kind == PM_RESULT_UNKNOWN_STATE) {
		need_reload = 1;
		app_show_result_async(app, GTK_MESSAGE_ERROR,
		    "Backend nie zwrócił wyniku",
		    "Backend wystartował (znacznik startu istnieje), ale "
		    "nie zapisał wyniku. Stan dysku jest nieznany. Dysk "
		    "został ponownie odczytany, a kolejka wyczyszczona. "
		    "Sprawdź układ przed ponownym planowaniem.");
	} else {
		need_reload = 1;
		snprintf(full, sizeof full,
		    "Backend zwrócił status=ok, ale proces zakończył się "
		    "kodem %d. Nie uznano tego za sukces. Dysk został "
		    "ponownie odczytany, a kolejka wyczyszczona.", code);
		app_show_result_async(app, GTK_MESSAGE_ERROR,
		    "Niespójny wynik backendu", full);
	}

	if (need_reload) {
		char failure[sizeof app->last_error];

		strlcpy(failure, app->last_error, sizeof failure);
		pm_plan_clear(&app->plan);
		app_load_data(app, diskname[0] ? diskname : NULL, 0);
		if (app->selftest && *failure)
			strlcpy(app->last_error, failure, sizeof app->last_error);
		app_queue_changed(app);
		if (kind == PM_RESULT_UNKNOWN_STATE)
			app_set_status(app,
			    "Backend nie zwrócił wyniku — dysk odczytany "
			    "ponownie, kolejka wyczyszczona.");
		else if (kind == PM_RESULT_INCONSISTENT)
			app_set_status(app,
			    "Niespójny wynik backendu — dysk odczytany "
			    "ponownie, kolejka wyczyszczona.");
		else if (kind == PM_RESULT_PARTIAL)
			app_set_status(app,
			    "Wykonanie częściowe — dysk odczytany ponownie, "
			    "kolejka wyczyszczona.");
		else if (kind == PM_RESULT_WRITE_ERROR)
			app_set_status(app,
			    "Błąd zapisu — dysk odczytany ponownie, kolejka "
			    "wyczyszczona.");
	}
	app_update_queue_window(app);
	app_update_ops_sensitivity(app);
	app_update_plan_bar(app);
}

static void
on_auth_child_exit(GPid pid, gint status, gpointer data)
{
	PmApp *app = data;
	char buf[512];

	if (app->auth_pid != pid) {
		g_spawn_close_pid(pid);
		return;
	}
	/* Dociągnij końcówkę komunikatu doas (np. Authentication failed). */
	if (app->auth_pty_fd >= 0) {
		for (;;) {
			ssize_t n = read(app->auth_pty_fd, buf, sizeof buf);

			if (n <= 0)
				break;
			app_scan_move_progress(app, buf, (size_t)n);
			app_scan_auth_output(app, buf, (size_t)n);
			explicit_bzero(buf, sizeof buf);
		}
	}
	app_cleanup_pty(app);
	app_clear_password(app);
	app_progress_hide(app);
	g_spawn_close_pid(pid);
	app->auth_pid = 0;
	app->apply_running = FALSE;
	app_finish_apply(app, status);
}

static int
doas_preflight(const char *backend, char *out, size_t outlen)
{
	gchar *stdout_buf = NULL, *stderr_buf = NULL;
	gchar *argv[5];
	GError *gerr = NULL;
	gint wait_status = 0;
	int ok;

	argv[0] = (gchar *)"/usr/bin/doas";
	argv[1] = (gchar *)"-C";
	argv[2] = (gchar *)"/etc/doas.conf";
	argv[3] = (gchar *)backend;
	argv[4] = NULL;
	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL,
	    &stdout_buf, &stderr_buf, &wait_status, &gerr)) {
		snprintf(out, outlen, "Nie można uruchomić doas: %s",
		    gerr != NULL ? gerr->message : "nieznany błąd");
		g_clear_error(&gerr);
		g_free(stdout_buf);
		g_free(stderr_buf);
		return -1;
	}
	ok = WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0 &&
	    stdout_buf != NULL && strstr(stdout_buf, "permit") != NULL;
	if (!ok) {
		snprintf(out, outlen,
		    "Polityka doas nie zezwala na uruchomienie backendu. "
		    "Administrator musi dodać regułę do /etc/doas.conf "
		    "(aplikacja nie zmienia tej konfiguracji).");
	}
	g_free(stdout_buf);
	g_free(stderr_buf);
	return ok ? 0 : -1;
}

static int
app_apply_via_doas(PmApp *app)
{
	PmDisk *disk = app_current_disk(app);
	char err[512], preflight[512];
	char tmpl[] = "/tmp/pm-plan.XXXXXX";
	char backend[PATH_MAX], resolved[PATH_MAX], sibling[PATH_MAX];
	const char *env;
	const char *doas = "/usr/bin/doas";

	if (disk == NULL || app->plan.count == 0 || app->apply_running)
		return -1;
	if (app->mode == PM_MODE_READONLY || app->mode == PM_MODE_DEMO) {
		app_error(app, "Operacje wyłączone",
		    "Ten tryb nie wykonuje zapisu na dyskach.");
		return -1;
	}
	if (app_validate_plan(app, &app->plan, err, sizeof err) != 0) {
		app_error(app, "Plan nie przeszedł walidacji", err);
		return -1;
	}
	/* Montowanie jest już sprawdzone per partycja w app_validate_plan(). */
	{
		char authmsg[768];

		snprintf(authmsg, sizeof authmsg,
		    "Plan obejmuje %zu operacji na dysku %s.\n\n"
		    "Po zatwierdzeniu OPENParted otworzy własne okno "
		    "autoryzacji. Hasło zostanie przekazane bezpośrednio "
		    "do systemowego doas przez PTY; nie trafi do "
		    "argumentów, środowiska, plików ani logów.",
		    app->plan.count, disk->name);
		if (!app_confirm(app, TRUE, "Wymagana autoryzacja administratora",
		    authmsg))
			return -1;
	}
	env = getenv("PM_DEVICE_BACKEND");
	sibling[0] = '\0';
	if (program_dir[0] != '\0')
		(void)snprintf(sibling, sizeof sibling, "%s/pm-device-backend",
		    program_dir);
	if (env != NULL && access(env, X_OK) == 0)
		snprintf(backend, sizeof backend, "%s", env);
	else if (sibling[0] != '\0' && access(sibling, X_OK) == 0)
		snprintf(backend, sizeof backend, "%s", sibling);
	else if (access("bin/pm-device-backend", X_OK) == 0)
		snprintf(backend, sizeof backend, "bin/pm-device-backend");
	else if (access("/usr/local/libexec/openbsd-partition-manager/"
	    "pm-device-backend", X_OK) == 0)
		snprintf(backend, sizeof backend,
		    "/usr/local/libexec/openbsd-partition-manager/"
		    "pm-device-backend");
	else {
		app_error(app, "Brak backendu urządzeń",
		    "Nie znaleziono pm-device-backend obok GUI ani w "
		    "katalogu projektu. Zbuduj projekt poleceniem make.");
		return -1;
	}
	if (realpath(backend, resolved) == NULL) {
		app_error(app, "Brak backendu urządzeń",
		    "Nie można rozwiązać ścieżki backendu.");
		return -1;
	}
	snprintf(backend, sizeof backend, "%s", resolved);
	if (access(doas, X_OK) != 0) {
		app_error(app, "Brak doas", "Nie znaleziono /usr/bin/doas.");
		return -1;
	}
	if (doas_preflight(backend, preflight, sizeof preflight) != 0) {
		app_error(app, "Autoryzacja niedostępna", preflight);
		return -1;
	}
	if (mkdtemp(tmpl) == NULL) {
		snprintf(err, sizeof err, "mkdtemp: %s", strerror(errno));
		app_error(app, "Nie można przygotować planu", err);
		return -1;
	}
	snprintf(app->pending_plan_dir, sizeof app->pending_plan_dir, "%s",
	    tmpl);
	snprintf(app->pending_plan_path, sizeof app->pending_plan_path,
	    "%s/plan", tmpl);
	snprintf(app->pending_result_path, sizeof app->pending_result_path,
	    "%s/result", tmpl);
	snprintf(app->pending_started_path, sizeof app->pending_started_path,
	    "%s/started", tmpl);
	snprintf(app->pending_backend, sizeof app->pending_backend, "%s",
	    backend);
	if (pm_plan_save(app->pending_plan_path, disk->name, disk, &app->plan,
	    err, sizeof err) != 0) {
		app_error(app, "Nie można zapisać planu", err);
		pending_cleanup(app);
		return -1;
	}
	if (app_launch_doas(app, NULL) != 0) {
		pending_cleanup(app);
		return -1;
	}
	return 0;
}

static int
app_apply_plan_sync(PmApp *app, int confirm, int show_info)
{
	PmDisk *disk = app_current_disk(app);
	PmDisk out;
	char err[512];
	char name[PM_NAME_LEN];

	if (disk == NULL || app->plan.count == 0)
		return -1;
	if (app_validate_plan(app, &app->plan, err, sizeof err) != 0) {
		if (show_info)
			app_error(app, "Plan nie przeszedł walidacji", err);
		else
			snprintf(app->last_error, sizeof app->last_error,
			    "%s", err);
		return -1;
	}
	if (confirm && !app_confirm(app, TRUE, "Zastosować operacje?",
	    "Zostanie utworzona kopia robocza obrazu, zapisana nowa tablica "
	    "i systemy plików, a następnie obraz zostanie podmieniony "
	    "atomowo. Oryginał nie jest zmieniany do momentu weryfikacji."))
		return -1;
	snprintf(name, sizeof name, "%s", disk->name);
	if (app->queue_apply != NULL)
		gtk_widget_set_sensitive(app->queue_apply, FALSE);
	if (pm_plan_execute_image(app->image_path, disk, &app->plan, &out,
	    err, sizeof err) != 0) {
		if (show_info)
			app_error(app, "Operacje nie zostały zastosowane", err);
		else
			snprintf(app->last_error, sizeof app->last_error,
			    "%s", err);
		app_update_queue_window(app);
		return -1;
	}
	pm_disk_free(disk);
	*disk = out;
	pm_plan_clear(&app->plan);
	app_close_queue_window(app);
	app_fill_disk_store(app, name);
	app_queue_changed(app);
	app_set_status(app,
	    "Zastosowano operacje i zweryfikowano ponownym odczytem obrazu.");
	app_update_banner(app);
	if (show_info && !app->selftest)
		app_show_result_async(app, GTK_MESSAGE_INFO,
		    "Operacje zastosowane",
		    "Tablica partycji i systemy plików zostały zapisane "
		    "i ponownie odczytane. Kolejka jest pusta.");
	return 0;
}

struct ImageApplyJob {
	PmApp *app;
	char image_path[PM_TEXT_LEN * 2];
	PmDisk base;
	PmPlan plan;
	PmDisk out;
	char err[512];
	int rc;
	int show_info;
	guint idle_id;
};

static gboolean
image_apply_done(gpointer data)
{
	struct ImageApplyJob *job = data;
	PmApp *app = job->app;
	char name[PM_NAME_LEN] = "";
	PmDisk *disk;

	app_progress_hide(app);
	if (app->apply_thread != NULL) {
		g_thread_unref(app->apply_thread);
		app->apply_thread = NULL;
	}
	app->apply_running = FALSE;
	app->apply_job = NULL;
	disk = app_current_disk(app);
	if (disk != NULL)
		snprintf(name, sizeof name, "%s", disk->name);

	if (job->rc == 0) {
		int formatted = plan_has_format(&app->plan);

		if (disk != NULL) {
			pm_disk_free(disk);
			*disk = job->out;
			memset(&job->out, 0, sizeof job->out);
		}
		pm_plan_clear(&app->plan);
		app_close_queue_window(app);
		if (name[0] != '\0')
			app_fill_disk_store(app, name);
		app_queue_changed(app);
		app_update_banner(app);
		app_update_ops_sensitivity(app);
		app_set_status(app, formatted ? "FORMAT 100% — zweryfikowano obraz." :
		    "Zastosowano operacje i zweryfikowano ponownym odczytem "
		    "obrazu.");
		if (job->show_info && !app->selftest)
			app_show_result_async(app, GTK_MESSAGE_INFO,
			    "Operacje zastosowane",
			    "Tablica partycji i systemy plików zostały "
			    "zapisane i ponownie odczytane. Kolejka jest "
			    "pusta.");
	} else {
		app_update_queue_window(app);
		app_update_ops_sensitivity(app);
		app_set_status(app, "Plan nie został zastosowany: %s",
		    job->err[0] ? job->err : "nieznany błąd");
		if (job->show_info)
			app_show_result_async(app, GTK_MESSAGE_ERROR,
			    "Operacje nie zostały zastosowane",
			    job->err[0] ? job->err : "Nieznany błąd backendu");
	}
	pm_disk_free(&job->base);
	pm_disk_free(&job->out);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer
image_apply_dispatch(gpointer data)
{
	struct ImageApplyJob *job = data;

	pm_format_set_progress(image_format_progress, job->app);
	job->rc = pm_plan_execute_image(job->image_path, &job->base,
	    &job->plan, &job->out, job->err, sizeof job->err);
	pm_format_set_progress(NULL, NULL);
	job->idle_id = g_idle_add(image_apply_done, job);
	return NULL;
}

static int
app_apply_plan(PmApp *app, int confirm, int show_info)
{
	PmDisk *disk;
	struct ImageApplyJob *job;
	char err[512];

	if (app->mode != PM_MODE_IMAGE)
		return app_apply_via_doas(app);
	if (app->apply_running)
		return -1;
	/* Ścieżka synchroniczna jest wyłącznie dla automatycznego testu GUI. */
	if (app->selftest && getenv("PM_SELFTEST_ASYNC") == NULL)
		return app_apply_plan_sync(app, confirm, show_info);
	disk = app_current_disk(app);
	if (disk == NULL || app->plan.count == 0)
		return -1;
	if (app_validate_plan(app, &app->plan, err, sizeof err) != 0) {
		if (show_info)
			app_error(app, "Plan nie przeszedł walidacji", err);
		else
			snprintf(app->last_error, sizeof app->last_error,
			    "%s", err);
		return -1;
	}
	if (confirm && !app_confirm(app, TRUE, "Zastosować operacje?",
	    "Zostanie utworzona kopia robocza obrazu, zapisana nowa tablica "
	    "i systemy plików, a następnie obraz zostanie podmieniony "
	    "atomowo. Oryginał nie jest zmieniany do momentu weryfikacji."))
		return -1;
	job = g_new0(struct ImageApplyJob, 1);
	job->app = app;
	job->show_info = show_info;
	snprintf(job->image_path, sizeof job->image_path, "%s",
	    app->image_path);
	job->plan = app->plan;
	if (pm_disk_clone(&job->base, disk) != 0) {
		g_free(job);
		app_error(app, "Brak pamięci", "Nie można skopiować modelu.");
		return -1;
	}

	app->apply_running = TRUE;
	app->apply_job = job;
	app_close_queue_window(app);
	app_progress_show(app,
	    "Trwa wykonywanie planu na obrazie (kopia robocza, zapis, "
	    "formatowanie, weryfikacja). Interfejs pozostaje "
	    "responsywny.");
	gtk_window_set_title(GTK_WINDOW(app->progress_dialog),
	    "Wykonywanie planu");
	if (app->progress_title_label != NULL)
		gtk_label_set_text(GTK_LABEL(app->progress_title_label),
		    "Wykonywanie planu");
	app_update_ops_sensitivity(app);
	app_update_plan_bar(app);
	app_set_status(app, "Wykonywanie planu na obrazie w tle…");
	app->apply_thread = g_thread_new("pm-image-apply",
	    image_apply_dispatch, job);
	return 0;
}

static void
on_apply_clicked(GtkWidget *w, gpointer data)
{
	(void)w;
	(void)app_apply_plan(data, 1, 1);
}

static void
on_queue_destroyed(GtkWidget *w, gpointer data)
{
	PmApp *app = data;

	(void)w;
	app->queue_window = NULL;
	app->queue_text = NULL;
	app->queue_status = NULL;
	app->queue_apply = NULL;
}

static void
queue_append_parts(GString *text, const PmDisk *disk)
{
	size_t i, j;

	if (disk == NULL) {
		ui_string_append(text, "  (brak modelu)\n");
		return;
	}
	g_string_append_printf(text, "  %s · %s · %s · %s\n",
	    disk->name, pm_tr(pm_scheme_name(disk->scheme)),
	    pm_tr(disk->size_known ? "rozmiar znany" : "rozmiar nieznany"),
	    pm_tr(disk->write_allowed ? "odczyt kompletny" : "odczyt NIEKOMPLETNY"));
	if (disk->part_count == 0) {
		ui_string_append(text, "  (brak partycji)\n");
		return;
	}
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		char sz[32];

		pm_human_iec(p->size, sz, sizeof sz);
		g_string_append_printf(text,
		    "  %-10s %-14s %-8s %-10s %s%s%s\n",
		    p->id, p->type[0] ? pm_tr(p->type) : "—",
		    pm_tr(pm_partition_fs_display(p)), sz,
		    p->mount[0] ? "mount=" : "",
		    p->mount[0] ? p->mount : "",
		    p->from_mount ? pm_tr(" (z mountu)") : "");
		for (j = 0; j < p->child_count; j++) {
			const PmPartition *c = &p->children[j];

			pm_human_iec(c->size, sz, sizeof sz);
			g_string_append_printf(text,
			    "    %-10s %-14s %-8s %-10s %s%s\n",
			    c->id, c->type[0] ? pm_tr(c->type) : "—",
			    pm_tr(pm_partition_fs_display(c)), sz,
			    c->mount[0] ? "mount=" : "",
			    c->mount[0] ? c->mount : "");
		}
	}
}

static void
app_update_queue_window(PmApp *app)
{
	GString *text;
	char err[512];
	int valid;
	size_t i;
	PmDisk *base = app_current_disk(app);

	if (app->queue_text == NULL)
		return;
	text = g_string_new(NULL);
	g_string_append_printf(text, "PLAN ZMIAN — kolejka operacji (%zu)\n\n",
	    app->plan.count);
	ui_string_append(text, "STAN PRZED (odczyt z dysku):\n");
	queue_append_parts(text, base);
	ui_string_append(text, "\nOPERACJE DO WYKONANIA:\n");
	if (app->plan.count == 0)
		ui_string_append(text, "  (kolejka jest pusta)\n");
	for (i = 0; i < app->plan.count; i++) {
		char desc[512];

		pm_op_describe_for_disk_translated(base, &app->plan.ops[i], desc, sizeof desc, pm_tr);
		g_string_append_printf(text, "  %zu. %s\n", i + 1, desc);
	}
	{
		char *dry = resize_dry_run(app);
		ui_string_append(text, dry);
		g_free(dry);
	}
	valid = app->plan.count > 0 &&
	    app_validate_plan(app, &app->plan, err, sizeof err) == 0;
	if (app->plan.count > 0 && !valid)
		pm_tr_buffer(err, sizeof err);
	g_string_append_printf(text, "\nWalidacja: %s\n",
	    valid ? pm_tr("OK — geometria poprawna; kontrole danych przed zapisem") :
	    (app->plan.count == 0 ? pm_tr("brak operacji") : err));
	if (valid && base != NULL) {
		ui_string_append(text, "\nSTAN PO (symulacja):\n");
		if (app->view_valid)
			queue_append_parts(text, &app->view);
		else
			ui_string_append(text,
			    "  nie można zbudować podglądu planu\n");
		ui_string_append(text, "\nBackend: ");
		if (app->mode == PM_MODE_IMAGE)
			ui_string_append(text,
			    "obraz pliku — kopia robocza, zapis tablicy, "
			    "formatowanie, weryfikacja i atomowa podmiana.\n");
		else
			ui_string_append(text,
			    "doas + pm-device-backend — autoryzacja w oknie OPENParted "
			    "pełna walidacja, zapis tablicy, newfs/newfs_msdos/"
			    "growfs, ponowny odczyt. Wynik częściowy jest "
			    "raportowany jawnie.\n");
	}
	gtk_text_buffer_set_text(gtk_text_view_get_buffer(
	    GTK_TEXT_VIEW(app->queue_text)), text->str, -1);
	g_string_free(text, TRUE);
	if (app->queue_status != NULL) {
		if (valid && app->mode != PM_MODE_IMAGE)
			gtk_label_set_text(GTK_LABEL(app->queue_status),
			    "Plan gotowy. „Zastosuj zmiany” otworzy okno "
			    "autoryzacji administratora i uruchomi doas.");
		else if (valid)
			gtk_label_set_text(GTK_LABEL(app->queue_status),
			    "Plan gotowy. Zastosowanie zapisze obraz atomowo.");
		else if (app->plan.count == 0)
			gtk_label_set_text(GTK_LABEL(app->queue_status),
			    "Kolejka operacji jest pusta");
		else
			gtk_label_set_text(GTK_LABEL(app->queue_status),
			    "Popraw lub usuń błędne operacje.");
	}
	if (app->queue_apply != NULL)
		gtk_widget_set_sensitive(app->queue_apply,
		    valid && !app->apply_running);
	app_update_plan_bar(app);
}

static void
app_update_ops_sensitivity(PmApp *app)
{
	PmDisk *disk = app_display_disk(app);
	PmPartition *part = NULL;
	char where[PM_TEXT_LEN];
	int visible, image, any_mount, whole, unresolved;
	int target_mount = 0, target_child_mount = 0;
	int can_create = 0, can_delete = 0, can_resize = 0;
	int can_move = 0, can_reorg = 0;
	int can_format = 0, can_grow = 0, init_ok = 0;
	int write_ok = 0, table_ok = 0;
	int alias_ok = 0;

	visible = app->mode == PM_MODE_IMAGE || app->mode == PM_MODE_DEVICE ||
	    app->mode == PM_MODE_MANAGER;
	if (app->ops_btn != NULL)
		gtk_widget_set_visible(app->ops_btn, TRUE);
	if (!visible || disk == NULL || app->apply_running ||
	    app->detect_running) {
		if (app->menu_create != NULL) {
			gtk_widget_set_sensitive(app->menu_create, FALSE);
			gtk_widget_set_sensitive(app->menu_delete, FALSE);
			gtk_widget_set_sensitive(app->menu_resize, FALSE);
			gtk_widget_set_sensitive(app->menu_move, FALSE);
			gtk_widget_set_sensitive(app->menu_reorg, FALSE);
			gtk_widget_set_sensitive(app->menu_format, FALSE);
			gtk_widget_set_sensitive(app->menu_growfs, FALSE);
			gtk_widget_set_sensitive(app->menu_queue, FALSE);
			gtk_widget_set_visible(app->menu_init_gpt, FALSE);
			gtk_widget_set_visible(app->menu_init_mbr, FALSE);
		}
		return;
	}
	image = app->mode == PM_MODE_IMAGE;
	any_mount = pm_disk_has_mounts(disk);
	whole = pm_disk_whole_mounted(disk);
	unresolved = pm_disk_mounts_unresolved(disk);
	(void)app_selected_part(app, &part, NULL);
	if (part != NULL) {
		target_mount = pm_partition_mounted(disk, part, where,
		    sizeof where);
		target_child_mount = pm_partition_has_mounted_child(disk, part,
		    NULL, 0);
	}
	alias_ok = pm_disk_foreign_alias_capacity(disk);
	write_ok = disk->write_allowed;
	table_ok = (disk->scheme == PM_SCHEME_GPT ||
	    disk->scheme == PM_SCHEME_MBR) && disk->size_known;

	/*
	 * Mount blokuje operację tylko wtedy, gdy dotyczy zamontowanej
	 * partycji (lub kontenera z zamontowanym dzieckiem). Operacje na
	 * innych, niezamontowanych partycjach tego dysku pozostają możliwe.
	 */
	can_delete = write_ok && table_ok && !whole && !unresolved &&
	    part != NULL && !target_mount && !target_child_mount &&
	    part->child_count == 0;
	{
		uint64_t rmin = 0, rmax = 0;
		int rsh = 0, rgr = 0;
		int obsd_can_grow = part != NULL && pm_is_openbsd_container(part) &&
		    pm_partition_resize_limits(disk, part, &rmin, &rmax, &rsh, &rgr,
		    NULL, 0) == 0 && rgr;
		can_resize = write_ok && table_ok && !whole && !unresolved &&
		    part != NULL && !target_mount && !target_child_mount &&
		    (obsd_can_grow ||
		    (!part->has_label && strcasecmp(part->type, "OpenBSD") != 0 &&
		    (part->child_count == 0 || pm_is_mbr_extended(part))));
	}
	{
		PmMoveOption mo[1];
		PmReorgOption ro[1];
		can_move = can_delete && !part->has_label &&
		    !pm_is_mbr_extended(part) && !pm_is_openbsd_container(part) &&
		    pm_move_options(disk, part, mo, 1) > 0;
		can_reorg = write_ok && table_ok && !whole && !unresolved &&
		    disk->scheme == PM_SCHEME_MBR &&
		    pm_mbr_primary_count(disk) >= 4 &&
		    pm_reorg_options(disk, ro, 1) > 0;
	}
	if (image) {
		can_create = write_ok && table_ok && !whole && !unresolved;
		can_format = can_delete && !part->has_label &&
		    !pm_is_mbr_extended(part) &&
		    strcasecmp(part->type, "OpenBSD") != 0;
		can_grow = 0;
	} else {
		can_create = write_ok && table_ok && !whole && !unresolved;
		can_format = can_delete && !part->has_label &&
		    !pm_is_mbr_extended(part) &&
		    strcasecmp(part->type, "OpenBSD") != 0 &&
		    (pm_partition_device_letter(part) != '\0' ||
		    !pm_disk_has_openbsd_label(disk) || alias_ok);
		can_grow = can_delete && !part->has_label &&
		    strcasecmp(part->type, "OpenBSD") != 0 &&
		    pm_partition_device_letter(part) != '\0' &&
		    part->kind == PM_KIND_LABEL &&
		    strcasecmp(part->fs, "ffs") == 0;
	}
	/* Nowa tablica usuwa wszystkie wpisy — wymaga braku mountów. */
	init_ok = write_ok && !whole && !unresolved && !any_mount;

	gtk_widget_set_visible(app->menu_init_gpt, init_ok);
	gtk_widget_set_visible(app->menu_init_mbr, init_ok);
	gtk_widget_set_sensitive(app->menu_create, can_create);
	gtk_widget_set_sensitive(app->menu_delete, can_delete);
	gtk_widget_set_sensitive(app->menu_resize, can_resize);
	gtk_widget_set_sensitive(app->menu_move, can_move);
	gtk_widget_set_sensitive(app->menu_reorg, can_reorg);
	gtk_widget_set_sensitive(app->menu_format, can_format);
	gtk_widget_set_sensitive(app->menu_growfs, can_grow);
	gtk_widget_set_sensitive(app->menu_queue, app->plan.count > 0);

	if (image) {
		gtk_widget_set_tooltip_text(app->menu_create,
		    "Operacje na obrazie: zapis atomowy do pliku");
		gtk_widget_set_tooltip_text(app->menu_init_gpt,
		    "Utwórz nową tablicę GPT w obrazie (przez kolejkę)");
		gtk_widget_set_tooltip_text(app->menu_init_mbr,
		    "Utwórz nową tablicę MBR w obrazie (przez kolejkę)");
	} else if (!write_ok) {
		gtk_widget_set_tooltip_text(app->menu_create,
		    "Brak kompletnego odczytu — zapis zablokowany. Odśwież "
		    "dysk lub sprawdź pm-priv-helper (setgid operator).");
		gtk_widget_set_tooltip_text(app->menu_delete,
		    "Brak kompletnego odczytu — zapis zablokowany");
		gtk_widget_set_tooltip_text(app->menu_resize,
		    "Brak kompletnego odczytu — zapis zablokowany");
		gtk_widget_set_tooltip_text(app->menu_format,
		    "Brak kompletnego odczytu — zapis zablokowany");
	} else if (whole || unresolved) {
		gtk_widget_set_tooltip_text(app->menu_create,
		    "Zamontowane partycje blokują zapis tablicy — odśwież "
		    "dysk po odmontowaniu lub sprawdź mapę mountów.");
		gtk_widget_set_tooltip_text(app->menu_delete,
		    "Zamontowane partycje blokują zapis tablicy.");
		gtk_widget_set_tooltip_text(app->menu_resize,
		    "Zamontowane partycje blokują zapis tablicy.");
		gtk_widget_set_tooltip_text(app->menu_format,
		    "Zamontowane partycje blokują zapis tablicy.");
	} else if (!table_ok) {
		gtk_widget_set_tooltip_text(app->menu_create,
		    "Najpierw utwórz tablicę GPT albo MBR (menu Operacje)");
		gtk_widget_set_tooltip_text(app->menu_init_gpt,
		    "Utwórz tablicę GPT przez kolejkę i doas");
		gtk_widget_set_tooltip_text(app->menu_init_mbr,
		    "Utwórz tablicę MBR przez kolejkę i doas");
	} else {
		gtk_widget_set_tooltip_text(app->menu_create,
		    any_mount ?
		    "Nowa partycja w wolnym obszarze; zamontowane "
		    "partycje pozostaną nietknięte." :
		    "Dodaj partycję do kolejki; zapis przez doas");
		gtk_widget_set_tooltip_text(app->menu_delete,
		    target_mount ?
		    "Ta partycja jest zamontowana — odmontuj ją najpierw." :
		    any_mount ?
		    "Usunięcie niezamontowanej partycji; zamontowane "
		    "partycje pozostaną nietknięte." :
		    "Dodaj usunięcie do kolejki; zapis przez doas");
		gtk_widget_set_tooltip_text(app->menu_resize,
		    target_mount ?
		    "Ta partycja jest zamontowana — odmontuj ją najpierw." :
		    "Zmień granice partycji; szczegóły i limity w oknie");
		gtk_widget_set_tooltip_text(app->menu_format,
		    target_mount ?
		    "Ta partycja jest zamontowana — odmontuj ją najpierw." :
		    "Formatowanie wykona newfs/newfs_msdos na właściwym "
		    "urządzeniu partycji");
		gtk_widget_set_tooltip_text(app->menu_growfs,
		    "growfs na partycji disklabel z ffs");
		if (part != NULL && part->kind != PM_KIND_LABEL &&
		    pm_partition_device_letter(part) == '\0' &&
		    pm_disk_has_openbsd_label(disk) && !alias_ok) {
			gtk_widget_set_tooltip_text(app->menu_format,
			    "Partycja leży poza kontenerem OpenBSD, a w "
			    "disklabelu nie ma wolnej litery i-p na wpis "
			    "aliasu. Usuń zbędne wpisy lub utwórz partycję "
			    "wewnątrz kontenera.");
		}
	}
}

/* ------------------------------------------------------------------ */
/* API                                                                */
/* ------------------------------------------------------------------ */

static void
app_connect_ui(PmApp *app)
{
	g_signal_connect(app->refresh_btn, "clicked",
	    G_CALLBACK(on_refresh_clicked), app);
	g_signal_connect(gtk_tree_view_get_selection(
	    GTK_TREE_VIEW(app->disk_view)), "changed",
	    G_CALLBACK(on_disk_selection_changed), app);
	g_signal_connect(gtk_tree_view_get_selection(
	    GTK_TREE_VIEW(app->part_view)), "changed",
	    G_CALLBACK(on_part_selection_changed), app);
	g_signal_connect(app->part_view, "button-press-event",
	    G_CALLBACK(on_part_button_press), app);
	pm_map_set_select_cb(app->map, on_map_select, app);
	app_update_ops_sensitivity(app);
}

PmApp *
pm_app_new(PmMode mode, const char *image_path)
{
	PmApp *app = g_new0(PmApp, 1);

	app->mode = mode;
	if (image_path != NULL) {
		if (mode == PM_MODE_DEVICE)
			snprintf(app->device_name, sizeof app->device_name,
			    "%s", image_path);
		else
			snprintf(app->image_path, sizeof app->image_path, "%s",
			    image_path);
	}
	pm_plan_init(&app->plan);
	app->current = -1;
	app->auth_pty_fd = -1;
	pm_disklist_init(&app->disks);

	/* wygląd: PM_THEME, potem zapisana preferencja, domyślnie ciemny */
	pm_theme_select(theme_initial());

	build_window(app);
	app_update_theme_button(app);
	app_connect_ui(app);
	return app;
}

GtkWidget *
pm_app_window(PmApp *app)
{
	return app != NULL ? app->window : NULL;
}

void
pm_app_schedule_selftest(PmApp *app)
{
	if (app == NULL)
		return;
	app->selftest = TRUE;
	g_timeout_add(700, selftest_run, app);
}

int
pm_app_selftest_status(const PmApp *app)
{
	if (app == NULL || !app->selftest_ran)
		return -1;
	return app->selftest_ok ? 1 : 0;
}

void
pm_app_free(PmApp *app)
{
	if (app == NULL)
		return;
	if (app->language_idle_id != 0)
		g_source_remove(app->language_idle_id);
	app_cancel_result_dialog(app);
	app_progress_hide(app);
	if (app->detect_thread != NULL) {
		g_thread_join(app->detect_thread);
		app->detect_thread = NULL;
	}
	if (app->detect_job != NULL) {
		struct DetectJob *job = app->detect_job;

		if (job->idle_id != 0)
			g_source_remove(job->idle_id);
		pm_disklist_clear(&job->disks);
		g_free(job);
		app->detect_job = NULL;
	}
	if (app->apply_thread != NULL) {
		g_thread_join(app->apply_thread);
		app->apply_thread = NULL;
	}
	if (app->apply_job != NULL) {
		struct ImageApplyJob *job = app->apply_job;

		if (job->idle_id != 0)
			g_source_remove(job->idle_id);
		pm_disk_free(&job->base);
		pm_disk_free(&job->out);
		g_free(job);
		app->apply_job = NULL;
	}
	if (app->auth_pid == 0)
		pending_cleanup(app);
	pm_plan_clear(&app->plan);
	if (app->view_valid) {
		pm_disk_free(&app->view);
		app->view_valid = 0;
	}
	pm_disklist_clear(&app->disks);
	g_free(app);
}
