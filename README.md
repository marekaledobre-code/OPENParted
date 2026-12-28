# OPENParted 0.5.0

> [!NOTE]
> **Latest development work:** The [`optimize-0.6`](https://github.com/marekaledobre-code/OPENParted/tree/optimize-0.6) branch contains the latest development work and fixes, but it is an experimental version intended for testing.

OPENParted is an independent open-source project for OpenBSD. It is not an official OpenBSD project.

OPENParted is a native C11 GTK3/Cairo partition manager for OpenBSD. It displays MBR, GPT and OpenBSD disklabel layouts, plans changes in a queue, previews the resulting layout, and applies a validated plan to a disk image or a device through a privileged backend. The GUI runs as a regular user.

## What's new in 0.5.0

- English is the default interface language. A persistent EN/PL switch translates menus, dialogs, validation and backend messages, the operation queue, and progress text. Demo and read-only sessions allow live switching without saving the preference.
- Three detection and APPLY performance improvements: successful filesystem probe reads are reused; independent disks are detected with bounded concurrency while results remain ordered; intermediate APPLY geometry checks skip redundant filesystem probes. Final filesystem verification remains complete.
- Fixes include corrected LASTLABEL/PQI regression cases, accurate GROW tool previews for foreign BSD filesystems, and remaining English translations identified in live GUI checks.

## Operations and file systems

The interface provides partition creation, deletion, formatting, table initialization, and resize where the selected file system and target support it. It also provides a read-only inspection mode, a demo mode, and image mode. Operations on a physical device require `doas` authorization. Device plans are not atomic across table and file-system steps; partial completion is reported.

Core formatting paths cover OpenBSD FFS and FAT on images and devices. The source also has paths for ext2/3/4, NTFS, exFAT, UDF, HFS, XFS, F2FS, NILFS2, Btrfs, and other BSD file systems through external tools. Availability depends on the corresponding formatter and target type. The optional port source bundle is in [experimental](experimental/README.md); built binaries are not included. Do not infer physical-device support for those formats from their appearance in the UI.

Resize support depends on file-system detection, tool availability and target type. See [RESIZE](docs/RESIZE.md) for the detailed matrix. The user reports successful physical MOVE and GROW tests for FreeBSD UFS2 and NetBSD FFSv2. These reports describe application-level completion and its built-in post-operation checks; they do not establish that an independent `fsck` was run or passed.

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

The 2026-11-15 PQI rehearsal read physical `sd1` and used a copied image. On 2026-12-23 the user reported physical `sd1` CREATE, DELETE, FORMAT, MOVE (27–29 MB/s), FFS and ext4 SHRINK, ext4 GROW (102 to 150 GiB), and CREATE plus FORMAT of a second OpenBSD disklabel partition. The user later reported successful physical MOVE and GROW for FreeBSD UFS2 and NetBSD FFSv2. These are user-reported results, not independently collected logs. Application-level reread and filesystem checks are distinct from running an independent `fsck`; no independent `fsck` result is claimed here. See [TESTING](docs/TESTING.md), [installation](docs/INSTALL.md), and [release notes](CHANGELOG.md).

A failed operation can leave a partly applied plan. Back up data before any manual device test.

## Licensing

See [LICENSES.md](LICENSES.md). Original OPENParted code is ISC licensed. Ported tools retain their own licenses, author notices and source obligations. OPENParted is independent of the OpenBSD project.

## Author and Maintainer

**Marek Zakrzewski** — Founder and maintainer of OPENParted.

GitHub: [@marekaledobre-code](https://github.com/marekaledobre-code)
## Screenshots
<img width="1200" height="777" alt="OPENParted-0 5 0-ENa" src="https://github.com/user-attachments/assets/a387b76b-97ee-4d23-a619-493603883e9b" />

<img width="1200" height="777" alt="OPENParted-GPT-FFS" src="https://github.com/user-attachments/assets/f3389b45-fe9f-40b0-a30b-d20df43e6698" />
<img width="1200" height="777" alt="OPENParted-ext4-SHRINK" src="https://github.com/user-attachments/assets/45bec4bc-d455-402f-88d7-66e24c3d62c5" />
