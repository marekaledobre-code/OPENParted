#include "fb_fsck_compat.h"
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>
#include <libufs.h>
#include "fsck.h"

off_t fb_fsck_part_ofs = 0;


int suj_check(const char *filesys) {
	fprintf(stderr, "%s: SU+J journal check not supported in offline fsck_freebsd\n", filesys);
	return -1;
}
void gjournal_check(const char *filesys) {
	fprintf(stderr, "%s: gjournal check not supported in offline fsck_freebsd\n", filesys);
	exit(8);
}
int ufs_disk_close(struct uufsd *d) {
	if (d->d_fd >= 0) { close(d->d_fd); d->d_fd = -1; }
	return 0;
}
