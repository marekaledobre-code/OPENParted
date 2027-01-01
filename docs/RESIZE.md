# RESIZE, MOVE, GROW, SHRINK, and RESIZE LEFT (0.6.2)

*Polish version: [RESIZE.pl.md](RESIZE.pl.md)*

This document describes the currently implemented resize and move behavior in OPENParted `0.6.2` on OpenBSD 8.0 amd64, including execution order, verification, recovery rules, and known limitations. Statements below reflect implemented code and executed tests; untested hardware paths are explicitly marked as such.

## 1. Capability Matrix

| Target / Filesystem | SHRINK | GROW (boundaries + FS) | MOVE / RESIZE LEFT | Mechanism & Notes |
| --- | --- | --- | --- | --- |
| **ext2 / ext3 / ext4** (4 KiB block, internal journal, no encrypt/meta_bg) | **Native in-place** (`e2fsck -fn` → `resize2fs` → `e2fsck -fn` → shrink bounds) | **Yes** (bounds → `e2fsck -fn` → `resize2fs` → `e2fsck -fn`) | **Yes** (`MOVE` + `RESIZE LEFT` in single APPLY) | Requires trusted `/usr/local/sbin/e2fsck` and `/usr/local/sbin/resize2fs`. |
| **NTFS** (confirmed BPB) | **Native in-place** (`ntfsresize -n` → `ntfsresize` → boot verification → shrink bounds) | **Yes** (bounds → `ntfsresize` → boot verification) | **Yes** (`MOVE` + `RESIZE LEFT`) | Requires trusted `/usr/local/sbin/ntfsresize`; unconfirmed `NTFS?` is refused. |
| **FAT16 / FAT32** | **Native in-place** (built-in cluster/FAT check; refuses if occupied clusters lie past target) | **Yes** (built-in FAT resize + BPB update) | **Yes** (`MOVE` + `RESIZE LEFT`) | FAT12 shrink is refused. |
| **NetBSD FFSv1** (`ffsv1`) | **Native in-place** (`resize_netbsd` + `pm_ffsv1_check_fd` before/after) | **Yes** (`resize_netbsd`) | **Yes** (`MOVE` + `RESIZE LEFT`) | Native tool ported to OpenBSD (`/usr/local/sbin/openparted/resize_netbsd`). |
| **NetBSD FFSv2** (`ffsv2`) | **Offline migration** (`migrate_bsd_ufs` + `newfs_netbsd` + `fsck_netbsd`) | **Yes** (`resize_netbsd`) | **Yes** (`MOVE` + `RESIZE LEFT`) | Creates smaller verified target image before touching source; verifies SHA-256, metadata, extattr/ACL, and `fsck_netbsd`. |
| **FreeBSD UFS1 / UFS2** (`ufs1`, `ufs2`) | **Offline migration** (`migrate_bsd_ufs` + `newfs_freebsd` + `fsck_freebsd`) | **Yes** (`growfs_freebsd` with pre-GPT `-N` check and CG `csum` guard) | **Yes** (`MOVE` + `RESIZE LEFT`) | Same offline migration pipeline with `fsck_freebsd`; supports 512 B and 4096 B sectors. |
| **OpenBSD FFS** (`ffs` on device disklabel `a-p`) | **Backup / recreate** (`dump` → `newfs` → `restore`, device mode only) | **Yes** (`growfs` on unmounted device disklabel) | **MOVE** on disklabel; **RESIZE LEFT** on device | See Sections 3 and 4 for strict workspace, verification, and recovery requirements. Not enabled on image files. |
| **exFAT / linux-swap** | Refused (no shrink) | **Yes** (built-in grow) | **Yes** (`MOVE` + `RESIZE LEFT`) | Swap shrink on devices refused without independent `swapctl` verification. |
| **f2fs** | Refused | **Yes** (`resize.f2fs`) | **Yes** | Grow only. |
| **XFS / Btrfs / HFS / HFS+ / NILFS2 / UDF / APFS** | Refused | Boundaries only (FS not grown) | **MOVE** only (no FS grow) | No safe resize tool on OpenBSD. |
| **MBR Extended / EBR** | Yes (refused if logical children would be clipped) | Yes | Supported (including logical MOVE and non-destructive `TO_LOGICAL`) | Logical EBR chain validated before/after. |
| **Unformatted partition (no FS detected)** | Only after full-partition zero verification | Yes (boundaries) | Yes | Any non-zero byte refuses shrink; unknown FS is never treated as empty. |

## 2. Execution Order

- **SHRINK (in-place or offline migration):** filesystem shrink/migration and independent integrity verification run **before** the partition table is updated. Partition boundaries are reduced only after the smaller filesystem is verified.
- **GROW:** on devices, partition boundaries are written and kernel disklabel geometry is refreshed and verified **before** growing the filesystem. On image files, operations execute in working copies and replace the image atomically after verification.
- **MOVE:** copies data in 8 MiB chunks (backward when overlapping to the right, forward when overlapping to the left), records per-chunk checksums, calls `fsync()`, re-reads and verifies every chunk, and updates partition tables + hidden-sector/BPB offsets only after verification passes. Zero blocks are always written during MOVE so stale data in the destination region cannot survive.
- **RESIZE LEFT (single APPLY):** executes Stage 1/2 (`MOVE` + verification + updated start/size boundaries) followed by Stage 2/2 (`GROW` of the filesystem). If Stage 1 fails, Stage 2 is not started; if Stage 2 fails, the exact partial state is reported without fake rollback.

## 3. Native SHRINK vs. Offline Migration vs. OpenBSD FFS Backup/Recreate

1. **Native in-place SHRINK (`ext2/3/4`, `NTFS`, `FAT16/32`, `NetBSD FFSv1`):**
   - Relocates data blocks and shrinks the filesystem in place using the filesystem's native tool (`resize2fs`, `ntfsresize`, `resize_netbsd`, or built-in FAT logic), preceded and followed by read-only integrity checks (`e2fsck -fn`, `ntfsresize -n`, `pm_ffsv1_check_fd`) and superblock/BPB size verification.
2. **Offline Migration (`NetBSD FFSv2`, `FreeBSD UFS1/UFS2`):**
   - Because upstream tools do not support safe in-place shrink for these variants, OPENParted builds a fresh smaller filesystem image in a working directory (`newfs_netbsd`/`newfs_freebsd`), copies all files and metadata via `migrate_bsd_ufs`, verifies the target image with independent upstream `fsck` (`fsck_netbsd`/`fsck_freebsd`) and full SHA-256 + metadata + extattr/ACL comparison **before** overwriting the source partition, and writes the verified image back before shrinking partition boundaries.
   - If an unsupported feature cannot be preserved, the operation is refused before modifying the source.
3. **OpenBSD FFS Backup/Recreate (`ffs` on device disklabel `a-p`):**
   - OpenBSD `growfs(8)` only grows FFS; there is no native in-place FFS shrink tool on OpenBSD.
   - `pm-device-backend` executes:
     1. Pre-checks: unmounted partition, `fsck_ffs -fn`, superblock inspection, target capacity check, and persistent workspace validation.
     2. Read-only mount (`mount -r -o nodev,nosuid,noexec`) of the source partition to build a full pre-shrink tree snapshot (SHA-256 of every regular file, directory hierarchy, permissions, UID/GID, BSD `st_flags`, symlinks, hardlink topology, mtime, and special nodes), then unmount.
     3. Level-0 dump (`/sbin/dump -0 -a -f backup.dump <part>`), durable `fsync()` of both `backup.dump` and its directory, full sequential read-back SHA-256 verification of `backup.dump`, catalog check via `/sbin/restore -t`, and durable `backup.info` recovery metadata (`fsync()`).
     4. Partition table update + raw disklabel verification + kernel label refresh.
     5. `/sbin/newfs -O <1|2>`, read-write mount, `/sbin/restore -r -f backup.dump` (**without `-y`** so read errors are never silently skipped; output is also checked for error/resync warnings even on exit code 0), unlink `restoresymtable`, restore original symlink `atime`/`mtime` via `utimensat(AT_SYMLINK_NOFOLLOW)` (compensating for OpenBSD `restore(8)` omitting symlink timestamps), and unmount.
     6. Independent `/sbin/fsck_ffs -fn`, actual FFS size check (`0 < after <= target < before`), read-only remount, and full SHA-256 + metadata tree comparison against the pre-shrink snapshot.
     7. Full device reload (`pm_device_load` + `pm_verify_reload`) and post-resize FFS probe.
     8. **Only after all checks pass** are `backup.dump`, `backup.info`, and the temporary directory removed.

## 4. Working Directory Requirements & Recovery Procedures

- **No `/tmp`, `/var/tmp`, symlinks to temporary directories, or memory-backed filesystems:** On OpenBSD 8.0, `/var/tmp` is a symbolic link to `../tmp` (`/tmp`), which is cleared unconditionally on boot by `/etc/rc` and pruned daily by `/etc/daily` (`hier(7)`, `daily(8)`). OpenBSD FFS shrink resolves canonical paths (`realpath(3)`) and refuses empty paths, `/tmp`, `/tmp/*`, `/var/tmp`, `/var/tmp/*`, any symlink (or child path under a symlink) resolving into `/tmp` or `/var/tmp`, read-only or non-writable directories, volatile/pseudo filesystems (`mfs`, `tmpfs`, `procfs`, `kernfs`, `fdesc`, `cd9660`), and any directory residing on the filesystem being shrunk (verified by mount point, device path, and kernel `st_dev`/`st_rdev`). Sufficient free space (`>= 1.5 * used + 16 MiB`) and write permissions are verified **before** any destructive step starts.
- **Separate physical disk preferred & no silent fallback:** The default directory picker prefers a writable persistent directory on a separate physical drive from the target disk (`getmntinfo(3)` / `$HOME`). It never proposes or falls back to `/tmp` or `/var/tmp`; if no safe persistent default satisfies all requirements, the field is left empty and the user must explicitly choose a persistent directory.
- **No fake automatic rollback:** If any step fails after `backup.dump` is verified (partition table write, `newfs`, `restore`, `fsck_ffs -fn`, SHA-256/metadata check, or final reload), OPENParted does **not** perform blind destructive auto-rollback and does **not** delete `backup.dump` or `backup.info`.
- **Failure reporting:** The backend unmounts any temporary mount point, preserves `backup.dump` and `backup.info` on disk, and reports:
  1. the exact failing step and error reason,
  2. the real state of the partition table and filesystem (distinguishing table write in progress, table written before `newfs`, `newfs` started / partial, `newfs` completed before `restore`, `restore` started / incomplete, `restore` completed with verification failure, and full verification completed with reload failure),
  3. the exact path of the preserved `backup.dump` file (alongside `backup.info` containing the dump SHA-256 and manual recovery command).

## 5. Timeouts and Cancellation Policy

- **Read-only operations** (`fdisk`, `disklabel`, `fsck -fn`, `restore -t`, `mount -r`, `ntfsresize -n`) use a bounded inactivity timeout (30 minutes) with `SIGTERM` grace before `SIGKILL`.
- **Modifying operations** (`dump`, `restore -r`, `newfs`, `growfs`, `mkfs.*`, `resize2fs`, `ntfsresize`, `resize_netbsd`, `growfs_freebsd`, `migrate_bsd_ufs`) are **never automatically killed with `SIGKILL`** due to silent stdout/stderr. Instead, the backend (`device.c` and `image.c`) polls `waitpid(WNOHANG)` and emits `PMHEARTBEAT` at tool start (`0s`) and every 5 seconds on a monotonic clock (including during active subprocess output), reporting real stage and elapsed time without fake percentages or ETA. `PMMOVE` reports real percentage and MiB/s during `MOVE`/`SHIFT` (and `RESIZE LEFT` stage 1/2 `MOVE`), while `PMFORMAT` reports real percentage where available; `RESIZE LEFT` stage 2/2 (`GROW`) transitions directly to `PMHEARTBEAT` stage reporting.
- **Safe cancellation points:** An operation can be cancelled safely only **before** destructive writes begin (during planning, pre-checks, or before partition-table/filesystem modification). GUI does not offer unconditional `SIGKILL` during active disk writes.

## 6. Tested Scope & Known Limitations

- **Verified by automated tests:** image-backed `make test`, `make move-test`, `make resize-left-test`, `make freebsd-grow-test`, `make bsd-shrink-test` (512 B and 4096 B sectors, sparse images up to 2 TiB), simulated multi-stage OpenBSD FFS shrink failure tests (space exhaustion, dump, `restore -t`, table write, `newfs`, `restore` without `-y`, warning-on-exit-0, `fsck_ffs -fn`, size mismatch, 1-byte SHA-256 corruption, metadata/flags/symlink/hardlink/mtime mismatches, reload failure), and read-only real-disk discovery (`sd0`/`sd1`).
- **Operator physical hardware tests on ADATA `sd1` (0.6.2, 2027-01-01):** rejected invalid `GROW` on `GPT6` before GPT write; completed `SHRINK` and `GROW` on `GPT8` (FreeBSD UFS2), `RESIZE LEFT` on `GPT8` (`44.5 → 54.1 GiB`), `SHRINK` on `sd1a` (`24.7 → 10.4 GiB`), `GROW` on `sd1a` (to `15.1 GiB`), `CREATE`, `DELETE`, and `FORMAT`, NTFS `CREATE`/`FORMAT`/`GROW` on `GPT8` to `55.5 GiB` (with live `ntfsresize` progress reporting), and verified movable dialogs and clear Resize direction/ON-OFF controls under FreeBSD/FVWM3 via SSH X11.
- **Hardware tests reported by operator on `sd1` (0.6.0):** NetBSD FFSv2 shrink (`39.3 → 29.8 GiB`), FreeBSD UFS2 shrink (`54.1 → 39.8 GiB`), and FreeBSD UFS2 re-grow (`44.5 GiB`) passed program-side verification; on 2026-12-28 on physical ADATA `sd1`, OpenBSD partition SHRINK, partition moves, and `GPT 7` (`ffsv2`) GROW to `37,081,841,664 B` completed with GUI write and post-apply verification confirmation (independent offline `fsck` was not run separately on physical `sd1`).
- **Remaining limitations:**
  - Multi-operation device plans are not atomic across power loss; interruptions after writes begin leave a reported partial state (`partial=1`).
  - OpenBSD FFS shrink (`dump`/`newfs`/`restore`) is verified by unit and simulated-failure tests and an operator-reported physical ADATA `sd1` run (GUI confirmation; no separate external `fsck` claimed).
  - Filesystems without safe OpenBSD shrink tools (XFS, Btrfs, HFS/HFS+, NILFS2, UDF, APFS, exFAT, f2fs) remain intentionally blocked from SHRINK.
