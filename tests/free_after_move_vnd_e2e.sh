#!/bin/sh
# Only a freshly attached private image-backed vnd is written; no device argument.
set -eu
cd /home/jeruba/projects/openbsd-partition-manager-deepcode
[ "$(id -u)" = 0 ] || { echo 'Run through doas' >&2; exit 1; }
unset DOAS_USER
PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin:/usr/local/sbin:/usr/X11R6/bin
export PATH
TMP=$(mktemp -d /tmp/pm-free-after-move.XXXXXXXX)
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
DISPLAY=:216 GTK_THEME=Adwaita PM_PRIV_HELPER=$PWD/bin/pm-priv-helper
export DISPLAY GTK_THEME PM_PRIV_HELPER
if xdpyinfo >/dev/null 2>&1; then echo 'Private DISPLAY occupied' >&2; exit 1; fi
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp >"$TMP/xvfb.log" 2>&1 &
XPID=$!
sleep 1
xdpyinfo >/dev/null
for VERSION in 1 2; do
    for SIDE in right left; do
        IMG="$TMP/ffs-$VERSION-$SIDE.img"
        dd if=/dev/zero of="$IMG" bs=1 count=0 seek=268435456 2>/dev/null
        ./tests/ffs_grow_plan seed "$IMG" "$SIDE"
        for RAW in /dev/rvnd*c; do
            NAME=${RAW##*/r}; NAME=${NAME%c}
            case "$NAME" in vnd[0-9]*) ;; *) continue;; esac
            case "$(vnconfig -l "$NAME")" in *"$NAME: not in use"*)
                vnconfig "$NAME" "$IMG"; VND=$NAME; break;; esac
        done
        [ -n "$VND" ] || { echo 'No unused vnd' >&2; exit 1; }
        case "$(vnconfig -l "$VND")" in *"$IMG"*) ;; *) exit 1;; esac
        disklabel -c "$VND"
        newfs -O "$VERSION" -f 2048 -b 16384 "/dev/r${VND}a"
        mount "/dev/${VND}a" "$TMP/mnt"; MOUNTED=1
        dd if=/dev/urandom of="$TMP/mnt/payload" bs=1048576 count=4 2>/dev/null
        chmod 640 "$TMP/mnt/payload"
        ln "$TMP/mnt/payload" "$TMP/mnt/hardlink"
        ln -s payload "$TMP/mnt/link"
        sha256 -q "$TMP/mnt/payload" >"$TMP/payload.hash"
        stat -f '%p:%u:%g:%m' "$TMP/mnt/payload" >"$TMP/payload.stat"
        umount "$TMP/mnt"; MOUNTED=0
        dd if=/dev/urandom of="/dev/r${VND}b" bs=1048576 count=16 2>/dev/null
        sha256 -q "/dev/r${VND}b" >"$TMP/swap.hash"
        LOG="tests/out/free-after-move-ffs$VERSION-$SIDE"
        disklabel "$VND" >"$LOG-before.label"
        if [ "$SIDE" = left ]; then PM_SELFTEST_MOVE=1; export PM_SELFTEST_MOVE; fi
        PM_SELFTEST_FFS_GROW=1 PM_SELFTEST_ASYNC=1 PM_SELFTEST_CONFIRM=1 \
            ./bin/openbsd-partition-manager --device "$VND" --self-test >"$LOG-gui.log" 2>&1
        unset PM_SELFTEST_MOVE
        grep -E 'FFS GUI|MOVE GUI|SELFTEST PASS' "$LOG-gui.log"
        ./tests/ffs_grow_plan "$VND" verify
        disklabel -c "$VND"
        disklabel "$VND" >"$LOG-after.label"
        dumpfs "/dev/r${VND}a" >"$LOG-dumpfs.log"
        fsck_ffs -fn "/dev/r${VND}a" >"$LOG-fsck.log" 2>&1
        mount -o ro "/dev/${VND}a" "$TMP/mnt"; MOUNTED=1
        [ "$(sha256 -q "$TMP/mnt/payload")" = "$(cat "$TMP/payload.hash")" ]
        [ "$(stat -f '%p:%u:%g:%m' "$TMP/mnt/payload")" = "$(cat "$TMP/payload.stat")" ]
        [ "$(readlink "$TMP/mnt/link")" = payload ]
        [ "$(stat -f %i "$TMP/mnt/payload")" = "$(stat -f %i "$TMP/mnt/hardlink")" ]
        umount "$TMP/mnt"; MOUNTED=0
        [ "$(sha256 -q /dev/r${VND}b)" = "$(cat "$TMP/swap.hash")" ]
        vnconfig -u "$VND"; VND=""
        echo "FFS$VERSION $SIDE FREE SPACE GUI/APPLY/REREAD DATA/FSCK PASS"
    done
done
echo 'FREE_AFTER_MOVE_VND_E2E PASS; sd0/sd1 never written'
