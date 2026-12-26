#include "pm_ffs.h"
/*
 * ops.c - planowanie, walidacja i wykonywanie operacji (0.2).
 *
 * Warstwy są rozdzielone:
 *   - pm_op_apply_model()  : wyłącznie model w pamięci,
 *   - pm_plan_validate()   : symulacja kolejki + warunki backendu,
 *   - pm_plan_execute_image(): atomowy zapis obrazu i ponowny odczyt.
 *
 * Żadna nazwa dysku nie jest zaszyta w kodzie. Wszystkie decyzje wynikają
 * z modelu, geometrii, uprawnień i dostępności narzędzi.
 */
#include "pm_ops.h"
#include "pm_types.h"

#include "pm_image.h"
#include "pm_identity.h"

#include <sys/types.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Geometry only. Unknown/unused/none must pass a complete zero scan at
 * execution. ext shrinks require e2fsck/resize2fs before changing the end. */
static int
fs_can_shrink(const char *fs, int image_backend)
{
	if (fs == NULL)
		return 0;
	if (fs[0] == '\0' || strcmp(fs, "—") == 0 || strcmp(fs, "-") == 0)
		return 1; /* execution must prove the entire partition is zero */
	if (pm_fs_ext_ambiguous(fs))
		return 1; /* inferred disklabel type: zero-only proof, never shrink an unprobed FS */
	if ((strcasecmp(fs, "ext2") == 0 || strcasecmp(fs, "ext3") == 0 ||
	    strcasecmp(fs, "ext4") == 0) && pm_ext_resize_available())
		return 1;
	if (strcasecmp(fs, "NTFS") == 0 && pm_ntfs_resize_available())
		return 1;
	if (pm_fs_is_fat(fs) && strcasecmp(fs, "FAT12") != 0 &&
	    pm_fat_resize_available())
		return 1;
	if (strcasecmp(fs, "ffs") == 0 && pm_ffs_shrink_available())
		return 1;
	if (pm_fs_can_shrink_native(fs, image_backend) ||
	    pm_fs_can_shrink_offline(fs, image_backend))
		return 1;
	if (strcasecmp(fs, "unused") == 0 || strcasecmp(fs, "none") == 0 ||
	    strcasecmp(fs, "swap") == 0)
		return 1;
	return 0;
}

static int
find_part(PmDisk *disk, const char *id, PmPartition **part,
    PmPartition **parent)
{
	size_t i, j;

	*part = NULL;
	if (parent != NULL)
		*parent = NULL;
	for (i = 0; i < disk->part_count; i++) {
		if (strcmp(disk->parts[i].id, id) == 0) {
			*part = &disk->parts[i];
			return 0;
		}
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (strcmp(disk->parts[i].children[j].id, id) == 0) {
				*part = &disk->parts[i].children[j];
				if (parent != NULL)
					*parent = &disk->parts[i];
				return 0;
			}
		}
	}
	return -1;
}

static int
overlaps(uint64_t a_start, uint64_t a_size, uint64_t b_start, uint64_t b_size)
{
	uint64_t a_end, b_end;

	if (a_size == 0 || b_size == 0)
		return 0;
	a_end = a_start + a_size;
	b_end = b_start + b_size;
	if (a_end < a_start || b_end < b_start)
		return 1;
	return a_start < b_end && b_start < a_end;
}

static int
range_ok(uint64_t start, uint64_t size, uint64_t lower, uint64_t upper_excl)
{
	if (size == 0)
		return 0;
	if (start < lower)
		return 0;
	if (start > upper_excl || size > upper_excl - start)
		return 0;
	return 1;
}

static uint64_t
next_index(PmDisk *disk, PmKind kind)
{
	uint64_t idx;
	size_t i, j;
	int used;

	if (kind == PM_KIND_GPT) {
		uint64_t max = disk->gpt_entry_count != 0 ?
		    disk->gpt_entry_count : 128;

		for (idx = 1; idx <= max; idx++) {
			used = 0;
			for (i = 0; i < disk->part_count; i++) {
				if (disk->parts[i].kind == PM_KIND_GPT &&
				    disk->parts[i].index == idx)
					used = 1;
			}
			if (!used)
				return idx;
		}
		return 0;
	}
	if (kind == PM_KIND_MBR) {
		for (idx = 0; idx < 4; idx++) {
			used = 0;
			for (i = 0; i < disk->part_count; i++) {
				if (disk->parts[i].kind == PM_KIND_MBR &&
				    disk->parts[i].index == idx)
					used = 1;
			}
			if (!used)
				return idx;
		}
		return 0;
	}
	if (kind == PM_KIND_LOGICAL) {
		for (idx = 4; idx < 64; idx++) {
			used = 0;
			for (i = 0; i < disk->part_count; i++) {
				for (j = 0; j < disk->parts[i].child_count; j++) {
					if (disk->parts[i].children[j].kind == PM_KIND_LOGICAL &&
					    disk->parts[i].children[j].index == idx)
						used = 1;
				}
			}
			if (!used)
				return idx;
		}
		return 0;
	}
	for (idx = 0; idx < 16; idx++) {
		if (idx == 2)
			continue;
		used = 0;
		for (i = 0; i < disk->part_count; i++) {
			for (j = 0; j < disk->parts[i].child_count; j++) {
				const PmPartition *ch = &disk->parts[i].children[j];
				char ch_l = pm_label_letter(ch);

				if (ch->index == idx || ch_l == (char)('a' + idx))
					used = 1;
			}
		}
		if (!used)
			return idx;
	}
	return 0;
}

void
pm_plan_init(PmPlan *plan)
{
	if (plan != NULL)
		memset(plan, 0, sizeof *plan);
}

void
pm_plan_clear(PmPlan *plan)
{
	if (plan != NULL)
		memset(plan, 0, sizeof *plan);
}

int
pm_plan_add(PmPlan *plan, const PmOperation *op, char *err, size_t errlen)
{
	if (plan == NULL || op == NULL) {
		snprintf(err, errlen, "Nieprawidłowa operacja");
		return -1;
	}
	if (plan->count >= PM_MAX_OPS) {
		snprintf(err, errlen, "Kolejka może zawierać maksymalnie %d operacji",
		    PM_MAX_OPS);
		return -1;
	}
	plan->ops[plan->count++] = *op;
	return 0;
}

void
pm_backend_caps_probe(PmBackendCaps *caps)
{
	memset(caps, 0, sizeof *caps);
	caps->makefs_available = access("/usr/sbin/makefs", X_OK) == 0;
	caps->newfs_available = access("/sbin/newfs", X_OK) == 0;
	caps->newfs_msdos_available = access("/sbin/newfs_msdos", X_OK) == 0;
	caps->growfs_available = access("/sbin/growfs", X_OK) == 0;
}

static void
renumber_logicals(PmPartition *ext)
{
	size_t li, lj;

	for (li = 0; li < ext->child_count; li++) {
		for (lj = li + 1; lj < ext->child_count; lj++) {
			if (ext->children[lj].start < ext->children[li].start) {
				PmPartition tmp = ext->children[li];

				ext->children[li] = ext->children[lj];
				ext->children[lj] = tmp;
			}
		}
	}
	for (li = 0; li < ext->child_count; li++) {
		ext->children[li].index = 4 + li;
		snprintf(ext->children[li].id, sizeof ext->children[li].id,
		    "MBR %zu", 4 + li);
	}
}

int
pm_mbr_primary_count(const PmDisk *disk)
{
	size_t i;
	int n = 0;

	if (disk == NULL)
		return 0;
	for (i = 0; i < disk->part_count; i++)
		if (disk->parts[i].kind == PM_KIND_MBR)
			n++;
	return n;
}

static int
movable_part(const PmPartition *p)
{
	return p != NULL && p->start_known && p->size_known && p->size > 0 &&
	    !p->has_label && p->child_count == 0 &&
	    !pm_is_mbr_extended(p) && !pm_is_openbsd_container(p);
}

static int
fs_supports_grow(const PmPartition *p, const PmBackendCaps *caps)
{
	if (p == NULL || p->fs[0] == '\0' || caps == NULL)
		return 0;
	if (strcasecmp(p->fs, "ext2") == 0 || strcasecmp(p->fs, "ext3") == 0 ||
	    strcasecmp(p->fs, "ext4") == 0)
		return p->ext_resize_ready && pm_ext_resize_available();
	if (strcasecmp(p->fs, "NTFS") == 0)
		return p->fs_confirmed && pm_ntfs_resize_available();
	if (pm_fs_is_fat(p->fs))
		return pm_fat_resize_available();
	if (strcasecmp(p->fs, "ffs") == 0)
		return !caps->image_backend && caps->growfs_available &&
		    p->kind == PM_KIND_LABEL && pm_label_letter(p) != '\0' &&
		    p->ffs_size_bytes != 0 && p->ffs_group_bytes != 0;
	return pm_fs_can_grow(p->fs, caps->image_backend);
}

int
pm_op_is_left_resize(const PmDisk *disk, const PmOperation *op)
{
	PmPartition *p = NULL;
	uint64_t old_start, old_size;

	if (disk == NULL || op == NULL || op->kind != PM_OP_RESIZE ||
	    op->start_lba == 0)
		return 0;
	if (find_part((PmDisk *)disk, op->target_id, &p, NULL) != 0 ||
	    p == NULL || !p->start_known || !p->size_known)
		return 0;
	old_start = pm_partition_start_lba(p);
	old_size = pm_partition_size_lba(p);
	if (op->start_lba >= old_start || op->size_lba <= old_size)
		return 0;
	if (old_size > UINT64_MAX - old_start ||
	    op->size_lba > UINT64_MAX - op->start_lba)
		return 0;
	return op->start_lba + op->size_lba == old_start + old_size;
}

int
pm_plan_has_left_resize(const PmDisk *disk, const PmPlan *plan)
{
	size_t i;

	if (disk == NULL || plan == NULL)
		return 0;
	for (i = 0; i < plan->count; i++)
		if (pm_op_is_left_resize(disk, &plan->ops[i]))
			return 1;
	return 0;
}

int
pm_op_apply_model(PmDisk *disk, const PmOperation *op, char *err,
    size_t errlen)
{
	PmPartition *p = NULL, *parent = NULL;
	const PmPartitionType *type;
	uint64_t align, idx, resize_align, resize_min;
	uint32_t pss;
	size_t i;

	if (disk == NULL || op == NULL) {
		snprintf(err, errlen, "Brak modelu lub operacji");
		return -1;
	}
	align = pm_disk_alignment_lba(disk);
	switch (op->kind) {
	case PM_OP_INIT_TABLE:
		if (op->level != PM_KIND_GPT && op->level != PM_KIND_MBR) {
			snprintf(err, errlen,
			    "Nowa tablica musi mieć typ GPT albo MBR");
			return -1;
		}
		if (!disk->size_known || disk->size == 0) {
			snprintf(err, errlen,
			    "Nieznany rozmiar dysku — nie można utworzyć tablicy");
			return -1;
		}
		/*
		 * Inicjalizacja tablicy jest świadomą operacją niszczącą:
		 * usuwa cały dotychczasowy model partycji. Walidacja mountów
		 * wykonywana jest wcześniej (pm_plan_mount_conflict), więc
		 * nie może tu zniknąć zamontowany obszar bez ostrzeżenia.
		 */
		for (i = 0; i < disk->part_count; i++) {
			free(disk->parts[i].children);
			disk->parts[i].children = NULL;
			disk->parts[i].child_count = 0;
			disk->parts[i].child_cap = 0;
		}
		free(disk->parts);
		disk->parts = NULL;
		disk->part_count = 0;
		disk->part_cap = 0;
		disk->scheme = op->level == PM_KIND_GPT ? PM_SCHEME_GPT :
		    PM_SCHEME_MBR;
		disk->first_usable_lba = 0;
		disk->last_usable_lba = 0;
		disk->has_disklabel = 0;
		disk->label_offset = 0;
		disk->gpt_valid = 0;
		disk->gpt_entries_lba = 0;
		disk->gpt_backup_lba = 0;
		disk->gpt_entry_count = 0;
		disk->gpt_entry_size = 0;
		disk->gpt_disk_guid[0] = '\0';
		pm_disk_finalize_geometry(disk);
		return 0;

	case PM_OP_CREATE:
		if (op->size_lba == 0) {
			snprintf(err, errlen, "Rozmiar nowej partycji musi być > 0");
			return -1;
		}
		if (op->start_lba % align != 0 || op->size_lba % align != 0) {
			snprintf(err, errlen,
			    "Partycja musi być wyrównana do %llu sektorów "
			    "(1 MiB); start=%llu, rozmiar=%llu",
			    (unsigned long long)align,
			    (unsigned long long)op->start_lba,
			    (unsigned long long)op->size_lba);
			return -1;
		}
		if (op->level == PM_KIND_LABEL) {
			uint64_t lower, upper;

			if (op->parent_id[0] == '\0' ||
			    find_part(disk, op->parent_id, &parent, NULL) != 0 ||
			    parent == NULL) {
				snprintf(err, errlen,
				    "Nie znaleziono partycji nadrzędnej %s",
				    op->parent_id);
				return -1;
			}
			if (parent->kind != PM_KIND_GPT &&
			    parent->kind != PM_KIND_MBR) {
				snprintf(err, errlen,
				    "%s nie jest partycją GPT/MBR", parent->id);
				return -1;
			}
			if (!pm_is_openbsd_container(parent)) {
				snprintf(err, errlen,
				    "Partycja %s nie jest kontenerem OpenBSD",
				    parent->id);
				return -1;
			}
			if (!parent->start_known || !parent->size_known) {
				snprintf(err, errlen,
				    "Położenie partycji %s jest nieznane",
				    parent->id);
				return -1;
			}
			/* Obszar startowy kontenera (sektor startowy i disklabel
			 * pod bajtem 512) zostaje poza partycją, tak jak przy MOVE. */
			{
				uint32_t ss = disk->sector_size != 0 ?
				    disk->sector_size : 512;

				lower = pm_partition_start_lba(parent) +
				    (2 * PM_LABEL_SECTOR_BYTES + ss - 1) / ss;
			}
			upper = pm_partition_start_lba(parent) +
			    pm_partition_size_lba(parent);
			if (!range_ok(op->start_lba, op->size_lba, lower, upper)) {
				snprintf(err, errlen,
				    "Partycja disklabel wykracza poza %s lub "
				    "zajmuje jego obszar startowy",
				    parent->id);
				return -1;
			}
			for (i = 0; i < parent->child_count; i++) {
				if (overlaps(op->start_lba, op->size_lba,
				    pm_partition_start_lba(&parent->children[i]),
				    pm_partition_size_lba(&parent->children[i]))) {
					snprintf(err, errlen,
					    "Nowa partycja nakłada się na %s",
					    parent->children[i].id);
					return -1;
				}
			}
			idx = next_index(disk, PM_KIND_LABEL);
			if (idx == 0 && parent->child_count >= 15) {
				snprintf(err, errlen, "Brak wolnej litery disklabel");
				return -1;
			}
			p = pm_part_add_child(parent, PM_KIND_LABEL);
			if (p == NULL)
				return -1;
			snprintf(p->id, sizeof p->id, "%c", 'a' + (int)idx);
			snprintf(p->type, sizeof p->type, "disklabel");
			snprintf(p->fs, sizeof p->fs, "%s",
			    op->fs[0] != '\0' ? op->fs : "ffs");
			p->fs_confirmed = 0;
			p->index = idx;
			p->sector_size = disk->sector_size;
			p->start = op->start_lba * disk->sector_size;
			p->size = op->size_lba * disk->sector_size;
			p->start_known = 1;
			p->size_known = 1;
			parent->has_label = 1;
			return 0;
		}
		if (op->level == PM_KIND_LOGICAL) {
			uint64_t lower, upper;
			unsigned int mtype;

			if (disk->scheme != PM_SCHEME_MBR) {
				snprintf(err, errlen,
				    "Partycje logiczne wymagają tablicy MBR");
				return -1;
			}
			if (op->parent_id[0] == '\0' ||
			    find_part(disk, op->parent_id, &parent, NULL) != 0 ||
			    parent == NULL || !pm_is_mbr_extended(parent)) {
				snprintf(err, errlen,
				    "Partycja nadrzędna %s nie jest partycją rozszerzoną MBR",
				    op->parent_id);
				return -1;
			}
			mtype = pm_type_mbr_for(op->type, op->mbr_type);
			if (mtype == 0 || mtype == 0x05 || mtype == 0x0F || mtype == 0x85) {
				snprintf(err, errlen,
				    "Nieprawidłowy typ partycji logicznej MBR: %s", op->type);
				return -1;
			}
			lower = pm_partition_start_lba(parent);
			upper = lower + pm_partition_size_lba(parent);
			if (op->start_lba < lower + align ||
			    !range_ok(op->start_lba, op->size_lba, lower + align, upper)) {
				snprintf(err, errlen,
				    "Partycja logiczna musi mieścić się w %s z odstępem na EBR",
				    parent->id);
				return -1;
			}
			for (i = 0; i < parent->child_count; i++) {
				uint64_t cs = pm_partition_start_lba(&parent->children[i]);
				uint64_t cl = pm_partition_size_lba(&parent->children[i]);
				if (overlaps(op->start_lba, op->size_lba, cs, cl) ||
				    (op->start_lba >= cs + cl && op->start_lba < cs + cl + align) ||
				    (cs >= op->start_lba + op->size_lba &&
				    cs < op->start_lba + op->size_lba + align)) {
					snprintf(err, errlen,
					    "Nowa partycja logiczna nakłada się na %s lub jego EBR",
					    parent->children[i].id);
					return -1;
				}
			}
			idx = next_index(disk, PM_KIND_LOGICAL);
			if (idx == 0) {
				snprintf(err, errlen, "Brak wolnego numeru partycji logicznej");
				return -1;
			}
			p = pm_part_add_child(parent, PM_KIND_LOGICAL);
			if (p == NULL)
				return -1;
			snprintf(p->id, sizeof p->id, "MBR %llu", (unsigned long long)idx);
			snprintf(p->type, sizeof p->type, "%s", op->type);
			p->mbr_type = mtype;
			snprintf(p->fs, sizeof p->fs, "%s", op->fs);
			p->fs_confirmed = 0;
			p->index = idx;
			p->sector_size = disk->sector_size;
			p->start = op->start_lba * disk->sector_size;
			p->size = op->size_lba * disk->sector_size;
			p->start_known = 1;
			p->size_known = 1;
			{
				size_t li, lj;
				for (li = 0; li < parent->child_count; li++) {
					for (lj = li + 1; lj < parent->child_count; lj++) {
						if (parent->children[lj].start < parent->children[li].start) {
							PmPartition tmp = parent->children[li];
							parent->children[li] = parent->children[lj];
							parent->children[lj] = tmp;
						}
					}
				}
				for (li = 0; li < parent->child_count; li++) {
					parent->children[li].index = 4 + li;
					snprintf(parent->children[li].id,
					    sizeof parent->children[li].id,
					    "MBR %zu", 4 + li);
				}
			}
			return 0;
		}
		if (disk->scheme == PM_SCHEME_NONE) {
			snprintf(err, errlen,
			    "Dysk nie ma tablicy partycji (najpierw utwórz GPT/MBR)");
			return -1;
		}
		if ((op->level == PM_KIND_GPT &&
		    disk->scheme != PM_SCHEME_GPT) ||
		    (op->level == PM_KIND_MBR &&
		    disk->scheme != PM_SCHEME_MBR)) {
			snprintf(err, errlen,
			    "Poziom partycji nie odpowiada układowi dysku");
			return -1;
		}
		if (op->level == PM_KIND_GPT) {
			char guid[40];

			if (pm_type_guid_for(op->type, op->type_guid, guid,
			    sizeof guid) != 0) {
				snprintf(err, errlen,
				    "Nieznany typ partycji GPT: %s (wymagany GUID)",
				    op->type);
				return -1;
			}
		} else if (pm_type_mbr_for(op->type, op->mbr_type) == 0) {
			snprintf(err, errlen, "Nieznany typ partycji MBR: %s",
			    op->type);
			return -1;
		}
		if (!range_ok(op->start_lba, op->size_lba,
		    disk->first_usable_lba, disk->last_usable_lba + 1)) {
			snprintf(err, errlen,
			    "Partycja wykracza poza obszar użyteczny dysku "
			    "(LBA %llu..%llu)",
			    (unsigned long long)disk->first_usable_lba,
			    (unsigned long long)disk->last_usable_lba);
			return -1;
		}
		for (i = 0; i < disk->part_count; i++) {
			if (overlaps(op->start_lba, op->size_lba,
			    pm_partition_start_lba(&disk->parts[i]),
			    pm_partition_size_lba(&disk->parts[i]))) {
				snprintf(err, errlen,
				    "Nowa partycja nakłada się na %s",
				    disk->parts[i].id);
				return -1;
			}
		}
		if (op->level == PM_KIND_MBR) {
			size_t primary_count = 0;
			unsigned int mtype = pm_type_mbr_for(op->type, op->mbr_type);
			int creating_ext = (mtype == 0x05 || mtype == 0x0F || mtype == 0x85);
			for (i = 0; i < disk->part_count; i++) {
				if (disk->parts[i].kind == PM_KIND_MBR)
					primary_count++;
				if (creating_ext && pm_is_mbr_extended(&disk->parts[i])) {
					snprintf(err, errlen,
					    "Dysk MBR ma już partycję rozszerzoną (%s)",
					    disk->parts[i].id);
					return -1;
				}
			}
			if (primary_count >= 4) {
				snprintf(err, errlen,
				    "Wszystkie 4 sloty podstawowe MBR są zajęte "
				    "(użyj partycji logicznych wewnątrz rozszerzonej)");
				return -1;
			}
		}
		idx = next_index(disk, op->level);
		if ((op->level == PM_KIND_GPT && idx == 0) ||
		    (op->level == PM_KIND_MBR && idx == 0 &&
		    disk->part_count >= 4)) {
			snprintf(err, errlen, "Brak wolnego wpisu partycji");
			return -1;
		}
		p = pm_disk_add_part(disk, op->level);
		if (p == NULL)
			return -1;
		if (op->level == PM_KIND_GPT)
			snprintf(p->id, sizeof p->id, "GPT %llu",
			    (unsigned long long)idx);
		else
			snprintf(p->id, sizeof p->id, "MBR %llu",
			    (unsigned long long)idx);
		snprintf(p->type, sizeof p->type, "%s", op->type);
		if (op->level == PM_KIND_GPT) {
			(void)pm_type_guid_for(op->type, op->type_guid,
			    p->type_guid, sizeof p->type_guid);
		} else {
			p->mbr_type = pm_type_mbr_for(op->type, op->mbr_type);
		}
		snprintf(p->fs, sizeof p->fs, "%s", op->fs);
		p->fs_confirmed = 0;
		snprintf(p->name, sizeof p->name, "%s", op->name);
		p->index = idx;
		p->sector_size = disk->sector_size;
		p->start = op->start_lba * disk->sector_size;
		p->size = op->size_lba * disk->sector_size;
		p->start_known = 1;
		p->size_known = 1;
		p->has_label = pm_type_is_openbsd(op->type, op->type_guid,
		    op->mbr_type);
		return 0;

	case PM_OP_MOVE: {
		uint64_t mlow, mhigh, msz;

		if (find_part(disk, op->target_id, &p, &parent) != 0 ||
		    p == NULL) {
			snprintf(err, errlen, "Nie znaleziono partycji %s",
			    op->target_id);
			return -1;
		}
		if (pm_partition_mounted(disk, p, NULL, 0)) {
			snprintf(err, errlen,
			    "Partycja %s jest zamontowana — nie można jej przenieść",
			    p->id);
			return -1;
		}
		if (!movable_part(p) ||
		    ((p->kind == PM_KIND_LOGICAL || p->kind == PM_KIND_LABEL) !=
		    (parent != NULL)) || (p->kind == PM_KIND_LABEL &&
		    !pm_is_openbsd_container(parent))) {
			snprintf(err, errlen,
			    "Partycji %s nie można przenieść (kontenery OpenBSD, "
			    "rozszerzone przechowują bezwzględne położenia)",
			    p->id);
			return -1;
		}
		msz = pm_partition_size_lba(p);
		if (op->start_lba == pm_partition_start_lba(p)) {
			snprintf(err, errlen, "Nowe położenie jest takie samo jak obecne");
			return -1;
		}
		if (p->kind != PM_KIND_LABEL && op->start_lba % align != 0) {
			snprintf(err, errlen,
			    "Nowy początek musi być wyrównany do %llu sektorów (1 MiB)",
			    (unsigned long long)align);
			return -1;
		}
		if (p->kind == PM_KIND_LABEL) {
			/* Keep the container's boot sector and disklabel outside the destination. */
			mlow = pm_partition_start_lba(parent) +
			    (2 * PM_LABEL_SECTOR_BYTES + disk->sector_size - 1) /
			    disk->sector_size;
			mhigh = pm_partition_start_lba(parent) + pm_partition_size_lba(parent);
			if (!range_ok(op->start_lba, msz, mlow, mhigh)) {
				snprintf(err, errlen, "MOVE disklabel: cel poza kontenerem lub zajmuje etykietę");
				return -1;
			}
			for (i = 0; i < parent->child_count; i++) {
				if (&parent->children[i] != p && overlaps(op->start_lba,
				    msz, pm_partition_start_lba(&parent->children[i]),
				    pm_partition_size_lba(&parent->children[i]))) {
					snprintf(err, errlen, "MOVE disklabel: cel nakłada się na %s",
					    parent->children[i].id);
					return -1;
				}
			}
			p->start = op->start_lba * disk->sector_size;
			return 0;
		}
		if (parent != NULL) {
			mlow = pm_partition_start_lba(parent) + align;
			mhigh = pm_partition_start_lba(parent) +
			    pm_partition_size_lba(parent);
			if (!range_ok(op->start_lba, msz, mlow, mhigh)) {
				snprintf(err, errlen,
				    "Nowe położenie wykracza poza %s (lub zajmuje miejsce EBR)",
				    parent->id);
				return -1;
			}
			for (i = 0; i < parent->child_count; i++) {
				uint64_t cs, cl;

				if (&parent->children[i] == p)
					continue;
				cs = pm_partition_start_lba(&parent->children[i]);
				cl = pm_partition_size_lba(&parent->children[i]);
				if (overlaps(op->start_lba, msz, cs, cl) ||
				    (op->start_lba >= cs + cl &&
				    op->start_lba < cs + cl + align) ||
				    (cs >= op->start_lba + msz &&
				    cs < op->start_lba + msz + align)) {
					snprintf(err, errlen,
					    "Nowe położenie nakłada się na %s lub jego EBR",
					    parent->children[i].id);
					return -1;
				}
			}
			p->start = op->start_lba * disk->sector_size;
			renumber_logicals(parent);
			return 0;
		}
		mlow = disk->first_usable_lba != 0 ? disk->first_usable_lba : align;
		if (!range_ok(op->start_lba, msz, mlow, disk->last_usable_lba + 1)) {
			snprintf(err, errlen,
			    "Nowe położenie wykracza poza obszar użyteczny dysku");
			return -1;
		}
		for (i = 0; i < disk->part_count; i++) {
			if (&disk->parts[i] == p)
				continue;
			if (overlaps(op->start_lba, msz,
			    pm_partition_start_lba(&disk->parts[i]),
			    pm_partition_size_lba(&disk->parts[i]))) {
				snprintf(err, errlen,
				    "Nowe położenie nakłada się na %s", disk->parts[i].id);
				return -1;
			}
		}
		p->start = op->start_lba * disk->sector_size;
		return 0;
	}

	case PM_OP_TO_LOGICAL: {
		PmPartition src, *lp;
		uint64_t es = op->start_lba, esz = op->size_lba, lower, msz;

		if (disk->scheme != PM_SCHEME_MBR) {
			snprintf(err, errlen, "Konwersja w partycję logiczną wymaga tablicy MBR");
			return -1;
		}
		if (find_part(disk, op->target_id, &p, &parent) != 0 ||
		    p == NULL || parent != NULL || p->kind != PM_KIND_MBR ||
		    !movable_part(p)) {
			snprintf(err, errlen,
			    "Partycja %s nie nadaje się do konwersji w logiczną",
			    op->target_id);
			return -1;
		}
		if (pm_partition_mounted(disk, p, NULL, 0)) {
			snprintf(err, errlen,
			    "Partycja %s jest zamontowana — nie można jej skonwertować",
			    p->id);
			return -1;
		}
		for (i = 0; i < disk->part_count; i++) {
			if (pm_is_mbr_extended(&disk->parts[i])) {
				snprintf(err, errlen,
				    "Dysk ma już partycję rozszerzoną (%s)",
				    disk->parts[i].id);
				return -1;
			}
		}
		msz = pm_partition_size_lba(p);
		lower = disk->first_usable_lba != 0 ? disk->first_usable_lba : align;
		if (es % align != 0 || esz % align != 0 ||
		    !range_ok(es, esz, lower, disk->last_usable_lba + 1)) {
			snprintf(err, errlen,
			    "Nieprawidłowy zakres partycji rozszerzonej (wyrównanie %llu sektorów)",
			    (unsigned long long)align);
			return -1;
		}
		for (i = 0; i < disk->part_count; i++) {
			if (&disk->parts[i] == p)
				continue;
			if (overlaps(es, esz, pm_partition_start_lba(&disk->parts[i]),
			    pm_partition_size_lba(&disk->parts[i]))) {
				snprintf(err, errlen,
				    "Partycja rozszerzona nakłada się na %s",
				    disk->parts[i].id);
				return -1;
			}
		}
		if (es + align + msz > es + esz) {
			snprintf(err, errlen,
			    "Partycja rozszerzona jest za mała na %s i sektor EBR", p->id);
			return -1;
		}
		src = *p;
		p->children = NULL;
		p->child_count = p->child_cap = 0;
		snprintf(p->type, sizeof p->type, "Extended");
		p->type_guid[0] = '\0';
		p->unique_guid[0] = '\0';
		p->mbr_type = 0x0F;
		p->fs[0] = '\0';
		p->mount[0] = '\0';
		p->name[0] = '\0';
		p->fs_confirmed = 0;
		p->ext_resize_ready = 0;
		p->has_label = 0;
		p->bootable = 0;
		p->dev_letter = '\0';
		p->start = es * disk->sector_size;
		p->size = esz * disk->sector_size;
		lp = pm_part_add_child(p, PM_KIND_LOGICAL);
		if (lp == NULL)
			return -1;
		snprintf(lp->id, sizeof lp->id, "MBR 4");
		snprintf(lp->type, sizeof lp->type, "%s", src.type);
		snprintf(lp->fs, sizeof lp->fs, "%s", src.fs);
		lp->mbr_type = src.mbr_type;
		lp->index = 4;
		lp->sector_size = src.sector_size;
		lp->start = (es + align) * disk->sector_size;
		lp->size = src.size;
		lp->start_known = lp->size_known = 1;
		lp->fs_confirmed = src.fs_confirmed;
		return 0;
	}

	case PM_OP_DELETE:
		if (find_part(disk, op->target_id, &p, &parent) != 0 ||
		    p == NULL) {
			snprintf(err, errlen, "Nie znaleziono partycji %s",
			    op->target_id);
			return -1;
		}
		if (pm_partition_mounted(disk, p, NULL, 0)) {
			snprintf(err, errlen,
			    "Partycja %s jest zamontowana — usuń ją najpierw",
			    p->id);
			return -1;
		}
		if (p->child_count > 0) {
			snprintf(err, errlen,
			    pm_is_mbr_extended(p) ?
			    "Partycja rozszerzona %s zawiera partycje logiczne; usuń je najpierw" :
			    "Partycja %s zawiera partycje disklabel; usuń je najpierw",
			    p->id);
			return -1;
		}
		if (parent != NULL) {
			size_t pos = (size_t)(p - parent->children);

			memmove(&parent->children[pos],
			    &parent->children[pos + 1],
			    (parent->child_count - pos - 1) *
			    sizeof *parent->children);
			parent->child_count--;
			if (pm_is_mbr_extended(parent)) {
				size_t li, lj;
				for (li = 0; li < parent->child_count; li++) {
					for (lj = li + 1; lj < parent->child_count; lj++) {
						if (parent->children[lj].start < parent->children[li].start) {
							PmPartition tmp = parent->children[li];
							parent->children[li] = parent->children[lj];
							parent->children[lj] = tmp;
						}
					}
				}
				for (li = 0; li < parent->child_count; li++) {
					parent->children[li].index = 4 + li;
					snprintf(parent->children[li].id,
					    sizeof parent->children[li].id,
					    "MBR %zu", 4 + li);
				}
			}
			/*
			 * Usunięcie ostatniego wpisu a-p nie usuwa samej
			 * etykiety OpenBSD. Zachowujemy has_label, aby backend
			 * nadpisał sektor disklabel pustą etykietą; inaczej
			 * na nośniku pozostałby stary wpis i jądro nadal
			 * widziałoby usuniętą partycję.
			 */
			if (parent->child_count == 0 &&
			    !pm_is_openbsd_container(parent))
				parent->has_label = 0;
		} else {
			size_t pos = (size_t)(p - disk->parts);

			free(p->children);
			p->children = NULL;
			memmove(&disk->parts[pos], &disk->parts[pos + 1],
			    (disk->part_count - pos - 1) * sizeof *disk->parts);
			disk->part_count--;
		}
		return 0;

	case PM_OP_RESIZE: {
		uint64_t old_start, old_size, old_end, new_start;
		int move_left = 0;

		if (find_part(disk, op->target_id, &p, &parent) != 0 ||
		    p == NULL) {
			snprintf(err, errlen, "Nie znaleziono partycji %s",
			    op->target_id);
			return -1;
		}
		if (pm_partition_mounted(disk, p, NULL, 0)) {
			snprintf(err, errlen,
			    "Partycja %s jest zamontowana — nie można zmieniać "
			    "rozmiaru", p->id);
			return -1;
		}
		old_start = pm_partition_start_lba(p);
		old_size = pm_partition_size_lba(p);
		if (old_size > UINT64_MAX - old_start) {
			snprintf(err, errlen, "Przepełnienie geometrii partycji");
			return -1;
		}
		old_end = old_start + old_size;
		new_start = old_start;
		if (op->start_lba != 0 && op->start_lba != old_start) {
			if (op->start_lba > old_start ||
			    op->size_lba <= old_size ||
			    op->size_lba > UINT64_MAX - op->start_lba ||
			    op->start_lba + op->size_lba != old_end) {
				snprintf(err, errlen,
				    "Przesuwanie początku jest obsługiwane wyłącznie "
				    "jako powiększanie w lewo z zachowaniem końcowej "
				    "granicy partycji");
				return -1;
			}
			if (!movable_part(p) ||
			    ((p->kind == PM_KIND_LOGICAL ||
			    p->kind == PM_KIND_LABEL) != (parent != NULL)) ||
			    (p->kind == PM_KIND_LABEL &&
			    !pm_is_openbsd_container(parent))) {
				snprintf(err, errlen,
				    "Partycji %s nie można powiększyć w lewo "
				    "(kontenery OpenBSD i rozszerzone nie obsługują "
				    "przesuwania początku)", p->id);
				return -1;
			}
			if (!op->grow_fs) {
				snprintf(err, errlen,
				    "Powiększanie w lewo wymaga jednoczesnego "
				    "powiększenia obsługiwanego systemu plików");
				return -1;
			}
			if (p->kind != PM_KIND_LABEL &&
			    (align == 0 || op->start_lba % align != 0)) {
				snprintf(err, errlen,
				    "Nowy początek musi być wyrównany do %llu "
				    "sektorów (1 MiB)",
				    (unsigned long long)align);
				return -1;
			}
			move_left = 1;
			new_start = op->start_lba;
		}
		pss = p->sector_size != 0 ? p->sector_size :
		    disk->sector_size;
		if (pss == 0 || op->size_lba > UINT64_MAX / pss) {
			snprintf(err, errlen, "Przepełnienie rozmiaru partycji"); return -1;
		}
		if (op->size_lba == 0) {
			snprintf(err, errlen, "Nowy rozmiar musi być > 0");
			return -1;
		}
		if (op->grow_fs && strcasecmp(p->fs, "NTFS") == 0 && !p->fs_confirmed) {
			snprintf(err, errlen,
			    "Powiększanie NTFS wymaga potwierdzonego sektora rozruchowego NTFS na nośniku (wykryto niepotwierdzony NTFS?)");
			return -1;
		}
		if (op->grow_fs && strcasecmp(p->fs, "ffs") != 0 &&
		    strcasecmp(p->fs, "ext2") != 0 && strcasecmp(p->fs, "ext3") != 0 &&
		    strcasecmp(p->fs, "ext4") != 0 && strcasecmp(p->fs, "NTFS") != 0 &&
		    !pm_fs_is_fat(p->fs) &&
		    strcasecmp(p->fs, "linux-swap") != 0 &&
		    strcasecmp(p->fs, "exFAT") != 0 &&
		    strcasecmp(p->fs, "f2fs") != 0 &&
		    strcasecmp(p->fs, "ufs1") != 0 && strcasecmp(p->fs, "ufs2") != 0 &&
		    strcasecmp(p->fs, "ffsv1") != 0 && strcasecmp(p->fs, "ffsv2") != 0) {
			snprintf(err, errlen,
			    "System plików %s nie obsługuje powiększania w OpenBSD",
			    p->fs[0] ? p->fs : "(brak)");
			return -1;
		}
		resize_align = pm_partition_resize_alignment(disk, p);
		resize_min = pm_partition_resize_min_lba(disk, p);
		if (op->size_lba < resize_min) {
			snprintf(err, errlen,
			    "Nowy rozmiar %llu jest mniejszy od minimum "
			    "geometrycznego %llu sektorów",
			    (unsigned long long)op->size_lba,
			    (unsigned long long)resize_min);
			return -1;
		}
		if (op->size_lba < pm_partition_size_lba(p)) {
			if (op->grow_fs) {
				snprintf(err, errlen,
				    "Nie można jednocześnie zmniejszać partycji "
				    "i powiększać systemu plików");
				return -1;
			}
			if (strcasecmp(p->fs, "NTFS") == 0 && !p->fs_confirmed) {
				snprintf(err, errlen,
				    "Zmniejszanie niepotwierdzonego NTFS (NTFS?) jest zablokowane: "
				    "brak potwierdzonego sektora rozruchowego NTFS na nośniku");
				return -1;
			}
			if (strcasecmp(p->fs, "ffs") == 0) {
				if (disk->image_backed || p->kind != PM_KIND_LABEL ||
				    !p->fs_confirmed || !pm_ffs_shrink_available()) {
					snprintf(err, errlen,
					    "Zmniejszanie ffs nie jest obsługiwane w tym trybie "
					    "(kopia dump → newfs → restore wymaga potwierdzonej partycji disklabel na urządzeniu)");
					return -1;
				}
				if (op->size_lba * pss < 8ULL * 1024 * 1024) {
					snprintf(err, errlen,
					    "Zmniejszanie FFS wymaga rozmiaru co najmniej 8 MiB");
					return -1;
				}
			}
			if (pm_fs_can_shrink_native(p->fs, disk->image_backed) ||
			    pm_fs_can_shrink_offline(p->fs, disk->image_backed)) {
				if (!p->fs_confirmed) {
					snprintf(err, errlen,
					    "Zmniejszanie %s wymaga potwierdzonej sygnatury systemu plików",
					    p->fs);
					return -1;
				}
				if (op->size_lba * pss < 8ULL * 1024 * 1024 ||
				    (op->size_lba * pss) % 4096 != 0) {
					snprintf(err, errlen,
					    "Zmniejszanie %s wymaga rozmiaru co najmniej 8 MiB (wielokrotność 4 KiB)",
					    p->fs);
					return -1;
				}
			}
			if (!fs_can_shrink(p->fs, disk->image_backed) ||
			    ((strcasecmp(p->fs, "ext2") == 0 || strcasecmp(p->fs, "ext3") == 0 ||
			    strcasecmp(p->fs, "ext4") == 0) && !p->ext_resize_ready)) {
				snprintf(err, errlen,
				    "Zmniejszanie %s nie jest obsługiwane: "
				    "brak bezpiecznego narzędzia w OpenBSD 8.0",
				    p->fs[0] ? p->fs : "nieznanego FS");
				return -1;
			}
			if ((p->child_count > 0 && !pm_is_mbr_extended(p)) ||
			    p->has_label) {
				snprintf(err, errlen,
				    "Nie można zmniejszyć %s: zawiera "
				    "disklabel z partycjami", p->id);
				return -1;
			}
			if (pm_is_mbr_extended(p)) {
				uint64_t xend = pm_partition_start_lba(p) + op->size_lba;
				size_t xi;

				for (xi = 0; xi < p->child_count; xi++) {
					if (pm_partition_start_lba(&p->children[xi]) +
					    pm_partition_size_lba(&p->children[xi]) > xend) {
						snprintf(err, errlen,
						    "Partycja rozszerzona nie może być mniejsza niż "
						    "zakres partycji logicznych (%s)",
						    p->children[xi].id);
						return -1;
					}
				}
			}
		}
		if (op->size_lba != pm_partition_size_lba(p) &&
		    (resize_align == 0 ||
		    op->size_lba % resize_align != 0)) {
			uint64_t down = pm_align_down(op->size_lba,
			    resize_align != 0 ? resize_align : 1);
			uint64_t up = op->size_lba <= UINT64_MAX -
			    (resize_align != 0 ? resize_align : 1) ?
			    pm_align_up(op->size_lba,
			    resize_align != 0 ? resize_align : 1) : 0;

			snprintf(err, errlen,
			    "Nowy rozmiar %llu nie jest wyrównany do "
			    "%llu sektorów; najbliższe poprawne wartości: "
			    "%llu lub %llu",
			    (unsigned long long)op->size_lba,
			    (unsigned long long)resize_align,
			    (unsigned long long)down,
			    (unsigned long long)up);
			return -1;
		}
		if (parent != NULL) {
			uint64_t lower = pm_partition_start_lba(parent);
			uint64_t upper = lower + pm_partition_size_lba(parent);

			if (move_left) {
				if (p->kind == PM_KIND_LABEL) {
					uint32_t dss = disk->sector_size != 0 ?
					    disk->sector_size : 512;
					lower += (2 * PM_LABEL_SECTOR_BYTES +
					    dss - 1) / dss;
				} else if (p->kind == PM_KIND_LOGICAL) {
					lower += align;
				}
			}
			if (!range_ok(new_start, op->size_lba, lower, upper)) {
				snprintf(err, errlen,
				    move_left ?
				    "Nowy zakres wykracza poza %s (lub zajmuje obszar nagłówka/EBR)" :
				    "Nowy rozmiar wykracza poza %s", parent->id);
				return -1;
			}
			for (i = 0; i < parent->child_count; i++) {
				uint64_t cs, cl;

				if (&parent->children[i] == p)
					continue;
				cs = pm_partition_start_lba(&parent->children[i]);
				cl = pm_partition_size_lba(&parent->children[i]);
				if (overlaps(new_start, op->size_lba, cs, cl) ||
				    (move_left && p->kind == PM_KIND_LOGICAL &&
				    ((new_start >= cs + cl &&
				    new_start < cs + cl + align) ||
				    (cs >= new_start + op->size_lba &&
				    cs < new_start + op->size_lba + align)))) {
					snprintf(err, errlen,
					    move_left && p->kind == PM_KIND_LOGICAL ?
					    "Nowy zakres nakłada się na %s lub jego EBR" :
					    "Nowy rozmiar nakłada się na %s",
					    parent->children[i].id);
					return -1;
				}
			}
		} else {
			uint64_t lower = disk->first_usable_lba != 0 ?
			    disk->first_usable_lba : align;

			if (!range_ok(new_start, op->size_lba,
			    move_left ? lower : disk->first_usable_lba,
			    disk->last_usable_lba + 1)) {
				snprintf(err, errlen,
				    "Nowy rozmiar wykracza poza dysk");
				return -1;
			}
			for (i = 0; i < disk->part_count; i++) {
				if (&disk->parts[i] == p)
					continue;
				if (overlaps(new_start, op->size_lba,
				    pm_partition_start_lba(&disk->parts[i]),
				    pm_partition_size_lba(&disk->parts[i]))) {
					snprintf(err, errlen,
					    "Nowy rozmiar nakłada się na %s",
					    disk->parts[i].id);
					return -1;
				}
			}
		}
		if (move_left)
			p->start = new_start * pss;
		p->size = op->size_lba * pss;
		return 0;
	}

	case PM_OP_FORMAT:
		if (find_part(disk, op->target_id, &p, &parent) != 0 ||
		    p == NULL) {
			snprintf(err, errlen, "Nie znaleziono partycji %s",
			    op->target_id);
			return -1;
		}
		if (pm_partition_mounted(disk, p, NULL, 0)) {
			snprintf(err, errlen,
			    "Partycja %s jest zamontowana — odmontuj ją przed "
			    "formatowaniem", p->id);
			return -1;
		}
		if (p->kind == PM_KIND_LABEL && parent != NULL) {
			uint32_t ss = disk->sector_size != 0 ?
			    disk->sector_size : 512;
			uint64_t first = pm_partition_start_lba(parent) +
			    (2 * PM_LABEL_SECTOR_BYTES + ss - 1) / ss;

			if (!p->start_known ||
			    pm_partition_start_lba(p) < first) {
				snprintf(err, errlen,
				    "Formatowanie %s nadpisałoby obszar startowy "
				    "%s (sektor startowy i disklabel)",
				    p->id, parent->id);
				return -1;
			}
		}
		if (p->child_count > 0 || p->has_label ||
		    pm_type_is_openbsd(p->type, p->type_guid, p->mbr_type)) {
			snprintf(err, errlen,
			    "Nie formatuj kontenera OpenBSD z disklabel; "
			    "wybierz partycję wewnętrzną");
			return -1;
		}
		if (op->fs[0] == '\0' || !pm_fs_is_known(op->fs)) {
			snprintf(err, errlen,
			    "Nieznany system plików: %s", op->fs);
			return -1;
		}
		type = pm_format_type(op->fs);
		/* MBR A5/A9 describe BSD slices with their own labels. */
		if (pm_fs_foreign_ufs(op->fs) && p->kind != PM_KIND_GPT) {
			snprintf(err, errlen, "%s wymaga partycji GPT", op->fs);
			return -1;
		}
		if (type && p->kind != PM_KIND_LABEL &&
		    (p->kind == PM_KIND_GPT ?
		    strcasecmp(type->gpt_guid, p->type_guid) != 0 :
		    type->mbr_type != p->mbr_type)) {
			snprintf(err, errlen, "%s wymaga typu %s", op->fs, type->name);
			return -1;
		}
		if (type && !pm_format_geometry(op->fs, p->size, p->sector_size)) {
			snprintf(err, errlen, "%s: nieobsługiwany rozmiar "
			    "partycji lub sektora", op->fs);
			return -1;
		}
		snprintf(p->fs, sizeof p->fs, "%s", op->fs);
		p->fs_confirmed = 1;
		return 0;

	case PM_OP_GROWFS:
		if (find_part(disk, op->target_id, &p, &parent) != 0 ||
		    p == NULL) {
			snprintf(err, errlen, "Nie znaleziono partycji %s",
			    op->target_id);
			return -1;
		}
		if (strcasecmp(p->fs, "ffs") != 0) {
			snprintf(err, errlen,
			    "Powiększanie systemu plików obsługuje tylko ffs");
			return -1;
		}
		if (pm_partition_mounted(disk, p, NULL, 0)) {
			snprintf(err, errlen,
			    "System plików na %s jest zamontowany", p->id);
			return -1;
		}
		return 0;
	default:
		snprintf(err, errlen, "Nieznany rodzaj operacji");
		return -1;
	}
}

/*
 * Czy zapis etykiety utworzy wpis aliasu i-p dla tej partycji? Musi to
 * być zgodne z foreign_fstype() w image.c: znany system plików albo
 * znany kod FAT/NTFS. Nieznany typ nie zajmuje litery, więc nie może
 * sztucznie wyczerpywać limitu i blokować FORMAT innych partycji.
 */
static int
part_needs_foreign_alias(const PmPartition *p)
{
	if (p == NULL)
		return 0;
	if (p->fs[0] != '\0')
		return 1;
	switch (p->mbr_type) {
	case 0x01:
	case 0x04:
	case 0x06:
	case 0x0b:
	case 0x0c:
	case 0x0e:
	case 0x07:
		return 1;
	default:
		return 0;
	}
}

/*
 * Czy w disklabelu jest dość wolnych liter i-p na wpisy aliasów dla
 * wszystkich partycji MBR/GPT spoza kontenera OpenBSD? Backend zapisuje
 * takie wpisy automatycznie (write_label_at), więc FORMAT nowej partycji
 * spoza kontenera jest bezpieczny tylko wtedy, gdy liter nie braknie.
 */
int
pm_disk_foreign_alias_capacity(const PmDisk *disk)
{
	uint8_t used[16] = {0};	/* litery a-p */
	size_t i, j;
	int need = 0, free_letters = 0, l;

	if (disk == NULL)
		return 0;
	used[2] = 1;
	/* Najpierw litery zajęte przez partycje disklabel. */
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		char ch;

		if (p->kind == PM_KIND_LABEL) {
			ch = pm_label_letter(p);
			if (ch != '\0')
				used[ch - 'a'] = 1;
			continue;
		}
		for (j = 0; j < p->child_count; j++) {
			ch = pm_label_letter(&p->children[j]);
			if (ch != '\0')
				used[ch - 'a'] = 1;
		}
	}
	/*
	 * Istniejąca partycja z ważnym dev_letter zachowa swoją literę
	 * (write_label_at), więc nie potrzebuje nowej. Dopiero brak litery
	 * albo kolizja zwiększa zapotrzebowanie na wolne i-p.
	 */
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *p = &disk->parts[i];
		char ch;

		if (p->kind != PM_KIND_MBR && p->kind != PM_KIND_GPT)
			continue;
		if (pm_is_openbsd_container(p))
			continue;
		if (!p->start_known || !p->size_known || p->size == 0)
			continue;
		if (!part_needs_foreign_alias(p))
			continue;
		ch = p->dev_letter;
		if (ch >= 'a' && ch <= 'p' && ch != 'c' && !used[ch - 'a']) {
			used[ch - 'a'] = 1;
			continue;
		}
		need++;
	}
	for (i = 0; i < disk->part_count; i++) {
		if (!pm_is_mbr_extended(&disk->parts[i]))
			continue;
		for (j = 0; j < disk->parts[i].child_count; j++) {
			const PmPartition *lp = &disk->parts[i].children[j];
			char ch;

			if (lp->kind != PM_KIND_LOGICAL || !lp->start_known ||
			    !lp->size_known || lp->size == 0 ||
			    !part_needs_foreign_alias(lp))
				continue;
			ch = lp->dev_letter;
			if (ch >= 'a' && ch <= 'p' && ch != 'c' && !used[ch - 'a']) {
				used[ch - 'a'] = 1;
				continue;
			}
			need++;
		}
	}
	for (l = 'i'; l <= 'p'; l++) {
		if (!used[l - 'a'])
			free_letters++;
	}
	return free_letters >= need;
}

/*
 * Montowanie blokuje tylko operacje dotyczące zamontowanej partycji (lub
 * kontenera, którego zamontowane dziecko zostałoby zmienione), a nie cały
 * dysk. Dzięki temu można sformatować lub usunąć niezamontowaną partycję
 * obok zamontowanej. Jeżeli lista mountów nie daje się jednoznacznie
 * przypisać do modelu albo zamontowany jest cały nośnik 'c', zachowujemy
 * bezpieczną odmowę.
 */
int
pm_plan_mount_conflict(const PmDisk *disk, const PmPlan *plan, char *err,
    size_t errlen)
{
	PmDisk sim;
	PmPartition *tp, *parent;
	char where[PM_TEXT_LEN];
	char op_err[256];
	size_t i;
	int conflict = 0;

	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (disk == NULL || plan == NULL)
		return 0;
	if (pm_disk_whole_mounted(disk)) {
		snprintf(err, errlen,
		    "Cały nośnik %s jest zamontowany — zamontowane partycje "
		    "blokują zapis tablicy", disk->name);
		return 1;
	}
	if (pm_disk_mounts_unresolved(disk)) {
		snprintf(err, errlen,
		    "Dysk %s ma zamontowaną partycję, której nie można "
		    "jednoznacznie przypisać do wpisu tablicy — zamontowane "
		    "obszary blokują zapis do czasu odświeżenia modelu",
		    disk->name);
		return 1;
	}
	if (pm_disk_clone(&sim, disk) != 0) {
		snprintf(err, errlen, "Brak pamięci na sprawdzenie mountów");
		return 1;
	}
	for (i = 0; i < plan->count && !conflict; i++) {
		const PmOperation *op = &plan->ops[i];

		if (op->kind == PM_OP_INIT_TABLE &&
		    pm_disk_has_mounts(&sim)) {
			snprintf(err, errlen,
			    "operacja %zu: nie można utworzyć nowej tablicy, "
			    "gdy dysk ma zamontowane partycje", i + 1);
			conflict = 1;
			break;
		}
		if (op->target_id[0] != '\0' &&
		    find_part(&sim, op->target_id, &tp, &parent) == 0 &&
		    tp != NULL) {
			if (pm_partition_mounted(&sim, tp, where,
			    sizeof where)) {
				snprintf(err, errlen,
				    "operacja %zu: partycja %s jest "
				    "zamontowana%s%s; zamontowane partycje "
				    "nie mogą być zmieniane", i + 1, tp->id,
				    where[0] ? " w " : "",
				    where[0] ? where : "");
				conflict = 1;
				break;
			}
			if (pm_partition_has_mounted_child(&sim, tp, where,
			    sizeof where)) {
				snprintf(err, errlen,
				    "operacja %zu: partycja %s zawiera "
				    "zamontowaną partycję %s", i + 1,
				    tp->id, where[0] ? where : "disklabel");
				conflict = 1;
				break;
			}
			if (parent != NULL && pm_partition_mounted(&sim,
			    parent, where, sizeof where)) {
				snprintf(err, errlen,
				    "operacja %zu: kontener %s partycji %s "
				    "jest zamontowany", i + 1, parent->id,
				    tp->id);
				conflict = 1;
				break;
			}
		}
		if (op->kind == PM_OP_CREATE && op->parent_id[0] != '\0' &&
		    find_part(&sim, op->parent_id, &parent, NULL) == 0 &&
		    parent != NULL && pm_partition_mounted(&sim, parent,
		    where, sizeof where)) {
			snprintf(err, errlen,
			    "operacja %zu: kontener %s jest zamontowany",
			    i + 1, parent->id);
			conflict = 1;
			break;
		}
		/* Błąd samej operacji zgłosi późniejsza walidacja. */
		if (pm_op_apply_model(&sim, op, op_err,
		    sizeof op_err) != 0)
			break;
	}
	pm_disk_free(&sim);
	return conflict;
}

int
pm_plan_validate(const PmDisk *disk, const PmPlan *plan,
    const PmBackendCaps *caps, char *err, size_t errlen)
{
	PmDisk sim;
	size_t i;
	char op_err[256];

	if (disk == NULL || plan == NULL || caps == NULL) {
		snprintf(err, errlen, "Brak modelu, planu lub konfiguracji");
		return -1;
	}
	if (plan->count == 0) {
		snprintf(err, errlen, "Kolejka operacji jest pusta");
		return -1;
	}
	if (!caps->image_backend && !caps->device_writable) {
		snprintf(err, errlen,
		    "Brak bezpiecznego backendu zapisu dla tego dysku "
		    "(wymagany obraz pliku lub uprzywilejowany pomocnik)");
		return -1;
	}
	if (pm_plan_mount_conflict(disk, plan, err, errlen) != 0)
		return -1;
	if (pm_plan_has_data_move(plan)) {
		for (i = 0; i < plan->count; i++) {
			if (plan->ops[i].kind == PM_OP_RESIZE ||
			    plan->ops[i].kind == PM_OP_GROWFS) {
				snprintf(err, errlen,
				    "Operacja %zu: zmiana rozmiaru wykonaj osobnym APPLY "
				    "(plan zawiera przenoszenie/konwersję danych)", i + 1);
				return -1;
			}
		}
	}
	if (pm_plan_has_left_resize(disk, plan) && plan->count != 1) {
		snprintf(err, errlen,
		    "Powiększanie w lewo wymaga osobnego APPLY "
		    "(jedna operacja RESIZE w kolejce)");
		return -1;
	}
	for (i = 0; i < plan->count; i++) {
		const PmOperation *op = &plan->ops[i];

		if (op->kind == PM_OP_FORMAT) {
			if (op->fs[0] == '\0' || !pm_fs_is_known(op->fs)) {
				snprintf(err, errlen,
				    "Operacja %zu: nieznany system plików %s",
				    i + 1, op->fs);
				return -1;
			}
			if (!pm_fs_available(op->fs, caps->image_backend)) {
				snprintf(err, errlen,
				    "Operacja %zu: formatowanie %s nie jest "
				    "dostępne (brak narzędzia w tym systemie)",
				    i + 1, op->fs);
				return -1;
			}
		}
		if (op->kind == PM_OP_GROWFS) {
			if (caps->image_backend) {
				snprintf(err, errlen,
				    "Operacja %zu: growfs wymaga surowego "
				    "urządzenia; dla obrazu niedostępne", i + 1);
				return -1;
			}
			if (!caps->growfs_available) {
				snprintf(err, errlen,
				    "Operacja %zu: brak /sbin/growfs", i + 1);
				return -1;
			}
		}

	}
	if (pm_disk_clone(&sim, disk) != 0) {
		snprintf(err, errlen, "Brak pamięci na symulację planu");
		return -1;
	}
	for (i = 0; i < plan->count; i++) {
		const PmOperation *op = &plan->ops[i];

		op_err[0] = '\0';
		if (op->kind == PM_OP_GROWFS || (op->kind == PM_OP_RESIZE && op->grow_fs)) {
			PmPartition *rp = NULL;
			(void)find_part(&sim, op->target_id, &rp, NULL);
			if (rp != NULL && strcasecmp(rp->fs, "ffs") == 0 &&
			    !caps->image_backend) {
				uint32_t ss = rp->sector_size != 0 ? rp->sector_size : 512;
				uint64_t bytes = op->kind == PM_OP_GROWFS ? rp->size :
				    (op->size_lba <= UINT64_MAX / ss ? op->size_lba * ss : 0);

				if (rp->ffs_size_bytes == 0 || rp->ffs_group_bytes == 0) {
					snprintf(err, errlen, "GROW FFS wymaga odczytu superbloku przez aktualny pm-priv-helper");
					pm_disk_free(&sim); return -1;
				}
				if (pm_ffs_grow_size(rp, bytes) <= rp->ffs_size_bytes) {
					uint64_t next = rp->ffs_size_bytes / rp->ffs_group_bytes + 1;
					snprintf(err, errlen,
					    "GROW FFS: następny rozmiar obsługiwany przez growfs to %llu B (%llu sektorów); wybierz większy cel",
					    (unsigned long long)(next * rp->ffs_group_bytes),
					    (unsigned long long)((next * rp->ffs_group_bytes + ss - 1) / ss));
					pm_disk_free(&sim); return -1;
				}
			}
		}
		if (op->kind == PM_OP_RESIZE && op->grow_fs) {
			PmPartition *rp = NULL;
			(void)find_part(&sim, op->target_id, &rp, NULL);
			if (rp != NULL && strcasecmp(rp->fs, "ffs") == 0 &&
			    (caps->image_backend || !caps->growfs_available)) {
				snprintf(err, errlen, "growfs FFS wymaga surowego urządzenia i /sbin/growfs");
				pm_disk_free(&sim);
				return -1;
			}
		}
		if (op->kind == PM_OP_RESIZE) {
			PmPartition *rp = NULL;
			(void)find_part(&sim, op->target_id, &rp, NULL);
			if (rp != NULL && pm_op_is_left_resize(&sim, op) &&
			    (!op->grow_fs || !fs_supports_grow(rp, caps))) {
				snprintf(err, errlen,
				    "System plików %s nie obsługuje powiększania w lewo "
				    "(wymagane wsparcie MOVE i GROW)",
				    rp->fs[0] ? rp->fs : "(brak)");
				pm_disk_free(&sim);
				return -1;
			}
			if (rp != NULL && op->size_lba < pm_partition_size_lba(rp)) {
				PmPartition *original = NULL;
				(void)find_part((PmDisk *)disk, op->target_id, &original, NULL);
				if (original == NULL || strcmp(original->fs, rp->fs) != 0) {
					snprintf(err, errlen, "Zmniejszanie wymaga istniejącej partycji i osobnego APPLY po zmianie FS");
					pm_disk_free(&sim); return -1;
				}
			}
			if (rp != NULL && (strcasecmp(rp->fs, "ext2") == 0 ||
			    strcasecmp(rp->fs, "ext3") == 0 || strcasecmp(rp->fs, "ext4") == 0)) {
				if (caps->device_backend && (op->size_lba < pm_partition_size_lba(rp) || op->grow_fs) &&
				    strcasecmp(op->fs, rp->fs) != 0) {
					snprintf(err, errlen, "System plików zmienił się lub pomocnik nie potwierdził ext; odśwież metadane przed RESIZE");
					pm_disk_free(&sim); return -1;
				}
				if ((op->size_lba < pm_partition_size_lba(rp) || op->grow_fs) &&
				    (plan->count != 1 || !pm_ext_resize_available() || !rp->ext_resize_ready)) {
					snprintf(err, errlen, "RESIZE ext wymaga osobnego APPLY oraz zaufanych e2fsck i resize2fs");
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (rp != NULL && strcasecmp(rp->fs, "NTFS") == 0 &&
			    (op->size_lba < pm_partition_size_lba(rp) || op->grow_fs)) {
				if (!rp->fs_confirmed) {
					snprintf(err, errlen, "RESIZE NTFS wymaga potwierdzonego systemu plików NTFS na nośniku (wykryto niepotwierdzony NTFS?)");
					pm_disk_free(&sim);
					return -1;
				}
				if (plan->count != 1 || !pm_ntfs_resize_available()) {
					snprintf(err, errlen, "RESIZE NTFS wymaga osobnego APPLY oraz zaufanego /usr/local/sbin/ntfsresize");
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (rp != NULL && pm_fs_is_fat(rp->fs) &&
			    (op->size_lba < pm_partition_size_lba(rp) || op->grow_fs)) {
				if (strcasecmp(rp->fs, "FAT12") == 0 && op->size_lba < pm_partition_size_lba(rp)) {
					snprintf(err, errlen, "Zmniejszanie FAT12 nie jest obsługiwane");
					pm_disk_free(&sim);
					return -1;
				}
				if (plan->count != 1 || !pm_fat_resize_available()) {
					snprintf(err, errlen, "RESIZE FAT wymaga osobnego APPLY");
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (rp != NULL && op->grow_fs &&
			    (strcasecmp(rp->fs, "linux-swap") == 0 ||
			    strcasecmp(rp->fs, "exFAT") == 0 ||
			    strcasecmp(rp->fs, "f2fs") == 0 ||
			    strcasecmp(rp->fs, "ufs1") == 0 || strcasecmp(rp->fs, "ufs2") == 0 ||
			    strcasecmp(rp->fs, "ffsv1") == 0 || strcasecmp(rp->fs, "ffsv2") == 0)) {
				if (plan->count != 1 || !pm_fs_can_grow(rp->fs, caps->image_backend)) {
					snprintf(err, errlen, "GROW %s wymaga osobnego APPLY i dostępnego narzędzia", rp->fs);
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (rp != NULL && op->size_lba < pm_partition_size_lba(rp) &&
			    strcasecmp(rp->fs, "ffsv1") == 0) {
				if (plan->count != 1 || !rp->fs_confirmed ||
				    !pm_fs_can_shrink_native(rp->fs, caps->image_backend)) {
					snprintf(err, errlen,
					    "SHRINK ffsv1 wymaga osobnego APPLY, potwierdzonego FS i dostępnego narzędzia resize_netbsd");
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (rp != NULL && op->size_lba < pm_partition_size_lba(rp) &&
			    pm_fs_can_shrink_offline(rp->fs, caps->image_backend)) {
				if (plan->count != 1 || !rp->fs_confirmed) {
					snprintf(err, errlen,
					    "SHRINK %s wymaga osobnego APPLY, potwierdzonego FS i narzędzi migracji offline",
					    rp->fs);
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (rp != NULL && strcasecmp(rp->fs, "ffs") == 0 &&
			    op->size_lba < pm_partition_size_lba(rp)) {
				if (caps->image_backend || !caps->device_backend ||
				    rp->kind != PM_KIND_LABEL || !rp->fs_confirmed ||
				    !pm_ffs_shrink_available() || plan->count != 1) {
					snprintf(err, errlen,
					    "Zmniejszanie ffs nie jest obsługiwane w tym trybie "
					    "(kopia dump → newfs → restore wymaga osobnego APPLY na potwierdzonej partycji disklabel urządzenia)");
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (caps->device_backend && rp != NULL &&
			    (strcasecmp(rp->fs, "ffs") == 0 ||
			    pm_fs_can_shrink_offline(rp->fs, 0)) &&
			    op->size_lba < pm_partition_size_lba(rp) &&
			    op->backup_dir[0] != '\0') {
				if (pm_backup_dir_validate(op->backup_dir, &sim, rp,
				    NULL, err, errlen) != 0) {
					pm_disk_free(&sim);
					return -1;
				}
			}
			if (caps->device_backend && rp != NULL &&
			    strcasecmp(rp->fs, "swap") == 0 && op->size_lba < pm_partition_size_lba(rp)) {
				snprintf(err, errlen, "Zmniejszanie swap na urządzeniu niedostępne: wymagane niezależne sprawdzenie swapctl");
				pm_disk_free(&sim);
				return -1;
			}
		}
		if (caps->device_backend && op->kind == PM_OP_CREATE &&
		    (op->level == PM_KIND_GPT || op->level == PM_KIND_MBR) &&
		    pm_type_is_openbsd(op->type, op->type_guid,
		    op->mbr_type) && pm_disk_has_openbsd_label(&sim)) {
			snprintf(err, errlen,
			    "Operacja %zu: dysk ma już kontener OpenBSD. "
			    "Jeden disklabel opisuje dysk; usuń istniejący "
			    "kontener przed utworzeniem nowego", i + 1);
			pm_disk_free(&sim);
			return -1;
		}
		if (caps->device_backend &&
		    (op->kind == PM_OP_FORMAT || op->kind == PM_OP_GROWFS ||
		    (op->kind == PM_OP_RESIZE && op->grow_fs))) {
			PmPartition *tp = NULL;
			char letter = '\0';

			(void)find_part(&sim, op->target_id, &tp, NULL);
			if (tp != NULL)
				letter = pm_partition_device_letter(tp);
			if (tp != NULL && op->kind == PM_OP_FORMAT &&
			    (tp->has_label || tp->child_count > 0 ||
			    pm_is_mbr_extended(tp) ||
			    pm_type_is_openbsd(tp->type, tp->type_guid,
			    tp->mbr_type))) {
				snprintf(err, errlen,
				    "Operacja %zu: nie można formatować "
				    "kontenera OpenBSD %s; wybierz "
				    "partycję wewnętrzną", i + 1, tp->id);
				pm_disk_free(&sim);
				return -1;
			}
			if (tp != NULL && op->kind != PM_OP_FORMAT &&
			    strcasecmp(tp->fs, "ffs") == 0 &&
			    (tp->kind != PM_KIND_LABEL || pm_label_letter(tp) == '\0')) {
				snprintf(err, errlen,
				    "Operacja %zu: growfs działa tylko "
				    "na partycjach disklabel a-p", i + 1);
				pm_disk_free(&sim);
				return -1;
			}
			/*
			 * FORMAT na partycji GPT/MBR bez znanej litery:
			 * jeśli dysk ma kontener OpenBSD, o literach
			 * decyduje jego disklabel. Backend dopisuje
			 * jednak wpisy aliasu i-p dla partycji spoza
			 * kontenera (jak instalator OpenBSD na dyskach
			 * dual-boot), więc litera powstanie po zapisie
			 * - o ile w etykiecie jest wolne miejsce.
			 * Odmawiamy tylko wtedy, gdy liter i-p brakuje.
			 */
			if (tp != NULL && op->kind == PM_OP_FORMAT &&
			    letter == '\0' && tp->kind != PM_KIND_LABEL &&
			    pm_disk_has_openbsd_label(&sim) &&
			    !pm_disk_foreign_alias_capacity(&sim)) {
				snprintf(err, errlen,
				    "Operacja %zu: partycja %s leży poza "
				    "kontenerem OpenBSD, a w disklabelu "
				    "nie ma już wolnej litery i-p na "
				    "wpis aliasu. Usuń zbędne wpisy lub "
				    "utwórz partycję wewnątrz kontenera",
				    i + 1, tp->id[0] ? tp->id :
				    op->target_id);
				pm_disk_free(&sim);
				return -1;
			}
			/*
			 * GROW na partycji GPT/MBR bez litery: resize2fs,
			 * ntfsresize, FAT i zewnętrzne narzędzia rosną
			 * wyłącznie na urządzeniu /dev/sdXl, więc backend
			 * musi rozwiązać literę po zapisie tablicy. Tylko
			 * swap i exFAT rosną na surowym urządzeniu
			 * z offsetem. Gdy sloty i-p są zajęte, alias nie
			 * powstanie i backend zapisałby już nowe granice,
			 * zanim odmówiłby powiększenia FS - dlatego
			 * odmawiamy z góry, tak samo jak przy FORMAT.
			 */
			if (tp != NULL &&
			    (op->kind == PM_OP_GROWFS ||
			    (op->kind == PM_OP_RESIZE && op->grow_fs)) &&
			    letter == '\0' && tp->kind != PM_KIND_LABEL &&
			    !(op->kind == PM_OP_RESIZE && op->grow_fs &&
			    (strcasecmp(tp->fs, "linux-swap") == 0 ||
			    strcasecmp(tp->fs, "exFAT") == 0)) &&
			    pm_disk_has_openbsd_label(&sim) &&
			    !pm_disk_foreign_alias_capacity(&sim)) {
				snprintf(err, errlen,
				    "Operacja %zu: partycja %s nie ma litery "
				    "urządzenia, a w disklabelu nie ma już wolnej "
				    "litery i-p na wpis aliasu. Powiększenie systemu "
				    "plików wymaga urządzenia /dev; granice nie "
				    "zostały zmienione",
				    i + 1, tp->id[0] ? tp->id :
				    op->target_id);
				pm_disk_free(&sim);
				return -1;
			}
		}
		if (caps->device_backend && op->kind == PM_OP_FORMAT &&
		    !pm_fs_available(op->fs, 0)) {
			snprintf(err, errlen,
			    "Operacja %zu: brak narzędzia do formatowania %s",
			    i + 1, op->fs);
			pm_disk_free(&sim);
			return -1;
		}

		if (pm_op_apply_model(&sim, &plan->ops[i], op_err,
		    sizeof op_err) != 0) {
			snprintf(err, errlen, "Operacja %zu: %s", i + 1, op_err);
			pm_disk_free(&sim);
			return -1;
		}
	}
	if (pm_disk_validate(&sim, op_err, sizeof op_err) != 0) {
		snprintf(err, errlen, "Po operacjach model jest niespójny: %s",
		    op_err);
		pm_disk_free(&sim);
		return -1;
	}
	if (sim.scheme == PM_SCHEME_MBR && sim.part_count > 4) {
		snprintf(err, errlen, "MBR może mieć maksymalnie 4 partycje");
		pm_disk_free(&sim);
		return -1;
	}
	if (sim.scheme == PM_SCHEME_GPT &&
	    sim.part_count > (sim.gpt_entry_count != 0 ? sim.gpt_entry_count :
	    PM_IMAGE_MAX_PARTS)) {
		snprintf(err, errlen, "Zbyt wiele partycji GPT");
		pm_disk_free(&sim);
		return -1;
	}
	pm_disk_free(&sim);
	return 0;
}

static int
copy_file(const char *src, const char *dst, uint64_t size,
    PmDisk *disk, const PmPlan *plan, uint64_t skip_off, uint64_t skip_len,
    char *err, size_t errlen)
{
	static char buf[1024 * 1024];
	int in, out;
	uint64_t pos = 0, limit = 0;
	size_t i;
	ssize_t n = 0;
	int skip = 0;
	unsigned percent = 0;

	for (i = 0; i < plan->count; i++)
		if (plan->ops[i].kind == PM_OP_FORMAT)
			skip = 1;
		else if (plan->ops[i].kind == PM_OP_RESIZE ||
		    plan->ops[i].kind == PM_OP_GROWFS) {
			skip = 0;
			break;
		}
	if (pm_plan_has_data_move(plan))
		skip = 0;
	if (skip)
		pm_format_progress(PM_FMT_CLONE, 0);
	in = open(src, O_RDONLY | O_CLOEXEC);
	if (in < 0) {
		snprintf(err, errlen, "open %s: %s", src, strerror(errno));
		return -1;
	}
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_EXCL | O_CLOEXEC, 0600);
	if (out < 0) {
		snprintf(err, errlen, "open %s: %s", dst, strerror(errno));
		close(in);
		return -1;
	}
	/* Leave fresh FORMAT destinations as holes in the atomic copy. */
	while (pos < size) {
		ssize_t done = 0;
		size_t want;

		if (pos == limit) {
			limit = size;
			if (skip_len > 0 && skip_off <= size && skip_len <= size - skip_off) {
				if (pos == skip_off) {
					pos += skip_len;
					limit = pos;
					continue;
				}
				if (skip_off > pos && skip_off < limit)
					limit = skip_off;
			}
			for (i = 0; skip && i < plan->count; i++) {
				PmPartition *p;

				if (plan->ops[i].kind != PM_OP_FORMAT ||
				    find_part(disk, plan->ops[i].target_id, &p, NULL) ||
				    p->start < pos || p->start >= limit || !p->size ||
				    p->size > size - p->start)
					continue;
				if (p->start == pos) {
					pos += p->size;
					limit = pos;
					break;
				}
				limit = p->start;
			}
			if (pos == limit)
				continue;
		}
		want = limit - pos < sizeof buf ? limit - pos : sizeof buf;
		n = pread(in, buf, want, pos);
		if (n <= 0) {
			if (!n)
				errno = EIO;
			goto fail;
		}
		{
			const uint64_t *zw = (const uint64_t *)(const void *)buf;
			size_t zwn = (size_t)n / sizeof(uint64_t), zi;
			const unsigned char *zp = (const unsigned char *)buf;
			int nz = 0;
			for (zi = 0; zi < zwn; zi++) {
				if (zw[zi] != 0) {
					nz = 1;
					break;
				}
			}
			for (zi = zwn * sizeof(uint64_t); !nz && zi < (size_t)n; zi++) {
				if (zp[zi] != 0) {
					nz = 1;
					break;
				}
			}
			while (nz && done < n) {
				ssize_t w = pwrite(out, buf + done, (size_t)(n - done),
				    pos + done);

				if (w <= 0) {
					snprintf(err, errlen, "Zapis kopii: %s",
					    strerror(errno));
					close(in);
					close(out);
					unlink(dst);
					return -1;
				}
				done += w;
			}
		}
		pos += n;
		if (skip && percent < (unsigned)(9.0 * pos / size)) {
			percent = (unsigned)(9.0 * pos / size);
			pm_format_progress(PM_FMT_CLONE, percent);
		}
	}
	if (ftruncate(out, size)) {
fail:
		snprintf(err, errlen, "Odczyt kopii: %s", strerror(errno));
		close(in);
		close(out);
		unlink(dst);
		return -1;
	}
	if (fsync(out) != 0) {
		snprintf(err, errlen, "fsync kopii: %s", strerror(errno));
		close(in);
		close(out);
		unlink(dst);
		return -1;
	}
	close(in);
	close(out);
	return 0;
}

int
pm_verify_reload(const PmDisk *expected, const PmDisk *loaded,
    int device, char *err, size_t errlen)
{
	size_t i, j;

	if (expected->scheme != loaded->scheme) {
		if (device)
			snprintf(err, errlen,
			    "Weryfikacja: niezgodna tablica po zapisie");
		else
			snprintf(err, errlen,
			    "Weryfikacja: oczekiwano układu %s, odczytano %s",
			    pm_scheme_name(expected->scheme),
			    pm_scheme_name(loaded->scheme));
		return -1;
	}
	if (expected->part_count != loaded->part_count) {
		if (device)
			snprintf(err, errlen,
			    "Weryfikacja: niezgodna tablica po zapisie");
		else
			snprintf(err, errlen,
			    "Weryfikacja: oczekiwano %zu partycji, odczytano %zu",
			    expected->part_count, loaded->part_count);
		return -1;
	}
	for (i = 0; i < expected->part_count; i++) {
		const PmPartition *p = &expected->parts[i];
		const PmPartition *q = NULL;
		size_t k;

		for (k = 0; k < loaded->part_count; k++) {
			if (strcmp(p->id, loaded->parts[k].id) == 0) {
				q = &loaded->parts[k];
				break;
			}
		}
		if (q == NULL || p->start != q->start || p->size != q->size) {
			snprintf(err, errlen,
			    device ? "Weryfikacja: niezgodna partycja %s" :
			    "Weryfikacja: niezgodność partycji %s", p->id);
			return -1;
		}
		if (p->child_count != q->child_count) {
			snprintf(err, errlen,
			    "Weryfikacja: niezgodna liczba partycji disklabel "
			    "w %s", p->id);
			return -1;
		}
		for (j = 0; j < p->child_count; j++) {
			const PmPartition *a = &p->children[j];
			const PmPartition *b = NULL;

			for (k = 0; k < q->child_count; k++) {
				if (pm_same_label_part(a, &q->children[k])) {
					b = &q->children[k];
					break;
				}
			}
			if (b == NULL || a->start != b->start ||
			    a->size != b->size) {
				snprintf(err, errlen,
				    device ? "Weryfikacja: niezgodna partycja %s" :
				    "Weryfikacja: niezgodność partycji %s", a->id);
				return -1;
			}
		}
	}
	return 0;
}

int
pm_plan_execute_image(const char *path, const PmDisk *disk,
    const PmPlan *plan, PmDisk *out, char *err, size_t errlen)
{
	PmBackendCaps caps;
	PmDisk final;
	PmDiskList list;
	char tmppath[PM_TEXT_LEN * 2 + 64];
	char fsdet[32];
	size_t i;
	struct stat lst;
	int fd, formatted = 0, native_shrunk = 0;

	if (path == NULL || disk == NULL || plan == NULL || out == NULL)
		return -1;
	if (lstat(path, &lst) != 0 || !S_ISREG(lst.st_mode)) {
		snprintf(err, errlen,
		    "Zapis obrazu wymaga zwykłego pliku (bez symlinków)");
		return -1;
	}
	pm_backend_caps_probe(&caps);
	caps.image_backend = 1;
	if (pm_plan_validate(disk, plan, &caps, err, errlen) != 0)
		return -1;
	/* Only RESIZE needs this additional preservation check. Geometry is
	 * compared without requiring optional GUID fields absent from fdisk. */
	for (i = 0; i < plan->count; i++) {
		PmDiskList fresh;
		int same;
		if (plan->ops[i].kind != PM_OP_RESIZE) continue;
		pm_disklist_init(&fresh);
		if (pm_image_load(path, &fresh, err, errlen) != 0 || fresh.count != 1) {
			pm_disklist_clear(&fresh); return -1;
		}
		same = fresh.disks[0].sector_size == disk->sector_size &&
		    fresh.disks[0].size == disk->size &&
		    pm_verify_reload(disk, &fresh.disks[0], 0, err, errlen) == 0;
		if (same && pm_plan_validate(&fresh.disks[0], plan, &caps, err, errlen) != 0) {
			pm_disklist_clear(&fresh); return -1;
		}
		pm_disklist_clear(&fresh);
		if (!same) {
			snprintf(err, errlen, "Obraz zmienił geometrię od przygotowania planu; odśwież model");
			return -1;
		}
		break;
	}
	if (pm_disk_clone(&final, disk) != 0) {
		snprintf(err, errlen, "Brak pamięci");
		return -1;
	}
	for (i = 0; i < plan->count; i++) {
		if (pm_op_apply_model(&final, &plan->ops[i], err, errlen) != 0) {
			pm_disk_free(&final);
			return -1;
		}
	}
	if (snprintf(tmppath, sizeof tmppath, "%s.pmtmp.%ld", path,
	    (long)getpid()) >= (int)sizeof tmppath) {
		snprintf(err, errlen, "Ścieżka obrazu jest zbyt długa");
		pm_disk_free(&final);
		return -1;
	}
	{
		uint64_t skip_off = 0, skip_len = 0;
		if (plan->count == 1 && plan->ops[0].kind == PM_OP_RESIZE) {
			PmPartition *so = NULL, *sn = NULL;
			(void)find_part((PmDisk *)disk, plan->ops[0].target_id, &so, NULL);
			(void)find_part(&final, plan->ops[0].target_id, &sn, NULL);
			if (so != NULL && sn != NULL && sn->size < so->size &&
			    pm_fs_can_shrink_offline(so->fs, 1)) {
				skip_off = so->start;
				skip_len = so->size;
			}
		}
		(void)unlink(tmppath);
		if (copy_file(path, tmppath, lst.st_size, &final, plan,
		    skip_off, skip_len, err, errlen) != 0) {
			pm_disk_free(&final);
			return -1;
		}
	}
	if (pm_plan_has_data_move(plan) || pm_plan_has_left_resize(disk, plan)) {
		int left_resize = pm_plan_has_left_resize(disk, plan);
		int mfd = open(tmppath, O_RDWR | O_CLOEXEC), moved = 0;

		if (mfd < 0) {
			snprintf(err, errlen, "MOVE: nie można otworzyć kopii obrazu: %s",
			    strerror(errno));
			unlink(tmppath);
			pm_disk_free(&final);
			return -1;
		}
		if (pm_plan_exec_moves(mfd, disk, plan, NULL, NULL, &moved,
		    err, errlen) != 0) {
			if (left_resize) {
				char detail[384];
				snprintf(detail, sizeof detail, "%s", err);
				snprintf(err, errlen,
				    "RESIZE w lewo — etap 1/2 (MOVE) nie powiódł się: %s "
				    "(etap 2/2 GROW zatrzymany; obraz źródłowy bez zmian)",
				    detail);
			}
			close(mfd);
			unlink(tmppath);
			pm_disk_free(&final);
			return -1;
		}
		close(mfd);
	}
	for (i = 0; i < plan->count; i++) {
		const PmOperation *ro = &plan->ops[i];
		PmPartition *old = NULL, *newp = NULL;
		int ext, shrink, moved_left;
		if (ro->kind != PM_OP_RESIZE)
			continue;
		(void)find_part((PmDisk *)disk, ro->target_id, &old, NULL);
		(void)find_part(&final, ro->target_id, &newp, NULL);
		if (old == NULL || newp == NULL) {
			snprintf(err, errlen, "RESIZE nowej/usuniętej partycji wymaga osobnego APPLY");
			unlink(tmppath); pm_disk_free(&final); return -1;
		}
		if (pm_is_mbr_extended(old))
			continue;
		moved_left = pm_op_is_left_resize(disk, ro);
		ext = strcasecmp(old->fs, "ext2") == 0 || strcasecmp(old->fs, "ext3") == 0 || strcasecmp(old->fs, "ext4") == 0;
		{
			PmPartition srcp = *old;
			int ntfs_fs = strcasecmp(old->fs, "NTFS") == 0;
			int fat_fs = pm_fs_is_fat(old->fs) && (strcasecmp(old->fs, "FAT12") != 0 || ro->grow_fs);
			int ext_grow = ro->grow_fs && pm_fs_can_grow(old->fs, 1);
			int native_shrink = (newp->size < old->size) && pm_fs_can_shrink_native(old->fs, 1);
			int offline_shrink = (newp->size < old->size) && pm_fs_can_shrink_offline(old->fs, 1);
			int fs_resizable = ext || ntfs_fs || fat_fs || ext_grow || native_shrink || offline_shrink;

			if (moved_left) {
				if (!fs_resizable || !ro->grow_fs) {
					snprintf(err, errlen,
					    "RESIZE w lewo — system plików %s nie obsługuje etapu 2/2 (GROW)",
					    old->fs[0] ? old->fs : "(brak)");
					unlink(tmppath); pm_disk_free(&final); return -1;
				}
				srcp.start = newp->start;
			}
			shrink = newp->size < old->size;
			if (shrink) {
				char actual[32] = "";
				pm_image_probe_fs(path, old, actual, sizeof actual);
				if ((fs_resizable && !pm_fs_matches(actual, old->fs)) ||
				    (!fs_resizable && actual[0] != '\0')) {
					snprintf(err, errlen, "Wykryto FS %s; odmowa przycięcia bez bezpiecznego RESIZE", actual[0] ? actual : "brak");
					unlink(tmppath); pm_disk_free(&final); return -1;
				}
			}
			if (shrink && !fs_resizable) {
				fd = open(path, O_RDONLY | O_CLOEXEC);
				if (pm_partition_zero_fd(fd, old, err, errlen) != 0) {
					if (fd >= 0) close(fd);
					unlink(tmppath); pm_disk_free(&final); return -1;
				}
				close(fd);
			}
			if (native_shrink || offline_shrink)
				native_shrunk = 1;
			if (offline_shrink) {
				uint32_t ss = old->sector_size != 0 ? old->sector_size : 512;
				if (pm_bsd_migrate_shrink_guarded(path, old->start, old->size,
				    newp->size, old->fs, ss, 1, tmppath, old->start,
				    ro->backup_dir, NULL, 0, NULL, NULL, err, errlen) != 0) {
					unlink(tmppath);
					pm_disk_free(&final);
					return -1;
				}
			} else if (fs_resizable && (shrink || ro->grow_fs) &&
			    pm_image_resize_partition(tmppath, &srcp, newp->size, err, errlen) != 0) {
				if (moved_left) {
					char detail[384];
					snprintf(detail, sizeof detail, "%s", err);
					snprintf(err, errlen,
					    "RESIZE w lewo — etap 2/2 (GROW) nie powiódł się "
					    "po wykonaniu etapu 1/2 (MOVE) w kopii roboczej: %s "
					    "(kopia robocza odrzucona; obraz źródłowy bez zmian)",
					    detail);
				}
				unlink(tmppath); pm_disk_free(&final); return -1;
			}
		}
	}
	for (i = 0; i < plan->count; i++) {
		PmPartition *p = NULL;

		if (plan->ops[i].kind != PM_OP_FORMAT)
			continue;
		{
			size_t j, k;
			int found = 0;

			for (j = 0; j < final.part_count && !found; j++) {
				if (strcmp(final.parts[j].id,
				    plan->ops[i].target_id) == 0) {
					p = &final.parts[j];
					found = 1;
				}
				for (k = 0; k < final.parts[j].child_count; k++) {
					if (strcmp(final.parts[j].children[k].id,
					    plan->ops[i].target_id) == 0) {
						p = &final.parts[j].children[k];
						found = 1;
					}
				}
			}
		}
		if (p == NULL) {
			snprintf(err, errlen,
			    "Nie znaleziono partycji do formatowania: %s",
			    plan->ops[i].target_id);
			unlink(tmppath);
			pm_disk_free(&final);
			return -1;
		}
		formatted = 1;
		if (pm_image_format_partition(tmppath, p, plan->ops[i].fs,
		    err, errlen) != 0) {
			unlink(tmppath);
			pm_disk_free(&final);
			return -1;
		}
	}
	/*
	 * Tablicę i disklabel zapisujemy PO formatowaniu. makefs tworzy
	 * pełny obraz systemu plików (łącznie z 8 KiB bloku startowego),
	 * więc wcześniejszy zapis etykiety zostałby nadpisany zerami
	 * i jądro nie zobaczyłoby partycji a ani aliasu i.
	 */
	if (formatted)
		pm_format_progress(PM_FMT_SYNC, 94);
	else if (native_shrunk)
		pm_format_progress(PM_SHRINK_BOUNDS, 88);
	if (disk->scheme == PM_SCHEME_GPT && final.scheme == PM_SCHEME_GPT &&
	    disk->part_count > 0) {
		int gfd = open(tmppath, O_RDONLY | O_CLOEXEC);
		if (gfd >= 0) {
			(void)pm_image_gpt_metadata_fd(gfd, disk, &final,
			    err, errlen);
			close(gfd);
		}
	}
	if (pm_image_write(tmppath, &final, err, errlen) != 0) {
		unlink(tmppath);
		pm_disk_free(&final);
		return -1;
	}
	fd = open(tmppath, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		(void)fsync(fd);
		close(fd);
	}
	/* Najpierw weryfikujemy obraz tymczasowy; oryginał zostaje nietknięty
	 * do momentu, gdy nowa tablica i systemy plików są potwierdzone. */
	if (formatted)
		pm_format_progress(PM_FMT_RELOAD, 98);
	else if (native_shrunk)
		pm_format_progress(PM_SHRINK_RELOAD, 96);
	pm_disklist_init(&list);
	if (pm_image_load(tmppath, &list, err, errlen) != 0 ||
	    list.count != 1) {
		unlink(tmppath);
		pm_disk_free(&final);
		pm_disklist_clear(&list);
		return -1;
	}
	if (pm_verify_reload(&final, &list.disks[0], 0, err, errlen) != 0) {
		pm_disk_free(&final);
		pm_disklist_clear(&list);
		return -1;
	}
	for (i = 0; i < plan->count; i++) {
		size_t j, k;
		const PmPartition *p = NULL;

		if (plan->ops[i].kind != PM_OP_FORMAT)
			continue;
		for (j = 0; j < list.disks[0].part_count && p == NULL; j++) {
			if (strcmp(list.disks[0].parts[j].id,
			    plan->ops[i].target_id) == 0)
				p = &list.disks[0].parts[j];
			for (k = 0; k < list.disks[0].parts[j].child_count; k++) {
				if (strcmp(list.disks[0].parts[j].children[k].id,
				    plan->ops[i].target_id) == 0)
					p = &list.disks[0].parts[j].children[k];
			}
		}
		if (p == NULL) {
			snprintf(err, errlen,
			    "FORMAT FAILED: weryfikacja formatowania nie znalazła partycji %s",
			    plan->ops[i].target_id);
			pm_disk_free(&final);
			pm_disklist_clear(&list);
			return -1;
		}
		if (pm_image_verify_format(tmppath, p, plan->ops[i].fs,
		    fsdet, sizeof fsdet) != 0) {
			snprintf(err, errlen,
			    "FORMAT FAILED: weryfikacja %s nie potwierdziła systemu "
			    "plików %s (wykryto %s)", p->id,
			    plan->ops[i].fs, fsdet[0] ? fsdet : "brak");
			pm_disk_free(&final);
			pm_disklist_clear(&list);
			return -1;
		}
	}
	if (rename(tmppath, path) != 0) {
		snprintf(err, errlen, "rename obrazu nie powiódł się: %s",
		    strerror(errno));
		unlink(tmppath);
		pm_disk_free(&final);
		pm_disklist_clear(&list);
		return -1;
	}
	if (pm_disk_clone(out, &list.disks[0]) != 0) {
		snprintf(err, errlen, "Brak pamięci na wynik");
		pm_disk_free(&final);
		pm_disklist_clear(&list);
		return -1;
	}
	pm_disk_free(&final);
	pm_disklist_clear(&list);
	return 0;
}

static void
hash_bytes(uint64_t *h, const void *data, size_t len)
{
	const unsigned char *p = data;
	size_t i;

	for (i = 0; i < len; i++) {
		*h ^= p[i];
		*h *= 1099511628211ULL;
	}
}

static void
hash_u64(uint64_t *h, uint64_t v)
{
	unsigned char b[8];
	int i;

	for (i = 0; i < 8; i++)
		b[i] = (unsigned char)(v >> (i * 8));
	hash_bytes(h, b, sizeof b);
}

static void
hash_part(uint64_t *h, const PmPartition *p)
{
	size_t i;

	hash_bytes(h, p->id, strlen(p->id));
	hash_bytes(h, p->type, strlen(p->type));
	hash_bytes(h, p->type_guid, strlen(p->type_guid));
	hash_u64(h, p->kind);
	hash_u64(h, p->index);
	hash_u64(h, p->start);
	hash_u64(h, p->size);
	hash_u64(h, p->mbr_type);
	hash_u64(h, p->start_known);
	hash_u64(h, p->size_known);
	hash_u64(h, p->child_count);
	for (i = 0; i < p->child_count; i++)
		hash_part(h, &p->children[i]);
}

uint64_t
pm_disk_fingerprint(const PmDisk *disk)
{
	uint64_t h = 1469598103934665603ULL;
	size_t i;

	if (disk == NULL)
		return 0;
	hash_u64(&h, disk->scheme);
	hash_u64(&h, disk->sector_size);
	hash_u64(&h, disk->total_sectors);
	hash_u64(&h, disk->size);
	hash_u64(&h, disk->first_usable_lba);
	hash_u64(&h, disk->last_usable_lba);
	for (i = 0; disk->duid[i] != '\0'; i++)
		hash_u64(&h, (unsigned char)disk->duid[i]);
	for (i = 0; disk->gpt_disk_guid[i] != '\0'; i++)
		hash_u64(&h, (unsigned char)disk->gpt_disk_guid[i]);
	hash_u64(&h, disk->part_count);
	for (i = 0; i < disk->part_count; i++)
		hash_part(&h, &disk->parts[i]);
	return h;
}

static void
field_escape(const char *in, char *out, size_t outlen)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t o = 0;
	const unsigned char *p = (const unsigned char *)in;

	if (outlen == 0)
		return;
	if (in == NULL) {
		out[0] = '\0';
		return;
	}
	while (*p != '\0') {
		if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.') {
			if (o + 1 >= outlen)
				break;
			out[o++] = (char)*p;
		} else {
			if (o + 3 >= outlen)
				break;
			out[o++] = '%';
			out[o++] = hex[*p >> 4];
			out[o++] = hex[*p & 15];
		}
		p++;
	}
	out[o] = '\0';
}

static int
hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

static int
field_unescape(const char *in, char *out, size_t outlen)
{
	size_t o = 0;

	if (outlen == 0)
		return -1;
	while (*in != '\0') {
		int hi, lo;

		if (o + 1 >= outlen)
			return -1;
		if (*in != '%') {
			out[o++] = *in++;
			continue;
		}
		if (in[1] == '\0' || in[2] == '\0')
			return -1;
		hi = hexval((unsigned char)in[1]);
		lo = hexval((unsigned char)in[2]);
		if (hi < 0 || lo < 0)
			return -1;
		out[o++] = (char)((hi << 4) | lo);
		in += 3;
	}
	out[o] = '\0';
	return 0;
}

static int
parse_u64(const char *s, uint64_t *out)
{
	char *end = NULL;
	unsigned long long v;

	if (s == NULL || *s == '\0')
		return -1;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0')
		return -1;
	*out = (uint64_t)v;
	return 0;
}

static int
valid_device_name(const char *dev)
{
	size_t i, len;

	if (dev == NULL)
		return 0;
	len = strlen(dev);
	if (len < 2 || len > 15 || !islower((unsigned char)dev[0]))
		return 0;
	for (i = 1; i < len; i++) {
		if (!islower((unsigned char)dev[i]) &&
		    !isdigit((unsigned char)dev[i]))
			return 0;
	}
	return 1;
}

int
pm_backup_dir_validate(const char *dir, const PmDisk *disk,
    const PmPartition *part, uint64_t *avail_bytes, char *err, size_t errlen)
{
	struct stat st;
	struct statfs sfs;
	struct statvfs svfs;
	const char *p;

	if (avail_bytes != NULL)
		*avail_bytes = 0;
	if (err != NULL && errlen > 0)
		err[0] = '\0';
	if (dir == NULL || dir[0] != '/') {
		if (err != NULL)
			snprintf(err, errlen,
			    "Katalog kopii dump musi być ścieżką bezwzględną (zaczynać się od /)");
		return -1;
	}
	for (p = dir; *p != '\0'; p++) {
		if (p[0] == '.' && p[1] == '.' &&
		    (p == dir || p[-1] == '/') &&
		    (p[2] == '\0' || p[2] == '/')) {
			if (err != NULL)
				snprintf(err, errlen,
				    "Katalog kopii dump nie może zawierać '..'");
			return -1;
		}
	}
	if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
		if (err != NULL)
			snprintf(err, errlen,
			    "Katalog kopii dump nie istnieje lub nie jest katalogiem: %s", dir);
		return -1;
	}
	if (statfs(dir, &sfs) != 0) {
		if (err != NULL)
			snprintf(err, errlen,
			    "Nie można sprawdzić systemu plików katalogu %s: %s",
			    dir, strerror(errno));
		return -1;
	}
	if (disk != NULL && disk->name[0] != '\0' &&
	    strncmp(sfs.f_mntfromname, "/dev/", 5) == 0) {
		char bdisk[PM_NAME_LEN], blet[4];
		char tlet = pm_partition_device_letter(part);

		if (pm_dev_to_disk(sfs.f_mntfromname, bdisk, sizeof bdisk,
		    blet, sizeof blet) == 0 && strcmp(bdisk, disk->name) == 0 &&
		    (tlet == '\0' || blet[0] == tlet)) {
			if (err != NULL)
				snprintf(err, errlen,
				    "Katalog kopii dump (%s) nie może znajdować się na "
				    "zmniejszanej partycji (%s)", dir, sfs.f_mntfromname);
			return -1;
		}
	}
	if (statvfs(dir, &svfs) != 0) {
		if (err != NULL)
			snprintf(err, errlen,
			    "Nie można sprawdzić wolnego miejsca w %s: %s",
			    dir, strerror(errno));
		return -1;
	}
	if (avail_bytes != NULL)
		*avail_bytes = (uint64_t)svfs.f_bavail * (uint64_t)svfs.f_frsize;
	return 0;
}

int
pm_plan_save(const char *path, const char *device, const PmDisk *base,
    const PmPlan *plan, char *err, size_t errlen)
{
	char line[4096];
	char target[PM_NAME_LEN * 3], parent[PM_NAME_LEN * 3];
	char type[PM_TYPE_LEN * 3], fs[PM_TYPE_LEN * 3];
	char name[PM_TEXT_LEN * 3], bdir[PM_TEXT_LEN * 3];
	char pid[PM_IDENTITY_LEN + 8], psrc[32];
	FILE *fp;
	int fd;
	size_t i;

	if (path == NULL || device == NULL || base == NULL || plan == NULL) {
		snprintf(err, errlen, "Nieprawidłowe parametry planu");
		return -1;
	}
	if (plan->count == 0 || plan->count > PM_MAX_OPS) {
		snprintf(err, errlen, "Nieprawidłowa liczba operacji");
		return -1;
	}
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) {
		snprintf(err, errlen, "Nie można utworzyć planu: %s",
		    strerror(errno));
		return -1;
	}
	fp = fdopen(fd, "w");
	if (fp == NULL) {
		close(fd);
		unlink(path);
		snprintf(err, errlen, "fdopen planu: %s", strerror(errno));
		return -1;
	}
	/*
	 * Tozsamosc nosnika (K-02). Plan jest zwiazany z zawartoscia
	 * konkretnego nosnika, nie tylko z nazwa, rozmiarem i tablica.
	 * Jesli model nie ma tozsamosci surowej (np. odczyt przez stary
	 * pomocnik), uzywamy identyfikatorow DUID/GUID. Brak jakiegokolwiek
	 * identyfikatora jest zapisywany jawnie jako "none"; taki plan
	 * bedzie odrzucony przez backend przed zapisem.
	 */
	{
		char idbuf[PM_IDENTITY_LEN];

		if (pm_identity_valid(base->identity)) {
			snprintf(pid, sizeof pid, "%s", base->identity);
			snprintf(psrc, sizeof psrc, "%s",
			    base->identity_source[0] != '\0' ?
			    base->identity_source : PM_IDENTITY_SRC_RAW);
		} else if (pm_identity_model(base, idbuf,
		    sizeof idbuf) == 0) {
			snprintf(pid, sizeof pid, "%s", idbuf);
			snprintf(psrc, sizeof psrc, "%s",
			    PM_IDENTITY_SRC_MODEL);
		} else {
			snprintf(pid, sizeof pid, "none");
			snprintf(psrc, sizeof psrc, "%s",
			    PM_IDENTITY_SRC_NONE);
		}
	}
	fprintf(fp, "PMPLAN 2\n");
	fprintf(fp, "device=%s\n", device);
	fprintf(fp, "size=%llu\n", (unsigned long long)base->size);
	fprintf(fp, "total=%llu\n",
	    (unsigned long long)base->total_sectors);
	fprintf(fp, "first=%llu\n",
	    (unsigned long long)base->first_usable_lba);
	fprintf(fp, "last=%llu\n",
	    (unsigned long long)base->last_usable_lba);
	fprintf(fp, "sector=%u\n", base->sector_size);
	fprintf(fp, "scheme=%d\n", (int)base->scheme);
	fprintf(fp, "identity=%s\n", pid);
	fprintf(fp, "identity_source=%s\n", psrc);
	fprintf(fp, "fingerprint=%016llx\n",
	    (unsigned long long)pm_disk_fingerprint(base));
	fprintf(fp, "count=%zu\n", plan->count);
	for (i = 0; i < plan->count; i++) {
		const PmOperation *op = &plan->ops[i];

		field_escape(op->target_id, target, sizeof target);
		field_escape(op->parent_id, parent, sizeof parent);
		field_escape(op->type, type, sizeof type);
		field_escape(op->fs, fs, sizeof fs);
		field_escape(op->name, name, sizeof name);
		field_escape(op->backup_dir, bdir, sizeof bdir);
		if (op->backup_dir[0] != '\0')
			snprintf(line, sizeof line,
			    "op=kind=%d|level=%d|target=%s|parent=%s|start=%llu|"
			    "size=%llu|type=%s|guid=%s|mbr=%u|fs=%s|name=%s|grow=%d|backup=%s\n",
			    (int)op->kind, (int)op->level, target, parent,
			    (unsigned long long)op->start_lba,
			    (unsigned long long)op->size_lba, type,
			    op->type_guid, op->mbr_type, fs, name, op->grow_fs, bdir);
		else
			snprintf(line, sizeof line,
			    "op=kind=%d|level=%d|target=%s|parent=%s|start=%llu|"
			    "size=%llu|type=%s|guid=%s|mbr=%u|fs=%s|name=%s|grow=%d\n",
			    (int)op->kind, (int)op->level, target, parent,
			    (unsigned long long)op->start_lba,
			    (unsigned long long)op->size_lba, type,
			    op->type_guid, op->mbr_type, fs, name, op->grow_fs);
		fputs(line, fp);
	}
	if (fflush(fp) != 0 || fsync(fileno(fp)) != 0) {
		snprintf(err, errlen, "Zapis planu: %s", strerror(errno));
		fclose(fp);
		unlink(path);
		return -1;
	}
	if (fclose(fp) != 0) {
		snprintf(err, errlen, "Zamknięcie planu: %s", strerror(errno));
		unlink(path);
		return -1;
	}
	return 0;
}

static int
parse_op_line(char *line, PmOperation *op)
{
	char *save = NULL, *tok;
	int seen_kind = 0;

	memset(op, 0, sizeof *op);
	tok = strtok_r(line, "|", &save);
	while (tok != NULL) {
		char *eq = strchr(tok, '=');
		char *key, *val;
		uint64_t num;

		if (eq == NULL)
			return -1;
		*eq = '\0';
		key = tok;
		val = eq + 1;
		if (strcmp(key, "kind") == 0) {
			if (parse_u64(val, &num) != 0 || num < 1 || num > 8)
				return -1;
			op->kind = (PmOpKind)num;
			seen_kind = 1;
		} else if (strcmp(key, "level") == 0) {
			if (parse_u64(val, &num) != 0 || num > 3)
				return -1;
			op->level = (PmKind)num;
		} else if (strcmp(key, "target") == 0) {
			if (field_unescape(val, op->target_id,
			    sizeof op->target_id) != 0)
				return -1;
		} else if (strcmp(key, "parent") == 0) {
			if (field_unescape(val, op->parent_id,
			    sizeof op->parent_id) != 0)
				return -1;
		} else if (strcmp(key, "start") == 0) {
			if (parse_u64(val, &op->start_lba) != 0)
				return -1;
		} else if (strcmp(key, "size") == 0) {
			if (parse_u64(val, &op->size_lba) != 0)
				return -1;
		} else if (strcmp(key, "type") == 0) {
			if (field_unescape(val, op->type,
			    sizeof op->type) != 0)
				return -1;
		} else if (strcmp(key, "guid") == 0) {
			if (field_unescape(val, op->type_guid,
			    sizeof op->type_guid) != 0)
				return -1;
		} else if (strcmp(key, "mbr") == 0) {
			if (parse_u64(val, &num) != 0 || num > 255)
				return -1;
			op->mbr_type = (unsigned int)num;
		} else if (strcmp(key, "fs") == 0) {
			if (field_unescape(val, op->fs, sizeof op->fs) != 0)
				return -1;
		} else if (strcmp(key, "name") == 0) {
			if (field_unescape(val, op->name,
			    sizeof op->name) != 0)
				return -1;
		} else if (strcmp(key, "grow") == 0) {
			if (parse_u64(val, &num) != 0 || num > 1)
				return -1;
			op->grow_fs = (int)num;
		} else if (strcmp(key, "backup") == 0) {
			if (field_unescape(val, op->backup_dir,
			    sizeof op->backup_dir) != 0)
				return -1;
		} else {
			return -1;
		}
		tok = strtok_r(NULL, "|", &save);
	}
	if (op->type_guid[0] != '\0' &&
	    !pm_type_guid_valid(op->type_guid))
		return -1;
	return seen_kind ? 0 : -1;
}

int
pm_plan_load(const char *path, PmDevicePlan *out, char *err, size_t errlen)
{
	struct stat st;
	FILE *fp;
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	int have_header = 0, have_count = 0;
	uint64_t expect_count = 0;

	if (path == NULL || out == NULL)
		return -1;
	if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size > 1024 * 1024) {
		snprintf(err, errlen,
		    "Plan musi być zwykłym plikiem (maks. 1 MiB)");
		return -1;
	}
	fp = fopen(path, "r");
	if (fp == NULL) {
		snprintf(err, errlen, "Nie można otworzyć planu: %s",
		    strerror(errno));
		return -1;
	}
	memset(out, 0, sizeof *out);
	while ((n = getline(&line, &cap, fp)) >= 0) {
		char *eq;
		char *key, *val;

		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
			line[--n] = '\0';
		if (n == 0)
			continue;
		if (!have_header) {
			if (strcmp(line, "PMPLAN 2") != 0) {
				snprintf(err, errlen, "Nieznany format planu");
				goto fail;
			}
			have_header = 1;
			continue;
		}
		if (strncmp(line, "op=", 3) == 0) {
			if (out->plan.count >= PM_MAX_OPS) {
				snprintf(err, errlen, "Zbyt wiele operacji");
				goto fail;
			}
			if (parse_op_line(line + 3,
			    &out->plan.ops[out->plan.count]) != 0) {
				snprintf(err, errlen,
				    "Nieprawidłowa linia operacji");
				goto fail;
			}
			out->plan.count++;
			continue;
		}
		eq = strchr(line, '=');
		if (eq == NULL) {
			snprintf(err, errlen, "Nieprawidłowa linia planu");
			goto fail;
		}
		*eq = '\0';
		key = line;
		val = eq + 1;
		if (strcmp(key, "device") == 0) {
			snprintf(out->device, sizeof out->device, "%s", val);
		} else if (strcmp(key, "size") == 0) {
			if (parse_u64(val, &out->size) != 0)
				goto badnum;
		} else if (strcmp(key, "total") == 0) {
			if (parse_u64(val, &out->total_sectors) != 0)
				goto badnum;
		} else if (strcmp(key, "first") == 0) {
			if (parse_u64(val, &out->first_usable_lba) != 0)
				goto badnum;
		} else if (strcmp(key, "last") == 0) {
			if (parse_u64(val, &out->last_usable_lba) != 0)
				goto badnum;
		} else if (strcmp(key, "sector") == 0) {
			uint64_t v;

			if (parse_u64(val, &v) != 0 || v == 0 ||
			    v > 4096)
				goto badnum;
			out->sector_size = (uint32_t)v;
		} else if (strcmp(key, "scheme") == 0) {
			uint64_t v;

			if (parse_u64(val, &v) != 0 ||
			    v > PM_SCHEME_UNKNOWN)
				goto badnum;
			out->scheme = (PmScheme)v;
		} else if (strcmp(key, "identity") == 0) {
			if (strcmp(val, "none") == 0) {
				snprintf(out->identity,
				    sizeof out->identity, "none");
			} else {
				if (!pm_identity_valid(val))
					goto badnum;
				snprintf(out->identity,
				    sizeof out->identity, "%s", val);
			}
		} else if (strcmp(key, "identity_source") == 0) {
			if (strcmp(val, PM_IDENTITY_SRC_RAW) != 0 &&
			    strcmp(val, PM_IDENTITY_SRC_MODEL) != 0 &&
			    strcmp(val, PM_IDENTITY_SRC_NONE) != 0)
				goto badnum;
			snprintf(out->identity_source,
			    sizeof out->identity_source, "%s", val);
		} else if (strcmp(key, "fingerprint") == 0) {
			if (strlen(val) != 16)
				goto badnum;
			snprintf(out->fingerprint,
			    sizeof out->fingerprint, "%s", val);
		} else if (strcmp(key, "count") == 0) {
			if (parse_u64(val, &expect_count) != 0 ||
			    expect_count == 0 || expect_count > PM_MAX_OPS)
				goto badnum;
			have_count = 1;
		} else {
			snprintf(err, errlen, "Nieznany klucz planu: %s", key);
			goto fail;
		}
		continue;
badnum:
		snprintf(err, errlen, "Nieprawidłowa wartość pola planu");
		goto fail;
	}
	free(line);
	fclose(fp);
	if (!have_header || !have_count || !valid_device_name(out->device) ||
	    out->fingerprint[0] == '\0' || out->sector_size == 0 ||
	    out->identity[0] == '\0' || out->identity_source[0] == '\0' ||
	    (strcmp(out->identity_source, PM_IDENTITY_SRC_NONE) == 0) !=
	    (strcmp(out->identity, "none") == 0) ||
	    out->size == 0 || out->total_sectors == 0 ||
	    (uint64_t)out->plan.count != expect_count) {
		snprintf(err, errlen, "Plan jest niekompletny lub niespójny");
		return -1;
	}
	return 0;
fail:
	free(line);
	fclose(fp);
	memset(out, 0, sizeof *out);
	return -1;
}

int
pm_plan_execute_device(const char *device, const PmDisk *disk,
    const PmPlan *plan, PmDisk *out, char *err, size_t errlen)
{
	(void)device;
	(void)disk;
	(void)plan;
	(void)out;
	snprintf(err, errlen,
	    "Zapis na fizyczne urządzenie wymaga pm-device-backend "
	    "uruchomionego przez doas. GUI nie wykonuje zapisu w swoim "
	    "procesie i nie obchodzi uprawnień.");
	return -1;
}

static const char *
pm_op_identity(const char *text)
{
	return text;
}

void
pm_op_describe_translated(const PmOperation *op, char *out, size_t outlen,
    const char *(*translate)(const char *))
{
	char size[32];

	if (translate == NULL)
		translate = pm_op_identity;
	if (out == NULL || outlen == 0)
		return;
	if (op == NULL) {
		snprintf(out, outlen, "—");
		return;
	}
	pm_human_iec(op->size_lba * 512, size, sizeof size);
	switch (op->kind) {
	case PM_OP_CREATE:
		snprintf(out, outlen,
		    translate("Utwórz %s: %s, start LBA %llu, rozmiar %s%s%s"),
		    op->level == PM_KIND_LABEL ? translate("partycję disklabel") :
		    translate("partycję"), translate(op->type),
		    (unsigned long long)op->start_lba, size,
		    op->fs[0] != '\0' ? ", fs " : "",
		    op->fs);
		break;
	case PM_OP_DELETE:
		snprintf(out, outlen, translate("Usuń partycję %s"), op->target_id);
		break;
	case PM_OP_RESIZE:
		if (op->backup_dir[0] != '\0')
			snprintf(out, outlen, translate("Zmień rozmiar %s na %s (kopia dump: %s)"),
			    op->target_id, size, op->backup_dir);
		else
			snprintf(out, outlen, translate("Zmień rozmiar %s na %s%s"),
			    op->target_id, size, op->grow_fs ? " (+RESIZE FS)" : "");
		break;
	case PM_OP_FORMAT:
		snprintf(out, outlen, translate("Formatuj %s jako %s"), op->target_id,
		    op->fs);
		break;
	case PM_OP_GROWFS:
		snprintf(out, outlen, translate("Powiększ system plików na %s"),
		    op->target_id);
		break;
	case PM_OP_MOVE:
		snprintf(out, outlen,
		    translate("Przenieś %s na LBA %llu (kopiowanie danych z weryfikacją skrótu)"),
		    op->target_id, (unsigned long long)op->start_lba);
		break;
	case PM_OP_TO_LOGICAL:
		snprintf(out, outlen,
		    translate("Skonwertuj %s w partycję logiczną: Extended od LBA %llu (%s), "
		    "dane kopiowane i weryfikowane"), op->target_id,
		    (unsigned long long)op->start_lba, size);
		break;
	case PM_OP_INIT_TABLE:
		snprintf(out, outlen, translate("Utwórz nową tablicę %s"),
		    op->level == PM_KIND_GPT ? "GPT" : "MBR");
		break;
	default:
		snprintf(out, outlen, "%s", translate("Nieznana operacja"));
		break;
	}
}

void
pm_op_describe(const PmOperation *op, char *out, size_t outlen)
{
	pm_op_describe_translated(op, out, outlen, NULL);
}

void
pm_op_describe_for_disk_translated(const PmDisk *disk, const PmOperation *op,
    char *out, size_t outlen, const char *(*translate)(const char *))
{
	char size[32];
	uint32_t ss;

	if (translate == NULL)
		translate = pm_op_identity;
	if (out == NULL || outlen == 0)
		return;
	if (disk != NULL && op != NULL && pm_op_is_left_resize(disk, op)) {
		PmPartition *p = NULL;
		(void)find_part((PmDisk *)disk, op->target_id, &p, NULL);
		ss = (p != NULL && p->sector_size != 0) ? p->sector_size :
		    (disk->sector_size != 0 ? disk->sector_size : 512);
		pm_human_iec(op->size_lba * ss, size, sizeof size);
		snprintf(out, outlen,
		    translate("Powiększ %s w lewo na %s (od LBA %llu): etap 1/2 MOVE (przesunięcie i weryfikacja danych), etap 2/2 GROW (powiększenie FS)"),
		    op->target_id, size, (unsigned long long)op->start_lba);
		return;
	}
	pm_op_describe_translated(op, out, outlen, translate);
}

uint64_t
pm_partition_resize_alignment(const PmDisk *disk, const PmPartition *part)
{
	/*
	 * GPT/MBR: 1 MiB, zgodnie z tworzeniem partycji. Disklabel
	 * przechowuje offset i rozmiar w sektorach, więc wymaganie 1 MiB
	 * sztucznie blokowałoby poprawne geometrycznie układy. Sektor
	 * partycji jest jednostką etykiety; dysk 4K ma 4096 B/sektor, ale
	 * LBA pozostaje LBA.
	 */
	if (part != NULL && part->kind == PM_KIND_LABEL)
		return 1;
	return pm_disk_alignment_lba(disk);
}

uint64_t
pm_partition_resize_min_lba(const PmDisk *disk, const PmPartition *part)
{
	uint64_t align = pm_partition_resize_alignment(disk, part);
	uint64_t unit = pm_disk_alignment_lba(disk);
	uint64_t current = part != NULL ? pm_partition_size_lba(part) : 0;

	/* 1 MiB to minimum geometryczne, nie minimum zawartości FS. */
	if (unit < align)
		unit = align;
	if (unit == 0)
		unit = 1;
	if (part != NULL && pm_is_mbr_extended(part) && part->child_count > 0) {
		uint64_t st = pm_partition_start_lba(part), maxend = st, need;
		size_t ci;

		for (ci = 0; ci < part->child_count; ci++) {
			uint64_t e = pm_partition_start_lba(&part->children[ci]) +
			    pm_partition_size_lba(&part->children[ci]);

			if (e > maxend)
				maxend = e;
		}
		need = pm_align_up(maxend - st, unit);
		if (need > unit)
			unit = need;
	}
	if (part != NULL && (strcasecmp(part->fs, "ffsv1") == 0 ||
	    pm_fs_can_shrink_offline(part->fs, disk != NULL && disk->image_backed))) {
		uint64_t ss = part->sector_size != 0 ? part->sector_size :
		    (disk != NULL && disk->sector_size != 0 ? disk->sector_size : 512);
		uint64_t min_bsd = (8ULL * 1024 * 1024) / ss;
		if (unit < min_bsd)
			unit = min_bsd;
	}
	if (current != 0 && unit > current)
		unit = current;
	return unit;
}

uint64_t
pm_partition_resize_snap(const PmDisk *disk, const PmPartition *part,
    uint64_t requested, uint64_t min_lba, uint64_t max_lba)
{
	uint64_t align = pm_partition_resize_alignment(disk, part);
	uint64_t current = part != NULL ? pm_partition_size_lba(part) : 0;
	uint64_t snapped;

	if (align == 0)
		align = 1;
	if (min_lba > max_lba)
		max_lba = min_lba;
	/* Bez zmiany rozmiaru wolno zachować istniejącą, nawet niewyrównaną
	 * wartość; GUI nie doda wtedy operacji do kolejki. */
	if (requested == current)
		return current;
	if (requested < min_lba)
		requested = min_lba;
	if (requested > max_lba)
		requested = max_lba;
	/* Keep partition geometry exact; growfs rounds the filesystem separately. */
	snapped = pm_align_down(requested, align);
	/* Przy powiększaniu zaokrąglenie w dół nie może wrócić do bieżącego
	 * rozmiaru ani poniżej niego. */
	if (requested > current && snapped <= current && current != UINT64_MAX) {
		uint64_t next = pm_align_up(current + 1, align);

		if (next > current && next <= max_lba)
			snapped = next;
	}
	/* Przy zmniejszaniu nie wolno przypadkiem zwiększyć rozmiaru. */
	if (requested < current && snapped >= current && current > 0)
		snapped = pm_align_down(current - 1, align);

	if (snapped < min_lba)
		snapped = pm_align_up(min_lba, align);
	if (snapped > max_lba)
		snapped = pm_align_down(max_lba, align);
	if (snapped < min_lba)
		snapped = min_lba;
	if (snapped > max_lba)
		snapped = max_lba;
	return snapped;
}

int
pm_partition_resize_limits(const PmDisk *disk, const PmPartition *part,
    uint64_t *min_lba, uint64_t *max_lba, int *can_shrink, int *can_grow,
    char *reason, size_t reasonlen)
{
	const PmPartition *siblings = NULL;
	const PmPartition *parent = NULL;
	uint64_t align, start, current, lower, upper, limit, avail;
	size_t count = 0, i, j;
	int found = 0, mounted = 0, parent_mounted = 0;
	int ext = 0, ffs = 0, fat = 0, ntfs = 0, growfs_ok = 0;

	if (min_lba != NULL)
		*min_lba = 0;
	if (max_lba != NULL)
		*max_lba = 0;
	if (can_shrink != NULL)
		*can_shrink = 0;
	if (can_grow != NULL)
		*can_grow = 0;
	if (reason != NULL && reasonlen > 0)
		reason[0] = '\0';
	if (disk == NULL || part == NULL ||
	    min_lba == NULL || max_lba == NULL ||
	    can_shrink == NULL || can_grow == NULL)
		return -1;
	if (!part->start_known || !part->size_known || part->size == 0) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Położenie partycji jest nieznane");
		return -1;
	}
	align = pm_partition_resize_alignment(disk, part);
	start = pm_partition_start_lba(part);
	current = pm_partition_size_lba(part);
	ext = strcasecmp(part->fs, "ext2") == 0 ||
	    strcasecmp(part->fs, "ext3") == 0 ||
	    strcasecmp(part->fs, "ext4") == 0;
	ffs = strcasecmp(part->fs, "ffs") == 0;
	fat = strcasecmp(part->fs, "FAT") == 0 ||
	    strcasecmp(part->fs, "FAT12") == 0 ||
	    strcasecmp(part->fs, "FAT16") == 0 ||
	    strcasecmp(part->fs, "FAT32") == 0;
	ntfs = strcasecmp(part->fs, "NTFS") == 0;
	growfs_ok = access("/sbin/growfs", X_OK) == 0;

	for (i = 0; i < disk->part_count && !found; i++) {
		if (&disk->parts[i] == part) {
			siblings = disk->parts;
			count = disk->part_count;
			lower = disk->first_usable_lba != 0 ?
			    disk->first_usable_lba : align;
			upper = disk->last_usable_lba != 0 ?
			    disk->last_usable_lba + 1 :
			    (disk->size / (disk->sector_size != 0 ?
			    disk->sector_size : 512));
			found = 1;
			break;
		}
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (&disk->parts[i].children[j] == part) {
				parent = &disk->parts[i];
				siblings = parent->children;
				count = parent->child_count;
				lower = pm_partition_start_lba(parent);
				upper = lower + pm_partition_size_lba(parent);
				found = 1;
				break;
			}
		}
	}
	if (!found || siblings == NULL) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Partycja nie należy do tego modelu dysku");
		return -1;
	}
	mounted = pm_partition_mounted(disk, part, NULL, 0);
	if (parent != NULL)
		parent_mounted = pm_partition_mounted(disk, parent, NULL, 0);

	limit = upper;
	for (i = 0; i < count; i++) {
		uint64_t sstart, eff;

		if (&siblings[i] == part || !siblings[i].start_known)
			continue;
		sstart = pm_partition_start_lba(&siblings[i]);
		eff = (part->kind == PM_KIND_LOGICAL && sstart > align) ?
		    sstart - align : sstart;
		if (sstart > start && eff < limit)
			limit = eff;
	}
	if (start < lower || start >= upper || limit > upper ||
	    current > upper - start || limit < start + current) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Niespójna geometria partycji (start %llu, rozmiar "
			    "%llu, granica %llu..%llu)", (unsigned long long)start,
			    (unsigned long long)current, (unsigned long long)lower,
			    (unsigned long long)upper);
		return -1;
	}
	/* Dostępne ciągłe miejsce od stałego początku do najbliższej
	 * przeszkody. Dla disklabel liczy się dokładny sektor; dla GPT/MBR
	 * zachowujemy 1 MiB. */
	avail = limit > start ? limit - start : 0;
	*max_lba = align > 1 ? pm_align_down(avail, align) : avail;
	if (*max_lba < current)
		*max_lba = current;

	*min_lba = pm_partition_resize_min_lba(disk, part);
	if (*min_lba > current)
		*min_lba = current;
	*can_grow = *max_lba > current;

	*can_shrink = fs_can_shrink(part->fs, disk->image_backed) &&
	    (!ext || part->ext_resize_ready) &&
	    (!ntfs || part->fs_confirmed) &&
	    (strcasecmp(part->fs, "ffsv1") != 0 || part->fs_confirmed) &&
	    (!pm_fs_can_shrink_offline(part->fs, disk->image_backed) || part->fs_confirmed) &&
	    (!ffs || (!disk->image_backed && part->kind == PM_KIND_LABEL &&
	    part->fs_confirmed && pm_ffs_shrink_available())) &&
	    (part->child_count == 0 || pm_is_mbr_extended(part)) &&
	    !part->has_label && current > *min_lba;
	if (!disk->image_backed && strcasecmp(part->fs, "swap") == 0)
		*can_shrink = 0;
	if (mounted || parent_mounted) {
		/*
		 * Zapis tablicy/etykiety dla zamontowanej partycji wymaga
		 * odmontowania. growfs(8) w OpenBSD 8.0 wprost zabrania
		 * powiększania zamontowanego FFS (może wywołać panic), więc
		 * nie oferujemy nawet samego wzrostu granic.
		 */
		*can_grow = 0;
		*can_shrink = 0;
	}
	if (!*can_shrink && *min_lba < current)
		*min_lba = current;

	if (reason != NULL && reasonlen > 0) {
		if (parent_mounted) {
			snprintf(reason, reasonlen,
			    "Kontener %s partycji %s jest zamontowany. "
			    "Zmiana rozmiaru wymaga odmontowania.",
			    parent->id, part->id);
		} else if (mounted) {
			if (ffs)
				snprintf(reason, reasonlen,
				    "FFS na %s jest zamontowany. growfs(8) w "
				    "OpenBSD 8.0 obsługuje wyłącznie systemy "
				    "odmontowane. Zmniejszanie FFS nie jest "
				    "dostępne (brak resize_ffs).", part->id);
			else
				snprintf(reason, reasonlen,
				    "Partycja %s jest zamontowana. Zmiana "
				    "granic wymaga odmontowania; zmniejszanie "
				    "%s nie jest wykonywane na zamontowanym "
				    "systemie.", part->id,
				    part->fs[0] ? part->fs : "FS");
		} else if (!*can_grow && !*can_shrink) {
			if (fat)
				snprintf(reason, reasonlen,
				    "Za partycją %s nie ma ciągłego wolnego "
				    "miejsca, a bieżący rozmiar osiągnął minimum "
				    "(brak resize_msdos w OpenBSD 8.0; używany "
				    "wbudowany mechanizm BPB/FAT).", part->id);
			else if (ffs)
				snprintf(reason, reasonlen,
				    "Za partycją %s nie ma wolnego miejsca. "
				    "growfs może tylko powiększać, a OpenBSD "
				    "8.0 nie ma narzędzia do zmniejszania FFS.",
				    part->id);
			else if (ntfs && !part->fs_confirmed)
				snprintf(reason, reasonlen,
				    "Zmniejszanie %s jest zablokowane: typ NTFS w "
				    "tablicy partycji nie jest potwierdzony "
				    "sektorem rozruchowym (NTFS?); partycja może "
				    "zawierać inny lub uszkodzony system plików.",
				    part->id);
			else if (ntfs)
				snprintf(reason, reasonlen,
				    "Za partycją %s nie ma wolnego miejsca; "
				    "zmniejszanie NTFS wymaga /usr/local/sbin/ntfsresize.",
				    part->id);
			else if (ext && !part->ext_resize_ready)
				snprintf(reason, reasonlen,
				    "Za partycją %s nie ma wolnego miejsca, a "
				    "ext nie ma potwierdzonych parametrów do "
				    "zmniejszania (blok 4096 B, czysty "
				    "wewnętrzny journal, bez "
				    "encryption/meta_bg/bigalloc).", part->id);
			else if (pm_fs_foreign_ufs(part->fs) && !part->fs_confirmed)
				snprintf(reason, reasonlen,
				    "Za partycją %s nie ma wolnego miejsca; "
				    "zmniejszanie %s jest zablokowane — brak potwierdzonej sygnatury systemu plików.",
				    part->id, part->fs);
			else if (pm_fs_foreign_ufs(part->fs) &&
			    !fs_can_shrink(part->fs, disk->image_backed)) {
				const char *req = strcasecmp(part->fs, "ffsv1") == 0 ?
				    "resize_netbsd" :
				    (strcasecmp(part->fs, "ffsv2") == 0 ?
				    "newfs_netbsd, fsck_netbsd, migrate_bsd_ufs" :
				    "newfs_freebsd, fsck_freebsd, migrate_bsd_ufs");
				snprintf(reason, reasonlen,
				    "Za partycją %s nie ma wolnego miejsca; "
				    "zmniejszanie %s wymaga zaufanych narzędzi w /usr/local/sbin/openparted (%s).",
				    part->id, part->fs, req);
			} else
				snprintf(reason, reasonlen,
				    "Za partycją %s nie ma wolnego miejsca; "
				    "zmniejszanie systemu plików %s nie jest "
				    "obsługiwane.", part->id,
				    part->fs[0] ? part->fs : "(brak)");
		} else if (!*can_shrink) {
			if (fat)
				snprintf(reason, reasonlen,
				    "Można powiększyć granice do %llu sektorów. "
				    "System FAT nie zostanie powiększony: "
				    "OpenBSD 8.0 nie ma resize_msdos. "
				    "Zmniejszanie FAT jest niedostępne.",
				    (unsigned long long)*max_lba);
			else if (ffs)
				snprintf(reason, reasonlen,
				    "Można powiększyć do %llu sektorów. "
				    "growfs%s powiększy FFS po odmontowaniu; "
				    "zmniejszanie FFS nie jest dostępne w "
				    "OpenBSD 8.0.",
				    (unsigned long long)*max_lba,
				    disk->image_backed ?
				    " wymaga surowego urządzenia i nie działa "
				    "na obrazie" : "");
			else if (ntfs && !part->fs_confirmed)
				snprintf(reason, reasonlen,
				    "Można powiększyć tylko granice do %llu "
				    "sektorów. Zmniejszanie i zmiana rozmiaru FS "
				    "dla niepotwierdzonego NTFS (NTFS?) są "
				    "zablokowane: brak potwierdzonego sektora "
				    "rozruchowego NTFS.",
				    (unsigned long long)*max_lba);
			else if (ntfs)
				snprintf(reason, reasonlen,
				    "Można powiększyć granice do %llu "
				    "sektorów. NTFS nie zostanie powiększony: "
				    "brak zaufanego ntfsresize. Zmniejszanie "
				    "NTFS jest niedostępne.",
				    (unsigned long long)*max_lba);
			else if (pm_fs_foreign_ufs(part->fs) && !part->fs_confirmed)
				snprintf(reason, reasonlen,
				    "Można powiększyć do %llu sektorów; "
				    "zmniejszanie %s jest zablokowane — brak potwierdzonej sygnatury systemu plików.",
				    (unsigned long long)*max_lba, part->fs);
			else if (pm_fs_foreign_ufs(part->fs) &&
			    !fs_can_shrink(part->fs, disk->image_backed)) {
				const char *req = strcasecmp(part->fs, "ffsv1") == 0 ?
				    "resize_netbsd" :
				    (strcasecmp(part->fs, "ffsv2") == 0 ?
				    "newfs_netbsd, fsck_netbsd, migrate_bsd_ufs" :
				    "newfs_freebsd, fsck_freebsd, migrate_bsd_ufs");
				snprintf(reason, reasonlen,
				    "Można powiększyć do %llu sektorów; "
				    "zmniejszanie %s wymaga zaufanych narzędzi w /usr/local/sbin/openparted (%s).",
				    (unsigned long long)*max_lba, part->fs, req);
			} else
				snprintf(reason, reasonlen,
				    "Można powiększyć do %llu sektorów; "
				    "zmniejszanie systemu plików %s nie jest "
				    "obsługiwane.", (unsigned long long)*max_lba,
				    part->fs[0] ? part->fs : "(brak)");
		} else if (!*can_grow) {
			snprintf(reason, reasonlen,
			    "Za partycją nie ma wolnego miejsca; można "
			    "zmniejszyć do %llu sektorów.",
			    (unsigned long long)*min_lba);
		} else {
			snprintf(reason, reasonlen,
			    "Można zmienić rozmiar w zakresie %llu..%llu "
			    "sektorów (wyrównanie %llu).",
			    (unsigned long long)*min_lba,
			    (unsigned long long)*max_lba,
			    (unsigned long long)align);
		}
		if (ext) {
			if (!part->ext_resize_ready)
				snprintf(reason, reasonlen,
				    "ext: brak potwierdzonego bloku 4096 B, "
				    "czystego wewnętrznego journala i braku "
				    "encryption/meta_bg/bigalloc; zmiana FS "
				    "niedostępna, możliwy tylko wzrost granic.");
			else if (!pm_ext_resize_available())
				snprintf(reason, reasonlen,
				    "ext: brak zaufanych "
				    "/usr/local/sbin/e2fsck i resize2fs; "
				    "zmiana FS niedostępna, możliwy tylko "
				    "wzrost granic.");
		}
	}
	(void)growfs_ok;
	return 0;
}

int
pm_partition_can_resize_left(const PmDisk *disk, const PmPartition *part,
    const PmBackendCaps *caps, uint64_t *min_start_lba, uint64_t *max_size_lba,
    char *reason, size_t reasonlen)
{
	const PmPartition *siblings = NULL, *parent = NULL;
	uint64_t align, start, current, end, lower, min_start, max_size;
	uint32_t ss, dss;
	size_t count = 0, i, j;
	int found = 0;

	if (min_start_lba != NULL)
		*min_start_lba = 0;
	if (max_size_lba != NULL)
		*max_size_lba = 0;
	if (reason != NULL && reasonlen > 0)
		reason[0] = '\0';
	if (disk == NULL || part == NULL || caps == NULL)
		return -1;
	if (!movable_part(part)) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Partycji %s nie można powiększyć w lewo",
			    part->id);
		return -1;
	}
	for (i = 0; i < disk->part_count && !found; i++) {
		if (&disk->parts[i] == part) {
			siblings = disk->parts;
			count = disk->part_count;
			found = 1;
			break;
		}
		for (j = 0; j < disk->parts[i].child_count; j++) {
			if (&disk->parts[i].children[j] == part) {
				parent = &disk->parts[i];
				siblings = parent->children;
				count = parent->child_count;
				found = 1;
				break;
			}
		}
	}
	if (!found || siblings == NULL ||
	    ((part->kind == PM_KIND_LOGICAL || part->kind == PM_KIND_LABEL) !=
	    (parent != NULL)) ||
	    (part->kind == PM_KIND_LABEL && !pm_is_openbsd_container(parent))) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Partycji %s nie można powiększyć w lewo",
			    part->id);
		return -1;
	}
	if (pm_partition_mounted(disk, part, NULL, 0) ||
	    (parent != NULL && pm_partition_mounted(disk, parent, NULL, 0))) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Partycja %s jest zamontowana — odmontuj ją przed zmianą rozmiaru",
			    part->id);
		return -1;
	}
	if (!fs_supports_grow(part, caps)) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "System plików %s nie obsługuje powiększania w lewo "
			    "(wymagane wsparcie MOVE i GROW)",
			    part->fs[0] ? part->fs : "(brak)");
		return -1;
	}
	align = pm_partition_resize_alignment(disk, part);
	if (align == 0)
		align = 1;
	ss = part->sector_size != 0 ? part->sector_size :
	    (disk->sector_size != 0 ? disk->sector_size : 512);
	dss = disk->sector_size != 0 ? disk->sector_size : 512;
	start = pm_partition_start_lba(part);
	current = pm_partition_size_lba(part);
	if (current > UINT64_MAX - start)
		return -1;
	end = start + current;
	if (part->kind != PM_KIND_LABEL && end % align != 0) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Końcowa granica partycji %s nie jest wyrównana do %llu sektorów",
			    part->id, (unsigned long long)align);
		return -1;
	}
	if (parent != NULL) {
		lower = pm_partition_start_lba(parent);
		if (part->kind == PM_KIND_LABEL)
			lower += (2 * PM_LABEL_SECTOR_BYTES + dss - 1) / dss;
		else if (part->kind == PM_KIND_LOGICAL)
			lower += align;
	} else {
		lower = disk->first_usable_lba != 0 ?
		    disk->first_usable_lba : align;
	}
	for (i = 0; i < count; i++) {
		uint64_t se, bound;

		if (&siblings[i] == part || !siblings[i].start_known)
			continue;
		se = pm_partition_start_lba(&siblings[i]) +
		    pm_partition_size_lba(&siblings[i]);
		if (se <= start) {
			bound = (part->kind == PM_KIND_LOGICAL) ?
			    se + align : se;
			if (bound > lower)
				lower = bound;
		}
	}
	min_start = align > 1 ? pm_align_up(lower, align) : lower;
	if (min_start >= start) {
		if (reason != NULL)
			snprintf(reason, reasonlen,
			    "Przed partycją %s brak wolnego miejsca do powiększenia w lewo",
			    part->id);
		return -1;
	}
	max_size = end - min_start;
	if (max_size <= current)
		return -1;
	if (strcasecmp(part->fs, "ffs") == 0) {
		if (max_size > UINT64_MAX / ss ||
		    pm_ffs_grow_size(part, max_size * ss) <= part->ffs_size_bytes) {
			if (reason != NULL)
				snprintf(reason, reasonlen,
				    "Wolne miejsce przed %s jest zbyt małe na kolejną grupę cylindrów FFS",
				    part->id);
			return -1;
		}
	}
	if (min_start_lba != NULL)
		*min_start_lba = min_start;
	if (max_size_lba != NULL)
		*max_size_lba = max_size;
	return 0;
}

int
pm_plan_largest_free(const PmDisk *disk, const char *parent_id,
    PmFreeRegion *out, char *err, size_t errlen)
{
	PmFreeRegion regions[128];
	PmPartition *parent = NULL;
	int n, i, best = -1;

	if (disk == NULL || out == NULL)
		return -1;
	if (parent_id != NULL && parent_id[0] != '\0') {
		if (find_part((PmDisk *)disk, parent_id, &parent, NULL) != 0 ||
		    parent == NULL) {
			snprintf(err, errlen, "Nie znaleziono %s", parent_id);
			return -1;
		}
		n = pm_partition_free_regions(disk, parent, regions,
		    sizeof regions / sizeof regions[0], err, errlen);
	} else {
		n = pm_disk_free_regions(disk, regions,
		    sizeof regions / sizeof regions[0], err, errlen);
	}
	if (n <= 0) {
		snprintf(err, errlen, "Brak wolnego miejsca");
		return -1;
	}
	for (i = 0; i < n; i++) {
		if (best < 0 || regions[i].size_lba > regions[best].size_lba)
			best = i;
	}
	*out = regions[best];
	return 0;
}


/* ------------------------------------------------------------------ */
/* przenoszenie danych, reorganizacja MBR, opcje GUI                  */
/* ------------------------------------------------------------------ */

int
pm_plan_has_data_move(const PmPlan *plan)
{
	size_t i;

	if (plan == NULL)
		return 0;
	for (i = 0; i < plan->count; i++)
		if (plan->ops[i].kind == PM_OP_MOVE ||
		    plan->ops[i].kind == PM_OP_TO_LOGICAL)
			return 1;
	return 0;
}

int
pm_plan_exec_moves(int fd, const PmDisk *disk, const PmPlan *plan,
    PmMoveProgress progress, void *progress_ctx, int *moved,
    char *err, size_t errlen)
{
	PmDisk sim;
	size_t i;
	int n = 0, need_final_sync = 0;
	uint32_t ss;

	if (moved != NULL)
		*moved = 0;
	if (fd < 0 || disk == NULL || plan == NULL)
		return -1;
	ss = disk->sector_size != 0 ? disk->sector_size : 512;
	if (pm_disk_clone(&sim, disk) != 0) {
		snprintf(err, errlen, "MOVE: brak pamięci");
		return -1;
	}
	for (i = 0; i < plan->count; i++) {
		const PmOperation *op = &plan->ops[i];

		if (op->kind == PM_OP_MOVE || op->kind == PM_OP_TO_LOGICAL ||
		    pm_op_is_left_resize(&sim, op)) {
			PmPartition *p = NULL, *par = NULL;
			PmDisk chk;
			uint64_t src, size, dst, align = pm_disk_alignment_lba(&sim);

			if (find_part(&sim, op->target_id, &p, &par) != 0 || p == NULL) {
				snprintf(err, errlen, "MOVE: nie znaleziono partycji %s",
				    op->target_id);
				pm_disk_free(&sim);
				return -1;
			}
			if (pm_disk_clone(&chk, &sim) != 0) {
				snprintf(err, errlen, "MOVE: brak pamięci");
				pm_disk_free(&sim);
				return -1;
			}
			if (pm_op_apply_model(&chk, op, err, errlen) != 0) {
				pm_disk_free(&chk);
				pm_disk_free(&sim);
				return -1;
			}
			pm_disk_free(&chk);
			src = pm_partition_start_lba(p);
			size = pm_partition_size_lba(p);
			dst = op->kind == PM_OP_TO_LOGICAL ?
			    op->start_lba + align : op->start_lba;
			if (dst != src &&
			    pm_image_move_range_fd(fd, src * ss, dst * ss, size * ss,
			    progress, progress_ctx, err, errlen) != 0) {
				pm_disk_free(&sim);
				return -1;
			}
			if (disk->scheme == PM_SCHEME_MBR &&
			    (op->kind == PM_OP_TO_LOGICAL || par == NULL) &&
			    ss == 512) {
				if (pm_image_fix_hidden_fd(fd, dst,
				    op->kind == PM_OP_TO_LOGICAL ? align : dst, size,
				    err, errlen) != 0) {
					pm_disk_free(&sim);
					return -1;
				}
				need_final_sync = 1;
			}
			n++;
		}
		if (pm_op_apply_model(&sim, op, err, errlen) != 0) {
			pm_disk_free(&sim);
			return -1;
		}
	}
	pm_disk_free(&sim);
	if (need_final_sync && fsync(fd) != 0) {
		snprintf(err, errlen, "MOVE: fsync: %s", strerror(errno));
		return -1;
	}
	if (moved != NULL)
		*moved = n;
	return 0;
}

static int
ops_valid_on_clone(const PmDisk *disk, const PmOperation *ops, size_t n)
{
	PmDisk sim;
	char e[256];
	size_t i;
	int ok = 1;

	if (pm_disk_clone(&sim, disk) != 0)
		return 0;
	for (i = 0; i < n && ok; i++)
		if (pm_op_apply_model(&sim, &ops[i], e, sizeof e) != 0)
			ok = 0;
	pm_disk_free(&sim);
	return ok;
}

static void
reorg_detail(PmReorgOption *o, const PmPartition *x, const char *where)
{
	char xs[32], fr[32], es[32];
	uint32_t ss = 512;

	pm_human_iec(pm_partition_size_lba(x) * ss, xs, sizeof xs);
	pm_human_iec(o->logical_free_lba * ss, fr, sizeof fr);
	pm_human_iec(o->ext_size * ss, es, sizeof es);
	if (!o->destructive) {
		snprintf(o->detail, sizeof o->detail,
		    "PLAN (dane są zachowane):\n"
		    " 1. Dane partycji %s (%s, %s) zostaną skopiowane na LBA %llu "
		    "(%s) i zweryfikowane skrótem.\n"
		    " 2. Dopiero po poprawnej kopii zapisana zostanie tablica: slot %s "
		    "zajmie Extended (LBA %llu, %s), a skopiowane dane staną się "
		    "partycją logiczną MBR 4.\n"
		    " 3. W Extended zostanie %s wolnego miejsca na kolejne partycje "
		    "logiczne (utwórz je klikając wolny obszar).\n"
		    "SKUTKI: partycja %s zmieni nazwę na MBR 4 (logiczna) i może "
		    "zmienić literę urządzenia – sprawdź /etc/fstab. %s",
		    x->id, x->fs[0] ? x->fs : x->type, xs,
		    (unsigned long long)(o->ext_start + 2048), where,
		    x->id, (unsigned long long)o->ext_start, es, fr, x->id,
		    o->overlap ?
		    "UWAGA: zakres docelowy nakłada się na źródłowy – kopiowanie "
		    "jest wykonywane w miejscu; przerwanie (zanik zasilania) w jego "
		    "trakcie może uszkodzić partycję. Zrób kopię zapasową."
		    : "Źródło pozostaje nietknięte do chwili zapisu tablicy.");
	} else {
		snprintf(o->detail, sizeof o->detail,
		    "!!! OPERACJA DESTRUKCYJNA !!!\n"
		    " 1. Partycja %s (%s, %s) zostanie USUNIĘTA – jej dane będą "
		    "bezpowrotnie utracone.\n"
		    " 2. W zwolnionym slocie powstanie Extended (LBA %llu, %s).\n"
		    " 3. W Extended utworzysz i sformatujesz nowe partycje "
		    "logiczne.\n"
		    "Wybierz tę opcję tylko, gdy dane z %s są zbędne lub już "
		    "skopiowane.",
		    x->id, x->fs[0] ? x->fs : x->type, xs,
		    (unsigned long long)o->ext_start, es, x->id);
	}
}

int
pm_reorg_options(const PmDisk *disk, PmReorgOption *out, size_t max)
{
	PmFreeRegion regs[64];
	int nreg, r;
	size_t i, n = 0;
	uint64_t align;
	int pass;

	if (disk == NULL || out == NULL || max == 0 ||
	    disk->scheme != PM_SCHEME_MBR || pm_mbr_primary_count(disk) < 4)
		return 0;
	for (i = 0; i < disk->part_count; i++)
		if (pm_is_mbr_extended(&disk->parts[i]))
			return 0;
	align = pm_disk_alignment_lba(disk);
	nreg = pm_disk_free_regions(disk, regs, 64, NULL, 0);
	if (nreg <= 0)
		return 0;
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < disk->part_count && n < max; i++) {
			const PmPartition *x = &disk->parts[i];
			uint64_t xs, xz, xe, big_size = 0;
			int big = -1;

			if (x->kind != PM_KIND_MBR || pm_is_mbr_extended(x) ||
			    !x->start_known || !x->size_known || x->size == 0 ||
			    pm_partition_mounted(disk, x, NULL, 0))
				continue;
			xs = pm_partition_start_lba(x);
			xz = pm_partition_size_lba(x);
			xe = xs + xz;
			if (pass == 0) {
				if (!movable_part(x))
					continue;
				for (r = 0; r < nreg && n < max; r++) {
					PmReorgOption *o = &out[n];
					PmOperation op;
					char loc[96], sz[32];
					int kind = 0;

					memset(o, 0, sizeof *o);
					snprintf(o->target_id, sizeof o->target_id, "%s", x->id);
					if (regs[r].size_lba >= xz + align) {
						o->ext_start = regs[r].start_lba;
						o->ext_size = regs[r].size_lba;
						o->logical_free_lba = regs[r].size_lba - align - xz;
						kind = 1;
					} else if (xs % align == 0 && xz % align == 0 &&
					    regs[r].start_lba == xe && regs[r].size_lba >= align) {
						o->ext_start = xs;
						o->ext_size = xz + regs[r].size_lba;
						o->logical_free_lba = regs[r].size_lba - align;
						o->overlap = 1;
						kind = 2;
					} else if (xs % align == 0 && xz % align == 0 &&
					    regs[r].start_lba + regs[r].size_lba == xs &&
					    regs[r].size_lba >= align) {
						o->ext_start = regs[r].start_lba;
						o->ext_size = xz + regs[r].size_lba;
						o->logical_free_lba = regs[r].size_lba - align;
						o->overlap = regs[r].size_lba - align < xz;
						kind = 3;
					}
					if (kind == 0)
						continue;
					memset(&op, 0, sizeof op);
					op.kind = PM_OP_TO_LOGICAL;
					op.level = PM_KIND_MBR;
					snprintf(op.target_id, sizeof op.target_id, "%s", x->id);
					op.start_lba = o->ext_start;
					op.size_lba = o->ext_size;
					if (!ops_valid_on_clone(disk, &op, 1))
						continue;
					pm_human_iec(xz * 512, sz, sizeof sz);
					snprintf(loc, sizeof loc, "LBA %llu–%llu",
					    (unsigned long long)o->ext_start,
					    (unsigned long long)(o->ext_start + o->ext_size - 1));
					snprintf(o->text, sizeof o->text,
					    "Zachowaj dane: %s (%s, %s) → partycja logiczna; Extended w %s%s",
					    x->id, x->fs[0] ? x->fs : x->type, sz, loc,
					    kind == 1 ? " (kopia w wolnym obszarze)" :
					    " (przesunięcie o 1 MiB w sąsiadujący wolny obszar)");
					reorg_detail(o, x, loc);
					n++;
				}
			} else {
				PmReorgOption *o = &out[n];
				PmOperation ops[2];
				char loc[96], sz[32];

				for (r = 0; r < nreg; r++) {
					if (regs[r].start_lba == xe ||
					    regs[r].start_lba + regs[r].size_lba == xs) {
						big = r;
						break;
					}
					if (regs[r].size_lba > big_size) {
						big_size = regs[r].size_lba;
						big = r;
					}
				}
				if (big < 0)
					continue;
				memset(o, 0, sizeof *o);
				o->destructive = 1;
				snprintf(o->target_id, sizeof o->target_id, "%s", x->id);
				if ((regs[big].start_lba == xe ||
				    regs[big].start_lba + regs[big].size_lba == xs) &&
				    xs % align == 0 && xz % align == 0) {
					o->ext_start = regs[big].start_lba == xe ? xs :
					    regs[big].start_lba;
					o->ext_size = xz + regs[big].size_lba;
				} else {
					o->ext_start = regs[big].start_lba;
					o->ext_size = regs[big].size_lba;
				}
				o->logical_free_lba = o->ext_size - align;
				memset(ops, 0, sizeof ops);
				ops[0].kind = PM_OP_DELETE;
				snprintf(ops[0].target_id, sizeof ops[0].target_id, "%s", x->id);
				ops[1].kind = PM_OP_CREATE;
				ops[1].level = PM_KIND_MBR;
				snprintf(ops[1].type, sizeof ops[1].type, "Extended");
				ops[1].start_lba = o->ext_start;
				ops[1].size_lba = o->ext_size;
				if (!ops_valid_on_clone(disk, ops, 2))
					continue;
				pm_human_iec(xz * 512, sz, sizeof sz);
				snprintf(loc, sizeof loc, "LBA %llu–%llu",
				    (unsigned long long)o->ext_start,
				    (unsigned long long)(o->ext_start + o->ext_size - 1));
				snprintf(o->text, sizeof o->text,
				    "[DESTRUKCYJNIE] Usuń %s (%s, %s – DANE ZOSTANĄ UTRACONE) i utwórz Extended w %s",
				    x->id, x->fs[0] ? x->fs : x->type, sz, loc);
				reorg_detail(o, x, loc);
				n++;
			}
		}
	}
	return (int)n;
}

int
pm_move_options(const PmDisk *disk, const PmPartition *part,
    PmMoveOption *out, size_t max)
{
	PmFreeRegion regs[64];
	const PmPartition *parent = NULL;
	uint64_t align, ps, psz, pend;
	PmDisk available;
	PmPartition *source = NULL, *container = NULL;
	int nreg, r;
	size_t i, j, n = 0;

	if (disk == NULL || part == NULL || out == NULL || max == 0 ||
	    !movable_part(part))
		return 0;
	for (i = 0; i < disk->part_count && parent == NULL; i++)
		for (j = 0; j < disk->parts[i].child_count; j++)
			if (&disk->parts[i].children[j] == part) {
				parent = &disk->parts[i];
				break;
			}
	if ((part->kind == PM_KIND_LOGICAL || part->kind == PM_KIND_LABEL) !=
	    (parent != NULL))
		return 0;
	align = part->kind == PM_KIND_LABEL ? 1 : pm_disk_alignment_lba(disk);
	ps = pm_partition_start_lba(part);
	psz = pm_partition_size_lba(part);
	pend = ps + psz;
	/* The source becomes free during MOVE, including sub-MiB edge gaps. */
	if (pm_disk_clone(&available, disk) != 0)
		return 0;
	if (find_part(&available, part->id, &source, &container) != 0 ||
	    source == NULL) {
		pm_disk_free(&available);
		return 0;
	}
	source->size = 0;
	nreg = container != NULL ?
	    pm_partition_free_regions(&available, container, regs, 64, NULL, 0) :
	    pm_disk_free_regions(&available, regs, 64, NULL, 0);
	pm_disk_free(&available);
	if (nreg <= 0)
		return 0;
	for (r = 0; r < nreg && n < max; r++) {
		uint64_t ms = regs[r].start_lba;
		uint64_t me = regs[r].start_lba + regs[r].size_lba;
		uint64_t cand[2], c;
		int nc = 0, k;

		if (me - ms < psz)
			continue;
		cand[nc++] = pm_align_up(ms, align);
		c = pm_align_down(me - psz, align);
		if (c != cand[0])
			cand[nc++] = c;
		for (k = 0; k < nc && n < max; k++) {
			PmOperation op;
			PmMoveOption *o = &out[n];
			char sz[32], loc[96];

			if (cand[k] < ms || cand[k] + psz > me || cand[k] == ps)
				continue;
			memset(&op, 0, sizeof op);
			op.kind = PM_OP_MOVE;
			op.level = part->kind;
			snprintf(op.target_id, sizeof op.target_id, "%s", part->id);
			op.start_lba = cand[k];
			if (!ops_valid_on_clone(disk, &op, 1))
				continue;
			memset(o, 0, sizeof *o);
			o->start_lba = cand[k];
			o->overlap = cand[k] < pend && cand[k] + psz > ps;
			pm_human_iec(part->size, sz, sizeof sz);
			snprintf(loc, sizeof loc, "LBA %llu–%llu",
			    (unsigned long long)cand[k],
			    (unsigned long long)(cand[k] + psz - 1));
			snprintf(o->text, sizeof o->text,
			    o->overlap ?
			    "Przenieś %s (%s) na %s wolnego obszaru: %s [kopiowanie w miejscu]" :
			    "Przenieś %s (%s) na %s wolnego obszaru: %s",
			    part->id, sz,
			    k == 0 && nc > 1 ? "początek" : (cand[k] == pm_align_up(ms, align) ? "początek" : "koniec"),
			    loc);
			snprintf(o->detail, sizeof o->detail,
			    "Dane partycji %s (%s) zostaną skopiowane na %s i zweryfikowane "
			    "skrótem; dopiero potem zapisana zostanie nowa tablica "
			    "(w polach hidden sectors FAT/NTFS ustawiany jest nowy "
			    "początek).\n%s",
			    part->id, sz, loc,
			    o->overlap ?
			    "UWAGA: obszary źródłowy i docelowy nakładają się – kopiowanie "
			    "w miejscu. Zanik zasilania w trakcie może uszkodzić dane; "
			    "zrób kopię zapasową." :
			    "Źródło pozostaje nietknięte do czasu zapisu tablicy.");
			n++;
		}
	}
	return (int)n;
}

static void
append_action(char *out, size_t outlen,
    const char *(*translate)(const char *), const char *fmt, ...)
{
	va_list args;
	size_t len = strlen(out);

	if (len + 1 >= outlen)
		return;
	va_start(args, fmt);
	vsnprintf(out + len, outlen - len, translate(fmt), args);
	va_end(args);
}

int
pm_free_region_actions_translated(const PmDisk *disk,
    const PmFreeRegion *reg, const char *parent_id, char *out,
    size_t outlen, const char *(*translate)(const char *))
{
	PmReorgOption ro[4];
	PmPartition *par = NULL;
	char sz[32];
	size_t i;
	int prim, has_ext = 0, nre;
	uint64_t align;

#define ACT(...) append_action(out, outlen, translate, __VA_ARGS__)

	if (disk == NULL || reg == NULL || out == NULL || outlen == 0)
		return -1;
	out[0] = '\0';
	if (translate == NULL)
		translate = pm_op_identity;
	align = pm_disk_alignment_lba(disk);
	pm_human_iec(reg->size_bytes, sz, sizeof sz);
	ACT("Wolne miejsce %s. Możliwe operacje:", sz);
	if (parent_id != NULL && parent_id[0] != '\0' &&
	    find_part((PmDisk *)disk, parent_id, &par, NULL) != 0)
		par = NULL;
	if (par != NULL && pm_is_mbr_extended(par)) {
		ACT(" • utwórz partycję logiczną w %s (EBR) i sformatuj;", par->id);
	} else if (par != NULL) {
		ACT(" • utwórz partycję disklabel w %s;", par->id);
	} else if (disk->scheme == PM_SCHEME_GPT) {
		ACT(" • utwórz partycję GPT;");
	} else if (disk->scheme == PM_SCHEME_MBR) {
		prim = pm_mbr_primary_count(disk);
		for (i = 0; i < disk->part_count; i++)
			if (pm_is_mbr_extended(&disk->parts[i]))
				has_ext = 1;
		if (prim < 4) {
			ACT(" • utwórz partycję podstawową (wolne sloty: %d);", 4 - prim);
			if (!has_ext)
				ACT(" • utwórz Extended (kontener na partycje logiczne);");
		} else if (!has_ext) {
			nre = pm_reorg_options(disk, ro, 4);
			if (nre > 0)
				ACT(" • sloty MBR zajęte: „Reorganizuj MBR…” skonwertuje partycję podstawową w logiczną z zachowaniem danych;");
			else
				ACT(" • sloty MBR zajęte: zmniejsz partycję („Zmień rozmiar…”) lub przenieś partycje, aby powstał obszar na Extended;");
		} else {
			ACT(" • sloty MBR zajęte, a dysk ma już Extended: powiększ ją (jeśli sąsiaduje) lub przenieś partycje;");
		}
	}
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *c = &disk->parts[i];
		size_t j;

		if (par == NULL) {
			uint64_t ce = pm_partition_start_lba(c) + pm_partition_size_lba(c);

			if (c->kind != PM_KIND_LABEL && c->start_known &&
			    ce <= reg->start_lba && reg->start_lba - ce < align) {
				ACT(" • powiększ sąsiadującą %s do tego obszaru („Zmień rozmiar…”);", c->id);
				break;
			}
		} else if (c == par) {
			for (j = 0; j < c->child_count; j++) {
				const PmPartition *lc = &c->children[j];
				uint64_t le = pm_partition_start_lba(lc) +
				    pm_partition_size_lba(lc);

				if ((lc->kind == PM_KIND_LOGICAL && le <= reg->start_lba &&
				    reg->start_lba - le <= 2 * align) ||
				    (lc->kind == PM_KIND_LABEL && le == reg->start_lba)) {
					ACT(" • powiększ sąsiadującą %s („Zmień rozmiar…”);", lc->id);
					break;
				}
			}
		}
	}
	for (i = 0; i < disk->part_count; i++) {
		const PmPartition *c = &disk->parts[i];
		size_t j;

		if (par == NULL && movable_part(c) && c->kind != PM_KIND_LOGICAL &&
		    pm_partition_size_lba(c) <= reg->size_lba) {
			ACT(" • przenieś %s w to miejsce („Przenieś…”);", c->id);
			break;
		}
		if (par != NULL && c == par) {
			for (j = 0; j < c->child_count; j++) {
				const PmPartition *lc = &c->children[j];
				if (lc->kind == PM_KIND_LABEL && movable_part(lc) &&
				    reg->start_lba + reg->size_lba == pm_partition_start_lba(lc)) {
					ACT(" • przesuń %s w lewo („Przenieś…”), APPLY, następnie powiększ ją w odzyskane miejsce za partycją („Zmień rozmiar…”);", lc->id);
					break;
				}
				if (movable_part(lc) && pm_partition_size_lba(lc) <= reg->size_lba) {
					ACT(" • przenieś %s w to miejsce („Przenieś…”);", c->children[j].id);
					break;
				}
			}
		}
	}
#undef ACT
	return 0;
}

int
pm_free_region_actions(const PmDisk *disk, const PmFreeRegion *reg,
    const char *parent_id, char *out, size_t outlen)
{
	return pm_free_region_actions_translated(disk, reg, parent_id,
	    out, outlen, NULL);
}
