#!/bin/sh
# usb_pqi_snapshot.sh - wyłącznie ODCZYT stanu pendrive'a PQI (sd1).
#
# Uruchomienie (wymaga root tylko do odczytu /dev/rsd1c):
#     doas sh tests/usb_pqi_snapshot.sh
#
# Skrypt NIE zapisuje niczego na urządzeniu:
#   - czyta metadane (dmesg, fdisk, disklabel -n, mount),
#   - kopiuje pierwsze 4 MiB i ostatni 1 MiB przez dd if=/dev/rsd1c,
#   - zapisuje wyłącznie nowe pliki w usb-backup/ (nie nadpisuje istniejących).
#
# Każde wywołanie dd ma if=<urządzenie> i of=<plik>. Nie ma tu żadnego
# of=/dev/... ani polecenia zmieniającego tablicę partycji.
set -u

DEV=sd1
RAW=/dev/r${DEV}c
ROOT=$(cd "$(dirname "$0")/.." && pwd) || exit 1
BACKUP="$ROOT/usb-backup"
STAMP=20261115
HEAD="$BACKUP/pqi-start-$STAMP.img"
TAIL="$BACKUP/pqi-end-$STAMP.img"
LOG="$BACKUP/pqi-snapshot-$STAMP.txt"
HEAD_BYTES=4194304      # 4 MiB = 8192 sektory 512 B
TAIL_BYTES=1048576      # 1 MiB

say() { printf '%s\n' "$*"; }
die() { printf 'BŁĄD: %s\n' "$*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || die "uruchom przez doas (root), np. doas sh $0"
[ -c "$RAW" ] || die "brak $RAW (pendrive odłączony?)"
[ -d "$BACKUP" ] || die "brak katalogu $BACKUP"

# Nie nadpisujemy istniejących kopii.
[ -e "$HEAD" ] && die "$HEAD już istnieje — nie nadpisuję"
[ -e "$TAIL" ] && die "$TAIL już istnieje — nie nadpisuję"

# Urządzenie musi być niezamontowane.
if mount | awk -v d="$DEV" '$1 ~ ("^/dev/" d "[a-p]$") {print; f=1} END{exit !f}'; then
	die "$DEV ma zamontowaną partycję — odmontuj przed kopią"
fi

say "== Pendrive PQI: $DEV =="
dmesg | awk -v d="$DEV" '
	$1 == d && $2 == "at" {print "dmesg: " $0}
	$1 == d ":" {print "dmesg: " $0}'

# Rozmiar z disklabel (total sectors) albo z fdisk.
TOTAL=$(disklabel -n "$DEV" 2>/dev/null | awk '/^total sectors:/{print $3}')
[ -n "${TOTAL:-}" ] || TOTAL=$(fdisk "$DEV" 2>/dev/null | awk '/^Disk:.*sectors/{print $NF}')
[ -n "${TOTAL:-}" ] || die "nie udało się ustalić liczby sektorów $DEV"
TOTAL_BYTES=$((TOTAL * 512))
say "total_sectors=$TOTAL total_bytes=$TOTAL_BYTES"
[ "$TOTAL_BYTES" -gt $((HEAD_BYTES + TAIL_BYTES)) ] || die "dysk za mały na kopię"

{
	say "device=$DEV"
	say "timestamp=$STAMP"
	say "total_sectors=$TOTAL"
	say "total_bytes=$TOTAL_BYTES"
	say "logical_sector_bytes=512"
	say ""
	say "== dmesg =="
	dmesg | awk -v d="$DEV" '$1 == d || $1 == d ":" || $2 == "at"'
	say ""
	say "== fdisk -v $DEV =="
	fdisk -v "$DEV" 2>&1
	say ""
	say "== disklabel -n $DEV =="
	disklabel -n "$DEV" 2>&1
	say ""
	say "== mount (partycje $DEV) =="
	mount | awk -v d="$DEV" '$1 ~ ("^/dev/" d "[a-p]$")'
	say "(puste = brak zamontowanych partycji)"
} > "$LOG" 2>&1
say "zapisano log: $LOG"

# Kopia początku (tylko odczyt urządzenia).
dd if="$RAW" of="$HEAD" bs=512 count=$((HEAD_BYTES / 512)) 2>/dev/null \
	|| die "odczyt początku nie powiódł się"
# Kopia końca (tylko odczyt urządzenia).
dd if="$RAW" of="$TAIL" bs=512 skip=$((TOTAL - TAIL_BYTES / 512)) \
	count=$((TAIL_BYTES / 512)) 2>/dev/null \
	|| die "odczyt końca nie powiódł się"

chown jeruba:jeruba "$HEAD" "$TAIL" "$LOG" 2>/dev/null || true
chmod 0644 "$HEAD" "$TAIL" "$LOG"

say ""
say "== SHA256 =="
sha256 -q "$HEAD" | awk -v f="$HEAD" '{print f": "$1}'
sha256 -q "$TAIL" | awk -v f="$TAIL" '{print f": "$1}'

say ""
say "== MBR (sektor 0) =="
fdisk "$DEV" 2>&1
say ""
say "== disklabel =="
disklabel -n "$DEV" 2>&1
say ""
say "GOTOWE: nic nie zapisano na $DEV."
