# Build and installation on OpenBSD

This procedure targets OpenBSD 8.0 amd64. It describes the existing build and fixed paths; run it on a machine whose package versions and `doas` policy you control. No build step writes a disk.

## Build

Install the OpenBSD packages providing GTK 3, Cairo, pkg-config, Xvfb (for GUI tests), and the toolchain. Check availability with `pkg-config --modversion gtk+-3.0 cairo`. Then:

```sh
cd /path/to/openbsd-partition-manager-deepcode
make clean
make all
make test
```

The Makefile builds `bin/openbsd-partition-manager`, `bin/pm-device-backend` and `bin/pm-priv-helper`. It has no general install target. Use a fixed, root-owned destination for the two installed executables:

```sh
cd /path/to/openbsd-partition-manager-deepcode
doas install -o root -g wheel -m 755 bin/openbsd-partition-manager /usr/local/bin/openbsd-partition-manager
doas install -d -o root -g wheel -m 755 /usr/local/libexec/openbsd-partition-manager
doas install -o root -g wheel -m 755 bin/pm-device-backend /usr/local/libexec/openbsd-partition-manager/pm-device-backend
doas install -o root -g operator -m 2755 bin/pm-priv-helper /usr/local/libexec/openbsd-partition-manager/pm-priv-helper
```

The helper destination must allow setgid (the project checkout under `/home` may be `nosuid`). Verify `pm-priv-helper --capabilities` reports `read_only=1` and `setgid_active=1`. Rebuild and reinstall all three executables together after source changes. The historical `install-resize-helper.sh` pins one old hash and is not the general release installer.

## Authorization

Add one exact command rule to `/etc/doas.conf` through the system administrator:

```
permit persist :operator as root cmd /usr/local/libexec/openbsd-partition-manager/pm-device-backend
```

Substitute a dedicated trusted group if the intended operators are not all in `operator`. Do not use `nopass` unless deliberately chosen. Check syntax and policy as the intended user:

```sh
doas -C /etc/doas.conf /usr/local/libexec/openbsd-partition-manager/pm-device-backend
id
```

The first command must report `permit`. Launch `/usr/local/bin/openbsd-partition-manager` as a regular user with an X display. The GUI selects the backend's fixed libexec path when no sibling backend is present and presents its own `doas` password dialog. Keep the executable and its parent directory root-owned. Do not copy a writable development backend beside the installed GUI.

## Optional formatters

Core OpenBSD formatters are system tools. The Makefile embeds the checkout's absolute `bin/` path as `PM_FORMAT_DIR` for image formatters; keep that checkout and its built optional tools at the same path when using image mode. The root-owned `/usr/local/sbin/openparted` copies are for device mode. This fixed-path design limits relocatable binary installation. For additional formats, the local build recipes are `sh experimental/image-formats/build.sh` and `sh experimental/image-formats/build-ports.sh`, run as an unprivileged user from the checkout. They verify source archive SHA-256 values listed in `experimental/image-formats/sources` and `port-sources`; see that port's README for compiler, archive and library requirements. The Btrfs build is invoked by the first script and has separate dependencies. These recipes are experimental and included in this Git source candidate.

After building and reviewing each tool and its license, install only the desired formatter binaries into the root-owned directory used by the source's formatter lookup, `/usr/local/sbin/openparted`:

```sh
doas install -d -o root -g wheel -m 755 /usr/local/sbin/openparted
doas install -o root -g wheel -m 755 bin/mkexfatfs bin/mkudffs bin/mkfs.btrfs bin/mkfs.f2fs bin/mkfs.nilfs2 bin/hformat bin/newfs_hfs bin/newfs_freebsd bin/newfs_netbsd bin/mkfs.xfs /usr/local/sbin/openparted/
```

Install only executables that actually exist. To build the BSD resize, `fsck`, and offline migration tools (`resize_netbsd`, `growfs_freebsd`, `fsck_netbsd`, `fsck_freebsd`, `migrate_bsd_ufs`) from `experimental/image-formats/bsd-tools/`, run:

```sh
sh experimental/image-formats/build-bsd-tools.sh
```

Then install the reviewed BSD format, check, grow, and shrink binaries into `/usr/local/sbin/openparted` (`root:wheel`, `0755`):

```sh
doas install -d -o root -g wheel -m 755 /usr/local/sbin/openparted
doas install -o root -g wheel -m 755 bin/newfs_netbsd bin/newfs_freebsd bin/resize_netbsd bin/growfs_freebsd bin/fsck_netbsd bin/fsck_freebsd bin/migrate_bsd_ufs /usr/local/sbin/openparted/
```

Optional F2FS grow tool `resize.f2fs` follows the same root-owned device directory rule. External ext and NTFS utilities must be installed as their OpenBSD packages and verified at the paths expected by the application (`/usr/local/sbin/mkfs.ext2`, `mkfs.ext3`, `mkfs.ext4`, `mkntfs` or `mkfs.ntfs`, and the corresponding resize tools). Do not interpret installation as proof that all format or device paths work.

The public source bundle is in `experimental/`. See its README for pinned upstream sources, archive hashes, port patches and build instructions. The exFAT recipe extracts an OpenBSD package executable; its matching upstream source is linked there.
