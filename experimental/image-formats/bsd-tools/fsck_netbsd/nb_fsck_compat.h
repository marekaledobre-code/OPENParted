#ifndef NB_FSCK_COMPAT_H
#define NB_FSCK_COMPAT_H
#include <sys/types.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mount.h>
#include <stdint.h>
#include <inttypes.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <err.h>
#include <errno.h>

#define __RCSID(x)
#define __KERNEL_RCSID(n, x)
#define __COPYRIGHT(x)
#define __nothing ((void)0)
#ifndef __printflike
#define __printflike(a, b) __attribute__((__format__(__printf__, a, b)))
#endif
#ifndef __dead
#define __dead __attribute__((__noreturn__))
#endif
#ifndef __unused
#define __unused __attribute__((__unused__))
#endif
#ifndef __arraycount
#define __arraycount(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef __UNCONST
#define __UNCONST(a) ((void *)(uintptr_t)(const void *)(a))
#endif
#ifndef UQUAD_MAX
#define UQUAD_MAX UINT64_MAX
#endif
#ifndef QUAD_MAX
#define QUAD_MAX INT64_MAX
#endif
#ifndef MAXFRAG
#define MAXFRAG 8
#endif
#ifndef SF_SNAPSHOT
#define SF_SNAPSHOT 0x00200000
#endif
#ifndef DKW_PTYPE_FFS
#define DKW_PTYPE_FFS "ffs"
#endif
#ifndef EXTATTR_NAMESPACE_USER
#define EXTATTR_NAMESPACE_USER 1
#define EXTATTR_NAMESPACE_SYSTEM 2
#endif
#ifndef S_IFWHT
#define S_IFWHT 0160000
#endif
#ifndef DT_WHT
#define DT_WHT 14
#endif
#ifndef MNT_LOG
#define MNT_LOG 0
#endif
#ifndef MNT_RELOAD
#define MNT_RELOAD 0x00040000
#endif
#ifndef MNT_GETARGS
#define MNT_GETARGS 0x00400000
#endif
#ifndef SIGINFO
#define SIGINFO 29
#endif
#ifndef FSTAB_RO
#define FSTAB_RO "ro"
#endif

/* NetBSD 5-arg mount() is only used to reload a mounted root after repair; never used in -n check */
static inline int nb_mount_stub(const char *t, const char *d, int f, void *a, size_t l) {
	(void)t; (void)d; (void)f; (void)a; (void)l;
	errno = EOPNOTSUPP;
	return -1;
}
#define mount(t, d, f, a, l) nb_mount_stub((t), (d), (f), (a), (l))

extern off_t fsck_part_ofs;

struct disk_geom {
	int64_t dg_secperunit;
	uint32_t dg_secsize;
	uint32_t dg_nsectors;
	uint32_t dg_ntracks;
	uint32_t dg_ncylinders;
	uint32_t dg_secpercyl;
	uint32_t dg_physsecsize;
	uint32_t dg_alignedsec;
};
struct dkwedge_info {
	char dkw_devname[16];
	uint8_t dkw_wname[128];
	char dkw_parent[16];
	int64_t dkw_offset;
	uint64_t dkw_size;
	char dkw_ptype[32];
};

static inline int getdiskinfo(const char *s, int fd, const char *dt,
    struct disk_geom *geo, struct dkwedge_info *dkw) {
	(void)s; (void)fd; (void)dt; (void)geo; (void)dkw;
	return -1;
}
static inline const char *getfsspecname(char *buf, size_t len, const char *s) {
	strlcpy(buf, s, len);
	return buf;
}
static inline const char *getdiskrawname(char *buf, size_t len, const char *s) {
	strlcpy(buf, s, len);
	return buf;
}
static inline const char *getdiskcookedname(char *buf, size_t len, const char *s) {
	strlcpy(buf, s, len);
	return buf;
}
#endif
