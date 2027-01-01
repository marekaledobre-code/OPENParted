# Changelog

## 0.6.1 — 2027-01-01

- **GUI stability update**: fixed GUI freezing after successful disk operations and improved modal dialog and operation queue handling. Verified on a physical disk under FVWM3 via SSH X11 forwarding.

## 0.6.0 — 2026-12-30

- **RESIZE LEFT (single-APPLY `MOVE + GROW`)**: added left-edge partition resize combining data relocation and filesystem growth in a single queued operation and `APPLY`, with unified `0.6.0` versioning and EN/PL GUI messages.
- **NetBSD FFSv1 native SHRINK**: implemented in-place FFSv1 shrink via `resize_netbsd` with pre-check, data relocation, post-shrink verification, and stage reporting; fixed 4096 B sector handling, partial cylinder-group sizing, and legacy superblock sync in `resize_netbsd`.
- **NetBSD FFSv2, FreeBSD UFS1, and FreeBSD UFS2 offline SHRINK**: added safe offline migration (`migrate_bsd_ufs`) preserving file contents (including sparse holes), hardlinks, symlinks, special files, permissions, UID/GID, flags, nanosecond timestamps, UFS2 birthtimes, extended attributes/ACLs (`di_extb`, NetBSD `FS_UFS2EA_MAGIC`, FreeBSD `/.attribute`), superblock metadata, and FreeBSD CRC32C check-hashes; fail-closed on dirty filesystems, snapshots, WAPBL/SU+J/gjournal, quotas, indexed directories, or unknown flags.
- **Ported BSD `fsck` tools & persistent sources**: ported upstream NetBSD 10 `fsck_ffs` (`fsck_netbsd`) and FreeBSD 14.3 `fsck_ffs` (`fsck_freebsd`) with `-O <byte_offset>` support, persisted `resize_netbsd` and `growfs_freebsd` sources (with standalone CRC32C) under `experimental/image-formats/bsd-tools/`, and added `experimental/image-formats/build-bsd-tools.sh`.
- **FreeBSD formatter & 4096 B fixes**: fixed FreeBSD UFS1/UFS2 `maxblkspercg` default (resolving excessive CG counts and `ENOSPC` on large partitions), added O(1) sparse 4-argument formatting mode to `newfs_netbsd`/`newfs_freebsd`, and improved `run_tool` tail error reporting.
- **Sparse tests up to 2 TiB**: verified sparse multi-CG shrinking up to 2 TiB → 1 TiB (NetBSD FFSv2 and FreeBSD UFS2) and 1 TiB → 512 GiB (FreeBSD UFS1), plus 100 GiB FreeBSD UFS1/UFS2 format and GROW.
- **Physical-device fixes**: added explicit EN/PL diagnostics when `/usr/local/sbin/openparted` shrink tools are missing or signatures are unconfirmed, aligned `priv_client.c` foreign BSD confirmation to `ffs_size <= size`, added 4096 B sector-aligned bounce reads in `migrate_bsd_ufs` for raw `/dev/rsd*` devices, and exposed the workspace directory selector for offline BSD SHRINK in device mode.
- **OpenBSD FFS SHRINK symlink timestamps**: restore original symlink `atime`/`mtime` via `utimensat(AT_SYMLINK_NOFOLLOW)` before unmount after `/sbin/restore -r` (which omits symlink timestamps on OpenBSD), preserving strict `mtime` verification across all entries.
- **Live partition mount points in GUI**: map actual kernel mount points from `getmntinfo(3)` onto matching partitions (including OpenBSD disklabel partitions nested inside GPT/MBR, handling equivalent block/raw device paths, and never assigning child mounts to GPT/MBR containers).
- **OpenBSD FFS SHRINK table-write failure state (PR #2)**: report unknown partition-table state (`PM_FFS_STAGE_TABLE_WRITING` — write may be partial, `newfs` not started) instead of claiming the table was unchanged when writing the partition table fails during `SHRINK FFS`, transition to `PM_FFS_STAGE_TABLE_WRITTEN` after a successful write, and complete EN/PL translations and recovery tests for all `SHRINK FFS` stage states (contributed by Graham Perrin in PR #2).
- **OpenBSD FFS SHRINK persistent backup directory policy**: forbid `/var/tmp` (which on OpenBSD 8.0 is a symlink `/var/tmp -> ../tmp` into `/tmp`, cleared at boot by `/etc/rc` and pruned by `/etc/daily`), `/tmp`, their subdirectories, and symlinks resolving into temporary directories via `realpath(3)`; remove automatic selection and fallback to `/var/tmp` in the GUI, prefer a writable persistent filesystem on a separate physical disk (`getmntinfo(3)` / `$HOME`) or require explicit user selection, enforce target-filesystem exclusion (`f_mntonname`, `f_mntfromname`, `st_dev`/`st_rdev`), write permissions, and free space before modifying the partition table, and remove `/var/tmp` from `pm-device-backend` default `unveil(2)` paths (issue reported by Graham Perrin).
- **OpenBSD FFS SHRINK partial `newfs`/`restore` failure states & backup TOCTOU hardening**: added `PM_FFS_STAGE_NEWFS_STARTED` and `PM_FFS_STAGE_RESTORE_STARTED` so failures after `/sbin/newfs` or `/sbin/restore` starts report an uncertain/partial filesystem state rather than claiming `newfs` was not created/started, while preserving `backup.dump`, `backup.info`, `partial=1`, and exact recovery paths; closed backup-directory symlink-swap TOCTOU via pinned `O_NOFOLLOW | O_DIRECTORY` descriptor validation and `mkdirat(2)`.
- **OpenBSD FFS1/FFS2 live `vnd` E2E test (`tests/ffs_shrink_vnd_e2e.sh`)**: added portable end-to-end `vnd` test script (with `--check-only` safety/prerequisite self-test, percent-encoded `PMPLAN 2` `backup=` validation, persistent workspace outside `/tmp` and `/var/tmp`, and strict `vnd`-only guards); user-reported live `doas` `vnd` E2E run on OpenBSD 8.0 amd64 passed for both FFS1 and FFS2 (`SHRINK` + subsequent `GROW`) after updating `tests/resize_device_plan` to accept an explicit `backup_dir` before validation.
- **User-reported hardware tests on physical `sd1`**: NetBSD FFSv2 SHRINK `39.3 → 29.8 GiB`, FreeBSD UFS2 SHRINK `54.1 → 39.8 GiB`, and FreeBSD UFS2 follow-up GROW to `44.5 GiB` completed positively according to OPENParted's built-in verification; on 2026-12-28 on physical ADATA `sd1`, OpenBSD partition SHRINK, partition moves, and `GPT 7` (`ffsv2`) GROW to `37,081,841,664 B` completed with GUI write and verification confirmation (no separate external `fsck` on the physical disk is claimed).

## 0.5.0 — 2026-12-25

- Added a shared English/Polish GUI translation mechanism. English is the default; the language switch updates the interface live and saves the choice in supported modes.
- Improved detection and APPLY performance in three places: reuse successful filesystem probe reads, detect independent disks with bounded concurrency and stable result order, and avoid redundant filesystem probes during intermediate APPLY geometry checks. Final filesystem verification remains complete.
- Corrected LASTLABEL and PQI regression fixtures and aligned the GROW preview with the backend tool selection for FreeBSD UFS1/UFS2 and NetBSD FFSv1/FFSv2.
- Completed English map, legend, dialog, queue, validation, backend-message and progress translations.
- The user reports successful physical MOVE and GROW tests for FreeBSD UFS2 and NetBSD FFSv2. These are user-reported results. Application-level completion and built-in reread checks do not imply that an independent `fsck` was run or passed.
- Preserved the separate privileged device backend, `doas` authorization, read-only helper and post-apply reread behavior.

## 0.4 — release candidate (2026-12-23)

- GTK3/Cairo disk map and partition table with a queued preview of planned changes.
- MBR, GPT and OpenBSD disklabel image handling; create, delete, initialize, format and conditional resize paths.
- Separate privileged device backend with `doas` authorization, read-only helper and post-apply reread.
- Image and automated regression tests cover plan validation, file-system detection and selected format/resize paths.
- The user reported physical sd1 CREATE, DELETE, FORMAT, MOVE (27–29 MB/s), FFS/ext4 SHRINK, ext4 GROW (102 to 150 GiB), and CREATE plus FORMAT of a second OpenBSD disklabel partition on 2026-12-23. This is user-reported evidence, not a claim that every format was independently verified.
- This freeze added release documentation, Git hygiene, and the optional port source bundle without changing working source code.

### Distribution notes

- Preserve the ISC grant for original code and all upstream author/license notices in any source or binary package.
- Review upstream licenses, source availability, attribution and distribution terms for each optional ported formatter or resizer before shipping binaries.
- Follow the documented installation and authorization procedure for a device release.
