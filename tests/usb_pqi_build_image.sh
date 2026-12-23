#!/bin/sh
# usb_pqi_build_image.sh - odtworzenie AKTUALNEGO stanu pendrive'a PQI.
#
# Stan odczytany 2026-11-15 przez pm-priv-helper (tylko odczyt):
#   MBR 0: A6 OpenBSD, LBA 2048, 524288 sektorów (256 MiB)
#   disklabel: boundstart 2048, boundend 526336, tylko partycja c
#   reszta nośnika nieprzydzielona
#
# Obraz ma dokładnie tyle sektorów 512 B, ile realny nośnik (3948544).
# Jeśli istnieje świeża kopia surowa (usb-backup/pqi-start-20261115.img),
# używamy jej wprost. W przeciwnym razie tworzymy obraz przez
# tests/usb_pqi_seed - ten sam pm_image_write(), którego używa backend,
# więc MBR i etykieta mają identyczny układ binarny. Boot code (0..445)
# pochodzi z ostatniej dostępnej kopii i jest zachowywany przez zapis.
#
# Użycie:
#   sh tests/usb_pqi_build_image.sh [plik-kopii-początku]
set -u
cd "$(dirname "$0")/.." || exit 1

TOTAL_SECTORS=${TOTAL_SECTORS:-3948544}
TOTAL_BYTES=$((TOTAL_SECTORS * 512))
IMG=${IMG:-tests/out/usb-pqi.img}
SRC=${1:-}
SEED=tests/usb_pqi_seed

if [ -z "$SRC" ] && [ -f usb-backup/pqi-start-20261115.img ]; then
	SRC=usb-backup/pqi-start-20261115.img
fi

mkdir -p tests/out
rm -f "$IMG"

# Plik rzadki o dokładnym rozmiarze nośnika.
dd if=/dev/zero of="$IMG" bs=512 count=0 seek="$TOTAL_SECTORS" 2>/dev/null \
	|| { echo "nie można utworzyć $IMG" >&2; exit 1; }

if [ -n "$SRC" ]; then
	# Świeża kopia surowa zawiera już aktualny stan.
	[ -f "$SRC" ] || { echo "brak kopii: $SRC" >&2; exit 1; }
	dd if="$SRC" of="$IMG" bs=512 conv=notrunc 2>/dev/null \
		|| { echo "nie można skopiować $SRC" >&2; exit 1; }
	echo "source=$SRC (kopia surowa)"
else
	# Odtworzenie z odczytu tekstowego; boot code z kopii z 14.11.
	[ -x "$SEED" ] || { echo "brak $SEED (uruchom make usb-test)" >&2; exit 1; }
	if [ -f usb-backup/pqi-start.img ]; then
		dd if=usb-backup/pqi-start.img of="$IMG" bs=512 conv=notrunc \
		    2>/dev/null || { echo "nie można skopiować boot code" >&2; exit 1; }
	fi
	"$SEED" "$IMG" || { echo "seed nie powiódł się" >&2; exit 1; }
	echo "source=seed (stan z pm-priv-helper) + boot code z usb-backup/pqi-start.img"
fi

SIZE=$(stat -f %z "$IMG")
echo "image=$IMG"
echo "total_sectors=$TOTAL_SECTORS total_bytes=$TOTAL_BYTES size=$SIZE"
[ "$SIZE" -eq "$TOTAL_BYTES" ] || { echo "zły rozmiar obrazu" >&2; exit 1; }
