#!/bin/sh
# Test rzeczywistego trybu setgid bez instalacji systemowej (0.4).
#
# Kopia pomocnika jest tworzona w tests/out i ustawiana jako setgid do grupy
# wheel (grupa bieżącego użytkownika). Jeżeli system plików jest nosuid,
# setgid jest ignorowany — test to raportuje jako SKIP, nie jako sukces.
set -u
cd "$(dirname "$0")/.." || exit 1

OUT=tests/out
SRC="${PM_PRIV_HELPER:-bin/pm-priv-helper}"
DST="$OUT/pm-priv-helper.setgid"
fail=0
ok() { echo "HELPER_SETGID OK:   $*"; }
bad() { echo "HELPER_SETGID FAIL: $*"; fail=1; }

mkdir -p "$OUT"
echo "== Test setgid pomocnika =="

if nm "$SRC" 2>/dev/null | grep -q "_permit_setugid"; then
	ok "symbol _permit_setugid obecny w binarce"
else
	bad "brak _permit_setugid w binarce"
fi

cp "$SRC" "$DST" || exit 1
chgrp wheel "$DST" 2>/dev/null || true
chmod 2755 "$DST" || exit 1
# shellcheck disable=SC2012
ls -l "$DST"

"$DST" --capabilities >"$OUT/helper_setgid_caps.log" 2>&1
rc=$?
cat "$OUT/helper_setgid_caps.log"
if [ $rc -ne 0 ]; then
	bad "setgid helper przerwał start (kod $rc)"
elif grep -q "read_only=1" "$OUT/helper_setgid_caps.log"; then
	ok "setgid helper startuje i deklaruje tylko odczyt"
else
	bad "setgid helper: brak read_only=1"
fi

if grep -q "setgid_active=1" "$OUT/helper_setgid_caps.log"; then
	ok "setgid aktywny (egid różny od gid)"
	"$DST" --check sd0 >"$OUT/helper_setgid_check.log" 2>&1
	rc=$?
	if [ $rc -eq 0 ] || [ $rc -eq 3 ]; then
		ok "setgid --check zakończył się kontrolowanie (kod $rc)"
	else
		bad "setgid --check: nieoczekiwany kod $rc"
	fi
	cat "$OUT/helper_setgid_check.log"
else
	mnt=$(df -P "$OUT" 2>/dev/null | awk 'NR==2 {print $6}')
	if [ -n "$mnt" ] && mount | grep -q " on $mnt .*nosuid"; then
		echo "HELPER_SETGID SKIP: $mnt jest nosuid — setgid ignorowany"
		echo "HELPER_SETGID SKIP: test operator wymaga katalogu non-nosuid"
		echo "HELPER_SETGID SKIP: np. /usr/local/libexec (czynność administratora)"
	else
		bad "setgid nieaktywny mimo braku nosuid"
	fi
fi

rm -f "$DST"
echo "== Test setgid pomocnika: błędy: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "HELPER_SETGID_TEST FAIL"
	exit 1
fi
echo "HELPER_SETGID_TEST PASS"
