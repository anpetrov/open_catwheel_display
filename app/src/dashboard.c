/*
 * Parsing for the Home Assistant dashboard payload.
 *
 * Every number on the wire is a whole integer: step counts from the
 * wheel, and weights in grams straight off the load cell, so 5322
 * means 5.322 kg. Nothing here needs floating point, which matters
 * because CONFIG_JSON_LIBRARY_FP_SUPPORT selects REQUIRES_FULL_LIBC and
 * CBPRINTF_FP_SUPPORT -- a large image cost for three decimals that
 * integer division produces exactly. So the digits are read by hand and
 * every later stage works on integers.
 */

#include <zephyr/kernel.h>
#include <zephyr/data/json.h>
#include <zephyr/logging/log.h>
#include <errno.h>

#include "dashboard.h"

LOG_MODULE_REGISTER(dashboard, CONFIG_LOG_DEFAULT_LEVEL);

/* Longest number text we accept, and the widest integer part (keeps the
 * accumulator, and the value itself, well inside 32 bits). */
#define MAX_TOKEN_LEN 32
#define MAX_INT_DIGITS 9

/* Fraction digits tracked when a stray decimal is rounded to a whole
 * gram. Six makes the rounding exact for any value that is not within a
 * millionth of the halfway point, and lets a long template artifact
 * like "5322.0000000001" through instead of rejecting the payload. */
#define FRAC_LIMIT 1000000

struct ha_dashboard {
	struct json_obj_token steps;
	struct json_obj_token weight;
	struct json_obj_token reward_val;
	struct json_obj_token rosy_avg_weight;
	struct json_obj_token rosy_steps;
	struct json_obj_token chucky_avg_weight;
	struct json_obj_token chucky_steps;
};

/*
 * Each key is described twice, on the same struct member:
 *
 *   JSON_TOK_FLOAT   matches an unquoted number   5322
 *   JSON_TOK_OPAQUE  matches a quoted string      "5322"
 *
 * That pairing is not redundancy, it is what the library accepts:
 * equivalent_types() in lib/utils/json.c maps NUMBER only onto the
 * integer and float token types, and STRING only onto OPAQUE and
 * STRING_BUF, so an OPAQUE-only descriptor silently drops every
 * unquoted number and a FLOAT-only one drops every quoted value. A key
 * whose name matched but whose value matched no entry fails the whole
 * parse, which is the right outcome for true/null/object values.
 *
 * Neither type needs floating point: both just hand back the value's
 * text as a (start, length) token, which is why the image can stay off
 * CONFIG_JSON_LIBRARY_FP_SUPPORT. The digits are read by hand instead.
 *
 * obj_parse() tries the entries for a key in order and stops at the
 * first one that decodes, so the token ends up holding the text either
 * way and Home Assistant may quote its values or not.
 *
 * Unknown keys are skipped by the library and a duplicate key keeps
 * its first value.
 */
#define HA_FIELD(struct_, field)                                             \
	JSON_OBJ_DESCR_PRIM(struct_, field, JSON_TOK_FLOAT),                 \
	JSON_OBJ_DESCR_PRIM(struct_, field, JSON_TOK_OPAQUE)

static const struct json_obj_descr ha_dashboard_descr[] = {
	HA_FIELD(struct ha_dashboard, steps),
	HA_FIELD(struct ha_dashboard, weight),
	HA_FIELD(struct ha_dashboard, reward_val),
	HA_FIELD(struct ha_dashboard, rosy_avg_weight),
	HA_FIELD(struct ha_dashboard, rosy_steps),
	HA_FIELD(struct ha_dashboard, chucky_avg_weight),
	HA_FIELD(struct ha_dashboard, chucky_steps),
};

/*
 * json_obj_parse() returns a bitmask of the descriptor entries it
 * filled, in entry order, so the two entries of field @a n sit in bits
 * 2n and 2n+1. These are field numbers, not entry numbers. The order
 * below is the order of struct ha_dashboard.
 */
enum field_index {
	F_STEPS,
	F_WEIGHT,
	F_REWARD_VAL,
	F_ROSY_AVG_WEIGHT,
	F_ROSY_STEPS,
	F_CHUCKY_AVG_WEIGHT,
	F_CHUCKY_STEPS,
};

/* Keeps the enum above and the table above from drifting apart. */
BUILD_ASSERT(ARRAY_SIZE(ha_dashboard_descr) == 2 * (F_CHUCKY_STEPS + 1));

static bool is_ws(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Read a number ("5322", "-7", " 4100.0 ") as an integer.
 *
 * @p allow_frac decides what a decimal point means. Weights allow it:
 * a Home Assistant template that runs its value through round(0) hands
 * back "5322.0", and throwing away the whole payload over a stray ".0"
 * would be punishing. The fraction is then rounded to the nearest gram,
 * half away from zero.
 *
 * Step counts refuse it: "4100.5" is not a rounding artifact, it is a
 * template that is off by a factor of ten, and a payload that refuses
 * to render plus an error in the log beats a plausible wrong number on
 * the panel.
 *
 * Exponential notation and trailing junk ("5322 g") are refused for
 * both -- reading "4.2e1" as 4 would be worse than falling back to
 * drawing the payload as text.
 */
static int parse_num(const char *s, size_t len, bool allow_frac, long *out)
{
	const char *p = s, *end = s + len;
	int64_t whole = 0, frac = 0, frac_div = 1;
	int digits = 0;
	bool neg = false, seen_digit = false, in_frac = false;

	while (p < end && is_ws(*p)) {
		p++;
	}

	if (p < end && (*p == '-' || *p == '+')) {
		neg = (*p == '-');
		p++;
	}

	for (; p < end; p++) {
		if (*p >= '0' && *p <= '9') {
			if (in_frac) {
				if (frac_div < FRAC_LIMIT) {
					frac = frac * 10 + (*p - '0');
					frac_div *= 10;
				}
			} else {
				if (++digits > MAX_INT_DIGITS) {
					return -EINVAL;
				}
				whole = whole * 10 + (*p - '0');
			}
			seen_digit = true;
			continue;
		}
		if (*p == '.' && !in_frac) {
			in_frac = true;
			continue;
		}
		if (is_ws(*p)) {
			break; /* trailing padding, checked below */
		}
		return -EINVAL; /* exponent, unit, or junk */
	}

	while (p < end && is_ws(*p)) {
		p++;
	}
	if (p != end || !seen_digit) {
		return -EINVAL;
	}

	/* The fraction is frac/frac_div, so it reaches half at
	 * frac_div/2. Comparison rather than division keeps it exact. */
	if (in_frac && frac != 0) {
		if (!allow_frac) {
			return -EINVAL;
		}
		if (2 * frac >= frac_div) {
			whole++;
		}
	}

	if (whole > INT32_MAX) {
		return -ERANGE;
	}

	*out = (long)(neg ? -whole : whole);
	return 0;
}

static int token_to_num(const struct json_obj_token *tok, bool allow_frac,
			long *out)
{
	if (tok->start == NULL || tok->length == 0 ||
	    tok->length > MAX_TOKEN_LEN) {
		return -EINVAL;
	}

	return parse_num(tok->start, tok->length, allow_frac, out);
}

/*
 * Decode one number, if this payload carried it.
 *
 * A bit missing from @p got means the key was not in the payload, and
 * the value already in @p val (from an earlier payload) stays. A key
 * that is there but unreadable fails the whole frame: a panel that
 * quietly kept yesterday's weight next to today's step count would be
 * worse than one that shows the raw payload instead.
 *
 * @p allow_frac and @p non_negative say how strict that key is. They
 * are per-key because the payload means different things by them: a
 * ".0" on a weight is a template artifact, on a step count it is a
 * unit error, and a negative target is neither -- it is nothing the
 * panel can draw.
 */
static int take_num(int64_t got, enum field_index idx,
		    const struct json_obj_token *tok, bool allow_frac,
		    bool non_negative, const char *key, long *val, bool *seen)
{
	int rc;

	if (!(got & (BIT(2 * idx) | BIT(2 * idx + 1)))) {
		return 0;
	}

	rc = token_to_num(tok, allow_frac, val);
	if (rc != 0) {
		LOG_ERR("bad number for \"%s\"", key);
		return rc;
	}

	if (non_negative && *val < 0) {
		LOG_ERR("\"%s\" is negative", key);
		return -EINVAL;
	}

	*seen = true;
	return 0;
}

bool dashboard_is_json(const char *payload, size_t len)
{
	while (len > 0 && is_ws(*payload)) {
		payload++;
		len--;
	}

	return len > 0 && *payload == '{';
}

int dashboard_parse(char *payload, size_t len, struct dashboard_data *out)
{
	struct ha_dashboard raw = { 0 };
	struct dashboard_data d = *out;
	bool rosy_w = d.rosy_avg_weight_seen, rosy_s = d.rosy_steps_seen;
	bool chucky_w = d.chucky_avg_weight_seen, chucky_s = d.chucky_steps_seen;
	int64_t got;

	if (payload == NULL || out == NULL || len == 0) {
		return -EINVAL;
	}

	got = json_obj_parse(payload, len, ha_dashboard_descr,
			     ARRAY_SIZE(ha_dashboard_descr), &raw);
	if (got < 0) {
		LOG_ERR("payload is not a dashboard object");
		return (int)got;
	}

	/* Weights allow a stray fraction, counts do not, and only the
	 * reward target has to be a non-negative one. */
	if (take_num(got, F_STEPS, &raw.steps, false, false, "steps",
		     &d.steps, &d.has_steps) ||
	    take_num(got, F_WEIGHT, &raw.weight, true, false, "weight",
		     &d.weight_g, &d.has_weight) ||
	    take_num(got, F_REWARD_VAL, &raw.reward_val, false, true,
		     "reward_val", &d.reward_val, &d.has_reward) ||
	    take_num(got, F_ROSY_AVG_WEIGHT, &raw.rosy_avg_weight, true,
		     false, "rosy_avg_weight", &d.rosy_avg_weight_g, &rosy_w) ||
	    take_num(got, F_ROSY_STEPS, &raw.rosy_steps, false, false,
		     "rosy_steps", &d.rosy_steps, &rosy_s) ||
	    take_num(got, F_CHUCKY_AVG_WEIGHT, &raw.chucky_avg_weight, true,
		     false, "chucky_avg_weight", &d.chucky_avg_weight_g,
		     &chucky_w) ||
	    take_num(got, F_CHUCKY_STEPS, &raw.chucky_steps, false, false,
		     "chucky_steps", &d.chucky_steps, &chucky_s)) {
		return -EINVAL;
	}

	/* Nothing recognised: not a dashboard payload, so let the caller
	 * render it as text rather than drawing an empty panel. */
	if (got == 0) {
		LOG_ERR("payload has no dashboard keys");
		return -EINVAL;
	}

	/* A cat row is drawn once both of that cat's numbers are known,
	 * from this payload or an earlier one. The block appears as soon
	 * as either cat is ready: a collar that is off for a day should
	 * not take the other cat's row with it. */
	d.rosy_avg_weight_seen = rosy_w;
	d.rosy_steps_seen = rosy_s;
	d.chucky_avg_weight_seen = chucky_w;
	d.chucky_steps_seen = chucky_s;
	d.rosy_seen = rosy_w && rosy_s;
	d.chucky_seen = chucky_w && chucky_s;
	d.show_cats = d.rosy_seen || d.chucky_seen;

	/* The headline counts up to something only once there is a
	 * something to count up to. A target of zero is not a goal, it
	 * is the absence of one -- and it is the denominator of the
	 * progress bar, so the renderer is handed false rather than a
	 * division by zero and a panel that reads "12/0". */
	d.show_target = d.has_reward && d.reward_val > 0;

	*out = d;
	return 0;
}

void dashboard_fmt_weight(char *out, size_t out_len, long grams)
{
	/* Negated as unsigned so the value cannot overflow on the way
	 * through; parse_num bounds these fields anyway. */
	unsigned long abs_g = grams < 0 ? 0UL - (unsigned long)grams :
					  (unsigned long)grams;

	snprintf(out, out_len, "%s%lu.%03lu kg", grams < 0 ? "-" : "",
		 abs_g / 1000, abs_g % 1000);
}
