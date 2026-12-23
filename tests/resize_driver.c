
#include "pm_image.h"
#include "pm_ops.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static PmPartition *target(PmDisk *d)
{
	if (d->part_count == 0) return NULL;
	return d->parts[0].child_count ? &d->parts[0].children[0] : &d->parts[0];
}

int main(int argc, char **argv)
{
	PmDisk disk, out;
	PmDiskList list;
	PmPartition *p, *outer;
	PmPlan plan;
	PmOperation op;
	PmBackendCaps caps;
	char err[512] = "";
	int fd, rc = -1, nested;
	struct stat st;
	const uint64_t mib = 1048576;

	memset(&disk, 0, sizeof disk); memset(&out, 0, sizeof out);
	if (argc < 4) return 2;
	if (strcmp(argv[1], "init") == 0) {
		if (argc != 5 || argv[2][0] != '/') return 2;
		fd = open(argv[2], O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd < 0) return 2;
		rc = ftruncate(fd, 128 * mib); close(fd);
		if (rc != 0 || pm_image_init(argv[2], strstr(argv[3], "gpt") ?
		    PM_SCHEME_GPT : PM_SCHEME_MBR, &disk, err, sizeof err) != 0) goto done;
		nested = strstr(argv[3], "nested") != NULL;
		outer = pm_disk_add_part(&disk, disk.scheme == PM_SCHEME_GPT ? PM_KIND_GPT : PM_KIND_MBR);
		if (!outer) goto done;
		outer->index = disk.scheme == PM_SCHEME_GPT ? 1 : 0;
		snprintf(outer->id, sizeof outer->id, "%s %llu", disk.scheme == PM_SCHEME_GPT ? "GPT" : "MBR", (unsigned long long)outer->index);
		snprintf(outer->type, sizeof outer->type, "%s", nested ? "OpenBSD" : "Linux filesystem");
		outer->start = mib; outer->size = (nested ? 96 : 48) * mib;
		outer->sector_size = 512; outer->start_known = outer->size_known = 1;
		outer->has_label = nested;
		p = outer;
		if (nested) {
			p = pm_part_add_child(outer, PM_KIND_LABEL);
			if (!p) goto done;
			snprintf(p->id, sizeof p->id, "a"); p->index = 0;
			p->start = 2 * mib; p->size = 48 * mib;
			p->sector_size = 512; p->start_known = p->size_known = 1;
			snprintf(p->type, sizeof p->type, "disklabel");
		}
		/* makefs uses one cylinder group for this small FFS fixture.
		 * growfs needs complete new groups: 32 -> 64 MiB is valid,
		 * whereas its rounding rejects the former 48 -> 64 MiB case. */
		if (strcmp(argv[4], "ffs") == 0) p->size = 32 * mib;
		if (strcmp(argv[4], "empty") != 0) snprintf(p->fs, sizeof p->fs, "%s", argv[4]);
		if (pm_image_write(argv[2], &disk, err, sizeof err) != 0) goto done;
		if (p->fs[0] && pm_image_format_partition(argv[2], p, p->fs, err, sizeof err) != 0) goto done;
		rc = pm_image_write(argv[2], &disk, err, sizeof err);
	} else {
		if (lstat(argv[2], &st) != 0 || !S_ISREG(st.st_mode)) return 2;
		pm_disklist_init(&list);
		if (pm_image_load(argv[2], &list, err, sizeof err) != 0 || list.count != 1) goto done;
		if (pm_disk_clone(&disk, &list.disks[0]) != 0) { pm_disklist_clear(&list); goto done; }
		pm_disklist_clear(&list); p = target(&disk); if (!p) goto done;
		if (strcmp(argv[1], "info") == 0) {
			printf("%llu %llu %s\n", (unsigned long long)p->start,
			    (unsigned long long)p->size, p->fs[0] ? p->fs : "unknown"); rc = 0; goto done;
		}
		if (strcmp(argv[1], "block") == 0) {
			uint64_t end = p->start + p->size;
			int child = disk.parts[0].child_count != 0;
			PmPartition *q = child ? pm_part_add_child(&disk.parts[0], PM_KIND_LABEL) :
			    pm_disk_add_part(&disk, disk.scheme == PM_SCHEME_GPT ? PM_KIND_GPT : PM_KIND_MBR);
			if (!q) goto done;
			q->start_known = q->size_known = 1; q->start = end; q->size = 8 * mib; q->sector_size = 512;
			q->index = child ? 1 : disk.scheme == PM_SCHEME_GPT ? 2 : 1;
			snprintf(q->id, sizeof q->id, "%s", child ? "b" : disk.scheme == PM_SCHEME_GPT ? "GPT 2" : "MBR 1");
			snprintf(q->type, sizeof q->type, "%s", child ? "disklabel" : "Linux filesystem");
			rc = pm_image_write(argv[2], &disk, err, sizeof err); goto done;
		}
		memset(&op, 0, sizeof op); op.kind = PM_OP_RESIZE;
		snprintf(op.target_id, sizeof op.target_id, "%s", p->id);
		op.start_lba = p->start / 512;
		op.size_lba = strtoull(argv[3], NULL, 10) * (mib / 512);
		if (argc > 4) {
			if (strcmp(argv[4], "mounted") == 0) snprintf(p->mount, sizeof p->mount, "/test");
			if (strcmp(argv[4], "move") == 0) op.start_lba += 2048;
			if (strcmp(argv[4], "unsupported") == 0) snprintf(p->fs, sizeof p->fs, "btrfs");
			if (strcmp(argv[4], "swap-spoof") == 0) snprintf(p->fs, sizeof p->fs, "swap");
			if (strcmp(argv[4], "ambiguous") == 0) snprintf(p->fs, sizeof p->fs, "ext2fs");
			if (strcmp(argv[4], "growfs") == 0) op.grow_fs = 1;
			if (strcmp(argv[4], "overflow") == 0) op.size_lba = UINT64_MAX;
			if (strcmp(argv[4], "stale") == 0) p->size -= mib;
		}
		pm_plan_init(&plan); pm_plan_add(&plan, &op, err, sizeof err);
		pm_backend_caps_probe(&caps); caps.image_backend = 1;
		if (pm_plan_validate(&disk, &plan, &caps, err, sizeof err) != 0) goto done;
		rc = pm_plan_execute_image(argv[2], &disk, &plan, &out, err, sizeof err);
	}
 done:
	if (rc != 0) fprintf(stderr, "RESIZE TEST: %s\n", err);
	pm_disk_free(&disk); pm_disk_free(&out); return rc == 0 ? 0 : 1;
}
