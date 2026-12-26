#include "compat.h"
#include <sys/stat.h>
#include <sys/mount.h>
#include <stdio.h>
#ifndef rounddown
#define rounddown(x, y) (((x) / (y)) * (y))
#endif
#define DIOCGMEDIASIZE 0
#define HN_AUTOSCALE 0
#define HN_B 0
#define HN_NOSPACE 0
#define HN_DECIMAL 0
static inline struct statfs *getmntpoint(const char *s) { (void)s; return NULL; }
static inline int humanize_number(char *buf, size_t len, int64_t n, const char *suf, int sc, int fl) {
    (void)sc; (void)fl;
    return snprintf(buf, len, "%lld%s", (long long)n, suf ? suf : "");
}
#define _PATH_UFSSUSPEND "/dev/null"
#define UFSSUSPEND 0
#define UFSRESUME 0
static inline int chkdoreload(struct statfs *s, void (*fn)(const char *, ...)) { (void)s; (void)fn; return 0; }
