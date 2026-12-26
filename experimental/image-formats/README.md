# FORMAT na OpenBSD 8.0 amd64

Z katalogu projektu, jako zwykły użytkownik:

    sh experimental/image-formats/build.sh
    sh experimental/image-formats/build-ports.sh
    sh experimental/image-formats/build-bsd-tools.sh
    make all tests/test_image tests/test_bsd_shrink

Skrypt wykorzystuje archiwa z build/formats lub pobiera je z adresów w
sources. Przed rozpakowaniem sprawdza SHA-256. Wymaga cc, curl, gmake, xz,
patch, libuuid i libcrypto. Btrfs korzysta z osobnego portu w sąsiednim
katalogu i jego zależności. Nic nie jest instalowane w systemie.

Programy są osobnymi procesami. Obowiązują licencje dystrybucji źródłowych
i ich pliki COPYING. Zmiany z 2026-12-12 w openbsd.patch pozostają na
licencjach odpowiednich plików. Przy redystrybucji binariów GPL trzeba
zapewnić odpowiadające im źródła, poprawki i instrukcje kompilacji.

- exfat-fuse 1.4.0 dostarcza mkexfatfs z pakietu OpenBSD.
- hfsutils 3.2.6 działa bez historii katalogów HFS.
- hfsprogs 540.1.linux3 (APSL 2.0) korzysta z dodatkowego nagłówka
  byteswap.h. Pliki źródłowe Apple pozostają bez zmian.
- f2fs-tools 1.16.0, nilfs-utils 2.2.11 i udftools 2.3 korzystają
  ze zwykłych plików. Port pomija linuksowe ioctl urządzeń.
- Linux swap v1 ma stronę 4096 B i własny UUID.

## Porty BSD i XFS

Drugi skrypt korzysta z bzip2, xz, curl, gmake, cc, libuuid i plików
w port-sources. Buduje inih r59 i userspace-rcu 0.15.2 do prywatnego
katalogu. Nie wymaga instalacji tych bibliotek w systemie.

Archiwa zawierają źródła z licencjami autorów oraz lokalne adaptacje z
12 grudnia 2026. FreeBSD.tar.gz pochodzi z freebsd/freebsd-src releng/14.3
(sbin/newfs, lib/libufs, sys/ufs), NetBSD.tar.gz z NetBSD/src netbsd-10
(sbin/newfs, sbin/fsck_ffs, sys/ufs). Pliki image.c zastępują interfejs
urządzenia wejściem plikowym. Program FreeBSD wywołuje sbread, cgread1 i
getinode z libufs. Do obliczania CRC32C używa także obiektu libfrog/crc32.o
z xfsprogs. Narzędzie NetBSD używa detect_byteorder i cmpsblks z setup.c
fsck_ffs. Sprawdza główny i ostatni zapasowy superblok. Nie jest to pełny
fsck uruchomiony na NetBSD. Testy były wykonywane na OpenBSD amd64.

xfs.patch dostosowuje xfsprogs 6.13.0 do zwykłych plików. Prywatne pliki
tymczasowe zastępują memfd. Program nie importuje plików ani atrybutów.
openbsd.h wykorzystuje definicje include/linux.h na LGPL-2.1.
Zmiany w źródłach upstream pozostają na licencjach oryginałów. Przy
dystrybucji kompilacji zawierających kod GPL zachowaj odpowiadające źródła
z port-sources, poprawki, archiwa BSD i skrypty kompilacji.

## Zakres działania

Nowe formaty korzystają z pliku w prywatnym katalogu /tmp. Program formatujący
nie dostaje ścieżki urządzenia. Po kontroli metadanych backend odświeża
geometrię, literę i stan montowania, kopiuje dokładnie rozmiar partycji,
wykonuje fsync i sprawdza typ po ponownym odczycie. Zapis na urządzenie
nie jest atomowy. Potrzebne jest miejsce na dane tymczasowe. Kopiowanie
obejmuje również zera i na dużych nośnikach może długo trwać.

- GPT jest wymagane dla FreeBSD UFS1/UFS2 i NetBSD FFSv1/FFSv2. MBR A5/A9
  oznaczają kontenery BSD. OPENParted nie tworzy wewnętrznych etykiet tych BSD.
- Testy obejmują sektory 512 i 4096 B. mkexfatfs oraz klasyczny hformat
  w tej wersji pracują z 512 B. UDF używa bloku wielkości sektora.
- Nie obowiązuje limit 1 GiB. Pozostają wymagania formatterów, wyrównanie,
  32-bitowa numeracja bloków UDF i stron swap oraz minimum 300 MiB XFS.
  Porty BSD wymagają co najmniej 8 MiB i wielokrotności 4096 B.
- Weryfikacja wersji BSD łączy geometrię i sygnaturę UFS z typem GPT.
  Nie pozwala ustalić pochodzenia dowolnego systemu o takim samym układzie.

## Instalacja na NUC

Po zbudowaniu jako jeruba wykonaj poniższe polecenia w terminalu NUC.
W katalogu bin pozostaje backend zapisu uruchamiany przez GUI przez doas.
Helper odczytu ma osobny instalator z przypiętą sumą SHA-256.

```sh
cd /home/jeruba/projects/openbsd-partition-manager-deepcode &&
(
set -e
d=/usr/local/sbin/openparted
doas install -d -o root -g wheel -m 755 "$d"
doas install -o root -g wheel -m 755 bin/mkexfatfs bin/mkudffs bin/mkfs.btrfs bin/mkfs.f2fs bin/mkfs.nilfs2 bin/hformat bin/newfs_hfs bin/newfs_freebsd bin/newfs_netbsd bin/mkfs.xfs bin/resize_netbsd bin/growfs_freebsd bin/fsck_netbsd bin/fsck_freebsd bin/migrate_bsd_ufs "$d/"
./install-resize-helper.sh --install
./install-resize-helper.sh --check
)
```
