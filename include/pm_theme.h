/*
 * pm_theme.h - jasny i ciemny motyw interfejsu OPENParted.
 *
 * Moduł odpowiada wyłącznie za wygląd:
 *   - dwa arkusze CSS GTK3 (ciemny = dotychczasowy, jasny = nowy),
 *   - paletę kolorów dla elementów rysowanych przez Cairo (mapa partycji),
 *   - przełączanie motywu w czasie działania programu.
 *
 * Moduł nie wykonuje żadnego zapisu ani odczytu plików i nie zawiera logiki
 * dyskowej. Zapis preferencji użytkownika należy do src/gui_app.c, czyli
 * modułu, który audyt źródeł dopuszcza do obsługi plików użytkownika.
 */
#ifndef PM_THEME_H
#define PM_THEME_H

#include <gtk/gtk.h>

typedef enum {
	PM_THEME_DARK = 0,	/* dotychczasowy wygląd, wartość domyślna */
	PM_THEME_LIGHT = 1
} PmThemeId;

/*
 * Paleta dla rysowania Cairo. Kolory typów partycji NIE są tu przechowywane -
 * pozostają w pm_category_color(), aby przełączenie motywu nie zmieniało
 * znaczenia kolorów typów partycji ani oznaczeń ostrzegawczych.
 *
 * Każde pole to składowe RGB w zakresie 0..1.
 */
typedef struct {
	double canvas[3];		/* tło całego obszaru mapy */
	double track[3];		/* tor dysku pod partycjami */
	double hatch_fill[3];		/* wolne miejsce: wypełnienie */
	double hatch_line[3];		/* wolne miejsce: kreskowanie */
	double hatch_alpha;		/* krycie kreskowania */
	double group_bg[3];		/* kontener partycji disklabel */
	double group_border[3];		/* obramowanie kontenera */
	double group_alpha;
	double ruler_line[3];		/* linia osi rozmiaru */
	double ruler_tick[3];		/* znaczniki osi */
	double ruler_text[3];		/* etykiety osi */
	double ruler_alpha;		/* linia osi i znaczniki */
	double ruler_text_alpha;	/* etykiety osi */
	double ink[3];			/* tekst na tle motywu (wolne miejsce) */
	double ink_alpha;
	int ink_use_shadow;		/* 1 = cień pod tekstem na tle motywu */
	double muted[3];		/* komunikat "brak danych" */
	double muted_alpha;
	double seg_border[3];		/* obramowanie segmentu */
	double seg_border_alpha;
	double select_ring[3];		/* pierścień zaznaczenia */
	double select_alpha;
	double warn[3];			/* przerywana ramka proporcji */
	double warn_alpha;
	double label_text[3];		/* napis na kolorowym segmencie */
	double label_shadow[3];
	double label_shadow_alpha;
	int label_use_shadow;		/* 1 = rysuj cień pod napisem */
	int label_adapt;		/* 1 = dobieraj jasny/ciemny napis do
					 * jasności wypełnienia segmentu */
	double label_alt[3];		/* napis na jasnym wypełnieniu */
	double label_alt_alpha;
} PmThemePalette;

PmThemeId pm_theme_current(void);

/* Nazwa motywu do interfejsu użytkownika ("jasny"/"ciemny"). */
const char *pm_theme_name(PmThemeId id);

/* Paleta aktywnego motywu dla rysowania Cairo. */
const PmThemePalette *pm_theme_palette(void);

/*
 * Ustawia motyw i natychmiast podmienia arkusz CSS na domyślnym ekranie.
 * Nie dotyka plików - zapis preferencji wykonuje wołający.
 */
void pm_theme_select(PmThemeId id);

#endif /* PM_THEME_H */
