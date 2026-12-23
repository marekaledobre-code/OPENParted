// SPDX-License-Identifier: GPL-2.0
#include "openbsd.h"
#include "platform.h"
#include <sys/sysctl.h>
static void regular(char *p) {
	struct stat s;
	if (lstat(p,&s) || !S_ISREG(s.st_mode) || s.st_nlink!=1 || s.st_uid!=getuid())
		errx(1,"private regular image required");
}
int platform_check_ismounted(char *p,char *b,struct stat *s,int v) { regular(p); return 0; }
int platform_check_iswritable(char *p,char *b,struct stat *s) {regular(p); return access(p,W_OK)==0;}
void platform_set_blocksize(int fd,char *p,dev_t d,int bs,bool fatal){errx(1,"devices unsupported");}
int platform_flush_device(int fd,dev_t d){return fsync(fd);}
int platform_direct_blockdev(void){return 0;}
int platform_align_blockdev(void){return 4096;}
void platform_findsizes(char *p,int fd,long long *sz,int *bs) {
	struct stat s;
	if(fstat(fd,&s)||!S_ISREG(s.st_mode)) errx(1,"regular image required");
	*sz=s.st_size/512; *bs=512;
}
int platform_nproc(void){return sysconf(_SC_NPROCESSORS_ONLN);}
unsigned long platform_physmem(void){return sysconf(_SC_PHYS_PAGES)*(getpagesize()/1024);}
