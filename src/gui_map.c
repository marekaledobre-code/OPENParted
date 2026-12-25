/*
 * gui_map.c - rysowanie mapy partycji za pomocą Cairo.
 *
 * Mapa ma dwa tryby:
 *   - bezwzględny: znane offsety i rozmiar dysku - segmenty rozmieszczone
 *     proporcjonalnie do rzeczywistego położenia, z wolnym miejscem,
 *   - proporcjonalny: położenie nieznane (np. brak dostępu do disklabel) -
 *     pasek pokazuje wyłącznie proporcje rozmiarów; GUI wyraźnie to opisuje.
 *
 * Partycje disklabel są rysowane w osobnym, węższym wierszu wewnątrz
 * partycji GPT/MBR, która je zawiera.
 */
#include "pm_gui_map.h"
#include "pm_i18n.h"
#include "pm_theme.h"

#include <cairo.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAP_MARGIN_X 16.0
#define MAP_TOP 10.0
#define MAP_RULER 22.0
#define MAP_CHILD_ROW 44.0

static void
rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
	double radius = r;

	if (w <= 0 || h <= 0)
		return;
	if (radius > w / 2)
		radius = w / 2;
	if (radius > h / 2)
		radius = h / 2;
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - radius, y + radius, radius, -M_PI / 2, 0);
	cairo_arc(cr, x + w - radius, y + h - radius, radius, 0, M_PI / 2);
	cairo_arc(cr, x + radius, y + h - radius, radius, M_PI / 2, M_PI);
	cairo_arc(cr, x + radius, y + radius, radius, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

static void
hatch_fill(cairo_t *cr, double x, double y, double w, double h)
{
	const PmThemePalette *pal = pm_theme_palette();
	double px;

	cairo_save(cr);
	rounded_rect(cr, x, y, w, h, 4);
	cairo_set_source_rgb(cr, pal->hatch_fill[0], pal->hatch_fill[1],
	    pal->hatch_fill[2]);
	cairo_fill_preserve(cr);
	cairo_clip(cr);
	cairo_set_source_rgba(cr, pal->hatch_line[0], pal->hatch_line[1],
	    pal->hatch_line[2], pal->hatch_alpha);
	cairo_set_line_width(cr, 1.0);
	for (px = x - h; px < x + w + h; px += 8.0) {
		cairo_move_to(cr, px, y + h);
		cairo_line_to(cr, px + h, y);
	}
	cairo_stroke(cr);
	cairo_restore(cr);
}

const char *
pm_part_category(const PmPartition *part)
{
	if (part == NULL)
		return "inne";
	if (part->kind == PM_KIND_LABEL) {
		if (part->from_mount)
			return "OpenBSD (z mountu)";
		if (strcasecmp(part->fs, "swap") == 0)
			return "swap";
		if (strcasecmp(part->fs, "ffs") == 0)
			return "FFS";
		if (strcasecmp(part->fs, "FAT") == 0)
			return "FAT";
		if (strcasecmp(part->fs, "cd9660") == 0)
			return "ISO9660";
		if (strcasecmp(part->fs, "ntfs") == 0)
			return "NTFS";
		return "disklabel";
	}
	if (strcasestr(part->type, "EFI") != NULL)
		return "EFI";
	if (strcasestr(part->type, "OpenBSD") != NULL)
		return "OpenBSD";
	if (strcasestr(part->type, "FAT") != NULL ||
	    strcasestr(part->type, "MSDOS") != NULL)
		return "FAT";
	if (strcasestr(part->type, "NTFS") != NULL)
		return "NTFS";
	if (strcasestr(part->type, "ISO") != NULL)
		return "ISO9660";
	if (pm_is_mbr_extended(part))
		return "Extended";
	if (strcasestr(part->type, "Linux") != NULL)
		return "Linux";
	return "inne";
}

void
pm_category_color(const char *category, double *r, double *g, double *b)
{
	double cr = 0.47, cg = 0.51, cb = 0.58;

	if (category != NULL) {
		if (strcmp(category, "EFI") == 0) {
			cr = 0.24; cg = 0.53; cb = 0.86;
		} else if (strcmp(category, "OpenBSD") == 0) {
			cr = 0.91; cg = 0.47; cb = 0.17;
		} else if (strcmp(category, "FFS") == 0 ||
		    strcmp(category, "disklabel") == 0) {
			cr = 0.93; cg = 0.70; cb = 0.28;
		} else if (strcmp(category, "swap") == 0) {
			cr = 0.60; cg = 0.44; cb = 0.79;
		} else if (strcmp(category, "FAT") == 0) {
			cr = 0.38; cg = 0.68; cb = 0.33;
		} else if (strcmp(category, "NTFS") == 0) {
			cr = 0.20; cg = 0.60; cb = 0.66;
		} else if (strcmp(category, "ISO9660") == 0) {
			cr = 0.82; cg = 0.66; cb = 0.22;
		} else if (strcmp(category, "Extended") == 0) {
			cr = 0.22; cg = 0.56; cb = 0.72;
		} else if (strcmp(category, "Linux") == 0) {
			cr = 0.55; cg = 0.62; cb = 0.28;
		} else if (strcmp(category, "OpenBSD (z mountu)") == 0) {
			cr = 0.30; cg = 0.62; cb = 0.62;
		}
	}
	if (r != NULL)
		*r = cr;
	if (g != NULL)
		*g = cg;
	if (b != NULL)
		*b = cb;
}

/*
 * Bieżący kolor napisu mapy. Ustawiany przed narysowaniem grupy tekstu
 * (segmenty, wolne miejsce, notki), dzięki czemu wywołania rysowania
 * pozostają bez zmian, a kolory pochodzą z motywu.
 */
static double text_ink[3] = { 1.0, 1.0, 1.0 };
static double text_ink_alpha = 0.96;
static int text_ink_shadow = 1;

/*
 * Kolor napisu na kolorowym segmencie. W motywie ciemnym jest to zawsze
 * biały tekst z cieniem (jak dotychczas). W motywie jasnym kolor napisu jest
 * dobierany do jasności wypełnienia: na jasnych wypełnieniach ciemny napis,
 * na ciemnych biały. Kolory typów partycji pozostają bez zmian.
 */
static void
set_segment_ink(const PmPartition *part)
{
	const PmThemePalette *pal = pm_theme_palette();
	double r, g, b, lum;

	text_ink_shadow = pal->label_use_shadow;
	if (!pal->label_adapt) {
		text_ink[0] = pal->label_text[0];
		text_ink[1] = pal->label_text[1];
		text_ink[2] = pal->label_text[2];
		text_ink_alpha = 0.96;
		return;
	}
	pm_category_color(pm_part_category(part), &r, &g, &b);
	lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
	if (lum >= 0.35) {
		text_ink[0] = pal->label_alt[0];
		text_ink[1] = pal->label_alt[1];
		text_ink[2] = pal->label_alt[2];
		text_ink_alpha = pal->label_alt_alpha;
		text_ink_shadow = 0;
		return;
	}
	text_ink[0] = pal->label_text[0];
	text_ink[1] = pal->label_text[1];
	text_ink[2] = pal->label_text[2];
	text_ink_alpha = 0.96;
}

/* Kolor napisu na tle mapy (wolne miejsce, notki, oś rozmiaru). */
static void
set_map_ink(void)
{
	const PmThemePalette *pal = pm_theme_palette();

	text_ink[0] = pal->ink[0];
	text_ink[1] = pal->ink[1];
	text_ink[2] = pal->ink[2];
	text_ink_alpha = pal->ink_alpha;
	text_ink_shadow = pal->ink_use_shadow;
}

/*
 * Rysuje napis z opcjonalnym cieniem. Kolory pochodzą z motywu, dzięki czemu
 * ten sam kod jest czytelny na ciemnym i na jasnym tle.
 */
static void
show_text_at(cairo_t *cr, double x, double y, const char *text)
{
	const PmThemePalette *pal = pm_theme_palette();

	if (text_ink_shadow) {
		cairo_set_source_rgba(cr, pal->label_shadow[0],
		    pal->label_shadow[1], pal->label_shadow[2],
		    pal->label_shadow_alpha);
		cairo_move_to(cr, x, y + 1);
		cairo_show_text(cr, text);
	}
	cairo_set_source_rgba(cr, text_ink[0], text_ink[1], text_ink[2],
	    text_ink_alpha);
	cairo_move_to(cr, x, y);
	cairo_show_text(cr, text);
}

static void
draw_text_center(cairo_t *cr, double cx, double cy, double maxw,
    const char *text, double size, int bold)
{
	cairo_text_extents_t ext;
	GString *fit;
	glong len;

	text = pm_tr(text);
	if (text == NULL || text[0] == '\0' || maxw < 8.0)
		return;
	cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
	    bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, size);
	cairo_text_extents(cr, text, &ext);
	if (ext.x_advance <= maxw) {
		/* delikatny cień poprawia czytelność na kolorowych segmentach */
		show_text_at(cr, cx - ext.x_advance / 2, cy, text);
		return;
	}
	fit = g_string_new(NULL);
	len = g_utf8_strlen(text, -1);
	while (len > 1) {
		const char *cut = g_utf8_offset_to_pointer(text, len);

		g_string_truncate(fit, 0);
		g_string_append_len(fit, text, (gssize)(cut - text));
		g_string_append(fit, "…");
		cairo_text_extents(cr, fit->str, &ext);
		if (ext.x_advance <= maxw)
			break;
		len--;
	}
	show_text_at(cr, cx - ext.x_advance / 2, cy, fit->str);
	g_string_free(fit, TRUE);
}

/* Napis na tle mapy (wolne miejsce, notki) - kolor z palety motywu. */
static void
draw_text_center_ink(cairo_t *cr, double cx, double cy, double maxw,
    const char *text, double size, int bold)
{
	set_map_ink();
	draw_text_center(cr, cx, cy, maxw, text, size, bold);
}

static void
fill_segment(cairo_t *cr, double x, double y, double w, double h,
    const PmPartition *part, int selected)
{
	const PmThemePalette *pal = pm_theme_palette();
	double r, g, b;
	cairo_pattern_t *pat;

	pm_category_color(pm_part_category(part), &r, &g, &b);
	pat = cairo_pattern_create_linear(x, y, x, y + h);
	cairo_pattern_add_color_stop_rgb(pat, 0.0, fmin(1.0, r + 0.18),
	    fmin(1.0, g + 0.18), fmin(1.0, b + 0.18));
	cairo_pattern_add_color_stop_rgb(pat, 1.0, r * 0.86, g * 0.86, b * 0.86);
	rounded_rect(cr, x, y, w, h, 5);
	cairo_set_source(cr, pat);
	cairo_fill(cr);
	cairo_pattern_destroy(pat);
	cairo_set_source_rgba(cr, pal->seg_border[0], pal->seg_border[1],
	    pal->seg_border[2], pal->seg_border_alpha);
	rounded_rect(cr, x + 0.5, y + 0.5, w - 1, h - 1, 5);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);
	if (selected) {
		cairo_set_source_rgba(cr, pal->select_ring[0],
		    pal->select_ring[1], pal->select_ring[2],
		    pal->select_alpha);
		rounded_rect(cr, x + 1, y + 1, w - 2, h - 2, 4);
		cairo_set_line_width(cr, 2.0);
		cairo_stroke(cr);
	}
}

static void
add_seg(PmMap *map, double x, double y, double w, double h,
    const PmPartition *part, int depth)
{
	PmMapSeg *s;

	if (map->nsegs >= PM_MAP_MAX_SEGS)
		return;
	s = &map->segs[map->nsegs++];
	memset(s, 0, sizeof *s);
	s->x = x;
	s->y = y;
	s->w = w;
	s->h = h;
	s->part = part;
	s->is_free = 0;
	if (part != NULL)
		snprintf(s->id, sizeof s->id, "%s", part->id);
	s->depth = depth;
}

static void
add_free_seg(PmMap *map, double x, double y, double w, double h,
    const PmFreeRegion *reg, const char *parent_id, const char *id, int depth)
{
	PmMapSeg *s;

	if (map->nsegs >= PM_MAP_MAX_SEGS || reg == NULL || id == NULL)
		return;
	s = &map->segs[map->nsegs++];
	memset(s, 0, sizeof *s);
	s->x = x;
	s->y = y;
	s->w = w;
	s->h = h;
	s->part = NULL;
	s->is_free = 1;
	s->free_region = *reg;
	snprintf(s->parent_id, sizeof s->parent_id, "%s",
	    parent_id != NULL ? parent_id : "");
	snprintf(s->id, sizeof s->id, "%s", id);
	s->depth = depth;
}

static void
draw_free_box(cairo_t *cr, double x, double y, double w, double h,
    const PmFreeRegion *reg, int selected)
{
	const PmThemePalette *pal = pm_theme_palette();
	char label[64], sizebuf[32];

	hatch_fill(cr, x, y, w, h);
	if (selected) {
		cairo_set_source_rgba(cr, pal->select_ring[0],
		    pal->select_ring[1], pal->select_ring[2],
		    pal->select_alpha);
		rounded_rect(cr, x + 1, y + 1, w - 2, h - 2, 4);
		cairo_set_line_width(cr, 2.0);
		cairo_stroke(cr);
	}
	pm_human_size(reg->size_bytes, sizebuf, sizeof sizebuf);
	snprintf(label, sizeof label, pm_tr("Wolne %s"), sizebuf);
	if (w > 84)
		draw_text_center_ink(cr, x + w / 2, y + h / 2 + 3, w - 8,
		    label, h >= 30 ? 9.5 : 8.5, selected ? 1 : 0);
	else if (w > 46)
		draw_text_center_ink(cr, x + w / 2, y + h / 2 + 3, w - 6,
		    "Wolne", h >= 30 ? 8.5 : 8.0, selected ? 1 : 0);
}

static int
part_cmp_start(const void *a, const void *b)
{
	const PmPartition *pa = *(const PmPartition *const *)a;
	const PmPartition *pb = *(const PmPartition *const *)b;

	if (pa->start < pb->start)
		return -1;
	if (pa->start > pb->start)
		return 1;
	return 0;
}

static void
draw_empty(cairo_t *cr, int width, int height)
{
	const PmThemePalette *pal = pm_theme_palette();
	cairo_text_extents_t ext;

	cairo_set_source_rgba(cr, pal->muted[0], pal->muted[1], pal->muted[2],
	    pal->muted_alpha);
	cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
	    CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 11.0);

	cairo_text_extents(cr, pm_tr("Brak danych o partycjach"), &ext);
	cairo_move_to(cr, (width - ext.x_advance) / 2,
	    height / 2.0 + ext.height / 2.0);
	cairo_show_text(cr, pm_tr("Brak danych o partycjach"));
}

static void
draw_ruler(cairo_t *cr, int width, double y, uint64_t total)
{
	static const double fracs[] = { 0.0, 0.25, 0.5, 0.75, 1.0 };
	const PmThemePalette *pal = pm_theme_palette();
	double usable = width - 2 * MAP_MARGIN_X;
	size_t i;

	cairo_set_source_rgba(cr, pal->ruler_line[0], pal->ruler_line[1],
	    pal->ruler_line[2], pal->ruler_alpha);
	cairo_set_line_width(cr, 1.0);
	cairo_move_to(cr, MAP_MARGIN_X, y);
	cairo_line_to(cr, width - MAP_MARGIN_X, y);
	cairo_stroke(cr);
	cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
	    CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 8.0);
	for (i = 0; i < sizeof fracs / sizeof fracs[0]; i++) {
		double x = MAP_MARGIN_X + usable * fracs[i];
		char buf[32];

		cairo_set_source_rgba(cr, pal->ruler_tick[0], pal->ruler_tick[1],
		    pal->ruler_tick[2], pal->ruler_alpha);
		cairo_move_to(cr, x, y - 3);
		cairo_line_to(cr, x, y);
		cairo_stroke(cr);
		pm_human_size((uint64_t)((double)total * fracs[i]), buf,
		    sizeof buf);
		cairo_text_extents_t ext;
		cairo_text_extents(cr, buf, &ext);
		double tx = x - ext.x_advance / 2;
		if (tx < MAP_MARGIN_X)
			tx = MAP_MARGIN_X;
		if (tx + ext.x_advance > width - MAP_MARGIN_X)
			tx = width - MAP_MARGIN_X - ext.x_advance;
		cairo_set_source_rgba(cr, pal->ruler_text[0], pal->ruler_text[1],
		    pal->ruler_text[2], pal->ruler_text_alpha);
		cairo_move_to(cr, tx, y + 12);
		cairo_show_text(cr, buf);
	}
}

static void
draw_absolute(PmMap *map, cairo_t *cr, int width, int height)
{
	const PmDisk *disk = map->disk;
	const PmThemePalette *pal = pm_theme_palette();
	const PmPartition **outer = NULL;
	size_t outer_count = 0, i, j;
	double scale, usable;
	double y_outer = MAP_TOP;
	double h_outer;
	int any_children = 0;

	for (i = 0; i < disk->part_count; i++) {
		if (disk->parts[i].kind != PM_KIND_LABEL)
			outer_count++;
	}
	if (outer_count == 0) {
		for (i = 0; i < disk->part_count; i++)
			outer_count++;
	}
	outer = g_new0(const PmPartition *, outer_count == 0 ? 1 : outer_count);
	outer_count = 0;
	for (i = 0; i < disk->part_count; i++) {
		if (disk->part_count > 0) {
			if (disk->parts[i].kind != PM_KIND_LABEL)
				outer[outer_count++] = &disk->parts[i];
		}
	}
	if (outer_count == 0) {
		for (i = 0; i < disk->part_count; i++)
			outer[outer_count++] = &disk->parts[i];
	}
	for (i = 0; i < outer_count; i++) {
		if (outer[i]->child_count > 0 || outer[i]->has_label ||
		    pm_is_mbr_extended(outer[i])) {
			any_children = 1;
			break;
		}
	}
	qsort(outer, outer_count, sizeof outer[0], part_cmp_start);
	usable = width - 2 * MAP_MARGIN_X;
	scale = usable / (double)disk->size;
	h_outer = any_children ? 38.0 : 50.0;

	/* tło toru */
	rounded_rect(cr, MAP_MARGIN_X, y_outer, usable, h_outer, 6);
	cairo_set_source_rgb(cr, pal->track[0], pal->track[1], pal->track[2]);
	cairo_fill(cr);

	/* klikalne obszary wolnej przestrzeni (nieprzydzielone) */
	if (outer_count == 0 || outer[0]->kind != PM_KIND_LABEL) {
		PmFreeRegion fregs[64];
		int fn = pm_disk_free_regions(disk, fregs, 64, NULL, 0);
		int f;

		for (f = 0; f < fn; f++) {
			double gx = MAP_MARGIN_X + (double)fregs[f].start_bytes * scale;
			double gw = (double)fregs[f].size_bytes * scale;
			char fid[64];
			snprintf(fid, sizeof fid, "FREE:%llu:%llu",
			    (unsigned long long)fregs[f].start_lba,
			    (unsigned long long)fregs[f].size_lba);
			draw_free_box(cr, gx, y_outer, gw, h_outer, &fregs[f],
			    strcmp(fid, map->selected) == 0);
			add_free_seg(map, gx, y_outer, gw, h_outer, &fregs[f], "", fid, 0);
		}
	}

	for (i = 0; i < outer_count; i++) {
		const PmPartition *p = outer[i];
		double x, w;
		char sizebuf[40];

		if (!p->start_known || !p->size_known || p->size == 0)
			continue;
		x = MAP_MARGIN_X + (double)p->start * scale;
		w = (double)p->size * scale;
		fill_segment(cr, x, y_outer, w, h_outer, p,
		    strcmp(p->id, map->selected) == 0);
		add_seg(map, x, y_outer, w, h_outer, p, 0);
		pm_size_details(p->size, p->sector_size, sizebuf, sizeof sizebuf);
		pm_tr_buffer(sizebuf, sizeof sizebuf);
		set_segment_ink(p);
		if (w > 118)
			draw_text_center(cr, x + w / 2,
			    y_outer + h_outer / 2 + 4, w - 12, p->id, 11.5, 1)
			    ;
		else if (w > 44)
			draw_text_center(cr, x + w / 2,
			    y_outer + h_outer / 2 + 4, w - 6, p->id, 9.5, 1);
		if (w > 96 && h_outer >= 40)
			draw_text_center(cr, x + w / 2,
			    y_outer + h_outer / 2 + 18, w - 12, sizebuf, 9.0,
			    0);
	}

	/* wiersze partycji disklabel */
	{
		double row_y = y_outer + h_outer + 22.0;
		double child_h = 22.0;

		for (i = 0; i < outer_count; i++) {
			const PmPartition *p = outer[i];
			double px, pw;
			size_t unknown = 0;

			if ((p->child_count == 0 && !p->has_label &&
			    !pm_is_mbr_extended(p)) || !p->start_known ||
			    !p->size_known)
				continue;
			if (row_y + child_h > height - MAP_RULER)
				break;
			{
				char heading[96];

				snprintf(heading, sizeof heading, "%s — %s", p->id,
				    pm_tr(pm_is_mbr_extended(p) ? "partycje logiczne EBR" :
				    "partycje disklabel OpenBSD"));
				set_map_ink();
				cairo_select_font_face(cr, "DejaVu Sans",
				    CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
				cairo_set_font_size(cr, 9.0);
				show_text_at(cr, MAP_MARGIN_X, row_y - 6, heading);
			}
			px = MAP_MARGIN_X + (double)p->start * scale;
			pw = (double)p->size * scale;
			rounded_rect(cr, px, row_y, pw, child_h, 4);
			cairo_set_source_rgb(cr, pal->group_bg[0], pal->group_bg[1],
			    pal->group_bg[2]);
			cairo_fill(cr);
			cairo_set_source_rgba(cr, pal->group_border[0],
			    pal->group_border[1], pal->group_border[2],
			    pal->group_alpha);
			cairo_set_line_width(cr, 1.0);
			cairo_stroke(cr);
			{
				PmFreeRegion cregs[64];
				int cn = pm_partition_free_regions(disk, p, cregs, 64, NULL, 0);
				int cf;
				for (cf = 0; cf < cn; cf++) {
					double fx = MAP_MARGIN_X + (double)cregs[cf].start_bytes * scale;
					double fw = (double)cregs[cf].size_bytes * scale;
					char fid[64];
					snprintf(fid, sizeof fid, "FREE:%s:%llu:%llu", p->id,
					    (unsigned long long)cregs[cf].start_lba,
					    (unsigned long long)cregs[cf].size_lba);
					cairo_save(cr);
					rounded_rect(cr, px, row_y, pw, child_h, 4);
					cairo_clip(cr);
					draw_free_box(cr, fx, row_y, fw, child_h, &cregs[cf],
					    strcmp(fid, map->selected) == 0);
					cairo_restore(cr);
					add_free_seg(map, fx, row_y, fw, child_h, &cregs[cf], p->id, fid, 1);
				}
			}
			for (j = 0; j < p->child_count; j++) {
				const PmPartition *c = &p->children[j];
				double cx, cw;

				if (!c->start_known || !c->size_known ||
				    c->size == 0) {
					unknown++;
					continue;
				}
				cx = MAP_MARGIN_X + (double)c->start * scale;
				cw = (double)c->size * scale;
				cairo_save(cr);
				rounded_rect(cr, px, row_y, pw, child_h, 4);
				cairo_clip(cr);
				fill_segment(cr, cx, row_y, cw, child_h, c,
				    strcmp(c->id, map->selected) == 0);
				cairo_restore(cr);
				add_seg(map, cx, row_y, cw, child_h, c, 1);
				set_segment_ink(c);
				if (cw > 20)
					draw_text_center(cr, cx + cw / 2,
					    row_y + child_h / 2 + 4, cw - 6,
					    c->id, 9.0, 1);
			}
			if (unknown > 0) {
				char note[64];

				snprintf(note, sizeof note,
				    pm_tr("%zu bez położenia"), unknown);
				draw_text_center_ink(cr, px + pw + 46, row_y + 16,
				    88, note, 8.0, 0);
			}
			row_y += MAP_CHILD_ROW;
		}
	}

	if (disk->size_known)
		draw_ruler(cr, width, (double)height - 14.0, disk->size);
	g_free(outer);
}

static void
draw_proportional(PmMap *map, cairo_t *cr, int width, int height)
{
	const PmDisk *disk = map->disk;
	const PmThemePalette *pal = pm_theme_palette();
	const PmPartition *items[PM_MAP_MAX_SEGS];
	size_t count = 0, i;
	uint64_t total = 0;
	double usable = width - 2 * MAP_MARGIN_X;
	double x, y, h;
	int overflow = 0;

	for (i = 0; i < disk->part_count && count < PM_MAP_MAX_SEGS; i++) {
		const PmPartition *p = &disk->parts[i];

		if (!p->size_known || p->size == 0)
			continue;
		items[count++] = p;
		total += p->size;
	}
	if (count == 0) {
		for (i = 0; i < disk->part_count; i++) {
			const PmPartition *p = &disk->parts[i];
			size_t j;

			for (j = 0; j < p->child_count &&
			    count < PM_MAP_MAX_SEGS; j++) {
				if (!p->children[j].size_known ||
				    p->children[j].size == 0)
					continue;
				items[count++] = &p->children[j];
				total += p->children[j].size;
			}
		}
	}
	if (count == 0) {
		draw_empty(cr, width, height);
		return;
	}
	y = MAP_TOP + 2.0;
	h = 52.0;
	x = MAP_MARGIN_X;
	for (i = 0; i < count; i++) {
		double w = (double)items[i]->size / (double)total * usable;

		if (w < 2.0)
			w = 2.0;
		if (x + w > MAP_MARGIN_X + usable)
			w = MAP_MARGIN_X + usable - x;
		if (w <= 0)
			break;
		fill_segment(cr, x, y, w, h, items[i],
		    strcmp(items[i]->id, map->selected) == 0);
		add_seg(map, x, y, w, h, items[i], 0);
		if (w > 60)
			draw_text_center(cr, x + w / 2, y + h / 2 + 4, w - 8,
			    items[i]->id, 10.0, 1);
		x += w;
		if (i + 1 < count)
			overflow = 0;
	}
	(void)overflow;
	/* wyraźny sygnał, że to nie jest rzeczywiste położenie */
	cairo_set_source_rgba(cr, pal->warn[0], pal->warn[1], pal->warn[2],
	    pal->warn_alpha);
	cairo_set_line_width(cr, 1.2);
	cairo_set_dash(cr, (double[]){ 4.0, 3.0 }, 2, 0);
	rounded_rect(cr, MAP_MARGIN_X, y, usable, h, 5);
	cairo_stroke(cr);
	cairo_set_dash(cr, NULL, 0, 0);
	draw_text_center_ink(cr, width / 2.0, y + h + 20.0, usable - 12,
	    pm_tr("położenie partycji nieznane — pasek pokazuje tylko proporcje "
	    "rozmiarów"), 9.0, 0);
}

static gboolean
on_draw(GtkWidget *widget, cairo_t *cr, gpointer user_data)
{
	PmMap *map = user_data;
	GtkAllocation alloc;
	int width, height;
	const PmDisk *disk = map->disk;

	map->nsegs = 0;
	map->proportional = 0;
	map->draw_count++;
	gtk_widget_get_allocation(widget, &alloc);
	width = alloc.width;
	height = alloc.height;

	cairo_set_source_rgb(cr, pm_theme_palette()->canvas[0],
		pm_theme_palette()->canvas[1], pm_theme_palette()->canvas[2]);
	cairo_paint(cr);
	if (width < 60 || height < 40)
		return FALSE;
	if (disk == NULL || (disk->part_count == 0 &&
	    (disk->scheme == PM_SCHEME_NONE ||
	    (disk->scheme == PM_SCHEME_UNKNOWN && !disk->write_allowed) ||
	    !disk->size_known || disk->size == 0))) {
		draw_empty(cr, width, height);
		return FALSE;
	}
	{
		int absolute = disk->size_known && disk->size > 0;
		size_t i;

		if (disk->part_count > 0) {
			for (i = 0; i < disk->part_count; i++) {
				if (disk->parts[i].start_known &&
				    disk->parts[i].size_known) {
					break;
				}
			}
			if (i == disk->part_count)
				absolute = 0;
		}
		if (absolute) {
			draw_absolute(map, cr, width, height);
		} else {
			map->proportional = 1;
			draw_proportional(map, cr, width, height);
		}
	}
	return FALSE;
}

static int
hit_test(PmMap *map, double x, double y)
{
	int i;

	/* Subpixel segments need a pixel-sized target, not a wider drawing. */
	for (i = map->nsegs - 1; i >= 0; i--) {
		PmMapSeg *s = &map->segs[i];

		if (s->w < 1.0 && fabs(x - (s->x + s->w / 2)) <= 0.75 &&
		    y >= s->y && y <= s->y + s->h)
			return i;
	}
	for (i = map->nsegs - 1; i >= 0; i--) {
		PmMapSeg *s = &map->segs[i];

		if (x >= s->x && x <= s->x + s->w && y >= s->y &&
		    y <= s->y + s->h)
			return i;
	}
	return -1;
}

static gboolean
on_button_press(GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	PmMap *map = user_data;
	int idx;

	(void)widget;
	if (event->button != 1)
		return FALSE;
	idx = hit_test(map, event->x, event->y);
	if (idx < 0)
		return FALSE;
	if (map->on_select != NULL)
		map->on_select(map->segs[idx].is_free ?
		    map->segs[idx].id : map->segs[idx].part->id, map->user);
	return TRUE;
}

static gboolean
on_query_tooltip(GtkWidget *widget, gint x, gint y, gboolean keyboard_mode,
    GtkTooltip *tooltip, gpointer user_data)
{
	PmMap *map = user_data;
	int idx;
	const PmPartition *p;
	char startbuf[64], sizebuf[64], *markup;
	char cat[64];

	(void)widget;
	if (keyboard_mode)
		return FALSE;
	idx = hit_test(map, x, y);
	if (idx < 0)
		return FALSE;
	if (map->segs[idx].is_free) {
		const PmFreeRegion *fr = &map->segs[idx].free_region;
		pm_human_size(fr->start_bytes, startbuf, sizeof startbuf);
		pm_human_size(fr->size_bytes, sizebuf, sizeof sizebuf);
		markup = g_markup_printf_escaped(
		    pm_tr("<b>Wolna przestrzeń (nieprzydzielona)</b>\n"
		    "Obszar: %s\nRozmiar: %s\nPoczątek: %s (LBA %llu)\n"
		    "Sektory: %llu\n<i>Kliknij i użyj „Utwórz”, aby utworzyć partycję.</i>"),
		    map->segs[idx].parent_id[0] ? map->segs[idx].parent_id : pm_tr("poziom dysku"),
		    sizebuf, startbuf, (unsigned long long)fr->start_lba,
		    (unsigned long long)fr->size_lba);
		gtk_tooltip_set_markup(tooltip, markup);
		g_free(markup);
		return TRUE;
	}
	p = map->segs[idx].part;
	if (p->start_known)
		pm_size_details(p->start, p->sector_size, startbuf, sizeof startbuf);
	else
		snprintf(startbuf, sizeof startbuf, "%s", pm_tr("nieznany"));
	pm_tr_buffer(startbuf, sizeof startbuf);
	if (p->size_known)
		pm_size_details(p->size, p->sector_size, sizebuf, sizeof sizebuf);
	else
		snprintf(sizebuf, sizeof sizebuf, "%s", pm_tr("nieznany"));
	pm_tr_buffer(sizebuf, sizeof sizebuf);
	snprintf(cat, sizeof cat, "%s", pm_part_category(p));
	markup = g_markup_printf_escaped(
	    pm_tr("<b>%s</b>\nTyp: %s\nKategoria: %s\nSystem plików: %s\n"
	    "Rozmiar: %s\nPoczątek: %s\nPunkt montowania: %s\nPoziom: %s"),
	    p->id, p->type[0] ? pm_tr(p->type) : "—", pm_tr(cat),
	    p->fs[0] ? p->fs : "—", sizebuf, startbuf,
	    p->mount[0] ? p->mount : "—",
	    p->kind == PM_KIND_LABEL ? pm_tr("partycja disklabel") :
	    p->kind == PM_KIND_LOGICAL ? pm_tr("partycja logiczna EBR") :
	    pm_tr("partycja GPT/MBR"));
	gtk_tooltip_set_markup(tooltip, markup);
	g_free(markup);
	return TRUE;
}

PmMap *
pm_map_new(void)
{
	PmMap *map = g_new0(PmMap, 1);

	map->widget = gtk_drawing_area_new();
	gtk_widget_set_size_request(map->widget, 320, 110);
	gtk_widget_set_hexpand(map->widget, TRUE);
	gtk_widget_add_events(map->widget, GDK_BUTTON_PRESS_MASK);
	gtk_widget_set_has_tooltip(map->widget, TRUE);
	g_signal_connect(map->widget, "draw", G_CALLBACK(on_draw), map);
	g_signal_connect(map->widget, "button-press-event",
	    G_CALLBACK(on_button_press), map);
	g_signal_connect(map->widget, "query-tooltip",
	    G_CALLBACK(on_query_tooltip), map);
	g_object_set_data_full(G_OBJECT(map->widget), "pm-map", map, g_free);
	return map;
}

GtkWidget *
pm_map_widget(PmMap *map)
{
	return map != NULL ? map->widget : NULL;
}

void
pm_map_set_disk(PmMap *map, const PmDisk *disk)
{
	if (map == NULL)
		return;
	map->disk = disk;
	if (map->widget != NULL) {
		size_t i;
		int rows = 0;

		if (disk != NULL) {
			for (i = 0; i < disk->part_count; i++) {
				const PmPartition *p = &disk->parts[i];

				if ((p->child_count > 0 || p->has_label ||
				    pm_is_mbr_extended(p)) && p->start_known &&
				    p->size_known)
					rows++;
			}
		}
		gtk_widget_set_size_request(map->widget, 320,
		    rows > 0 ? 76 + (int)MAP_CHILD_ROW * rows : 110);
	}
	map->nsegs = 0;
	map->selected[0] = '\0';
	if (map->widget != NULL)
		gtk_widget_queue_draw(map->widget);
}

void
pm_map_set_selected(PmMap *map, const char *id)
{
	if (map == NULL)
		return;
	snprintf(map->selected, sizeof map->selected, "%s", id != NULL ? id : "");
	if (map->widget != NULL)
		gtk_widget_queue_draw(map->widget);
}

void
pm_map_set_select_cb(PmMap *map, PmMapSelectFunc cb, gpointer user)
{
	if (map == NULL)
		return;
	map->on_select = cb;
	map->user = user;
}

int
pm_map_segment_count(const PmMap *map)
{
	return map != NULL ? map->nsegs : 0;
}

int
pm_map_draw_count(const PmMap *map)
{
	return map != NULL ? map->draw_count : 0;
}

int
pm_map_proportional(const PmMap *map)
{
	return map != NULL ? map->proportional : 0;
}

int
pm_map_simulate_click(PmMap *map, int index)
{
	if (map == NULL || index < 0 || index >= map->nsegs)
		return 0;
	if (map->on_select != NULL)
		map->on_select(map->segs[index].is_free ?
		    map->segs[index].id : map->segs[index].part->id, map->user);
	return 1;
}

int
pm_map_get_selected_free(const PmMap *map, PmFreeRegion *out_region,
    char *parent_id, size_t parent_len)
{
	int i;

	if (map == NULL || map->selected[0] == '\0')
		return -1;
	for (i = 0; i < map->nsegs; i++) {
		if (map->segs[i].is_free &&
		    strcmp(map->segs[i].id, map->selected) == 0) {
			if (out_region != NULL)
				*out_region = map->segs[i].free_region;
			if (parent_id != NULL && parent_len > 0)
				snprintf(parent_id, parent_len, "%s", map->segs[i].parent_id);
			return 0;
		}
	}
	return -1;
}
