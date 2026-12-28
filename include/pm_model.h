/*
 * pm_model.h - model danych menedzera partycji OpenBSD (wersja 0.1).
 *
 * Warstwa modelu nie zależy od GTK. Zawiera struktury dysków i partycji,
 * funkcje pomocnicze (formatowanie, walidacja) oraz odporne parsery tekstowych
 * wyników narzędzi systemowych.
 *
 * Model rozróżnia poziomy układu:
 *   dysk -> partycje GPT/MBR (PmKind PM_KIND_GPT / PM_KIND_MBR)
 *        -> partycje wewnętrzne OpenBSD disklabel (PmKind PM_KIND_LABEL)
 * Partycje disklabel są dziećmi partycji GPT/MBR, w której się znajdują,
 * dzięki czemu warstwa GUI może pokazać zagnieżdżenie zamiast traktować je
 * jako niezależne obszary dysku.
 */
#ifndef PM_MODEL_H
#define PM_MODEL_H

#include <stddef.h>
#include <stdint.h>

#define PM_MAX_DISKS 16
#define PM_NAME_LEN 32
#define PM_TYPE_LEN 48
#define PM_TEXT_LEN 256
#define PM_NOTE_LEN 512

/* Etykieta OpenBSD leży pod bajtem 512 od początku partycji,
 * w jednostkach DEV_BSIZE, niezależnie od sektora fizycznego. */
#define PM_LABEL_SECTOR_BYTES 512U

typedef enum {
	PM_SCHEME_NONE = 0,	/* brak tablicy partycji (np. cd9660) */
	PM_SCHEME_GPT,
	PM_SCHEME_MBR,
	PM_SCHEME_UNKNOWN
} PmScheme;

typedef enum {
	PM_KIND_GPT = 0,	/* wpis tablicy GPT */
	PM_KIND_MBR,		/* wpis tablicy MBR */
	PM_KIND_LABEL,		/* partycja wewnętrzna OpenBSD disklabel */
	PM_KIND_LOGICAL		/* partycja logiczna wewnątrz rozszerzonej MBR (EBR) */
} PmKind;

typedef struct PmPartition {
	char id[PM_NAME_LEN];		/* "GPT 2", "MBR 3", "sd0a" */
	char type[PM_TYPE_LEN];		/* "OpenBSD", "EFI Sys", "Partycja OpenBSD" */
	char type_guid[40];		/* GUID typu GPT (zachowywany przy zapisie) */
	char unique_guid[40];		/* GUID partycji GPT */
	char fs[PM_TYPE_LEN];		/* "ffs", "swap", "cd9660", "" */
	char mount[PM_TEXT_LEN];	/* punkt montowania lub "" */
	char name[PM_TEXT_LEN];		/* nazwa GPT / etykieta, jeśli znana */
	PmKind kind;
	uint64_t index;			/* numer wpisu GPT/MBR albo litera jako ASCII */
	uint64_t start;			/* bajty; ważne gdy start_known */
	uint64_t size;			/* bajty; ważne gdy size_known */
	uint32_t sector_size;
	unsigned int mbr_type;		/* typ MBR 0x00-0xFF (0 = brak) */
	int start_known;
	int size_known;
	int bootable;
	int has_label;			/* partycja GPT/MBR zawiera disklabel */
	int ext_resize_ready;	/* zweryfikowany ext 4 KiB, internal journal */
	uint64_t ffs_size_bytes;	/* primary superblock, not disklabel size */
	uint64_t ffs_group_bytes;	/* fs_fpg * fs_fsize, growfs allocation unit */
	int fs_confirmed;		/* typ FS potwierdzony superblokiem */
	int from_mount;			/* wpis odtworzony wyłącznie z mountów */
	char dev_letter;		/* litera urządzenia (a-p) dla GPT/MBR, '\0' */
	struct PmPartition *children;
	size_t child_count;
	size_t child_cap;
} PmPartition;

typedef struct {
	char name[PM_NAME_LEN];		/* "sd0" */
	char dev[PM_NAME_LEN];		/* "/dev/sd0c" */
	char model[PM_TEXT_LEN];	/* model urządzenia, jeśli znany */
	char bus[PM_TYPE_LEN];		/* "SCSI/SATA", "CD/DVD", "wirtualny (vnd)" */
	char duid[PM_NAME_LEN];
	char label[PM_TEXT_LEN];	/* etykieta pack/disklabel */
	uint64_t size;			/* bajty; ważne gdy size_known */
	uint64_t total_sectors;		/* dokładna liczba sektorów, 0 = nieznana */
	uint64_t first_usable_lba;	/* GPT: pierwszy użyteczny LBA */
	uint64_t last_usable_lba;	/* GPT: ostatni użyteczny LBA */
	uint64_t gpt_entries_lba;	/* GPT: LBA tablicy wpisów */
	uint64_t gpt_backup_lba;	/* GPT: LBA kopii nagłówka */
	uint32_t gpt_entry_count;
	uint32_t gpt_entry_size;
	char gpt_disk_guid[40];
	int gpt_valid;
	uint64_t label_offset;		/* bajtowy offset disklabel, 0 = brak */
	uint32_t sector_size;
	PmScheme scheme;
	int size_known;
	int has_disklabel;
	int virtual_disk;
	int image_backed;		/* dysk wczytany z pliku obrazu */
	int write_allowed;		/* backend może bezpiecznie wykonywać zapis */
	char identity[65];		/* SHA-256 tożsamości nośnika (K-02) */
	char identity_source[16];	/* "raw", "model" lub "" */
	char image_path[PM_TEXT_LEN * 2];
	char note[PM_NOTE_LEN];		/* uwagi o dostępności danych */
	char mounts[PM_NOTE_LEN];	/* punkty montowania: "a:/, d:/tmp" */
	PmPartition *parts;
	size_t part_count;
	size_t part_cap;
} PmDisk;

typedef struct {
	uint64_t start_lba;
	uint64_t size_lba;
	uint64_t start_bytes;
	uint64_t size_bytes;
} PmFreeRegion;

typedef struct {
	PmDisk disks[PM_MAX_DISKS];
	size_t count;
	char note[PM_NOTE_LEN];
} PmDiskList;

/* --- cykl życia ------------------------------------------------------- */

void pm_disklist_init(PmDiskList *list);
void pm_disklist_clear(PmDiskList *list);
PmDisk *pm_disklist_add(PmDiskList *list);
/* Dodaje dysk o podanej nazwie (np. "sd0"), jeśli jeszcze nie istnieje.
 * Zwraca istniejący lub nowy dysk, NULL dla nieprawidłowej nazwy. */
PmDisk *pm_disklist_add_named(PmDiskList *list, const char *name);
PmDisk *pm_disklist_find(PmDiskList *list, const char *name);

PmPartition *pm_disk_add_part(PmDisk *disk, PmKind kind);
PmPartition *pm_part_add_child(PmPartition *parent, PmKind kind);
size_t pm_partition_total(const PmDisk *disk);

/* --- formatowanie ----------------------------------------------------- */

void pm_human_size(uint64_t bytes, char *out, size_t outlen);
const char *pm_scheme_name(PmScheme scheme);
const char *pm_kind_name(PmKind kind);
const char *pm_fs_display(const char *raw_fs);
/* Typ systemu plików do prezentacji w GUI. Dla wpisów disklabel ext2fs,
 * których superblok nie został zweryfikowany, zwraca typ niepotwierdzony
 * (ext2/ext3/ext4?), a nie zgadywany "ext2" (W-03). */
const char *pm_partition_fs_display(const PmPartition *part);
/* 1 dla typów ext, których nie da się rozróżnić bez superbloku. */
int pm_fs_ext_ambiguous(const char *fs);
void pm_mbr_type_name(unsigned int id, char *out, size_t outlen);

/* --- parsery (odporne na dane niepełne i błędne) ---------------------- */

/* "sd0:duid,vnd0:" -> lista dysków. Zwraca liczbę dodanych dysków lub -1. */
int pm_parse_disknames(const char *text, PmDiskList *list);

/* Uzupełnia model, rozmiar i rozmiar sektora na podstawie kern.msgbuf/dmesg.
 * Zwraca liczbę zaktualizowanych dysków lub -1. Późniejsze wpisy wygrywają
 * (ostatni rozruch). */
int pm_parse_dmesg(const char *text, PmDiskList *list);

/* Parsuje wynik "fdisk <dysk>" (MBR lub GPT, także fdisk -v).
 * Zwraca liczbę dodanych partycji, 0 dla pustej ale rozpoznanej tablicy,
 * -1 gdy danych nie udało się rozpoznać. */
int pm_parse_fdisk(const char *text, PmDisk *disk, char *err, size_t errlen);

/* Parsuje wynik "disklabel <dysk>". Partycje 'c' (cały dysk) są pomijane,
 * ich rozmiar służy do ustalenia rozmiaru dysku. */
int pm_parse_disklabel(const char *text, PmDisk *disk, char *err, size_t errlen);

/* Przenosi partycje disklabel do children odpowiedniej partycji GPT/MBR.
 * Zwraca liczbę przeniesionych partycji. */
int pm_attach_disklabel(PmDisk *disk);

/* Po odczycie etykiety binarnej: przenosi wpisy i-p leżące poza kontenerem
 * (aliasy FAT32/NTFS) na właściwą partycję MBR/GPT jako jej literę
 * urządzenia. Zwraca liczbę przeniesionych wpisów. */
int pm_adopt_foreign_label_entries(PmDisk *disk);

/* Dopisuje informacje z mountów do istniejącej partycji albo tworzy wpis
 * zastępczy (from_mount). Zwraca 1 przy powodzeniu, 0 gdy urządzenie nie
 * należy do tego dysku. */
int pm_apply_mount(PmDisk *disk, const char *device, const char *fstype,
    const char *mountpoint, uint64_t size);

/* Jak pm_apply_mount, ale NIE tworzy zastępczych partycji: zapisuje rozmiar
 * całego nośnika (litera c), listę mountów dysku oraz przypisuje punkt
 * montowania do dopasowanej istniejącej partycji (bez kontenera GPT/MBR). */
int pm_apply_mount_info(PmDisk *disk, const char *device, const char *fstype,
    const char *mountpoint, uint64_t size);
void pm_disk_clear_mounts(PmDisk *disk);

/* "/dev/sd0a" lub "sd0a" -> "sd0" + "a". Zwraca 0 lub -1. */
int pm_dev_to_disk(const char *dev, char *disk_name, size_t disk_len,
    char *letter, size_t letter_len);

/* Sprawdza spójność geometrii (przepełnienia, nakładanie się partycji).
 * Zwraca 0 gdy model jest spójny, -1 i opis w err gdy nie. */
int pm_disk_validate(const PmDisk *disk, char *err, size_t errlen);

/* Zwraca 1, jeśli partycja jest kontenerem OpenBSD (MBR 0xA6 lub GPT OpenBSD). */
int pm_is_openbsd_container(const PmPartition *part);
int pm_is_mbr_extended(const PmPartition *part);

/* Porównuje partycje do celów weryfikacji po zapisie. Partycje disklabel
 * porównuje po literze (a-p), bo identyfikator zależy od źródła: nowa
 * partycja z kolejki ma "a", a odczyt z urządzenia daje "sd1a". */
int pm_same_label_part(const PmPartition *a, const PmPartition *b);

/* Zwraca 1, jeśli dysk ma kontener OpenBSD, którego disklabel decyduje
 * o literach urządzeń. Wtedy nowa partycja poza tym kontenerem nie otrzyma
 * litery bez dodania wpisu do disklabla. 0 = brak kontenera (jądro może
 * zbudować domyślną etykietę dla partycji MBR/GPT). */
int pm_disk_has_openbsd_label(const PmDisk *disk);

/* Zwraca kanoniczną literę disklabel ('a'..'p', bez 'c') lub '\0'. */
char pm_label_letter(const PmPartition *part);

/* Litera urządzenia partycji: dla disklabel pm_label_letter(), dla GPT/MBR
 * litera aliasu urządzenia zapisana podczas odczytu (dev_letter) albo '\0'.
 * Litera jest wymagana, aby bezpiecznie wskazać /dev/r<dysk><litera>
 * przy FORMAT na fizycznym urządzeniu. */
char pm_partition_device_letter(const PmPartition *part);

/* --- mounty a konkretna partycja ------------------------------------- */

/* 1, jeśli dysk ma jakikolwiek zamontowany obszar (pole mount/from_mount
 * albo lista disk->mounts). 0 dla dysku bez mountów. */
int pm_disk_has_mounts(const PmDisk *disk);

/* 1, jeśli zamontowana jest dokładnie ta partycja. Sprawdza pole mount,
 * from_mount oraz literę urządzenia na liście disk->mounts. */
int pm_partition_mounted(const PmDisk *disk, const PmPartition *part,
    char *where, size_t wherelen);

/* 1, jeśli którykolwiek bezpośredni element potomny partycji jest
 * zamontowany (np. partycja disklabel wewnątrz kontenera OpenBSD). */
int pm_partition_has_mounted_child(const PmDisk *disk,
    const PmPartition *part, char *where, size_t wherelen);

/* 1, jeśli lista disk->mounts zawiera literę, której nie można
 * jednoznacznie przypisać do żadnej partycji modelu. W takim stanie
 * nie wolno zgadywać, czy operacja dotyka zamontowanego obszaru. */
int pm_disk_mounts_unresolved(const PmDisk *disk);

/* Czy dysk ma zamontowaną partycję 'c' (cały nośnik)? Zapis tablicy jest
 * wtedy zawsze niebezpieczny. */
int pm_disk_whole_mounted(const PmDisk *disk);

/* --- geometria, sektory, wolne obszary (0.2) ------------------------- */

uint64_t pm_partition_start_lba(const PmPartition *part);
uint64_t pm_partition_size_lba(const PmPartition *part);
uint64_t pm_align_up(uint64_t value, uint64_t alignment);
uint64_t pm_align_down(uint64_t value, uint64_t alignment);
/* Domyślne wyrównanie 1 MiB wyrażone w sektorach dla danego dysku. */
uint64_t pm_disk_alignment_lba(const PmDisk *disk);

/* Uzupełnia total_sectors/first_usable/last_usable na podstawie rozmiaru
 * i schematu (dla modeli z fdisk/disklabel, gdzie nie ma ich wprost). */
void pm_disk_finalize_geometry(PmDisk *disk);

/* Wolne obszary na poziomie GPT/MBR (top-level). Zwraca liczbę regionów
 * lub -1. Regiony są wyrównane do pm_disk_alignment_lba(). */
int pm_disk_free_regions(const PmDisk *disk, PmFreeRegion *regions,
    size_t max_regions, char *err, size_t errlen);

/* Wolne obszary wewnątrz partycji OpenBSD (poziom disklabel). Offsety
 * zwracane są bezwzględne (w sektorach dysku). */
int pm_partition_free_regions(const PmDisk *disk, const PmPartition *container,
    PmFreeRegion *regions, size_t max_regions, char *err, size_t errlen);

/* --- formatowanie rozszerzone ---------------------------------------- */

/* Jednostki binarne z sufiksami MiB/GiB/TiB. */
void pm_human_iec(uint64_t bytes, char *out, size_t outlen);
/* Pełny opis: "16.0 MiB (16777216 B, 32768 sektorów)". */
void pm_size_details(uint64_t bytes, uint32_t sector_size, char *out,
    size_t outlen);

/* --- kopiowanie modelu ----------------------------------------------- */

/* Głęboka kopia dysku (partycje + dzieci). Zwraca 0 lub -1. */
int pm_disk_clone(PmDisk *dst, const PmDisk *src);
/* Zwalnia zawartość dysku (bez zwalniania samej struktury). */
void pm_disk_free(PmDisk *disk);

/* --- etykiety binarne (obraz/urządzenie) ------------------------------ */

/* Bajtowy offset disklabel wewnątrz partycji OpenBSD (sektor 1). */
uint64_t pm_disklabel_offset_for(const PmPartition *outer);

#endif /* PM_MODEL_H */
