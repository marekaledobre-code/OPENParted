/*
 * pm_detect.h - wykrywanie dysków: tryb demonstracyjny i rzeczywisty.
 *
 * Tryb rzeczywisty korzysta wyłącznie z mechanizmów tylko do odczytu:
 *   - sysctl(3): hw.disknames, kern.msgbuf,
 *   - getmntinfo(3),
 *   - /sbin/disklabel i /sbin/fdisk uruchamiane bez flag modyfikujących.
 *
 * Brak uprawnień nie jest obchodzony: trafia do opisu dysku jako wyraźna
 * informacja, a program pokazuje tylko to, co udało się wiarygodnie odczytać.
 */
#ifndef PM_DETECT_H
#define PM_DETECT_H

#include "pm_model.h"

/* Wypełnia listę przykładowymi dyskami. Zwraca liczbę dysków lub -1. */
int pm_detect_demo(PmDiskList *list);

/* Wykrywa dyski w trybie tylko do odczytu. Zwraca liczbę dysków lub -1.
 * Opis błędu trafia do err. */
int pm_detect_real(PmDiskList *list, char *err, size_t errlen);

/* Odczyt jednego wskazanego urządzenia (np. świeżo podłączonego USB). */
int pm_detect_device(const char *name, PmDiskList *list, char *err,
    size_t errlen);

/* Kontrola dozwolonych poleceń. Zwraca 1, gdy path/argv opisują wyłącznie
 * odczytowe wywołanie z listy dozwolonych; 0 w przeciwnym razie. */
int pm_command_allowed(const char *path, char *const argv[]);

#endif /* PM_DETECT_H */
