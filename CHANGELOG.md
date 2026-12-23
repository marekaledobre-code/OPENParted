# Changelog

## 0.4 — release candidate (2026-12-23)

- GTK3/Cairo disk map and partition table with a queued preview of planned changes.
- MBR, GPT and OpenBSD disklabel image handling; create, delete, initialize, format and conditional resize paths.
- Separate privileged device backend with `doas` authorization, read-only helper and post-apply reread.
- Image and automated regression tests cover plan validation, file-system detection and selected format/resize paths.
- Physical PQI USB evidence is limited to read-only inspection and image-based rehearsal. No verified physical USB write is claimed.
- This freeze adds release documentation and Git hygiene without changing working source code.

### Publication blockers

- Confirm and add an explicit license grant for the original project code.
- Review upstream licenses, source availability, attribution and distribution terms for each optional ported formatter or resizer before shipping any binaries.
- Provide a reproducible installation and authorization procedure for a public device release.
- Perform and document a controlled physical-device write test if physical write support is to be advertised as verified.
