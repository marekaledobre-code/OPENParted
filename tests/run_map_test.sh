#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p tests/out
DISPLAY=:219
GTK_THEME=Adwaita
export DISPLAY GTK_THEME
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp >tests/out/map-xvfb.log 2>&1 &
xvfb_pid=$!
trap 'kill "$xvfb_pid" 2>/dev/null || true' EXIT INT TERM
sleep 1
kill -0 "$xvfb_pid"
./tests/test_gui_map >tests/out/map-fixture.log 2>&1
./tests/test_image >tests/out/map-images.log 2>&1
./tests/test_gui_map tests/out/gpt.img >tests/out/map-gpt.log 2>&1
./tests/test_gui_map tests/out/mbr.img >tests/out/map-mbr.log 2>&1
./tests/test_gui_map --sd1 >tests/out/map-sd1.log 2>&1
./bin/openbsd-partition-manager --read-only --self-test >tests/out/map-readonly-gui.log 2>&1
cat tests/out/map-sd1.log
grep 'SELFTEST PASS' tests/out/map-readonly-gui.log
