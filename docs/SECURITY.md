# Model bezpieczeństwa OPENParted

Dokument opisuje zabezpieczenia po audycie oraz świadomie zaakceptowane
ograniczenia. Nie zastępuje niezależnego audytu.

## 1. Granice zaufania

- GUI działa jako zwykły użytkownik i nigdy nie otwiera urządzenia do zapisu.
- Plan jest zapisywany w prywatnym katalogu (0700, plik 0600) i należy do
  użytkownika wywołującego `doas`.
- `pm-device-backend` działa jako root wyłącznie po autoryzacji `doas`;
  weryfikuje właściciela i uprawnienia planu oraz katalogu przed odczytem.
- `pm-priv-helper` jest opcjonalnym, wyłącznie czytającym pomocnikiem
  (setgid `operator`); nie ma ścieżki zapisu.
- Narzędzia systemowe uruchamiane są przez `execv` z jawną listą
  argumentów, bez powłoki.

## 2. Tożsamość nośnika (K-02)

Plan zawiera 64-znakowy hash SHA-256 (`identity`) oraz źródło
(`identity_source`):

- `raw` — hash surowych sektorów: sektor 0 (MBR wraz z kodem rozruchowym
  i sygnaturą), oba nagłówki GPT, obie tablice wpisów oraz sektory
  disklabel znalezione pod początkami partycji. Liczony przez ten sam
  kod w GUI (przez pomocnika), w backendzie i dla obrazów.
- `model` — fallback, gdy surowy odczyt nie jest dostępny: hash schematu,
  geometrii, DUID, GUID dysku i GUID partycji. Wymaga co najmniej jednego
  trwałego identyfikatora; inaczej plan otrzymuje `none`.
- `none` — nośnik niejednoznaczny. Backend odmawia zapisu.

Przed pierwszym zapisem backend:

1. Otwiera `/dev/r<dysk>c` **raz** (O_RDWR; w `--check` O_RDONLY).
2. Sprawdza, że deskryptor jest urządzeniem znakowym i że `st_rdev`
   odpowiada węzłowi sprawdzonemu przy walidacji planu.
3. Ustala geometrię z tego deskryptora (GPT: `alternate_lba` + 1;
   disklabel: `d_secperunit`; MBR bez etykiety: rozmiar z planu
   potwierdzony odczytem ostatniego bajtu i brakiem danych za końcem)
   i porównuje rozmiar sektora oraz liczbę sektorów z planem.
4. Dla `raw` liczy tożsamość z tego deskryptora i porównuje z planem.
   Dla `model` porównuje tożsamość modelu i potwierdza wystąpienie DUID
   lub GUID dysku w surowych sektorach tego samego deskryptora.
5. Ponownie sprawdza mounty, a następnie zapisuje **tym samym**
   deskryptorem.

Dzięki temu podmiana nazwy urządzenia po walidacji nie przekierowuje
zapisu, a podmiana nośnika na inny o podobnym układzie jest wykrywana.

### Ograniczenia K-02

- Dwa bajtowo identyczne nośniki (klony) mają identyczną tożsamość
  surową; warstwa blokowa nie pozwala ich odróżnić bez identyfikatora
  sprzętowego. Nie jest to obejście przez nazwę ani rozmiar, ale granica
  modelu.
- Starszy `pm-priv-helper` nie zwraca tożsamości surowej. GUI używa wtedy
  `model`; nośnik bez DUID/GUID jest odrzucany. Aktualizacja pomocnika
  (źródła w tym repozytorium) usuwa to ograniczenie.
- Backend obrazów zapisuje atomowo do pliku wybranego przez użytkownika;
  weryfikacja tożsamości dotyczy backendu urządzeń (dyski fizyczne, vnd).

## 3. Integralność GPT (S-02)

Dla GPT weryfikowane są:

- sygnatura `EFI PART`, wersja 1.0, rozmiar nagłówka 92..sektor,
- zerowe pole `reserved`,
- CRC nagłówka (z wyzerowanym polem CRC),
- CRC tablicy wpisów,
- `my_lba`, `alternate_lba`, `first/last usable`, `entries_lba`
  w granicach nośnika i bez nakładania na kopię,
- poprawność nagłówka zapasowego, jego `my_lba`/`alternate_lba`,
  zgodność GUID dysku, licznika i rozmiaru wpisów oraz CRC,
- bajtowa równość głównej i zapasowej tablicy wpisów,
- każdy wpis w obszarze użytecznym.

Każda niespójność ustawia `write_allowed=0` i blokuje zapis. Wynik
tekstowego `fdisk` nie jest wystarczający.

## 4. Systemy plików ext (W-03)

`FS_EXT2FS` w disklabel nie mówi, czy to ext2, ext3 czy ext4. Typ jest
ustalany z superbloku (magic `0xEF53`, blok 4096 B) i flag
`compat/incompat/rocompat` przez wspólną funkcję używaną w GUI i w
weryfikacji backendu. Brak potwierdzenia oznacza typ niepotwierdzony
(`ext2/3/4?`), a nie zgadywany `ext2`.

## 5. Walidacja planu (S-01)

- `--check` bez root: `PMCHECK precheck=ok full=no` — sprawdzane są
  składnia planu, istnienie urządzenia i mounty. To nie jest pełna
  walidacja.
- `--check` z root: `PMCHECK full=ok` po odczycie tablicy, sprawdzeniu
  tożsamości, geometrii, mountów i walidacji całego planu.
- `--apply` bez root kończy się kodem 3 przed otwarciem urządzenia.

## 6. Znane ograniczenia poza zakresem

- Brak transakcyjności całego planu: przerwanie po zapisie tablicy może
  pozostawić stan częściowy (`partial=1`).
- Brak bezpiecznego zmniejszania FFS/FAT/NTFS.
- Brak obsługi partycji rozszerzonych MBR.
- Formalny audyt kryptograficzny implementacji SHA-256 nie został
  wykonany; testy obejmują wektory FIPS 180-4.


## Dodatkowe warunki RESIZE (2026-11-18)

Zmniejszanie nie rozstrzyga bezpieczeństwa po samym polu typu ani etykiecie
`unused`/swap. Rzeczywisty FS musi być zgodny z planem; obszar bez FS wymaga
pełnej kontroli zer. ext: tylko zweryfikowane parametry, zaufane narzędzia roota,
kontrola offline bez wymuszania, FS przed granicami przy shrink, wzrost granic
przed wzrostem FS na urządzeniu, niezależny superblok, ponowne mount-check po fsck.
Nowa sekcja pomocnika jest tylko odczytem ograniczonym do zakresów disklabel.
FFS/FAT/NTFS shrink i przenoszenie danych pozostają wyłączone. Pełny opis:
[RESIZE.md](RESIZE.md). Uszkodzenie/awaria po rozpoczęciu zmiany FS jest wynikiem
częściowym, nigdy pozorowanym sukcesem ani obietnicą atomowości urządzenia.
