# License review for the 0.4 candidate

The original `src/`, `include/`, `tests/` and build files contain no repository-level LICENSE or COPYING file, and a scan found no consistent per-file license grant. Some experimental documentation calls the project ISC-licensed, but that statement alone does not establish permission from all contributors. The copyright holders must confirm the grant and add its text before publication.

The optional ported tools under `experimental/` are excluded from the Git source checkpoint and release candidate. They include upstream projects with distinct licenses. The Btrfs port documents GPL-2.0-only and bundled libbtrfsutil LGPL-2.1-or-later. The image-formats port contains GPL-2.0 and LGPL-2.1 SPDX headers and other upstream archives. These examples do not cover every tool. Review each upstream package, patch, notice and source offer separately before distributing any corresponding executable.

The existing `bin/` directory contains locally built third-party formatter/resizer executables. It is ignored and must not be copied into a public release until this review is complete. OpenBSD system tools and installed packages are external dependencies, not included artifacts.
