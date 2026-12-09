/**
 * @file
 * @brief Explicit-step driver API for the SSD1680-class (IL3895) panel.
 *
 * Forked from zephyr/drivers/display/ssd16xx.c. See drivers/display/
 * panel_il3895.c for what changed and why.
 *
 * The one API decision worth stating up front: nothing in here both writes
 * and refreshes. Upstream's ssd16xx_write() ends in a MASTER_ACTIVATION
 * whenever "blanking" happens to be off, which means a call named "write"
 * can start a 2.5 s waveform -- and it did, once per draw, as a side effect
 * of a call made only to reset the driver's profile cache. Here a write is
 * a write and an activation is an activation, and the application calls
 * them in that order.
 *
 * @brief Call sequence for one draw
 *
 *     panel_epd_configure(dev, mode);     // after the rail is up and RST pulsed
 *     panel_epd_write_frame(dev, fb, prev);
 *     panel_epd_activate(dev);            // returns as soon as it is issued
 *     ... application waits for BUSY to fall, and decides what that means
 *     panel_epd_deep_sleep(dev);          // optional, see the Kconfig
 */

#ifndef __PANEL_IL3895_H__
#define __PANEL_IL3895_H__

#include <zephyr/device.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Which waveform and which RAM planes a draw uses. */
enum panel_epd_mode {
	/** Both planes get the new frame; long waveform, no ghosts. */
	PANEL_EPD_FULL = 0,
	/** RED plane gets the previous frame, B/W plane the new one;
	 *  short waveform, diffs the two. Requires a valid @p prev.
	 */
	PANEL_EPD_PARTIAL = 1,
};

/**
 * @brief Bring the controller from power-on defaults to ready.
 *
 * Must be called once per power-up: the rail is removed between draws, so
 * every register the controller has is at its reset value when this runs.
 * It issues a software reset (belt and braces after the hardware pulse the
 * application gives RST), DRIVER_OUTPUT_CONTROL, the booster soft start and
 * the profile's waveform/analog registers, and selects the data entry mode.
 *
 * @param dev  The panel device, DT_CHOSEN(zephyr_display).
 * @param mode Which profile to load. PANEL_EPD_PARTIAL fails with -ENOTSUP
 *             when the devicetree node has no "partial" child.
 *
 * @retval 0        Ready to accept a frame.
 * @retval -ENOTSUP Partial requested but not configured.
 * @retval -ETIMEDOUT BUSY never went low after the reset.
 * @retval -EIO     SPI error.
 */
int panel_epd_configure(const struct device *dev, enum panel_epd_mode mode);

/**
 * @brief Load the RAM planes for the mode set by panel_epd_configure().
 *
 * No activation and no waveform: after this returns the controller knows
 * what the next update should look like and has done nothing about it.
 *
 * FULL: the new frame goes to the Black/White plane (0x24). The RED plane
 * is left alone, because this device owns the previous frame in its own
 * memory and rewrites both planes for every partial -- see
 * CONFIG_PANEL_IL3895_RED_RAM_ON_FULL for the case where you want it
 * written anyway.
 *
 * PARTIAL: @p prev to the RED plane (0x26), @p fb to the Black/White plane
 * (0x24). The two are written with identical window and pointer settings,
 * which is what makes the controller's pixel-by-pixel comparison meaningful.
 *
 * @param fb   Framebuffer in the layout the application uses: one byte per
 *             column of 8 pixels, page stride = panel width, set bit =
 *             white. panel_epd_frame_size() bytes.
 * @param prev The frame currently on the glass. Required for PARTIAL,
 *             ignored for FULL.
 *
 * @retval 0        Planes loaded.
 * @retval -EINVAL  PARTIAL with no previous frame to compare against.
 * @retval -EPERM   Called before panel_epd_configure().
 * @retval -EIO/-ETIMEDOUT Bus or BUSY failure.
 */
int panel_epd_write_frame(const struct device *dev, const uint8_t *fb,
			  const uint8_t *prev);

/**
 * @brief Start the update for the configured mode.
 *
 * Writes DISPLAY_UPDATE_CONTROL_2 (0x22), optionally UPDATE_CTRL1 (0x21),
 * then MASTER_ACTIVATION (0x20) and returns without waiting. This is
 * deliberate: the application owns the BUSY protocol, its timeouts, its
 * phase logging and its verdict, and a driver that waits here would be a
 * second, quieter opinion about whether the refresh happened.
 *
 * @retval 0        Activation issued. The panel is now busy.
 * @retval -EIO/-ETIMEDOUT Bus or BUSY failure.
 */
int panel_epd_activate(const struct device *dev);

/**
 * @brief Put the controller into deep sleep (DEEP_SLEEP_MODE, 0x10).
 *
 * Only useful if the rail stays up; if the application cuts VCC anyway this
 * changes nothing except that the panel is asked politely first. Bounded
 * wait on BUSY, so it cannot hang.
 */
int panel_epd_deep_sleep(const struct device *dev);

/** @brief True when the devicetree node has a "partial" profile. */
bool panel_epd_partial_supported(const struct device *dev);

/**
 * @brief True when the devicetree asks for DEEP_SLEEP_MODE after a draw.
 *
 * A property of the panel, not of the build: the application owns when the
 * rail comes off and asks before it does. See the binding's
 * deep-sleep-after-draw for why the answer is normally no.
 */
bool panel_epd_wants_deep_sleep(const struct device *dev);

/** @brief Size in bytes of one framebuffer for this panel. */
size_t panel_epd_frame_size(const struct device *dev);

/** @brief Name of a mode, for logs and the shell: "full" or "partial". */
const char *panel_epd_mode_name(enum panel_epd_mode mode);

/** @brief The mode set by the most recent panel_epd_configure(). */
enum panel_epd_mode panel_epd_last_mode(const struct device *dev);

/**
 * @brief The DISPLAY_UPDATE_CONTROL_2 byte sent by the last activation.
 *
 * For the log line. When a partial update reports success and paints
 * nothing, this is the byte to look at first, and having it in the log is
 * what makes that a reading rather than an argument.
 */
uint8_t panel_epd_last_ctrl2(const struct device *dev);

#ifdef __cplusplus
}
#endif

#endif /* __PANEL_IL3895_H__ */

/**
 * @}
 */
