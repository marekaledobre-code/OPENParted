/*
 * pm_theme.c - jasny i ciemny motyw OPENParted (GTK3 + Cairo).
 *
 * Moduł jest wyłącznie prezentacyjny i nie wykonuje żadnych operacji
 * plikowych. Nie odczytuje dysków, nie wywołuje backendów i nie ma wpływu
 * na planowanie ani wykonywanie operacji.
 *
 * Dwa arkusze CSS są wkompilowane w program, dlatego zmiana motywu nie
 * zależy od katalogu roboczego ani od instalacji dodatkowych plików.
 * Motyw ciemny jest zachowany w postaci poprzednio używanej (bez zmian),
 * motyw jasny jest jego jasnym odpowiednikiem o tym samym układzie.
 *
 * Elementy rysowane przez Cairo (mapa partycji) pobierają kolory z palety
 * zwracanej przez pm_theme_palette(). Kolory typów partycji pozostają
 * w pm_category_color() i nie zależą od motywu - przełączenie motywu nie
 * zmienia znaczenia kolorów ani oznaczeń ostrzegawczych.
 *
 * Odczyt i zapis preferencji użytkownika należą do src/gui_app.c.
 */
#include "pm_theme.h"

/* ------------------------------------------------------------------ */
/* palety                                                             */
/* ------------------------------------------------------------------ */

/*
 * Motyw ciemny - wartości przeniesione bez zmian z poprzedniego rysowania
 * mapy, dzięki czemu wygląd ciemny pozostaje identyczny.
 */
static const PmThemePalette palette_dark = {
	.canvas = { 0.078, 0.094, 0.114 },
	.track = { 0.129, 0.149, 0.180 },
	.hatch_fill = { 0.129, 0.149, 0.180 },
	.hatch_line = { 0.235, 0.263, 0.310 },
	.hatch_alpha = 0.85,
	.group_bg = { 0.110, 0.129, 0.157 },
	.group_border = { 0.243, 0.286, 0.345 },
	.group_alpha = 0.90,
	.ruler_line = { 0.300, 0.350, 0.410 },
	.ruler_tick = { 0.340, 0.390, 0.460 },
	.ruler_text = { 0.520, 0.580, 0.660 },
	.ruler_alpha = 0.90,
	.ruler_text_alpha = 0.95,
	.ink = { 1.000, 1.000, 1.000 },
	.ink_alpha = 0.96,
	.ink_use_shadow = 1,
	.muted = { 0.550, 0.600, 0.670 },
	.muted_alpha = 0.90,
	.seg_border = { 0.000, 0.000, 0.000 },
	.seg_border_alpha = 0.30,
	.select_ring = { 1.000, 1.000, 1.000 },
	.select_alpha = 0.95,
	.warn = { 0.800, 0.660, 0.300 },
	.warn_alpha = 0.90,
	.label_text = { 1.000, 1.000, 1.000 },
	.label_shadow = { 0.000, 0.000, 0.000 },
	.label_shadow_alpha = 0.35,
	.label_use_shadow = 1,
	.label_adapt = 0,
	.label_alt = { 1.000, 1.000, 1.000 },
	.label_alt_alpha = 0.96,
};

/*
 * Motyw jasny - jasne tło, ciemny tekst, ciemniejsze obramowania i wyraźny
 * niebieski akcent zaznaczenia. Kolor ostrzegawczy pozostaje bursztynowy
 * (to samo znaczenie), jedynie ciemniejszy, aby był czytelny na jasnym tle.
 */
static const PmThemePalette palette_light = {
	.canvas = { 0.933, 0.945, 0.965 },
	.track = { 0.875, 0.902, 0.933 },
	.hatch_fill = { 0.902, 0.922, 0.945 },
	.hatch_line = { 0.702, 0.749, 0.804 },
	.hatch_alpha = 0.90,
	.group_bg = { 0.886, 0.910, 0.941 },
	.group_border = { 0.624, 0.690, 0.761 },
	.group_alpha = 1.00,
	.ruler_line = { 0.561, 0.616, 0.678 },
	.ruler_tick = { 0.490, 0.545, 0.608 },
	.ruler_text = { 0.216, 0.259, 0.310 },
	.ruler_alpha = 1.00,
	.ruler_text_alpha = 1.00,
	.ink = { 0.169, 0.208, 0.251 },
	.ink_alpha = 1.00,
	.ink_use_shadow = 0,
	.muted = { 0.360, 0.420, 0.490 },
	.muted_alpha = 1.00,
	.seg_border = { 0.290, 0.340, 0.400 },
	.seg_border_alpha = 0.55,
	.select_ring = { 0.043, 0.341, 0.816 },
	.select_alpha = 1.00,
	.warn = { 0.635, 0.388, 0.039 },
	.warn_alpha = 1.00,
	.label_text = { 1.000, 1.000, 1.000 },
	.label_shadow = { 0.000, 0.000, 0.000 },
	.label_shadow_alpha = 0.45,
	.label_use_shadow = 1,
	.label_adapt = 1,
	.label_alt = { 0.063, 0.086, 0.110 },
	.label_alt_alpha = 1.00,
};

/* ------------------------------------------------------------------ */
/* arkusze CSS                                                        */
/* ------------------------------------------------------------------ */

/* Ciemny: dotychczasowy arkusz programu, przeniesiony bez zmian. */
static const char css_dark[] =
	"window { background-color: #14181d; color: #dde4ec; }\n"
	"headerbar { background-color: #20262e; background-image: none;"
	" border-bottom: 1px solid #2c333d; min-height: 46px; padding: 0 12px;"
	" box-shadow: none; }\n"
	"headerbar .title { color: #f3f6fa; font-weight: 700; font-size: 15px; }\n"
	"headerbar .subtitle { color: #93a2b4; font-size: 11px; }\n"
	"button { background-image: none; background-color: #2a323c;"
	" border: 1px solid #3a4452; border-radius: 7px; color: #e6edf5;"
	" padding: 6px 14px; min-height: 0; box-shadow: none; }\n"
	"button:hover { background-color: #35404c; border-color: #4a5868; }\n"
	"button:active { background-color: #242b34; }\n"
	"button.primary { background-color: #2f74ad; border-color: #3f8bca;"
	" color: #ffffff; font-weight: 600; }\n"
	"button.primary:hover { background-color: #3a85c4; }\n"
	".card { background-color: #1a1f26; border: 1px solid #2b323c;"
	" border-radius: 10px; padding: 8px 10px; }\n"
	".card-title { color: #94a4b6; font-size: 11px; font-weight: 600; }\n"
	".banner { border-radius: 9px; padding: 8px 11px; }\n"
	".planbar { background-color: #1d2a20; border: 1px solid #35553c;"
	" border-radius: 9px; padding: 6px 10px; }\n"
	".planbar label { color: #dcecdf; }\n"
	".banner.info { background-color: #1b2a39; border: 1px solid #2d4c6a;"
	" color: #c3dbef; }\n"
	".banner.warn { background-color: #3a2d16; border: 1px solid #6d511f;"
	" color: #f2dcae; }\n"
	".banner.error { background-color: #3a1d20; border: 1px solid #6f3238;"
	" color: #f4c6ca; }\n"
	".note { color: #c9a86a; font-size: 11px; }\n"
	".caption { color: #8b99aa; font-size: 11px; }\n"
	".statusbar { background-color: #1a1f26; border-top: 1px solid #2b323c;"
	" color: #93a2b4; font-size: 11px; }\n"
	"treeview.view { background-color: transparent; color: #dde4ec; }\n"
	"treeview.view:selected { background-color: #2f74ad; color: #ffffff; }\n"
	"treeview.view:hover { background-color: #232a33; }\n"
	"treeview header button { background-image: none; background-color: #20262e;"
	" border: none; border-bottom: 1px solid #2c333d; border-radius: 0;"
	" color: #9fb0c2; font-weight: 600; padding: 6px 8px; }\n"
	"treeview header button:hover { background-color: #262e38; }\n"
	"scrolledwindow { border: none; }\n"
	".detail-key { color: #8b99aa; font-size: 11px; font-weight: 600; }\n"
	".detail-value { color: #eef3f8; }\n"
	"button.theme-toggle { padding: 6px 12px; }\n"
	"button.theme-toggle:checked { background-color: #2f74ad; border-color: #3f8bca; color: #ffffff; }\n";

/*
 * Jasny: ten sam układ i te same klasy, jasna paleta, ciemny tekst.
 * Dodatkowo style okien dialogowych, pól tekstowych i menu, aby okna
 * dialogowe (hasło doas, potwierdzenia, kolejka operacji) wyglądały spójnie.
 */
static const char css_light[] =
	"window { background-color: #f4f6f9; color: #1b2430; }\n"
	"headerbar { background-color: #e8ecf2; background-image: none;"
	" border-bottom: 1px solid #c9d2dd; min-height: 46px; padding: 0 12px;"
	" box-shadow: none; color: #121a24; }\n"
	"headerbar .title { color: #121a24; font-weight: 700; font-size: 15px; }\n"
	"headerbar .subtitle { color: #4e5c6b; font-size: 11px; }\n"
	"headerbar button { color: #1c2530; }\n"
	"button { background-image: none; background-color: #ffffff;"
	" border: 1px solid #b0bcca; border-radius: 7px; color: #1c2530;"
	" padding: 6px 14px; min-height: 0; box-shadow: none; }\n"
	"button:hover { background-color: #eef2f7; border-color: #8b9bad; }\n"
	"button:active { background-color: #dfe6ee; }\n"
	"button:disabled { background-color: #eef1f5; color: #7d8896;"
	" border-color: #cfd7e1; }\n"
	"button.primary { background-color: #1f6feb; border-color: #1a5fc8;"
	" color: #ffffff; font-weight: 600; }\n"
	"button.primary:hover { background-color: #2f7bf0; }\n"
	"button.primary:disabled { background-color: #9dbdf2; border-color: #9dbdf2;"
	" color: #f4f7fc; }\n"
	"button.theme-toggle { background-color: #ffffff; border-color: #b0bcca;"
	" color: #1c2530; padding: 6px 12px; }\n"
	"button.theme-toggle:hover { background-color: #eef2f7; }\n"
	"button.theme-toggle:checked { background-color: #dbe7fb;"
	" border-color: #1f6feb; color: #123f8c; }\n"
	".card { background-color: #ffffff; border: 1px solid #d3dbe4;"
	" border-radius: 10px; padding: 8px 10px; }\n"
	".card-title { color: #55616f; font-size: 11px; font-weight: 600; }\n"
	".banner { border-radius: 9px; padding: 8px 11px; }\n"
	".planbar { background-color: #eef7f0; border: 1px solid #bfe0c8;"
	" border-radius: 9px; padding: 6px 10px; }\n"
	".planbar label { color: #1d3a26; }\n"
	".banner.info { background-color: #e8f1fb; border: 1px solid #b6d0ea;"
	" color: #143a5c; }\n"
	".banner.warn { background-color: #fdf3dd; border: 1px solid #e0c07a;"
	" color: #6b4a06; }\n"
	".banner.error { background-color: #fdeceb; border: 1px solid #e5a9a5;"
	" color: #7c1d1a; }\n"
	".note { color: #7d5a08; font-size: 11px; }\n"
	".caption { color: #5b6876; font-size: 11px; }\n"
	".statusbar { background-color: #eef1f5; border-top: 1px solid #cfd7e1;"
	" color: #4c5967; font-size: 11px; }\n"
	"treeview.view { background-color: transparent; color: #1b2430; }\n"
	"treeview.view:selected { background-color: #1f6feb; color: #ffffff; }\n"
	"treeview.view:hover { background-color: #e9eef5; }\n"
	"treeview header button { background-image: none; background-color: #e8ecf2;"
	" border: none; border-bottom: 1px solid #c9d2dd; border-radius: 0;"
	" color: #43505f; font-weight: 600; padding: 6px 8px; }\n"
	"treeview header button:hover { background-color: #dfe6ee; }\n"
	"scrolledwindow { border: none; }\n"
	"dialog { background-color: #f4f6f9; color: #1b2430; }\n"
	"messagedialog .titlebar, messagedialog headerbar,"
	" dialog .titlebar { background-color: #e8ecf2; color: #121a24; }\n"
	"label { color: #1b2430; }\n"
	"entry { background-color: #ffffff; background-image: none;"
	" border: 1px solid #b0bcca; border-radius: 6px; color: #121a24;"
	" padding: 5px 8px; box-shadow: none; }\n"
	"entry:focus { border-color: #1f6feb; box-shadow: inset 0 0 0 1px #1f6feb; }\n"
	"menu { background-color: #ffffff; border: 1px solid #cfd7e1;"
	" padding: 4px; }\n"
	"menuitem { color: #1b2430; padding: 5px 10px; }\n"
	"menuitem:hover { background-color: #dbe7fb; color: #123f8c; }\n"
	"separator { background-color: #cfd7e1; }\n"
	"tooltip { background-color: #1b2430; color: #f4f6f9;"
	" border: 1px solid #3a4452; }\n"
	".detail-key { color: #5b6876; font-size: 11px; font-weight: 600; }\n"
	".detail-value { color: #101821; }\n";

/* ------------------------------------------------------------------ */
/* stan modułu                                                        */
/* ------------------------------------------------------------------ */

static PmThemeId current_theme = PM_THEME_DARK;
static GtkCssProvider *screen_provider;

static const PmThemePalette *
palette_for(PmThemeId id)
{
	return id == PM_THEME_LIGHT ? &palette_light : &palette_dark;
}

/* ------------------------------------------------------------------ */
/* API                                                                */
/* ------------------------------------------------------------------ */

PmThemeId
pm_theme_current(void)
{
	return current_theme;
}

const char *
pm_theme_name(PmThemeId id)
{
	return id == PM_THEME_LIGHT ? "jasny" : "ciemny";
}

static const char *
pm_theme_css(PmThemeId id)
{
	return id == PM_THEME_LIGHT ? css_light : css_dark;
}

const PmThemePalette *
pm_theme_palette(void)
{
	return palette_for(current_theme);
}

static void
pm_theme_apply(void)
{
	GtkSettings *settings;
	const char *css = pm_theme_css(current_theme);

	settings = gtk_settings_get_default();
	if (settings != NULL) {
		g_object_set(settings, "gtk-application-prefer-dark-theme",
		    current_theme == PM_THEME_DARK, NULL);
	}
	if (gdk_screen_get_default() == NULL)
		return;
	if (screen_provider == NULL) {
		screen_provider = gtk_css_provider_new();
		if (screen_provider == NULL)
			return;
		if (!gtk_css_provider_load_from_data(screen_provider, css, -1,
		    NULL)) {
			g_object_unref(screen_provider);
			screen_provider = NULL;
			return;
		}
		gtk_style_context_add_provider_for_screen(
		    gdk_screen_get_default(),
		    GTK_STYLE_PROVIDER(screen_provider),
		    GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
		return;
	}
	/* podmiana arkusza daje natychmiastowy nowy wygląd bez restartu */
	(void)gtk_css_provider_load_from_data(screen_provider, css, -1, NULL);
}

void
pm_theme_select(PmThemeId id)
{
	if (id != PM_THEME_DARK && id != PM_THEME_LIGHT)
		return;
	current_theme = id;
	pm_theme_apply();
}
