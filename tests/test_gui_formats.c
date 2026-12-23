/* Actual CREATE dialog and async APPLY on disposable regular files only. */
#include "../src/gui_app.c"
#include <assert.h>

struct format_case {
	const char *purpose, *type, *fs;
	int mib;
};

static gboolean
fill_dialog(gpointer data)
{
	struct format_case *c = data;
	GList *windows = gtk_window_list_toplevels(), *w;

	for (w = windows; w; w = w->next) {
		GtkDialog *dialog;
		GList *children;
		GtkGrid *grid;

		if (!GTK_IS_DIALOG(w->data) || !gtk_widget_get_visible(w->data))
			continue;
		dialog = GTK_DIALOG(w->data);
		children = gtk_container_get_children(GTK_CONTAINER(
		    gtk_dialog_get_content_area(dialog)));
		grid = GTK_GRID(children->data);
		if (!g_strcmp0(gtk_window_get_title(w->data), "Formatowanie partycji")) {
			GtkComboBox *fs = GTK_COMBO_BOX(gtk_grid_get_child_at(grid, 1, 1));

			if (*c->fs)
				assert(gtk_combo_box_set_active_id(fs, c->fs));
			else if (gtk_combo_box_get_active(fs) < 0)
				assert(strstr(gtk_label_get_text(GTK_LABEL(
				    gtk_grid_get_child_at(grid, 0, 3))), "GPT"));
			g_list_free(children);
			gtk_dialog_response(dialog, GTK_RESPONSE_CANCEL);
			break;
		}
		assert(!g_strcmp0(gtk_window_get_title(w->data), "Nowa partycja"));
#define FIELD(row) gtk_grid_get_child_at(grid, 1, row)
		assert(gtk_combo_box_set_active_id(GTK_COMBO_BOX(FIELD(0)), c->purpose));
		if (!strcmp(c->purpose, "freebsd") || !strcmp(c->purpose, "netbsd") ||
		    !strcmp(c->purpose, "macos")) {
			assert(!g_strcmp0(gtk_combo_box_get_active_id(
			    GTK_COMBO_BOX(FIELD(2))), c->type));
			assert(!gtk_combo_box_set_active_id(GTK_COMBO_BOX(FIELD(2)), "Linux swap"));
		}
		assert(gtk_combo_box_set_active_id(GTK_COMBO_BOX(FIELD(2)), c->type));
		assert(gtk_combo_box_set_active_id(GTK_COMBO_BOX(FIELD(3)), c->fs));
		if (!strcmp(c->fs, "xfs") || pm_fs_foreign_ufs(c->fs)) {
			gtk_spin_button_set_value(GTK_SPIN_BUTTON(FIELD(5)), 4);
			assert(!gtk_widget_get_sensitive(gtk_dialog_get_widget_for_response(
			    dialog, GTK_RESPONSE_OK)));
		}
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(FIELD(5)), c->mib);
		assert(gtk_widget_get_sensitive(gtk_dialog_get_widget_for_response(
		    dialog, GTK_RESPONSE_OK)));
		assert(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(
		    gtk_grid_get_child_at(grid, 0, 7))) == !!*c->fs);
#undef FIELD
		g_list_free(children);
		gtk_dialog_response(dialog, GTK_RESPONSE_OK);
		break;
	}
	assert(w);
	g_list_free(windows);
	return G_SOURCE_REMOVE;
}

int
main(int argc, char **argv)
{
	struct format_case cases[] = {
		{ "freebsd", "FreeBSD UFS", "ufs1", 64 },
		{ "freebsd", "FreeBSD UFS", "ufs2", 64 },
		{ "netbsd", "NetBSD FFS", "ffsv1", 64 },
		{ "netbsd", "NetBSD FFS", "ffsv2", 64 },
		{ "openbsd", "OpenBSD", "FFS1", 32 },
		{ "openbsd", "OpenBSD", "FFS2", 32 },
		{ "data", "FAT12", "FAT12", 4 },
		{ "data", "FAT16", "FAT16", 16 },
		{ "data", "FAT32", "FAT32", 64 },
		{ "windows", "Microsoft Basic Data", "NTFS", 32 },
		{ "windows", "Microsoft Basic Data", "exFAT", 32 },
		{ "windows", "Microsoft Basic Data", "udf", 32 },
		{ "macos", "Apple HFS+", "hfs", 32 },
		{ "macos", "Apple HFS+", "hfsplus", 32 },
		{ "linux", "Linux filesystem", "ext2", 32 },
		{ "linux", "Linux filesystem", "ext3", 32 },
		{ "linux", "Linux filesystem", "ext4", 32 },
		{ "linux", "Linux filesystem", "xfs", 384 },
		{ "linux", "Linux filesystem", "btrfs", 128 },
		{ "linux", "Linux filesystem", "f2fs", 128 },
		{ "linux", "Linux filesystem", "nilfs2", 256 },
		{ "linux", "Linux swap", "linux-swap", 32 },
		{ "freebsd", "FreeBSD UFS", "", 16 },
		{ "netbsd", "NetBSD FFS", "", 16 },
	};
	int gpt, failures = 0;
	size_t i;
	PmApp *app;

	gtk_init(&argc, &argv);
	setbuf(stdout, NULL);
	selftest_foreign_form(&failures);
	assert(!setenv("PM_SELFTEST_ASYNC", "1", 1));
	app = pm_app_new(PM_MODE_IMAGE, NULL);
	app->selftest = TRUE;
	gtk_widget_show_all(app->window);
	for (gpt = 0; gpt <= 1; gpt++) {
		for (i = 0; i < G_N_ELEMENTS(cases); i++) {
			struct format_case c = cases[i];
			char path[] = "tests/out/gui-fs.XXXXXXXX", err[512], det[32] = "";
			PmDisk disk, *result;
			PmPartition *part;
			int fd;

			if (!gpt && pm_fs_foreign_ufs(c.fs))
				continue;
			if (gpt && pm_fs_is_fat(c.fs))
				c.type = "Microsoft Basic Data";
			printf("%s %s %s ", gpt ? "GPT" : "MBR", c.type, c.fs);
			fd = mkstemp(path);
			assert(fd >= 0 && !ftruncate(fd, (c.mib + 4) * 1048576));
			close(fd);
			assert(!pm_image_init(path, gpt ? PM_SCHEME_GPT : PM_SCHEME_MBR,
			    &disk, err, sizeof err));
			pm_disk_free(&disk);
			strlcpy(app->image_path, path, sizeof app->image_path);
			pm_app_load_data(app);
			selftest_flush();
			g_idle_add(fill_dialog, &c);
			on_create_clicked(NULL, app);
			assert(app->plan.count == (pm_fs_is_ffs(c.fs) ? 3U : *c.fs ? 2U : 1U));
			if (*c.fs)
				assert(!strcmp(app->plan.ops[app->plan.count - 1].fs, c.fs));
			assert(!app_apply_plan(app, 0, 0));
			selftest_wait_apply(app);
			result = app_current_disk(app);
			assert(!app->apply_running && !app->plan.count && result->part_count == 1);
			part = result->parts;
			assert(!strcmp(part->type, c.type));
			if (pm_fs_is_ffs(c.fs)) {
				assert(part->child_count == 1);
				part = part->children;
				fd = open(path, O_RDONLY);
				assert(pm_ffs_version_fd(fd, part) == c.fs[3] - '0');
				close(fd);
			}
			if (pm_fs_is_fat(c.fs)) {
				char fat[5];
				fd = open(path, O_RDONLY);
				assert(pread(fd, fat, sizeof fat, part->start +
				    (!strcmp(c.fs, "FAT32") ? 82 : 54)) == sizeof fat);
				assert(!memcmp(fat, c.fs, sizeof fat));
				close(fd);
			}
			pm_image_probe_fs(path, part, det, sizeof det);
			printf("read=%s\n", det);
			if (*c.fs ? !pm_fs_matches(det, pm_fs_is_ffs(c.fs) ? "ffs" : c.fs) : !!*det)
				failures++;
			gtk_tree_view_expand_all(GTK_TREE_VIEW(app->part_view));
			app_select_part_by_id(app, part->id);
			g_idle_add(fill_dialog, &c);
			on_format_clicked(NULL, app);
			selftest_flush();
			assert(!app->plan.count);
			unlink(path);
		}
	}
	printf("GUI FORMAT failures=%d\n", failures);
	return failures != 0;
}

