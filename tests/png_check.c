/*
 * png_check.c - automatyczna analiza zrzutu ekranu GUI.
 *
 * Sprawdza, że zrzut nie jest pusty ani jednolity, że widać pasek nagłówka,
 * kartę interfejsu, kolorowe segmenty mapy i jasne piksele tekstu.
 * Dzięki temu test GUI nie opiera się wyłącznie na fakcie uruchomienia Xvfb.
 */
#include <cairo.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void
check(int condition, const char *description, const char *detail)
{
	if (condition) {
		printf("PNG OK   %s (%s)\n", description, detail);
	} else {
		failures++;
		printf("PNG FAIL %s (%s)\n", description, detail);
	}
}

int
main(int argc, char **argv)
{
	cairo_surface_t *surface;
	cairo_status_t status;
	unsigned char *data;
	int width, height, stride;
	int expected_w = 0, expected_h = 0;
	int x, y;
	unsigned char seen[32768];
	int colors = 0;
	double lum_sum = 0.0, lum_sq = 0.0;
	uint64_t pixels;
	int header = 0, card = 0, orange = 0, bright = 0;
	char detail[128];

	if (argc < 2) {
		fprintf(stderr, "Użycie: %s plik.png [szerokość wysokość]\n",
		    argv[0]);
		return 2;
	}
	if (argc >= 4) {
		expected_w = atoi(argv[2]);
		expected_h = atoi(argv[3]);
	}
	surface = cairo_image_surface_create_from_png(argv[1]);
	status = cairo_surface_status(surface);
	if (status != CAIRO_STATUS_SUCCESS) {
		fprintf(stderr, "Nie można wczytać %s: %s\n", argv[1],
		    cairo_status_to_string(status));
		cairo_surface_destroy(surface);
		return 2;
	}
	width = cairo_image_surface_get_width(surface);
	height = cairo_image_surface_get_height(surface);
	(void)cairo_image_surface_get_format(surface);
	data = cairo_image_surface_get_data(surface);
	stride = cairo_image_surface_get_stride(surface);

	snprintf(detail, sizeof detail, "%dx%d", width, height);
	if (expected_w > 0) {
		check(width == expected_w && height == expected_h,
		    "rozmiar zrzutu", detail);
	} else {
		check(width > 100 && height > 100, "rozmiar zrzutu", detail);
	}
	if (data == NULL) {
		printf("PNG FAIL brak danych obrazu\n");
		cairo_surface_destroy(surface);
		return 1;
	}
	memset(seen, 0, sizeof seen);
	pixels = (uint64_t)width * (uint64_t)height;
	for (y = 0; y < height; y++) {
		const uint32_t *row = (const uint32_t *)(data + y * stride);

		for (x = 0; x < width; x++) {
			uint32_t p = row[x];
			int r = (int)((p >> 16) & 0xff);
			int g = (int)((p >> 8) & 0xff);
			int b = (int)(p & 0xff);
			int lum = (r * 299 + g * 587 + b * 114) / 1000;
			int code = ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);

			if (!seen[code]) {
				seen[code] = 1;
				colors++;
			}
			lum_sum += lum;
			lum_sq += (double)lum * (double)lum;
			/* pasek nagłówka: #20262e */
			if (y < 90 && abs(r - 32) <= 14 && abs(g - 38) <= 14 &&
			    abs(b - 46) <= 16)
				header++;
			/* karty interfejsu: #1a1f26 */
			if (y > 200 && y < height - 120 && abs(r - 26) <= 8 &&
			    abs(g - 31) <= 8 && abs(b - 38) <= 10)
				card++;
			/* segmenty mapy: ciepłe pomarańcze/brązy */
			if (r > 150 && r > g + 35 && g > 55 && g < 190 &&
			    b < 130)
				orange++;
			/* jasny tekst i obramowania */
			if (r > 200 && g > 200 && b > 200)
				bright++;
		}
	}

	{
		double mean = lum_sum / (double)pixels;
		double variance = lum_sq / (double)pixels - mean * mean;
		double stddev = variance > 0 ? sqrt(variance) : 0.0;

		snprintf(detail, sizeof detail, "%.1f", stddev);
		check(stddev > 6.0, "zróżnicowanie jasności", detail);
		snprintf(detail, sizeof detail, "%d", colors);
		check(colors > 40, "liczba kolorów", detail);
	}
	snprintf(detail, sizeof detail, "%d px", header);
	check(header > 5000, "widoczny pasek nagłówka", detail);
	snprintf(detail, sizeof detail, "%d px", card);
	check(card > 5000, "widoczne karty interfejsu", detail);
	snprintf(detail, sizeof detail, "%d px", orange);
	check(orange > 300, "widoczne segmenty mapy partycji", detail);
	snprintf(detail, sizeof detail, "%d px", bright);
	check(bright > 500, "widoczny jasny tekst/interfejs", detail);

	cairo_surface_destroy(surface);
	if (failures != 0) {
		printf("PNG_CHECK FAIL\n");
		return 1;
	}
	printf("PNG_CHECK PASS\n");
	return 0;
}
