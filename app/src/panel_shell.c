/**
 * @file
 * @brief Shell commands for the e-paper panel: refresh-mode A/B and the
 *        evidence the policy layer keeps about its own decisions.
 *
 * The reason this file exists is the bench. Every question worth asking
 * about a partial refresh -- does it paint, does it ghost, what does it cost
 * on the meter, does deep sleep change the idle current -- is a question
 * about the SAME panel on the SAME battery, answered twice with one setting
 * changed. Reflashing between data points changes more than the setting: it
 * re-runs boot, re-seats the HAT, and costs a battery swap.
 *
 * So the commands are deliberately blunt. `panel full` and `panel partial`
 * force the mode and repaint immediately, which is what a current-clamp
 * comparison needs: two presses, two waveforms, one meter reading each.
 *
 * @brief Note on blocking
 *
 * These commands run on the shell thread and a draw takes seconds (the
 * waveform) plus its power ramp and the settle and power-off that follow.
 * That is not a bug to fix here: a refresh that returns before the glass is
 * done is the bug this whole project was written to remove. The draw holds
 * draw_lock, so a payload arriving from the app thread while a `panel`
 * command is running queues behind it rather than interleaving with it.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/shell/shell.h>
#include <string.h>

#include "display.h"
#include "panel_il3895.h"

static const struct device *panel(void)
{
	return DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *disp = panel();
	struct epd_policy_stats s;

	ARG_UNUSED(argc); ARG_UNUSED(argv);

	epd_policy_get(&s);

	shell_print(sh, "panel %ux%u, %u byte frame, partial %ssupported",
		    DT_PROP(DT_NODELABEL(epd), width),
		    DT_PROP(DT_NODELABEL(epd), height),
		    (unsigned int)panel_epd_frame_size(disp),
		    panel_epd_partial_supported(disp) ? "" : "not ");

	shell_print(sh, "policy: %s, shadow %s, %u partials since full",
		    s.forced_mode < 0 ? "auto" :
			panel_epd_mode_name((enum panel_epd_mode)s.forced_mode),
		    s.shadow_valid ? "verified" : "absent (next draw full)",
		    s.partials_since_full);
	shell_print(sh, "counters: %llu full, %llu partial",
		    (unsigned long long)s.draws_full,
		    (unsigned long long)s.draws_partial);
	shell_print(sh, "thresholds: full after %u partials, full above %u%% "
		    "changed; timeouts %d ms full / %d ms partial",
		    CONFIG_PANEL_IL3895_MAX_PARTIALS,
		    CONFIG_PANEL_IL3895_PARTIAL_MAX_DIFF_PERCENT,
		    CONFIG_PANEL_IL3895_FULL_TIMEOUT_MS,
		    CONFIG_PANEL_IL3895_PARTIAL_TIMEOUT_MS);
	shell_print(sh, "deep sleep: %s (devicetree says %s)",
		    s.deep_sleep_override < 0 ? "follow devicetree" :
			(s.deep_sleep_override ? "on" : "off"),
		    panel_epd_wants_deep_sleep(disp) ? "yes" : "no");
	shell_print(sh, "last activation: %s, ctrl2 0x%02x",
		    panel_epd_mode_name(panel_epd_last_mode(disp)),
		    panel_epd_last_ctrl2(disp));

	return 0;
}

static int set_mode(const struct shell *sh, size_t argc, char **argv,
		    int mode, bool repaint)
{
	if (argc > 1) {
		shell_error(sh, "%s takes no arguments", argv[0]);
		return -EINVAL;
	}

	epd_policy_set_forced_mode(mode);

	if (!repaint) {
		return 0;
	}

	if (mode == PANEL_EPD_PARTIAL &&
	    !panel_epd_partial_supported(panel())) {
		shell_error(sh, "no \"partial\" profile in the devicetree: "
			    "the driver would refuse and the draw would fall "
			    "back to full anyway");
		return -ENOTSUP;
	}

	shell_print(sh, "repainting with a forced %s refresh...",
		    panel_epd_mode_name((enum panel_epd_mode)mode));

	int ret = epd_policy_repaint();

	if (ret) {
		shell_error(sh, "%s refresh failed (%d) -- see the log for "
			    "which stage refused", panel_epd_mode_name(mode),
			    ret);
		return ret;
	}

	return 0;
}

static int cmd_auto(const struct shell *sh, size_t argc, char **argv)
{
	return set_mode(sh, argc, argv, -1, false);
}

static int cmd_full(const struct shell *sh, size_t argc, char **argv)
{
	return set_mode(sh, argc, argv, PANEL_EPD_FULL, true);
}

static int cmd_partial(const struct shell *sh, size_t argc, char **argv)
{
	return set_mode(sh, argc, argv, PANEL_EPD_PARTIAL, true);
}

static int cmd_redraw(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *disp = panel();
	struct epd_policy_stats s;
	int ret;

	ARG_UNUSED(argc); ARG_UNUSED(argv);

	epd_policy_get(&s);
	shell_print(sh, "repainting (mode %s)...",
		    s.forced_mode < 0 ? "auto" :
			panel_epd_mode_name((enum panel_epd_mode)s.forced_mode));

	ret = epd_policy_repaint();
	if (ret) {
		shell_error(sh, "repaint failed (%d)", ret);
		return ret;
	}

	/* The point of reading the stats back is that "ok" from a draw means
	 * "BUSY rose and held low", which is not the same statement as "the
	 * glass shows what I wanted". ctrl2 and the mode are what make the
	 * log line match what you were trying to do.
	 */
	epd_policy_get(&s);
	shell_print(sh, "done: %s, ctrl2 0x%02x, %u partials since full",
		    panel_epd_mode_name(panel_epd_last_mode(disp)),
		    panel_epd_last_ctrl2(disp), s.partials_since_full);
	ARG_UNUSED(disp);

	return 0;
}

static int cmd_invalidate(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);

	epd_policy_invalidate();
	shell_print(sh, "shadow dropped; the next draw cannot use a partial");

	return 0;
}

static int cmd_sleep(const struct shell *sh, size_t argc, char **argv)
{
	if (argc != 2) {
		goto usage;
	}

	if (strcmp(argv[1], "auto") == 0) {
		epd_policy_set_deep_sleep(-1);
	} else if (strcmp(argv[1], "on") == 0) {
		epd_policy_set_deep_sleep(1);
	} else if (strcmp(argv[1], "off") == 0) {
		epd_policy_set_deep_sleep(0);
	} else {
		goto usage;
	}

	shell_print(sh, "deep sleep now %s", argv[1]);
	return 0;

usage:
	shell_error(sh, "usage: panel sleep auto|on|off");
	return -EINVAL;
}

/* Read BUSY with the pin configured the way the app configures it, so that
 * a "the panel is stuck busy" argument can be settled with a number instead
 * of an opinion. Between draws the rail is off, so this reads the level the
 * HAT presents when unpowered -- which is itself worth knowing.
 */
static int cmd_busy(const struct shell *sh, size_t argc, char **argv)
{
	struct gpio_dt_spec busy = GPIO_DT_SPEC_GET(DT_NODELABEL(epd),
						    busy_gpios);
	int samples = 8;
	int highs = 0;

	ARG_UNUSED(argc); ARG_UNUSED(argv);

	if (!gpio_is_ready_dt(&busy)) {
		shell_error(sh, "BUSY GPIO not ready");
		return -ENODEV;
	}

	int err = gpio_pin_configure_dt(&busy, GPIO_INPUT);

	if (err < 0) {
		shell_error(sh, "BUSY configure failed (%d)", err);
		return err;
	}

	for (int i = 0; i < samples; i++) {
		int v = gpio_pin_get_dt(&busy);

		if (v < 0) {
			shell_error(sh, "BUSY read failed (%d)", v);
			return v;
		}
		highs += v;
		k_msleep(5);
	}

	shell_print(sh, "BUSY high in %d/%d samples", highs, samples);

	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_panel,
	SHELL_CMD_ARG(status, NULL,
		      "Panel geometry, refresh policy, counters, last ctrl2",
		      cmd_status, 1, 0),
	SHELL_CMD_ARG(auto, NULL,
		      "Let the policy choose the refresh mode again",
		      cmd_auto, 1, 0),
	SHELL_CMD_ARG(full, NULL,
		      "Force a full refresh and repaint the framebuffer",
		      cmd_full, 1, 0),
	SHELL_CMD_ARG(partial, NULL,
		      "Force a partial refresh and repaint the framebuffer",
		      cmd_partial, 1, 0),
	SHELL_CMD_ARG(redraw, NULL,
		      "Repaint the framebuffer in the current mode",
		      cmd_redraw, 1, 0),
	SHELL_CMD_ARG(invalidate, NULL,
		      "Forget the frame on the glass (next draw is full)",
		      cmd_invalidate, 1, 0),
	SHELL_CMD_ARG(sleep, NULL,
		      "DEEP_SLEEP_MODE after a draw: auto|on|off",
		      cmd_sleep, 2, 0),
	SHELL_CMD_ARG(busy, NULL,
		      "Sample the BUSY pin",
		      cmd_busy, 1, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(panel, &sub_panel, "E-paper panel diagnostics", NULL);
