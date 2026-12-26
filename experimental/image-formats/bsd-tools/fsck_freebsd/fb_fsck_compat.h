#ifndef FB_FSCK_COMPAT_H
#define FB_FSCK_COMPAT_H
#include <sys/types.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <stdint.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <err.h>
#include <errno.h>

#define __FBSDID(x)
#ifndef __printflike
#define __printflike(a, b) __attribute__((__format__(__printf__, a, b)))
#endif
#ifndef __dead2
#define __dead2 __attribute__((__noreturn__))
#endif
#ifndef __unused
#define __unused __attribute__((__unused__))
#endif
#ifndef __predict_false
#define __predict_false(x) __builtin_expect((x) != 0, 0)
#endif
#ifndef __predict_true
#define __predict_true(x) __builtin_expect((x) != 0, 1)
#endif
#ifndef __aligned
#define __aligned(x) __attribute__((__aligned__(x)))
#endif
#ifndef __packed
#define __packed __attribute__((__packed__))
#endif
#ifndef nitems
#define nitems(x) (sizeof((x)) / sizeof((x)[0]))
#endif
#ifndef roundup2
#define roundup2(x, y) (((x) + ((y) - 1)) & (~((typeof(x))(y) - 1)))
#endif
#ifndef rounddown2
#define rounddown2(x, y) ((x) & (~((typeof(x))(y) - 1)))
#endif
#ifndef powerof2
#define powerof2(x) ((((x) - 1) & (x)) == 0)
#endif
#ifndef S_IFWHT
#define S_IFWHT 0160000
#endif
#ifndef DT_WHT
#define DT_WHT 14
#endif
#ifndef SF_SNAPSHOT
#define SF_SNAPSHOT 0x00200000
#endif
#ifndef SF_NOUNLINK
#define SF_NOUNLINK 0x00100000
#endif
#ifndef UF_SNAPSHOT
#define UF_SNAPSHOT 0x00000000
#endif
#ifndef MNT_SUJ
#define MNT_SUJ 0
#endif
#ifndef MNT_SOFTDEP
#define MNT_SOFTDEP 0
#endif
#ifndef MNT_GJOURNAL
#define MNT_GJOURNAL 0
#endif
#ifndef MNT_SNAPSHOT
#define MNT_SNAPSHOT 0
#endif
#ifndef MNT_UPDATE
#define MNT_UPDATE 0x00010000
#endif
#ifndef MNT_RELOAD
#define MNT_RELOAD 0x00040000
#endif
#ifndef MNT_FORCE
#define MNT_FORCE 0x00080000
#endif
#ifndef SIGINFO
#define SIGINFO 29
#endif
#ifndef DIOCGMEDIASIZE
#define DIOCGMEDIASIZE 0
#endif
#ifndef DIOCGSECTORSIZE
#define DIOCGSECTORSIZE 0
#endif
#ifndef DIOCGDELETE
#define DIOCGDELETE 0
#endif
#ifndef MAXNAMLEN
#define MAXNAMLEN 255
#endif
#ifndef _PATH_FSTAB
#define _PATH_FSTAB "/etc/fstab"
#endif
#ifndef O_DIRECT
#define O_DIRECT 0
#endif
#ifndef MAXPHYS
#define MAXPHYS (128 * 1024)
#endif
#ifndef KASSERT
#define KASSERT(exp, msg) ((void)0)
#endif
#ifndef CTASSERT
#define CTASSERT(x) _Static_assert((x), #x)
#endif
#ifndef UFS_MEMNEEDED
#define UFS_MEMNEEDED (1024 * 1024)
#endif
#ifndef EINTEGRITY
#define EINTEGRITY 97
#endif

extern off_t fb_fsck_part_ofs;

/* Wrapper for pread/pwrite when checking a partition at offset inside a disk image */
static inline ssize_t fb_pread(int fd, void *buf, size_t n, off_t off) {
	return pread(fd, buf, n, off + fb_fsck_part_ofs);
}
static inline ssize_t fb_pwrite(int fd, const void *buf, size_t n, off_t off) {
	return pwrite(fd, buf, n, off + fb_fsck_part_ofs);
}
#define pread(fd, b, n, o) fb_pread((fd), (b), (n), (o))
#define pwrite(fd, b, n, o) fb_pwrite((fd), (b), (n), (o))

static inline int nmount(struct iovec *iov, unsigned int niov, int flags) {
	(void)iov; (void)niov; (void)flags;
	errno = EOPNOTSUPP;
	return -1;
}
static inline void build_iovec(struct iovec **iov, int *iovlen, const char *name, void *val, size_t len) {
	(void)iov; (void)iovlen; (void)name; (void)val; (void)len;
}
static inline void free_iovec(struct iovec **iov, int *iovlen) {
	(void)iov; (void)iovlen;
}
static inline int getosreldate(void) { return 1403000; }
#ifndef __offsetof
#define __offsetof(type, field) offsetof(type, field)
#endif
#ifndef CLOCK_REALTIME_PRECISE
#define CLOCK_REALTIME_PRECISE CLOCK_REALTIME
#endif
#ifndef CLOCK_REALTIME_FAST
#define CLOCK_REALTIME_FAST CLOCK_REALTIME
#endif
#ifndef P_OSREL_CK_CYLGRP
#define P_OSREL_CK_CYLGRP 1200046
#define P_OSREL_CK_SUPERBLOCK 1200058
#define P_OSREL_CK_INODE 1200068
#endif
#ifndef EDOOFUS
#define EDOOFUS EINVAL
#endif
#include <sys/ioctl.h>
#ifndef rounddown
#define rounddown(x, y) (((x) / (y)) * (y))
#endif
#ifndef ERROR
#define ERROR(u, str) do { if ((u) != NULL) (u)->d_error = (str); } while (0)
#endif
static inline uint32_t bswap32(uint32_t x) { return __builtin_bswap32(x); }
static inline int fls(int mask) {
	unsigned int u = (unsigned int)mask;
	return u == 0 ? 0 : (int)(sizeof(unsigned int) * 8 - __builtin_clz(u));
}
static inline int sysctlnametomib(const char *n, int *m, size_t *l) { (void)n;(void)m;(void)l; errno = ENOENT; return -1; }
static inline int sysctlbyname(const char *n, void *o, size_t *ol, const void *nw, size_t nl) { (void)n;(void)o;(void)ol;(void)nw;(void)nl; errno = ENOENT; return -1; }
static inline struct statfs *getmntpoint(const char *s) { (void)s; return NULL; }
static inline int chkdoreload(struct statfs *m, void (*fn)(const char *, ...)) { (void)m;(void)fn; return 0; }
#endif
