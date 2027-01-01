# Model bezpieczeństwa OPENParted (0.6.2)

*Wersja angielska: [SECURITY.md](SECURITY.md)*

Dokument opisuje granice zaufania, mechanizmy integralności, poprawki bezpieczeństwa pamięci, zasady odzyskiwania oraz znane ograniczenia OPENParted `0.6.2` na OpenBSD 8.0 amd64. Nie zastępuje formalnego niezależnego audytu bezpieczeństwa.

## 1. Separacja uprawnień i piaskownice

- **GUI (`openbsd-partition-manager`):** działa jako zwykły użytkownik i nigdy nie otwiera urządzeń dyskowych do zapisu. Ograniczone przez `pledge(2)` (`inet` wyłącznie przy `DISPLAY` TCP) oraz `unveil(2)`.
- **Pomocnik odczytu (`pm-priv-helper`):** opcjonalny pomocnik `setgid operator` bez ścieżki zapisu (`pledge("stdio rpath proc exec disklabel")`, bez `wpath`/`cpath`). Uruchamia wyłącznie root-owned `/sbin/disklabel` i `/sbin/fdisk` przez `execve(2)` ze stałym `PATH` i `LC_ALL=C`.
- **Uprzywilejowany backend urządzeń (`pm-device-backend`):** uruchamiany wyłącznie przez `/usr/bin/doas` w PTY (bez obsługi hasła w backendzie, bez `xterm`, bez `system()`/`popen()`/`/bin/sh`). Weryfikuje właściciela i tryb katalogu (`0700`) oraz pliku planu (`0600`), ogranicza dostęp przez `unveil(2)` i działa pod `pledge("stdio rpath wpath cpath proc exec disklabel")`.
- **Narzędzia zewnętrzne:** wywoływane wyłącznie przez `execve(2)` ze stałą listą argumentów i jawnym środowiskiem; na urządzeniach weryfikowane przez `lstat(2)` jako zwykłe pliki roota niezapisywalne dla grupy/innych.

## 2. Tożsamość nośnika i powiązanie deskryptora (K-02)

Plan urządzenia zawiera 64-znakową tożsamość SHA-256 (`identity`) oraz źródło (`identity_source`):

- `raw` — SHA-256 surowych sektorów (sektor 0 MBR, nagłówki i tablice GPT, wykryte sektory disklabel).
- `model` — fallback bez surowego odczytu (schemat, geometria, DUID, GUID dysku i partycji; wymaga trwałego identyfikatora, inaczej `none`).
- `none` — nośnik niejednoznaczny; zapis odrzucony.

Przed pierwszym zapisem `pm-device-backend`:
1. Otwiera `/dev/r<dysk>c` raz (`O_RDWR` dla `--apply`, `O_RDONLY` dla `--check`) i potwierdza `S_ISCHR` oraz zgodność `st_rdev`.
2. Wyprowadza geometrię bezpośrednio z otwartego deskryptora (`descriptor_geometry()`, bez `ioctl(DIOCGDINFO)`, niezgodnego z używanym zestawem `pledge`).
3. Ponownie liczy i porównuje tożsamość nośnika na tym samym deskryptorze.
4. Ponownie sprawdza mounty per partycja i zapisuje tym samym deskryptorem.

## 3. Integralność tablic i bezpieczeństwo parserów

- **Integralność GPT (S-02):** sprawdza sygnaturę, wersję 1.0, rozmiar nagłówka, wyzerowane `reserved`, CRC32 nagłówka i wpisów, bezprzepełnieniowe granice LBA, spójność kopii zapasowej i bajtową równość obu tablic wpisów. Każda niespójność ustawia `write_allowed = 0`.
- **Integralność MBR / EBR:** bezprzepełnieniowa walidacja granic Extended, wykrywanie pętli EBR, łączy wstecznych, zagnieżdżonych Extended, zerowych wpisów, nakładania partycji logicznych i łańcuchów > `PM_MAX_EBR_CHAIN` (60).
- **Utwardzenie loadera obrazów i disklabel:**
  - `label_checksum()`, `read_label_at()`, `parse_label_buf()` i `pm_image_verify_label_fd()` wymuszają `d_npartitions <= MAXPARTITIONS` (16), zapobiegając odczytowi poza stosem na uszkodzonych obrazach (w tym `d_npartitions = 65535`).
  - `pm_image_init()` zeruje obszary GPT w 4 KiB porcjach (`pwrite_zero_range()`), usuwając wcześniejszy odczyt poza buforem stosu.
  - `pread_full()`/`pwrite_full()` odrzucają offsety/długości ponad `INT64_MAX`, a `pm_image_load()` usuwa niekompletny wpis `list->count` przy błędzie parsera.
  - `pm_image_write()`, `pm_image_init()`, `pm_image_extract_partition()` i `pm_image_resize_partition()` otwierają plik z `O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC` i walidują `fstat(fd, &st)` + `S_ISREG`, usuwając okna TOCTOU `stat() → open()` i blokowanie na FIFO.
- **Bezpośrednia weryfikacja disklabel:** po zapisie etykiety backend czyta surowy sektor etykiety z nośnika i weryfikuje magic, sumę kontrolną, `boundstart`/`boundend`, partycję `c`, dzieci oraz aliasy `i-p`.

## 4. Operacje FS, odzyskiwanie i polityka limitów czasu

- **Potwierdzona detekcja FS (W-03):** typy ext2/3/4, NTFS, FAT, FFS/UFS i inne są potwierdzane z superbloku/BPB; wpisy niepotwierdzone (`ext2/3/4?`, `NTFS?`) blokują zmniejszanie.
- **OpenBSD FFS SHRINK — odzyskiwanie i integralność:**
  - Rozwiązuje kanoniczną ścieżkę (`realpath(3)`) i odrzuca pustą ścieżkę, `/tmp`, `/tmp/*`, `/var/tmp`, `/var/tmp/*` (w OpenBSD 8.0 `/var/tmp -> ../tmp`, czyszczone przy starcie przez `/etc/rc` i okresowo przez `/etc/daily`), dowiązania prowadzące do `/tmp` lub `/var/tmp`, katalogi bez uprawnień zapisu lub `MNT_RDONLY`, ulotne/pseudosystemy plików (`mfs`, `tmpfs`, `procfs`, `kernfs`, `fdesc`, `cd9660`) oraz zmniejszany system plików (`f_mntonname`, `f_mntfromname`, `st_dev`/`st_rdev`); preferuje osobny fizyczny dysk i nigdy nie wykonuje cichego fallbacku do `/tmp` ani `/var/tmp`.
  - Wykonuje migawkę RO drzewa (SHA-256 plików + hierarchia, uprawnienia, UID/GID, flagi BSD `st_flags`, symlinki, hardlinki, mtime, węzły specjalne), tworzy `backup.dump` z `fsync()`, weryfikuje go przez pełny odczyt SHA-256 i `restore -t` oraz zapisuje `backup.info`.
  - Uruchamia `restore -r` **bez `-y`** i sprawdza wyjście pod kątem ostrzeżeń o błędach odczytu nawet przy kodzie wyjścia 0.
  - Wykonuje niezależne `fsck_ffs -fn`, kontrolę rozmiaru FFS, ponowny montaż RO z porównaniem SHA-256 i metadanych oraz `pm_verify_reload` **przed** usunięciem kopii `backup.dump`.
  - Po awarii zachowuje `backup.dump` i `backup.info`, raportuje rzeczywisty stan (`TABLE_WRITING`, `TABLE_WRITTEN`, `NEWFS_STARTED`, `NEWFS_DONE`, `RESTORE_STARTED`, `RESTORED`, `VERIFIED`) i dokładną kanoniczną ścieżkę kopii z `partial=1` oraz nigdy nie deklaruje fikcyjnego rollbacku.
- **Polityka timeoutów:** narzędzia tylko do odczytu mają ograniczony timeout bezczynności (`SIGTERM` przed `SIGKILL`); narzędzia modyfikujące/zapisujące **nie są automatycznie zabijane `SIGKILL`** przy ciszy stdout/stderr.
- **Audyt źródeł (`tests/audit_source.sh`):** przed kontrolami statycznymi usuwane są komentarze C (brak fałszywych PASS z komentarzy), a dodatkowo kontrole `[binary/nm]` weryfikują brak zakazanych symboli (`system`, `popen`, `execl*`, `execvp*`, `posix_spawn`, `getpass`, `readpassphrase`, `ioctl`, `pwrite`, `open`) bezpośrednio w skompilowanych plikach obiektowych `build/*.o`.

- **Walidacja GROW FreeBSD UFS1/UFS2 przed zapisem GPT (0.6.2)**: przed zapisaniem nowych granic GPT przy powiększaniu FreeBSD UFS1/UFS2 `pm-device-backend` wykonuje walidację read-only `growfs_freebsd -N -s <target>` (`pm_external_grow_check()`), a `growfs_freebsd` pilnuje granic grupy cylindrów przy relokacji tablicy `csum` (`check_csum_bounds()`) bez osłabiania walidacji superbloku.

## 5. Znane ograniczenia

- **Brak transakcyjności planu urządzenia:** utrata zasilania lub błąd I/O po rozpoczęciu zapisów może pozostawić stan częściowy (`partial=1`).
- **Identyczne klony nośników (K-02):** dwa identyczne bajtowo dyski mają ten sam hash `raw`.
- **Dostępność sanitizerów na OpenBSD 8.0:** Clang na OpenBSD 8.0 amd64 nie obsługuje `-fsanitize=address`; weryfikacja używa natywnego UBSan (`-fsanitize=undefined -fsanitize-minimal-runtime -fno-sanitize-recover=all`) oraz `MALLOC_OPTIONS=CFJGS`.
- **Brak formalnego audytu kryptograficznego:** SHA-256 jest weryfikowane wektorami FIPS 180-4 oraz systemowym `<sha2.h>`.
