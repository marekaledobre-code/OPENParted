#ifndef PM_DEVICE_H
#define PM_DEVICE_H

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

#endif /* PM_DEVICE_H */
