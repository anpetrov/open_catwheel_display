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

#endif

/**
 * @}
 */
