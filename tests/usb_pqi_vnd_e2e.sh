#!/bin/sh
# usb_pqi_vnd_e2e.sh - pełny test backendu urządzeń na dysku wirtualnym vnd.
#
# Uruchomienie:
#     doas sh tests/usb_pqi_vnd_e2e.sh
#
# Test NIE dotyka żadnego fizycznego dysku. Tworzy obraz w /tmp, wybiera
# PIERWSZE RZECZYWIŚCIE WOLNE urządzenie vnd (bez zaszytej nazwy), podłącza
# go i wykonuje prawdziwą ścieżkę urządzenia:
#   pm-device-backend --apply  (zapis MBR + disklabel, disklabel -c,
#   newfs /dev/r<vnd>a, newfs_msdos /dev/r<vnd>i, ponowny odczyt).
#
# Istniejące urządzenia vnd (np. zamontowany ISO) są tylko odczytywane
# przez vnconfig -l i NIGDY nie są odłączane ani nadpisywane. Skrypt
# odłącza wyłącznie to urządzenie, które sam poprawnie podłączył i którego
# stan po podłączeniu wskazuje na jego własny obraz.
#
# Wymaga root, bo vnconfig i odczyt surowych urządzeń wymagają uprawnień.
set -u

ROOT=$(cd "$(dirname "$0")/.." || exit 1; pwd)
OUT="$ROOT/tests/out"
TOTAL_SECTORS=3948544
TOTAL_BYTES=$((TOTAL_SECTORS * 512))
OWNER=${DOAS_USER:-jeruba}
BIN="$ROOT/bin/pm-device-backend"
PLANTOOL="$ROOT/tests/usb_pqi_plan"
LOG="$OUT/vnd_e2e.log"

VND=""
VND_ATTACHED=0
TMP_KEEP=0
TMP=""
IMG=""

say() { printf '%s\n' "$*"; }
die() { printf 'BŁĄD: %s\n' "$*" >&2; exit 1; }

detach_ours()
{
	[ "${VND_ATTACHED:-0}" -eq 1 ] || return 0
	[ -n "${VND:-}" ] && [ -n "${IMG:-}" ] || return 1
	STATE=$(vnconfig -l "$VND" 2>&1) || {
		say "vnd: NIE odłączam $VND — nie można potwierdzić stanu"
		return 1
	}
	case "$STATE" in
	*"$IMG"*)
		if vnconfig -u "$VND" >/dev/null 2>&1; then
			say "vnd: odłączono $VND (tylko własny obraz)"
			VND_ATTACHED=0
			return 0
		fi
		say "vnd: nie udało się odłączyć $VND"
		return 1
		;;
	*)
		say "vnd: NIE odłączam $VND — stan nie wskazuje na nasz obraz"
		return 1
		;;
	esac
}

cleanup()
{
	if [ "${VND_ATTACHED:-0}" -eq 1 ]; then
		if ! detach_ours; then
			# Nie usuwaj obrazu, dopóki nie ma pewności, że vnd
			# nie wskazuje już na ten plik.
			TMP_KEEP=1
		fi
	fi
	if [ "${TMP_KEEP:-0}" -eq 0 ] && [ -n "${TMP:-}" ]; then
		rm -rf "$TMP"
	fi
}

[ "$(id -u)" -eq 0 ] || die "uruchom przez doas: doas sh $0"
[ -x "$BIN" ] || die "brak $BIN (uruchom make)"
[ -x "$PLANTOOL" ] || die "brak $PLANTOOL (uruchom make usb-test)"

mkdir -p "$OUT"
TMP=$(mktemp -d /tmp/pm-vnd.XXXXXX) || die "mktemp"
IMG="$TMP/usb-pqi-vnd.img"
trap cleanup EXIT INT TERM

# Odwzorowanie AKTUALNEGO stanu (2026-11-15): świeża kopia surowa,
# a jeśli jej nie ma - seed z odczytu pm-priv-helper + boot code z 14.11.
SRC=
if [ -f "$ROOT/usb-backup/pqi-start-20261115.img" ]; then
	SRC="$ROOT/usb-backup/pqi-start-20261115.img"
fi

dd if=/dev/zero of="$IMG" bs=512 count=0 seek="$TOTAL_SECTORS" 2>/dev/null \
	|| die "nie można utworzyć obrazu"
if [ -n "$SRC" ]; then
	dd if="$SRC" of="$IMG" bs=512 conv=notrunc 2>/dev/null \
		|| die "nie można skopiować początku nośnika"
else
	dd if="$ROOT/usb-backup/pqi-start.img" of="$IMG" bs=512 \
	    conv=notrunc 2>/dev/null || die "kopiowanie boot code"
	"$ROOT/tests/usb_pqi_seed" "$IMG" || die "seed obrazu"
fi
[ "$(stat -f %z "$IMG")" -eq "$TOTAL_BYTES" ] || die "zły rozmiar obrazu"

say "== vnd: szukanie wolnego urządzenia (bez zaszytej nazwy) =="
FOUND=0
FREE_SEEN=0
LAST_ATTACH_ERR=""
for DEVPATH in /dev/rvnd*c; do
	[ -e "$DEVPATH" ] || continue
	BASE=${DEVPATH##*/}
	NAME=${BASE#r}
	NAME=${NAME%c}
	case "$NAME" in
	vnd[0-9]*) : ;;
	*) continue ;;
	esac
	FOUND=$((FOUND + 1))

	STATE=$(vnconfig -l "$NAME" 2>&1)
	if [ $? -ne 0 ]; then
		say "vnd: pomijam $NAME — nie można sprawdzić stanu: $STATE"
		continue
	fi
	if printf '%s\n' "$STATE" | grep -Fq -- "$NAME: not in use"; then
		FREE_SEEN=$((FREE_SEEN + 1))
		say "vnd: $NAME jest wolne — próbuję podłączyć obraz"
		if ! ATTACH_OUT=$(vnconfig "$NAME" "$IMG" 2>&1); then
			LAST_ATTACH_ERR=$ATTACH_OUT
			say "vnd: nie udało się podłączyć $NAME: $ATTACH_OUT"
			continue
		fi
		STATE=$(vnconfig -l "$NAME" 2>&1) || {
			TMP_KEEP=1
			die "vnconfig podał sukces dla $NAME, ale nie można potwierdzić stanu; nie odłączam i nie usuwam obrazu"
		}
		case "$STATE" in
		*"$IMG"*)
			VND=$NAME
			VND_ATTACHED=1
			say "vnd: podłączono $IMG jako $VND"
			break
			;;
		*)
			TMP_KEEP=1
			die "vnconfig podał sukces dla $NAME, ale stan nie wskazuje na nasz obraz; nie odłączam i nie usuwam obrazu"
			;;
		esac
	fi
	FIRST=$(printf '%s\n' "$STATE" | sed -n '1p')
	say "vnd: pomijam $NAME (zajęte): $FIRST"
done

if [ -z "$VND" ]; then
	if [ "$FOUND" -eq 0 ]; then
		die "Nie znaleziono żadnego urządzenia vnd w /dev (brak /dev/rvnd*c)"
	elif [ "$FREE_SEEN" -eq 0 ]; then
		die "Brak wolnego urządzenia vnd — wszystkie wykryte są zajęte; nie ruszam istniejących urządzeń"
	else
		die "Nie udało się podłączyć obrazu do żadnego wolnego vnd: ${LAST_ATTACH_ERR:-nieznany błąd}"
	fi
fi
case "$VND" in
vnd[0-9]*) : ;;
*) die "wewnętrzny błąd: wybrano nieprawidłowe urządzenie '$VND'" ;;
esac

say "== vnd: stan wybranego urządzenia =="
vnconfig -l "$VND" | sed 's/^/vnd: /'

say "== vnd: stan początkowy =="
fdisk "$VND" 2>&1 | sed 's/^/fdisk: /'
disklabel -n "$VND" 2>&1 | sed 's/^/disklabel: /'

# Plan tworzy root (odczyt urządzenia), ale plik i katalog dostają
# właściciela DOAS_USER, bo tego wymaga check_plan_security().
PLANDIR="$TMP/plan"
mkdir -p "$PLANDIR" || die "mkdir plan"
chmod 0700 "$PLANDIR"
say "== vnd: budowa planu =="
"$PLANTOOL" "$VND" "$PLANDIR/plan" || die "nie udało się zbudować planu"
chown -R "$OWNER" "$PLANDIR" || die "chown planu"
chmod 0700 "$PLANDIR"
chmod 0600 "$PLANDIR/plan"

say "== vnd: pm-device-backend --apply (jedna kolejka) =="
"$BIN" --apply "$PLANDIR/plan" > "$LOG" 2>&1
RC=$?
say "backend_rc=$RC"
cat "$LOG" | sed 's/^/backend: /'
if [ -f "$PLANDIR/result" ]; then
	say "== vnd: wynik backendu =="
	cat "$PLANDIR/result" | sed 's/^/result: /'
fi

say "== vnd: stan po zapisie =="
fdisk -v "$VND" 2>&1 | sed 's/^/fdisk: /'
disklabel -n "$VND" 2>&1 | sed 's/^/disklabel: /'

FAIL=0
if [ "$RC" -ne 0 ]; then
	say "VND FAIL: backend zwrócił $RC"
	FAIL=1
fi
if [ ! -c "/dev/r${VND}i" ]; then
	say "VND FAIL: brak urządzenia /dev/r${VND}i"
	FAIL=1
else
	say "VND OK:   istnieje /dev/r${VND}i (alias FAT32)"
fi

# Sygnatury systemów plików czytane bezpośrednio z partycji.
# newfs może utworzyć FFS1 (magic @8192+1372) albo FFS2 (@65536+1372).
for off in 8192 65536; do
	# Magia superbloku leży pod off+1372. Czytamy pełny sektor 512 B
	# zawierający ten offset i wycinamy 4 bajty przez od -j. Ten
	# wariant działa zarówno na pliku, jak i na surowym urządzeniu vnd.
	FFS_POS=$((off + 1372))
	FFS_BLK=$((FFS_POS / 512))
	FFS_IN=$((FFS_POS % 512))
	dd if="/dev/r${VND}a" bs=512 skip="$FFS_BLK" count=1 2>/dev/null |
		od -An -tx1 -j "$FFS_IN" -N 4 | tr -d ' \n' > "$TMP/ffs.$off"
	say "VND INFO: FFS magic @a+$off: $(cat "$TMP/ffs.$off")"
done
if [ "$(cat "$TMP/ffs.8192")" = "54190100" ] || \
    [ "$(cat "$TMP/ffs.65536")" = "19015419" ]; then
	say "VND OK:   FFS na /dev/r${VND}a"
else
	say "VND FAIL: brak sygnatury FFS na /dev/r${VND}a"
	FAIL=1
fi

dd if="/dev/r${VND}i" bs=512 count=1 2>/dev/null |
	od -An -tx1 -j 510 -N 2 | tr -d ' \n' > "$TMP/fat.sig"
say "VND INFO: FAT signature @i+510: $(cat "$TMP/fat.sig")"
if [ "$(cat "$TMP/fat.sig")" != "55aa" ]; then
	say "VND FAIL: brak sygnatury FAT na /dev/r${VND}i"
	FAIL=1
else
	say "VND OK:   FAT na /dev/r${VND}i"
fi

say "== vnd: odłączenie =="
if ! detach_ours; then
	FAIL=1
	TMP_KEEP=1
	say "vnd: pozostawiam $IMG do ręcznego sprawdzenia — nie usuwam pliku, dopóki $VND może na niego wskazywać"
fi
trap - EXIT INT TERM
if [ "${TMP_KEEP:-0}" -eq 0 ]; then
	rm -rf "$TMP"
fi

if [ "$FAIL" -ne 0 ]; then
	say "VND_E2E FAIL"
	exit 1
fi
say "VND_E2E PASS"
