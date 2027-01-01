# RESIZE, MOVE, GROW, SHRINK i RESIZE LEFT (0.6.2)

*Wersja angielska: [RESIZE.md](RESIZE.md)*

Dokument opisuje bieżące zachowanie operacji zmiany rozmiaru i przenoszenia partycji w OPENParted `0.6.2` na OpenBSD 8.0 amd64: kolejność etapów, weryfikację, zasady odzyskiwania i znane ograniczenia. Opisy odpowiadają rzeczywistemu kodowi i wykonanym testom; ścieżki niezweryfikowane sprzętowo są wyraźnie zaznaczone.

## 1. Macierz obsługiwanych systemów plików

| Cel / system plików | SHRINK | GROW (granice + FS) | MOVE / RESIZE LEFT | Mechanizm i uwagi |
| --- | --- | --- | --- | --- |
| **ext2 / ext3 / ext4** (blok 4 KiB, wewnętrzny journal, bez szyfrowania/meta_bg) | **Natywny in-place** (`e2fsck -fn` → `resize2fs` → `e2fsck -fn` → granice) | **Tak** (granice → `e2fsck -fn` → `resize2fs` → `e2fsck -fn`) | **Tak** (`MOVE` + `RESIZE LEFT` w jednym APPLY) | Wymaga zaufanych `/usr/local/sbin/e2fsck` i `/usr/local/sbin/resize2fs`. |
| **NTFS** (potwierdzony BPB) | **Natywny in-place** (`ntfsresize -n` → `ntfsresize` → boot → granice) | **Tak** (granice → `ntfsresize` → boot) | **Tak** (`MOVE` + `RESIZE LEFT`) | Wymaga zaufanego `/usr/local/sbin/ntfsresize`; niepotwierdzony `NTFS?` jest odrzucany. |
| **FAT16 / FAT32** | **Natywny in-place** (wbudowana kontrola klastrów/FAT; odmowa przy zajętych klastrach za celem) | **Tak** (wbudowany GROW FAT + BPB) | **Tak** (`MOVE` + `RESIZE LEFT`) | Zmniejszanie FAT12 jest odrzucane. |
| **NetBSD FFSv1** (`ffsv1`) | **Natywny in-place** (`resize_netbsd` + `pm_ffsv1_check_fd` przed/po) | **Tak** (`resize_netbsd`) | **Tak** (`MOVE` + `RESIZE LEFT`) | Portowany `/usr/local/sbin/openparted/resize_netbsd`. |
| **NetBSD FFSv2** (`ffsv2`) | **Migracja offline** (`migrate_bsd_ufs` + `newfs_netbsd` + `fsck_netbsd`) | **Tak** (`resize_netbsd`) | **Tak** (`MOVE` + `RESIZE LEFT`) | Tworzy mniejszy FS, weryfikuje SHA-256, metadane, extattr/ACL i `fsck_netbsd` przed nadpisaniem źródła. |
| **FreeBSD UFS1 / UFS2** (`ufs1`, `ufs2`) | **Migracja offline** (`migrate_bsd_ufs` + `newfs_freebsd` + `fsck_freebsd`) | **Tak** (`growfs_freebsd` z walidacją `-N` przed GPT i ochroną granicy CG dla `csum`) | **Tak** (`MOVE` + `RESIZE LEFT`) | Ten sam potok migracji z `fsck_freebsd`; obsługa sektorów 512 B i 4096 B. |
| **OpenBSD FFS** (`ffs` na disklabel urządzenia `a-p`) | **Kopia / odtworzenie** (`dump` → `newfs` → `restore`, tylko urządzenie) | **Tak** (`growfs` na niezamontowanej partycji) | **MOVE** na disklabel; **RESIZE LEFT** na urządzeniu | Szczegóły katalogu roboczego, weryfikacji i odzyskiwania w sekcjach 3–4. Wyłączone na plikach obrazów. |
| **exFAT / linux-swap** | Odmowa | **Tak** (wbudowany GROW) | **Tak** (`MOVE` + `RESIZE LEFT`) | Zmniejszanie swap na urządzeniu zablokowane bez niezależnej kontroli `swapctl`. |
| **f2fs** | Odmowa | **Tak** (`resize.f2fs`) | **Tak** | Tylko GROW. |
| **XFS / Btrfs / HFS / HFS+ / NILFS2 / UDF / APFS** | Odmowa | Tylko granice (bez wzrostu FS) | Tylko **MOVE** | Brak bezpiecznego narzędzia zmiany rozmiaru na OpenBSD. |
| **MBR Extended / EBR** | Tak (odmowa przy ucięciu dzieci logicznych) | Tak | Obsługiwane (w tym MOVE logicznych i bezstratne `TO_LOGICAL`) | Łańcuch EBR walidowany przed i po zmianie. |
| **Partycja bez FS** | Wyłącznie po pełnym sprawdzeniu samych zer | Tak (granice) | Tak | Dowolny niezerowy bajt blokuje SHRINK; nieznany FS nie jest traktowany jako pusty. |

## 2. Kolejność operacji

- **SHRINK:** zmniejszenie lub migracja systemu plików oraz niezależna weryfikacja integralności zawsze wykonują się **przed** zmniejszeniem granic partycji.
- **GROW:** na urządzeniach najpierw zapisywane są większe granice i odświeżana jest geometria jądra, dopiero potem powiększany jest FS. Na obrazach operacje pracują na kopiach roboczych i podmieniają plik atomowo po weryfikacji.
- **MOVE:** kopiuje dane w blokach 8 MiB (od końca przy nakładaniu w prawo, od początku przy nakładaniu w lewo), liczy sumy kontrolne bloków, wykonuje `fsync()`, odczytuje i weryfikuje każdy blok, a następnie aktualizuje tablicę i offsety BPB/hidden sectors. Bloki zerowe są zawsze zapisywane, aby nie pozostawić starych danych w obszarze docelowym.
- **RESIZE LEFT (jedno APPLY):** etap 1/2 (`MOVE` + weryfikacja + granice) oraz etap 2/2 (`GROW` systemu plików). Błąd etapu 1 zatrzymuje operację przed etapem 2; błąd etapu 2 raportuje rzeczywisty stan częściowy bez fikcyjnego cofania.

## 3. Natywny SHRINK vs migracja offline vs OpenBSD FFS (`dump`/`newfs`/`restore`)

1. **Natywny SHRINK in-place (`ext2/3/4`, `NTFS`, `FAT16/32`, `NetBSD FFSv1`):**
   - Narzędzie FS relokuje dane i zmniejsza FS w miejscu, z kontrolami przed i po (`e2fsck -fn`, `ntfsresize -n`, `pm_ffsv1_check_fd`) oraz niezależną weryfikacją superbloku/BPB.
2. **Migracja offline (`NetBSD FFSv2`, `FreeBSD UFS1/UFS2`):**
   - Buduje nowy mniejszy obraz FS w katalogu roboczym, kopiuje dane i metadane przez `migrate_bsd_ufs`, weryfikuje go niezależnym `fsck` (`fsck_netbsd`/`fsck_freebsd`) oraz porównaniem SHA-256, metadanych i extattr/ACL **przed** nadpisaniem źródła. Niewspierane cechy FS powodują bezpieczną odmowę przed zapisem.
3. **OpenBSD FFS (`ffs` na urządzeniu disklabel `a-p`):**
   - `growfs(8)` obsługuje wyłącznie powiększanie. Ścieżka SHRINK wykonuje:
     1. Kontrolę wstępną: brak montowania, `fsck_ffs -fn`, inspekcję superbloku, ocenę rozmiaru docelowego i walidację trwałego katalogu kopii.
     2. Montaż źródła tylko do odczytu (`mount -r -o nodev,nosuid,noexec`), pełną migawkę drzewa (SHA-256 plików, hierarchia katalogów, uprawnienia, UID/GID, flagi BSD `st_flags`, symlinki, topologia hardlinków, mtime, węzły specjalne) i odmontowanie.
     3. `/sbin/dump -0 -a -f backup.dump`, trwały `fsync()` pliku i katalogu, pełny odczyt SHA-256 kopii, kontrolę spisu przez `/sbin/restore -t` oraz zapis pliku metadanych `backup.info` z `fsync()`.
     4. Zapis zmniejszonej tablicy partycji, bezpośrednią weryfikację disklabel i odświeżenie etykiety jądra.
     5. `/sbin/newfs -O <1|2>`, montaż RW, `/sbin/restore -r -f backup.dump` (**bez flagi `-y`**, aby błędy odczytu nie były automatycznie pomijane; dodatkowo analiza wyjścia pod kątem ostrzeżeń o błędach/resync nawet przy kodzie wyjścia 0), usunięcie `restoresymtable`, przywrócenie oryginalnego `atime`/`mtime` symlinków przez `utimensat(AT_SYMLINK_NOFOLLOW)` (OpenBSD `restore(8)` nie przywraca czasów symlinków) i `umount`.
     6. Niezależne `/sbin/fsck_ffs -fn`, sprawdzenie rzeczywistego rozmiaru FFS, ponowny montaż RO i pełne porównanie drzewa (SHA-256 + metadane) z migawką sprzed operacji.
     7. Pełny ponowny odczyt urządzenia (`pm_device_load` + `pm_verify_reload`) i potwierdzenie sygnatury FFS.
     8. **Dopiero po przejściu wszystkich kontroli** usuwane są `backup.dump`, `backup.info` i katalog roboczy.

## 4. Wymagania katalogu roboczego i procedury odzyskiwania

- **Zakaz `/tmp`, `/var/tmp`, dowiązań do katalogów tymczasowych i ulotnych FS:** w OpenBSD 8.0 `/var/tmp` jest dowiązaniem symbolicznym do `../tmp` (`/tmp`), które jest bezwarunkowo czyszczone przy rozruchu przez `/etc/rc` oraz okresowo przez `/etc/daily` (`hier(7)`, `daily(8)`). OpenBSD FFS SHRINK rozwiązuje kanoniczną ścieżkę (`realpath(3)`) i odrzuca pustą ścieżkę, `/tmp`, `/tmp/*`, `/var/tmp`, `/var/tmp/*`, wszelkie dowiązania symboliczne (oraz podścieżki pod nimi) prowadzące do `/tmp` lub `/var/tmp`, katalogi bez uprawnień zapisu lub zamontowane tylko do odczytu, ulotne/pseudosystemy plików (`mfs`, `tmpfs`, `procfs`, `kernfs`, `fdesc`, `cd9660`) oraz katalogi leżące na zmniejszanym systemie plików (weryfikacja po punkcie montowania, ścieżce urządzenia oraz jądrowym `st_dev`/`st_rdev`). Dostępne miejsce (`>= 1.5 × zajęte + 16 MiB`) i uprawnienia zapisu są sprawdzane **przed** jakąkolwiek zmianą destrukcyjną.
- **Preferowany osobny nośnik fizyczny i brak cichego fallbacku:** automatyczny wybór preferuje zapisywalny, trwały katalog na osobnym fizycznym dysku (`getmntinfo(3)` / `$HOME`). Program nigdy nie proponuje ani nie używa awaryjnie `/tmp` ani `/var/tmp`; gdy nie można bezpiecznie wskazać domyślnego trwałego katalogu, pole pozostaje puste i wymagany jest jawny wybór użytkownika.
- **Brak fikcyjnego rollbacku:** przy awarii po utworzeniu zweryfikowanej kopii `backup.dump` (zapis tablicy, `newfs`, `restore`, `fsck_ffs -fn`, weryfikacja SHA-256/metadanych lub końcowy reload) program **nie wykonuje** ślepego cofania i **nie usuwa** `backup.dump` ani `backup.info`. Raportuje rzeczywisty etap, stan nośnika (z jednoznacznym rozróżnieniem zapisu tablicy w toku, zapisanej tablicy przed `newfs`, rozpoczętego/częściowego `newfs`, ukończonego `newfs` przed `restore`, rozpoczętego/nieukończonego `restore`, ukończonego `restore` z błędem weryfikacji oraz pełnej weryfikacji danych z błędem końcowego reloadu) oraz dokładną ścieżkę zachowanej kopii odzyskiwania.

## 5. Limity czasu i bezpieczne przerywanie

- **Operacje odczytu** (`fdisk`, `disklabel`, `fsck -fn`, `restore -t`, `mount -r`, `ntfsresize -n`) mają ograniczony timeout bezczynności (30 min) z łagodnym `SIGTERM` przed `SIGKILL`.
- **Operacje modyfikujące** (`dump`, `restore -r`, `newfs`, `growfs`, `mkfs.*`, `resize2fs`, `ntfsresize`, `resize_netbsd`, `growfs_freebsd`, `migrate_bsd_ufs`) **nie są zabijane automatycznym `SIGKILL`** z powodu ciszy na stdout/stderr. Backend (`device.c` i `image.c`) emituje `PMHEARTBEAT` przy starcie narzędzia (`0s`) oraz co 5 sekund wg zegara monotonicznego (również podczas aktywnego wyjścia podprocesu), prezentując rzeczywisty etap i czas pracy bez fikcyjnych procentów ani ETA. `PMMOVE` raportuje rzeczywisty procent i MiB/s podczas `MOVE`/`SHIFT` (w tym `RESIZE LEFT` etap 1/2 `MOVE`), `PMFORMAT` raportuje rzeczywisty procent tam, gdzie jest dostępny, a `RESIZE LEFT` etap 2/2 (`GROW`) przechodzi bezpośrednio na raportowanie etapu `PMHEARTBEAT`.
- **Bezpieczne punkty anulowania:** wyłącznie przed rozpoczęciem zmian destrukcyjnych. GUI nie udostępnia bezwarunkowego `SIGKILL` aktywnego zapisu na dysku.

## 6. Zakres testów i znane ograniczenia

- **Potwierdzone testami automatycznymi:** `make test`, `make move-test`, `make resize-left-test`, `make freebsd-grow-test`, `make bsd-shrink-test` (sektory 512 B i 4096 B, obrazy sparse do 2 TiB), symulowane awarie wszystkich etapów OpenBSD FFS SHRINK (brak miejsca, `dump`, `restore -t`, zapis tablicy, `newfs`, `restore` bez `-y`, ostrzeżenie przy exit 0, `fsck_ffs -fn`, rozmiar, 1-bajtowe uszkodzenie SHA-256, metadane/flagi/linki/mtime, reload) oraz odczyt `sd0`/`sd1` bez zapisu.
- **Testy sprzętowe operatora na fizycznym ADATA `sd1` (0.6.2, 2027-01-01):** odrzucenie nieprawidłowego `GROW` na `GPT6` przed zapisem GPT; `SHRINK` i `GROW` na `GPT8` (FreeBSD UFS2), `RESIZE LEFT` na `GPT8` (`44,5 → 54,1 GiB`), `SHRINK` na `sd1a` (`24,7 → 10,4 GiB`), `GROW` na `sd1a` (do `15,1 GiB`), `CREATE`, `DELETE` i `FORMAT`, `CREATE`/`FORMAT`/`GROW` NTFS na `GPT8` do `55,5 GiB` (z działającym raportowaniem postępu `ntfsresize`) oraz działające przesuwalne okna dialogowe i czytelne przyciski kierunku Resize / ON-OFF w FreeBSD/FVWM3 przez SSH X11.
- **Testy sprzętowe zgłoszone przez operatora na `sd1` (0.6.0):** NetBSD FFSv2 SHRINK (`39.3 → 29.8 GiB`), FreeBSD UFS2 SHRINK (`54.1 → 39.8 GiB`) i ponowny GROW (`44.5 GiB`) przeszły weryfikację programu; 2026-12-28 na fizycznym dysku ADATA `sd1` wykonano SHRINK partycji OpenBSD, przesunięcia partycji oraz GROW `GPT 7` (`ffsv2`) do `37 081 841 664 B` z potwierdzeniem zapisu i weryfikacji w GUI (osobnej niezależnej kontroli `fsck` na fizycznym `sd1` nie wykonywano).
- **Pozostałe ograniczenia:** brak transakcyjności wieloetapowych planów urządzenia przy utracie zasilania (`partial=1`); ścieżka OpenBSD FFS SHRINK jest zweryfikowana testami jednostkowymi i symulowanych awarii oraz testem fizycznym na ADATA `sd1` zgłoszonym przez operatora (potwierdzenie w GUI, bez osobnego zewnętrznego `fsck`).
