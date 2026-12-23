# Optional formatter source bundle for OpenBSD 8.0 amd64

This directory contains OPENParted's port patches and build recipes, the
exact Btrfs upstream source archive, and the small FreeBSD/NetBSD source
snapshots used by the local ports. Other upstream sources are fetched at
the pinned versions and SHA-256 values in `image-formats/sources` and
`image-formats/port-sources`. Their original license files and author
headers are in those upstream archives; they remain under their original
terms. OPENParted's ISC license does not relicense them.

## Source inventory

| Program or build input | Version and source | Local modification |
| --- | --- | --- |
| `mkfs.btrfs` | btrfs-progs 7.1, bundled `btrfs-progs-openbsd/upstream-btrfs-progs-v7.1.tar.xz`, SHA-256 `d1f55cc2971398c9142eaa79d203e63d586a3b4b867f956664a1d68322cd4e34`; [upstream archive](https://www.kernel.org/pub/linux/kernel/people/kdave/btrfs-progs/btrfs-progs-v7.1.tar.xz) | `btrfs-progs-openbsd/openbsd-image-only.patch`, `build.sh` |
| `hformat` | hfsutils 3.2.6, Debian source URL and SHA-256 in `image-formats/sources` | `image-formats/openbsd.patch` |
| `newfs_hfs` | hfsprogs 540.1.linux3, Debian source URL and SHA-256 in `sources`; Apple [APSL 2.0](https://opensource.apple.com/apsl/) | `image-formats/openbsd.patch`, generated compatibility header in `build.sh` |
| `mkfs.f2fs` | f2fs-tools 1.16.0, Debian source URL and SHA-256 in `sources` | `openbsd.patch`, `build.sh` |
| `mkfs.nilfs2` | nilfs-utils 2.2.11, Debian source URL and SHA-256 in `sources` | `openbsd.patch`, `build.sh` |
| `mkudffs` | udftools 2.3, Debian source URL and SHA-256 in `sources` | `openbsd.patch`, `build.sh` |
| `mkexfatfs` | OpenBSD exfat-fuse 1.4.0 package URL and SHA-256 in `sources`; corresponding [exfat-utils 1.4.0 source](https://github.com/relan/exfat/releases/download/v1.4.0/exfat-utils-1.4.0.tar.gz) | The recipe extracts the signed-package executable; it does not compile this formatter |
| `newfs_freebsd` | bundled `image-formats/FreeBSD.tar.gz`, SHA-256 in `port-sources`; extracted from FreeBSD releng/14.3 | Snapshot contains `image.c` and `build`; original source headers retained |
| `newfs_netbsd` | bundled `image-formats/NetBSD.tar.gz`, SHA-256 in `port-sources`; extracted from NetBSD netbsd-10 | Snapshot contains `image.c` and `build`; original source headers retained |
| `mkfs.xfs` | xfsprogs 6.13.0, Debian source path and SHA-256 in `port-sources` | `image-formats/xfs.patch`, `openbsd.c`, `openbsd.h`, `build-ob` |
| XFS build inputs | userspace-rcu 0.15.2 and inih r59, Debian source paths and SHA-256 in `port-sources` | Built privately by `build-ports.sh` |

For entries in `port-sources` with a relative path, prepend
`https://deb.debian.org/debian/pool/main/`. Each source archive includes
its own notices; inspect individual file headers as well as COPYING and
LICENSES directories. `image-formats/README.md` and
`btrfs-progs-openbsd/README.md` record scope, tool requirements and
limitations. See the repository's `LICENSES.md` for the license inventory.
The FreeBSD and NetBSD snapshots are pinned by their bundled bytes and
SHA-256, not by an upstream commit hash.

## Rebuild on OpenBSD

Use OpenBSD 8.0 amd64 with `cc`, `gmake`, `curl`, `patch`, `xz`,
`bzip2`, Python 3, `libuuid`, `libcrypto`, and the Btrfs dependencies
(`blkid`, zlib, lzo2, zstd). Work as an ordinary user in the canonical
checkout; the scripts create private subdirectories under `build/formats`.
They verify the pinned archive hashes before unpacking.

```sh
cd /path/to/openbsd-partition-manager-deepcode
sh experimental/image-formats/build.sh
sh experimental/image-formats/build-ports.sh
make all
```

The first script builds Btrfs, HFS, HFS+, F2FS, NILFS2 and UDF and extracts
the pinned OpenBSD exFAT package executable. The second builds XFS and the
FreeBSD/NetBSD newfs ports. Outputs go to ignored `bin/`. Neither script
installs anything or authorizes device writes. For root-owned device
formatter placement and `doas`, see `docs/INSTALL.md`.

Keep the upstream source archives, original license files, author notices,
local patches and these build scripts with any redistributed binaries.
The public source bundle permits rebuilding the ports; it does not by
itself establish that every formatter works on every physical device.
