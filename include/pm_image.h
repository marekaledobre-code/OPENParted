#ifndef PM_IMAGE_H
#define PM_IMAGE_H

#include <stddef.h>
#include <stdint.h>

#include "pm_model.h"

enum pm_format_stage {
	PM_FMT_CLONE, PM_FMT_CREATE, PM_FMT_WRITE, PM_FMT_SYNC,
	PM_FMT_VERIFY, PM_FMT_RELOAD,
	PM_SHRINK_CHECK, PM_SHRINK_RELOC, PM_SHRINK_VERIFY,
	PM_SHRINK_WRITE, PM_SHRINK_BOUNDS, PM_SHRINK_RELOAD
};
typedef void (*PmFormatProgress)(unsigned, unsigned, void *);
void pm_format_set_progress(PmFormatProgress, void *);
typedef void (*PmToolHeartbeat)(uint64_t elapsed_sec, const char *tool, void *arg);
void pm_tool_set_heartbeat(PmToolHeartbeat, void *);
void pm_format_progress(unsigned, unsigned);

/*
 * Backend obrazów dysków (0.2).
 *
 * Obsługuje zwykłe pliki obrazów: odczyt i zapis GPT, MBR oraz binarnego
 * disklabel OpenBSD. Nie otwiera urządzeń blokowych -- do fizycznych dysków
 * służy oddzielna warstwa urządzeń.
 */

#define PM_IMAGE_MAX_PARTS 128

/* Wczytuje obraz do listy jako jeden dysk. Ustawia image_backed=1,
 * write_allowed=1, image_path. Zwraca 0 lub -1 (opis w err). */
int pm_image_load(const char *path, PmDiskList *list, char *err, size_t errlen);

/* Zapisuje tablicę partycji i etykiety disklabel z modelu do obrazu.
 * Obraz musi istnieć i mieć niezmieniony rozmiar. Zwraca 0 lub -1. */
int pm_image_write(const char *path, const PmDisk *disk, char *err,
    size_t errlen);

/* Zapis tablicy do dowolnego deskryptora (używany przez backend urządzeń).
 * Warstwa wywołująca odpowiada za sprawdzenie typu urządzenia i uprawnień. */
int pm_image_write_fd(int fd, const PmDisk *disk, uint64_t file_size,
    char *err, size_t errlen);

/* Preserve GPT metadata for an edited device model. Match the UNEDITED
 * model against validated raw entries before copying identity/slots to
 * surviving entries in the edited model. Reads only; rejects disagreement. */
int pm_image_gpt_metadata_fd(int fd, const PmDisk *before, PmDisk *after,
    char *err, size_t errlen);

/* Weryfikuje bezpośrednio sektor etykiety disklabel w deskryptorze urządzenia
 * lub obrazu. Nie korzysta z jądrowej kopii etykiety. Sprawdza magic,
 * sumę kontrolną, wymagane pola geometrii oraz wpisy dzieci (offset, rozmiar,
 * fstype). outer to partycja OpenBSD, w której leży etykieta. */
int pm_image_verify_label_fd(int fd, const PmPartition *outer,
    const PmPartition *children, size_t child_count, char *err,
    size_t errlen);

/* Weryfikuje wpisy aliasów i-p dla partycji MBR/GPT spoza kontenera
 * OpenBSD (np. FAT32). Bez nich jądro nie utworzy /dev/sdX{i..p}. */
int pm_image_verify_foreign_fd(int fd, const PmDisk *disk,
    const PmPartition *outer, char *err, size_t errlen);

/* Tworzy nową tablicę GPT albo MBR w istniejącym obrazie (zeruje sektory
 * tablicy). Po zapisie wypełnia disk przez pm_image_load. */
int pm_image_init(const char *path, PmScheme scheme, PmDisk *disk, char *err,
    size_t errlen);

/* Formatuje partycję obrazu przez makefs (ffs lub msdos) pod jej offsetem.
 * Nie dotyka innych obszarów obrazu. */
int pm_format_staged(const char *path, const PmPartition *part, const char *fs,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen);
int pm_image_format_partition(const char *path, const PmPartition *part,
    const char *fs, char *err, size_t errlen);

/* Kopiuje zawartość partycji do osobnego pliku (do fsck/dumpfs w testach). */
int pm_image_extract_partition(const char *path, const PmPartition *part,
    const char *outpath, char *err, size_t errlen);

/* Weryfikuje integralność tablic na deskryptorze: sygnatura MBR, CRC obu
 * nagłówków i obu tablic GPT, granice oraz zgodność kopii głównej z
 * zapasową. Zwraca 0 = spójne, 1 = brak tablicy, -1 = uszkodzone lub
 * niejednoznaczne (zapis musi zostać zablokowany). */
int pm_image_integrity_fd(int fd, uint64_t total_bytes, char *err,
    size_t errlen);
int pm_image_load_ebr_fd(int fd, PmDisk *disk, uint64_t file_size,
    uint32_t ss, char *err, size_t errlen);

int pm_image_verify_format(const char *path, const PmPartition *part,
    const char *fs, char *det, size_t len);

/* Rozpoznaje system plików na podstawie sygnatur w obrazie lub otwartym fd. */
void pm_image_probe_fs_fd(int fd, const PmPartition *part, char *out,
    size_t outlen);
void pm_image_probe_fs(const char *path, const PmPartition *part, char *out,
    size_t outlen);

/* Pomocnicze mapowania typów (publiczne dla GUI i testów). */
const char *pm_image_type_from_guid(const char *guid);
int pm_image_guid_from_type(const char *type, char *out, size_t outlen);
unsigned int pm_image_mbr_type_from_name(const char *type);
const char *pm_image_name_from_mbr_type(unsigned int type);


/* RESIZE: no signature is not proof of emptiness. Scan every byte, fail closed. */
int pm_partition_zero_fd(int fd, const PmPartition *part, char *err, size_t errlen);
/* Optional pre-unveil setup; trust is rechecked through pinned directories. */
void pm_ext_resize_prepare(void);
int pm_ext_resize_available(void);
int pm_ext_partition_ready(const char *path, const PmPartition *part);
int pm_ext_resize_path(const char *path, uint64_t new_bytes, char *err, size_t errlen);
int pm_ext_resize_guarded(const char *path, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen);
int pm_image_resize_partition(const char *path, const PmPartition *part,
    uint64_t new_bytes, char *err, size_t errlen);
int pm_ntfs_resize_available(void);
int pm_ntfs_resize_guarded(const char *path, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen);
int pm_fat_resize_available(void);
int pm_swap_grow_guarded(const char *path, uint64_t offset, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen);
int pm_exfat_grow_guarded(const char *path, uint64_t offset, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen);
int pm_external_grow_guarded(const char *path, const char *fs, uint64_t new_bytes,
    uint32_t ss, int image_backend, int (*guard)(void *, char *, size_t),
    void *data, char *err, size_t errlen);
int pm_external_grow_check(const char *path, const char *fs, uint64_t new_bytes,
    int image_backend, char *err, size_t errlen);
int pm_ffsv1_shrink_guarded(const char *path, uint64_t old_bytes,
    uint64_t new_bytes, uint32_t ss, int image_backend,
    int (*guard)(void *, char *, size_t), void *data, char *err,
    size_t errlen);
int pm_bsd_migrate_shrink_guarded(const char *src_path, uint64_t part_ofs,
    uint64_t old_bytes, uint64_t new_bytes, const char *fs, uint32_t ss,
    int image_backend, const char *dst_path, uint64_t dst_ofs,
    const char *work_dir, char *recovery_out, size_t recovery_len,
    int (*guard)(void *, char *, size_t), void *data, char *err,
    size_t errlen);
int pm_fat_resize_guarded(const char *path, uint64_t new_bytes,
    int (*guard)(void *, char *, size_t), void *data, char *err, size_t errlen);
int pm_ffs_shrink_available(void);
/* Kopiuje len bajtów z src_off do dst_off (dopuszcza nakładanie),
 * weryfikuje skrót po fsync i zgłasza postęp MOVE. */
typedef enum {
	PM_MOVE_COPY, PM_MOVE_SYNC, PM_MOVE_VERIFY, PM_MOVE_GEOMETRY,
	PM_MOVE_FINISH
} PmMoveStage;
typedef void (*PmMoveProgress)(PmMoveStage, uint64_t done, uint64_t total,
    void *ctx);
int pm_image_move_range_fd(int fd, uint64_t src_off, uint64_t dst_off,
    uint64_t len, PmMoveProgress progress, void *progress_ctx,
    char *err, size_t errlen);
/* Ustawia pole "hidden sectors" w BPB FAT/NTFS (oraz kopii zapasowych). */
int pm_image_fix_hidden_fd(int fd, uint64_t part_start_lba,
    uint64_t hidden, uint64_t size_lba, char *err, size_t errlen);
#endif /* PM_IMAGE_H */
