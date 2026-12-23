# Changelog

## 0.4 — release candidate (2026-12-23)

- GTK3/Cairo disk map and partition table with a queued preview of planned changes.
- MBR, GPT and OpenBSD disklabel image handling; create, delete, initialize, format and conditional resize paths.
- Separate privileged device backend with `doas` authorization, read-only helper and post-apply reread.
- Image and automated regression tests cover plan validation, file-system detection and selected format/resize paths.
- The user reports physical sd1 CREATE, DELETE, FORMAT, MOVE (27–29 MB/s), FFS/ext4 SHRINK, ext4 GROW (102 to 150 GiB), and CREATE plus FORMAT of a second OpenBSD disklabel partition on 2026-12-23. This is user-reported evidence, not a claim that every format was verified.
- This freeze adds release documentation, Git hygiene, and the optional port source bundle without changing working source code.

### Publication blockers

- Preserve the ISC grant for original code and all upstream author/license notices in any source or binary package.
- Review upstream licenses, source availability, attribution and distribution terms for each optional ported formatter or resizer before shipping any binaries.
- Provide a reproducible installation and authorization procedure for a public device release.
- Retain raw logs and repeat representative physical tests if independent release verification is required.
