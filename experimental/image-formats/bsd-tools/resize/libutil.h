#include <util.h>
#include <stdlib.h>
static inline int expand_number(const char *s, uint64_t *v) {
    char *e = NULL;
    unsigned long long n = strtoull(s, &e, 10);
    if (!e || e == s || *e) return -1;
    *v = (uint64_t)n;
    return 0;
}
