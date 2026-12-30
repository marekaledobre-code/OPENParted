# License and attribution inventory

OPENParted is an independent open-source project for OpenBSD. It is not an official OpenBSD project. The original application code in `src/`, `include/`, `tests/` and its build files is offered under the ISC license in [LICENSE](LICENSE), using `/usr/share/misc/license.template`. The collective copyright line does not replace existing author notices. Keep every upstream notice and license with its corresponding source and binary distribution.

| Component | Origin and license evidence | Distribution note |
| --- | --- | --- |
| OpenBSD base tools (`makefs`, `newfs`, `newfs_msdos`, `growfs`, `disklabel`, `fdisk`, `doas`) | OpenBSD base system, per-file ISC/BSD-style notices | System dependencies; not bundled |
| GTK 3 / GLib | LGPL-2.1-or-later, upstream package licenses | Dynamically linked system packages |
| Cairo | LGPL-2.1-or-later or MPL-1.1 | Dynamically linked system package |
| exfat-fuse 1.4.0 (`mkexfatfs`) | GPL-2.0-or-later; inspect package source and notices for bundled parts | Separate executable |
| hfsutils 3.2.6 (`hformat`) | GPL-2.0-or-later, upstream `COPYING` and source notices | Separate executable |
| hfsprogs 540.1.linux3 (`newfs_hfs`) | Apple Public Source License 2.0; upstream source headers and notices; bundled BlocksRunTime has its own license | Separate executable; retain Apple and BlocksRunTime notices |
| f2fs-tools 1.16.0 (`mkfs.f2fs`) | GPL-2.0-only; selected headers dual-licensed under LGPL-2.1, upstream `COPYING` | Separate executable |
| nilfs-utils 2.2.11 (`mkfs.nilfs2`) | GPL-2.0-only; lib/nilfs under LGPL-2.1, upstream `COPYING` | Separate executable |
| udftools 2.3 (`mkudffs`) | GPL-2.0-or-later, upstream `COPYING` and file notices | Separate executable |
| btrfs-progs 7.1 (`mkfs.btrfs`) | GPL-2.0-only; libbtrfsutil LGPL-2.1-or-later, port README and source notices | Separate executable; image-only port |
| xfsprogs 6.13.0 (`mkfs.xfs`) | GPL-2.0-or-later for formatter, with per-file LGPL and other licenses under upstream `LICENSES/` | Separate executable; inspect linked libfrog and notices |
| FreeBSD 14.3 `newfs` port | FreeBSD source, BSD licenses and per-file notices; includes a CRC32C object from xfsprogs | Preserve FreeBSD and xfsprogs notices |
| NetBSD 10 `newfs` port | NetBSD source, BSD licenses and per-file notices | Preserve NetBSD notices |
| NetBSD 10 `resize_ffs` (`resize_netbsd`) port | Public-domain author notice + NetBSD source headers under `experimental/image-formats/bsd-tools/resize/` | Separate executable; preserve upstream notices |
| NetBSD 10 `fsck_ffs` (`fsck_netbsd`) port | NetBSD 10 `sbin/fsck_ffs`, BSD-3-Clause notices under `experimental/image-formats/bsd-tools/fsck_netbsd/` | Separate executable; preserve UC/NetBSD notices |
| FreeBSD 14.3 `growfs` (`growfs_freebsd`) port | FreeBSD 14.3 `sbin/growfs`, BSD-4-Clause / BSD-3-Clause notices under `experimental/image-formats/bsd-tools/resize/` | Separate executable; preserve UC/FreeBSD notices |
| FreeBSD 14.3 `fsck_ffs` (`fsck_freebsd`) port | FreeBSD 14.3 `sbin/fsck_ffs`, BSD-3-Clause notices under `experimental/image-formats/bsd-tools/fsck_freebsd/` | Separate executable; preserve UC/FreeBSD notices |
| `migrate_bsd_ufs` | Original OPENParted code (ISC), built against FreeBSD 14.3 UFS headers (BSD-3-Clause) | Separate executable; preserve ISC and FreeBSD notices |
| inih r59 (XFS build dependency) | BSD 3-Clause, upstream `LICENSE.txt` | Build dependency |
| userspace-rcu 0.15.2 (XFS build dependency) | LGPL-2.1-or-later library; per-file SPDX tags and `LICENSE.md` | Preserve notices if linked into binary |
| e2fsprogs / ntfs-3g tools, where installed | Separate third-party packages; check their exact installed package license files | Optional external dependencies, not bundled |

The local port scripts and patches are under `experimental/`, together with pinned upstream sources or source links and original author notices. This Git release candidate excludes `build/` and `bin/`. Do not redistribute locally built port binaries without the corresponding upstream sources, patches, author notices, license texts and build instructions. Licenses can differ by file; the table identifies the main program terms and does not supersede file headers.
