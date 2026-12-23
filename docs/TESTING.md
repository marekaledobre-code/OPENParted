# Testy OPENParted

Zasada nadrzędna: **żaden test nie zapisuje na dysk systemowy ani na
cudzy nośnik**. Testy destrukcyjne wykonuje się wyłącznie na własnych
plikach obrazów lub na wolnych urządzeniach `vnd`, po sprawdzeniu ich
stanu.

## Testy domyślne (bezpieczne)

```sh
make test
```

Zestaw obejmuje:

- `tests/test_model` — parsery MBR/GPT/disklabel, mapowanie typów,
  prezentację ext2/3/4 i klasyfikację superbloku,
- `tests/test_detect` — wykrywanie dysków i ścieżkę pomocnika,
- `tests/test_image` — odczyt/zapis obrazów, integralność GPT (S-02)
  na celowo uszkodzonych kopiach, wykrywanie ext2/3/4 (W-03),
- `tests/test_ops` — planowanie, walidacja, kolejka operacji,
- `tests/test_device` — plan urządzenia, mounty, odmowy, tożsamość
  nośnika (K-02), brak zapisu na urządzenia,
- `tests/test_scenarios` — pełne scenariusze CREATE/DELETE/FORMAT/RESIZE
  na obrazach,
- `tests/test_auth` i `tests/test_types` — autoryzacja i katalog typów,
- `tests/audit_source.sh` — statyczny audyt źródeł,
- testy GUI (`run_gui_test.sh`, `run_gui_image_test.sh`).

Testy GUI wymagają serwera X; skrypty same uruchamiają `Xvfb :99`, jeśli
dyspozycja nie jest dostępna.

## Testy wymagające uprawnień lub sprzętu (opcjonalne)

- `sh tests/run_device_test.sh` — sprawdza backend na realnym systemie:
  mounty, `doas -C/-n`, PTY i brak zapisów do `/dev`. Wymaga dysku
  systemowego oraz drugiego, niezamontowanego urządzenia; **tylko odczyt
  i odmowy**, bez zapisu.
- `sh tests/run_gui_pqi_test.sh` — pełny plan GUI na obrazie odtwarzającym
  nośnik; wymaga obrazu `tests/out/usb-pqi.img` zbudowanego lokalnie.
  Obraz nie jest częścią repozytorium.
- `doas sh tests/linux_ext_vnd_e2e.sh` — rzeczywiste ext2/ext3/ext4 na
  wolnym `vnd`; skrypt sam sprawdza `vnconfig -l`, nigdy nie odłącza
  cudzego `vnd` i nie dotyka dysków fizycznych. Wymaga e2fsprogs.
- `make linux-ext-test` — jak wyżej.

## Czego testy nie obejmują

- Zapisów na fizyczne nośniki w automatyzacji.
- Zmniejszania partycji FFS/FAT/NTFS (funkcja nie jest implementowana).
- Gwarancji atomowości całego planu na urządzeniu (patrz
  `docs/SECURITY.md`).

## Weryfikacja poprawki K-02

`tests/test_device` sprawdza:

- zgodność SHA-256 z wektorem FIPS 180-4,
- powtarzalność tożsamości nośnika i zmianę po zmianie bajtu,
- odrzucenie modelu bez DUID/GUID jako niejednoznacznego,
- odrzucenie starego planu `PMPLAN 1` bez tożsamości.

`tests/run_device_test.sh` sprawdza, że `--check` bez root jawnie
raportuje `precheck=ok full=no` i nie ogłasza pełnego `PMCHECK ok`.


## Regresja RESIZE (2026-11-18)

`make resize-test` uruchamia test metadanych pomocnika i natywne testy plików
obrazów opisane w [RESIZE.md](RESIZE.md). Nie wymaga doas i nie zapisuje urządzeń.
`tests/test_resize_vnd.py` to oddzielny test jądra/backendu wymagający doas,
wyłącznie z nowymi obrazami na wcześniej wolnym vnd. Nie wolno raportować go
jako zaliczonego na podstawie testów zwykłych plików.

`PM_TEST_APP` pozwala istniejącym bezpiecznym testom GUI sprawdzić binarkę
kandydującą bez zastępowania programu użytkownika. `PM_SELFTEST_RESIZE=1`
w trybie `--image ... --self-test` otwiera prawdziwy dialog, sprawdza stan
początkowy, dostępność wzrostu FS i anulowanie bez zmiany kolejki.
`PM_SELFTEST_RESIZE_SCREENSHOT=/bezwzględna/ścieżka.png` zapisuje zrzut dialogu.

## Physical sd1 test reported by the user, 2026-12-23

The user personally reports completing CREATE, DELETE and FORMAT on physical
`sd1`; MOVE at 27–29 MB/s; SHRINK of FFS and ext4; GROW of ext4 from 102
to 150 GiB; and CREATE plus FORMAT of a second OpenBSD disklabel partition.
This is user-reported physical-device evidence, distinct from the older
read-only PQI rehearsal and from automated image/`vnd` tests. The statement
does not identify every formatter or file-system variant, and this release
does not claim that all formats were physically verified. No raw log or
independent reproduction is included with this report.
