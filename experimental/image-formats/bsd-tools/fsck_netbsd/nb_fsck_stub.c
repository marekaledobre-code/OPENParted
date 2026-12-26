#include "nb_fsck_compat.h"
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>
#include "fsck.h"
#include "extern.h"

off_t fsck_part_ofs = 0;

int iswapbl = 0;
int check_wapbl(void) { return 0; }
void replay_wapbl(void) {}
void cleanup_wapbl(void) {}
int read_wapbl(char *b, long s, daddr_t blk) { (void)b; (void)s; (void)blk; return 0; }
int is_journal_inode(ino_t ino) { (void)ino; return 0; }
void ffs_appleufs_set(struct appleufslabel *a, const char *b, time_t c, uint8_t d) { (void)a;(void)b;(void)c;(void)d; }
int ffs_appleufs_validate(const char *a, const struct appleufslabel *b, struct appleufslabel *c) { (void)a;(void)b;(void)c; return -1; }
uint16_t ffs_appleufs_cksum(const struct appleufslabel *a) { (void)a; return 0; }
int quota2_check_doquota(void) { return 0; }
int quota2_check_inode(int t) { (void)t; return 0; }
int quota2_check_usage(int t) { (void)t; return 0; }
void quota2_addfreeq2e(int t, void *a, daddr_t b, int c, int d) { (void)t;(void)a;(void)b;(void)c;(void)d; }
