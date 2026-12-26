#!/bin/sh
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)"
TOOLS="$ROOT/experimental/image-formats/bsd-tools"
BUILD="$ROOT/build/formats"
OUT="$ROOT/bin"

mkdir -p "$BUILD" "$OUT"
if [ ! -d "$BUILD/NetBSD" ]; then
	tar -xzf "$ROOT/experimental/image-formats/NetBSD.tar.gz" -C "$BUILD"
fi
if [ ! -d "$BUILD/FreeBSD" ]; then
	tar -xzf "$ROOT/experimental/image-formats/FreeBSD.tar.gz" -C "$BUILD"
fi

echo "Building resize_netbsd..."
cc -O2 -I"$TOOLS/resize" -I"$BUILD/NetBSD" \
	-include "$TOOLS/resize/nb_compat.h" \
	"$TOOLS/resize/netbsd_resize_ffs.c" \
	"$TOOLS/resize/nb_stub.c" \
	-o "$OUT/resize_netbsd"

echo "Building growfs_freebsd..."
cc -O2 -I"$TOOLS/resize" -I"$BUILD/FreeBSD" \
	-include "$TOOLS/resize/fb_compat.h" \
	-DUFS_MAXNAMLEN=255 \
	"$TOOLS/resize/freebsd_growfs.c" \
	"$TOOLS/resize/fb_crc.c" \
	"$BUILD/FreeBSD/ffs_subr.c" \
	"$BUILD/FreeBSD/sblock.c" \
	"$TOOLS/fsck_freebsd/ffs_tables.c" \
	-o "$OUT/growfs_freebsd"

echo "Building fsck_netbsd..."
cc -O2 -I"$TOOLS/fsck_netbsd/compat_inc" -I"$TOOLS/fsck_netbsd" -I"$BUILD/NetBSD" \
	-include "$TOOLS/fsck_netbsd/nb_fsck_compat.h" \
	-DNO_APPLE_UFS \
	"$TOOLS/fsck_netbsd/main.c" \
	"$TOOLS/fsck_netbsd/setup.c" \
	"$TOOLS/fsck_netbsd/pass1.c" \
	"$TOOLS/fsck_netbsd/pass1b.c" \
	"$TOOLS/fsck_netbsd/pass2.c" \
	"$TOOLS/fsck_netbsd/pass3.c" \
	"$TOOLS/fsck_netbsd/pass4.c" \
	"$TOOLS/fsck_netbsd/pass5.c" \
	"$TOOLS/fsck_netbsd/pass6.c" \
	"$TOOLS/fsck_netbsd/dir.c" \
	"$TOOLS/fsck_netbsd/inode.c" \
	"$TOOLS/fsck_netbsd/utilities.c" \
	"$TOOLS/fsck_netbsd/fsutil.c" \
	"$TOOLS/fsck_netbsd/ffs_subr.c" \
	"$TOOLS/fsck_netbsd/ffs_tables.c" \
	"$TOOLS/fsck_netbsd/nb_fsck_stub.c" \
	"$TOOLS/resize/nb_stub.c" \
	-o "$OUT/fsck_netbsd"

echo "Building fsck_freebsd..."
cc -O2 -I"$TOOLS/fsck_freebsd/compat_inc" -I"$TOOLS/fsck_freebsd" -I"$BUILD/FreeBSD" \
	-include "$TOOLS/fsck_freebsd/fb_fsck_compat.h" \
	"$TOOLS/fsck_freebsd/main.c" \
	"$TOOLS/fsck_freebsd/setup.c" \
	"$TOOLS/fsck_freebsd/pass1.c" \
	"$TOOLS/fsck_freebsd/pass1b.c" \
	"$TOOLS/fsck_freebsd/pass2.c" \
	"$TOOLS/fsck_freebsd/pass3.c" \
	"$TOOLS/fsck_freebsd/pass4.c" \
	"$TOOLS/fsck_freebsd/pass5.c" \
	"$TOOLS/fsck_freebsd/dir.c" \
	"$TOOLS/fsck_freebsd/ea.c" \
	"$TOOLS/fsck_freebsd/inode.c" \
	"$TOOLS/fsck_freebsd/utilities.c" \
	"$TOOLS/fsck_freebsd/fsutil.c" \
	"$TOOLS/fsck_freebsd/globs.c" \
	"$TOOLS/fsck_freebsd/ffs_tables.c" \
	"$TOOLS/fsck_freebsd/fb_fsck_stub.c" \
	"$TOOLS/resize/fb_crc.c" \
	"$BUILD/FreeBSD/ffs_subr.c" \
	"$BUILD/FreeBSD/sblock.c" \
	"$BUILD/FreeBSD/cgroup.c" \
	"$BUILD/FreeBSD/block.c" \
	-o "$OUT/fsck_freebsd"

echo "Building migrate_bsd_ufs..."
cc -O2 -std=c11 -Wall -Wextra -Werror \
	-I"$BUILD/FreeBSD" \
	"$TOOLS/migrate_bsd_ufs.c" \
	-o "$OUT/migrate_bsd_ufs"

echo "All BSD tools built successfully."
