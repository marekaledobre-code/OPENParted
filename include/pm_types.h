/*
 * pm_types.h - katalog typów partycji MBR/GPT i systemów plików.
 *
 * Typ partycji i system plików to dwie niezależne informacje. Katalog
 * dostarcza prawidłowe identyfikatory GPT (GUID) i kody MBR, a także
 * opisuje, które systemy plików mają realne narzędzia w tym systemie.
 */
#ifndef PM_TYPES_H
#define PM_TYPES_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
	const char *name;	/* kanoniczna nazwa lub alias */
	const char *gpt_guid;	/* GUID typu GPT albo "" */
	unsigned int mbr_type;	/* kod MBR albo 0 */
	const char *default_fs;	/* sugerowany system plików albo "" */
	int gui_visible;	/* 1 = pozycja w liście GUI */
} PmPartitionType;

typedef struct {
	const char *id;		/* "ffs", "FAT32", "ext4", "NTFS" */
	const char *label;	/* opis dla GUI */
} PmFsType;

const PmPartitionType *pm_type_by_name(const char *name);
const PmPartitionType *pm_type_by_guid(const char *guid);
const PmPartitionType *pm_type_by_mbr(unsigned int code);
const PmPartitionType *pm_type_table(size_t *count);

int pm_type_guid_valid(const char *guid);
int pm_type_is_openbsd(const char *name, const char *guid, unsigned int mbr);
/* Zwraca GUID typu: jawny (custom) albo z katalogu. 0/-1. */
int pm_type_guid_for(const char *name, const char *explicit_guid,
    char *out, size_t outlen);
/* Zwraca kod MBR: jawny (custom) albo z katalogu; 0 gdy brak. */
unsigned int pm_type_mbr_for(const char *name, unsigned int explicit_code);
const char *pm_type_name_for_guid(const char *guid);
const char *pm_type_name_for_mbr(unsigned int code);
const char *pm_type_default_fs(const char *name);

const PmFsType *pm_fs_table(size_t *count);
const PmFsType *pm_fs_by_id(const char *id);
int pm_fs_is_known(const char *id);
int pm_fs_is_ffs(const char *id);
int pm_fs_is_fat(const char *id);
const PmPartitionType *pm_format_type(const char *);
int pm_fs_foreign_ufs(const char *);
int pm_format_geometry(const char *, uint64_t, uint32_t);
int pm_fs_available(const char *id, int image_backend);
const char *pm_fs_tool_path(const char *id, int image_backend);
const char *pm_grow_tool_path(const char *id, int image_backend);
int pm_fs_can_grow(const char *id, int image_backend);
const char *pm_shrink_tool_path(const char *id, int image_backend);
const char *pm_fsck_tool_path(const char *id, int image_backend);
const char *pm_migrate_tool_path(int image_backend);
int pm_fs_can_shrink_native(const char *id, int image_backend);
int pm_fs_can_shrink_offline(const char *id, int image_backend);
const char *pm_fs_label(const char *id);
int pm_fs_matches(const char *detected, const char *requested);
/* Jednolita klasyfikacja ext2/ext3/ext4 z flag superbloku. Uzywana
 * zarowno przez wykrywanie w GUI, jak i przez weryfikacje backendu,
 * zeby oba miejsca nie mogly sie rozminac (W-03). */
const char *pm_fs_classify_ext(uint32_t compat, uint32_t incompat,
    uint32_t rocompat);

#endif /* PM_TYPES_H */
