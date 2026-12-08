/*
 * Host renderer for the e-paper dashboard.
 *
 * Paints the same MONO01 framebuffer the firmware paints, from code
 * extracted verbatim out of app/src/display.c (see extract.sh), and
 * writes it as a 1-bit PBM. The payload goes through the real
 * dashboard.c and Zephyr's real json_obj_parse(), so what lands on the
 * panel is what lands in the picture.
 *
 * build: see build.sh
 * usage: ./render '{"steps":4100,"weight":5322,...}' [out.pbm]
 */

#include <zephyr/kernel.h> /* ARRAY_SIZE and friends, via the host shim */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dashboard.h"

/* Geometry is the firmware's, not this file's. build.sh reads width and
 * height out of app/app.overlay -- the same devicetree the panel driver
 * compiles against -- and passes them here, so a panel re-spec can never
 * leave the host renderer painting a stale frame. It used to hardcode 256,
 * and kept painting 256 happily after the glass turned out to be 250. */
#ifndef EPD_WIDTH
#error "build.sh must pass -DEPD_WIDTH from app/app.overlay"
#endif
#ifndef EPD_HEIGHT
#error "build.sh must pass -DEPD_HEIGHT from app/app.overlay (height & ~7)"
#endif

/* The drawing code asks the driver model for the panel and pushes the
 * frame over SPI; on the host neither happens. */
struct device;
#define DT_CHOSEN(node)        0
#define DEVICE_DT_GET(node)    ((const struct device *)0)

static uint8_t fb[EPD_WIDTH * EPD_HEIGHT / 8];

static int draw_with_retry(const struct device *disp)
{
	(void)disp; /* painted, not shipped */
	return 0;
}

#include "display_drawing.inc"

/*
 * MONO01 / VTILED: the framebuffer is not a raster. fb[(y/8)*W + x] holds
 * 8 vertical pixels at column x, MSB = the top of that 8-row band. A PBM
 * needs 8 horizontal pixels per byte, so the bytes have to be
 * transposed -- writing fb out linearly, as if it were a raster, scrambles
 * every glyph into stripes.
 */
static void dump_pbm(const char *path)
{
	FILE *f = fopen(path, "wb");

	if (f == NULL) {
		perror(path);
		exit(1);
	}

	/* PBM P4: rows top to bottom, MSB = leftmost pixel, 1 = black.
	 * MONO01: a set bit is white, hence the inversion. */
	fprintf(f, "P4\n%d %d\n", EPD_WIDTH, EPD_HEIGHT);

	for (int y = 0; y < EPD_HEIGHT; y++) {
		uint8_t bit = 0x80U >> (y % 8);

		/* PBM pads every row to a byte boundary, and the panel's
		 * source count (250) is not a multiple of 8, so the last
		 * byte of a row carries 2 pixels and 6 padding bits.
		 * Iterating EPD_WIDTH/8 times -- which is what this did --
		 * drops the tail columns of every row and leaves the file
		 * short, which only pnmtopng noticed. */
		for (int byte = 0; byte < (EPD_WIDTH + 7) / 8; byte++) {
			uint8_t out = 0;

			for (int b = 0; b < 8; b++) {
				int x = byte * 8 + b;

				if (x < EPD_WIDTH &&
				    !(fb[(y / 8) * EPD_WIDTH + x] & bit)) {
					out |= 0x80U >> b; /* black */
				}
			}
			fwrite(&out, 1, 1, f);
		}
	}

	fclose(f);

	/* The framebuffer exactly as the driver sees it, so a checker can
	 * decode it independently and confirm the transpose above. */
	char raw[256];
	snprintf(raw, sizeof(raw), "%s.raw", path);
	f = fopen(raw, "wb");
	if (f != NULL) {
		fwrite(fb, 1, sizeof(fb), f);
		fclose(f);
	}
}

/*
 * Text preview straight out of the framebuffer, for eyeballing the
 * layout in a terminal. Uses the same tile mapping as set_px().
 */
static void dump_preview(void)
{
	for (int y = 0; y < EPD_HEIGHT; y++) {
		for (int x = 0; x < EPD_WIDTH; x++) {
			bool white = fb[(y / 8) * EPD_WIDTH + x] &
				     (0x80U >> (y % 8));

			putchar(white ? '.' : '#');
		}
		putchar('\n');
	}
}

int main(int argc, char **argv)
{
	struct dashboard_data dash = { 0 };
	const char *payload = argc > 1 ? argv[1] : "";
	const char *out = argc > 2 ? argv[2] : "panel.pbm";
	char buf[256];
	size_t len = strlen(payload);

	if (strcmp(payload, "--font-test") == 0) {
		/* Digits and the five glyphs that need the font's 8th row
		 * (the descender row), so the checker can confirm bit 7 is
		 * painted and not silently dropped. */
		static const char digits[] = "0123456789";
		static const char desc[] = "gpqy,";

		memset(fb, 0xff, sizeof(fb));
		for (size_t i = 0; i < strlen(digits); i++) {
			text_clip((int)(i * 6), 0, &(digits[i]), 1);
		}
		for (size_t i = 0; i < strlen(desc); i++) {
			text_clip((int)(i * 6), 9, &(desc[i]), 1);
		}
		dump_pbm(out);
		printf("wrote %s (font test)\n", out);
		return 0;
	}

	if (len >= sizeof(buf)) {
		fprintf(stderr, "payload too long\n");
		return -E2BIG;
	}
	memcpy(buf, payload, len + 1);

	if (dashboard_parse(buf, len, &dash) != 0) {
		fprintf(stderr, "payload rejected by dashboard_parse\n");
		return 1;
	}

	if (draw_dashboard(&dash) != 0) {
		fprintf(stderr, "draw_dashboard failed\n");
		return 1;
	}

	dump_pbm(out);
	printf("wrote %s (%dx%d, %zu bytes of framebuffer)\n",
	       out, EPD_WIDTH, EPD_HEIGHT, sizeof(fb));

	if (getenv("RENDER_PREVIEW")) {
		dump_preview();
	}

	return 0;
}
