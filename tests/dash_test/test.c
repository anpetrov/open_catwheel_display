/*
 * Host-side checks for app/src/dashboard.c.
 *
 * dashboard.c is compiled unmodified against stub Zephyr headers; the
 * only thing faked is json_obj_parse(), a flat-object scanner that
 * mirrors the real library's contract for the paths used here: a
 * present-and-decoded key sets its descriptor bit in the return mask,
 * an absent key leaves the field untouched, unknown keys are skipped,
 * quoted values hand back the span between the quotes, and malformed
 * input returns a negative errno.
 *
 * Build the same suite against Zephyr's real parser instead of the stub
 * with -DUSING_REAL_JSON=1, the real headers and lib/utils/json.c.
 *
 * build (stub):
 *   gcc -std=gnu17 -Wall -Wextra -Wno-unused-parameter \
 *       -I fake -I <app>/src test.c <app>/src/dashboard.c -o dash_stub
 * build (real):
 *   gcc -std=gnu17 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
 *       -DCONFIG_ARM=1 -DUSING_REAL_JSON=1 -include inttypes.h \
 *       -I shim -I <zephyr>/include -I <app>/src \
 *       test.c <app>/src/dashboard.c <zephyr>/lib/utils/json.c -o dash_real
 */

#include <zephyr/kernel.h>
#include <zephyr/data/json.h>

#include "dashboard.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

static void ck(bool ok, const char *what)
{
	checks++;
	if (!ok) {
		failures++;
		printf("FAIL: %s\n", what);
	}
}

static void ck_long(long got, long want, const char *what)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL: %s (got %ld, want %ld)\n", what, got, want);
	}
}

static void ck_bool(bool got, bool want, const char *what)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL: %s (got %d, want %d)\n", what, got, want);
	}
}

/* ------------------------------------------------------------------ */
/* stand-in for Zephyr's json_obj_parse()                              */
/* ------------------------------------------------------------------ */

#ifndef USING_REAL_JSON

static bool is_ws(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static char *skip_ws(char *p, char *end)
{
	while (p < end && is_ws(*p)) {
		p++;
	}
	return p;
}

static bool is_num_start(char c)
{
	/* lexer_json() in json.c starts a number on a digit or '-', and
	 * nothing else: "+5322" is a lexer error there, not a number. */
	return c == '-' || (c >= '0' && c <= '9');
}

int64_t json_obj_parse(char *json, size_t len,
		       const struct json_obj_descr *descr,
		       size_t descr_len, void *val)
{
	char *p = json;
	char *end = json + len;
	int64_t mask = 0;

	p = skip_ws(p, end);
	if (p >= end || *p != '{') {
		return -EINVAL;
	}
	p++;

	for (;;) {
		char *key, *vs, *ve;
		size_t klen;
		int depth = 0;
		size_t i;
		bool quoted = false, matched_name = false, decoded = false;

		p = skip_ws(p, end);
		if (p >= end) {
			return -EINVAL;
		}
		if (*p == '}') {
			return mask;
		}
		if (*p != '"') {
			return -EINVAL; /* unquoted key */
		}

		p++;
		key = p;
		while (p < end && *p != '"') {
			if (*p == '\\') {
				p++;
			}
			p++;
		}
		if (p >= end) {
			return -EINVAL;
		}
		klen = (size_t)(p - key);
		p++;

		p = skip_ws(p, end);
		if (p >= end || *p != ':') {
			return -EINVAL;
		}
		p++;
		p = skip_ws(p, end);
		if (p >= end) {
			return -EINVAL;
		}

		if (*p == '"') {
			quoted = true;
			vs = p + 1; /* as in json.c: the quotes are not
				     * part of a string token */
			p++;
			while (p < end && *p != '"') {
				if (*p == '\\') {
					p++;
				}
				p++;
			}
			if (p >= end) {
				return -EINVAL;
			}
			ve = p;
			p++;
		} else {
			vs = p;
			while (p < end) {
				if (*p == '{' || *p == '[') {
					depth++;
				} else if (*p == '}' || *p == ']') {
					if (depth == 0) {
						break;
					}
					depth--;
				} else if (depth == 0 && (*p == ',' || *p == '}')) {
					break;
				}
				p++;
			}
			if (depth != 0) {
				return -EINVAL;
			}
			ve = p;
			while (ve > vs && is_ws(ve[-1])) {
				ve--;
			}
			/* Anything that does not start like a number is
			 * true/false/null/an array, which no dashboard
			 * entry accepts. */
			if (!(vs < ve && is_num_start(*vs))) {
				quoted = true; /* no entry will match */
				ve = vs;
			}
		}

		for (i = 0; i < descr_len; i++) {
			struct json_obj_token *tok;
			bool type_ok;

			if (mask & BIT(i)) {
				continue; /* entry already filled */
			}
			if (descr[i].field_name_len != klen ||
			    memcmp(descr[i].field_name, key, klen) != 0) {
				continue;
			}
			matched_name = true;

			/* equivalent_types() in json.c: NUMBER matches
			 * FLOAT (and the INT family), STRING matches
			 * OPAQUE.  A mismatch is not an error here, it
			 * just moves on to the next entry for the same
			 * key. */
			type_ok = (descr[i].type == JSON_TOK_FLOAT && !quoted) ||
				  (descr[i].type == JSON_TOK_OPAQUE && quoted);
			if (!type_ok) {
				continue;
			}

			tok = (void *)((char *)val + descr[i].offset);
			tok->start = vs;
			tok->length = (size_t)(ve - vs);
			mask |= (int64_t)BIT(i);
			decoded = true;
			break;
		}

		/* Name matched a descriptor but no entry could decode
		 * the value: the whole object fails, as in json.c. */
		if (matched_name && !decoded) {
			return -EINVAL;
		}

		p = skip_ws(p, end);
		if (p >= end) {
			return -EINVAL;
		}
		if (*p == ',') {
			p++;
			continue;
		}
		if (*p == '}') {
			return mask;
		}
		return -EINVAL;
	}
}

#endif /* !USING_REAL_JSON */

/* ------------------------------------------------------------------ */
/* tests                                                               */
/* ------------------------------------------------------------------ */

static int feed(struct dashboard_data *d, const char *s)
{
	char buf[256];
	size_t len = strlen(s);

	if (len >= sizeof(buf)) {
		return -E2BIG;
	}
	memcpy(buf, s, len + 1);

	return dashboard_parse(buf, len, d);
}

/* The payload Home Assistant sends when everything is known: 4100 steps
 * on the wheel, 5.322 kg on the scale, and a row for each cat. */
#define FULL "{\"steps\":4100,\"weight\":5322," \
	     "\"rosy_avg_weight\":4312,\"rosy_steps\":3200," \
	     "\"chucky_avg_weight\":5123,\"chucky_steps\":4100}"

static void test_full_payload(void)
{
	struct dashboard_data d = { 0 };

	printf("full payload\n");
	ck(feed(&d, FULL) == 0, "parses");
	ck_long(d.steps, 4100, "steps");
	ck_long(d.weight_g, 5322, "weight kept as whole grams");
	ck_long(d.rosy_avg_weight_g, 4312, "rosy weight");
	ck_long(d.rosy_steps, 3200, "rosy steps");
	ck_long(d.chucky_avg_weight_g, 5123, "chucky weight");
	ck_long(d.chucky_steps, 4100, "chucky steps");
	ck_bool(d.has_steps, true, "has_steps");
	ck_bool(d.has_weight, true, "has_weight");
	ck_bool(d.show_cats, true, "show_cats");
}

static void test_sticky(void)
{
	struct dashboard_data d = { 0 };

	printf("partial payloads keep earlier numbers\n");
	feed(&d, FULL);
	ck(feed(&d, "{\"steps\":4300}") == 0, "steps-only payload");
	ck_long(d.steps, 4300, "steps updated");
	ck_long(d.weight_g, 5322, "weight kept");
	ck_long(d.chucky_steps, 4100, "chucky steps kept");
	ck_bool(d.show_cats, true, "cat block kept");

	ck(feed(&d, "{\"weight\":5330}") == 0, "weight-only payload");
	ck_long(d.steps, 4300, "steps kept");
	ck_long(d.weight_g, 5330, "weight updated");
}

static void test_quoted_numbers(void)
{
	struct dashboard_data d = { 0 };

	printf("quoted numbers and spacing\n");
	ck(feed(&d, "{\"steps\":\"1200\",\"weight\":\"5322\"}") == 0,
	   "quoted numbers parse");
	ck_long(d.steps, 1200, "quoted steps");
	ck_long(d.weight_g, 5322, "quoted weight");

	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{ \"weight\" : 5322 , \"steps\" : 12 }") == 0,
	   "whitespace between tokens");
	ck_long(d.weight_g, 5322, "weight beside whitespace");
	ck_long(d.steps, 12, "steps beside whitespace");
}

static void test_rounding(void)
{
	struct dashboard_data d;

	printf("stray fractions round to whole grams\n");
	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322.4}") == 0, "5322.4");
	ck_long(d.weight_g, 5322, "5322.4 -> 5322");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322.5}") == 0, "5322.5");
	ck_long(d.weight_g, 5323, "5322.5 rounds half away from zero");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322.4999}") == 0, "5322.4999");
	ck_long(d.weight_g, 5322, "5322.4999 -> 5322");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":999.9999}") == 0, "999.9999");
	ck_long(d.weight_g, 1000, "rounding carries into the kilos");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322.0}") == 0, "5322.0 from a rounded template");
	ck_long(d.weight_g, 5322, "5322.0 -> 5322");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322.0000000001}") == 0, "float noise");
	ck_long(d.weight_g, 5322, "a long fraction is ignored, not rejected");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":-0.5}") == 0, "-0.5");
	ck_long(d.weight_g, -1, "-0.5 -> -1");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":0.4}") == 0, "0.4");
	ck_long(d.weight_g, 0, "0.4 -> 0");
}

static void test_whole_only(void)
{
	struct dashboard_data d;

	printf("step counts must be whole\n");
	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"steps\":1234.0}") == 0, "1234.0 is a whole count");
	ck_long(d.steps, 1234, "1234.0 -> 1234");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"steps\":1234.00}") == 0, "1234.00 too");
	ck_long(d.steps, 1234, "1234.00 -> 1234");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"steps\":1234}") == 0, "integer count");
	ck_long(d.steps, 1234, "1234");

	/* A fraction on a step count is a template off by a factor of
	 * ten, so it fails the payload and nothing is updated. */
	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322}") == 0, "seed weight");
	ck(feed(&d, "{\"steps\":1234.5}") != 0, "fractional count rejected");
	ck_long(d.steps, 0, "steps untouched by a rejected payload");
	ck_long(d.weight_g, 5322, "weight untouched by a rejected payload");

	d = (struct dashboard_data){ 0 };
	feed(&d, "{\"rosy_steps\":3200,\"rosy_avg_weight\":4312}");
	ck(feed(&d, "{\"rosy_steps\":3200.5}") != 0, "cat steps too");
	ck_long(d.rosy_steps, 3200, "cat steps kept");
}

static void test_number_forms(void)
{
	struct dashboard_data d;

	printf("number forms and limits\n");
	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322}") == 0, "seed");
	/* The library's lexer starts a number on a digit or '-', so a
	 * leading '+' never reaches the parser at all. */
	ck(feed(&d, "{\"weight\":+5322}") != 0, "leading plus rejected");
	ck_long(d.weight_g, 5322, "weight kept when the lexer fails");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":005322}") == 0, "leading zeros");
	ck_long(d.weight_g, 5322, "005322 -> 5322");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":-5322}") == 0, "negative");
	ck_long(d.weight_g, -5322, "-5322");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":999999999}") == 0, "nine digits");
	ck_long(d.weight_g, 999999999, "999999999");

	d = (struct dashboard_data){ 0 };
	ck(feed(&d, "{\"weight\":5322}") == 0, "seed");
	ck(feed(&d, "{\"weight\":9999999999}") != 0, "ten digits refused");
	ck_long(d.weight_g, 5322, "weight kept when a number is refused");
}

static void test_rejected(void)
{
	struct dashboard_data d = { 0 };

	printf("unusable payloads\n");
	feed(&d, "{\"steps\":100,\"weight\":5000}");

	ck(feed(&d, "{\"weight\":5.322e3}") != 0, "exponent rejected");
	ck_long(d.weight_g, 5000, "weight kept after rejection");
	ck(feed(&d, "{\"weight\":\"5322 g\"}") != 0, "unit suffix rejected");
	ck(feed(&d, "{\"steps\":\"three\"}") != 0, "word is not a count");
	ck(feed(&d, "{\"steps\":true}") != 0, "boolean rejected");
	ck(feed(&d, "{\"steps\":}") != 0, "missing value");
	ck(feed(&d, "{steps:1}") != 0, "unquoted key");
	ck(feed(&d, "hello") != 0, "plain text");
	ck(feed(&d, "{\"hello\":\"world\"}") != 0, "no dashboard keys");
	ck_long(d.weight_g, 5000, "weight kept through rejections");
	ck_long(d.steps, 100, "steps kept through rejections");
}

static void test_unknown_keys(void)
{
	struct dashboard_data d = { 0 };

	printf("unknown keys\n");
	ck(feed(&d, "{\"steps\":42,\"sensor\":{\"id\":\"abc\",\"v\":3},"
		   "\"list\":[1,2],\"extra\":\"x\"}") == 0,
	   "nested and unknown keys skipped");
	ck_long(d.steps, 42, "steps beside unknown keys");
}

static void test_cat_gate(void)
{
	struct dashboard_data d = { 0 };

	printf("a cat needs both of its numbers\n");
	ck(feed(&d, "{\"steps\":10,\"rosy_avg_weight\":4312,"
		   "\"chucky_avg_weight\":5123,\"chucky_steps\":4100}") == 0,
	   "partial cats");
	ck_bool(d.chucky_seen, true, "chucky complete");
	ck_bool(d.rosy_seen, false, "rosy incomplete");
	/* Chucky alone is enough to show the block: Rosy's collar being
	 * offline must not hide Chucky. */
	ck_bool(d.show_cats, true, "cat block for one cat");

	/* Rosy's second number arrives in a later payload. */
	ck(feed(&d, "{\"rosy_steps\":3200}") == 0, "rosy completed later");
	ck_bool(d.rosy_seen, true, "rosy complete");
	ck_bool(d.show_cats, true, "both rows now");
	ck_long(d.rosy_avg_weight_g, 4312, "rosy weight kept");
	ck_long(d.rosy_steps, 3200, "rosy steps");

	/* A cat is never half-shown: forget both numbers and it goes. */
	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"rosy_steps\":3200}") == 0, "one rosy number");
	ck_bool(d.rosy_seen, false, "one number is not a row");
	ck_bool(d.show_cats, false, "no block yet");
	ck(feed(&d, "{\"rosy_avg_weight\":4312}") == 0, "second rosy number");
	ck_bool(d.rosy_seen, true, "row appears when both known");
}

/*
 * Each key has to fill its own field and only its own field. Parsed
 * values are addressed by bit position in the mask json_obj_parse()
 * returns, so an enum that drifted from the descriptor table would
 * quietly write a reward target into the weight: a wrong number on the
 * panel rather than an error in the log. BUILD_ASSERT() in dashboard.c
 * checks how many entries the table has; this checks where they land.
 */
static void test_field_mapping(void)
{
	static const char *const key[] = {
		"steps", "weight", "reward_val", "rosy_avg_weight",
		"rosy_steps", "chucky_avg_weight", "chucky_steps",
	};
	struct dashboard_data d = { 0 };
	long *const field[] = {
		&d.steps, &d.weight_g, &d.reward_val, &d.rosy_avg_weight_g,
		&d.rosy_steps, &d.chucky_avg_weight_g, &d.chucky_steps,
	};
	bool *const flag[] = {
		&d.has_steps, &d.has_weight, &d.has_reward,
		&d.rosy_avg_weight_seen, &d.rosy_steps_seen,
		&d.chucky_avg_weight_seen, &d.chucky_steps_seen,
	};
	char payload[64];

	printf("each key fills its own field\n");
	BUILD_ASSERT(ARRAY_SIZE(key) == 7);

	for (size_t i = 0; i < ARRAY_SIZE(key); i++) {
		memset(&d, 0, sizeof(d));
		snprintf(payload, sizeof(payload), "{\"%s\":%lu}", key[i],
			 (unsigned long)(i + 101));
		ck(feed(&d, payload) == 0, "single key parses");

		for (size_t j = 0; j < ARRAY_SIZE(key); j++) {
			ck_bool(*flag[j], j == i, "one field seen, no others");
			ck_long(*field[j], j == i ? (long)(i + 101) : 0,
				"and it is the one the payload named");
		}
	}
}

static void test_reward_val(void)
{
	struct dashboard_data d = { 0 };

	printf("reward_val, the count food is due at\n");
	ck(feed(&d, "{\"steps\":12,\"reward_val\":300}") == 0, "parsed");
	ck_long(d.reward_val, 300, "target");
	ck_bool(d.show_target, true, "the headline becomes a fraction");

	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"steps\":12,\"reward_val\":\"300\"}") == 0,
	   "a quoted target is still a target");
	ck_bool(d.show_target, true, "fraction either way");

	/* Sticky, like every other number: HA may send the target once
	 * and the count on every wheel revolution. */
	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"steps\":12}") == 0, "no target yet");
	ck_bool(d.show_target, false, "plain number until there is one");
	ck(feed(&d, "{\"reward_val\":300}") == 0, "target arrives on its own");
	ck_bool(d.show_target, true, "fraction now");
	ck_long(d.steps, 12, "steps kept");
	ck(feed(&d, "{\"steps\":40}") == 0, "and the target survives it");
	ck_long(d.reward_val, 300, "sticky target");

	/* Zero is not a goal, and it is the denominator of the bar. */
	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"steps\":12,\"reward_val\":0}") == 0, "zero parses");
	ck_bool(d.has_reward, true, "the key was seen");
	ck_bool(d.show_target, false, "but it is not a target");

	/* Negative is refused, and a refused payload leaves the frame as
	 * it was: yesterday's goal beats no goal. */
	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"steps\":12,\"weight\":5322,\"reward_val\":300}") == 0,
	   "good frame first");
	ck(feed(&d, "{\"reward_val\":-300}") != 0, "negative target refused");
	ck_long(d.reward_val, 300, "frame that failed kept its target");
	ck_long(d.weight_g, 5322, "and its weight");

	/* A threshold is a count, so it follows the counts' rules. */
	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"reward_val\":300.0}") == 0, "a stray .0 is fine");
	ck_long(d.reward_val, 300, "and reads as 300");
	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"reward_val\":300.5}") != 0, "a real fraction is not");
	ck(feed(&d, "{\"reward_val\":\"300 g\"}") != 0, "unit suffix refused");
	ck(feed(&d, "{\"reward_val\":\"3e2\"}") != 0, "exponent refused");
	ck(feed(&d, "{\"reward_val\":true}") != 0, "boolean refused");
	ck(feed(&d, "{\"reward_val\":null}") != 0, "null refused");
	ck(feed(&d, "{\"reward_val\":3000000000}") != 0, "past 32 bits refused");

	/* The target on its own is still a dashboard payload: a panel
	 * that showed text for it would blank the reading it does have. */
	memset(&d, 0, sizeof(d));
	ck(feed(&d, "{\"reward_val\":300}") == 0, "target alone is a dashboard");
	ck_bool(d.show_target, true, "with a bar and no count");
	ck_bool(d.has_steps, false, "count still unknown");
}

static void test_format(void)
{
	char buf[32];

	printf("weight formatting\n");
	dashboard_fmt_weight(buf, sizeof(buf), 5322);
	ck(strcmp(buf, "5.322 kg") == 0, "5322 g -> 5.322 kg");
	dashboard_fmt_weight(buf, sizeof(buf), 5000);
	ck(strcmp(buf, "5.000 kg") == 0, "trailing zeros are kept");
	dashboard_fmt_weight(buf, sizeof(buf), 5);
	ck(strcmp(buf, "0.005 kg") == 0, "single grams get their zeros");
	dashboard_fmt_weight(buf, sizeof(buf), 0);
	ck(strcmp(buf, "0.000 kg") == 0, "0.000 kg");
	dashboard_fmt_weight(buf, sizeof(buf), 1234567);
	ck(strcmp(buf, "1234.567 kg") == 0, "kilos past the thousands");
	dashboard_fmt_weight(buf, sizeof(buf), -5322);
	ck(strcmp(buf, "-5.322 kg") == 0, "-5.322 kg");
	dashboard_fmt_weight(buf, sizeof(buf), -1);
	ck(strcmp(buf, "-0.001 kg") == 0, "sign in front of the zero");
}

static void test_is_json(void)
{
	printf("json detection\n");
	ck_bool(dashboard_is_json("{\"a\":1}", 7), true, "object");
	ck_bool(dashboard_is_json("  {\"a\":1}", 9), true, "leading space");
	ck_bool(dashboard_is_json("\n\r\t{\"a\":1}", 10), true, "leading newline");
	ck_bool(dashboard_is_json("hello", 5), false, "plain text");
	ck_bool(dashboard_is_json("", 0), false, "empty");
	ck_bool(dashboard_is_json("[1,2]", 5), false, "array is not a dashboard");
}

int main(void)
{
	test_full_payload();
	test_sticky();
	test_quoted_numbers();
	test_rounding();
	test_whole_only();
	test_number_forms();
	test_rejected();
	test_unknown_keys();
	test_field_mapping();
	test_cat_gate();
	test_reward_val();
	test_format();
	test_is_json();

	printf("\n%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
