#include <stddef.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <sys/stat.h>
#define __RCSID(x)
#define __COPYRIGHT(x)
#define __nothing ((void)0)
struct dkwedge_info { uint64_t dkw_size; };
#define DIOCGWEDGEINFO 0
static inline const char *getfsspecname(char *buf, size_t len, const char *s) { strlcpy(buf, s, len); return buf; }
static inline const char *getdiskrawname(char *buf, size_t len, const char *s) { strlcpy(buf, s, len); return buf; }
