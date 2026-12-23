#!/bin/sh
# Actual FFS growth on a private vnd; physical disk names are never accepted.
set -eu
cd /home/jeruba/projects/openbsd-partition-manager-deepcode
[ "$(id -u)" = 0 ] || { echo "Run through doas" >&2; exit 1; }
unset DOAS_USER
PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin:/usr/local/sbin:/usr/X11R6/bin
export PATH
TMP=$(mktemp -d /tmp/pm-ffs-grow.XXXXXXXX)
VND=""
IMG=""
MOUNTED=0
XPID=""
cleanup() {
    [ "$MOUNTED" = 0 ] || umount "$TMP/mnt" || return 1
    if [ -n "$VND" ]; then
        STATE=$(vnconfig -l "$VND") || return 1
        case "$STATE" in *"$IMG"*) vnconfig -u "$VND" || return 1;; *) return 1;; esac
    fi
    [ -z "$XPID" ] || kill "$XPID" 2>/dev/null || true
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
mkdir "$TMP/mnt"
DISPLAY=:218
GTK_THEME=Adwaita
PM_PRIV_HELPER=$PWD/bin/pm-priv-helper
export DISPLAY GTK_THEME PM_PRIV_HELPER
if xdpyinfo >/dev/null 2>&1; then echo "Private DISPLAY occupied" >&2; exit 1; fi
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp >"$TMP/xvfb.log" 2>&1 &
XPID=$!
sleep 1
xdpyinfo >/dev/null
for VERSION in 1 2; do
    IMG="$TMP/ffs$VERSION.img"
    dd if=/dev/zero of="$IMG" bs=1 count=0 seek=536870912 2>/dev/null
    ./tests/ffs_grow_plan seed "$IMG"
    for RAW in /dev/rvnd*c; do
        NAME=${RAW##*/r}; NAME=${NAME%c}
        case "$NAME" in vnd[0-9]*) ;; *) continue;; esac
        STATE=$(vnconfig -l "$NAME") || continue
        case "$STATE" in *"$NAME: not in use"*)
            vnconfig "$NAME" "$IMG"
            VND=$NAME
            break;;
        esac
    done
    [ -n "$VND" ] || { echo "No unused vnd" >&2; exit 1; }
    case "$(vnconfig -l "$VND")" in *"$IMG"*) ;; *) exit 1;; esac
    disklabel -c "$VND"
    newfs -O "$VERSION" -f 2048 -b 16384 "/dev/r${VND}a"
    mount "/dev/${VND}a" "$TMP/mnt"
    MOUNTED=1
    printf 'OPENParted FFS %s data preservation\n' "$VERSION" >"$TMP/mnt/marker"
    sha256 -q "$TMP/mnt/marker" >"$TMP/expected"
    df -k "$TMP/mnt"
    umount "$TMP/mnt"
    MOUNTED=0
    mkdir "$TMP/plan"
    for ACTION in resize bounds grow; do
        ./tests/ffs_grow_plan "$VND" "$ACTION" "$TMP/plan/plan"
        ./bin/pm-device-backend --apply "$TMP/plan/plan"
        cat "$TMP/plan/result"
        if [ "$ACTION" != bounds ]; then ./tests/ffs_grow_plan "$VND" verify; fi
        fsck_ffs -fn "/dev/r${VND}a"
    done
    PM_SELFTEST_FFS_GROW=1 PM_SELFTEST_ASYNC=1 PM_SELFTEST_CONFIRM=1 \
        ./bin/openbsd-partition-manager --device "$VND" --self-test \
        >"tests/out/ffs-grow-gui-$VERSION.log" 2>&1
    grep 'FFS GUI\|SELFTEST PASS' "tests/out/ffs-grow-gui-$VERSION.log"
    ./tests/ffs_grow_plan "$VND" verify
    dumpfs "/dev/r${VND}a" >"tests/out/ffs-grow-dumpfs-$VERSION.log"
    head -12 "tests/out/ffs-grow-dumpfs-$VERSION.log"
    fsck_ffs -fn "/dev/r${VND}a"
    mount -o ro "/dev/${VND}a" "$TMP/mnt"
    MOUNTED=1
    [ "$(sha256 -q "$TMP/mnt/marker")" = "$(cat "$TMP/expected")" ]
    df -k "$TMP/mnt"
    umount "$TMP/mnt"
    MOUNTED=0
    vnconfig -u "$VND"
    VND=""
    rm -f "$TMP/plan/plan" "$TMP/plan/result" "$TMP/plan/started"
    rmdir "$TMP/plan"
    echo "FFS$VERSION REAL GROW PASS"
done
./install-resize-helper.sh --install
echo 'FFS_GROW_VND_E2E PASS; helper installed; sd0/sd1 never written'
