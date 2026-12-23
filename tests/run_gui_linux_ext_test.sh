#!/bin/sh
# Test GUI → kolejka → backend obrazu dla partycji Linux + ext4.
# Tworzy obraz odtwarzający PQI (z wolnym miejscem), a następnie przez
# funkcje GUI dodaje CREATE Linux + FORMAT ext4 i wykonuje jedno APPLY.
set -u
cd "$(dirname "$0")/.." || exit 1

OUT=tests/out
SRC="$OUT/usb-pqi.img"
IMG="$OUT/gui-linux-ext.img"
LOG="$OUT/gui_linux_ext.log"
APP="${PM_TEST_APP:-./bin/openbsd-partition-manager}"
DISPLAY="${PM_TEST_DISPLAY:-:99}"
export DISPLAY

fail=0
ok() { echo "GUI-LINUX OK:   $*"; }
bad() { echo "GUI-LINUX FAIL: $*"; fail=1; }

mkdir -p "$OUT"
if [ ! -x "$APP" ]; then
	bad "brak $APP"
	exit 1
fi
if [ ! -f "$SRC" ]; then
	if ! sh tests/usb_pqi_build_image.sh >"$OUT/gui_linux_build.log" 2>&1; then
		bad "nie można zbudować obrazu PQI"
		exit 1
	fi
fi
cp "$SRC" "$IMG" || exit 1

if ! xdpyinfo >/dev/null 2>&1; then
	Xvfb :99 -screen 0 1280x800x24 -nolisten tcp \
	    >"$OUT/xvfb_gui_linux.log" 2>&1 &
	xvfb_pid=$!
	sleep 2
else
	xvfb_pid=""
fi
trap 'if [ -n "${xvfb_pid:-}" ]; then kill "$xvfb_pid" 2>/dev/null || true; fi' EXIT INT TERM

PM_SELFTEST_LINUX=1 "$APP" --image "$IMG" --self-test >"$LOG" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$LOG"; then
	ok "GUI obrazu Linux/ext4: PASS"
else
	bad "self-test GUI Linux/ext4: kod $rc"
fi

for msg in \
    "LINUX-GUI: CREATE Linux + FORMAT ext4 w kolejce" \
    "LINUX-GUI: walidacja planu ext4" \
    "LINUX-GUI: jedno APPLY tworzy ext4" \
    "LINUX-GUI: partycja Linux po odczycie" \
    "LINUX-GUI: ext4 rozpoznany po zapisie"; do
	if grep -q "$msg" "$LOG"; then
		ok "$msg"
	else
		bad "brak: $msg"
	fi
done

echo "== Test GUI Linux ext4: błędy: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "GUI_LINUX_EXT_TEST FAIL"
	exit 1
fi
echo "GUI_LINUX_EXT_TEST PASS"
exit 0
