/*
 * Parsing for the Home Assistant dashboard payload.
 *
 * The numbers arrive as JSON numbers and are kept as decimal text
 * (JSON_TOK_OPAQUE) rather than floats: enabling
 * CONFIG_JSON_LIBRARY_FP_SUPPORT selects REQUIRES_FULL_LIBC and
 * CBPRINTF_FP_SUPPORT, a large image cost for a panel that shows
 * weights to one decimal place. So the digits are read by hand,
 * rounded to tenths in base 10 (exact, no binary rounding error), and
 * every later stage works on integers.
 */

#include <zephyr/kernel.h>
#include <zephyr/data/json.h>
#include <zephyr/logging/log.h>
#include <errno.h>

#include "dashboard.h"

LOG_MODULE_REGISTER(dashboard, CONFIG_LOG_DEFAULT_LEVEL);

/* Longest number we accept, and the most digits we are willing to
 * accumulate (keeps the accumulator well inside 64 bits). */
#define MAX_TOKEN_LEN 32
#define MAX_DIGITS 12

struct ha_dashboard {
	struct json_obj_token steps;
	struct json_obj_token weight;
	struct json_obj_token rosy_avg_weight;
	struct json_obj_token rosy_steps;
	struct json_obj_token chucky_avg_weight;
	struct json_obj_token chucky_steps;
};

/*
 * Each key is described twice, on the same struct member:
 *
 *   JSON_TOK_FLOAT   matches an unquoted number   72.5
 *   JSON_TOK_OPAQUE  matches a quoted string      "72.5"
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
 * CONFIG_JSON_LIBRARY_FP_SUPPORT -- that option selects REQUIRES_FULL_LIBC
 * and CBPRINTF_FP_SUPPORT for a panel that shows weights to one decimal
 * place. The digits are read by hand instead.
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
	HA_FIELD(struct ha_dashboard, rosy_avg_weight),
	HA_FIELD(struct ha_dashboard, rosy_steps),
	HA_FIELD(struct ha_dashboard, chucky_avg_weight),
	HA_FIELD(struct ha_dashboard, chucky_steps),
};

/*
 * json_obj_parse() returns a bitmask of the descriptor entries it
 * filled, in entry order, so the two entries of field @a n sit in bits
 * 2n and 2n+1. These are field numbers, not entry numbers.
 */
enum field_index {
	F_STEPS,
	F_WEIGHT,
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
 * Read a decimal number ("72", "-0.5", " 4.20 ") and return it as an
 * integer: tenths of the unit when @p tenth is set (tenths of a
 * kilogram), whole units otherwise (step counts).
 *
 * Everything is computed in tenths in base 10, so rounding is exact and
 * there is no binary floating point anywhere in the image.
 *
 * A fractional step count is refused rather than truncated: HA feeding
 * the template a float by mistake should surface as a payload that does
 * not render, not as a step count that is quietly 10x out.
 * Exponential notation is refused for the same reason -- silently
 * rendering "4.2e1" as 4.2 is worse than leaving the panel alone and
 * putting an error in the log.
 */
static int parse_num(const char *s, size_t len, bool tenth, long *out)
{
	const char *p = s, *end = s + len;
	int64_t mant = 0, tenths;
	int frac_digits = -1; /* -1 while still in the integer part */
	int digits = 0;
	bool neg = false, seen_digit = false;

	while (p < end && is_ws(*p)) {
		p++;
	}

	if (p < end && (*p == '-' || *p == '+')) {
		neg = (*p == '-');
		p++;
	}

	for (; p < end; p++) {
		if (*p >= '0' && *p <= '9') {
			if (++digits > MAX_DIGITS) {
				return -EINVAL;
			}
			mant = mant * 10 + (*p - '0');
			seen_digit = true;
			if (frac_digits >= 0) {
				frac_digits++;
			}
			continue;
		}
		if (*p == '.' && frac_digits < 0) {
			frac_digits = 0;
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

	/* Put the value in tenths, rounding half away from zero. */
	if (frac_digits <= 1) {
		tenths = mant * (frac_digits == 1 ? 1 : 10);
	} else {
		int64_t div = 1;

		for (int i = 1; i < frac_digits; i++) {
			div *= 10;
		}
		tenths = (mant + div / 2) / div;
	}

	if (!tenth) {
		if (tenths % 10 != 0) {
			return -EINVAL;
		}
		tenths /= 10;
	}

	if (tenths > INT32_MAX) {
		return -ERANGE;
	}

	*out = (long)(neg ? -tenths : tenths);
	return 0;
}

static int token_to_num(const struct json_obj_token *tok, bool tenth, long *out)
{
	if (tok->start == NULL || tok->length == 0 ||
	    tok->length > MAX_TOKEN_LEN) {
		return -EINVAL;
	}

	return parse_num(tok->start, tok->length, tenth, out);
}

/*
 * Decode one number, if this payload carried it.
 *
 * A bit missing from @p got means the key was not in the payload, and
 * the value already in @p val (from an earlier payload) stays. A key
 * that is there but unreadable fails the whole frame: a panel that
 * quietly kept yesterday's weight next to today's step count would be
 * worse than one that shows the raw payload instead.
 */
static int take_num(int64_t got, enum field_index idx,
		    const struct json_obj_token *tok, bool tenth,
		    const char *key, long *val, bool *seen)
{
	int rc;

	if (!(got & (BIT(2 * idx) | BIT(2 * idx + 1)))) {
		return 0;
	}

	rc = token_to_num(tok, tenth, val);
	if (rc != 0) {
		LOG_ERR("bad number for \"%s\"", key);
		return rc;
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

	if (take_num(got, F_STEPS, &raw.steps, false, "steps",
		     &d.steps, &d.has_steps) ||
	    take_num(got, F_WEIGHT, &raw.weight, true, "weight",
		     &d.weight_deci, &d.has_weight) ||
	    take_num(got, F_ROSY_AVG_WEIGHT, &raw.rosy_avg_weight, true,
		     "rosy_avg_weight", &d.rosy_avg_weight_deci, &rosy_w) ||
	    take_num(got, F_ROSY_STEPS, &raw.rosy_steps, false, "rosy_steps",
		     &d.rosy_steps, &rosy_s) ||
	    take_num(got, F_CHUCKY_AVG_WEIGHT, &raw.chucky_avg_weight, true,
		     "chucky_avg_weight", &d.chucky_avg_weight_deci, &chucky_w) ||
	    take_num(got, F_CHUCKY_STEPS, &raw.chucky_steps, false,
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

	*out = d;
	return 0;
}

void dashboard_fmt_weight(char *out, size_t out_len, long deci)
{
	bool neg = deci < 0;
	long abs_deci = neg ? -deci : deci;

	if (abs_deci % 10 == 0) {
		snprintf(out, out_len, "%s%ld kg", neg ? "-" : "", abs_deci / 10);
	} else {
		snprintf(out, out_len, "%s%ld.%ld kg", neg ? "-" : "",
			 abs_deci / 10, abs_deci % 10);
	}
}
