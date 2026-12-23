#ifndef PM_PRIV_H
#define PM_PRIV_H

#include <stddef.h>

#include "pm_model.h"

/*
 * Klient uprzywilejowanego, wyłącznie czytającego pomocnika.
 *
 * Pomocnik jest osobnym programem (bin/pm-priv-helper). Docelowo może być
 * zainstalowany jako setgid operator: urządzenia /dev/rsd*c mają prawa
 * 0640 root:operator, więc grupa operator daje odczyt, ale nie zapis.
 * Aplikacja GUI nigdy nie działa jako root i nie dostaje uprawnień zapisu
 * urządzeń przez ten helper.
 */

/* Szuka pomocnika: $PM_PRIV_HELPER, następnie instalacja w /usr/local/libexec,
 * następnie ./bin/pm-priv-helper. Instalacja musi pochodzić z tego wydania.
 * Zwraca 0 i ścieżkę albo -1. */
int pm_priv_helper_path(char *out, size_t outlen);

/* Odczytuje pełny układ przez pomocnika. W razie powodzenia zastępuje
 * partycje w disk (metadane dysku pozostają). Zwraca 0 lub -1. */
int pm_priv_read(const char *device, PmDisk *disk, char *err, size_t errlen);

#endif /* PM_PRIV_H */
