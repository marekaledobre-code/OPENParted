#include <stdlib.h>
void ffs_sb_swap(void *a, void *b) { (void)a; (void)b; abort(); }
void ffs_cg_swap(void *a, void *b, void *c) { (void)a; (void)b; (void)c; abort(); }
void ffs_csum_swap(void *a, void *b, int c) { (void)a; (void)b; (void)c; abort(); }
void ffs_dinode1_swap(void *a, void *b) { (void)a; (void)b; abort(); }
void ffs_dinode2_swap(void *a, void *b) { (void)a; (void)b; abort(); }
