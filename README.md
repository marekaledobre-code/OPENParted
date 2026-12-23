# OPENParted 0.4 release candidate

OPENParted is an independent open-source project for OpenBSD. It is not an official OpenBSD project.

OPENParted is a native C11 GTK3/Cairo partition manager for OpenBSD. It displays MBR, GPT and OpenBSD disklabel layouts, plans changes in a queue, previews the resulting layout, and applies a validated plan to a disk image or a device through a privileged backend. The GUI runs as a regular user.

## Operations and file systems

The interface provides partition creation, deletion, formatting, table initialization, and resize where the selected file system and target support it. It also provides a read-only inspection mode, a demo mode, and image mode. Operations on a physical device require `doas` authorization. Device plans are not atomic across table and file-system steps; partial completion is reported.

Core formatting paths cover OpenBSD FFS and FAT on images and devices. The source also has paths for ext2/3/4, NTFS, exFAT, UDF, HFS, XFS, F2FS, NILFS2, Btrfs, and other BSD file systems through external tools. Availability depends on the corresponding formatter and target type. The optional port source bundle is in [experimental](experimental/README.md); built binaries are not included. Do not infer physical-device support for those formats from their appearance in the UI.

Resize support depends on file-system detection, tool availability and target type. The ext2/3/4 image and `vnd` paths have regression evidence. FFS growth has dedicated tests. The user reports a physical FFS shrink and MOVE test on 2026-12-23; other file-system and target combinations are not established by that report. See [RESIZE](docs/RESIZE.md) for the detailed matrix.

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

The Makefile has no general `install` target. Follow the [OpenBSD installation guide](docs/INSTALL.md) for executable placement, optional formatters and a narrow `doas` rule. The historical `install-resize-helper.sh` pins one binary hash and is not a general installer.

## Verification and limits

The 2026-11-15 PQI rehearsal read physical `sd1` and used a copied image. On 2026-12-23 the user personally reported physical `sd1` CREATE, DELETE, FORMAT, MOVE (27–29 MB/s), FFS and ext4 SHRINK, ext4 GROW (102 to 150 GiB), and CREATE plus FORMAT of a second OpenBSD disklabel partition. These are user-reported tests; no independent raw log is included. Other format and target combinations have not been physically verified by this report. See [TESTING](docs/TESTING.md), [installation](docs/INSTALL.md), and [release notes](CHANGELOG.md).

This is a release candidate, not an assurance of data safety. Physical writes, installed `doas` policy and third-party formatter distribution still need release review. A failed operation can leave a partly applied plan. Back up data before any manual device test.

## Licensing

See [LICENSES.md](LICENSES.md). Original OPENParted code is ISC licensed. Ported tools retain their own licenses, author notices and source obligations. OPENParted is independent of the OpenBSD project.

## Author and Maintainer

**Marek Zakrzewski** — Founder and maintainer of OPENParted.

GitHub: [@marekaledobre-code](https://github.com/marekaledobre-code)
## Screenshots
<img width="1200" height="777" alt="OPENParted-GPT-FFS" src="https://github.com/user-attachments/assets/f3389b45-fe9f-40b0-a30b-d20df43e6698" />
<img width="1200" height="777" alt="OPENParted-ext4-SHRINK" src="https://github.com/user-attachments/assets/45bec4bc-d455-402f-88d7-66e24c3d62c5" />
