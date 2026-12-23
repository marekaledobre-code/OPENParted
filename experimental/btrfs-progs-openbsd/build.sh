#!/bin/sh
# GPL-2.0-only; experimental image-only OpenBSD btrfs-progs build.
set -eu
port_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${1:?usage: build.sh NEW_EMPTY_BUILD_DIRECTORY}
if [ -e "$build_dir" ]; then
	echo "build directory already exists: $build_dir" >&2
	exit 1
fi
mkdir -p "$build_dir"
case "$build_dir" in
/*) ;;
*) build_dir=$(CDPATH= cd -- "$build_dir" && pwd) ;;
esac
xz -dc "$port_dir/upstream-btrfs-progs-v7.1.tar.xz" | (cd "$build_dir" && tar -xf -)
cd "$build_dir/btrfs-progs-v7.1"
patch -p1 < "$port_dir/openbsd-image-only.patch"
cc -D_BSD_SOURCE -Icompat/openbsd -c compat/openbsd/mntent.c -o compat/openbsd/mntent.o
cc -D_BSD_SOURCE -Icompat/openbsd -c compat/openbsd/sysinfo.c -o compat/openbsd/sysinfo.o
ar rcs compat/openbsd/libpm-compat.a compat/openbsd/mntent.o compat/openbsd/sysinfo.o
cc -D_BSD_SOURCE -Icompat/openbsd compat/openbsd/test_mntent.c compat/openbsd/mntent.c -o compat/openbsd/test_mntent
compat/openbsd/test_mntent
cc -D_BSD_SOURCE -Icompat/openbsd -Dgetmntinfo=pm_test_getmntinfo compat/openbsd/test_mntent_failure.c compat/openbsd/mntent.c -o compat/openbsd/test_mntent_failure
compat/openbsd/test_mntent_failure
cc -D_BSD_SOURCE -Icompat/openbsd -Dgetmntinfo=pm_test_getmntinfo compat/openbsd/test_mntent_vnd.c compat/openbsd/mntent.c -o compat/openbsd/test_mntent_vnd
compat/openbsd/test_mntent_vnd
CPPFLAGS="-I$PWD/compat/openbsd" LDFLAGS='-L/usr/local/lib' LIBS="$PWD/compat/openbsd/libpm-compat.a" ./configure --disable-documentation --disable-backtrace --disable-convert --disable-libudev --disable-python
[ -s Makefile.inc ] || { echo 'configure did not complete' >&2; exit 1; }
gmake -j2 mkfs.btrfs EXTRA_CFLAGS='-Icompat/openbsd -I/usr/local/include -D_BSD_SOURCE -DEUCLEAN=117 -DENODATA=61 -DXATTR_NAME_MAX=255 -DO_NOATIME=0' EXTRA_LDFLAGS='-L/usr/local/lib compat/openbsd/libpm-compat.a'
