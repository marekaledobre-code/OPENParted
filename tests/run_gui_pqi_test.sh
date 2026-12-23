#!/bin/sh
# Test GUI na obrazie odtwarzającym pendrive PQI: cały plan
# DELETE -> CREATE FFS -> FORMAT -> CREATE FAT32 -> FORMAT jest
# przygotowany przez funkcje GUI, walidowany i wykonywany jednym APPLY.
# Nie dotyka żadnego urządzenia fizycznego.
set -u
cd "$(dirname "$0")/.." || exit 1

OUT=tests/out
SRC="$OUT/usb-pqi.img"
IMG="$OUT/gui-pqi.img"
LOG="$OUT/gui_pqi.log"
APP="${PM_TEST_APP:-./bin/openbsd-partition-manager}"
DISPLAY="${PM_TEST_DISPLAY:-:99}"
export DISPLAY

fail=0
ok() { echo "GUI-PQI OK:   $*"; }
bad() { echo "GUI-PQI FAIL: $*"; fail=1; }

mkdir -p "$OUT"
if [ ! -x "$APP" ]; then
	bad "brak $APP"
	exit 1
fi
if ! sh tests/usb_pqi_build_image.sh >"$OUT/gui_pqi_build.log" 2>&1; then
	bad "nie można zbudować obrazu PQI"
	exit 1
fi
cp "$SRC" "$IMG" || exit 1

if ! xdpyinfo >/dev/null 2>&1; then
	Xvfb :99 -screen 0 1280x800x24 -nolisten tcp \
	    >"$OUT/xvfb_gui_pqi.log" 2>&1 &
	xvfb_pid=$!
	sleep 2
else
	xvfb_pid=""
fi
trap 'if [ -n "${xvfb_pid:-}" ]; then kill "$xvfb_pid" 2>/dev/null || true; fi' EXIT INT TERM

PM_SELFTEST_PQI=1 "$APP" --image "$IMG" --self-test >"$LOG" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$LOG"; then
	ok "pełny plan GUI na obrazie PQI: PASS"
else
	bad "self-test GUI PQI: kod $rc"
fi

for msg in \
    "PQI-GUI: DELETE w kolejce" \
    "PQI-GUI: CREATE OpenBSD tworzy kontener, wpis a i FORMAT" \
    "PQI-GUI: CREATE FAT32 dodaje CREATE i FORMAT" \
    "PQI-GUI: walidacja pełnego planu" \
    "PQI-GUI: FORMAT nowej partycji FAT jest aktywny" \
    "PQI-GUI: jedno APPLY wykonuje cały plan" \
    "PQI-GUI: odczyt MBR 0 = OpenBSD 512 MiB" \
    "PQI-GUI: odczyt MBR 1 = FAT32 na pozostałym miejscu" \
    "PQI-GUI: FAT32 ma literę urządzenia i" \
    "PQI-GUI: FFS ma sygnaturę po zapisie" \
    "PQI-GUI: FAT32 ma sygnaturę po zapisie"; do
	if grep -q "$msg" "$LOG"; then
		ok "$msg"
	else
		bad "brak: $msg"
	fi
done

echo "== Test GUI PQI: błędy: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "GUI_PQI_TEST FAIL"
	exit 1
fi
echo "GUI_PQI_TEST PASS"
exit 0
