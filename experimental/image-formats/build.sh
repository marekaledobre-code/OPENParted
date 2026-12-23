#!/bin/sh
# OpenBSD 8.0/amd64. Build unprivileged, only for use on private images.
set -eu
cd "$(dirname "$0")/../.."
[ "$(id -u)" != 0 ] && [ "$(machine -a)" = amd64 ] || exit 1
port=$PWD/experimental/image-formats
bin=$PWD/bin
cache=$PWD/build/formats
mkdir -p "$bin" "$cache"
cd "$(mktemp -d "$cache/build.XXXXXXXX")"
while read -r sum name url; do
	src=$cache/$name
	if [ ! -f "$src" ]; then
		curl -fLsS -o "$name" "$url"
		src=$PWD/$name
	fi
	[ "$(sha256 -q "$src")" = "$sum" ] || exit 1
	case $name in
	*.xz) xz -dc "$src" | tar -xf - ;;
	*.tgz) tar -xzf "$src" sbin/mkexfatfs ;;
	*.gz) tar -xzf "$src" ;;
	esac
done < "$port/sources"
patch -p1 < "$port/openbsd.patch"

cat >diskdev_cmds-540.1.linux3/include/byteswap.h <<'EOF'
#include <sys/endian.h>
#define bswap_16 swap16
#define bswap_32 swap32
#define bswap_64 swap64
EOF
(
	cd nilfs-utils-2.2.11/include
	cp ../../diskdev_cmds-540.1.linux3/include/byteswap.h .
	mkdir -p asm linux
	touch linux/fs.h
	echo '#include <sys/ioctl.h>' >linux/ioctl.h
	echo '#define NILFS_SUPER_MAGIC 0x3434' >linux/magic.h
	for i in 8 16 32 64; do
		echo "typedef uint${i}_t __u$i, __le$i, __be$i; typedef int${i}_t __s$i;"
	done >linux/types.h
	cat >asm/byteorder.h <<'EOF'
#define __cpu_to_le32 htole32
#define __cpu_to_le64 htole64
#define __le32_to_cpu letoh32
#define __le64_to_cpu letoh64
EOF
)
(cd hfsutils-3.2.6 && ./configure --disable-tcl --disable-tk && gmake hformat)
(cd udftools-2.3 && ./configure --without-readline --without-libiconv-prefix &&
    gmake -C libudffs && gmake -C mkudffs)
flags="-O2 -I/usr/local/include -Iinclude -L/usr/local/lib"
headers="-DHAVE_STDLIB_H -DHAVE_FCNTL_H -DHAVE_UNISTD_H -DHAVE_SYS_STAT_H
    -DHAVE_SYS_TYPES_H -DHAVE_UUID_UUID_H -DHAVE_SYS_IOCTL_H -DHAVE_STDINT_H
    -DHAVE_STRING_H -include sys/param.h"
(cd diskdev_cmds-540.1.linux3 && cc $flags -fblocks -IBlocksRunTime -DLINUX=1 \
    -DDEBUG_BUILD=0 -DVERSION='"540.1"' newfs_hfs.tproj/*.c -lcrypto -o ../newfs_hfs)
(cd f2fs-tools-1.16.0 && cc $flags $headers -DHAVE_SYS_UTSNAME_H \
    -DF2FS_MAJOR_VERSION=1 -DF2FS_MINOR_VERSION=16 -DHAVE_LIBUUID \
    -DHAVE_GETOPT_H -DHAVE_GETOPT_LONG -DHAVE_SYS_TIME_H -include endian.h \
    -DF2FS_TOOLS_VERSION='"1.16.0"' -DF2FS_TOOLS_DATE='"2023-04-11"' \
    mkfs/*.c lib/*.c -luuid -o ../mkfs.f2fs)
(cd nilfs-utils-2.2.11 && cc $flags $headers -DHAVE_STRINGS_H -DHAVE_TIME_H \
    -DPACKAGE='"nilfs-utils"' -DPACKAGE_VERSION='"2.2.11"' -include ctype.h \
    -include sys/wait.h -include linux/types.h sbin/mkfs/*.c lib/feature.c \
    lib/crc32.c -luuid -o ../mkfs.nilfs2)
if [ ! -x "$bin/mkfs.btrfs" ]; then
	sh "$port/../btrfs-progs-openbsd/build.sh" "$PWD/btrfs"
	cp btrfs/btrfs-progs-v7.1/mkfs.btrfs "$bin/"
fi
cp sbin/mkexfatfs hfsutils-3.2.6/hformat newfs_hfs udftools-2.3/mkudffs/mkudffs \
    mkfs.f2fs mkfs.nilfs2 "$bin/"

