#!/bin/sh
# Build the image-only BSD and XFS programs, never install as root.
set -eu
cd "$(dirname "$0")/../.."
[ "$(id -u)" != 0 ] && [ "$(machine -a)" = amd64 ] || exit 1
port=$PWD/experimental/image-formats
bin=$PWD/bin
cache=$PWD/build/formats
mkdir -p "$bin" "$cache"
cd "$(mktemp -d "$cache/ports.XXXXXXXX")"
while read -r sum name url; do
	src=$cache/$name
	if [ "$url" = - ]; then
		src=$port/$name
	elif [ ! -f "$src" ]; then
		curl -fLsS -o "$name" "https://deb.debian.org/debian/pool/main/$url"
		src=$PWD/$name
	fi
	[ "$(sha256 -q "$src")" = "$sum" ] || exit 1
	case $name in
	*.xz) xz -dc "$src" | tar -xf - ;;
	*.bz2) bzip2 -dc "$src" | tar -xf - ;;
	*.gz) tar -xzf "$src" ;;
	esac
done < "$port/port-sources"
(
	cd NetBSD
	sed -n '715,750p;921,1062p' setup.c >compare.inc
	sh build
)
(cd inih-r59 && cc -O2 -c ini.c && ar crs libinih.a ini.o)
prefix=$PWD/xdeps
(
	cd userspace-rcu-0.15.2
	./configure --prefix="$prefix" --disable-shared
	gmake -j2 -C src
	gmake -C src install
	gmake -C include install
)
(
	cd xfsprogs-6.13.0
	patch -p1 < "$port/xfs.patch"
	cp "$port/openbsd.h" include/
	cp "$port/openbsd.c" libfrog/
	mkdir -p include/xfs
	for h in include/*.h libxfs/*.h; do
		[ -e "include/xfs/${h##*/}" ] || ln -s "../../$h" "include/xfs/${h##*/}"
	done
	sh "$port/build-ob" libfrog/gen_crc32table.c
	cc libfrog/gen_crc32table.o -o gencrc
	./gencrc >libfrog/crc32table.h
	printf '%s\n' mkfs/*.c libxfs/*.c libfrog/*.c libxcmd/*.c |
	    grep -vE '/(linux|paths|gen_crc32table)\.c$' >objects
	xargs -n1 -P2 sh "$port/build-ob" <objects
	cc -Wl,--gc-sections -o ../mkfs.xfs $(sed 's/\.c$/.o/' objects) \
	    -L../xdeps/lib -L../inih-r59 -L/usr/local/lib -lurcu -lurcu-common \
	    -linih -luuid -lpthread -lm
)
(cd FreeBSD && sh build)
cp newfs_freebsd newfs_netbsd mkfs.xfs "$bin/"

