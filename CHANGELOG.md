# Changelog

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
