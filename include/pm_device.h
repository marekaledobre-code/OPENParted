#ifndef PM_DEVICE_H
#define PM_DEVICE_H

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "pm_model.h"

/*
 * Backend urządzeń fizycznych (0.3).
 *
 * Kod ma być uruchamiany wyłącznie przez pm-device-backend pod doas.
 * Biblioteka sama nie podnosi uprawnień; sprawdza euid i odmawia zapisu,
 * gdy nie działa jako root. Nazwy dysków nie są zaszyte: wszystko wynika
 * z nazwy przekazanej w planie i właściwości /dev.
 */

int pm_device_name_valid(const char *device);
int pm_device_raw_path(const char *device, char *out, size_t outlen);
int pm_device_part_path(const char *device, char letter, char *out,
    size_t outlen);

/* 1 = zamontowana partycja tego dysku, 0 = brak, -1 = błąd mountów.
 * where może otrzymać punkt montowania. */
int pm_device_mounted(const char *device, char *where, size_t wherelen);

/* Odczyt modelu przez disklabel/fdisk (tylko odczyt). */
int pm_device_load(const char *device, PmDisk *disk, char *err, size_t errlen);

/* Ustala literę urządzenia (/dev/r<dysk><litera>) dla docelowej partycji
 * planu na podstawie modelu odczytanego PO zapisie tablicy i odświeżeniu
 * etykiety jądra. Dopasowanie odbywa się po geometrii (offset+rozmiar),
 * dzięki czemu działa także dla partycji utworzonych w tej samej kolejce,
 * którym jądro nadało literę dopiero po zapisie. Zwraca 0 i literę albo
 * -1 z czytelnym opisem. */
int pm_device_resolve_letter(const PmDisk *live, const PmPartition *target,
    char *letter, char *err, size_t errlen);

/* Wykonuje plan z pliku. check_only=1 tylko waliduje bezpieczeństwo planu
 * i urządzenia, bez otwierania urządzenia do zapisu. check_only=0 wymaga
 * euid==0 i zapisuje wynik do <katalog planu>/result. */
int pm_device_apply(const char *plan_path, int check_only, char *err,
    size_t errlen);

/* Wczesna walidacja właściciela/uprawnień planu i katalogu (przed unveil). */
int pm_device_validate_plan_path(const char *plan_path, char *err,
    size_t errlen);

/* Ścieżka wyniku dla planu (katalog planu + /result). */
int pm_device_result_path(const char *plan_path, char *out, size_t outlen,
    char *err, size_t errlen);

typedef struct {
	char *relpath;
	char *link_target;
	char *hardlink_ref;
	mode_t mode;
	uid_t uid;
	gid_t gid;
	uint32_t flags;
	dev_t rdev;
	uint64_t size;
	int64_t atime_sec;
	long atime_nsec;
	int64_t mtime_sec;
	long mtime_nsec;
	nlink_t nlink;
	dev_t dev;
	ino_t ino;
	unsigned char sha256[32];
	int has_sha256;
} PmFfsTreeEntry;

typedef struct {
	PmFfsTreeEntry *items;
	size_t count;
	size_t cap;
} PmFfsTree;

typedef enum {
	PM_FFS_STAGE_NONE = 0,
	PM_FFS_STAGE_DUMP_VERIFIED,
	PM_FFS_STAGE_TABLE_WRITING,
	PM_FFS_STAGE_TABLE_WRITTEN,
	PM_FFS_STAGE_NEWFS_STARTED,
	PM_FFS_STAGE_NEWFS_DONE,
	PM_FFS_STAGE_RESTORE_STARTED,
	PM_FFS_STAGE_RESTORED,
	PM_FFS_STAGE_VERIFIED
} PmFfsShrinkStage;

typedef struct {
	int (*run_tool)(char *const argv[], const char *cwd, char *out,
	    size_t outlen, char *err, size_t errlen, void *ctx);
	int (*write_table)(void *ctx, char *err, size_t errlen);
	int (*measure_fs)(uint64_t *after_bytes, void *ctx, char *err,
	    size_t errlen);
	int (*verify_reload)(void *ctx, char *err, size_t errlen);
	void *ctx;
} PmFfsShrinkHooks;

/* Walidacja trwałego katalogu kopii dla OpenBSD FFS SHRINK (bez /tmp i mfs). */
int pm_ffs_shrink_validate_backup_dir(const char *dir, const PmDisk *disk,
    const PmPartition *part, uint64_t need_bytes, uint64_t *avail_out,
    int *same_disk_out, char *err, size_t errlen);

/* Migawka i porównanie drzewa FFS (SHA-256 + metadane). */
int pm_ffs_tree_snapshot(const char *root, PmFfsTree *tree, char *err,
    size_t errlen);
int pm_ffs_tree_compare(const PmFfsTree *before, const PmFfsTree *after,
    char *err, size_t errlen);
int pm_ffs_tree_restore_symlink_times(const char *root,
    const PmFfsTree *before, char *err, size_t errlen);
void pm_ffs_tree_free(PmFfsTree *tree);

/* Potok FFS SHRINK z wstrzykiwanymi hakami (testy symulowanych awarii). */
int pm_ffs_shrink_run_simulated(const char *bdir, const char *partpath,
    const char *blockpath, int ffs2, uint64_t before_bytes,
    uint64_t target_bytes, uint64_t used_bytes,
    const PmFfsShrinkHooks *hooks, char *preserved_dump,
    size_t preserved_len, char *err, size_t errlen);

typedef enum {
	PM_TOOL_READONLY = 0,
	PM_TOOL_MODIFYING = 1
} PmToolClass;

/* Uruchomienie narzędzia z rozróżnieniem operacji odczytu i modyfikujących
 * (operacje modyfikujące nie są zabijane automatycznym SIGKILL po ciszy). */
int pm_device_run_tool_ex(char *const argv[], const char *cwd,
    PmToolClass tclass, int timeout_ms, int heartbeat_ms, char *out,
    size_t outlen, int keep_tail, int *exit_status);

#endif /* PM_DEVICE_H */
