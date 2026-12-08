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
 * Everything is a whole number. The wheel reports steps and the load
 * cell reports grams, so that is what the payload carries and what
 * these fields hold -- weights are grams, and the renderer turns 5322
 * into "5.322 kg" with integer division. No float reaches this file or
 * leaves it, which is what keeps the image off floating point printf.
 *
 * @a reward_val is the step count at which the cats normally get food,
 * so it is the denominator of the headline: "12/300" plus a progress
 * bar. It also bounds the headline's width -- steps is never expected
 * past the target, which is what lets the renderer pick one font size
 * that holds every reading of that day rather than resizing each
 * payload. Zero means "no target" and takes the bar with it: dividing
 * by it is not what a bar means, and "12/0" is not what a panel means.
 */
struct dashboard_data {
	long steps;                    /* wheel steps, most recent */
	long weight_g;                 /* weight, most recent, grams */
	long reward_val;               /* steps at which food is due */
	long rosy_avg_weight_g;        /* average over the day, grams */
	long rosy_steps;               /* today */
	long chucky_avg_weight_g;      /* average over the day, grams */
	long chucky_steps;             /* today */

	bool has_steps;                /* steps arrived in some payload */
	bool has_weight;               /* weight arrived in some payload */
	bool has_reward;               /* reward_val arrived in some payload */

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

	bool show_target;              /* steps shown as "xx/yy" with a bar */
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
 * Numbers are whole integers. A weight may arrive with a stray
 * fraction ("5322.0" out of a template that rounded it) and is then
 * rounded to the nearest gram; a step count with a fraction is a
 * mistake and fails the payload, and so does a negative reward_val --
 * a target below zero cannot be drawn as a bar or read as a goal.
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
 * @brief Format whole grams as kilograms with three decimals.
 *
 * 5322 becomes "5.322 kg", 5000 becomes "5.000 kg": the trailing zeros
 * are the point, they are what tells a 5 kg reading apart from a 5.123
 * kg one at a glance.
 *
 * Shared with the display code, which also prints weights.
 */
void dashboard_fmt_weight(char *buf, size_t size, long grams);

#endif /* __DASHBOARD_H__ */
