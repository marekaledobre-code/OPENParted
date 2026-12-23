#!/bin/sh
set -eu
cd /home/jeruba/projects/openbsd-partition-manager-deepcode
DISPLAY=:215 GTK_THEME=Adwaita
export DISPLAY GTK_THEME
if xdpyinfo >/dev/null 2>&1; then echo 'Private DISPLAY occupied' >&2; exit 1; fi
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp >tests/out/disklabel-image-xvfb.log 2>&1 &
xpid=$!
trap 'kill "$xpid" 2>/dev/null || true' EXIT INT TERM
sleep 1
python3 tests/test_disklabel_move_ffs.py
