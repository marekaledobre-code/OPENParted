/*
 * identity.c - tożsamość nośnika liczona z surowych sektorów (K-02).
 *
 * Nie używa nazwy urządzenia, rozmiaru ani tablicy partycji jako jedynego
 * kryterium. Hash obejmuje: sektor 0 (MBR wraz z kodem rozruchowym i
 * sygnaturą), oba nagłówki GPT i obie tablice wpisów oraz sektory disklabel
 * znalezione pod początkiem partycji. Ten sam algorytm działa dla obrazów
 * plików, vnd i fizycznych dysków, więc plan można zweryfikować na dokładnie
 * tym deskryptorze, na którym wykonywany jest zapis.
 */
#include "pm_identity.h"

#include "pm_model.h"

#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PM_DISKMAGIC 0x82564557U
#define PM_IDENTITY_MAX_ENTRIES (16U * 1024U * 1024U)
#define PM_IDENTITY_HDR "OPENPARTED-MEDIUM-1"
#define PM_IDENTITY_MODEL_HDR "OPENPARTED-MODEL-1"

/* ------------------------------------------------------------------ */
/* SHA-256 (FIPS 180-4)                                                */
/* ------------------------------------------------------------------ */

typedef struct {
	uint32_t h[8];
	uint64_t total;
	unsigned char buf[64];
	size_t used;
} sha256_ctx;

static uint32_t
ror32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32 - n));
}

static void
sha256_block(sha256_ctx *c, const unsigned char *p)
{
	static const uint32_t k[64] = {
		0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
		0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
		0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
		0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
		0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
		0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
		0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
		0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
		0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
		0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
		0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
		0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
		0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
		0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
		0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
		0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
	};
	uint32_t w[64];
	uint32_t a, b, cc, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++) {
		w[i] = ((uint32_t)p[i * 4] << 24) |
		    ((uint32_t)p[i * 4 + 1] << 16) |
		    ((uint32_t)p[i * 4 + 2] << 8) |
		    (uint32_t)p[i * 4 + 3];
	}
	for (i = 16; i < 64; i++) {
		uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^
		    (w[i - 15] >> 3);
		uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^
		    (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
	e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
	for (i = 0; i < 64; i++) {
		uint32_t s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = h + s1 + ch + k[i] + w[i];
		uint32_t s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = s0 + maj;

		h = g; g = f; f = e; e = d + t1;
		d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
	c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void
sha256_init(sha256_ctx *c)
{
	c->h[0] = 0x6a09e667U; c->h[1] = 0xbb67ae85U;
	c->h[2] = 0x3c6ef372U; c->h[3] = 0xa54ff53aU;
	c->h[4] = 0x510e527fU; c->h[5] = 0x9b05688cU;
	c->h[6] = 0x1f83d9abU; c->h[7] = 0x5be0cd19U;
	c->total = 0;
	c->used = 0;
}

static void
sha256_update(sha256_ctx *c, const void *data, size_t len)
{
	const unsigned char *p = data;

	c->total += len;
	while (len > 0) {
		size_t take = 64 - c->used;

		if (take > len)
			take = len;
		memcpy(c->buf + c->used, p, take);
		c->used += take;
		p += take;
		len -= take;
		if (c->used == 64) {
			sha256_block(c, c->buf);
			c->used = 0;
		}
	}
}

static void
sha256_final(sha256_ctx *c, unsigned char out[32])
{
	uint64_t bits = c->total * 8;
	unsigned char pad[72];
	size_t padlen;
	unsigned char lenb[8];
	int i;

	pad[0] = 0x80;
	padlen = (c->used < 56) ? (56 - c->used) : (120 - c->used);
	memset(pad + 1, 0, padlen - 1);
	sha256_update(c, pad, padlen);
	for (i = 0; i < 8; i++)
		lenb[i] = (unsigned char)(bits >> (56 - i * 8));
	sha256_update(c, lenb, sizeof lenb);
	for (i = 0; i < 8; i++) {
		out[i * 4] = (unsigned char)(c->h[i] >> 24);
		out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
		out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
		out[i * 4 + 3] = (unsigned char)c->h[i];
	}
}

void
pm_sha256(const void *data, size_t len, unsigned char digest[32])
{
	sha256_ctx c;

	sha256_init(&c);
	sha256_update(&c, data, len);
	sha256_final(&c, digest);
}

void
pm_sha256_hex(const unsigned char digest[32], char *out, size_t outlen)
{
	static const char hex[] = "0123456789abcdef";
	size_t i;

	if (out == NULL || outlen == 0)
		return;
	if (outlen < 65) {
		out[0] = '\0';
		return;
	}
	for (i = 0; i < 32; i++) {
		out[i * 2] = hex[digest[i] >> 4];
		out[i * 2 + 1] = hex[digest[i] & 15];
	}
	out[64] = '\0';
}

/* ------------------------------------------------------------------ */
/* pomocnicze                                                          */
/* ------------------------------------------------------------------ */

static void
put_u32(sha256_ctx *c, uint32_t v)
{
	unsigned char b[4];

	b[0] = (unsigned char)v;
	b[1] = (unsigned char)(v >> 8);
	b[2] = (unsigned char)(v >> 16);
	b[3] = (unsigned char)(v >> 24);
	sha256_update(c, b, sizeof b);
}

static void
put_u64(sha256_ctx *c, uint64_t v)
{
	unsigned char b[8];
	int i;

	for (i = 0; i < 8; i++)
		b[i] = (unsigned char)(v >> (i * 8));
	sha256_update(c, b, sizeof b);
}

static uint32_t
rd32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd64(const unsigned char *p)
{
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int
pread_all(int fd, void *buf, size_t len, uint64_t off)
{
	unsigned char *p = buf;
	size_t done = 0;

	while (done < len) {
		ssize_t n = pread(fd, p + done, len - done,
		    (off_t)(off + done));

		if (n <= 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

/*
 * Czy pod offsetem leży sektor disklabel OpenBSD? Jeśli tak, dopisuje go
 * do hasha. To wiąże tożsamość z etykietą (DUID, suma kontrolna, wpisy),
 * a nie tylko z tablicą partycji.
 */
static int
hash_label_if_present(sha256_ctx *c, int fd, uint64_t off, uint64_t total)
{
	unsigned char buf[512];

	if (off > total || total - off < sizeof buf)
		return 0;
	if (pread_all(fd, buf, sizeof buf, off) != 0)
		return 0;
	if (rd32(buf) != PM_DISKMAGIC)
		return 0;
	sha256_update(c, buf, sizeof buf);
	return 1;
}

/*
 * Hashuje sektory disklabel zależnie od schematu: dla MBR sprawdza start
 * każdego wpisu, dla GPT start każdej partycji. Nie wymaga modelu, więc
 * ten sam kod działa w pomocniku, backendzie i dla obrazów.
 */
static void
hash_labels_for_mbr(sha256_ctx *c, int fd, const unsigned char *sec0,
    uint32_t ss, uint64_t total)
{
	int i;

	for (i = 0; i < 4; i++) {
		const unsigned char *e = sec0 + 446 + i * 16;
		uint64_t start = (uint64_t)rd32(e + 8) * ss;

		if (e[4] == 0 || start == 0)
			continue;
		(void)hash_label_if_present(c, fd, start + 512, total);
	}
}

static void
hash_labels_for_gpt(sha256_ctx *c, int fd, const unsigned char *entries,
    uint32_t count, uint32_t esize, uint32_t ss, uint64_t total)
{
	uint32_t i;

	for (i = 0; i < count; i++) {
		const unsigned char *e = entries + (size_t)i * esize;
		uint64_t first = rd64(e + 32);

		if (first == 0)
			continue;
		(void)hash_label_if_present(c, fd, first * ss + 512, total);
	}
}

/*
 * Surowe urządzenia znakowe OpenBSD wymagają odczytów wyrównanych do sektora.
 * Sprawdzamy pełny ostatni sektor i próbujemy odczytać następny. Krótki
 * odczyt ostatniego sektora oznacza mniejszy nośnik; błąd I/O nie jest
 * traktowany jako dowód mniejszej pojemności ani jako sukces.
 */
int
pm_identity_check_capacity_fd(int fd, uint64_t total_bytes,
    uint32_t sector_size, char *err, size_t errlen)
{
	unsigned char buf[4096];
	ssize_t n;

	if (fd < 0 || (sector_size != 512 && sector_size != 4096) ||
	    total_bytes < (uint64_t)sector_size * 2 ||
	    total_bytes % sector_size != 0 || total_bytes > INT64_MAX) {
		snprintf(err, errlen, "Nieprawidłowa geometria do sprawdzenia granic");
		return -1;
	}
	n = pread(fd, buf, sector_size, (off_t)(total_bytes - sector_size));
	if (n >= 0 && n < (ssize_t)sector_size) {
		snprintf(err, errlen, "Nośnik jest mniejszy niż wynika z planu");
		return -1;
	}
	if (n < 0) {
		snprintf(err, errlen,
		    "Nie można odczytać ostatniego sektora nośnika: %s",
		    strerror(errno));
		return -1;
	}
	n = pread(fd, buf, sector_size, (off_t)total_bytes);
	if (n > 0) {
		snprintf(err, errlen, "Nośnik jest większy niż wynika z planu");
		return -1;
	}
	if (n < 0 && errno != EINVAL && errno != ENXIO) {
		snprintf(err, errlen, "Nie można potwierdzić końca nośnika: %s",
		    strerror(errno));
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* tożsamość nośnika                                                   */
/* ------------------------------------------------------------------ */

int
pm_identity_medium_fd(int fd, uint64_t total_bytes, uint32_t sector_size,
    char *out, size_t outlen, char *err, size_t errlen)
{
	sha256_ctx c;
	unsigned char digest[32];
	unsigned char *sec0 = NULL;
	unsigned char *hdr = NULL;
	unsigned char *entries = NULL;
	unsigned char *bhdr = NULL;
	unsigned char *bentries = NULL;
	uint64_t total_sectors;
	int rc = -1;

	if (out == NULL || outlen < PM_IDENTITY_LEN) {
		if (err != NULL)
			snprintf(err, errlen, "Bufor tożsamości jest za mały");
		return -1;
	}
	out[0] = '\0';
	if (fd < 0 || (sector_size != 512 && sector_size != 4096) ||
	    total_bytes < (uint64_t)sector_size * 2) {
		if (err != NULL)
			snprintf(err, errlen, "Nieprawidłowa geometria nośnika");
		return -1;
	}
	total_sectors = total_bytes / sector_size;
	sec0 = malloc(sector_size);
	hdr = malloc(sector_size);
	if (sec0 == NULL || hdr == NULL) {
		if (err != NULL)
			snprintf(err, errlen, "Brak pamięci");
		goto done;
	}
	if (pread_all(fd, sec0, sector_size, 0) != 0) {
		if (err != NULL)
			snprintf(err, errlen, "Nie można odczytać sektora 0: %s",
			    strerror(errno));
		goto done;
	}
	sha256_init(&c);
	sha256_update(&c, PM_IDENTITY_HDR, strlen(PM_IDENTITY_HDR));
	put_u64(&c, total_bytes);
	put_u32(&c, sector_size);
	sha256_update(&c, sec0, sector_size);
	/* Etykieta całego nośnika (schemat NONE) leży pod offsetem 512. */
	(void)hash_label_if_present(&c, fd, 512, total_bytes);

	/* GPT: nagłówek główny, wpisy, nagłówek zapasowy i wpisy zapasowe. */
	if (sector_size <= total_bytes - (uint64_t)sector_size &&
	    pread_all(fd, hdr, sector_size, sector_size) == 0 &&
	    memcmp(hdr, "EFI PART", 8) == 0) {
		uint32_t hsize = rd32(hdr + 12);
		uint64_t alt = rd64(hdr + 32);
		uint64_t elba = rd64(hdr + 72);
		uint32_t count = rd32(hdr + 80);
		uint32_t esize = rd32(hdr + 84);
		uint64_t elen;

		if (hsize < 92 || hsize > sector_size || count == 0 ||
		    count > 4096 || esize < 128 || esize > 1024 ||
		    (esize % 8) != 0) {
			if (err != NULL)
				snprintf(err, errlen,
				    "GPT: nieprawidłowe pola nagłówka");
			goto done;
		}
		elen = (uint64_t)count * esize;
		if (elen == 0 || elen > PM_IDENTITY_MAX_ENTRIES ||
		    elba < 2 || elba >= total_sectors || alt < elba ||
		    alt >= total_sectors) {
			if (err != NULL)
				snprintf(err, errlen,
				    "GPT: tablice poza granicami nośnika");
			goto done;
		}
		{
			uint64_t bentries_lba = alt - (elen + sector_size - 1) /
			    sector_size;

			if (bentries_lba <= elba) {
				if (err != NULL)
					snprintf(err, errlen,
					    "GPT: brak miejsca na kopię wpisów");
				goto done;
			}
			entries = malloc((size_t)elen);
			bhdr = malloc(sector_size);
			bentries = malloc((size_t)elen);
			if (entries == NULL || bhdr == NULL ||
			    bentries == NULL) {
				if (err != NULL)
					snprintf(err, errlen, "Brak pamięci");
				goto done;
			}
			if (pread_all(fd, entries, (size_t)elen,
			    elba * sector_size) != 0 ||
			    pread_all(fd, bhdr, sector_size,
			    alt * sector_size) != 0 ||
			    pread_all(fd, bentries, (size_t)elen,
			    bentries_lba * sector_size) != 0) {
				if (err != NULL)
					snprintf(err, errlen,
					    "GPT: nie można odczytać tablic");
				goto done;
			}
			sha256_update(&c, hdr, sector_size);
			sha256_update(&c, entries, (size_t)elen);
			sha256_update(&c, bhdr, sector_size);
			sha256_update(&c, bentries, (size_t)elen);
			hash_labels_for_gpt(&c, fd, entries, count, esize,
			    sector_size, total_bytes);
		}
	} else {
		hash_labels_for_mbr(&c, fd, sec0, sector_size, total_bytes);
	}

	sha256_final(&c, digest);
	pm_sha256_hex(digest, out, outlen);
	rc = 0;
done:
	free(sec0);
	free(hdr);
	free(entries);
	free(bhdr);
	free(bentries);
	return rc;
}

/* ------------------------------------------------------------------ */
/* tożsamość modelowa (fallback)                                       */
/* ------------------------------------------------------------------ */

static int
guid_present(const char *g)
{
	return g != NULL && g[0] != '\0' &&
	    strcmp(g, "00000000-0000-0000-0000-000000000000") != 0;
}

static int
part_stable(const PmPartition *p)
{
	size_t i;

	if (guid_present(p->unique_guid))
		return 1;
	for (i = 0; i < p->child_count; i++) {
		if (part_stable(&p->children[i]))
			return 1;
	}
	return 0;
}

static void
hash_part(sha256_ctx *c, const PmPartition *p)
{
	size_t i;

	sha256_update(c, p->id, strlen(p->id));
	sha256_update(c, p->type, strlen(p->type));
	sha256_update(c, p->type_guid, strlen(p->type_guid));
	sha256_update(c, p->unique_guid, strlen(p->unique_guid));
	put_u64(c, p->kind);
	put_u64(c, p->index);
	put_u64(c, p->start);
	put_u64(c, p->size);
	put_u32(c, p->mbr_type);
	put_u64(c, p->child_count);
	for (i = 0; i < p->child_count; i++)
		hash_part(c, &p->children[i]);
}

int
pm_identity_model(const PmDisk *disk, char *out, size_t outlen)
{
	const PmDisk *d = disk;
	sha256_ctx c;
	unsigned char digest[32];
	int stable = 0;
	size_t i;

	if (d == NULL || out == NULL || outlen < PM_IDENTITY_LEN)
		return -1;
	if (d->duid[0] != '\0' || guid_present(d->gpt_disk_guid))
		stable = 1;
	for (i = 0; i < d->part_count; i++) {
		if (part_stable(&d->parts[i])) {
			stable = 1;
			break;
		}
	}
	/* Brak trwałego identyfikatora: nośnik jest niejednoznaczny. */
	if (!stable)
		return -1;
	sha256_init(&c);
	sha256_update(&c, PM_IDENTITY_MODEL_HDR,
	    strlen(PM_IDENTITY_MODEL_HDR));
	put_u32(&c, (uint32_t)d->scheme);
	put_u32(&c, d->sector_size);
	put_u64(&c, d->total_sectors);
	put_u64(&c, d->size);
	sha256_update(&c, d->duid, strlen(d->duid));
	sha256_update(&c, d->gpt_disk_guid, strlen(d->gpt_disk_guid));
	put_u64(&c, d->part_count);
	for (i = 0; i < d->part_count; i++)
		hash_part(&c, &d->parts[i]);
	sha256_final(&c, digest);
	pm_sha256_hex(digest, out, outlen);
	return 0;
}

int
pm_identity_label_geometry(const char *text, uint32_t *sector_size,
    uint64_t *total_sectors)
{
	const char *p = text;
	int have_ss = 0, have_total = 0;

	if (text == NULL || sector_size == NULL || total_sectors == NULL)
		return -1;
	while (*p != '\0') {
		const char *nl = strchr(p, '\n');
		size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
		char line[128];
		const char *q = p;
		size_t n;

		while (q < p + len && (*q == ' ' || *q == '	'))
			q++;
		n = (size_t)(p + len - q);
		if (n >= sizeof line)
			n = sizeof line - 1;
		memcpy(line, q, n);
		line[n] = '\0';
		if (strncmp(line, "bytes/sector:", 13) == 0 ||
		    strncmp(line, "sectorsize:", 11) == 0) {
			const char *vptr = line + (line[0] == 'b' ? 13 : 11);
			unsigned long v = strtoul(vptr, NULL, 10);

			if (v >= 512 && v <= 4096) {
				*sector_size = (uint32_t)v;
				have_ss = 1;
			}
		} else if (strncmp(line, "total sectors:", 14) == 0) {
			unsigned long long v = strtoull(line + 14, NULL, 10);

			if (v >= 2) {
				*total_sectors = (uint64_t)v;
				have_total = 1;
			}
		}
		if (nl == NULL)
			break;
		p = nl + 1;
	}
	return (have_ss && have_total) ? 0 : -1;
}

int
pm_identity_valid(const char *id)
{
	size_t i;

	if (id == NULL || strlen(id) != 64)
		return 0;
	for (i = 0; i < 64; i++) {
		char ch = id[i];

		if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
			return 0;
	}
	return 1;
}

int
pm_identity_equal(const char *a, const char *b)
{
	unsigned char diff = 0;
	size_t i;

	if (!pm_identity_valid(a) || !pm_identity_valid(b))
		return 0;
	for (i = 0; i < 64; i++)
		diff |= (unsigned char)(a[i] ^ b[i]);
	return diff == 0;
}
