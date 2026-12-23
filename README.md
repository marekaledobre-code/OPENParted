# OPENParted 0.4 release candidate

OPENParted is a native C11 GTK3/Cairo partition manager for OpenBSD. It displays MBR, GPT and OpenBSD disklabel layouts, plans changes in a queue, previews the resulting layout, and applies a validated plan to a disk image or a device through a privileged backend. The GUI runs as a regular user.

## Operations and file systems

The interface provides partition creation, deletion, formatting, table initialization, and resize where the selected file system and target support it. It also provides a read-only inspection mode, a demo mode, and image mode. Operations on a physical device require `doas` authorization. Device plans are not atomic across table and file-system steps; partial completion is reported.

Core formatting paths cover OpenBSD FFS and FAT on images and devices. The source also has paths for ext2/3/4, NTFS, exFAT, UDF, HFS, XFS, F2FS, NILFS2, Btrfs, and other BSD file systems through external tools. Availability depends on the corresponding formatter and target type. The experimental ports and their binaries are not included in this source release. Do not infer physical-device support for those formats from their appearance in the UI.

Resize support depends on file-system detection, tool availability and target type. The ext2/3/4 image and `vnd` paths have regression evidence. FFS growth has dedicated tests. FFS, FAT and NTFS shrink and data moving are not established release capabilities. See [RESIZE](docs/RESIZE.md) for the detailed matrix.

## Requirements

Tested build environment: OpenBSD 8.0 amd64, clang, OpenBSD make, pkg-config, GTK 3 and Cairo. The system tools used by the relevant operations include `makefs`, `newfs`, `newfs_msdos`, `growfs`, `disklabel`, `fdisk` and `doas`. A working X display is required for the GUI. Optional format and resize paths need their corresponding external tools.

## Build and run

```sh
cd /path/to/openbsd-partition-manager-deepcode
make
./bin/openbsd-partition-manager --demo
./bin/openbsd-partition-manager --read-only
./bin/openbsd-partition-manager --image /path/to/disposable.img
./bin/openbsd-partition-manager --device sd1
./bin/openbsd-partition-manager
```

The last command discovers disks. Check the selected disk and mounted partitions before applying a plan. `make test` runs the automated suite, including GUI tests that require Xvfb or an X display.

## Installation

The Makefile has no general `install` target. Run the built GUI from this checkout. A device installation needs an administrator to place the matching `pm-device-backend` on a trusted root-owned path, configure a narrow `doas` rule for it, and install the matching read-only `pm-priv-helper` as root:operator mode 2755 on a filesystem that permits setgid. The existing `install-resize-helper.sh` is tied to one historical binary hash and is not a general installation procedure. No tested, reproducible public installation bundle is available yet.

## Verification and limits

The recorded PQI USB test on 2026-11-15 read the physical `sd1` layout and validated a plan against a copied image; it did **not** write to the USB device. Later `vnd` tests used virtual block devices backed by disposable files. The project records no verified end-to-end write on a physical disk for this candidate. See [TESTING](docs/TESTING.md) and [release notes](CHANGELOG.md).

This is a release candidate, not an assurance of data safety. Physical writes, installed `doas` policy and third-party formatter distribution still need release review. A failed operation can leave a partly applied plan. Back up data before any manual device test.

## Licensing

See [LICENSES.md](LICENSES.md). The project's own license grant and redistribution terms for optional ported tools require confirmation before public publication.
