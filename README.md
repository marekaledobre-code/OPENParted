# OPENParted 0.6.2
A native graphical partition manager for OpenBSD, designed for real-world disk management across multiple operating systems and filesystems.
## What's new in v0.6.2
This release marks a major milestone in OPENParted development:

- **Grow left** — expand supported partitions using free space before the partition through an integrated MOVE + GROW operation.
- **FreeBSD UFS1/UFS2 hardening** — filesystem validation before GPT modifications.
- **Live operation progress** — real percentages, transfer speeds, elapsed time and operation stages where available.
- **Improved graphical interface** — movable dialogs and intuitive resize direction controls.
- **Physical disk verification** — successful FreeBSD UFS2, OpenBSD FFS and NTFS resize operations on real hardware.
- **Extended regression tests** — improved filesystem and partition geometry validation.

**[View OPENParted v0.6.2 release notes and download source code](https://github.com/marekaledobre-code/OPENParted/releases/tag/v0.6.2)**

---

> [!NOTE]
> **Latest development work:** The [`optimize-0.6`](https://github.com/marekaledobre-code/OPENParted/tree/optimize-0.6) branch contains the latest development work and fixes, but it is an experimental version intended for testing.

> [!NOTE]
> **Experimental project:** OPENParted is an independent, experimental open-source partition manager for OpenBSD. Always keep verified backups on a separate medium before modifying physical disks. Ongoing development work continues on [`optimize-0.6`](https://github.com/marekaledobre-code/OPENParted/tree/optimize-0.6).

OPENParted is an independent open-source project for OpenBSD. It is not an official OpenBSD project.

OPENParted is a native C11 GTK3/Cairo partition manager for OpenBSD. It displays MBR, GPT and OpenBSD disklabel layouts, plans changes in a queue, previews the resulting layout, and applies a validated plan to a disk image or a device through a privileged backend. The GUI runs as a regular user.

## What's new in 0.6.2

- **FreeBSD UFS1/UFS2 GROW hardening & pre-GPT validation**: protected `csum` table relocation in `growfs_freebsd` against crossing cylinder-group boundaries (`check_csum_bounds()`, keeping full superblock validation intact) and added pre-GPT read-only UFS validation (`growfs_freebsd -N` via `pm_external_grow_check()`) so invalid superblocks or CG overflows are rejected before touching GPT. Added `tests/test_freebsd_grow.c` (`freebsd-grow-test` in `make test`).
- **RESIZE LEFT in Manager mode & clear Resize controls**: fixed `RESIZE LEFT` execution in Manager mode (via existing `MOVE + GROW`), replaced invisible GTK checkboxes with explicit `[ Resize right ]` / `[ Grow left ]` buttons and an `[ON]` / `[OFF]` filesystem-grow toggle, and refreshed size limits and `+` availability immediately on toggle.
- **Movable dialogs under FVWM3 / SSH X11**: attached a unified draggable titlebar (`⋮⋮` grip) to `doas` auth, progress, Operations queue, confirmation, Resize/Move, Create/Format, and result/error dialogs while keeping modality and write-time close protection.
- **Accurate MOVE / SHRINK / GROW / RESIZE LEFT progress reporting**: emits `PMHEARTBEAT` at tool start (`0s`) and every 5 seconds (including during active subprocess output) across `device.c` and `image.c`; displays real stage, elapsed time, and real percentage/speed only when measured (`PMMOVE`, `PMFORMAT`, `PMHEARTBEAT`), including `RESIZE LEFT` stage 1/2 (`MOVE`) and stage 2/2 (`GROW`), without fake percentages or ETA.

## What's new in 0.6.1

- **GUI stability update**: fixed GUI freezing after successful disk operations and improved modal dialog and operation queue handling. Verified on a physical disk under FVWM3 via SSH X11 forwarding.

## What's new in 0.6.0

- **RESIZE LEFT (single-APPLY `MOVE + GROW`)**: shift a partition start left into adjacent free space and grow the filesystem in one queued operation and one `APPLY`, with EN/PL GUI previews and stage reporting.
- **NetBSD FFSv1 native SHRINK**: in-place shrinking via ported `resize_netbsd` with pre-check, relocation, post-shrink integrity/size verification, and partition boundary shrink. Fixed 4096 B sector size handling, partial cylinder-group geometry, and legacy superblock field sync in `resize_netbsd`.
- **NetBSD FFSv2, FreeBSD UFS1, and FreeBSD UFS2 offline SHRINK**: single `RESIZE` + `APPLY` safe offline migration (`fsck` source → workspace space check → O(1) sparse target `newfs` → data & metadata migration via `migrate_bsd_ufs` → independent ported `fsck` + full SHA-256/metadata/hardlink/symlink/flags/timestamps/birthtime/extattr/ACL verification → verified write skipping empty CG tails → post-write `fsck` → partition shrink). Fail-closed on dirty filesystems, snapshots, WAPBL/SU+J/gjournal journals, quotas, indexed directories, or unsupported flags.
- **Ported BSD `fsck` tools and migration engine**: upstream NetBSD 10 `fsck_ffs` (`fsck_netbsd`) and FreeBSD 14.3 `fsck_ffs` (`fsck_freebsd`) ported with `-O <byte_offset>` support, plus `migrate_bsd_ufs` and reproducible build script `experimental/image-formats/build-bsd-tools.sh` (all sources and upstream license notices tracked in Git).
- **FreeBSD formatter and 4096 B sector fixes**: corrected FreeBSD UFS1/UFS2 `maxblkspercg` default (preventing excessive CG counts and `ENOSPC` on large partitions), added O(1) sparse formatting mode to `newfs_netbsd`/`newfs_freebsd`, improved `run_tool` tail error reporting, and verified 512 B and 4096 B sector layouts.
- **Large sparse image tests up to 2 TiB**: verified O(1) sparse multi-CG shrinking up to 2 TiB → 1 TiB for NetBSD FFSv2 and FreeBSD UFS2, and 1 TiB → 512 GiB for FreeBSD UFS1, plus 100 GiB FreeBSD UFS1/UFS2 formatting and GROW.
- **Physical-device improvements**: accurate EN/PL diagnostics when `/usr/local/sbin/openparted` tools are missing or a filesystem signature is unconfirmed, aligned `ffs_size <= size` confirmation in `pm-priv-helper` client, 4096 B sector-aligned bounce reads in `migrate_bsd_ufs` for OpenBSD raw character devices (`/dev/rsd*`), and a workspace directory selector for offline BSD SHRINK in device mode.
- **OpenBSD FFS SHRINK hardening & recovery (with contributions from Graham Perrin, PR #2)**:
  - Reports uncertain/partial states cleanly on partition-table write failure (`PM_FFS_STAGE_TABLE_WRITING`, PR #2 by Graham Perrin), `newfs` failure (`PM_FFS_STAGE_NEWFS_STARTED`), and `restore` failure (`PM_FFS_STAGE_RESTORE_STARTED`), with complete EN/PL translations and `partial=1` reporting without fake automatic rollback.
  - Enforces a persistent backup directory policy outside `/tmp`, `/var/tmp` (a symlink to `../tmp` on OpenBSD 8.0, wiped at boot by `/etc/rc` and pruned by `/etc/daily`), symlinks resolving into temporary directories, volatile/read-only filesystems, and the target filesystem itself; closes backup-directory symlink-swap TOCTOU with a pinned `O_NOFOLLOW | O_DIRECTORY` descriptor and `mkdirat(2)`, prefers a separate physical disk, and removes silent fallback to `/var/tmp`.
  - Preserves original symlink `atime`/`mtime` via `utimensat(AT_SYMLINK_NOFOLLOW)` after `/sbin/restore -r`, maps live kernel mount points from `getmntinfo(3)` onto partitions in the GUI, avoids auto-killing modifying tools on silent output, and hardens `tests/audit_source.sh` with comment stripping and compiled-object `nm` checks.

## Operations and file systems

The interface provides partition creation, deletion, formatting, table initialization, and resize (GROW, SHRINK, and RESIZE LEFT) where the selected file system and target support it. It also provides a read-only inspection mode, a demo mode, and image mode. Operations on a physical device require `doas` authorization. Device plans are not atomic across table and file-system steps; partial completion is reported, and offline BSD SHRINK preserves the verified target image path for recovery if the final device write fails.

Core formatting paths cover OpenBSD FFS and FAT on images and devices. The source also includes paths for ext2/3/4, NTFS, exFAT, UDF, HFS, XFS, F2FS, NILFS2, Btrfs, NetBSD FFSv1/FFSv2, and FreeBSD UFS1/UFS2 through external tools. Availability depends on the corresponding tool and target type. Optional port sources, patches, and build scripts are under `experimental/image-formats/`; built binaries are not included in Git.

Resize support depends on file-system detection, trusted tool availability, and target type. See [RESIZE](docs/RESIZE.md) for details.

## Requirements

Tested build environment: OpenBSD 8.0 amd64, clang, OpenBSD make, pkg-config, GTK 3 and Cairo. The system tools used by the relevant operations include `makefs`, `newfs`, `newfs_msdos`, `growfs`, `disklabel`, `fdisk` and `doas`. A working X display is required for the GUI. Optional format, `fsck`, grow, and shrink paths require their corresponding external tools.

## Build and run

```sh
cd /path/to/openbsd-partition-manager-deepcode
make
sh experimental/image-formats/build-ports.sh
sh experimental/image-formats/build-bsd-tools.sh
./bin/openbsd-partition-manager --demo
./bin/openbsd-partition-manager --read-only
./bin/openbsd-partition-manager --image /path/to/disposable.img
./bin/openbsd-partition-manager --device sd1
./bin/openbsd-partition-manager
```

The last command discovers disks. Check the selected disk and mounted partitions before applying a plan. `make test` runs the automated suite, including GUI tests that require Xvfb or an X display (`make bsd-shrink-test` exercises FFSv1, FFSv2, UFS1, and UFS2 SHRINK/GROW).

## Installation

The Makefile has no general `install` target. Follow the [OpenBSD installation guide](docs/INSTALL.md) for executable placement, optional formatters/BSD shrink tools in `/usr/local/sbin/openparted/` (`root:wheel`, `0755`), `pm-priv-helper` (`root:operator`, `2755`), and a narrow `doas` rule. The historical `install-resize-helper.sh` pins one binary hash and is not a general installer.

## Verification and limits

- **Automated image & regression tests**: verified on OpenBSD 8.0 amd64 for 512 B and 4096 B sectors, including SHA-256 and metadata verification, ported `fsck_netbsd`/`fsck_freebsd` checks, multi-CG and sparse images up to 2 TiB, error/interruption paths, and EN/PL GUI tests.
- **OpenBSD FFS1/FFS2 live `vnd` E2E (`tests/ffs_shrink_vnd_e2e.sh`)**: portable `vnd`-only test script with safety self-test (`--check-only`); user-reported live `doas` run on OpenBSD 8.0 amd64 passed for both FFS1 and FFS2 (`SHRINK` + subsequent `GROW`).
- **Sanitizer & audit verification**: verified with Clang UBSan (`-fsanitize=undefined -fsanitize-minimal-runtime -fno-sanitize-recover=all`), OpenBSD `MALLOC_OPTIONS=CFJGS`, `-Werror`, and 123 static + binary `nm` checks in `tests/audit_source.sh`.
- **User-reported hardware tests on physical `sd1`**:
  - 2027-01-01 (`0.6.2`, physical ADATA `sd1` on OpenBSD 8.0, GUI under FreeBSD/FVWM3 via SSH X11): operator-verified pre-write rejection of invalid `GROW` on `GPT6`, `SHRINK` and `GROW` on `GPT8` (FreeBSD UFS2), `RESIZE LEFT` on `GPT8` (`44.5 → 54.1 GiB`), `SHRINK` on `sd1a` (`24.7 → 10.4 GiB`), `GROW` on `sd1a` (to `15.1 GiB`), `CREATE`, `DELETE`, `FORMAT`, NTFS `CREATE`/`FORMAT`/`GROW` on `GPT8` to `55.5 GiB` (with live `ntfsresize` progress reporting), and movable dialogs under FreeBSD/FVWM3.
  - 2026-12-26 (`develop-0.6`): NetBSD FFSv2 SHRINK `39.3 → 29.8 GiB`, FreeBSD UFS2 SHRINK `54.1 → 39.8 GiB`, and FreeBSD UFS2 follow-up GROW to `44.5 GiB` — all completed positively according to OPENParted's built-in verification. No separate external `fsck` on the physical disk is claimed here.
  - Earlier (0.4 / 0.5.0): physical `sd1` CREATE, DELETE, FORMAT, MOVE (27–29 MB/s), FFS and ext4 SHRINK, ext4 GROW (102 → 150 GiB), second OpenBSD disklabel CREATE/FORMAT, and MOVE/GROW for FreeBSD UFS2 and NetBSD FFSv2 (user-reported application-level completion; no independent `fsck` claimed).

See [TESTING](docs/TESTING.md), [installation](docs/INSTALL.md), and [release notes](CHANGELOG.md). A failed device operation can leave a partly applied plan. Back up data before any manual device test.

## Licensing

See [LICENSES.md](LICENSES.md). Original OPENParted code is ISC licensed. Ported tools retain their own licenses, author notices and source obligations. OPENParted is independent of the OpenBSD project.

## Author and Maintainer

**Marek Zakrzewski** — Founder and maintainer of OPENParted.

GitHub: [@marekaledobre-code](https://github.com/marekaledobre-code)
## Screenshots
<img width="1200" height="777" alt="OPENParted-0 5 0-ENa" src="https://github.com/user-attachments/assets/a387b76b-97ee-4d23-a619-493603883e9b" />

<img width="1200" height="777" alt="OPENParted-GPT-FFS" src="https://github.com/user-attachments/assets/f3389b45-fe9f-40b0-a30b-d20df43e6698" />
<img width="1200" height="777" alt="OPENParted-ext4-SHRINK" src="https://github.com/user-attachments/assets/45bec4bc-d455-402f-88d7-66e24c3d62c5" />
