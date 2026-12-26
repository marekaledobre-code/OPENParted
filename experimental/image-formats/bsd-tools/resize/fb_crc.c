#include <stddef.h>
#include <stdint.h>

static uint32_t fb_crc32c_tab[256];
static int fb_crc32c_ready = 0;

uint32_t
calculate_crc32c(uint32_t crc, const void *p, size_t n)
{
	const unsigned char *s = (const unsigned char *)p;
	if (!fb_crc32c_ready) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int j = 0; j < 8; j++)
				c = (c & 1U) ? (0x82F63B78U ^ (c >> 1)) : (c >> 1);
			fb_crc32c_tab[i] = c;
		}
		fb_crc32c_ready = 1;
	}
	for (size_t i = 0; i < n; i++)
		crc = fb_crc32c_tab[(crc ^ s[i]) & 0xffU] ^ (crc >> 8);
	return crc;
}
int ufs_disk_write(void *d) { (void)d; return 0; }
