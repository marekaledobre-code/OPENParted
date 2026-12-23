#!/bin/sh
# linux_ext_vnd_e2e.sh - rzeczywisty test ext2/ext3/ext4 na wolnym vnd.
#
# Uruchomienie:
#     doas sh tests/linux_ext_vnd_e2e.sh
#
# Test NIE dotyka fizycznego USB. Tworzy własny obraz w /tmp, wybiera
# pierwsze RZECZYWIŚCIE WOLNE urządzenie vnd (bez zaszytej nazwy), podłącza
# je i wykonuje przez pm-device-backend:
#
#   DELETE MBR 0
#   CREATE Linux 512 MiB -> FORMAT ext4
#   CREATE Linux  64 MiB -> FORMAT ext2
#   CREATE Linux  64 MiB -> FORMAT ext3
#
# Następnie robi drugi plan: FORMAT istniejącej MBR 1 jako ext4, bez zmian
# sąsiednich partycji. Wynik sprawdza niezależnie przez dumpe2fs/e2fsck.
#
# Istniejące vnd (np. zamontowany ISO) są tylko odczytywane przez
# vnconfig -l i nigdy nie są odłączane ani nadpisywane.
set -u

ROOT=$(cd "$(dirname "$0")/.." || exit 1; pwd)
OUT="$ROOT/tests/out"
TOTAL_SECTORS=1572864			# 768 MiB
TOTAL_BYTES=$((TOTAL_SECTORS * 512))
OWNER=${DOAS_USER:-jeruba}
BIN="$ROOT/bin/pm-device-backend"
PLANTOOL="$ROOT/tests/linux_ext_plan"
MKFS_EXT2=/usr/local/sbin/mkfs.ext2
MKFS_EXT3=/usr/local/sbin/mkfs.ext3
MKFS_EXT4=/usr/local/sbin/mkfs.ext4
DUMPE2FS=/usr/local/sbin/dumpe2fs
E2FSCK=/usr/local/sbin/e2fsck

VND=""
VND_ATTACHED=0
TMP_KEEP=0
TMP=""
IMG=""
FAIL=0

say() { printf '%s\n' "$*"; }
die() { printf 'BŁĄD: %s\n' "$*" >&2; exit 1; }
check() {
	if [ "$1" -eq 0 ]; then
		say "LINUX-EXT OK:   $2"
	else
		say "LINUX-EXT FAIL: $2"
		FAIL=1
	fi
}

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
		detach_ours || TMP_KEEP=1
	fi
	if [ "${TMP_KEEP:-0}" -eq 0 ] && [ -n "${TMP:-}" ]; then
		rm -rf "$TMP"
	fi
}

[ "$(id -u)" -eq 0 ] || die "uruchom przez doas: doas sh $0"
[ -x "$BIN" ] || die "brak $BIN (uruchom make)"
[ -x "$PLANTOOL" ] || die "brak $PLANTOOL (uruchom make linux-ext-test)"
for t in "$MKFS_EXT2" "$MKFS_EXT3" "$MKFS_EXT4" "$DUMPE2FS" "$E2FSCK"; do
	[ -x "$t" ] || die "brak narzędzia $t (zainstaluj e2fsprogs)"
done

mkdir -p "$OUT"
TMP=$(mktemp -d /tmp/pm-linux-ext.XXXXXX) || die "mktemp"
IMG="$TMP/linux-ext.img"
trap cleanup EXIT INT TERM

say "== obraz: $TOTAL_BYTES B, seed MBR z jedną partycją Linux =="
dd if=/dev/zero of="$IMG" bs=512 count=0 seek="$TOTAL_SECTORS" 2>/dev/null \
	|| die "nie można utworzyć obrazu"
# MBR slot 0: Linux 0x83, start 2048, 1048576 sektorów, CHS 0xfeff/0xfeff.
printf '\000\376\377\377\203\376\377\377\000\010\000\000\000\000\020\000' \
	> "$TMP/mbr.bin" || die "zapis MBR"
dd if="$TMP/mbr.bin" of="$IMG" bs=1 seek=446 conv=notrunc 2>/dev/null \
	|| die "wpis MBR"
printf '\125\252' | dd of="$IMG" bs=1 seek=510 conv=notrunc 2>/dev/null \
	|| die "sygnatura MBR"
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

say "== vnd: stan początkowy =="
vnconfig -l "$VND" | sed 's/^/vnd: /'
fdisk "$VND" 2>&1 | sed 's/^/fdisk: /'
disklabel -n "$VND" 2>&1 | sed 's/^/disklabel: /'

PLANDIR="$TMP/plan1"
mkdir -p "$PLANDIR" || die "mkdir plan1"
chmod 0700 "$PLANDIR"
say "== plan 1: DELETE + CREATE ext4/ext2/ext3 + FORMAT =="
"$PLANTOOL" "$VND" "$PLANDIR/plan" build || die "budowa planu 1"
chown -R "$OWNER" "$PLANDIR" || die "chown plan1"
chmod 0700 "$PLANDIR"
chmod 0600 "$PLANDIR/plan"

# K-02: odrzucenie obcej tożsamości musi nastąpić przed pierwszym zapisem.
REJECTDIR="$TMP/plan-reject"
mkdir -p "$REJECTDIR" || die "mkdir plan-reject"
chmod 0700 "$REJECTDIR"
awk '
    /^identity=/ {
        id = substr($0, 10)
        first = substr(id, 1, 1)
        print "identity=" (first == "0" ? "1" : "0") substr(id, 2)
        next
    }
    { print }
' "$PLANDIR/plan" > "$REJECTDIR/plan" || die "plan-reject"
chown -R "$OWNER" "$REJECTDIR" || die "chown plan-reject"
chmod 0700 "$REJECTDIR"
chmod 0600 "$REJECTDIR/plan"
HASH_BEFORE=$(sha256 -q "$IMG")
"$BIN" --apply "$REJECTDIR/plan" > "$OUT/linux_ext_reject.log" 2>&1
REJECT_RC=$?
if [ "$REJECT_RC" -ne 0 ]; then
	check 0 "obca tożsamość jest odrzucona"
else
	check 1 "obca tożsamość jest odrzucona"
fi
grep -qx 'status=error' "$REJECTDIR/result" 2>/dev/null
check $? "odrzucenie: status=error"
grep -qx 'partial=0' "$REJECTDIR/result" 2>/dev/null
check $? "odrzucenie przed zapisem: partial=0"
HASH_AFTER=$(sha256 -q "$IMG")
if [ "$HASH_BEFORE" = "$HASH_AFTER" ]; then
	check 0 "odrzucenie tożsamości nie zmieniło obrazu"
else
	check 1 "odrzucenie tożsamości nie zmieniło obrazu"
fi

"$BIN" --apply "$PLANDIR/plan" > "$OUT/linux_ext_backend1.log" 2>&1
RC1=$?
say "backend1_rc=$RC1"
sed 's/^/backend1: /' "$OUT/linux_ext_backend1.log"
[ -f "$PLANDIR/result" ] && sed 's/^/result1: /' "$PLANDIR/result"
check "$RC1" "backend --apply planu 1 (rzeczywisty rc=$RC1)"
grep -qx 'status=ok' "$PLANDIR/result" 2>/dev/null
check $? "plan 1: status=ok"
grep -qx 'partial=0' "$PLANDIR/result" 2>/dev/null
check $? "plan 1: partial=0"

say "== plan 1: stan po zapisie =="
fdisk -v "$VND" 2>&1 | sed 's/^/fdisk: /'
disklabel -n "$VND" 2>&1 | sed 's/^/disklabel: /'

letter_for_offset()
{
	disklabel -n "$VND" 2>/dev/null | awk -v off="$1" '
	    $1 ~ /^[a-p]:$/ {
	        l = $1; sub(":", "", l);
	        if (($3 + 0) == (off + 0)) { print l; exit }
	    }'
}

check_ext()
{
	label=$1
	off=$2
	want_fs=$3
	want_blocks=$4
	log="$TMP/dumpe2fs.$label"

	L=$(letter_for_offset "$off")
	if [ -z "$L" ]; then
		say "LINUX-EXT FAIL: brak litery urządzenia dla offsetu $off"
		FAIL=1
		return 1
	fi
	say "LINUX-EXT INFO: offset $off -> /dev/r${VND}${L} ($want_fs)"
	"$DUMPE2FS" -h "/dev/r${VND}${L}" > "$log" 2>&1
	if [ $? -ne 0 ]; then
		say "LINUX-EXT FAIL: dumpe2fs nie odczytał /dev/r${VND}${L}"
		FAIL=1
		return 1
	fi
	grep -q 'Block size:[[:space:]]*4096' "$log"
	check $? "$want_fs: Block size 4096"
	grep -q "Block count:[[:space:]]*$want_blocks" "$log"
	check $? "$want_fs: Block count $want_blocks"
	case "$want_fs" in
	ext2)
		grep -q 'has_journal' "$log" && j=0 || j=1
		grep -Eq 'extent|metadata_csum|64bit' "$log" && e=0 || e=1
		[ "$j" -eq 1 ] && [ "$e" -eq 1 ]
		check $? "ext2: brak has_journal i funkcji ext4"
		;;
	ext3)
		grep -q 'has_journal' "$log"
		check $? "ext3: obecny has_journal"
		grep -Eq 'extent|metadata_csum|64bit' "$log" && e=0 || e=1
		[ "$e" -eq 1 ]
		check $? "ext3: brak funkcji ext4"
		;;
	ext4)
		grep -q 'extent' "$log"
		check $? "ext4: obecny extent"
		grep -Eq 'metadata_csum|64bit' "$log"
		check $? "ext4: obecne metadata_csum/64bit"
		;;
	esac
	"$E2FSCK" -fn "/dev/r${VND}${L}" > "$TMP/e2fsck.$label" 2>&1
	check $? "$want_fs: e2fsck -fn bez błędów"
	printf '%s\n' "$L" > "$TMP/letter.$want_fs"
}

check_ext ext4 2048 ext4 131072
check_ext ext2 1050624 ext2 16384
check_ext ext3 1181696 ext3 16384

L_EXT4=$(cat "$TMP/letter.ext4")
L_EXT3=$(cat "$TMP/letter.ext3")

part_hash()
{
	dd if="/dev/r${VND}$1" bs=65536 2>/dev/null | sha256 -q
}
H_EXT4_BEFORE=$(part_hash "$L_EXT4")
H_EXT3_BEFORE=$(part_hash "$L_EXT3")

say "== plan 2: FORMAT istniejącej MBR 1 jako ext4, sąsiednie bez zmian =="
PLANDIR2="$TMP/plan2"
mkdir -p "$PLANDIR2" || die "mkdir plan2"
chmod 0700 "$PLANDIR2"
"$PLANTOOL" "$VND" "$PLANDIR2/plan" reformat || die "budowa planu 2"
chown -R "$OWNER" "$PLANDIR2" || die "chown plan2"
chmod 0700 "$PLANDIR2"
chmod 0600 "$PLANDIR2/plan"
"$BIN" --apply "$PLANDIR2/plan" > "$OUT/linux_ext_backend2.log" 2>&1
RC2=$?
say "backend2_rc=$RC2"
sed 's/^/backend2: /' "$OUT/linux_ext_backend2.log"
[ -f "$PLANDIR2/result" ] && sed 's/^/result2: /' "$PLANDIR2/result"
check "$RC2" "backend --apply planu 2 (rzeczywisty rc=$RC2)"
grep -qx 'status=ok' "$PLANDIR2/result" 2>/dev/null
check $? "plan 2: status=ok"
grep -qx 'partial=0' "$PLANDIR2/result" 2>/dev/null
check $? "plan 2: partial=0"

check_ext ext4 1050624 ext4 16384
H_EXT4_AFTER=$(part_hash "$L_EXT4")
H_EXT3_AFTER=$(part_hash "$L_EXT3")
[ "$H_EXT4_BEFORE" = "$H_EXT4_AFTER" ]
check $? "plan 2: sąsiednia MBR 0 (ext4) bitowo niezmieniona"
[ "$H_EXT3_BEFORE" = "$H_EXT3_AFTER" ]
check $? "plan 2: sąsiednia MBR 2 (ext3) bitowo niezmieniona"

say "== vnd: odłączenie =="
if ! detach_ours; then
	FAIL=1
	TMP_KEEP=1
	say "vnd: pozostawiam $IMG do ręcznego sprawdzenia"
fi
trap - EXIT INT TERM
if [ "${TMP_KEEP:-0}" -eq 0 ]; then
	rm -rf "$TMP"
fi

if [ "$FAIL" -ne 0 ]; then
	say "LINUX_EXT_VND FAIL"
	exit 1
fi
say "LINUX_EXT_VND PASS"
