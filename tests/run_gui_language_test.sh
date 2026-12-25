#!/bin/sh
# Private Xvfb and demo data; no physical disk access or writes.
set -eu
cd "$(dirname "$0")/.."
mkdir -p tests/out
DISPLAY="${PM_LANG_TEST_DISPLAY:-:197}"
export DISPLAY
if xdpyinfo >/dev/null 2>&1; then
    echo "GUI_LANGUAGE_TEST FAIL: display $DISPLAY occupied"
    exit 1
fi
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp >tests/out/i18n-xvfb.log 2>&1 &
xvfb_pid=$!
trap 'kill "$xvfb_pid" 2>/dev/null || true; wait "$xvfb_pid" 2>/dev/null || true' EXIT INT TERM
sleep 1
xdpyinfo >/dev/null 2>&1
for lang in en pl; do
    PM_LANG="$lang" PM_THEME=dark PM_SELFTEST_LANG_SWITCH=1 bin/openbsd-partition-manager --demo --self-test >"tests/out/i18n-$lang.log" 2>&1
    grep -q 'SELFTEST PASS' "tests/out/i18n-$lang.log"
    for key in 'window title' 'refresh button' 'operations menu' 'language selection' 'demo message' 'live switch' 'switch back'; do
        grep -q "SELFTEST OK   I18N $key" "tests/out/i18n-$lang.log"
    done
    echo "GUI_LANGUAGE_TEST $lang PASS"
done
