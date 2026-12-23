#!/bin/sh
# Only a freshly attached private image-backed vnd is ever written.
set -eu
cd /home/jeruba/projects/openbsd-partition-manager-deepcode
[ "$(id -u)" = 0 ] || { echo 'Run through doas' >&2; exit 1; }
unset DOAS_USER
PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin:/usr/local/sbin:/usr/X11R6/bin
export PATH
TMP=$(mktemp -d /tmp/pm-disklabel-move.XXXXXXXX)
VND="" IMG="" XPID="" MOUNTED=0
cleanup() {
    [ "$MOUNTED" = 0 ] || umount "$TMP/mnt" || return 1
    if [ -n "$VND" ]; then
        case "$(vnconfig -l "$VND")" in *"$IMG"*) vnconfig -u "$VND" || return 1;; *) return 1;; esac
    fi
    [ -z "$XPID" ] || kill "$XPID" 2>/dev/null || true
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
mkdir "$TMP/mnt"
mkdir -m 700 "$TMP/plan"
DISPLAY=:217 GTK_THEME=Adwaita PM_PRIV_HELPER=$PWD/bin/pm-priv-helper
export DISPLAY GTK_THEME PM_PRIV_HELPER
if xdpyinfo >/dev/null 2>&1; then echo 'Private DISPLAY occupied' >&2; exit 1; fi
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp >"$TMP/xvfb.log" 2>&1 &
XPID=$!
sleep 1
xdpyinfo >/dev/null
check_ffs() {
    fsck_ffs -fn "/dev/r${VND}a"
    [ "$(sha256 -q /dev/r${VND}a)" = "$(cat "$TMP/a.hash")" ]
    mount -o ro "/dev/${VND}a" "$TMP/mnt"
    MOUNTED=1
    [ "$(sha256 -q "$TMP/mnt/payload")" = "$(cat "$TMP/payload.hash")" ]
    [ "$(stat -f '%p:%u:%g:%m' "$TMP/mnt/payload")" = "$(cat "$TMP/payload.stat")" ]
    [ "$(readlink "$TMP/mnt/link")" = payload ]
    [ "$(stat -f %i "$TMP/mnt/payload")" = "$(stat -f %i "$TMP/mnt/hardlink")" ]
    umount "$TMP/mnt"
    MOUNTED=0
    [ "$(sha256 -q /dev/r${VND}b)" = "$(cat "$TMP/b.hash")" ]
    [ "$(sha256 -q /dev/r${VND}d)" = "$(cat "$TMP/d.hash")" ]
    ./tests/disklabel_move_plan "$VND" verify
}
apply_move() {
    rm -f "$TMP/plan/plan" "$TMP/plan/result" "$TMP/plan/started"
    ./tests/disklabel_move_plan "$VND" move "$1" "$2" "$TMP/plan/plan"
    ./bin/pm-device-backend --apply "$TMP/plan/plan"
    cat "$TMP/plan/result"
    disklabel "$VND"
}
for VERSION in 1 2; do
    IMG="$TMP/ffs$VERSION.img"
    dd if=/dev/zero of="$IMG" bs=1 count=0 seek=536870912 2>/dev/null
    ./tests/disklabel_move_plan seed "$IMG"
    for RAW in /dev/rvnd*c; do
        NAME=${RAW##*/r}; NAME=${NAME%c}
        case "$NAME" in vnd[0-9]*) ;; *) continue;; esac
        STATE=$(vnconfig -l "$NAME") || continue
        case "$STATE" in *"$NAME: not in use"*) vnconfig "$NAME" "$IMG"; VND=$NAME; break;; esac
    done
    [ -n "$VND" ] || { echo 'No unused vnd' >&2; exit 1; }
    case "$(vnconfig -l "$VND")" in *"$IMG"*) ;; *) exit 1;; esac
    disklabel -c "$VND"
    newfs -O "$VERSION" -f 2048 -b 16384 "/dev/r${VND}a"
    newfs -O "$VERSION" "/dev/r${VND}d"
    mount "/dev/${VND}a" "$TMP/mnt"
    MOUNTED=1
    dd if=/dev/urandom of="$TMP/mnt/payload" bs=1048576 count=4 2>/dev/null
    chmod 640 "$TMP/mnt/payload"
    ln "$TMP/mnt/payload" "$TMP/mnt/hardlink"
    ln -s payload "$TMP/mnt/link"
    sha256 -q "$TMP/mnt/payload" >"$TMP/payload.hash"
    stat -f '%p:%u:%g:%m' "$TMP/mnt/payload" >"$TMP/payload.stat"
    umount "$TMP/mnt"; MOUNTED=0
    dd if=/dev/urandom of="/dev/r${VND}b" bs=1048576 count=16 2>/dev/null
    sha256 -q "/dev/r${VND}a" >"$TMP/a.hash"
    sha256 -q "/dev/r${VND}b" >"$TMP/b.hash"
    sha256 -q "/dev/r${VND}d" >"$TMP/d.hash"
    # Non-overlap, overlap toward lower LBA, overlap toward higher LBA.
    for START in 655360 622592 655360; do
        apply_move a "$START"
        check_ffs
    done
    apply_move b 270336
    check_ffs
    PM_SELFTEST_MOVE=1 PM_SELFTEST_ASYNC=1 PM_SELFTEST_CONFIRM=1 \
        ./bin/openbsd-partition-manager --device "$VND" --self-test \
        >"tests/out/disklabel-move-gui-$VERSION.log" 2>&1
    grep -E 'MOVE GUI|SELFTEST PASS' "tests/out/disklabel-move-gui-$VERSION.log"
    check_ffs
    # The GUI moved a away from 320 MiB; use precisely that released range.
    rm -f "$TMP/plan/plan" "$TMP/plan/result" "$TMP/plan/started"
    ./tests/disklabel_move_plan "$VND" create e 655360 "$TMP/plan/plan"
    ./bin/pm-device-backend --apply "$TMP/plan/plan"
    rm -f "$TMP/plan/plan" "$TMP/plan/result" "$TMP/plan/started"
    ./tests/disklabel_move_plan "$VND" format e 655360 "$TMP/plan/plan"
    ./bin/pm-device-backend --apply "$TMP/plan/plan"
    fsck_ffs -fn "/dev/r${VND}e"
    check_ffs
    vnconfig -u "$VND"; VND=""
    rm -f "$TMP/plan/plan" "$TMP/plan/result" "$TMP/plan/started"
    echo "FFS$VERSION DISKLABEL MOVE REAL VND PASS"
done
echo 'DISKLABEL_MOVE_VND_E2E PASS; sd0/sd1 never written'
