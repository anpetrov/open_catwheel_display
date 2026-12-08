#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "display.h"

LOG_MODULE_REGISTER(display, LOG_LEVEL_INF);

static const struct gpio_dt_spec busy_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(epd), busy_gpios);
static const struct gpio_dt_spec rst_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(dbi), reset_gpios);
/* DC and the SPIM are the panel's remaining inputs once RST is gone:
 * releasing RST switches the HAT's LDO off, but the MCU keeps driving
 * DC/SCK/MOSI/CS into the level shifter, which can back-power the
 * panel through its input ESD diodes. See epd_power_off(). */
static const struct gpio_dt_spec dc_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(dbi), dc_gpios);
static const struct device *const epd_spi = DEVICE_DT_GET(DT_NODELABEL(spi22));

/* Release the whole SPI bus when the HAT is "powered off", so the
 * only thing that can hold the panel alive is gone. Set to 0 to
 * compare against the old behaviour. */
#define EPD_RELEASE_BUS 1

/*
 * BUSY is the only signal that comes back from the panel, and
 * until 2026-11-27 nothing in the app ever checked it after
 * triggering a refresh -- a lost activation was completely
 * silent (all writes return 0, SPI is write-only). These two
 * helpers are the fix for that: every refresh is now verified.
 *
 * wait_busy_low: BUSY low, bounded, so a stuck BUSY can never
 * hang the app (the old epd_power_off waited forever).
 *
 * wait_refresh_done: after a master activation the panel MUST
 * drive BUSY high (it is refreshing) and then low (done).
 * - BUSY never goes high: the activation was ignored -- the
 *   panel was not listening (not reset, not powered, or the
 *   command was corrupted). Returns -ETIMEDOUT.
 * - BUSY stays high: the refresh is stuck (brownout mid-refresh
 *   is the usual suspect). Returns -EIO.
 * - BUSY high then low: the refresh really ran. Returns 0.
 *
 * Everything in here measures REAL elapsed time with
 * k_uptime_get(), and the log says so. It used to count loop
 * iterations (waited += 10 next to k_msleep(10)) and then print
 * the timeout it had been handed -- "BUSY still high after
 * 10000 ms" was true only if every k_msleep(10) really slept
 * 10 ms, and nothing in the log could tell a real 10 s wait from
 * a 10 ms one. That mattered on 2026-12-07, when three refreshes
 * in a row reported a 10 s wait inside the same wall-clock
 * second. Duration in every message below is now measured, so a
 * broken sleep shows up as "took 3 ms" instead of hiding.
 */

/* One BUSY watch: polls the pin and keeps the statistics that tell
 * the three failure modes apart. A refresh that is merely slower
 * than the timeout, a refresh that never ends, and a floating pin
 * all looked identical ("BUSY still high") when all we reported was
 * the outcome. highs/samples is the noise tell: a genuinely busy
 * panel reads high in every sample, a floating line reads a ragged
 * mix. */
struct busy_watch {
	int64_t t0;     /* uptime when the watch started */
	int highs;      /* samples that read high */
	int samples;    /* samples taken */
};

static void busy_watch_start(struct busy_watch *bw)
{
	bw->t0 = k_uptime_get();
	bw->highs = 0;
	bw->samples = 0;
}

/* Poll until BUSY == want, bounded by the time since the watch
 * started. Returns the measured ms at which it happened (>= 0),
 * -1 on timeout, or a -errno if the GPIO read itself failed
 * (which the old code silently treated as "not busy"). */
static int64_t busy_watch_until(struct busy_watch *bw, int want,
				int timeout_ms)
{
	while (true) {
		int level = gpio_pin_get_dt(&busy_gpio);

		if (level < 0) {
			return level;
		}
		bw->samples++;
		if (level > 0) {
			bw->highs++;
		}
		if (level == want) {
			return k_uptime_get() - bw->t0;
		}
		int64_t now = k_uptime_get() - bw->t0;

		if (now >= timeout_ms) {
			return -1;
		}
		k_msleep(10);
	}
}

/* Watch BUSY for a fixed window without acting on it -- used to
 * answer "does it EVER go low, if we just wait and do not cut the
 * power under it". */
static void busy_trace(const char *what, int window_ms)
{
	struct busy_watch bw;

	busy_watch_start(&bw);
	int64_t fell = busy_watch_until(&bw, 0, window_ms);

	LOG_INF("BUSY trace (%s): %s at %lld ms, %d/%d samples high over %d ms",
		what, fell >= 0 ? "went low" : "still high",
		fell >= 0 ? fell : (int64_t)window_ms, bw.highs, bw.samples,
		window_ms);
}

static int wait_busy_low(int timeout_ms, const char *what)
{
	struct busy_watch bw;

	busy_watch_start(&bw);
	int64_t at = busy_watch_until(&bw, 0, timeout_ms);

	if (at == -1) {
		LOG_ERR("BUSY still high after %lld ms measured waiting for %s "
			"(asked for %d ms), high in %d/%d samples",
			k_uptime_get() - bw.t0, what, timeout_ms,
			bw.highs, bw.samples);
		return -ETIMEDOUT;
	}
	if (at < 0) {
		return (int)at;
	}
	if (bw.highs > 0) {
		LOG_INF("BUSY low after %lld ms waiting for %s (%d/%d samples high)",
			at, what, bw.highs, bw.samples);
	}
	return 0;
}

/* A GDEY0213B74 full update is a few seconds at room temperature,
 * but the OTP waveform is temperature compensated -- cold panel,
 * longer groups. 10 s was tight enough that a slow-but-healthy
 * refresh looked identical to a dead one. */
#define BUSY_START_TIMEOUT_MS 2000
#define BUSY_DONE_TIMEOUT_MS 60000

static int wait_refresh_done(int timeout_high_ms, int timeout_low_ms)
{
	struct busy_watch bw;

	busy_watch_start(&bw);
	int64_t rise = busy_watch_until(&bw, 1, timeout_high_ms);

	if (rise == -1) {
		LOG_ERR("refresh never started: BUSY stayed low for %lld ms "
			"measured after activation (asked for %d ms), %d/%d "
			"samples high",
			k_uptime_get() - bw.t0, timeout_high_ms,
			bw.highs, bw.samples);
		return -ETIMEDOUT;
	}
	if (rise < 0) {
		return (int)rise;
	}

	int64_t fall = busy_watch_until(&bw, 0, (int)(rise + timeout_low_ms));

	if (fall == -1) {
		LOG_ERR("refresh stuck: BUSY high %lld ms after activation "
			"(asked for %d ms), rose at %lld ms, high in %d/%d "
			"samples -- the update started and never finished",
			k_uptime_get() - bw.t0, timeout_low_ms, rise,
			bw.highs, bw.samples);
		return -EIO;
	}
	if (fall < 0) {
		return (int)fall;
	}
	int64_t total = k_uptime_get() - bw.t0;

	LOG_INF("refresh done: BUSY high from %lld ms to %lld ms, %d/%d "
		"samples, %lld ms measured all together", rise, fall,
		bw.highs, bw.samples, total);
	return 0;
}

/* Sleep, and complain when the sleep did not last what it was told
 * to. Every timeout in this file is built out of these, so a
 * k_msleep() that returns early makes every wait a lie -- the
 * panel then gets milliseconds of the seconds its datasheet asks
 * for, and a reset pulse can be microseconds wide instead of
 * 20 ms. Silent when the kernel is behaving. */
static void nap(int ms, const char *why)
{
	int64_t t0 = k_uptime_get();

	k_msleep(ms);

	int64_t took = k_uptime_get() - t0;

	if (took < ms / 2 || took > 2 * (int64_t)ms + 5) {
		LOG_WRN("sleep of %d ms (%s) actually took %lld ms -- kernel "
			"tick is not what the waits assume", ms, why, took);
	}
}

#define EPD_WIDTH DT_PROP(DT_NODELABEL(epd), width)
/* SSD16xx only accepts whole 8-row pages (driver panel_h = height - height%8) */
#define EPD_HEIGHT (DT_PROP(DT_NODELABEL(epd), height) & ~7)

static uint8_t fb[EPD_WIDTH * EPD_HEIGHT / 8];

/*
 * VTILED layout -- this was the bug. The ssd16xx driver reports
 * SCREEN_INFO_MONO_VTILED | SCREEN_INFO_MONO_MSB_FIRST, i.e.
 * one octet is 8 pixels ordered VERTICALLY, MSB first. So a
 * pixel's byte is (y/8)*WIDTH + x, and its bit is 0x80 >> (y%8).
 * The old code used the normal horizontal layout
 * (byte = y*(WIDTH/8) + x/8, bit = 0x80 >> (x%8)), so the
 * driver sent the bytes straight to the panel and the panel
 * read each byte as 8 vertical pixels -- the pattern came out
 * scrambled: black band with stacked white blocks on one side,
 * fine horizontal stripes on the other (photo 2026-11-26).
 * MONO01: 0 = black, 1 = white, so black clears the bit.
 */
static void set_px(int x, int y, bool black)
{
	if (x < 0 || x >= EPD_WIDTH || y < 0 || y >= EPD_HEIGHT) {
		return;
	}
	uint8_t *byte = &fb[(y / 8) * EPD_WIDTH + x];
	uint8_t mask = 0x80U >> (y % 8);

	if (black) {
		*byte &= (uint8_t)~mask;
	} else {
		*byte |= mask;
	}
}

static void fill_rect(int x0, int y0, int x1, int y1, bool black)
{
	for (int y = y0; y <= y1; y++) {
		for (int x = x0; x <= x1; x++) {
			set_px(x, y, black);
		}
	}
}

/*
 * Full printable ASCII font -- Adafruit's classic glcdfont, 95 glyphs
 * (0x20 space .. 0x7E tilde), 5 bytes each, one byte per column, bit 0
 * = top row. The cell is 5 x 8: rows 0..6 carry the body of every
 * glyph, and row 7 (bit 7) is the descender row that ",", "g", "p",
 * "q" and "y" need -- skipping it draws "g" as "q", "p" with a stubby
 * stem and "y" as a "v" with a loose leg. 475 bytes in flash, no RAM,
 * no Kconfig. Each glyph is labelled with its character, so the table
 * reads as a table; glyph_for() looks a character up by linear search.
 */
struct glyph5x7 {
	char c;
	uint8_t col[5];
};

static const struct glyph5x7 font5x7[] = {
	{ ' ', { 0x00, 0x00, 0x00, 0x00, 0x00 } },
	{ '!', { 0x00, 0x00, 0x5F, 0x00, 0x00 } },
	{ '"', { 0x00, 0x07, 0x00, 0x07, 0x00 } },
	{ '#', { 0x14, 0x7F, 0x14, 0x7F, 0x14 } },
	{ '$', { 0x24, 0x2A, 0x7F, 0x2A, 0x12 } },
	{ '%', { 0x23, 0x13, 0x08, 0x64, 0x62 } },
	{ '&', { 0x36, 0x49, 0x56, 0x20, 0x50 } },
	{ '\'', { 0x00, 0x08, 0x07, 0x03, 0x00 } },
	{ '(', { 0x00, 0x1C, 0x22, 0x41, 0x00 } },
	{ ')', { 0x00, 0x41, 0x22, 0x1C, 0x00 } },
	{ '*', { 0x2A, 0x1C, 0x7F, 0x1C, 0x2A } },
	{ '+', { 0x08, 0x08, 0x3E, 0x08, 0x08 } },
	{ ',', { 0x00, 0x80, 0x70, 0x30, 0x00 } },
	{ '-', { 0x08, 0x08, 0x08, 0x08, 0x08 } },
	{ '.', { 0x00, 0x00, 0x60, 0x60, 0x00 } },
	{ '/', { 0x20, 0x10, 0x08, 0x04, 0x02 } },
	{ '0', { 0x3E, 0x51, 0x49, 0x45, 0x3E } },
	{ '1', { 0x00, 0x42, 0x7F, 0x40, 0x00 } },
	{ '2', { 0x72, 0x49, 0x49, 0x49, 0x46 } },
	{ '3', { 0x21, 0x41, 0x49, 0x4D, 0x33 } },
	{ '4', { 0x18, 0x14, 0x12, 0x7F, 0x10 } },
	{ '5', { 0x27, 0x45, 0x45, 0x45, 0x39 } },
	{ '6', { 0x3C, 0x4A, 0x49, 0x49, 0x31 } },
	{ '7', { 0x41, 0x21, 0x11, 0x09, 0x07 } },
	{ '8', { 0x36, 0x49, 0x49, 0x49, 0x36 } },
	{ '9', { 0x46, 0x49, 0x49, 0x29, 0x1E } },
	{ ':', { 0x00, 0x00, 0x14, 0x00, 0x00 } },
	{ ';', { 0x00, 0x40, 0x34, 0x00, 0x00 } },
	{ '<', { 0x00, 0x08, 0x14, 0x22, 0x41 } },
	{ '=', { 0x14, 0x14, 0x14, 0x14, 0x14 } },
	{ '>', { 0x00, 0x41, 0x22, 0x14, 0x08 } },
	{ '?', { 0x02, 0x01, 0x59, 0x09, 0x06 } },
	{ '@', { 0x3E, 0x41, 0x5D, 0x59, 0x4E } },
	{ 'A', { 0x7C, 0x12, 0x11, 0x12, 0x7C } },
	{ 'B', { 0x7F, 0x49, 0x49, 0x49, 0x36 } },
	{ 'C', { 0x3E, 0x41, 0x41, 0x41, 0x22 } },
	{ 'D', { 0x7F, 0x41, 0x41, 0x41, 0x3E } },
	{ 'E', { 0x7F, 0x49, 0x49, 0x49, 0x41 } },
	{ 'F', { 0x7F, 0x09, 0x09, 0x09, 0x01 } },
	{ 'G', { 0x3E, 0x41, 0x41, 0x51, 0x73 } },
	{ 'H', { 0x7F, 0x08, 0x08, 0x08, 0x7F } },
	{ 'I', { 0x00, 0x41, 0x7F, 0x41, 0x00 } },
	{ 'J', { 0x20, 0x40, 0x41, 0x3F, 0x01 } },
	{ 'K', { 0x7F, 0x08, 0x14, 0x22, 0x41 } },
	{ 'L', { 0x7F, 0x40, 0x40, 0x40, 0x40 } },
	{ 'M', { 0x7F, 0x02, 0x1C, 0x02, 0x7F } },
	{ 'N', { 0x7F, 0x04, 0x08, 0x10, 0x7F } },
	{ 'O', { 0x3E, 0x41, 0x41, 0x41, 0x3E } },
	{ 'P', { 0x7F, 0x09, 0x09, 0x09, 0x06 } },
	{ 'Q', { 0x3E, 0x41, 0x51, 0x21, 0x5E } },
	{ 'R', { 0x7F, 0x09, 0x19, 0x29, 0x46 } },
	{ 'S', { 0x26, 0x49, 0x49, 0x49, 0x32 } },
	{ 'T', { 0x03, 0x01, 0x7F, 0x01, 0x03 } },
	{ 'U', { 0x3F, 0x40, 0x40, 0x40, 0x3F } },
	{ 'V', { 0x1F, 0x20, 0x40, 0x20, 0x1F } },
	{ 'W', { 0x3F, 0x40, 0x38, 0x40, 0x3F } },
	{ 'X', { 0x63, 0x14, 0x08, 0x14, 0x63 } },
	{ 'Y', { 0x03, 0x04, 0x78, 0x04, 0x03 } },
	{ 'Z', { 0x61, 0x59, 0x49, 0x4D, 0x43 } },
	{ '[', { 0x00, 0x7F, 0x41, 0x41, 0x41 } },
	{ '\\', { 0x02, 0x04, 0x08, 0x10, 0x20 } },
	{ ']', { 0x00, 0x41, 0x41, 0x41, 0x7F } },
	{ '^', { 0x04, 0x02, 0x01, 0x02, 0x04 } },
	{ '_', { 0x40, 0x40, 0x40, 0x40, 0x40 } },
	{ '`', { 0x00, 0x03, 0x07, 0x08, 0x00 } },
	{ 'a', { 0x20, 0x54, 0x54, 0x78, 0x40 } },
	{ 'b', { 0x7F, 0x28, 0x44, 0x44, 0x38 } },
	{ 'c', { 0x38, 0x44, 0x44, 0x44, 0x28 } },
	{ 'd', { 0x38, 0x44, 0x44, 0x28, 0x7F } },
	{ 'e', { 0x38, 0x54, 0x54, 0x54, 0x18 } },
	{ 'f', { 0x00, 0x08, 0x7E, 0x09, 0x02 } },
	{ 'g', { 0x18, 0xA4, 0xA4, 0x9C, 0x78 } },
	{ 'h', { 0x7F, 0x08, 0x04, 0x04, 0x78 } },
	{ 'i', { 0x00, 0x44, 0x7D, 0x40, 0x00 } },
	{ 'j', { 0x20, 0x40, 0x40, 0x3D, 0x00 } },
	{ 'k', { 0x7F, 0x10, 0x28, 0x44, 0x00 } },
	{ 'l', { 0x00, 0x41, 0x7F, 0x40, 0x00 } },
	{ 'm', { 0x7C, 0x04, 0x78, 0x04, 0x78 } },
	{ 'n', { 0x7C, 0x08, 0x04, 0x04, 0x78 } },
	{ 'o', { 0x38, 0x44, 0x44, 0x44, 0x38 } },
	{ 'p', { 0xFC, 0x18, 0x24, 0x24, 0x18 } },
	{ 'q', { 0x18, 0x24, 0x24, 0x18, 0xFC } },
	{ 'r', { 0x7C, 0x08, 0x04, 0x04, 0x08 } },
	{ 's', { 0x48, 0x54, 0x54, 0x54, 0x24 } },
	{ 't', { 0x04, 0x04, 0x3F, 0x44, 0x24 } },
	{ 'u', { 0x3C, 0x40, 0x40, 0x20, 0x7C } },
	{ 'v', { 0x1C, 0x20, 0x40, 0x20, 0x1C } },
	{ 'w', { 0x3C, 0x40, 0x30, 0x40, 0x3C } },
	{ 'x', { 0x44, 0x28, 0x10, 0x28, 0x44 } },
	{ 'y', { 0x4C, 0x90, 0x90, 0x90, 0x7C } },
	{ 'z', { 0x44, 0x64, 0x54, 0x4C, 0x44 } },
	{ '{', { 0x00, 0x08, 0x36, 0x41, 0x00 } },
	{ '|', { 0x00, 0x00, 0x77, 0x00, 0x00 } },
	{ '}', { 0x00, 0x41, 0x36, 0x08, 0x00 } },
	{ '~', { 0x02, 0x01, 0x02, 0x04, 0x02 } },
};

static const uint8_t *glyph_for(char c)
{
	for (size_t i = 0; i < ARRAY_SIZE(font5x7); i++) {
		if (font5x7[i].c == c) {
			return font5x7[i].col;
		}
	}
	return NULL; /* outside printable ASCII: blank */
}

static void draw_char(int x, int y, char c, int scale)
{
	const uint8_t *g = glyph_for(c);

	if (g == NULL) {
		return;
	}
	for (int col = 0; col < 5; col++) {
		/* 8 rows: row 7 is the descender used by , g p q y. */
		for (int row = 0; row < 8; row++) {
			if (g[col] & (1U << row)) {
				fill_rect(x + col * scale, y + row * scale,
					  x + col * scale + scale - 1,
					  y + row * scale + scale - 1, true);
			}
		}
	}
}

/*
 * Text drawing. The dashboard builds its strings by concatenation,
 * so a long value can overflow its cell; because the framebuffer is
 * VTILED, an unclipped draw_char does not just fall off the panel, it
 * smears onto the row below (byte (y/8)*EPD_WIDTH + x walks into the
 * next page). Everything here therefore clips.
 */
static void text_clip(int x, int y, const char *s, int scale)
{
	while (*s) {
		/* The cell is 8 rows tall (row 7 is the descender), so the
		 * last painted row is y + 8*scale - 1.
		 */
		if (x >= 0 && x + 5 * scale < EPD_WIDTH &&
		    y >= 0 && y + 8 * scale <= EPD_HEIGHT) {
			draw_char(x, y, *s, scale);
		}
		x += 6 * scale;
		s++;
	}
}

/* Centred on cx horizontally, top edge at y. */
static void text_centered(int cx, int y, const char *s, int scale)
{
	text_clip(cx - (int)strlen(s) * 6 * scale / 2, y, s, scale);
}

/* Right-aligned so its last pixel column lands on rx. */
static void text_right(int rx, int y, const char *s, int scale)
{
	text_clip(rx - ((int)strlen(s) * 6 * scale - scale), y, s, scale);
}

/* Largest scale in [min_scale, max_scale] that keeps s inside the
 * panel with a 2 px margin. */
static int fit_scale(const char *s, int max_scale, int min_scale)
{
	int n = strlen(s);

	while (max_scale > min_scale &&
	       n * 6 * max_scale - max_scale > EPD_WIDTH - 4) {
		max_scale--;
	}

	return max_scale;
}

/*
 * RST as a power switch -- the easy version, no PM hooks.
 *
 * "Not driving the pin when we are not drawing" is an app-level
 * job, not a Zephyr PM job: no CONFIG_PM, no pm_notifier, no
 * state locks, no callbacks running with interrupts locked.
 * The CPU already WFI-sleeps whenever it idles (k_cpu_idle),
 * PM or not -- CONFIG_PM only picks deeper states.
 *
 * epd_power_off(): only call it when BUSY is low, i.e. after a
 * refresh has finished. It disconnects RST
 * (gpio_pin_configure_dt(&rst_gpio, GPIO_DISCONNECTED)), so
 * nothing drives the pin: the HAT's pull-down pulls RST low,
 * Q31/Q32 turn off, and the HAT's LDO + level shifter lose
 * power -- total draw goes to ~0 instead of ~2 mA. The
 * e-paper image stays on screen; e-paper is bi-stable.
 *
 * epd_power_on(): reconnect RST as an output, inactive
 * (physical high for an active-low pin), wait for the HAT
 * LDO to bring panel VCC up, then pulse RST low and release
 * it -- a hardware reset, the same one the driver does once
 * at boot (mipi_dbi_reset in ssd16xx_controller_init).
 *
 * The pulse is the fix for the second-render failure seen
 * 2026-11-27 on the LDO-powered board: first render after
 * boot worked, the next render did nothing -- driver log
 * showed both set_profile runs ("Select and load WS from
 * OTP" + "Setting BWF" twice, partial then full) and both
 * writes returning 0, but BUSY never went high and nothing
 * painted. The profile forcing was NOT the problem -- the
 * log proves both profile switches ran. The problem was
 * that on wake the panel never got a reset: epd_power_on
 * only drove RST high, so the panel powered up with RST
 * already high and no reset edge with stable VCC. Its
 * internal power-on reset is not reliable here, because
 * after power-off panel VCC may not even fall to zero:
 * the HAT rail caps discharge through microamps of
 * leakage, and the SPI lines can back-power the HAT rail
 * through the level shifter, so the panel can sit in a
 * brownout zombie state and ignore every command while
 * every display_write still returns 0 (SPI is write-only,
 * no readback). That also explains why a kernel reboot
 * did not help -- reboot never removes power, so the panel
 * never gets a clean power-on reset -- while a hard power
 * cycle (batteries out, caps drained) fixed it. On the DK
 * this never bit, most likely because the panel there never
 * actually lost power (stiff DK 3V3 rail back-powering it),
 * so its registers survived and the redraw worked -- the DK
 * "it worked" never really exercised the wake path.
 *
 * The one caveat, read from the Zephyr v4.4 ssd16xx driver:
 * ssd16xx_controller_init() only runs once, at boot
 * (DEVICE_DT_DEFINE, ssd16xx_init). After a power-off the
 * panel's registers are back at defaults, but the driver's
 * RAM still thinks the FULL profile is active, and
 * ssd16xx_set_profile() returns early when
 * type == data->profile, so a plain full refresh would NOT
 * rewrite GDO / border waveform / entry mode. The LUT and
 * temperature ARE reloaded on every full refresh
 * (update_display, LOAD_LUT | LOAD_TEMPERATURE), so a plain
 * redraw may still paint correctly -- but it is not
 * guaranteed. full_refresh(force_profile=true) therefore
 * does a partial write first: that switches the driver to
 * the PARTIAL profile (rewriting all profile registers),
 * and the full refresh that follows switches it back to
 * FULL (rewriting them again). One extra partial refresh
 * per draw, in exchange for a guaranteed re-init.
 * If a draw paints correctly WITHOUT the partial step,
 * the trick can be dropped.
 */
void epd_power_off(void)
{
	/* Never cut power mid-refresh: wait for BUSY to drop --
	 * bounded, so a stuck BUSY cannot hang the app. If BUSY
	 * is still high after 5 s the refresh is dead anyway;
	 * cut power and let the next power-on retry from clean.
	 * (The old version waited here forever -- a stuck BUSY
	 * hung the MQTT thread.) */
	if (wait_busy_low(5000, "the previous refresh to finish") < 0) {
		LOG_WRN("power off with BUSY still high -- cutting power anyway");
	}
	gpio_pin_configure_dt(&rst_gpio, GPIO_DISCONNECTED);

#if EPD_RELEASE_BUS
	/* "RST disconnected" is NOT "panel powered off" on its own.
	 * Only RST gates the HAT's LDO; CS, DC, SCK and MOSI stay
	 * driven by the MCU and feed the level shifter, which can
	 * back-power the controller through its input ESD diodes --
	 * enough to leave it half alive with registers in a state
	 * nobody configured, which is a good recipe for an
	 * activation that starts and never finishes. Tri-state the
	 * lot: the SPIM's sleep pinctrl state (low-power-enable)
	 * disconnects SCK/MOSI/MISO/CS, DC becomes an input too. */
	int bus = pm_device_action_run(epd_spi, PM_DEVICE_ACTION_SUSPEND);
	int dc = gpio_pin_configure_dt(&dc_gpio, GPIO_DISCONNECTED);

	LOG_INF("bus released on power-off: spim suspend %d, dc disconnect %d",
		bus, dc);
#endif

	/* With RST released and the bus released, a real power-down
	 * leaves BUSY undriven, and the pull-down below holds it
	 * low. A high reading here means the panel is still
	 * powering something -- the single most useful number for
	 * telling "the HAT never came off" apart from "the refresh
	 * died". */
	nap(50, "rails to fall");
	int level = gpio_pin_get_dt(&busy_gpio);

	LOG_INF("RST disconnected: HAT powered off, pin not driven; BUSY now "
		"reads %d (%s)", level,
		level > 0 ? "STILL DRIVEN -- panel does not look powered off"
			  : "low, as expected when nothing drives it");
}

void epd_power_on(void)
{
	int64_t t0 = k_uptime_get();

#if EPD_RELEASE_BUS
	/* Undo epd_power_off() before anything touches the bus. The
	 * DC pin is configured by the mipi_dbi-spi driver at boot
	 * (GPIO_OUTPUT); restore exactly that so its own
	 * gpio_pin_set_dt() calls keep working. */
	int bus = pm_device_action_run(epd_spi, PM_DEVICE_ACTION_RESUME);
	int dc = gpio_pin_configure_dt(&dc_gpio, GPIO_OUTPUT);

	if (bus < 0 || dc < 0) {
		LOG_WRN("bus restore on power-on failed: spim resume %d, dc %d",
			bus, dc);
	}
#endif

	/* The driver configures BUSY as a bare input at init, with no
	 * pull (gpio_nrfx get_pull() -> NOPULL), and the SSD1680
	 * tri-states BUSY whenever it is not refreshing -- and always,
	 * while unpowered. A floating input then reads whatever the
	 * neighbouring SCK/MOSI traces couple into it, so "BUSY high"
	 * can mean "busy" or mean "noise". A pull-down gives the
	 * undriven case a defined level: high now means the panel is
	 * actively driving it. (Pull-down, not pull-up: BUSY is
	 * active high.) */
	static bool busy_configured;

	if (!busy_configured) {
		int cfg = gpio_pin_configure_dt(&busy_gpio,
						GPIO_INPUT | GPIO_PULL_DOWN);

		LOG_INF("BUSY pin configured input|pull-down: %d", cfg);
		busy_configured = true;
	}

	/* Before touching RST: if BUSY is high here, the panel never
	 * came down in epd_power_off(). */
	LOG_INF("power-on: BUSY before reset reads %d",
		gpio_pin_get_dt(&busy_gpio));

	gpio_pin_configure_dt(&rst_gpio, GPIO_OUTPUT_INACTIVE);
	/* HAT LDO + level shifter up, panel VCC ramping. Wait
	 * until VCC is actually at 3.3 V before any reset edge:
	 * the regulator + output caps need tens of ms. */
	nap(100, "HAT LDO and level shifter to come up");
	/* Hardware reset pulse -- same as the driver does once at
	 * boot (mipi_dbi_reset: RST low, wait, release). The panel
	 * needs this edge AFTER VCC is stable; on wake it never
	 * got one. gpio_pin_set_dt uses LOGICAL values: RST is
	 * active-low, so 1 = assert reset (physical low),
	 * 0 = release it (physical high).
	 *
	 * The width of this pulse is measured by nap() because a
	 * k_msleep() that returns early would make it microseconds
	 * rather than 20 ms: the panel would then not reset at all
	 * and every later command would be accepted by a controller
	 * that is still booting. */
	gpio_pin_set_dt(&rst_gpio, 1);
	nap(20, "RST asserted");
	gpio_pin_set_dt(&rst_gpio, 0);
	/* Panel boots from OTP. A powered panel drives BUSY high
	 * briefly while booting -- if that never happens, the
	 * panel is most likely not powered and writing is
	 * pointless. This only logs; drawing goes ahead anyway. */
	struct busy_watch bw;

	busy_watch_start(&bw);
	int64_t rise = busy_watch_until(&bw, 1, 500);
	int64_t fall = rise >= 0 ? busy_watch_until(&bw, 0,
						    (int)(rise + 500)) : -1;
	int64_t total = k_uptime_get() - bw.t0;

	if (rise < 0) {
		LOG_WRN("RST reconnected and reset pulsed, but BUSY never went "
			"high in %lld ms measured (%d/%d samples high) -- panel "
			"may not be powered, check HAT VCC and RST wire",
			total, bw.highs, bw.samples);
	} else if (fall >= 0) {
		LOG_INF("RST reconnected (output inactive = high): HAT on, "
			"reset pulsed, boot BUSY pulse high from %lld ms to "
			"%lld ms (%d/%d samples, %lld ms measured)",
			rise, fall, bw.highs, bw.samples, total);
	} else {
		LOG_WRN("RST reconnected, boot BUSY pulse rose at %lld ms and "
			"was STILL high at %lld ms (%d/%d samples) -- panel "
			"stuck in boot", rise, total, bw.highs, bw.samples);
	}

	LOG_INF("power-on took %lld ms measured", k_uptime_get() - t0);
}

/*
 * Whatever is in fb, as a FULL refresh. With force_profile=true
 * (after a power-off/on cycle, see epd_power_on above) a partial
 * write goes first, to force the driver out of its remembered
 * FULL profile and back in -- that is what rewrites the panel
 * registers the power cycle lost. With force_profile=false
 * (first boot, controller_init already ran) it is just the
 * full refresh.
 *
 * Returns 0 only if the refresh actually ran (BUSY went high
 * then low -- see wait_refresh_done). A blind sleep used to
 * stand here; it could not tell a real refresh from a lost
 * activation, which is how the 1-in-10 failures stayed invisible.
 */
static int full_refresh(const struct device *disp, bool force_profile)
{
	struct display_buffer_descriptor desc = {
		.buf_size = sizeof(fb),
		.width = EPD_WIDTH,
		.height = EPD_HEIGHT,
		/* pitch is in PIXELS between consecutive rows, not bytes.
		 * ssd16xx rejects pitch < width with -EINVAL ("Pitch is
		 * smaller than width"), and pitch > width with -ENOTSUP,
		 * so for a full-frame write pitch must equal the width. */
		.pitch = EPD_WIDTH,
	};

	if (force_profile) {
		/* Blanking is off here, so this is a partial write:
		 * driver switches FULL -> PARTIAL and rewrites the
		 * profile registers. It also paints the framebuffer
		 * once, against power-on RAM junk -- the full refresh
		 * below overwrites it completely. */
		int64_t t0 = k_uptime_get();
		int ret = display_write(disp, 0, 0, &desc, fb);

		/* Timing this is not paranoia: a write that returns 0
		 * in no time at all did not move 3840 bytes over a
		 * 1 MHz SPI (~31 ms of wire time for the payload
		 * alone, more with the per-page commands). "All
		 * writes returned 0" is only evidence if the clock
		 * says they took the time they cost. */
		LOG_INF("re-init partial write: %d (expect 0) in %lld ms",
			ret, k_uptime_get() - t0);
		if (ret < 0) {
			return ret;
		}
		if (wait_busy_low(2000, "the profile-forcing partial write") < 0) {
			LOG_ERR("BUSY stuck high after partial write");
			return -EIO;
		}
	}

	display_blanking_on(disp);
	int64_t t0 = k_uptime_get();
	int ret = display_write(disp, 0, 0, &desc, fb);

	LOG_INF("display_write: %d (expect 0) in %lld ms", ret,
		k_uptime_get() - t0);
	if (ret < 0) {
		return ret;
	}
	display_blanking_off(disp);
	LOG_INF("full refresh triggered, waiting for BUSY");
	return wait_refresh_done(BUSY_START_TIMEOUT_MS, BUSY_DONE_TIMEOUT_MS);
}

/*
 * One draw of whatever is in fb, verified, with retries. A single
 * failed draw is usually transient (reset landed before VCC was
 * stable, a command got corrupted, the rail sagged under the
 * refresh) and a fresh power cycle + reset pulse fixes it -- so
 * retry up to 3 times, repowering between attempts, before
 * giving up. 1/20 per attempt becomes ~1/8000 per draw, if the
 * attempts are independent -- that is why the spacing between
 * attempts is 500 ms, not 100 ms: a failure caused by a radio
 * burst or a rail sag can last a second or more, and retries
 * 100 ms apart all land inside the same bad window.
 * Powers the HAT off before returning, success or failure.
 *
 * The first draw ever also waits 500 ms before powering on:
 * at boot the 3.3 V rail is still ramping (LDO startup, input
 * caps charging through the AAA internal resistance) and the
 * radio is about to do its heaviest work (init/connect) at the
 * same time as the first refresh. The driver's own init already
 * ran milliseconds after power-on -- too early to trust -- so
 * the first draw gives the rail half a second to settle.
 * Later draws skip the wait; the rail is settled by then.
 */
static int draw_with_retry(const struct device *disp)
{
	static bool first_draw = true;

	if (first_draw) {
		first_draw = false;
		nap(500, "first draw, rail to settle");
	}

	for (int attempt = 1; attempt <= 3; attempt++) {
		epd_power_on();
		int ret = full_refresh(disp, true);

		if (ret == 0) {
			LOG_INF("draw ok on attempt %d", attempt);
			epd_power_off();
			return 0;
		}
		/* A stalled refresh (BUSY high, -EIO) is the one case
		 * worth watching instead of repowering immediately:
		 * cutting power cannot tell "the update needs longer
		 * than we allowed" from "the update is dead", and the
		 * two need opposite fixes. On the first stall only,
		 * leave everything as it is and keep watching the pin
		 * -- if BUSY falls during this window, the panel was
		 * healthy and the old 10 s timeout was the whole
		 * bug. */
		if (ret == -EIO && attempt == 1) {
			busy_trace("stalled refresh, power left on", 30000);
		}
		LOG_WRN("draw attempt %d failed (%d), repowering and retrying",
			attempt, ret);
		epd_power_off();
		nap(500, "spacing between attempts");
	}
	LOG_ERR("draw failed after 3 attempts");
	return -EIO;
}

/*
 * Draw an arbitrary string from an MQTT payload, centered and as
 * big as the panel will take.
 *
 * This is the one the MQTT app calls. It used to be a single
 * unverified attempt: power on, full-refresh clear, then the
 * text as a PARTIAL write with blind 10 ms sleeps and no BUSY
 * check anywhere -- so a lost activation was invisible (all
 * writes return 0) and the text itself was drawn with the short
 * partial waveform, which ghosts. It now renders the text into
 * the framebuffer and paints it with ONE verified full refresh
 * (full_refresh does the profile-forcing partial write first,
 * then the full update), retried up to 3 times with a fresh
 * power cycle + reset pulse between attempts. The separate
 * all-white clear is gone: a full refresh already rewrites
 * every pixel, so there is nothing for a clear to wipe.
 *
 * Returns 0 if the text is on the screen, -EIO/-ETIMEDOUT
 * after 3 failed attempts (the log says which one: "refresh
 * never started" = panel not listening, "refresh stuck" =
 * brownout mid-refresh). The HAT is powered off on return
 * either way.
 */
int draw_text_basic(const char *s)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	/*
	 * Scale 6: the glyph cell is 6*scale = 36 px wide, so
	 * a 7-char string fills 252 of the 256 px panel.  That
	 * is what "big centered string" looks like on this
	 * panel.  The old code used scale 3 -- unreadable from
	 * across the room and far smaller than intended.
	 *
	 * Anything longer than 7 characters shrinks instead of
	 * overflowing: a fixed scale 6 put the left edge at a
	 * negative x for a long payload, and draw_char does not
	 * clip, so with a VTILED buffer that corrupted the row
	 * below instead of just falling off the panel.
	 */
	int scale = fit_scale(s, 6, 1);

	memset(fb, 0xff, sizeof(fb)); /* all white */
	text_centered(EPD_WIDTH / 2, (EPD_HEIGHT - 8 * scale) / 2, s, scale);
	return draw_with_retry(display);
}

/* The divider and the progress bar both span these columns, inclusive,
 * so the panel has one content width rather than two that happen to
 * agree today.
 */
#define CONTENT_X0 6
#define CONTENT_X1 (EPD_WIDTH - 7)

/*
 * The progress bar, BAR_H rows thick, spanning x0..x1 inclusive at row
 * y: a one pixel outline with the earned part of the inside painted
 * solid. Four rows is the smallest thickness that reads as a bar rather
 * than a stray line -- one for the outline, two to fill, one more for
 * the outline -- and at five and up it starts competing with the digits
 * it stands in for.
 *
 * @p shown out of @p target. Both are bounded by the parser, but the
 * ratio is computed in 64 bits anyway: inner * target overflows 32 bits
 * as soon as the target is a few million, and a bar that saturates
 * silently is a bar that lies.
 */
#define BAR_H 4

static void progress_bar(int x0, int x1, int y, long shown, long target)
{
	int inner = x1 - x0 - 1; /* columns the fill can occupy */
	int64_t fill;

	if (target <= 0) {
		return; /* no goal to measure against, see dashboard.h */
	}

	if (shown <= 0) {
		fill = 0;
	} else if (shown >= target) {
		fill = inner; /* the wheel has passed the goal */
	} else {
		/* Round to nearest, and never let a cat that has run
		 * read as a bar that has not: one column minimum. */
		fill = ((int64_t)inner * shown + target / 2) / target;
		if (fill == 0) {
			fill = 1;
		}
	}

	fill_rect(x0, y, x1, y + BAR_H - 1, false);          /* clear */
	fill_rect(x0, y, x1, y, true);                       /* top edge */
	fill_rect(x0, y + BAR_H - 1, x1, y + BAR_H - 1, true); /* bottom */
	fill_rect(x0, y, x0, y + BAR_H - 1, true);           /* left cap */
	fill_rect(x1, y, x1, y + BAR_H - 1, true);           /* right cap */

	if (fill > 0) {
		fill_rect(x0 + 1, y + 1, x0 + (int)fill, y + BAR_H - 2, true);
	}
}

/*
 * Dashboard, stacked and centred. With both cats present and a reward
 * target of 300 (so the headline reads "12/300" at scale 6):
 *
 *   y  0.. 41   12/300         steps / target, scale 6 (the headline)
 *   y 44.. 47   [===       ]   progress toward the target, BAR_H rows
 *   y 51.. 78   5.322 kg       weight, scale 4          (desc 79..82)
 *   y 84        ---------      divider
 *   y  87..100  Rosy   4.312 kg    3200   \ scale 2, weight and
 *   y104..117   Chucky 5.123 kg    4100   / steps in columns
 *   (descenders 101..102 and 118..119)
 *
 * Without a target there is no bar, the headline goes back to scale 7
 * (rows 0..48) and everything under the gap stays exactly where it is.
 *
 * Steps is the largest because it is what the wheel measures and it
 * changes constantly; the bar under it is the same number as a shape,
 * so the state of the wheel reads from across the room without anyone
 * having to parse digits. The weight sits under that as the other half
 * of the reading, and the cats share the bottom band in the small font,
 * right-aligned in two columns so the numbers line up. "kg" labels the
 * weights, so no captions are needed and every pixel of height can go
 * to the digits.
 *
 * The rows are laid out from the bottom up -- cat rows, divider,
 * weight, bar -- so the block that reads as furniture stays put and the
 * headline gets whatever height is left over. Deriving the weight's row
 * from the headline's scale instead made the whole stack creep up the
 * panel every time the headline shrank a scale.
 *
 * Lines are stepped for the 7 body rows of the font, and the descender
 * row drops into the gap under each line. The one line that could not
 * spare those rows is the headline, which is a step count and a slash:
 * digits, "/" and the "--" placeholder have no descenders, so nothing
 * reaches for the rows above the bar. Give that line letters and it
 * will need more room.
 *
 * Without the cats the two numbers and the bar take the whole panel,
 * and the scales are picked to fill it; the steps scale also shrinks if
 * the number is too wide for the panel.
 */
int draw_dashboard(const struct dashboard_data *d)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	const int cat_scale = 2;
	char steps_s[24], target_s[24], ph_s[24], weight_s[24];
	const char *steps_txt, *weight_txt, *steps_wide;
	int steps_scale, weight_scale;
	int y_steps, y_weight, y_bar, y_rule;
	int cx = EPD_WIDTH / 2;

	if (d->show_target) {
		snprintf(steps_s, sizeof(steps_s), "%ld/%ld", (long)d->steps,
			 (long)d->reward_val);
		/* The widest this line can ever read: steps is not
		 * expected past the target, so both halves at the
		 * target is the longest reading of the day. */
		snprintf(target_s, sizeof(target_s), "%ld/%ld",
			 (long)d->reward_val, (long)d->reward_val);
	} else {
		snprintf(steps_s, sizeof(steps_s), "%ld", (long)d->steps);
	}

	dashboard_fmt_weight(weight_s, sizeof(weight_s), d->weight_g);

	/* A field no payload has ever carried shows as a placeholder.
	 * A missing count keeps the denominator: "nothing so far, out
	 * of 300" is worth saying, and it is what the panel reads on a
	 * cold start before the wheel has turned. */
	if (d->has_steps) {
		steps_txt = steps_s;
	} else if (d->show_target) {
		snprintf(ph_s, sizeof(ph_s), "--/%ld", (long)d->reward_val);
		steps_txt = ph_s;
	} else {
		steps_txt = "--";
	}
	weight_txt = d->has_weight ? weight_s : "-- kg";

	/* Sized for that widest reading rather than the current one, so
	 * the digits do not change size mid-day: 99/300 and 100/300
	 * differ by a column, and a headline that resizes on every
	 * payload never settles. The current reading is measured too,
	 * for the case where it does arrive past the target. */
	steps_wide = steps_txt;
	if (d->show_target && strlen(target_s) > strlen(steps_txt)) {
		steps_wide = target_s;
	}

	if (d->show_cats) {
		weight_scale = fit_scale(weight_txt, 4, 2);

		/* Bottom up: the cat rows end on the panel's last row,
		 * then the divider above them, the weight above that,
		 * the bar above that. Below the divider sit two blank
		 * rows, a row of glyphs, three blank rows, another row
		 * of glyphs and its descender: 2 + 7c + 3 + 7c + c, or
		 * 5 + 15c rows. */
		y_rule = EPD_HEIGHT - 1 - (5 + 15 * cat_scale);
		y_weight = y_rule - 5 - 7 * weight_scale;
		y_bar = y_weight - 3 - BAR_H;

		/* The headline gets what is left and no more than scale
		 * 7 however much that is: two rows clear of whatever
		 * sits under it, which is the bar when there is one and
		 * the weight when there is not. Leaving the bar's four
		 * rows reserved with no bar to draw cost the headline a
		 * scale and left a hole in the middle of the panel. */
		int room = (d->show_target ? y_bar : y_weight) - 2;
		int head_max = room / 7;

		if (head_max > 7) {
			head_max = 7;
		}
		if (head_max < 3) {
			head_max = 3;
		}

		steps_scale = fit_scale(steps_wide, head_max, 3);
		y_steps = 0;
	} else {
		/* No cats: the two numbers, and the bar when there is
		 * one, take the whole panel as one centred block. The
		 * bar sits closer to the headline than to the weight,
		 * because it is the headline's shape. */
		int above = d->show_target ? 2 : 8;
		int below = d->show_target ? BAR_H + 3 : 0;

		/* Floor 3, not 4: the headline is two counts and a slash,
		 * and parse_num() caps a count at nine digits, so the
		 * widest it can be asked for is "999999999/999999999".
		 * Past fifteen characters the line clips at the panel
		 * edge -- text_clip bounds every glyph, so that is a
		 * truncated number rather than corrupted memory, and a
		 * wheel with a fifteen character target is not a thing
		 * this panel is going to see. */
		steps_scale = fit_scale(steps_wide, 9, 3);
		weight_scale = fit_scale(weight_txt, 5, 3);

		y_steps = (EPD_HEIGHT - (7 * steps_scale + above + below +
					 7 * weight_scale)) / 2;
		y_bar = y_steps + 7 * steps_scale + above;
		y_weight = y_bar + below;
	}

	memset(fb, 0xff, sizeof(fb)); /* all white */

	text_centered(cx, y_steps, steps_txt, steps_scale);
	text_centered(cx, y_weight, weight_txt, weight_scale);

	if (d->show_target) {
		/* The same span as the divider, so the panel has one
		 * content width. No count yet means an empty track: the
		 * goal is known, the run is not. */
		progress_bar(6, EPD_WIDTH - 7, y_bar,
			     d->has_steps ? d->steps : 0, d->reward_val);
	}

	/* The cat rows themselves. A row is drawn only once that cat's
	 * numbers are both known, and the rows stack from the top so one
	 * missing collar does not leave a hole in the middle of the
	 * panel. Where the block sits is computed above, with the rest of
	 * the vertical layout. */
	if (d->show_cats) {
		/* Columns: names flush left, weights right-aligned at
		 * x=182, steps flush right. "Chucky" is the longest
		 * name and its last pixel is x=71, the widest weight
		 * "99.999 kg" is 9 glyphs and starts at x=76, and
		 * 5-digit steps start at x=195, so no column can reach
		 * its neighbour.
		 */
		const int label_x = 2;
		const int weight_rx = 182;
		const int steps_rx = EPD_WIDTH - 3;
		/* Rows are laid out on a 7-row stride with the glyph's
		 * 8th (descender) row falling into the gap below it.
		 * Three rows under the rule, not four, so the lower
		 * cat row's descenders -- the tail of "y" in Chucky, the
		 * bowl of "g" in kg -- end on y=119, the panel's last
		 * row, instead of running off it.
		 */
		int y = y_rule + 3;
		char buf[24];
		int i;

		for (int x = CONTENT_X0; x <= CONTENT_X1; x++) {
			set_px(x, y_rule, true);
		}

		for (i = 0; i < 2; i++) {
			const bool shown = i == 0 ? d->rosy_seen : d->chucky_seen;
			const char *name = i == 0 ? "Rosy" : "Chucky";
			long grams = i == 0 ? d->rosy_avg_weight_g
					     : d->chucky_avg_weight_g;
			long steps = i == 0 ? d->rosy_steps : d->chucky_steps;

			if (!shown) {
				continue;
			}

			text_clip(label_x, y, name, cat_scale);
			dashboard_fmt_weight(buf, sizeof(buf), grams);
			text_right(weight_rx, y, buf, cat_scale);
			snprintf(buf, sizeof(buf), "%ld", steps);
			text_right(steps_rx, y, buf, cat_scale);

			y += 7 * cat_scale + 3;
		}
	}

	return draw_with_retry(display);
}
