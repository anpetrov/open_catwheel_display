/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <errno.h>
#include <openthread.h>
#include <openthread/thread.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#if defined(CONFIG_RAM_POWER_DOWN_LIBRARY)
#include <ram_pwrdn.h>
#endif

#include "low_power.h"

LOG_MODULE_REGISTER(low_power, LOG_LEVEL_INF);

/*
 * Everything that separates this board's 36 uA idle from 150 uA lives in
 * this function: the console UART suspended, and the unused RAM sections
 * powered down.
 *
 * power_down_unused_ram() is layout-based, not usage-based -- it powers down
 * every SRAM section above _image_ram_end that is not reserved-memory
 * (nrf/lib/ram_pwrdn.c). So it is a binary: either it ran, or a fixed set of
 * RAM blocks stayed alive and the idle current carries a constant extra
 * ~100 uA that has nothing to do with the panel, the HAT, the rails or the
 * radio. That "fixed step" is what identified this as the missing piece when
 * 150 uA refused to change after the panel was physically unplugged.
 *
 * Until 2026-12-08 none of this printed anything. "The device idles at 4x
 * what we expect" and "the device never entered low power at all" were
 * indistinguishable from the outside, and three commits' worth of theory
 * about the panel went into the gap this line now closes.
 */
static void apply_child_low_power(const char *why)
{
	const struct device *cons = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	int rc;

	if (!device_is_ready(cons)) {
		LOG_WRN("%s: console not ready -- staying awake", why);
		return;
	}

	rc = pm_device_action_run(cons, PM_DEVICE_ACTION_SUSPEND);
	if (rc != 0 && rc != -EALREADY) {
		LOG_WRN("%s: console suspend failed (%d), staying awake", why,
			rc);
		return;
	}

#if defined(CONFIG_RAM_POWER_DOWN_LIBRARY)
	power_down_unused_ram();
#endif

	/* -EALREADY just says it was already suspended, which is the state
	 * wanted anyway. Re-running is cheap and harmless, which matters
	 * because this is now called from two places. */
	LOG_INF("%s: console suspended (%d), unused RAM powered down", why,
		rc);
}

static bool is_child(void)
{
	struct otInstance *instance = openthread_get_default_instance();

	return instance != NULL &&
	       otThreadGetDeviceRole(instance) == OT_DEVICE_ROLE_CHILD;
}

static void on_thread_state_changed(otChangedFlags flags, void *user_data)
{
	if (flags & OT_CHANGED_THREAD_ROLE) {
		if (is_child()) {
			apply_child_low_power("role");
		}
	}
}

static struct openthread_state_changed_callback ot_state_chaged_cb = {
	.otCallback = on_thread_state_changed};

void low_power_enable(void)
{
	openthread_state_changed_callback_register(&ot_state_chaged_cb);

	/* Ask for the state; do not wait around to be told about it.
	 *
	 * The callback above is edge-triggered -- it fires when the role
	 * *changes*. The OpenThread thread is a plain auto-start thread and
	 * runs alongside the main thread while SYS_INIT is still executing,
	 * so anything that keeps main() from running can let the join
	 * happen first: waiting out the display driver's boot refresh did
	 * exactly that. And an edge that was missed is never re-sent, so the
	 * board kept its console powered and every unused RAM section alive
	 * for the rest of its life -- no panel-side experiment could have
	 * moved that number, which is why unplugging the display changed
	 * nothing.
	 *
	 * Reading the role here turns low power into a state the app
	 * guarantees it has entered instead of an announcement it hopes to
	 * overhear. Both paths call the same function, so there is one
	 * definition of "low power" and no way for one to drift from the
	 * other.
	 */
	if (is_child()) {
		apply_child_low_power("already child");
	}
}
