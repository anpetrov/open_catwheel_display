/*
 * Forked SSD1680-class (IL3895) e-paper driver for the catwheel display.
 *
 * Derived from zephyr/drivers/display/ssd16xx.c (Andreas Sandberg, PHYTEC
 * Messtechnik, NXP), which is what this device ran on until 2026-12-08.
 * That driver's command layer is faithful to the datasheet and is copied
 * here essentially unchanged; what changed is who decides what.
 *
 * Three things about ssd16xx.c cost this device a day of debugging and
 * ~11 kB of SPI per draw, and they are the reason the file exists:
 *
 *   1. ssd16xx_write() calls ssd16xx_update_display() whenever "blanking"
 *      happens to be off. A function called write can therefore start a
 *      2.5 s waveform. The application was calling display_write() purely
 *      to make the driver resend its profile registers after a power
 *      cycle, and paying for a refresh it never asked for.
 *   2. ssd16xx_set_profile() returns early when the requested profile is
 *      already the cached one. The cache survives the panel losing power,
 *      so after a rail cycle the driver believes the registers are loaded
 *      when the controller has none of them. The workaround was the write
 *      in (1), which paid for itself only by accident.
 *   3. ssd16xx_write_cmd() waits for BUSY with `while (pin > 0)
 *      k_msleep(10)` -- no bound. One controller that never finishes an
 *      update is one thread that never returns.
 *
 * Here: a write is a write, an activation is an activation, the profile
 * cache is gone (the application reconfigures after every power-up because
 * that is what the hardware requires), and every BUSY wait is bounded.
 *
 * Two planes, one truth: this panel has its power removed between draws,
 * so whatever the controller's RED RAM holds is irrelevant -- it is gone.
 * The application keeps the frame that is on the glass in its own memory
 * and hands it to panel_epd_write_frame() as @p prev, which is what makes
 * a partial update meaningful rather than a coin flip.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT catwheel_il3895

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mipi_dbi.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "panel_il3895.h"

LOG_MODULE_REGISTER(panel_il3895, CONFIG_PANEL_IL3895_LOG_LEVEL);

/* Command set. Names follow the SSD1680 datasheet, not the upstream
 * driver's: GDO_CTRL there is this controller's DRIVER_OUTPUT_CONTROL, and
 * calling a gate/source configuration register after the wrong letter is
 * how the geometry confusion in docs/HARDWARE.md started.
 */
#define CMD_DRIVER_OUTPUT	0x01	/* gate/source count, scan direction */
#define CMD_GDV_CTRL		0x03	/* gate driving voltage */
#define CMD_SDV_CTRL		0x04	/* source driving voltage */
#define CMD_BOOSTER_SOFTSTART	0x0c
#define CMD_DEEP_SLEEP		0x10
#define CMD_ENTRY_MODE		0x11
#define CMD_SW_RESET		0x12
#define CMD_TSENSOR_SEL		0x18	/* temperature sensor selection */
#define CMD_TSENS_CTRL		0x1a	/* temperature value, when no sensor */
#define CMD_MASTER_ACT		0x20
#define CMD_UPDATE_CTRL1	0x21	/* where the previous frame comes from */
#define CMD_UPDATE_CTRL2	0x22	/* what the activation does */
#define CMD_WRITE_RAM		0x24	/* black/white plane: the new frame */
#define CMD_WRITE_RED_RAM	0x26	/* red plane: the previous frame */
#define CMD_VCOM_VOLTAGE	0x2c
#define CMD_LOAD_WS_OTP		0x31
#define CMD_UPDATE_LUT		0x32
#define CMD_DUMMY_LINE		0x3a
#define CMD_GATE_LINE_WIDTH	0x3b
#define CMD_BWF_CTRL		0x3c
/* Not implemented, deliberately: upstream's ram-ping-pong-mode2 writes ten
 * display-option bytes with F[6] set to this register before a partial
 * update (ssd16xx_enable_ram_pingpong()), which tells the controller to
 * swap which RAM plane is "current" after display mode 2 -- the mechanism
 * that lets a controller that keeps its RAM powered handle back-to-back
 * partials without the driver rewriting both planes.
 *
 * It is not in this byte stream for two reasons. This device rewrites both
 * planes from its own memory on every partial, so it has no use for the
 * swap; and upstream's own define for it (SSD16XX_CMD_OTP_SELECTION_CTRL =
 * 0x37) is not the register the SSD1680 datasheet calls OTP SELECTION
 * CONTROL, so the write would be a guess dressed up as a port. If a partial
 * ever reports success and paints nothing and the display-mode /
 * update-ctrl1 knobs have not fixed it, this is the third thing to try --
 * with the datasheet open, not from here.
 */
#define CMD_RAM_XPOS_CTRL	0x44	/* page axis window   (height/8) */
#define CMD_RAM_YPOS_CTRL	0x45	/* gate axis window   (width)   */
#define CMD_RAM_XPOS_CNTR	0x4e
#define CMD_RAM_YPOS_CNTR	0x4f

/* DISPLAY_UPDATE_CTRL2 (0x22) bits. */
#define CTRL2_ENABLE_CLK	BIT(7)
#define CTRL2_ENABLE_ANALOG	BIT(6)
#define CTRL2_LOAD_TEMPERATURE	BIT(5)
#define CTRL2_LOAD_LUT		BIT(4)
#define CTRL2_MODE2		BIT(3)	/* gen-2 only: display mode 2 */
#define CTRL2_DISPLAY		BIT(2)
#define CTRL2_DISABLE_ANALOG	BIT(1)
#define CTRL2_DISABLE_CLK	BIT(0)

/* What upstream uses for ssd1680, kept as the default so the first bench
 * run of a partial update is compared against configuration that is known
 * to work rather than against a guess.
 */
#define CTRL2_FULL_DEFAULT	(CTRL2_DISPLAY)
#define CTRL2_PARTIAL_DEFAULT	(CTRL2_DISPLAY | CTRL2_MODE2)

/* Data entry mode for the orientation this device has always run in, and
 * the value the framebuffer layout was verified against: X decrement,
 * Y increment. Changing it without changing the framebuffer indexing in
 * display.c gives a panel that is vertically mirrored or transposed --
 * pixel-for-pixel consistent on both planes, so both RAM writes still look
 * correct in a hex dump. Only the glass can tell you.
 */
#define ENTRY_MODE_NORMAL	0x06	/* XDYIY */

#define PIXELS_PER_BYTE		8
#define DEEP_SLEEP_ENTER	0x01
#define TR_VALUE_25C		(25U * 256U)	/* fixed 25 C, scaled */

struct panel_profile {
	const uint8_t *lut;
	size_t lut_len;
	const uint8_t *gdv;
	size_t gdv_len;
	const uint8_t *sdv;
	size_t sdv_len;
	uint8_t vcom;
	uint8_t bwf;
	uint8_t dummy_line;
	uint8_t gate_line_width;
	uint8_t ctrl2_mode;		/* low bits of 0x22 for this profile */
	uint8_t ctrl1;			/* only used when has_ctrl1 */
	bool has_vcom;
	bool has_bwf;
	bool has_dummy_line;
	bool has_gate_line_width;
	bool has_ctrl1;
	bool exists;			/* the child node is in the devicetree */
};

struct panel_config {
	const struct device *mipi_dev;
	struct mipi_dbi_config dbi_config;
	struct gpio_dt_spec busy_gpio;
	uint16_t width;			/* gate/source count, see the header */
	uint16_t height;
	uint8_t tssv;
	const uint8_t *softstart;
	size_t softstart_len;
	int cmd_timeout_ms;
	bool deep_sleep_after_draw;
	struct panel_profile profiles[2];
};

struct panel_data {
	enum panel_epd_mode mode;
	uint8_t last_ctrl2;
	bool configured;		/* since the last power-up */
};

static int busy_wait_idle(const struct device *dev, int timeout_ms,
			  const char *why)
{
	const struct panel_config *config = dev->config;
	int64_t t0 = k_uptime_get();

	for (;;) {
		int pin = gpio_pin_get_dt(&config->busy_gpio);

		if (pin < 0) {
			LOG_ERR("BUSY read failed (%d) %s", pin, why);
			return pin;
		}
		if (pin == 0) {
			return 0;
		}
		if (k_uptime_get() - t0 > timeout_ms) {
			/* Loud, because every other BUSY failure in this
			 * project's history has been silent, and a controller
			 * stuck busy is the one failure mode a battery device
			 * must not sit on: the caller takes the rail away. */
			LOG_ERR("BUSY still high after %d ms %s",
				timeout_ms, why);
			return -ETIMEDOUT;
		}
		k_msleep(2);
	}
}

static int panel_cmd(const struct device *dev, uint8_t cmd,
		     const uint8_t *data, size_t len)
{
	const struct panel_config *config = dev->config;
	int err;

	/* Never address a controller that is still driving waveforms. The
	 * bound is the difference between this and upstream; see (3) at the
	 * top of the file. */
	err = busy_wait_idle(dev, config->cmd_timeout_ms, "before command");
	if (err < 0) {
		return err;
	}

	err = mipi_dbi_command_write(config->mipi_dev, &config->dbi_config,
				     cmd, data, len);
	if (err < 0) {
		LOG_ERR("cmd 0x%02x (%zu bytes) failed: %d", cmd, len, err);
	}

	(void)mipi_dbi_release(config->mipi_dev, &config->dbi_config);
	return err;
}

static int panel_cmd_u8(const struct device *dev, uint8_t cmd, uint8_t val)
{
	return panel_cmd(dev, cmd, &val, 1);
}

/* SSD1680-class coordinate widths: the page axis fits in a byte, the gate
 * axis is 16 bits little-endian. Copied from the driver's quirks table.
 */
static size_t push_x_param(const struct device *dev, uint8_t *data, uint16_t x)
{
	ARG_UNUSED(dev);
	data[0] = (uint8_t)x;
	return 1;
}

static size_t push_y_param(const struct device *dev, uint8_t *data, uint16_t y)
{
	ARG_UNUSED(dev);
	sys_put_le16(sys_cpu_to_le16(y), data);
	return 2;
}

static int set_ram_window(const struct device *dev, uint16_t page_start,
			  uint16_t page_end, uint16_t gate_start,
			  uint16_t gate_end, uint16_t ptr_page,
			  uint16_t ptr_gate)
{
	uint8_t tmp[4];
	size_t len;
	int err;

	len = push_x_param(dev, tmp, page_start);
	len += push_x_param(dev, tmp + len, page_end);
	err = panel_cmd(dev, CMD_RAM_XPOS_CTRL, tmp, len);
	if (err < 0) {
		return err;
	}

	len = push_y_param(dev, tmp, gate_start);
	len += push_y_param(dev, tmp + len, gate_end);
	err = panel_cmd(dev, CMD_RAM_YPOS_CTRL, tmp, len);
	if (err < 0) {
		return err;
	}

	len = push_x_param(dev, tmp, ptr_page);
	err = panel_cmd(dev, CMD_RAM_XPOS_CNTR, tmp, len);
	if (err < 0) {
		return err;
	}

	len = push_y_param(dev, tmp, ptr_gate);
	return panel_cmd(dev, CMD_RAM_YPOS_CNTR, tmp, len);
}

/* One whole frame into one plane, in a single RAM command.
 *
 * The window and pointer arithmetic is the upstream driver's, for the
 * full-frame NORMAL-orientation case only, transcribed rather than
 * re-derived: pages descend from the last one to the first while the gate
 * counter runs 0..width-1, which is what makes fb[(y/8)*EPD_WIDTH + x] come
 * out of the glass the right way up. Both planes use this same call, so the
 * controller's comparison of them is pixel aligned -- the property that
 * makes a partial update mean what it says.
 */
static int write_plane(const struct device *dev, uint8_t ram_cmd,
		       const uint8_t *frame)
{
	const struct panel_config *config = dev->config;
	uint16_t panel_h = config->height -
			   (config->height % PIXELS_PER_BYTE);
	uint16_t last_page = (uint16_t)((panel_h - 1) / PIXELS_PER_BYTE);
	uint16_t last_gate = config->width - 1;
	int err;

	err = set_ram_window(dev, last_page, 0, 0, last_gate, last_page, 0);
	if (err < 0) {
		return err;
	}

	return panel_cmd(dev, ram_cmd, frame, panel_h * config->width /
							 PIXELS_PER_BYTE);
}

static int activate_cmd(const struct device *dev, uint8_t ctrl2)
{
	int err;

	err = panel_cmd_u8(dev, CMD_UPDATE_CTRL2, ctrl2);
	if (err < 0) {
		return err;
	}

	return panel_cmd(dev, CMD_MASTER_ACT, NULL, 0);
}

/* Load the waveforms and analog settings for one profile. Called from
 * panel_epd_configure() after every power-up, so there is no cache to be
 * wrong about -- which is the whole reason the profile-forcing write that
 * this fork deleted was ever needed.
 */
static int apply_profile(const struct device *dev, enum panel_epd_mode mode)
{
	const struct panel_config *config = dev->config;
	const struct panel_profile *p = &config->profiles[mode];
	int err;

	if (p->lut_len) {
		LOG_DBG("profile %d: custom LUT, %zu bytes", mode,
			p->lut_len);
		err = panel_cmd(dev, CMD_UPDATE_LUT, p->lut, p->lut_len);
	} else if (config->tssv) {
		/* The internal (or external) sensor is the source of the
		 * temperature and the waveforms come from OTP at activation,
		 * via CTRL2_LOAD_LUT|LOAD_TEMPERATURE. This is the path this
		 * panel has always used.
		 */
		LOG_DBG("profile %d: waveforms and temperature from OTP",
			mode);
		err = panel_cmd_u8(dev, CMD_TSENSOR_SEL, config->tssv);
	} else {
		/* No sensor: bring up the clock, tell the controller what
		 * temperature to believe, then load the waveforms. Upstream's
		 * path, kept so tssv = 0 still works.
		 */
		uint8_t tr[2];

		sys_put_be16(TR_VALUE_25C, tr);
		err = activate_cmd(dev, CTRL2_ENABLE_CLK);
		if (err == 0) {
			err = panel_cmd(dev, CMD_TSENS_CTRL, tr, sizeof(tr));
		}
		if (err == 0) {
			err = panel_cmd(dev, CMD_LOAD_WS_OTP, NULL, 0);
		}
	}
	if (err < 0) {
		return err;
	}

	if (p->has_dummy_line) {
		err = panel_cmd_u8(dev, CMD_DUMMY_LINE, p->dummy_line);
		if (err < 0) {
			return err;
		}
	}

	if (p->has_gate_line_width) {
		err = panel_cmd_u8(dev, CMD_GATE_LINE_WIDTH,
				   p->gate_line_width);
		if (err < 0) {
			return err;
		}
	}

	if (p->gdv_len) {
		err = panel_cmd(dev, CMD_GDV_CTRL, p->gdv, p->gdv_len);
		if (err < 0) {
			return err;
		}
	}

	if (p->sdv_len) {
		err = panel_cmd(dev, CMD_SDV_CTRL, p->sdv, p->sdv_len);
		if (err < 0) {
			return err;
		}
	}

	if (p->has_vcom) {
		err = panel_cmd_u8(dev, CMD_VCOM_VOLTAGE, p->vcom);
		if (err < 0) {
			return err;
		}
	}

	if (p->has_bwf) {
		err = panel_cmd_u8(dev, CMD_BWF_CTRL, p->bwf);
		if (err < 0) {
			return err;
		}
	}

	return panel_cmd_u8(dev, CMD_ENTRY_MODE, ENTRY_MODE_NORMAL);
}

int panel_epd_configure(const struct device *dev, enum panel_epd_mode mode)
{
	const struct panel_config *config = dev->config;
	struct panel_data *data = dev->data;
	uint16_t last_gate = config->width - 1;
	uint8_t gdo[3];
	size_t gdo_len;
	int err;

	if (mode != PANEL_EPD_FULL && mode != PANEL_EPD_PARTIAL) {
		return -EINVAL;
	}

	if (mode == PANEL_EPD_PARTIAL && !config->profiles[mode].exists) {
		return -ENOTSUP;
	}

	/* Software reset as well as the hardware pulse the application gives
	 * RST: the hardware edge is what actually powers the logic up out of
	 * its reset state, and this is what makes the register file
	 * deterministic if the two ever disagree.
	 */
	err = panel_cmd(dev, CMD_SW_RESET, NULL, 0);
	if (err < 0) {
		return err;
	}

	err = busy_wait_idle(dev, config->cmd_timeout_ms, "after soft reset");
	if (err < 0) {
		return err;
	}

	gdo_len = push_y_param(dev, gdo, last_gate);
	gdo[gdo_len++] = 0U;			/* GD=0 SM=0 TB=0 */
	err = panel_cmd(dev, CMD_DRIVER_OUTPUT, gdo, gdo_len);
	if (err < 0) {
		return err;
	}

	if (config->softstart_len) {
		err = panel_cmd(dev, CMD_BOOSTER_SOFTSTART, config->softstart,
				config->softstart_len);
		if (err < 0) {
			return err;
		}
	}

	err = apply_profile(dev, mode);
	if (err < 0) {
		return err;
	}

	data->mode = mode;
	data->configured = true;

	LOG_DBG("configured for %s", panel_epd_mode_name(mode));
	return 0;
}

int panel_epd_write_frame(const struct device *dev, const uint8_t *fb,
			  const uint8_t *prev)
{
	const struct panel_data *data = dev->data;
	int err;

	if (fb == NULL) {
		return -EINVAL;
	}

	if (!data->configured) {
		/* Talking registers to a controller that has just been
		 * power-cycled is exactly the state that produced a panel
		 * reporting success and painting nothing. */
		LOG_ERR("write_frame before configure -- refusing");
		return -EPERM;
	}

	if (data->mode == PANEL_EPD_PARTIAL) {
		if (prev == NULL) {
			return -EINVAL;
		}
		/* Previous frame first, as the vendor demos do. Order cannot
		 * matter for correctness here -- each plane gets its own
		 * window and pointer -- but it matters for the failure mode:
		 * if the second write is lost, the panel updates with a
		 * stale new frame, which is visible, rather than with a
		 * stale old frame, which is not.
		 */
		err = write_plane(dev, CMD_WRITE_RED_RAM, prev);
		if (err < 0) {
			return err;
		}
	}

	err = write_plane(dev, CMD_WRITE_RAM, fb);
	if (err < 0) {
		return err;
	}

	if (IS_ENABLED(CONFIG_PANEL_IL3895_RED_RAM_ON_FULL) &&
	    data->mode == PANEL_EPD_FULL) {
		/* Only meaningful if the rail stays up and something later
		 * trusts the controller's own copy of the previous frame.
		 * This device keeps its own copy and rewrites both planes
		 * anyway, so by default this is 3750 bytes nobody reads.
		 */
		err = write_plane(dev, CMD_WRITE_RED_RAM, fb);
	}

	return err;
}

int panel_epd_activate(const struct device *dev)
{
	const struct panel_config *config = dev->config;
	struct panel_data *data = dev->data;
	const struct panel_profile *p = &config->profiles[data->mode];
	uint8_t ctrl2;
	int err;

	if (!data->configured) {
		return -EPERM;
	}

	if (p->has_ctrl1) {
		err = panel_cmd_u8(dev, CMD_UPDATE_CTRL1, p->ctrl1);
		if (err < 0) {
			return err;
		}
	}

	/* LUT and temperature come from OTP unless a custom LUT was loaded,
	 * matching upstream's rule (load_lut = no custom LUT).
	 */
	ctrl2 = CTRL2_ENABLE_CLK | CTRL2_ENABLE_ANALOG |
		(p->lut_len ? 0 : CTRL2_LOAD_LUT) |
		((p->lut_len || !config->tssv) ? 0 : CTRL2_LOAD_TEMPERATURE) |
		p->ctrl2_mode | CTRL2_DISABLE_ANALOG | CTRL2_DISABLE_CLK;

	data->last_ctrl2 = ctrl2;

	/* Deliberately no BUSY wait: the application verifies the refresh.
	 * A driver that waits here becomes a second opinion, and the last
	 * time this project had two opinions about whether a refresh had
	 * finished, the one that spoke first was wrong.
	 */
	return activate_cmd(dev, ctrl2);
}

int panel_epd_deep_sleep(const struct device *dev)
{
	int err;

	err = panel_cmd_u8(dev, CMD_DEEP_SLEEP, DEEP_SLEEP_ENTER);
	if (err < 0) {
		return err;
	}

	/* Bounded, like everything else in here. The vendor demo waits for
	 * BUSY with no timeout at this point.
	 */
	return busy_wait_idle(dev,
			      CONFIG_PANEL_IL3895_DEEP_SLEEP_TIMEOUT_MS,
			      "after deep sleep");
}

bool panel_epd_partial_supported(const struct device *dev)
{
	const struct panel_config *config = dev->config;

	return config->profiles[PANEL_EPD_PARTIAL].exists;
}

bool panel_epd_wants_deep_sleep(const struct device *dev)
{
	const struct panel_config *config = dev->config;

	return config->deep_sleep_after_draw;
}

size_t panel_epd_frame_size(const struct device *dev)
{
	const struct panel_config *config = dev->config;
	uint16_t panel_h = config->height -
			   (config->height % PIXELS_PER_BYTE);

	return (size_t)panel_h * config->width / PIXELS_PER_BYTE;
}

const char *panel_epd_mode_name(enum panel_epd_mode mode)
{
	return mode == PANEL_EPD_PARTIAL ? "partial" : "full";
}

enum panel_epd_mode panel_epd_last_mode(const struct device *dev)
{
	const struct panel_data *data = dev->data;

	return data->mode;
}

uint8_t panel_epd_last_ctrl2(const struct device *dev)
{
	const struct panel_data *data = dev->data;

	return data->last_ctrl2;
}

/* --- the generic display API -------------------------------------------
 *
 * Deliberately almost empty, and returning -ENOSYS rather than being left
 * NULL: display_write() and friends are inline wrappers that call through
 * without checking, so a NULL hook is a crash and an explicit refusal is a
 * log line.
 *
 * The reason there is no .write is the reason the fork exists. Upstream's
 * write() starts a refresh depending on a "blanking" flag that has nothing
 * to do with what the caller asked for. Any caller that wants the panel to
 * change must go through panel_epd_write_frame() + panel_epd_activate(),
 * where the two steps are visible at the call site.
 */

static int panel_api_write(const struct device *dev, const uint16_t x,
			   const uint16_t y,
			   const struct display_buffer_descriptor *desc,
			   const void *buf)
{
	ARG_UNUSED(dev); ARG_UNUSED(x); ARG_UNUSED(y);
	ARG_UNUSED(desc); ARG_UNUSED(buf);
	LOG_ERR("display_write() refused: use panel_epd_write_frame() and "
		"panel_epd_activate()");
	return -ENOSYS;
}

static int panel_api_read(const struct device *dev, const uint16_t x,
			  const uint16_t y,
			  const struct display_buffer_descriptor *desc,
			  void *buf)
{
	ARG_UNUSED(dev); ARG_UNUSED(x); ARG_UNUSED(y);
	ARG_UNUSED(desc); ARG_UNUSED(buf);
	/* Reading the panel's RAM needs MISO, which is not wired on this
	 * HAT, and would report the controller's opinion of what it painted
	 * rather than what the glass shows anyway.
	 */
	return -ENOSYS;
}

static int panel_api_clear(const struct device *dev)
{
	ARG_UNUSED(dev);
	/* "Clear" is a draw like any other, and a draw on this device is
	 * power on, configure, write, activate, verify, power off. A caller
	 * that wants white on the glass paints white.
	 */
	return -ENOSYS;
}

static int panel_api_blanking_on(const struct device *dev)
{
	ARG_UNUSED(dev);
	/* Upstream overloaded this to select the refresh profile and, by
	 * pairing with blanking_off(), to decide whether a write activates.
	 * Both jobs now belong to panel_epd_configure().
	 */
	return -ENOSYS;
}

static int panel_api_blanking_off(const struct device *dev)
{
	ARG_UNUSED(dev);
	/* Upstream: triggers the update. See panel_epd_activate(). */
	return -ENOSYS;
}

static int panel_api_set_pixel_format(const struct device *dev,
				      const enum display_pixel_format format)
{
	ARG_UNUSED(dev);

	/* MONO10 is what the framebuffer actually is and what upstream
	 * reports: one bit per pixel, one byte per column of 8 (VTILED), MSB
	 * first, and a *set* bit meaning white. The last of those is the one
	 * worth stating, because it is the assumption the host renderer in
	 * tests/panel_render decodes against -- an inverted buffer paints a
	 * photographic negative and every byte count still looks right.
	 */
	if (format != PIXEL_FORMAT_MONO10) {
		return -ENOTSUP;
	}

	return 0;
}

static void panel_api_get_capabilities(const struct device *dev,
				       struct display_capabilities *caps)
{
	const struct panel_config *config = dev->config;

	memset(caps, 0, sizeof(*caps));
	caps->x_resolution = config->width;
	/* Not height: the last partial byte row is not driven, and the
	 * framebuffer has no rows for it either. Reporting 122 here would
	 * invite a caller to write a 123rd row into memory that is not there.
	 */
	caps->y_resolution = config->height -
			     (config->height % PIXELS_PER_BYTE);
	caps->supported_pixel_formats = PIXEL_FORMAT_MONO10;
	caps->current_pixel_format = PIXEL_FORMAT_MONO10;
	caps->screen_info = SCREEN_INFO_MONO_MSB_FIRST | SCREEN_INFO_EPD |
			    SCREEN_INFO_MONO_VTILED;
	caps->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

static const struct display_driver_api panel_driver_api = {
	.blanking_on = panel_api_blanking_on,
	.blanking_off = panel_api_blanking_off,
	.write = panel_api_write,
	.read = panel_api_read,
	.clear = panel_api_clear,
	.get_capabilities = panel_api_get_capabilities,
	.set_pixel_format = panel_api_set_pixel_format,
};

static int panel_init(const struct device *dev)
{
	const struct panel_config *config = dev->config;
	struct panel_data *data = dev->data;
	int err;

	if (!device_is_ready(config->mipi_dev)) {
		LOG_ERR("MIPI DBI device %s not ready",
			config->mipi_dev->name);
		return -ENODEV;
	}

	if (!gpio_is_ready_dt(&config->busy_gpio)) {
		LOG_ERR("BUSY GPIO not ready");
		return -ENODEV;
	}

	/* Input at boot so the pin is never left to float if anything reads
	 * it before the application configures it properly at the first
	 * power-on -- which it does, with its own pull, and that
	 * configuration is the one the diagnostics are written against.
	 */
	err = gpio_pin_configure_dt(&config->busy_gpio, GPIO_INPUT);
	if (err < 0) {
		return err;
	}

	data->mode = PANEL_EPD_FULL;
	data->configured = false;

	/* Nothing else happens here, and that is the point.
	 *
	 * The upstream driver's init reset the controller, cleared both RAM
	 * planes and ran a full activation -- a ~2.5 s refresh and ~25 mA,
	 * at boot, on a device that is meant to spend its life at 40 uA, and
	 * the reason the application needs epd_boot_power_off() to abort it.
	 * That is also why this driver is silent about power and about RST:
	 * the rail is gated by the RST pin, the application owns RST, and
	 * the controller is configured once per power-up by
	 * panel_epd_configure(), which is where a device that loses its
	 * supply between draws has to configure it anyway.
	 */
	LOG_INF("panel ready: %ux%u, partial %ssupported, %zu byte frame",
		config->width, config->height,
		config->profiles[PANEL_EPD_PARTIAL].exists ? "" : "not ",
		panel_epd_frame_size(dev));

	return 0;
}

/* Byte arrays from the devicetree: an absent property becomes an empty
 * array, and an empty array means "don't touch that register / use OTP".
 *
 * The child name has to be a separate macro argument: DT_CHILD(n, full)
 * expands to a node path and cannot be pasted into an identifier, so the
 * arrays are named from (node, child, property) tokens and looked up the
 * same way below.
 */
#define PANEL_NODE_ARRAY(n, p)						\
	static const uint8_t arr_##n##_##p[] = DT_PROP_OR(n, p, {});

#define PANEL_CHILD_ARRAY(n, child, p)					\
	static const uint8_t arr_##n##_##child##_##p[] =		\
		DT_PROP_OR(DT_CHILD(n, child), p, {});

/* The DISPLAY_MODE bits for one profile: what the overlay says, or what
 * upstream sends for an ssd1680 when the overlay does not say. Spelled out
 * as its own macro so the BUILD_ASSERTs below and the initializer cannot
 * drift apart -- the default is a choice, and a choice worth checking is a
 * choice worth stating once.
 *
 * The outer parentheses are load-bearing, not style. DT_PROP_OR() expands
 * to `DT_HAS_PROP(...) ? DT_PROP(...) : default_value` with no parentheses
 * around the default, so a default that is itself an expression -- here a
 * ternary choosing between two profiles -- reaches as far right as it can
 * and swallows whatever the caller applies to the result. The first version
 * of this had the ternary exposed, which initialized ctrl2_mode correctly
 * (a struct initializer *is* the whole expression) while making every
 * assertion about it check something else: right in the binary, wrong in the
 * check. That asymmetry is what the assertions below are for, and they
 * caught it on the first build.
 */
#define PANEL_CTRL2_MODE(n, child, which)				\
	(DT_PROP_OR(DT_CHILD(n, child), display_mode,			\
		    (which) == PANEL_EPD_PARTIAL ? CTRL2_PARTIAL_DEFAULT \
						 : CTRL2_FULL_DEFAULT))

/* Profiles are read by child node name, as upstream does, so the overlay
 * keeps the shape of zephyr/boards/shields/waveshare_epaper's own
 * gdey0213b74 overlay -- the in-tree reference for this geometry.
 *
 * display_mode defaults per profile rather than in the binding, so that the
 * default is visible next to the two values it chooses between.
 */
#define PANEL_PROFILE(n, which, child)					\
	[which] = {							\
		.exists = DT_NODE_EXISTS(DT_CHILD(n, child)),		\
		.lut = arr_##n##_##child##_lut,				\
		.lut_len = sizeof(arr_##n##_##child##_lut),		\
		.gdv = arr_##n##_##child##_gdv,				\
		.gdv_len = sizeof(arr_##n##_##child##_gdv),		\
		.sdv = arr_##n##_##child##_sdv,				\
		.sdv_len = sizeof(arr_##n##_##child##_sdv),		\
		.vcom = DT_PROP_OR(DT_CHILD(n, child), vcom, 0),	\
		.has_vcom = DT_NODE_HAS_PROP(DT_CHILD(n, child), vcom),	\
		.bwf = DT_PROP_OR(DT_CHILD(n, child), border_waveform, 0), \
		.has_bwf = DT_NODE_HAS_PROP(DT_CHILD(n, child),		\
					    border_waveform),		\
		.dummy_line = DT_PROP_OR(DT_CHILD(n, child), dummy_line, 0), \
		.has_dummy_line = DT_NODE_HAS_PROP(DT_CHILD(n, child),	\
						   dummy_line),		\
		.gate_line_width = DT_PROP_OR(DT_CHILD(n, child),	\
					      gate_line_width, 0),	\
		.has_gate_line_width = DT_NODE_HAS_PROP(DT_CHILD(n, child), \
							gate_line_width),	\
		.ctrl1 = DT_PROP_OR(DT_CHILD(n, child), update_ctrl1, 0), \
		.has_ctrl1 = DT_NODE_HAS_PROP(DT_CHILD(n, child),	\
					       update_ctrl1),		\
		.ctrl2_mode = PANEL_CTRL2_MODE(n, child, which),		\
	}

#define PANEL_DEFINE(n)							\
	BUILD_ASSERT(DT_PROP(n, width) <= 296,				\
		     "width is the source axis; an SSD1680-class part drives 296"); \
	BUILD_ASSERT(DT_PROP(n, height) <= 176,				\
		     "height is the gate axis; an SSD1680-class part drives 176"); \
	BUILD_ASSERT(DT_PROP(n, height) >= PIXELS_PER_BYTE,		\
		     "panel is shorter than one page");		\
	BUILD_ASSERT(DT_PROP(n, width) > 0, "zero width");		\
	/* display-mode is the low nibble of 0x22 -- the DISPLAY_MODE field
	 * plus MODE2. Anything outside it would silently turn on clock or
	 * analog enables from a typo in the overlay, which is the sort of
	 * thing a panel cannot survive and a log line will not show. The
	 * other half of why this is here: a binding default of -1 would
	 * arrive as 0xff and every refresh would look like a full one.
	 */								\
	BUILD_ASSERT((PANEL_CTRL2_MODE(n, full, PANEL_EPD_FULL) & ~0x0f) == 0, \
		     "display-mode of the full profile is outside bits 3:0"); \
	BUILD_ASSERT((PANEL_CTRL2_MODE(n, partial, PANEL_EPD_PARTIAL) & ~0x0f) == 0, \
		     "display-mode of the partial profile is outside bits 3:0"); \
									\
	PANEL_NODE_ARRAY(n, softstart);					\
	PANEL_CHILD_ARRAY(n, full, lut);				\
	PANEL_CHILD_ARRAY(n, full, gdv);				\
	PANEL_CHILD_ARRAY(n, full, sdv);				\
	PANEL_CHILD_ARRAY(n, partial, lut);				\
	PANEL_CHILD_ARRAY(n, partial, gdv);				\
	PANEL_CHILD_ARRAY(n, partial, sdv);				\
									\
	static const struct panel_config panel_cfg_##n = {		\
		.mipi_dev = DEVICE_DT_GET(DT_PARENT(n)),		\
		.dbi_config = {						\
			.mode = MIPI_DBI_MODE_SPI_4WIRE,		\
			.config = MIPI_DBI_SPI_CONFIG_DT(n,		\
				SPI_OP_MODE_MASTER | SPI_WORD_SET(8) |	\
				SPI_HOLD_ON_CS | SPI_LOCK_ON, 0),	\
		},							\
		.busy_gpio = GPIO_DT_SPEC_GET(n, busy_gpios),		\
		.width = DT_PROP(n, width),				\
		.height = DT_PROP(n, height),				\
		.tssv = DT_PROP_OR(n, tssv, 0),				\
		.softstart = arr_##n##_softstart,			\
		.softstart_len = sizeof(arr_##n##_softstart),		\
		.cmd_timeout_ms = DT_PROP_OR(n, cmd_timeout_ms, 1000),	\
		.deep_sleep_after_draw = DT_PROP_OR(n,			\
			deep_sleep_after_draw, false),			\
		.profiles = {						\
			PANEL_PROFILE(n, PANEL_EPD_FULL, full),		\
			PANEL_PROFILE(n, PANEL_EPD_PARTIAL, partial),	\
		},							\
	};								\
									\
	static struct panel_data panel_data_##n;			\
									\
	DEVICE_DT_DEFINE(n, panel_init, NULL, &panel_data_##n,		\
			 &panel_cfg_##n, POST_KERNEL,			\
			 CONFIG_DISPLAY_INIT_PRIORITY, &panel_driver_api)

DT_FOREACH_STATUS_OKAY(catwheel_il3895, PANEL_DEFINE);
