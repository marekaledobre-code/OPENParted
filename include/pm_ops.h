#ifndef PM_OPS_H
#define PM_OPS_H

#include <stddef.h>
#include <stdint.h>

#include "pm_model.h"
#include "pm_image.h"

#define PM_MAX_OPS 32

typedef enum {
	PM_OP_CREATE = 1,
	PM_OP_DELETE,
	PM_OP_RESIZE,
	PM_OP_FORMAT,
	PM_OP_GROWFS,
	PM_OP_INIT_TABLE,	/* utworzenie nowej tablicy GPT/MBR */
	PM_OP_MOVE,		/* przeniesienie partycji wraz z danymi (start_lba = nowy start) */
	PM_OP_TO_LOGICAL	/* konwersja partycji podstawowej MBR w logiczną:
				 * start_lba/size_lba = nowa partycja Extended; dane
				 * trafiają na start_lba + wyrównanie (miejsce na EBR) */
} PmOpKind;

typedef struct {
	PmOpKind kind;
	PmKind level;			/* GPT/MBR (top-level) lub LABEL */
	char target_id[PM_NAME_LEN];	/* istniejąca partycja */
	char parent_id[PM_NAME_LEN];	/* partycja OpenBSD dla LABEL */
	uint64_t start_lba;
	uint64_t size_lba;
	char type[PM_TYPE_LEN];		/* typ partycji */
	char type_guid[40];		/* jawny GUID GPT (custom) lub "" */
	unsigned int mbr_type;		/* jawny kod MBR (custom) lub 0 */
	char fs[PM_TYPE_LEN];		/* ffs/FAT/swap dla CREATE/FORMAT */
	char name[PM_TEXT_LEN];		/* nazwa GPT */
	char backup_dir[PM_TEXT_LEN];	/* SHRINK FFS: katalog kopii dump (opcjonalny) */
	int grow_fs;			/* RESIZE: powiększ też ffs/ext; shrink ext zawsze zmienia FS */
} PmOperation;

typedef struct {
	PmOperation ops[PM_MAX_OPS];
	size_t count;
} PmPlan;

typedef struct {
	int image_backend;		/* zapis do pliku obrazu */
	int makefs_available;		/* /usr/sbin/makefs */
	int newfs_available;		/* /sbin/newfs */
	int newfs_msdos_available;	/* /sbin/newfs_msdos */
	int growfs_available;		/* /sbin/growfs */
	int device_writable;		/* urządzenie otwieralne do zapisu */
	int device_backend;		/* walidacja specyficzna dla urządzeń */
} PmBackendCaps;

/* Plan urządzenia zapisywany do pliku dla uprzywilejowanego backendu. */
typedef struct {
	char device[PM_NAME_LEN];
	uint64_t size;
	uint64_t total_sectors;
	uint64_t first_usable_lba;
	uint64_t last_usable_lba;
	uint32_t sector_size;
	PmScheme scheme;
	char fingerprint[17];
	char identity[65];		/* tożsamość nośnika (K-02) */
	char identity_source[16];	/* raw/model/none */
	PmPlan plan;
} PmDevicePlan;

/* Opcja reorganizacji pełnej tablicy MBR (zwolnienie slotu + Extended). */
typedef struct {
	char target_id[PM_NAME_LEN];	/* partycja podstawowa do konwersji / usunięcia */
	uint64_t ext_start;		/* LBA nowej partycji Extended */
	uint64_t ext_size;		/* rozmiar Extended w sektorach */
	uint64_t logical_free_lba;	/* wolne w Extended po konwersji */
	int overlap;			/* kopiowanie nakładających się obszarów */
	int destructive;		/* 1 = usunięcie partycji (utrata danych) */
	char text[256];			/* krótki opis do listy */
	char detail[1100];		/* plan operacji i skutki */
} PmReorgOption;

typedef struct {
	uint64_t start_lba;
	int overlap;
	char text[240];
	char detail[500];
} PmMoveOption;

int pm_mbr_primary_count(const PmDisk *disk);
int pm_reorg_options(const PmDisk *disk, PmReorgOption *out, size_t max);
int pm_move_options(const PmDisk *disk, const PmPartition *part,
    PmMoveOption *out, size_t max);
/* Opis operacji możliwych do wykonania w wybranym wolnym obszarze. */
int pm_free_region_actions(const PmDisk *disk, const PmFreeRegion *reg,
    const char *parent_id, char *out, size_t outlen);
int pm_free_region_actions_translated(const PmDisk *disk,
    const PmFreeRegion *reg, const char *parent_id, char *out,
    size_t outlen, const char *(*translate)(const char *));
int pm_plan_has_data_move(const PmPlan *plan);
int pm_op_is_left_resize(const PmDisk *disk, const PmOperation *op);
int pm_plan_has_left_resize(const PmDisk *disk, const PmPlan *plan);
/* Kopiuje i weryfikuje dane dla MOVE / TO_LOGICAL / RESIZE w lewo na
 * deskryptorze dysku lub obrazu (przed zapisem tablicy). */
int pm_plan_exec_moves(int fd, const PmDisk *disk, const PmPlan *plan,
    PmMoveProgress progress, void *progress_ctx, int *moved,
    char *err, size_t errlen);

void pm_plan_init(PmPlan *plan);
void pm_plan_clear(PmPlan *plan);
int pm_plan_add(PmPlan *plan, const PmOperation *op, char *err, size_t errlen);

/* Wykrywa dostępność narzędzi systemowych. */
void pm_backend_caps_probe(PmBackendCaps *caps);

/* Stosuje operację wyłącznie do modelu w pamięci (bez I/O). Służy do
 * walidacji, podglądu i symulacji kolejki. Zwraca 0 lub -1. */
int pm_op_apply_model(PmDisk *disk, const PmOperation *op, char *err,
    size_t errlen);

/* Waliduje całą kolejkę na kopii modelu, łącznie z dostępnością backendu,
 * wyrównaniem, granicami, nakładaniem i stanem zamontowania. */
int pm_plan_validate(const PmDisk *disk, const PmPlan *plan,
    const PmBackendCaps *caps, char *err, size_t errlen);

/* Sprawdza, czy plan nie dotyka zamontowanej partycji ani jej rodzica
 * (kontenera) z zamontowanym dzieckiem. Operacje na innych, niezamontowanych
 * partycjach tego samego dysku są dozwolone. Zwraca 1 i opis w err przy
 * konflikcie, 0 gdy plan jest bezpieczny względem mountów. */
int pm_plan_mount_conflict(const PmDisk *disk, const PmPlan *plan, char *err,
    size_t errlen);

/* Czy w disklabelu jest dość wolnych liter i-p na wpisy aliasów dla
 * wszystkich partycji MBR/GPT spoza kontenera OpenBSD? Backend zapisuje
 * takie wpisy automatycznie, więc GUI może pokazać FORMAT takiej partycji
 * jako możliwy dokładnie wtedy, gdy ta funkcja zwraca 1. */
int pm_disk_foreign_alias_capacity(const PmDisk *disk);

/* Wykonuje plan atomowo na obrazie: kopia tymczasowa, zapis tablicy,
 * formatowanie, rename na oryginał, ponowny odczyt i weryfikacja. */
int pm_plan_execute_image(const char *path, const PmDisk *disk,
    const PmPlan *plan, PmDisk *out, char *err, size_t errlen);

/* Wykonanie na fizycznym urządzeniu: w 0.2 wymaga uprzywilejowanego
 * backendu; bez niego zwraca czytelny błąd (bez obchodzenia uprawnień). */
int pm_plan_execute_device(const char *device, const PmDisk *disk,
    const PmPlan *plan, PmDisk *out, char *err, size_t errlen);

/* Odciska model dysku (schemat, sektory, partycje) do wykrywania zmiany
 * urządzenia między przygotowaniem a wykonaniem planu. */
uint64_t pm_disk_fingerprint(const PmDisk *disk);

/* Serializacja planu do pliku tekstowego (tylko ops.c wykonuje zapis).
 * device to nazwa urządzenia (np. "sd0"), base to aktualny model. */
int pm_plan_save(const char *path, const char *device, const PmDisk *base,
    const PmPlan *plan, char *err, size_t errlen);

/* Wczytuje i ściśle waliduje plan. Ścieżka planu musi być zwykłym plikiem. */
int pm_plan_load(const char *path, PmDevicePlan *out, char *err,
    size_t errlen);

/* Czytelny opis operacji do kolejki/podglądu. */
void pm_op_describe(const PmOperation *op, char *out, size_t outlen);
void pm_op_describe_translated(const PmOperation *op, char *out, size_t outlen,
    const char *(*translate)(const char *));
void pm_op_describe_for_disk_translated(const PmDisk *disk,
    const PmOperation *op, char *out, size_t outlen,
    const char *(*translate)(const char *));

/* Największy wolny obszar (top-level lub wewnątrz partycji LABEL). */
int pm_plan_largest_free(const PmDisk *disk, const char *parent_id,
    PmFreeRegion *out, char *err, size_t errlen);

/* Granice geometryczne RESIZE. Dla ext minimum FS jest nieustalone;
 * 1 MiB to tylko minimum tablicy. Narzędzia muszą sprawdzić FS przed zapisem.
 * Nieznany/unused/none: wykonanie wymaga pełnego odczytu i samych zer.
 * FFS/FAT/NTFS shrink oraz przenoszenie początku są niedostępne.
 *
 * min_lba/max_lba są rozmiarami w sektorach partycji (nie końcami LBA).
 * Wartości są już przycięte do wyrównania wymaganego przez dany poziom:
 * GPT/MBR - 1 MiB, disklabel - jeden sektor. Dla zamontowanego FFS
 * powiększenie jest zgłaszane jako niedostępne, bo growfs(8) w OpenBSD 8.0
 * obsługuje wyłącznie systemy odmontowane. */
int pm_partition_resize_limits(const PmDisk *disk, const PmPartition *part,
    uint64_t *min_lba, uint64_t *max_lba, int *can_shrink, int *can_grow,
    char *reason, size_t reasonlen);

/* Sprawdza dostępność powiększania partycji w lewo (MOVE + GROW w jednym
 * RESIZE/APPLY) z zachowaniem końcowej granicy. Zwraca 0 gdy możliwe,
 * -1 gdy niedostępne (z opcjonalnym powodem w reason). */
int pm_partition_can_resize_left(const PmDisk *disk, const PmPartition *part,
    const PmBackendCaps *caps, uint64_t *min_start_lba, uint64_t *max_size_lba,
    char *reason, size_t reasonlen);

/* Wymagane wyrównanie nowego rozmiaru (w sektorach partycji).
 * GPT/MBR: 1 MiB. Disklabel: 1 sektor (etykieta przechowuje dowolny sektor). */
uint64_t pm_partition_resize_alignment(const PmDisk *disk,
    const PmPartition *part);

/* Najmniejszy dopuszczalny rozmiar geometryczny w sektorach (1 MiB,
 * ograniczony aktualnym rozmiarem). */
uint64_t pm_partition_resize_min_lba(const PmDisk *disk,
    const PmPartition *part);

/* Przycina żądany rozmiar do [min_lba,max_lba] i wyrównania. Wartość
 * równa aktualnemu rozmiarowi jest zachowana bez zmian. Przy powiększaniu
 * wynik jest większy od aktualnego, gdy tylko pozwala na to max_lba. */
uint64_t pm_partition_resize_snap(const PmDisk *disk, const PmPartition *part,
    uint64_t requested, uint64_t min_lba, uint64_t max_lba);

/* Walidacja trwałego katalogu kopii dump dla SHRINK FFS (poza /tmp,
 * /var/tmp, dowiązaniami do nich, ulotnymi FS i zmniejszaną partycją;
 * zwraca wolne miejsce w bajtach). */
int pm_backup_dir_validate(const char *dir, const PmDisk *disk,
    const PmPartition *part, uint64_t *avail_bytes, char *err, size_t errlen);

/* Wybór bezpiecznego domyślnego katalogu kopii dump (preferuje osobny
 * fizyczny dysk; brak fallbacku do /tmp i /var/tmp — ustawia out=""
 * i zwraca -1, gdy trzeba jawnego wyboru użytkownika). */
int pm_backup_dir_pick_default(const PmDisk *disk, const PmPartition *part,
    uint64_t need_bytes, char *out, size_t outlen);

int pm_verify_reload(const PmDisk *expected, const PmDisk *loaded,
    int device, char *err, size_t errlen);

#endif /* PM_OPS_H */
