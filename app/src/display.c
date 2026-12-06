#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(display, LOG_LEVEL_INF);

static const struct gpio_dt_spec busy_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(epd), busy_gpios);
static volatile int busy_high_samples;
static volatile int busy_max_consec;

static void busy_watch_thread(void *a, void *b, void *c)
{
	int consec = 0;

	/* 12 s at 10 ms: covers both refreshes in test_display(). */
	for (int i = 0; i < 1200; i++) {
		if (gpio_pin_get_dt(&busy_gpio) > 0) {
			busy_high_samples++;
			if (++consec > busy_max_consec) {
				busy_max_consec = consec;
			}
		} else {
			consec = 0;
		}
		k_msleep(10);
	}
}

K_THREAD_STACK_DEFINE(busy_stack, 1024);
static struct k_thread busy_thread;

/*
 * RST probe -- runs AFTER the pattern writes, so it cannot disturb
 * the driver test. Pulses RST (P2.00) and watches BUSY (P2.06) for
 * 2 s. This isolates power + RST + BUSY from SPI entirely: a
 * powered panel must drive BUSY high while it boots after reset,
 * even if SCK/MOSI/CS/DC are all wrong. If this also shows 0,
 * the fault is power, RST, or the BUSY wire -- not SPI.
 * If this pulses but the refresh watcher above did not, the
 * fault is SPI (CS/SCK/MOSI/DC) or the driver activation.
 */
/*
 * DC toggle test -- runs FIRST in test_display(), before any display
 * write. Configures DC as an output (same lesson as RST:
 * a set without a configure does nothing) and toggles it
 * 0/1 every 500 ms, 5 times, logging each level. Watch it
 * on the logic analyzer: a square wave here proves the
 * overlay pin, the wire, and the HAT's DC input all work.
 * No square wave here means the fault is the pin/wire,
 * not the driver -- the driver toggles DC the same way,
 * via gpio_pin_set_dt, in every command/data transfer.
 * Leaves DC low (command state) when done.
 */
static const struct gpio_dt_spec dc_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(dbi), dc_gpios);

static void dc_toggle_test(void)
{
	if (!gpio_is_ready_dt(&dc_gpio)) {
		LOG_ERR("DC toggle test: gpio not ready");
		return;
	}
	int ret = gpio_pin_configure_dt(&dc_gpio, GPIO_OUTPUT);
	LOG_INF("DC toggle test: configure %d, starting", ret);
	for (int i = 0; i < 5; i++) {
		gpio_pin_set_dt(&dc_gpio, 1);
		LOG_INF("DC toggle test: DC=1");
		k_msleep(500);
		gpio_pin_set_dt(&dc_gpio, 0);
		LOG_INF("DC toggle test: DC=0");
		k_msleep(500);
	}
	LOG_INF("DC toggle test: done, DC left low");
}

static const struct gpio_dt_spec rst_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(dbi), reset_gpios);

static void rst_probe(void)
{
	if (!gpio_is_ready_dt(&rst_gpio) ||
	    !gpio_is_ready_dt(&busy_gpio)) {
		LOG_ERR("RST probe: gpio not ready");
		return;
	}
	LOG_INF("RST probe: RST=%d BUSY=%d before pulse",
		gpio_pin_get_dt(&rst_gpio), gpio_pin_get_dt(&busy_gpio));
	/* gpio_pin_set_dt uses LOGICAL values: RST is active-low,
	 * so 1 = assert reset (physical low), 0 = release it. */
	gpio_pin_set_dt(&rst_gpio, 1);
	k_msleep(20);
	gpio_pin_set_dt(&rst_gpio, 0);
	LOG_INF("RST probe: RST released, watching BUSY for 2 s");
	int high = 0, consec = 0, max_consec = 0;

	for (int i = 0; i < 200; i++) {
		if (gpio_pin_get_dt(&busy_gpio) > 0) {
			high++;
			if (++consec > max_consec) {
				max_consec = consec;
			}
		} else {
			consec = 0;
		}
		k_msleep(10);
	}
	LOG_INF("RST probe: BUSY %d high samples, longest %d x 10ms",
		high, max_consec);
	if (max_consec >= 5) {
		LOG_INF("RST probe: BUSY pulsed after reset -- panel "
			"is powered and RST/BUSY wiring is good; "
			"fault is on the SPI side");
	} else {
		LOG_ERR("RST probe: BUSY never pulsed after reset -- "
			"check HAT VCC (expect 3.3 V), RST wire (P2.00), "
			"and BUSY wire (P2.06)");
	}
}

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
 */
static int wait_busy_low(int timeout_ms)
{
	int waited = 0;

	while (gpio_pin_get_dt(&busy_gpio) > 0 && waited < timeout_ms) {
		k_msleep(10);
		waited += 10;
	}
	return gpio_pin_get_dt(&busy_gpio) > 0 ? -ETIMEDOUT : 0;
}

static int wait_refresh_done(int timeout_high_ms, int timeout_low_ms)
{
	int waited = 0;

	while (gpio_pin_get_dt(&busy_gpio) <= 0 && waited < timeout_high_ms) {
		k_msleep(10);
		waited += 10;
	}
	if (gpio_pin_get_dt(&busy_gpio) <= 0) {
		LOG_ERR("refresh never started: BUSY stayed low after activation");
		return -ETIMEDOUT;
	}
	if (wait_busy_low(timeout_low_ms) < 0) {
		LOG_ERR("refresh stuck: BUSY still high after %d ms",
			timeout_low_ms);
		return -EIO;
	}
	LOG_INF("refresh done");
	return 0;
}

#define EPD_WIDTH  256
#define EPD_HEIGHT 120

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

static void draw_test_pattern(void)
{
	memset(fb, 0xff, sizeof(fb)); /* all white */

	/* Border, 2 px. */
	fill_rect(0, 0, EPD_WIDTH - 1, 1, true);
	fill_rect(0, EPD_HEIGHT - 2, EPD_WIDTH - 1, EPD_HEIGHT - 1, true);
	fill_rect(0, 0, 1, EPD_HEIGHT - 1, true);
	fill_rect(EPD_WIDTH - 2, 0, EPD_WIDTH - 1, EPD_HEIGHT - 1, true);

	/* Diagonal. */
	for (int i = 0; i < EPD_HEIGHT; i++) {
		set_px(4 + i * 2, 4 + i, true);
		set_px(5 + i * 2, 4 + i, true);
	}

	/* Three solid blocks, left to right. */
	fill_rect(12, 20, 52, 60, true);
	fill_rect(62, 20, 102, 60, true);
	fill_rect(112, 20, 152, 60, true);

	/* Checkerboard, bottom half. */
	for (int y = 70; y < 112; y += 8) {
		for (int x = 12; x < 240; x += 8) {
			if (((x / 8) + (y / 8)) % 2 == 0) {
				fill_rect(x, y, x + 7, y + 7, true);
			}
		}
	}
}

/*
 * Full printable ASCII 5x7 font -- Adafruit's classic
 * glcdfont, 95 glyphs (0x20 space .. 0x7E tilde), 5 bytes
 * each, one byte per column, bit 0 = top row, bit 6 =
 * bottom row. 475 bytes in flash, no RAM, no Kconfig.
 * Each glyph is labelled with its character, so the
 * table reads as a table; glyph_for() looks a
 * character up by linear search.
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
		for (int row = 0; row < 7; row++) {
			if (g[col] & (1U << row)) {
				fill_rect(x + col * scale, y + row * scale,
					  x + col * scale + scale - 1,
					  y + row * scale + scale - 1, true);
			}
		}
	}
}

static void draw_text(int x, int y, const char *s, int scale)
{
	/* 5 px glyph + 1 px gap, both scaled. */
	while (*s) {
		draw_char(x, y, *s, scale);
		x += 6 * scale;
		s++;
	}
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
	if (wait_busy_low(5000) < 0) {
		LOG_WRN("power off with BUSY still high after 5 s -- "
			"cutting power anyway");
	}
	gpio_pin_configure_dt(&rst_gpio, GPIO_DISCONNECTED);
	LOG_INF("RST disconnected: HAT powered off, pin not driven");
}

void epd_power_on(void)
{
	gpio_pin_configure_dt(&rst_gpio, GPIO_OUTPUT_INACTIVE);
	/* HAT LDO + level shifter up, panel VCC ramping. Wait
	 * until VCC is actually at 3.3 V before any reset edge:
	 * the regulator + output caps need tens of ms. */
	k_msleep(100);
	/* Hardware reset pulse -- same as the driver does once at
	 * boot (mipi_dbi_reset: RST low, wait, release). The panel
	 * needs this edge AFTER VCC is stable; on wake it never
	 * got one. gpio_pin_set_dt uses LOGICAL values: RST is
	 * active-low, so 1 = assert reset (physical low),
	 * 0 = release it (physical high). */
	gpio_pin_set_dt(&rst_gpio, 1);
	k_msleep(20);
	gpio_pin_set_dt(&rst_gpio, 0);
	/* Panel boots from OTP. A powered panel drives BUSY high
	 * briefly while booting -- if that never happens, the
	 * panel is most likely not powered and writing is
	 * pointless. This only logs; drawing goes ahead anyway. */
	int high = 0;
	for (int i = 0; i < 50; i++) {
		if (gpio_pin_get_dt(&busy_gpio) > 0) {
			high++;
		}
		k_msleep(10);
	}
	if (high > 0) {
		LOG_INF("RST reconnected (output inactive = high): HAT on, "
			"reset pulsed, BUSY pulsed %d x 10ms while booting",
			high);
	} else {
		LOG_WRN("RST reconnected and reset pulsed, but BUSY never "
			"pulsed after reset -- panel may not be powered, "
			"check HAT VCC and RST wire");
	}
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
		int ret = display_write(disp, 0, 0, &desc, fb);
		LOG_INF("re-init partial write: %d (expect 0)", ret);
		if (ret < 0) {
			return ret;
		}
		if (wait_busy_low(2000) < 0) {
			LOG_ERR("BUSY stuck high after partial write");
			return -EIO;
		}
	}

	display_blanking_on(disp);
	int ret = display_write(disp, 0, 0, &desc, fb);
	LOG_INF("display_write: %d (expect 0)", ret);
	if (ret < 0) {
		return ret;
	}
	display_blanking_off(disp);
	LOG_INF("full refresh triggered, waiting for BUSY");
	return wait_refresh_done(500, 10000);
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
		k_msleep(500);
	}

	for (int attempt = 1; attempt <= 3; attempt++) {
		epd_power_on();
		int ret = full_refresh(disp, true);
		if (ret == 0) {
			LOG_INF("draw ok on attempt %d", attempt);
			epd_power_off();
			return 0;
		}
		LOG_WRN("draw attempt %d failed (%d), repowering and retrying",
			attempt, ret);
		epd_power_off();
		k_msleep(500);
	}
	LOG_ERR("draw failed after 3 attempts");
	return -EIO;
}

int test_display(void)
{
	const struct device *disp = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

	if (!device_is_ready(disp)) {
		LOG_ERR("display device not ready");
		return 0;
	}

	struct display_capabilities caps;
	display_get_capabilities(disp, &caps);
	LOG_INF("display: %ux%u, pixel format %d",
		caps.x_resolution, caps.y_resolution, (int)caps.current_pixel_format);
	/* Note: caps report 256x120; the panel shows the left 250 columns. */

	/*
	 * RST must be configured as an output HERE, in the app,
	 * before anything else touches it. gpio_pin_set_dt() on
	 * an unconfigured pin does nothing -- the pin stays an
	 * input, floating, which is exactly the 2.12 V measured
	 * on RST (2026-11-26): neither high nor low, so the panel
	 * never cleanly leaves reset. The mipi_dbi driver is
	 * supposed to configure it at init, but in this build
	 * that evidently did not take effect before main() --
	 * so do it explicitly. GPIO_OUTPUT_INACTIVE is logical
	 * inactive: for an active-low RST that is physical high,
	 * i.e. reset released.
	 */
	if (gpio_is_ready_dt(&rst_gpio)) {
		int ret = gpio_pin_configure_dt(&rst_gpio,
						GPIO_OUTPUT_INACTIVE);
		LOG_INF("RST configure: %d, level now %d",
			ret, gpio_pin_get_dt(&rst_gpio));
	} else {
		LOG_ERR("RST gpio not ready");
	}
	if (gpio_is_ready_dt(&busy_gpio)) {
		gpio_pin_configure_dt(&busy_gpio, GPIO_INPUT);
	}

	/* DC square-wave test first, so the analyzer can see
	 * whether the DC pin/wire works at all, before the
	 * driver starts using it. */
	dc_toggle_test();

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

	display_blanking_off(disp);

	if (!gpio_is_ready_dt(&busy_gpio)) {
		LOG_ERR("BUSY gpio not ready");
	} else {
		LOG_INF("BUSY at start: %d", gpio_pin_get_dt(&busy_gpio));
		k_thread_create(&busy_thread, busy_stack,
				K_THREAD_STACK_SIZEOF(busy_stack),
				busy_watch_thread, NULL, NULL, NULL,
				5, 0, K_NO_WAIT);
	}

	/*
	 * Full-refresh clear first. The first display_write
	 * below would otherwise be a PARTIAL refresh (the
	 * overlay has a partial profile and blanking is off),
	 * and a partial update with no prior full refresh --
	 * comparing against whatever junk was in RAM at
	 * power-on -- ghosts and speckles. So: blanking on
	 * (selects the full profile), write all-white, blanking
	 * off (triggers the full update), wait for it to
	 * finish. Only then draw the pattern.
	 * The wait is now a BUSY verification, not a blind 3 s
	 * sleep: a clear that never started is reported, not
	 * silently papered over.
	 */
	memset(fb, 0xff, sizeof(fb)); /* all white */
	display_blanking_on(disp);
	int ret = display_write(disp, 0, 0, &desc, fb);
	LOG_INF("full clear write: %d (expect 0)", ret);
	display_blanking_off(disp);
	LOG_INF("full clear triggered, waiting for BUSY");
	if (wait_refresh_done(500, 10000) < 0) {
		LOG_ERR("full clear did not run");
	}

	draw_test_pattern();
	ret = display_write(disp, 0, 0, &desc, fb);
	LOG_INF("first display_write: %d (expect 0)", ret);
	if (wait_refresh_done(500, 10000) < 0) {
		LOG_ERR("pattern refresh did not run");
	}

	/* Second frame, inverted -- proves a second refresh works too. */
	k_sleep(K_SECONDS(5));
	for (size_t i = 0; i < sizeof(fb); i++) {
		fb[i] = (uint8_t)~fb[i];
	}
	ret = display_write(disp, 0, 0, &desc, fb);
	LOG_INF("second display_write (inverted): %d (expect 0)", ret);
	if (wait_refresh_done(500, 10000) < 0) {
		LOG_ERR("inverted refresh did not run");
	}

	k_thread_join(&busy_thread, K_FOREVER);
	LOG_INF("BUSY: %d high samples, longest sustained high %d x 10ms",
		busy_high_samples, busy_max_consec);
	if (busy_max_consec >= 20) {
		LOG_INF("BUSY pulsed: panel is connected and refreshing");
	} else {
		LOG_ERR("BUSY never pulsed: panel not driving BUSY -- "
			"check power, RST, and the BUSY wire (P2.06)");
	}

	rst_probe();

	return 0;
}

int draw_hello_world(void)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	const char *s = "Hello World";
	int scale = 3;
	/* Text width: 11 chars * 6 cols * 3 px, minus the last gap. */
	int w = (int)strlen(s) * 6 * scale - scale;
	int h = 7 * scale;

	memset(fb, 0xff, sizeof(fb)); /* all white */
	draw_text((EPD_WIDTH - w) / 2, (EPD_HEIGHT - h) / 2, s, scale);
	return draw_with_retry(display);
}

/*
 * Draw an arbitrary string from an MQTT payload, centered, scale 3.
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
int draw_text_basic(char *s)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	int scale = 6;
	/* Text width: N chars * 6 cols * 3 px, minus the last gap. */
	int w = (int)strlen(s) * 6 * scale - scale;
	int h = 7 * scale;

	memset(fb, 0xff, sizeof(fb)); /* all white */
	draw_text((EPD_WIDTH - w) / 2, (EPD_HEIGHT - h) / 2, s, scale);
	return draw_with_retry(display);
}

