/* Geometry and hit testing; all writes below are to a private regular image. */
#include "../src/gui_map.c"
#include "pm_detect.h"
#include "pm_image.h"
#include "pm_ops.h"
#include <assert.h>
#include <unistd.h>

static void
select_free(const char *id, gpointer data)
{
	PmMap *map = data;
	pm_map_set_selected(map, id);
}

static void
check_map(PmMap *map, const PmDisk *disk, const char *png)
{
	cairo_surface_t *surface;
	cairo_t *cr;
	int minw, height, i, j, free_count = 0, expected_free;
	size_t parts = 0, pi;
	PmFreeRegion regs[256];
	double scale = 968.0 / (double)disk->size;

	pm_map_set_disk(map, disk);
	assert(map->nsegs == 0 && map->selected[0] == '\0');
	gtk_widget_get_size_request(map->widget, &minw, &height);
	surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1000, height);
	cr = cairo_create(surface);
	cairo_set_source_rgb(cr, 0.12, 0.14, 0.18);
	cairo_paint(cr);
	draw_absolute(map, cr, 1000, height);
	assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS);
	expected_free = pm_disk_free_regions(disk, regs, 256, NULL, 0);
	assert(expected_free >= 0);
	for (pi = 0; pi < disk->part_count; pi++) {
		const PmPartition *p = &disk->parts[pi];
		if (p->child_count > 0 || p->has_label || pm_is_mbr_extended(p)) {
			int n = pm_partition_free_regions(disk, p, regs, 256, NULL, 0);
			assert(n >= 0);
			expected_free += n;
		}
	}
	for (i = 0; i < map->nsegs; i++) {
		const PmMapSeg *seg = &map->segs[i];
		uint64_t start = seg->is_free ? seg->free_region.start_bytes : seg->part->start;
		uint64_t size = seg->is_free ? seg->free_region.size_bytes : seg->part->size;
		assert(fabs(seg->x - (16.0 + (double)start * scale)) < 0.00001);
		assert(fabs(seg->w - (double)size * scale) < 0.00001);
		assert(seg->y + seg->h <= height - MAP_RULER);
		assert(hit_test(map, seg->x + seg->w / 2, seg->y + seg->h / 2) == i);
		if (seg->w < 1.0)
			assert(hit_test(map, round(seg->x + seg->w / 2),
			    seg->y + seg->h / 2) == i);
		for (j = 0; j < i; j++) {
			const PmMapSeg *other = &map->segs[j];
			if (seg->y == other->y)
				assert(seg->x + seg->w <= other->x + 0.00001 ||
				    other->x + other->w <= seg->x + 0.00001);
		}
		if (seg->is_free) {
			PmFreeRegion selected;
			char parent[PM_NAME_LEN];
			free_count++;
			assert(pm_map_simulate_click(map, i));
			assert(pm_map_get_selected_free(map, &selected, parent, sizeof parent) == 0);
			assert(selected.start_lba == seg->free_region.start_lba);
			assert(selected.size_lba == seg->free_region.size_lba);
			assert(strcmp(parent, seg->parent_id) == 0);
			printf("FREE %s %llu+%llu depth=%d\n", parent,
			    (unsigned long long)selected.start_lba,
			    (unsigned long long)selected.size_lba, seg->depth);
		} else {
			parts++;
			assert(seg->depth == (seg->part->kind == PM_KIND_LABEL ||
			    seg->part->kind == PM_KIND_LOGICAL ? 1 : 0));
			printf("PART %s depth=%d\n", seg->id, seg->depth);
		}
	}
	assert(parts == pm_partition_total(disk));
	assert(free_count == expected_free);
	if (png != NULL)
		assert(cairo_surface_write_to_png(surface, png) == CAIRO_STATUS_SUCCESS);
	cairo_destroy(cr);
	cairo_surface_destroy(surface);
	printf("MAP PASS %s partitions=%zu free=%d height=%d\n", disk->name, parts, free_count, height);
}

static void
add_part(PmPartition *p, const char *id, uint64_t start, uint64_t size)
{
	snprintf(p->id, sizeof p->id, "%s", id);
	p->sector_size = 512;
	p->start_known = p->size_known = 1;
	p->start = start * 1048576;
	p->size = size * 1048576;
}

int
main(int argc, char **argv)
{
	PmMap *map;
	PmDisk d = {0};
	PmDiskList list;
	PmPartition *p;
	char err[512] = "", path[] = "/tmp/pm-map-XXXXXX";
	int fd, i;

	gtk_init(&argc, &argv);
	map = pm_map_new();
	g_object_ref_sink(map->widget);
	pm_map_set_select_cb(map, select_free, map);
	pm_disklist_init(&list);
	if (argc == 2) {
		if (strcmp(argv[1], "--sd1") == 0)
			assert(pm_detect_device("sd1", &list, err, sizeof err) > 0);
		else
			assert(pm_image_load(argv[1], &list, err, sizeof err) == 0);
		assert(list.count == 1 && list.disks[0].part_count > 0);
		check_map(map, &list.disks[0], "tests/out/map-read.png");
		pm_map_set_disk(map, NULL);
		pm_disklist_clear(&list);
		g_object_unref(map->widget);
		return 0;
	}
	snprintf(d.name, sizeof d.name, "map-fixture");
	d.scheme = PM_SCHEME_MBR;
	d.sector_size = 512;
	d.size = 256 * 1048576ULL;
	d.size_known = 1;
	pm_disk_finalize_geometry(&d);
	p = pm_disk_add_part(&d, PM_KIND_MBR);
	add_part(p, "MBR 0", 32, 96); p->index = 0; p->mbr_type = 0x0f;
	for (i = 0; i < 4; i++) {
		char id[32];
		PmPartition *c = pm_part_add_child(p, PM_KIND_LOGICAL);
		snprintf(id, sizeof id, "MBR %d", 4 + i);
		add_part(c, id, 34 + 20 * (uint64_t)i, 12);
		c->index = (uint64_t)(4 + i); c->mbr_type = 0x83;
	}
	p = pm_disk_add_part(&d, PM_KIND_MBR);
	add_part(p, "MBR 2", 144, 96); p->index = 2; p->mbr_type = 0xa6; p->has_label = 1;
	for (i = 0; i < 3; i++) {
		char id[2] = { "abd"[i], '\0' };
		PmPartition *c = pm_part_add_child(p, PM_KIND_LABEL);
		add_part(c, id, 146 + 24 * (uint64_t)i, 16);
		c->index = (uint64_t)id[0];
		snprintf(c->fs, sizeof c->fs, "ffs");
	}
	/* Subpixel partition must keep its true width and remain hit-testable. */
	p = pm_disk_add_part(&d, PM_KIND_MBR);
	add_part(p, "MBR 1", 2, 1); p->index = 1; p->mbr_type = 0x83; p->size = 512;
	assert(pm_disk_validate(&d, err, sizeof err) == 0);
	check_map(map, &d, "tests/out/map-fixture.png");
	fd = mkstemp(path);
	assert(fd >= 0 && ftruncate(fd, (off_t)d.size) == 0);
	close(fd);
	assert(pm_image_write(path, &d, err, sizeof err) == 0);
	assert(pm_image_load(path, &list, err, sizeof err) == 0);
	check_map(map, &list.disks[0], NULL);
	pm_disklist_clear(&list);
	for (i = 0; i < 5; i++) {
		PmOperation op = {0};
		op.level = i == 0 || i == 2 ? PM_KIND_LOGICAL : PM_KIND_LABEL;
		snprintf(op.target_id, sizeof op.target_id, "%s", i == 0 || i == 2 ? "MBR 4" : "b");
		op.kind = i < 2 ? PM_OP_RESIZE : i < 4 ? PM_OP_MOVE : PM_OP_DELETE;
		op.start_lba = i == 3 ? 169 * 2048ULL + 1 :
		    (i == 0 ? 34 : i == 2 ? 36 : 170) * 2048ULL;
		op.size_lba = (i == 0 ? 8 : 20) * 2048ULL;
		if (pm_op_apply_model(&d, &op, err, sizeof err) != 0) {
			fprintf(stderr, "operation %d: %s\n", i, err);
			abort();
		}
		check_map(map, &d, NULL);
		assert(pm_image_write(path, &d, err, sizeof err) == 0);
		assert(pm_image_load(path, &list, err, sizeof err) == 0);
		check_map(map, &list.disks[0], NULL);
		pm_disklist_clear(&list);
	}
	pm_map_set_disk(map, NULL);
	assert(map->nsegs == 0);
	pm_disk_free(&d);
	unlink(path);
	g_object_unref(map->widget);
	puts("GUI MAP TEST PASS");
	return 0;
}
