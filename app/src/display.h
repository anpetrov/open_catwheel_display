/**
 * @file
 * @brief E-paper panel API
 * @{
 */

#ifndef __DISPLAY_H__
#define __DISPLAY_H__

#include "dashboard.h"

/**
 * @brief Draw a plain string, centred, in the big font.
 *
 * @return 0 when the panel was refreshed, negative errno after retries.
 */
int draw_text_basic(const char *s);

/**
 * @brief Draw the dashboard: steps and weight large, the two cats small.
 *
 * Paints the frame into the framebuffer and runs one full refresh, so
 * a panel left idle with a stale image is not overwritten.
 *
 * @return 0 when the panel was refreshed, negative errno after retries.
 */
int draw_dashboard(const struct dashboard_data *d);

/* What the policy layer currently believes, exported for the shell. Not a
 * driver concept -- the driver has no idea how often it gets a full
 * refresh; this file decides that, and when the glass looks wrong the
 * question is what this file decided, so these have to be readable.
 */
struct epd_policy_stats {
	bool shadow_valid;			/* is there a frame to diff? */
	unsigned int partials_since_full;
	uint64_t draws_full;
	uint64_t draws_partial;
	int forced_mode;			/* -1 auto, else forced */
	int deep_sleep_override;		/* -1 follow devicetree */
};

void epd_policy_get(struct epd_policy_stats *s);

/** @brief -1 to let the policy decide, otherwise PANEL_EPD_FULL/PARTIAL. */
void epd_policy_set_forced_mode(int mode);

/** @brief Forget the frame on the glass; the next draw is necessarily full. */
void epd_policy_invalidate(void);

/** @brief -1 = do what the devicetree says, 0/1 = override it. */
void epd_policy_set_deep_sleep(int on);

/** @brief Paint whatever is in the framebuffer now, through the policy. */
int epd_policy_repaint(void);

#endif

/**
 * @}
 */
