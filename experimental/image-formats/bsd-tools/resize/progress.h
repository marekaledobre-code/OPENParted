#ifndef PROGRESS_H
#define PROGRESS_H
static inline void progress_init(void) {}
static inline void progress_switch(int x) { (void)x; }
static inline void progress_ttywidth(int x) { (void)x; }
static inline void progress_bar(const char *a, const char *b, off_t c, off_t d) { (void)a;(void)b;(void)c;(void)d; }
static inline void progress_done(void) {}
#endif
