/*
 * pm_gui_map.h - graficzna mapa partycji (GtkDrawingArea + Cairo).
 */
#ifndef PM_GUI_MAP_H
#define PM_GUI_MAP_H

#include <gtk/gtk.h>

#include "pm_model.h"

#define PM_MAP_MAX_SEGS 256

typedef void (*PmMapSelectFunc)(const char *id, gpointer user);

typedef struct {
	double x, y, w, h;
	const PmPartition *part;
	int is_free;		/* 1 = klikalny obszar wolnej przestrzeni */
	PmFreeRegion free_region;
	char parent_id[PM_NAME_LEN];
	char id[64];		/* id partycji lub "FREE:..." */
	int depth;		/* 0 = top-level, 1 = wewnątrz kontenera */
} PmMapSeg;

typedef struct {
	GtkWidget *widget;
	const PmDisk *disk;
	char selected[64];
	PmMapSeg segs[PM_MAP_MAX_SEGS];
	int nsegs;
	int draw_count;
	int proportional;	/* 1 = położenie nieznane, tylko proporcje */
	PmMapSelectFunc on_select;
	gpointer user;
} PmMap;

PmMap *pm_map_new(void);
GtkWidget *pm_map_widget(PmMap *map);
void pm_map_set_disk(PmMap *map, const PmDisk *disk);
void pm_map_set_selected(PmMap *map, const char *id);
void pm_map_set_select_cb(PmMap *map, PmMapSelectFunc cb, gpointer user);
int pm_map_segment_count(const PmMap *map);
int pm_map_draw_count(const PmMap *map);
int pm_map_proportional(const PmMap *map);
int pm_map_simulate_click(PmMap *map, int index);
int pm_map_get_selected_free(const PmMap *map, PmFreeRegion *out_region,
    char *parent_id, size_t parent_len);

/* Wspólne kategorie i kolory dla mapy oraz legendy. */
const char *pm_part_category(const PmPartition *part);
void pm_category_color(const char *category, double *r, double *g, double *b);

#endif /* PM_GUI_MAP_H */
