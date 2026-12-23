/*
 * pm_identity.h - trwała tożsamość nośnika (K-02).
 *
 * Tożsamość jest liczona z surowej zawartości nośnika (sektor rozruchowy,
 * nagłówki i tablice GPT, sektory disklabel), a nie z nazwy urządzenia,
 * rozmiaru ani samej geometrii tablicy. Dzięki temu plan przygotowany dla
 * jednego nośnika nie zostanie wykonany na innym o podobnym układzie.
 *
 * Moduł nie zależy od modelu (PmDisk): czyta wyłącznie deskryptor i bajty
 * urządzenia, więc może go użyć zarówno pomocnik setgid, jak i backend root
 * oraz warstwa obrazów. Weryfikacja w backendzie odbywa się na tym samym
 * deskryptorze, który następnie wykonuje zapis.
 */
#ifndef PM_IDENTITY_H
#define PM_IDENTITY_H

#include <stddef.h>
#include <stdint.h>

#include "pm_model.h"

/* 64 znaki hex + NUL. */
#define PM_IDENTITY_LEN 65

/* Dozwolone źródła tożsamości w planie. */
#define PM_IDENTITY_SRC_NONE "none"	/* niejednoznaczna - zapis zabroniony */
#define PM_IDENTITY_SRC_RAW "raw"	/* surowa zawartość nośnika */
#define PM_IDENTITY_SRC_MODEL "model"	/* tylko DUID/GUID z odczytu */

/*
 * Liczy tożsamość z otwartego deskryptora. total_bytes to rozmiar nośnika
 * (dla urządzeń znakowych potwierdzony na otwartym deskryptorze).
 * Zwraca 0 i 64 znaki hex w out albo -1 z opisem w err.
 */
int pm_identity_medium_fd(int fd, uint64_t total_bytes, uint32_t sector_size,
    char *out, size_t outlen, char *err, size_t errlen);

/* Potwierdza granice urządzenia odczytem pełnych, wyrównanych sektorów.
 * Wymagane przez surowe urządzenia znakowe OpenBSD (odczyt 1 B nie działa). */
int pm_identity_check_capacity_fd(int fd, uint64_t total_bytes,
    uint32_t sector_size, char *err, size_t errlen);

/* Tożsamość z metadanych modelu - wyłącznie fallback, gdy surowy odczyt
 * nie jest dostępny (np. stary pomocnik setgid). Zwraca -1, jeśli model nie
 * zawiera żadnego trwałego identyfikatora (brak DUID, GUID dysku i GUID
 * partycji) - taki nośnik jest niejednoznaczny. */
int pm_identity_model(const PmDisk *disk, char *out, size_t outlen);

/*
 * Wyciąga geometrię z tekstu disklabel(8): "bytes/sector:" (lub
 * "sectorsize:") i "total sectors:". Zwraca 0, gdy oba pola są poprawne.
 * Wspólne dla pomocnika i testów, aby format wyjścia nie mógł się rozminąć.
 */
int pm_identity_label_geometry(const char *text, uint32_t *sector_size,
    uint64_t *total_sectors);

/* 1, jeśli łańcuch jest poprawną tożsamością (64 znaki hex). */
int pm_identity_valid(const char *id);

/* Porównanie w czasie stałym dla poprawnych tożsamości. 1 = równe. */
int pm_identity_equal(const char *a, const char *b);

/* SHA-256 - publiczne dla testów wektorów. */
void pm_sha256(const void *data, size_t len, unsigned char digest[32]);
void pm_sha256_hex(const unsigned char digest[32], char *out, size_t outlen);

#endif /* PM_IDENTITY_H */
