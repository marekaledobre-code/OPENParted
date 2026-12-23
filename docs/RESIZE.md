# Aktualny stan RESIZE — 2026-11-18

Główne binarki z kanonicznego bin/ są teraz poprawionym kompletem; jedyna wersja
do uruchomienia to bin/openbsd-partition-manager. Pełne make test oraz 24
operacje GUI EXT2/3/4 SHRINK/GROW z fsck i SHA256: PASS. Backend i helper
odpowiadają bajtowo zaliczonemu pełnemu testowi vnd, w tym GROW FFS.

Obsługa urządzeń w zwykłym GUI nadal wymaga wymiany starszego systemowego
helpera bez metadanych EXT. Instalacja jest przygotowana:
./install-resize-helper.sh --install
Obecna sesja nie może jej dokończyć: doas -n zwraca Authentication required.
Nie uznajemy tego za ukończone wdrożenie urządzeń. Skrypt zachowuje doas,
instaluje wyłącznie czytający helper root:operator/2755 i nie dotyka dysków.

Usunięto pomijanie metadanych FS przy bezpośrednio dostępnych tablicach.
GROW domyślnie obejmuje obsługiwany FS, a backend wybierany jest obok GUI.
Zakresy i kolejność FS/tablica pozostają walidowane; minimum EXT nie jest
zgadywane. SHRINK FFS pozostaje niedostępny. Szczegóły i aktualne dowody:
REPAIR-STATUS.md oraz repair-backups/resize-gui-20261118/.

Poniższy opis zawiera również historię wcześniejszego wstrzymania wdrożenia.

---

# RESIZE — zakres, kolejność i weryfikacja (2026-11-18)

## Kontynuacja 18.11: wyniki i blokada wdrożenia

**Nowy RESIZE nie jest wdrożony.** Natywne obrazy i ścieżka GUI przeszły testy;
uprzywilejowany backend `vnd` nie został uruchomiony z powodu
`doas: Authentication required` (kod 1). Stare główne binarki i systemowy helper
pozostają niezmienione. Testów po wdrożeniu nie wykonano.

Potwierdzono wymuszoną pełną kompilację trzech komponentów z tego drzewa (`make -B all`
z nadpisaniem nazw docelowych na istniejące `.resize-candidate`), pełne `make test`
oraz osobne `make resize-test`. Końcowy `make test` uruchomiono z `PM_TEST_APP`,
`PM_DEVICE_BACKEND` i `PM_PRIV_HELPER` wskazującymi ten sam nowy komplet.
`PM_RESIZE_GUI_APP` kierował dodatnie przypadki ext przez dialog, kolejkę i
asynchroniczne APPLY na prywatnym Xvfb; to nie był tylko test startu kandydata.

Dla EXT2/EXT3/EXT4 × czterech układów (GPT, MBR, disklabel/GPT, disklabel/MBR)
wykonano 24 rzeczywiste operacje GUI: 48→16→64 MiB. Po każdej sprawdzono stały
początek i nowe granice, niezależny rozmiar FS z superbloku, `e2fsck -fn` i SHA256
pliku. Shrink wymusza przeniesienie danych zaalokowanych poza przyszłą granicą.
Osobny natywny przebieg bez GUI przeszedł takie same kontrole w 12 kombinacjach.
Odmowy pozostawiają SHA256 całego obrazu bez zmian. Jasny/ciemny dialog oraz
anulowanie bez zmiany obrazu także przeszły.

Regresje CREATE/DELETE/FORMAT/APPLY, DEMO, READONLY, GUI obrazów, Linux/ext4,
X11/TCP i PQI na **pliku obrazu**: PASS. Test obrazu pod ktrace:
`IMAGE_WRITES=6 DEVICE_WRITES=0`. Test aktywnego setgid nowego helpera: **SKIP**,
bo `/home` ma `nosuid`. Nie zastępuje go wynik testów zwykłych obrazów.

GUI/backend zgłaszają 0.4, a oba helpery 0.5, lecz starszy zainstalowany helper
nie ma `@@EXT@@`. Zgodność nowych metadanych potwierdzają test parsera i manifest
SHA256; pełna integracja na urządzeniu oraz setgid nowej instalacji pozostają
niepotwierdzone. Nie należy wnioskować zgodności wdrożenia z samych numerów wersji.

Dodatkowy bezpieczny cel do testu pełnej ścieżki GUI istniejącego kandydata
(nie zależy od `all` i nie podmienia głównych programów):

```
PM_TEST_APP="$PWD/bin/openbsd-partition-manager.resize-candidate" make resize-gui-test
```

Zwykły `make test` zależy od `all`; przed zaliczeniem vnd należy jawnie nadpisać
wszystkie trzy cele na kandydatów, tak jak w `build-final.log` i raporcie naprawy.
Nie wykonywać domyślnego `make all` jako sposobu na częściowe wdrożenie.

Rozszerzono `tests/test_resize_vnd.py`: przygotowuje plik poza przyszłą granicą,
sprawdza SHA256 i przeniesienie bloków po shrink/grow, niezależny superblok i
rozmiar partycji, fsck, odczyt helpera z `@@EXT@@` oraz kontrolę FFS po grow.
Zachowuje wyniki, disklabel i odczyty helpera w prywatnym `/tmp/pm-resize-vnd-*`
także po sukcesie. Te nowe kontrole nie zostały dotąd wykonane z root.

Wymagane wznowienie na OpenBSD:

```
cd /home/jeruba/projects/openbsd-partition-manager-deepcode
make tests/resize_device_plan
doas /usr/local/bin/python3 tests/test_resize_vnd.py
```

Dopiero po PASS: backup/instalacja helpera na non-nosuid, wdrożenie spójnego
kompletu z rollbackiem oraz testy po wdrożeniu. Następnie zatrzymać się przed
fizycznym USB. FFS/FAT/NTFS SHRINK i MOVE nadal są wyłączone; wzrost FS FFS
wymaga potwierdzenia testem vnd, FAT/NTFS mają tylko wzrost granic.

Dowody: `repair-backups/resize-continuation-20261118/`, w tym `verification.json`,
`component-manifest.json`, oba pełne logi make, `resize-test-final-native.log`,
24 logi `gui-resize/`, zrzuty obu motywów i `vnd-authorization.log`.
Szczegółowy bieżący raport: początek `REPAIR-STATUS.md`; starsze wpisy są historią.


Kanoniczne źródła: `/home/jeruba/projects/openbsd-partition-manager-deepcode` na OpenBSD 8.0. Nie utworzono nowego projektu ani gałęzi. Artefakty `.resize-candidate` w `bin/` służą weryfikacji bez nadpisywania działającego programu. Stan wdrożenia i logi: `REPAIR-STATUS.md`.

## Macierz możliwości

| Cel | Zmniejszenie | Powiększenie granic | Powiększenie FS |
| --- | --- | --- | --- |
| Główna partycja GPT / podstawowa MBR bez FS | Tak, dopiero po pełnym odczycie i stwierdzeniu samych zer | Tak, do kolejnego sąsiada / końca użytecznej przestrzeni | Nie dotyczy |
| Wewnętrzna partycja disklabel bez FS | Tak, te same kontrole; wewnątrz kontenera | Tak, do sąsiada / końca kontenera | Nie dotyczy |
| ext2/ext3/ext4, zweryfikowany blok 4096 B | FS najpierw, granice potem; osobny APPLY | Tak | Tak, jawny wybór w GUI |
| ext z innym blokiem, external journal, needs_recovery, meta_bg, encryption, bigalloc | Niedostępne w tej implementacji | Tak, same granice | Niedostępne |
| FFS | Niedostępne | Tak | `growfs`, tylko niezamontowana partycja disklabel na urządzeniu |
| FAT / NTFS / pozostałe FS | Niedostępne | Tak, same granice | Niedostępne |
| Swap | Obraz: wyłącznie rzeczywiście pusty obszar; urządzenie: odmowa do czasu osobnej kontroli swapctl | Same granice | Nie dotyczy |
| Kontener OpenBSD | Niedostępne; nie ucinać disklabel ani dzieci | Zachowano istniejące powiększanie backendu, ograniczone geometrią; GUI kieruje do dziecka | Nie dotyczy |
| Extended MBR / EBR i obce zagnieżdżone etykiety | Brak implementacji zmiany ich struktury | Bez deklaracji obsługi ich wewnętrznego układu | Niedostępne |
| Zmiana początku / przesuwanie | **Wyłączone** | **Wyłączone** | Dane nie są przenoszone przez sam zapis tablicy |

Wiersz ext oznacza zaimplementowaną ścieżkę, nie potwierdzony test urządzenia. Testy zwykłych obrazów są wykonane. Test `vnd` backendu uprzywilejowanego wymaga uwierzytelnienia doas i jest osobnym warunkiem wdrożenia na urządzenia. Nie wykonywano zapisów na USB ani dysku systemowym.

## Co wykazał audyt

- `src/gui_app.c`: stary dialog znał tylko rozmiar MiB i opcję FFS; nie pokazywał przestrzeni przed/za partycją. Obecnie zachowuje dokładną geometrię sektorową, pokazuje aktualny rozmiar, minimum (lub jego brak), maksimum, nowy rozmiar, przestrzeń przed/za oraz stały początek. Oba motywy używają istniejącego systemu stylów.
- `src/ops.c`: zmniejszanie już istniało dla `unused`/`none`/swap. Puste pole FS było celowo odrzucane. Wpis disklabel dla pustego obszaru może mieć również znacznik `—` albo niepotwierdzony, wywnioskowany z typu partycji znacznik rodziny ext. Żaden z tych napisów nie jest dowodem braku danych. Teraz dopuszczenie geometryczne zawsze wymaga kontroli rzeczywistej zawartości przed zmniejszeniem. Naprawiono wyliczanie maksimum dla początku niebędącego wielokrotnością MiB, przepełnienie bajtów i żądania zmiany początku.
- `include/pm_model.h`: typ FS i `ext_resize_ready` są odrębne. Samo rozpoznanie rodziny ext nie oznacza obsługi jej parametrów przez tę implementację. Metadane pomocnicze nie zastępują ponownego odczytu backendu.
- Kolejka / serializacja: zachowano format planu i istniejące operacje. `grow_fs` wybiera wzrost FFS/ext; shrink ext zawsze obejmuje FS. Dla shrink wymagany jest istniejący cel, a zmiana FS przez wcześniejszy FORMAT nie może służyć ominięciu ograniczeń. RESIZE ext z operacją FS wymaga osobnego APPLY. Nie udostępniono SHRINK FFS ani MOVE.
- `src/image.c`: RESIZE ext pracuje na prywatnej kopii FS i roboczej kopii całego obrazu. Oryginalny plik podmieniany jest dopiero po kontroli. Uszkodzony FS, zbyt mały cel lub nieznane dane powodują odmowę. Zmieniono odczyt wyjścia narzędzi tak, aby dłuższy komunikat fsck nie zamykał potoku przed końcem procesu. Narzędzia mają ustalone środowisko.
- `src/device.c`: shrink ext odbywa się przed zapisem tablicy; wzrost FS po zapisie i sprawdzeniu geometrii jądra. Tożsamość nośnika i dotychczasowe zabezpieczenia doas pozostają obowiązkowe. Dodano ponowne sprawdzanie mountów także po długim fsck, niezależny superblok ext i kontrolę FFS przed/po growfs. Każda awaria po rozpoczęciu modyfikacji FS daje wynik częściowy, nawet jeśli tablica jeszcze się nie zmieniła.
- `src/priv_helper.c`: pomocnik pozostaje wyłącznie czytający. W istniejącym `--read` dodano sekcję `@@EXT@@`: ograniczony odczyt superbloku wewnątrz zakresów pochodzących z disklabel. Nie przyjmuje dowolnej ścieżki, offsetu ani komendy. Klient dopasowuje wyniki po dokładnym początku i rozmiarze. Starszy zainstalowany pomocnik działa nadal, lecz nie potwierdza gotowości ext do shrink; GUI nie udaje wtedy wsparcia.

## Polecenia i kolejność

Przed potwierdzeniem APPLY GUI wyświetla Dry Run z celem, stałym początkiem, starym/nowym rozmiarem, narzędziami i kolejnością. Zapis tablicy wykonuje istniejący backend bez powłoki, przez deskryptor, a nie fikcyjne polecenie fdisk.

Zmniejszenie ext (4 KiB):

1. Ponowny odczyt tablic, tożsamości, sygnatury i mountów; zgodność FS z planem.
2. `/usr/local/sbin/e2fsck -fn <partycja lub prywatna kopia FS>` — wymagany dokładnie kod 0; bez automatycznej naprawy.
3. Ponowna kontrola mountów na urządzeniu.
4. `/usr/local/sbin/resize2fs <cel FS> <nowy_rozmiar_bajtów / 4096>` — bez `-f`.
5. Ponowny `/usr/local/sbin/e2fsck -fn <cel FS>` i niezależny odczyt liczby bloków / rozmiaru bloku.
6. Dopiero potem mniejsze granice GPT/MBR/disklabel i ponowny odczyt. FS nigdy nie może wykraczać poza nowy zakres.

Powiększenie urządzenia: najpierw większe granice i zgodna geometria jądra, potem sekwencja FS. Obraz przygotowuje wszystkie zmiany w kopiach; publicznie widoczny wynik powstaje atomowo po weryfikacji. Dla FFS: `/sbin/fsck_ffs -fn <partycja>`, `/sbin/growfs -y <partycja>`, niezależny odczyt faktycznego wzrostu i `/sbin/fsck_ffs -fn <partycja>`.

Bez FS: pełny odczyt **całej partycji**, nie tylko kilku sygnatur ani odcinanego ogona. Każdy niezerowy bajt lub błąd odczytu blokuje shrink. Nie da się bezpiecznie utożsamić nieznanego FS z pustą partycją.

## Minimalny rozmiar

Dla ext nie podajemy zgadywanego minimum. `resize2fs -P` jest oszacowaniem, nie gwarancją (upstream opisuje ograniczenia tej kalkulacji). 1 MiB w modelu jest minimum geometrii, nie minimalnym rozmiarem zawierającym pliki. Faktycznie wybrany cel musi przejść resize i fsck; obrazy robią to na kopii. Dla pustej partycji minimum geometrii jest bezpieczne dopiero po pełnym potwierdzeniu zer. FFS/FAT/NTFS nie mają w OPENParted operacji shrink.

## Propozycja dla obecnie nieobsługiwanych FS

FFS: `growfs(8)` nie ma trybu zmniejszania. Bezpieczny pierwszy etap przyszłej
implementacji to przebudowa **wyłącznie obrazu** w osobnym pliku: eksport pełnej
zawartości i metadanych FFS, utworzenie mniejszego nowego FFS, odtworzenie danych,
porównanie całego drzewa (SHA256 plików, właściciele, tryby, flagi BSD, powiązania
twarde i symboliczne), fsck, a dopiero na końcu atomowa podmiana obrazu. Wymaga to
osobnych testów metadanych i uprawnień oraz miejsca na pełną kopię. Nie jest to
zaimplementowany shrink istniejącego FFS i nie zostaje udostępnione jako RESIZE.

FAT/NTFS: brak przetestowanego adaptera w OPENParted; samo istnienie programu
`ntfsresize` nie stanowi implementacji całej operacji. Następny adapter powinien
najpierw działać na prywatnej kopii obrazu, sprawdzać stan woluminu, własne minimum,
rozmiar sektorów, główny i zapasowy boot record oraz dane po shrink/grow. Dopiero
zweryfikowany FS może wyznaczać nową granicę partycji. Nie wolno zastępować tego
samą zmianą tablicy ani formatowaniem istniejącego woluminu.

## Przenoszenie — projekt osobnego mechanizmu, nadal wyłączony

Pierwsza implementacja powinna działać wyłącznie na obrazach: niezmienny snapshot źródłowy, pełna kopia docelowego zakresu w osobnym pliku, trwały dziennik etapów i SHA256 bloków, weryfikacja wszystkich danych przed zmianą tablicy, atomowa podmiana obrazu. Położenia GPT/disklabel, ich kopie i CRC, identyfikatory, sektory startowe i zależne od położenia pola FS/bootloaderów wymagają osobnej walidacji. Prosta zmiana LBA początku jest zabroniona. Dla urządzeń potrzebny jest dodatkowo zweryfikowany mechanizm odzyskiwania po utracie zasilania; kopiowanie nakładających się zakresów w miejscu nie zostaje włączone na podstawie samego poprawnego przypadku.

## Uruchamianie testów

```
make resize-test
```

Wyłącznie pliki obrazów w prywatnym katalogu `/tmp`: GPT, MBR, oba zagnieżdżone disklabel, empty shrink/grow, brak miejsca przed sąsiadem, nieobsługiwany FS, mount w modelu, zmiana początku, przekroczenie granic i przepełnienie, nieznane niezerowe dane, zbyt mały ext, sfałszowane `swap`, FFS shrink jako odmowa. Dla każdego ext2/ext3/ext4: plik zaalokowany poza przyszłą granicą, usunięcie poprzedzającego pliku, realne przeniesienie bloków podczas shrink, SHA256 odzyskanej zawartości po shrink i grow oraz niezależne e2fsck.

Test uprzywilejowanego backendu, nadal wyłącznie własne obrazy na wolnym vnd:

```
make tests/resize_device_plan
# Kandydaci muszą być uprzednio zbudowani; nigdy nie wybieramy fizycznego dysku:
doas /usr/local/bin/python3 tests/test_resize_vnd.py
```

Skrypt nie przyjmuje nazwy dysku. Szuka wolnego vnd, weryfikuje własny obraz przed APPLY i przed odłączeniem; przy błędzie zachowuje materiały. Obejmuje także rzeczywisty wzrost FFS na zagnieżdżonym disklabel. Samo przejście testów plikowych nie oznacza przejścia tej ścieżki jądra, unveil i autoryzacji. Instalacja nowego setgid pomocnika jest oddzielnym działaniem administratora; w tej sesji nie zmieniano `/usr/local/libexec` ani uprawnień.

## Źródła ograniczeń narzędzi

- [OpenBSD growfs(8)](https://man.openbsd.org/growfs.8): tylko wzrost, niezamontowany FS, po operacji fsck.
- [Upstream resize2fs(8)](https://github.com/tytso/e2fsprogs/blob/master/resize/resize2fs.8.in): shrink FS przed granicami, wzrost po zwiększeniu urządzenia; minimum `-P` jest oszacowaniem.
- [Upstream e2fsck(8)](https://github.com/tytso/e2fsprogs/blob/master/e2fsck/e2fsck.8.in): kontrola offline i znaczenie `-n` / kodów wyjścia.

Odmowa jest konserwatywna: jeśli etykieta nadal deklaruje FFS/FAT/NTFS,
nie odblokowujemy shrink na podstawie domniemania, że wolumin jest pusty.
Niepotwierdzony znacznik rodziny ext z samego typu partycji jest traktowany
jako nieznana zawartość i wymaga pełnej kontroli zer. Rzeczywisty ext może być
zmniejszony wyłącznie ścieżką FS, nigdy tą kontrolą zastępczą.
