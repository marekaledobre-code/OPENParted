# Public source candidate audit — 2026-12-23

Scope: all reachable Git commits through the formatter source bundle commit,
including the initial checkpoint. The working tree was clean before this
documentation update. No repository or binary was published.

- `git rev-list --objects --all` and tracked-path checks found no disk
  images (`*.img`, `*.raw`, `*.qcow*`, `*.vhd`), core dumps, backup
  directories, repair archives, build outputs or logs in Git history.
- Searches across all commits for private-key headers, the known remote
  access address, private network address patterns and credential
  assignments found no credential material. Broad words such as `token`
  and `password` occur in program logic and test prompts, not as secrets.
- The repository does contain the public source archives
  `experimental/btrfs-progs-openbsd/upstream-btrfs-progs-v7.1.tar.xz`,
  `experimental/image-formats/FreeBSD.tar.gz` and
  `experimental/image-formats/NetBSD.tar.gz`. Their SHA-256 values match
  the source manifest. These are source archives, not disk images.
- Some tests, the historical helper installer and `docs/RESIZE.md`
  contain the absolute checkout path `/home/jeruba/... `. This reveals a
  local account name and limits portability; it is not a credential.
  Rewriting those scripts or old commits was outside this documentation
  freeze. The new installation guide uses a generic checkout path and
  calls out fixed paths where the current code requires them.
- Third-party archives retain their original file headers and licenses.
  Optional external source archives are pinned by URL and SHA-256 in
  `experimental/image-formats/{sources,port-sources}`; the exFAT recipe
  extracts a pinned OpenBSD package and links the corresponding source.
- Only shell syntax and source archive hashes were checked in this
  preparation turn. Formatter rebuilds and physical tests were not rerun.

This is a focused history and packaging review, not a guarantee that every
upstream source file or future package is free of sensitive data.

The historical helper installer now resolves its checkout from its own location; older Git commits still retain the previous absolute path. Other historical test scripts remain host-specific.
