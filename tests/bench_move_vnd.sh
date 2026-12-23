#!/bin/sh
# Private image-backed vnd only; no physical disk device is opened.
set -eu
cd /home/jeruba/projects/openbsd-partition-manager-deepcode
[ "$(id -u)" = 0 ] || { echo 'Run through doas' >&2; exit 1; }
[ -x tests/bench_move_vnd ] || { echo 'Build tests/bench_move_vnd first' >&2; exit 1; }
PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH
IMG=$(mktemp tests/out/move-vnd-image.XXXXXXXX)
VND=""
cleanup() {
    if [ -n "$VND" ]; then
        case "$(vnconfig -l "$VND")" in
            *"$IMG"*) vnconfig -u "$VND" || return 1 ;;
            *) echo 'vnd mapping changed; leaving it untouched' >&2; return 1 ;;
        esac
    fi
    rm -f "$IMG"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
# Fixed-size private backing image. Data are seeded by the benchmark binary.
dd if=/dev/zero of="$IMG" bs=1 count=0 seek=402653184 2>/dev/null
for RAW in /dev/rvnd*c; do
    NAME=${RAW##*/r}; NAME=${NAME%c}
    case "$NAME" in vnd[0-9]*) ;; *) continue ;; esac
    STATE=$(vnconfig -l "$NAME") || continue
    case "$STATE" in
        *"$NAME: not in use"*)
            vnconfig "$NAME" "$PWD/$IMG"
            VND=$NAME
            break ;;
    esac
done
[ -n "$VND" ] || { echo 'No unused vnd; no device written' >&2; exit 1; }
case "$(vnconfig -l "$VND")" in
    *"$PWD/$IMG"*) ;;
    *) echo 'Private vnd mapping not verified' >&2; exit 1 ;;
esac
printf 'Benchmark device: %s backed by %s\n' "$VND" "$IMG"
./tests/bench_move_vnd "/dev/r${VND}c"
echo 'MOVE_VND_BENCH PASS; only private vnd was opened'
