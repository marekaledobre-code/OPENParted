#!/bin/sh
# Dialog -> queue -> asynchronous APPLY on private regular images only.
set -eu
cd "$(dirname "$0")/.."
mkdir -p tests/out
DISPLAY="${PM_RESIZE_TEST_DISPLAY:-:198}"
export DISPLAY
if xdpyinfo >/dev/null 2>&1; then
    echo "RESIZE_GUI_TEST FAIL: private display $DISPLAY already occupied"
    exit 1
fi
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp >tests/out/resize-xvfb.log 2>&1 &
xvfb_pid=$!
trap 'kill "$xvfb_pid" 2>/dev/null || true; wait "$xvfb_pid" 2>/dev/null || true' EXIT INT TERM
sleep 1
xdpyinfo >/dev/null 2>&1
PM_RESIZE_GUI_APP="${PM_TEST_APP:-$PWD/bin/openbsd-partition-manager}" \
    PM_THEME="${PM_THEME:-dark}" python3 tests/test_resize.py
echo "RESIZE_GUI_TEST PASS"
