/**
 * @file
 * @brief Structured MQTT payload -> e-paper dashboard
 * @{
 */

#ifndef __DASHBOARD_H__
#define __DASHBOARD_H__

#include <stdbool.h>
#include <stddef.h>

/**
 * One rendering frame for the e-paper panel.
 *
 * The panel keeps whatever it was last shown, so a payload that carries
 * only some of these fields must not blank the rest: dashboard_parse()
 * merges into the struct it is handed and the "seen" flags say which
 * numbers are real. A flag that is false means "no payload has ever
 * carried this", and the renderer draws a placeholder rather than the
 * uninitialised value.
 *
 * Weights are carried as tenths of a kilogram, never as floats: the
 * firmware runs without libc floating point (enabling it drags in the
 * full libc), so parsing rounds the decimal text to one digit and
 * everyone downstream, drawing included, works on integers.
 */
struct dashboard_data {
	long steps;                    /* human steps, most recent */
	long weight_deci;              /* human weight, most recent, kg*10 */
	long rosy_avg_weight_deci;     /* kg*10 */
	long rosy_steps;               /* today */
	long chucky_avg_weight_deci;   /* kg*10 */
	long chucky_steps;             /* today */

	bool has_steps;                /* steps arrived in some payload */
	bool has_weight;               /* weight arrived in some payload */

	/* Per-number memory, so a cat whose two numbers arrive in two
	 * different payloads still counts as known. The renderer only
	 * looks at the combined flags below. */
	bool rosy_avg_weight_seen;
	bool rosy_steps_seen;
	bool chucky_avg_weight_seen;
	bool chucky_steps_seen;

	bool rosy_seen;                /* both Rosy numbers are known */
	bool chucky_seen;              /* both Chucky numbers are known */
	bool show_cats;                /* draw the Rosy / Chucky block */
};

/**
 * @brief Does this payload look like a JSON object?
 *
 * Used to split structured payloads from plain text, which keeps the
 * original big-centred-string rendering.
 */
bool dashboard_is_json(const char *payload, size_t len);

/**
 * @brief Merge a JSON payload into a dashboard frame.
 *
 * @param payload MQTT payload, NUL terminated
 * @param len     payload length, excluding the terminator
 * @param out     frame to merge into; fields the payload does not carry
 *                keep the value they came in with
 *
 * @return 0 on success, negative errno if the payload is not valid JSON
 *         or carries a number the panel cannot represent. On failure
 *         @p out is left untouched, so the caller can fall back to
 *         rendering the payload as plain text.
 */
int dashboard_parse(char *payload, size_t len, struct dashboard_data *out);

/**
 * @brief Format tenths of a kilogram as "<n>.<d> kg".
 *
 * Shared with the display code, which also prints weights.
 */
void dashboard_fmt_weight(char *buf, size_t size, long deci);

#endif /* __DASHBOARD_H__ */
