/*
 * test_detect.c - testy warstwy wykrywania.
 *
 * Sprawdza dane demonstracyjne, listę dozwolonych poleceń oraz rzeczywiste
 * wykrywanie na bieżącym systemie. Test rzeczywisty nie wymaga uprawnień
 * administratora i nie modyfikuje dysków.
 */
#include "pm_detect.h"
#include "pm_model.h"
#include "pm_priv.h"

#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks;
static int failures;

#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,	\
		    #cond);						\
	}								\
} while (0)

static PmDisk *
find_disk(PmDiskList *list, const char *name)
{
	return pm_disklist_find(list, name);
}

static void
check_command_guard(void)
{
	char *disklabel_ok[] = { "/sbin/disklabel", "sd0", NULL };
	char *disklabel_h[] = { "/sbin/disklabel", "-h", "sd0", NULL };
	char *disklabel_w[] = { "/sbin/disklabel", "-w", "sd0", NULL };
	char *disklabel_e[] = { "/sbin/disklabel", "-e", "sd0", NULL };
	char *disklabel_E[] = { "/sbin/disklabel", "-E", "sd0", NULL };
	char *disklabel_R[] = { "/sbin/disklabel", "-R", "sd0", "proto", NULL };
	char *fdisk_ok[] = { "/sbin/fdisk", "sd0", NULL };
	char *fdisk_v[] = { "/sbin/fdisk", "-v", "sd0", NULL };
	char *fdisk_i[] = { "/sbin/fdisk", "-i", "sd0", NULL };
	char *fdisk_e[] = { "/sbin/fdisk", "-e", "sd0", NULL };
	char *fdisk_u[] = { "/sbin/fdisk", "-u", "sd0", NULL };
	char *fdisk_g[] = { "/sbin/fdisk", "-g", "sd0", NULL };
	char *fdisk_A[] = { "/sbin/fdisk", "-A", "sd0", NULL };
	char *dmesg_ok[] = { "/sbin/dmesg", NULL };
	char *dmesg_extra[] = { "/sbin/dmesg", "-a", NULL };
	char *shell[] = { "/bin/sh", "-c", "rm -rf /", NULL };
	char *newfs[] = { "/sbin/newfs", "sd0a", NULL };
	char *wrong_argv0[] = { "disklabel", "sd0", NULL };
	char *inject[] = { "/sbin/disklabel", "sd0;rm", NULL };
	char *sysctl_ok[] = { "/sbin/sysctl", "-n", "hw.disknames", NULL };
	char *sysctl_write[] = { "/sbin/sysctl", "kern.hostname=evil", NULL };
	char *sysctl_other[] = { "/sbin/sysctl", "-n", "kern.hostname", NULL };
	char *sysctl_extra[] = { "/sbin/sysctl", "-n", "hw.disknames", "extra", NULL };
	char *sysctl_bare[] = { "/sbin/sysctl", "hw.disknames", NULL };

	CHECK(pm_command_allowed("/sbin/disklabel", disklabel_ok) == 1);
	CHECK(pm_command_allowed("/sbin/disklabel", disklabel_h) == 1);
	CHECK(pm_command_allowed("/sbin/disklabel", disklabel_w) == 0);
	CHECK(pm_command_allowed("/sbin/disklabel", disklabel_e) == 0);
	CHECK(pm_command_allowed("/sbin/disklabel", disklabel_E) == 0);
	CHECK(pm_command_allowed("/sbin/disklabel", disklabel_R) == 0);
	CHECK(pm_command_allowed("/sbin/fdisk", fdisk_ok) == 1);
	CHECK(pm_command_allowed("/sbin/fdisk", fdisk_v) == 1);
	CHECK(pm_command_allowed("/sbin/fdisk", fdisk_i) == 0);
	CHECK(pm_command_allowed("/sbin/fdisk", fdisk_e) == 0);
	CHECK(pm_command_allowed("/sbin/fdisk", fdisk_u) == 0);
	CHECK(pm_command_allowed("/sbin/fdisk", fdisk_g) == 0);
	CHECK(pm_command_allowed("/sbin/fdisk", fdisk_A) == 0);
	CHECK(pm_command_allowed("/sbin/dmesg", dmesg_ok) == 1);
	CHECK(pm_command_allowed("/sbin/dmesg", dmesg_extra) == 0);
	CHECK(pm_command_allowed("/bin/sh", shell) == 0);
	CHECK(pm_command_allowed("/sbin/newfs", newfs) == 0);
	CHECK(pm_command_allowed("/sbin/disklabel", wrong_argv0) == 0);
	CHECK(pm_command_allowed("/sbin/disklabel", inject) == 0);
	CHECK(pm_command_allowed("/sbin/sysctl", sysctl_ok) == 1);
	CHECK(pm_command_allowed("/sbin/sysctl", sysctl_write) == 0);
	CHECK(pm_command_allowed("/sbin/sysctl", sysctl_other) == 0);
	CHECK(pm_command_allowed("/sbin/sysctl", sysctl_extra) == 0);
	CHECK(pm_command_allowed("/sbin/sysctl", sysctl_bare) == 0);
}

static void
check_demo(void)
{
	PmDiskList list;
	PmDisk *sd0, *sd1, *cd0;
	int count;

	pm_disklist_init(&list);
	count = pm_detect_demo(&list);
	CHECK(count == 3);
	CHECK(list.count == 3);
	sd0 = find_disk(&list, "sd0");
	sd1 = find_disk(&list, "sd1");
	cd0 = find_disk(&list, "cd0");
	CHECK(sd0 != NULL);
	CHECK(sd1 != NULL);
	CHECK(cd0 != NULL);
	if (sd0 != NULL) {
		char err[PM_NOTE_LEN];

		CHECK(sd0->scheme == PM_SCHEME_GPT);
		CHECK(sd0->size_known == 1);
		CHECK(sd0->part_count == 2);
		CHECK(sd0->part_count >= 1 && sd0->parts[0].child_count == 0);
		CHECK(sd0->part_count >= 2 && sd0->parts[1].child_count == 10);
		CHECK(sd0->part_count >= 2 && sd0->parts[1].has_label == 1);
		CHECK(pm_partition_total(sd0) == 12);
		CHECK(pm_disk_validate(sd0, err, sizeof err) == 0);
	}
	if (sd1 != NULL) {
		char err[PM_NOTE_LEN];

		CHECK(sd1->scheme == PM_SCHEME_MBR);
		CHECK(sd1->part_count == 2);
		CHECK(sd1->part_count >= 2 && sd1->parts[1].bootable == 1);
		CHECK(sd1->part_count >= 2 && sd1->parts[1].child_count == 2);
		CHECK(pm_disk_validate(sd1, err, sizeof err) == 0);
	}
	if (cd0 != NULL) {
		CHECK(cd0->scheme == PM_SCHEME_NONE);
		CHECK(cd0->part_count == 1);
		CHECK(cd0->part_count >= 1 &&
		    strcmp(cd0->parts[0].fs, "cd9660") == 0);
	}
	pm_disklist_clear(&list);
	CHECK(list.count == 0);
}

static void
check_real(void)
{
	PmDiskList list;
	char err[PM_NOTE_LEN] = "";
	int count;
	size_t i;

	pm_disklist_init(&list);
	count = pm_detect_real(&list, err, sizeof err);
	printf("real: dyski=%d err=\"%s\"\n", count, err);
	printf("real: note=\"%s\"\n", list.note);
	CHECK(count >= 0);
	for (i = 0; i < list.count; i++) {
		PmDisk *d = &list.disks[i];
		char size[64];
		size_t j, k;

		pm_human_size(d->size, size, sizeof size);
		printf("real: %s model=\"%s\" bus=\"%s\" size=%s (%s) "
		    "scheme=%s disklabel=%d partycje=%zu\n",
		    d->name, d->model, d->bus, size,
		    d->size_known ? "znany" : "nieznany",
		    pm_scheme_name(d->scheme), d->has_disklabel,
		    pm_partition_total(d));
		printf("real:   note=\"%s\"\n", d->note);
		for (j = 0; j < d->part_count; j++) {
			const PmPartition *p = &d->parts[j];

			printf("real:   part %s (%s, fs=%s, mount=%s)\n",
			    p->id, pm_kind_name(p->kind),
			    p->fs[0] ? p->fs : "—",
			    p->mount[0] ? p->mount : "—");
			if (p->has_label || p->child_count > 0)
				CHECK(p->mount[0] == '\0');
			for (k = 0; k < p->child_count; k++) {
				const PmPartition *c = &p->children[k];

				printf("real:     child %s (%s, fs=%s, mount=%s)\n",
				    c->id, pm_kind_name(c->kind),
				    c->fs[0] ? c->fs : "—",
				    c->mount[0] ? c->mount : "—");
			}
		}
	}
	/* Zgodność z getmntinfo(3) dla dysków z odczytaną tablicą partycji. */
	{
		struct statfs *mnt = NULL;
		int mc = getmntinfo(&mnt, MNT_NOWAIT), mi;

		for (mi = 0; mi < mc; mi++) {
			char dname[PM_NAME_LEN], letter[4];
			PmDisk *d;
			size_t j, k;

			if (strncmp(mnt[mi].f_mntfromname, "/dev/", 5) != 0)
				continue;
			if (pm_dev_to_disk(mnt[mi].f_mntfromname, dname,
			    sizeof dname, letter, sizeof letter) != 0 ||
			    letter[0] == '\0')
				continue;
			d = find_disk(&list, dname);
			if (d == NULL || d->part_count == 0)
				continue;
			for (j = 0; j < d->part_count; j++) {
				const PmPartition *p = &d->parts[j];

				if (!p->has_label && p->child_count == 0 &&
				    pm_partition_device_letter(p) == letter[0])
					CHECK(strstr(p->mount,
					    mnt[mi].f_mntonname) != NULL);
				for (k = 0; k < p->child_count; k++) {
					const PmPartition *c = &p->children[k];

					if (pm_partition_device_letter(c) == letter[0])
						CHECK(strstr(c->mount,
						    mnt[mi].f_mntonname) != NULL);
				}
			}
		}
	}
	pm_disklist_clear(&list);
}

static void
check_real_under_pledge(void)
{
#ifdef __OpenBSD__
	pid_t pid;
	int status = 0;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		PmDiskList list;
		char err[PM_NOTE_LEN] = "";
		int count;

		if (pledge("stdio rpath unix proc exec prot_exec disklabel",
		    NULL) == -1)
			_exit(2);
		pm_disklist_init(&list);
		count = pm_detect_real(&list, err, sizeof err);
		pm_disklist_clear(&list);
		_exit(count >= 1 ? 0 : 3);
	}
	if (pid > 0) {
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
#endif
}

static void
check_helper_errors(void)
{
	PmDisk disk;
	char err[PM_NOTE_LEN] = "";

	memset(&disk, 0, sizeof disk);
	strlcpy(disk.name, "sd0", sizeof disk.name);
	disk.sector_size = 512;
	if (pm_priv_read("sd0", &disk, err, sizeof err) != 0) {
		CHECK(err[0] != '\0');
		CHECK(strstr(err, "@@") == NULL);
		CHECK(strstr(err, "PM_PRIV_HELPER") == NULL);
		printf("helper: err=\"%s\"\n", err);
	} else {
		CHECK(1);
		printf("helper: odczyt uprzywilejowany działa\n");
	}
	pm_disk_free(&disk);
}

int
main(void)
{
	check_command_guard();
	check_demo();
	check_real();
	check_real_under_pledge();
	check_helper_errors();

	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_DETECT FAIL\n");
		return 1;
	}
	printf("TEST_DETECT PASS\n");
	return 0;
}
