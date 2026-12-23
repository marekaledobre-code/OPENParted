# Eksperymentalny port `mkfs.btrfs` na OpenBSD 8.0

OPENParted wywołuje port jako osobny program przy formatowaniu obrazów.
Tworzy wyłącznie nowy, zwykły, wyzerowany plik obrazu. Odrzuca urządzenia
blokowe, linki symboliczne, `-f`, import `--rootdir` i urządzenia strefowe.
Nie używa `doas`, `vnd` ani fizycznego nośnika.

## Źródła i licencje

- Oficjalne `btrfs-progs` v7.1: `upstream-btrfs-progs-v7.1.tar.xz`.
- SHA256 archiwum: `d1f55cc2971398c9142eaa79d203e63d586a3b4b867f956664a1d68322cd4e34`.
- Kod formatera i zmiany portu: GPLv2. `libbtrfsutil` zachowuje LGPL-2.1-or-later.
- OPENParted pozostaje osobnym projektem ISC; nie łączy tego kodu z aplikacją.
- Zmiany są w `openbsd-image-only.patch`; opis techniczny po zastosowaniu patcha
  znajduje się w `compat/openbsd/PORT_OPENBSD.md`.

## Budowanie na NUC

Wymagane są istniejące narzędzia: `cc`, `gmake`, `patch`, `xz`, Python 3 oraz
biblioteki i nagłówki `uuid`, `blkid`, `zlib`, `lzo2`, `zstd`. Skrypt niczego nie
instaluje. Jako argument przyjmuje nieistniejący jeszcze katalog roboczy:

```sh
./build.sh /tmp/moj-btrfs-build
```

Skrypt sprawdza adapter montowań na prawdziwej liście jądra, przy błędzie
odczytu i przy zamontowanym `vnd`, a następnie buduje `mkfs.btrfs`.

## Przykład na zwykłym obrazie

```sh
python3 -c 'import os; p="/tmp/moj-btrfs.img"; f=os.open(p, os.O_CREAT|os.O_EXCL|os.O_WRONLY|os.O_NOFOLLOW, 0o600); os.ftruncate(f, 256*1024*1024); os.close(f)'
/tmp/moj-btrfs-build/btrfs-progs-v7.1/mkfs.btrfs -K /tmp/moj-btrfs.img
./verify_image.py /tmp/moj-btrfs.img
```

`verify_image.py` czyta obraz bez zapisu. Sprawdza sygnaturę, UUID, rozmiar,
geometrię, CRC32C superbloku, mapowanie chunków oraz CRC32C dwóch kopii
korzenia chunków i dwóch kopii głównego drzewa.

## Wyniki i ograniczenia

- Odtwarzalna kompilacja: PASS (`build-repro.log`).
- `mkfs.btrfs` na nowym obrazie 256 MiB: PASS (`mkfs-repro.log`).
- Niezależna kontrola struktur i CRC32C: PASS.
- `ktrace` dla formatowania obrazu: 101 wywołań `pwrite`; największy koniec
  zapisu to dokładnie 268435456 bajtów, równy rozmiarowi obrazu. Brak `writev`,
  `pwritev`, `ftruncate` i `truncate` w procesie formatera.
- Niezerowy obraz, link symboliczny, `-f`, rozmiar większy niż plik: odmowa
  bez zmiany danych.
- Kontrola montowań korzysta z `getmntinfo(3)`. Błąd odczytu i zamontowany
  `vnd` blokują działanie. Powiązanie pliku obrazu z aktywnym, ale
  niezamontowanym `vnd` nie jest dostępne bez dodatkowej autoryzacji; dlatego
  prototyp nie jest jeszcze odpowiedni do produkcyjnego formatowania.
- Brak niezależnego uruchomienia `btrfs check` na Linuksie; narzędzie nie jest
  dostępne w obecnym środowisku. Sam parser nie zastępuje pełnej kontroli FS.
- Nie przetestowano odzyskiwania po częściowym zapisie, obrazu z błędami I/O,
  wielu urządzeń, większych pojemności ani wszystkich opcji formatera.

W kolejce FORMAT program dostaje wyłącznie nowy plik w prywatnym katalogunmkdtemp(3). OPENParted kopiuje wynik do roboczego obrazu po pomyślnymnzakończeniu programu. Nie przekazuje mu obrazu użytkownika ani urządzenia.
