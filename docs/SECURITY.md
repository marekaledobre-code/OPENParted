# OPENParted Security Model (0.6.2)

*Polish version: [SECURITY.pl.md](SECURITY.pl.md)*

This document describes the privilege boundaries, integrity checks, memory-safety fixes, recovery guarantees, and accepted limitations of OPENParted `0.6.2` on OpenBSD 8.0 amd64. It does not replace a formal independent security audit.

## 1. Privilege Separation & Sandboxing

- **GUI (`openbsd-partition-manager`)**: runs as an unprivileged user and never opens block/character disk devices for writing. Protected by `pledge(2)` (with `inet` added only when `DISPLAY` uses TCP) and `unveil(2)`.
- **Read-only helper (`pm-priv-helper`)**: optional `setgid operator` helper with no write path (`pledge("stdio rpath proc exec disklabel")`, no `wpath`/`cpath`). Invokes only root-owned `/sbin/disklabel` and `/sbin/fdisk` via `execve(2)` with a fixed `PATH` and `LC_ALL=C`.
- **Privileged device backend (`pm-device-backend`)**: invoked only via `/usr/bin/doas` in a PTY (no password handling inside the backend, no `xterm`, no `system()`/`popen()`/`/bin/sh`). Validates plan directory ownership (`0700`) and file mode (`0600`) before reading, restricts filesystem access via `unveil(2)` (plan dir, validated backup dir, `/dev`, read-only system libs/tools), and runs under `pledge("stdio rpath wpath cpath proc exec disklabel")`.
- **External tools**: executed strictly through `execve(2)` with fixed argument vectors and explicit environment (`LC_ALL=C`); tool binaries on device paths are verified with `lstat(2)` as regular root-owned files not writable by group/other.

## 2. Medium Identity & Descriptor Binding (K-02)

Every device plan carries a 64-hex-character SHA-256 identity (`identity`) and `identity_source`:

- `raw` — SHA-256 over raw sectors (sector 0 MBR, primary/backup GPT headers and entry tables, discovered OpenBSD disklabel sectors).
- `model` — fallback when raw read is unavailable: hash of scheme, geometry, DUID, disk GUID, and partition GUIDs (requires at least one persistent ID; otherwise `none`).
- `none` — ambiguous medium; writes are refused.

Before the first write, `pm-device-backend`:
1. Opens `/dev/r<disk>c` once (`O_RDWR` for `--apply`, `O_RDONLY` for `--check`) and verifies `S_ISCHR` and matching `st_rdev`.
2. Derives medium geometry directly from the open descriptor (`descriptor_geometry()`, reading GPT/disklabel/sector bounds without `ioctl(DIOCGDINFO)`, which is incompatible with the backend's `pledge` set).
3. Recomputes and compares medium identity (`raw` or `model` + on-disk DUID/GUID check) on that descriptor.
4. Re-checks mounts per target partition and performs partition-table writes through that same descriptor.

## 3. Partition Table & Parser Safety

- **GPT integrity (S-02):** verifies signature, revision 1.0, header size, zero `reserved` field, header CRC32, entry table CRC32, overflow-free LBA bounds (`entries_lba`, `alternate_lba`, `first_usable`/`last_usable`), backup header consistency, byte-for-byte equality of primary and backup entry arrays, and all active entry ranges. Any mismatch sets `write_allowed = 0`.
- **MBR / EBR integrity:** validates Extended partition bounds without integer wraparound, rejects EBR loops, backward links, nested Extended entries, zero logical entries, overlapping logical partitions, and chains exceeding `PM_MAX_EBR_CHAIN` (60).
- **Disklabel & image loader hardening:**
  - `label_checksum()`, `read_label_at()`, `parse_label_buf()`, and `pm_image_verify_label_fd()` enforce `d_npartitions <= MAXPARTITIONS` (16), preventing stack out-of-bounds reads on malformed images (including `d_npartitions = 65535`).
  - `pm_image_init()` zeroes GPT header/entry regions with bounded 4 KiB chunk loops (`pwrite_zero_range()`), eliminating the earlier stack buffer over-read.
  - `pread_full()`/`pwrite_full()` reject offsets/lengths exceeding `INT64_MAX`, and `pm_image_load()` cleans up `list->count` cleanly on parser errors.
  - `pm_image_write()`, `pm_image_init()`, `pm_image_extract_partition()`, and `pm_image_resize_partition()` open targets with `O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC` and validate `fstat(fd, &st)` + `S_ISREG(st.st_mode)` on the open descriptor, eliminating `stat() -> open()` TOCTOU windows and FIFO hangs.
- **Direct disklabel write verification:** after writing a disklabel, the backend reads back the raw label sector and verifies magic, checksum, `boundstart`/`boundend`, `c` partition, child partitions, and foreign `i-p` alias entries before refreshing the kernel label.

## 4. Filesystem Operations, Recovery, and Timeout Safety

- **Confirmed filesystem detection (W-03):** ext2/3/4, NTFS, FAT, FFS/UFS variants, and other filesystems are confirmed from superblock/BPB signatures rather than trusting partition type IDs alone. Unconfirmed entries (e.g. `ext2/3/4?`, `NTFS?`) cannot be shrunk blindly.
- **OpenBSD FFS SHRINK recovery & integrity:**
  - Resolves canonical paths (`realpath(3)`) and refuses empty backup paths, `/tmp`, `/tmp/*`, `/var/tmp`, `/var/tmp/*` (on OpenBSD 8.0 `/var/tmp -> ../tmp`, wiped on boot by `/etc/rc` and pruned by `/etc/daily`), symlinks resolving into `/tmp` or `/var/tmp`, read-only or non-writable directories, volatile/pseudo filesystems (`mfs`, `tmpfs`, `procfs`, `kernfs`, `fdesc`, `cd9660`), and the target filesystem itself (`f_mntonname`, `f_mntfromname`, `st_dev`/`st_rdev`); prefers a separate physical drive and never falls back to `/tmp` or `/var/tmp`.
  - Takes a read-only pre-shrink tree snapshot (SHA-256 of regular files + directory hierarchy, permissions, UID/GID, BSD `st_flags`, symlinks, hardlink topology, mtime, special nodes), runs `dump -0 -a`, `fsync()`s dump and directory, verifies dump readability (SHA-256 + `restore -t`), and writes `backup.info`.
  - Runs `restore -r` **without `-y`** (never silently skipping read errors) and checks output for read/resync warnings even on exit status 0.
  - Runs independent `fsck_ffs -fn`, verifies actual FFS size, remounts read-only to verify SHA-256 and full metadata against the pre-shrink snapshot, and verifies reloaded partition boundaries **before** removing `backup.dump`.
  - On any failure after dump verification, preserves `backup.dump` and `backup.info`, reports the real stage (`TABLE_WRITING`, `TABLE_WRITTEN`, `NEWFS_STARTED`, `NEWFS_DONE`, `RESTORE_STARTED`, `RESTORED`, `VERIFIED`) and preserved canonical path with `partial=1`, and never declares fake automatic rollback.
- **Tool timeout policy:** read-only tools have a bounded inactivity timeout (`SIGTERM` grace before `SIGKILL`); modifying/writing/migrating tools are **never automatically killed with `SIGKILL`** on silent stdout/stderr, preventing mid-write filesystem corruption.
- **Audit checks (`tests/audit_source.sh`):** static source checks strip C comments before matching so comments cannot produce false PASS results, and are complemented by compiled object symbol checks (`nm -u`) verifying absence of `system`, `popen`, `execl*`, `execvp*`, `posix_spawn`, `getpass`, `readpassphrase`, `ioctl` in `device.o`/`priv_helper.o`, `pwrite` in GUI/helper/client/`device_main`, and `open` in `device_main`.

- **Pre-GPT FreeBSD UFS1/UFS2 GROW validation (0.6.2)**: before writing updated GPT boundaries for FreeBSD UFS1/UFS2 growth, `pm-device-backend` runs `growfs_freebsd -N -s <target>` read-only (`pm_external_grow_check()`), and `growfs_freebsd` enforces cylinder-group bounds during `csum` table relocation (`check_csum_bounds()`) without weakening superblock validation.

## 5. Known Limitations

- **No cross-step device transactions:** power loss or hardware I/O error after partition-table or filesystem writes begin can leave a partial state (`partial=1`).
- **Byte-identical media clones (K-02):** two byte-for-byte identical disks share the same raw SHA-256 identity.
- **Sanitizer support on OpenBSD 8.0:** Clang on OpenBSD 8.0 amd64 does not support `-fsanitize=address`; memory/UB verification uses `-fsanitize=undefined -fsanitize-minimal-runtime -fno-sanitize-recover=all` together with OpenBSD `MALLOC_OPTIONS=CFJGS` (canaries, freecheck, junk, guard pages).
- **No formal cryptographic or external penetration audit:** SHA-256 is verified against FIPS 180-4 vectors and system `<sha2.h>`.
