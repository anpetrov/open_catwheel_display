#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "display.h"
#include "panel_il3895.h"

LOG_MODULE_REGISTER(display, LOG_LEVEL_INF);

static const struct gpio_dt_spec busy_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(epd), busy_gpios);
static const struct gpio_dt_spec rst_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(dbi), reset_gpios);
/* DC and the SPIM are the panel's remaining inputs once RST is gone:
 * releasing RST switches the HAT's LDO off, but the MCU keeps driving
 * DC/SCK/MOSI/CS into the level shifter, which can back-power the
 * panel through its input ESD diodes. See epd_power_off(). */
static const struct gpio_dt_spec dc_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(dbi), dc_gpios);
/* CS lives on the SPI bus node, not on the panel node; the SPI core
 * owns it during transfers, and pad_selftest() borrows it once. */
static const struct gpio_dt_spec cs_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(spi22), cs_gpios);
static const struct device *const epd_spi = DEVICE_DT_GET(DT_NODELABEL(spi22));

/* Release the whole SPI bus when the HAT is "powered off", so the
 * only thing that can hold the panel alive is gone.
 *
 * Turned off on 2026-12-07: SUSPEND returned 0, but the matching
 * RESUME came back -EALREADY ("already in the active state"), so the
 * SPI driver never considered itself suspended, and both writes
 * timed the same as before. It was not the lever it looked like, and
 * a diagnostic that changes nothing while adding two failure modes
 * is worse than no diagnostic. */
#define EPD_RELEASE_BUS 0

/* How BUSY is terminated: 0 = no pull (what the ssd16xx driver's own
 * init uses), 1 = pull-down, 2 = pull-up.
 *
 * The pull-down added in the previous commit is the newest thing to
 * touch this pin, and every BUSY window in the log that followed --
 * the boot pulse after reset, the profile-forcing update, the full
 * update, and the 5 s idle window before it -- turned into a ragged
 * ~80% duty wave with phases of 10 to 70 ms. BUSY high for 60 s in
 * eight-plus phases is not a refresh: a real one is one long phase.
 * A weak or open-drain output driving into a ~13 k internal
 * pull-down sits near the input threshold and reads as noise, which
 * makes the measurement itself a suspect for the observation. The
 * pull is therefore a knob, and busy_pin_scan() decides it. */
#define EPD_BUSY_PULL 0

/* Bring-up diagnostics, all off since the panel was proven working on
 * 2026-12-08 -- the fault was a desoldered MOSI pad on the module, so
 * the panel had never received a byte, and every BUSY reading in this
 * file's history was a symptom of that.
 *
 * EPD_KEEP_POWERED left VCC on between draws and EPD_BLIND_REFRESH ran
 * the update on a fixed timer, so that a paint did not depend on a
 * signal we could not yet read. They cost a standing ~2 mA (the HAT's
 * LDO and level shifter never switching off) plus 5 s of sleep per
 * draw, and are now off: power goes back off after each draw and the
 * refresh ends when BUSY says so.
 *
 * EPD_HW_PROBES gates the pad selftest, the raw register probe, the
 * RST/BUSY causality test and the three-pull BUSY scans. Those are what
 * proved the pin is being read honestly -- a working panel idles BUSY at
 * a hard 0 and pulls one long high during a refresh -- and they cost a
 * few hundred ms at first power-on plus 240 ms mid-update. Off, but kept
 * rather than deleted: the next "the panel is silent" report needs them.
 */
#define EPD_KEEP_POWERED 0
#define EPD_BLIND_REFRESH 0
#define EPD_BLIND_WAIT_MS 5000
#define EPD_HW_PROBES 0

#if EPD_BUSY_PULL == 1
#define EPD_BUSY_PULL_FLAGS GPIO_PULL_DOWN
#elif EPD_BUSY_PULL == 2
#define EPD_BUSY_PULL_FLAGS GPIO_PULL_UP
#else
#define EPD_BUSY_PULL_FLAGS 0
#endif

/*
 * BUSY is the only signal that comes back from the panel, and
 * until 2026-11-27 nothing in the app ever checked it after
 * triggering a refresh -- a lost activation was completely
 * silent (all writes return 0, SPI is write-only). These helpers
 * are the fix for that: every refresh is now verified.
 *
 * Verifying BUSY has two rules, and the app had only the first one
 * until 2026-12-07, which is how it managed to report "draw ok"
 * while the panel stayed blank:
 *
 * 1. It must be low for a stretch, not in one sample. The panel
 *    releases BUSY between the groups of a multi-phase waveform, so
 *    a single low sample is not the end of an update. The log from
 *    2026-12-07 caught this directly: BUSY was high again for 81 ms
 *    AFTER the app had declared "refresh done" at 100 ms, and
 *    epd_power_off() then cut VCC inside that gap.
 * 2. A low sample immediately after an activation means nothing.
 *    The panel needs a few milliseconds before it starts driving
 *    BUSY, so "return when the first sample reads low" returned
 *    instantly -- every wait passed, none of them waited. Waits
 *    that follow an activation therefore require BUSY to go high
 *    first (expect_activity).
 *
 * Rule 2 is what made the profile-forcing write that used to stand in
 * full_refresh() destructive: ssd16xx_write() issues a MASTER_ACTIVATION
 * itself whenever blanking is off (drivers/display/ssd16xx.c, "if
 * (!data->blanking_on) ssd16xx_update_display()"), so that write is
 * a real partial update, not a write. The wait after it returned at
 * once, and display_blanking_on() then ran a SW_RESET in the middle
 * of it -- the controller reset while driving the panel.
 *
 * Both rules are why the panel runs on app/drivers/display/panel_il3895.c
 * rather than on ssd16xx.c: that driver's write() could start a waveform,
 * and a wait that cannot tell "done" from "not started yet" is not a check.
 * Neither rule is negotiable in anything that talks to this panel, which is
 * why every BUSY wait in this file uses the same two primitives.
 *
 * wait_panel_idle(): the panel is idle, bounded, so a stuck BUSY
 * can never hang the app (the old epd_power_off waited forever).
 *
 * wait_refresh_done(): after a master activation the panel MUST
 * drive BUSY high (it is refreshing) and then hold BUSY low (done).
 * - BUSY never goes high: the activation was ignored -- the panel
 *   was not listening (not reset, not powered, or the command was
 *   corrupted). Returns -ETIMEDOUT.
 * - BUSY stays high: the refresh is stuck (brownout mid-refresh is
 *   the usual suspect). Returns -EIO.
 * - BUSY goes low but re-asserts: more waveform phases, keep
 *   waiting.
 * - BUSY high then stably low, and the whole thing shorter than
 *   FULL_UPDATE_MIN_MS: the pixel electrodes were never driven, so
 *   it is reported as a failure, not as "refresh done". Returns 0
 *   only for an update that could have painted the panel.
 *
 * Everything in here measures REAL elapsed time with
 * k_uptime_get(), and the log says so. It used to count loop
 * iterations (waited += 10 next to k_msleep(10)) and then print
 * the timeout it had been handed -- "BUSY still high after
 * 10000 ms" was true only if every k_msleep(10) really slept
 * 10 ms, and nothing in the log could tell a real 10 s wait from
 * a 10 ms one. That mattered on 2026-12-07, when three refreshes
 * in a row reported a 10 s wait inside the same wall-clock
 * second. Duration in every message below is now measured, so a
 * broken sleep shows up as "took 3 ms" instead of hiding.
 */

/* How long BUSY must stay low before the panel counts as idle.
 * This is the number that was missing on 2026-12-07: the SSD1680
 * lets go of BUSY between the groups of a multi-phase waveform, and
 * the log shows the update re-asserting BUSY for 81 ms AFTER the
 * app had already reported "refresh done" at 100 ms. One low
 * sample is not the end of an update -- and cutting VCC inside one
 * of those gaps is exactly how a draw reports success and paints
 * nothing on the panel. */
#define BUSY_POLL_MS 10
#define BUSY_STABLE_LOW_MS 150
/* A full update on a GDEY0213B74 is measured in seconds. Anything
 * under this never drove the pixel electrodes far enough to change
 * the image, so reporting it as a finished refresh would be a lie
 * and the draw is failed instead. */
#define FULL_UPDATE_MIN_MS 1000
/* The same rule for a partial update, scaled to what a partial update is:
 * a few hundred milliseconds of real waveform. It is not there to catch a
 * slow panel -- wait_panel_idle()'s expect_activity already refuses an
 * update that never raised BUSY -- it is there to catch a two-sample blip
 * being mistaken for a waveform, which is the failure that lets a partial
 * refresh report success and paint nothing. */
#define PARTIAL_UPDATE_MIN_MS 20
#define BUSY_MAX_PHASES 8

/* One BUSY watch: polls the pin and keeps what tells the failure
 * modes apart. A refresh slower than the timeout, a refresh that
 * never ends, a stray second update and a floating pin all looked
 * identical ("BUSY still high") when all we reported was the
 * outcome. highs/samples is the noise tell (a genuinely busy panel
 * reads high in every sample); the phase list is the waveform
 * tell (a real full update is one long phase, or several, spanning
 * seconds). */
struct busy_phase {
	int64_t start;   /* ms since the watch started */
	int64_t end;     /* ms, or -1 if still high */
};

struct busy_watch {
	int64_t t0;                       /* uptime when started */
	int highs;                        /* samples that read high */
	int samples;                      /* samples taken */
	struct busy_phase ph[BUSY_MAX_PHASES];
	int phases;
	int last;                         /* last level sampled, -1 none */
};

static void busy_watch_start(struct busy_watch *bw)
{
	bw->t0 = k_uptime_get();
	bw->highs = 0;
	bw->samples = 0;
	bw->phases = 0;
	bw->last = -1;
}

/* One sample, folded into the statistics and into the phase list.
 * Returns the level, or a -errno if the GPIO read itself failed --
 * which the code that predates this treated as "not busy". */
static int busy_sample(struct busy_watch *bw)
{
	int level = gpio_pin_get_dt(&busy_gpio);

	if (level < 0) {
		return level;
	}

	int64_t now = k_uptime_get() - bw->t0;

	bw->samples++;
	if (level > 0) {
		bw->highs++;
	}
	if (level != bw->last) {
		if (level > 0) {
			if (bw->phases < BUSY_MAX_PHASES) {
				bw->ph[bw->phases].start = now;
				bw->ph[bw->phases].end = -1;
				bw->phases++;
			}
		} else if (bw->phases > 0 && bw->ph[bw->phases - 1].end < 0) {
			bw->ph[bw->phases - 1].end = now;
		}
		bw->last = level;
	}
	return level;
}

/* Poll until BUSY has been == want for stable_ms in a row (0 makes
 * it a plain "first sample that matches"), giving up timeout_ms
 * after the CALL, not after the watch started -- so this can be
 * chained for confirm windows. Returns the measured ms since the
 * watch started (>= 0), -1 on timeout, or a -errno. */
static int64_t busy_wait_level(struct busy_watch *bw, int want, int stable_ms,
			       int timeout_ms)
{
	int64_t begin = k_uptime_get() - bw->t0;
	int64_t deadline = begin + timeout_ms;
	int64_t since = -1;

	while (true) {
		int level = busy_sample(bw);

		if (level < 0) {
			return level;
		}
		int64_t now = k_uptime_get() - bw->t0;

		if (level == want) {
			if (since < 0) {
				since = now;
			}
			if (now - since >= stable_ms) {
				return now;
			}
		} else {
			since = -1;
		}
		if (now >= deadline) {
			return -1;
		}
		k_msleep(BUSY_POLL_MS);
	}
}

static void busy_log_phases(const struct busy_watch *bw, const char *what)
{
	LOG_INF("BUSY %s: %d high phase%s, %d/%d samples high, %lld ms watched",
		what, bw->phases, bw->phases == 1 ? "" : "s", bw->highs,
		bw->samples, k_uptime_get() - bw->t0);
	for (int i = 0; i < bw->phases; i++) {
		if (bw->ph[i].end >= 0) {
			LOG_INF("   phase %d: %lld..%lld ms", i,
				bw->ph[i].start, bw->ph[i].end);
		} else {
			LOG_INF("   phase %d: high since %lld ms", i,
				bw->ph[i].start);
		}
	}
	if (bw->phases >= BUSY_MAX_PHASES) {
		LOG_INF("   (phase list capped at %d)", BUSY_MAX_PHASES);
	}
}

/* Prove the wire is connected before trusting a single reading from
 * it. A pin driven by a real output reads the same with any pull; a
 * pin nothing drives follows whichever pull is configured, and a pin
 * sitting near the threshold because a weak driver fights the pull
 * reads a duty cycle out of nothing. Without this test, four separate
 * BUSY readings in this session have been argued about as though they
 * were the panel's state -- and the one time the pin was known
 * unambiguous (right after power-off) it read low every time, which
 * is what a pull-down does to a pin nothing drives.
 *
 * Runs at ~2 ms per sample; three pulls is ~250 ms. */
static void busy_pin_scan(const char *when)
{
	static const struct {
		const char *name;
		int flags;
	} pulls[] = {
		{ "no pull", 0 },
		{ "pull-down", GPIO_PULL_DOWN },
		{ "pull-up", GPIO_PULL_UP },
	};

	for (size_t i = 0; i < ARRAY_SIZE(pulls); i++) {
		int rc = gpio_pin_configure_dt(&busy_gpio,
					       GPIO_INPUT | pulls[i].flags);
		int high = 0;
		const int n = 40;

		for (int s = 0; s < n; s++) {
			int level = gpio_pin_get_dt(&busy_gpio);

			if (level < 0) {
				LOG_ERR("BUSY read failed during scan: %d",
					level);
				break;
			}
			if (level > 0) {
				high++;
			}
			k_usleep(2000);
		}
		LOG_INF("BUSY scan (%s, %s): %d/%d high (configure %d)", when,
			pulls[i].name, high, n, rc);
	}

	int rc = gpio_pin_configure_dt(&busy_gpio,
				       GPIO_INPUT | EPD_BUSY_PULL_FLAGS);

	LOG_INF("BUSY back to input|pull=%d for the run: %d", EPD_BUSY_PULL,
		rc);
}

/* Is there even a pad on the other end of these gpio_pin_get() calls?
 *
 * The scan above answered 42/60, 45/60 and 39/60 samples high for no
 * pull, pull-down and pull-up. A ~13 k internal pull is not a
 * suggestion to a floating pin, it decides the level: a pad nothing
 * drives reads 0/60 with a pull-down and 60/60 with a pull-up. The
 * pull changed nothing at all, which leaves two possibilities that
 * look identical from the application and need opposite fixes:
 *
 * 1. Something external holds the pad, hard enough to beat 13 k. That
 *    means the BUSY wire is not on the panel's BUSY -- a powered,
 *    idle SSD1680 holds BUSY solidly low, which is what the very
 *    first scan should have read.
 * 2. The PIN_CNF writes never reach the pad. Then gpio_pin_get() is
 *    reading something that is not the pin we configured, RST never
 *    pulsed, CS never asserted and DC never switched -- and the panel
 *    has heard nothing at all, while every call returns 0 because
 *    MMIO writes always "succeed".
 *
 * Drives each pad this driver owns and reads it back through the
 * input buffer. DIR=output plus INPUT_CONNECT makes nrf_gpio_pin_read
 * report the pad rather than the OUT register, so a pad that does not
 * follow gpio_pin_set() is a pad our writes never reached. Then the
 * pulls, on a pin nobody else drives: they must decide the level.
 *
 * Runs once, before the first reset pulse. BUSY is never driven high:
 * if the HAT is driving it, a low-vs-high fight for microseconds is
 * tolerable, an unknown-vs-unknown fight is not worth it.
 */
/* Physical level helpers.
 *
 * The first version of this test used gpio_pin_get_dt()/gpio_pin_set_dt(),
 * which work in LOGICAL levels: they XOR in the devicetree's ACTIVE_LOW.
 * BUSY and DC are ACTIVE_HIGH, CS and RST are ACTIVE_LOW, so the same test
 * printed two different truths about four identical pads -- CS looked like it
 * "ignored its pulls" (40/40 high with pull-down, 0/40 with pull-up) when it
 * was in fact behaving perfectly and the pulls were being reported inverted.
 * Everything here speaks in pad voltages.
 */
static bool pad_is_inverted(const struct gpio_dt_spec *sp)
{
	return (sp->dt_flags & GPIO_ACTIVE_LOW) != 0;
}

static void pad_drive_phys(const struct gpio_dt_spec *sp, bool high)
{
	(void)gpio_pin_set_dt(sp, pad_is_inverted(sp) ? !high : high);
}

static int pad_read_phys(const struct gpio_dt_spec *sp)
{
	int level = gpio_pin_get_dt(sp);

	if (level < 0) {
		return level;
	}
	if (pad_is_inverted(sp)) {
		level = !level;
	}
	return level;
}

static int pad_high_samples(const struct gpio_dt_spec *sp, int pull, int n)
{
	int rc = gpio_pin_configure_dt(sp, GPIO_INPUT | pull);

	if (rc < 0) {
		LOG_ERR("pad: cannot configure input (%d)", rc);
		return rc;
	}

	int high = 0;

	for (int i = 0; i < n; i++) {
		int level = pad_read_phys(sp);

		if (level < 0) {
			LOG_ERR("pad: read failed (%d)", level);
			return level;
		}
		if (level > 0) {
			high++;
		}
		k_usleep(500);
	}
	return high;
}

/* Talking to the pad with nothing in between.
 *
 * gpio_pin_set() is not the SoC driving a pad; on this chip it is GPIOTE
 * driving a pad whenever the pin has a channel allocated (gpio_nrfx.c
 * configures every output through nrfx_gpiote_output_configure(), and
 * nrfx_gpiote_pin_write() from then on). That is fine, and it is why a pad
 * that "does not follow its own output" is ambiguous: it could be the pad, or
 * it could be the layer above it. Register values settle it.
 *
 * configure(GPIO_DISCONNECTED) frees the pin's GPIOTE channel and lets go, so
 * what follows is OUT/IN/DIR/PIN_CNF written by this file alone.
 */
struct nrf_gpio_regs {
	volatile uint32_t OUT;       /* 0x00 */
	volatile uint32_t OUTSET;    /* 0x04 */
	volatile uint32_t OUTCLR;    /* 0x08 */
	volatile uint32_t IN;        /* 0x0c */
	volatile uint32_t DIR;       /* 0x10 */
	volatile uint32_t DIRSET;    /* 0x14 */
	volatile uint32_t DIRCLR;    /* 0x18 */
	volatile uint32_t reserved0;
	volatile uint32_t LATCH;     /* 0x20 */
	volatile uint32_t DETECTMODE;/* 0x24 */
	volatile uint32_t reserved1[22];
	volatile uint32_t PIN_CNF[32]; /* 0x80 */
};

/* PIN_CNF fields, nRF54L15. */
#define PAD_CNF_DIR_POS   0
#define PAD_CNF_INPUT_POS 1
#define PAD_CNF_PULL_POS  2
#define PAD_CNF_PULL_MSK  (0x3U << PAD_CNF_PULL_POS)
#define PAD_PULL_NONE     0x0U
#define PAD_PULL_DOWN     0x1U
#define PAD_PULL_UP       0x3U

static volatile struct nrf_gpio_regs *pad_regs(const struct gpio_dt_spec *sp)
{
	if (sp->port == DEVICE_DT_GET(DT_NODELABEL(gpio1))) {
		return (volatile struct nrf_gpio_regs *)
			(uintptr_t)DT_REG_ADDR(DT_NODELABEL(gpio1));
	}
	return (volatile struct nrf_gpio_regs *)
		(uintptr_t)DT_REG_ADDR(DT_NODELABEL(gpio2));
}

static void pad_reg_probe(const char *name, const struct gpio_dt_spec *sp)
{
	volatile struct nrf_gpio_regs *regs = pad_regs(sp);
	const uint32_t bit = BIT(sp->pin);
	const uint32_t cnf_no_pull = ~(PAD_CNF_PULL_MSK);
	uint32_t cnf;
	int hi, lo, pd, pu;

	(void)gpio_pin_configure_dt(sp, GPIO_DISCONNECTED);

	/* Output, input buffer connected (INPUT field 0 = connect). */
	regs->DIRSET = bit;
	regs->PIN_CNF[sp->pin] &= ~BIT(PAD_CNF_INPUT_POS);

	regs->OUTSET = bit;
	k_usleep(50);
	hi = (regs->IN & bit) ? 1 : 0;
	cnf = regs->PIN_CNF[sp->pin];

	regs->OUTCLR = bit;
	k_usleep(50);
	lo = (regs->IN & bit) ? 1 : 0;

	/* Pulls, on a pad we have just stopped driving. */
	regs->DIRCLR = bit;
	cnf = regs->PIN_CNF[sp->pin] & cnf_no_pull;
	regs->PIN_CNF[sp->pin] = cnf | (PAD_PULL_DOWN << PAD_CNF_PULL_POS);
	k_usleep(50);
	pd = (regs->IN & bit) ? 1 : 0;

	regs->PIN_CNF[sp->pin] = cnf | (PAD_PULL_UP << PAD_CNF_PULL_POS);
	k_usleep(50);
	pu = (regs->IN & bit) ? 1 : 0;

	regs->PIN_CNF[sp->pin] = cnf;

	LOG_INF("raw %s P%d.%02d: OUT1->IN %d, OUT0->IN %d, pull-down->IN %d, pull-up->IN %d | CNF=0x%08x IN=0x%08x DIR=0x%08x OUT=0x%08x",
		name, (int)(sp->port == DEVICE_DT_GET(DT_NODELABEL(gpio1)) ? 1 : 2),
		sp->pin, hi, lo, pd, pu,
		regs->PIN_CNF[sp->pin], regs->IN, regs->DIR, regs->OUT);

	/* The four readings that must be 1, 0, 0, 1 for a pad that obeys the
	 * SoC. Anything else is a pad, a net or a bond wire, not a driver. */
	if (hi == 0 || lo == 1) {
		LOG_WRN("%s: OUT register says %s but the pad reads %d -- "
			"the SoC's own output stage is not reaching this pad",
			name, hi ? "low" : "high", hi ? lo : hi);
	}
	if (hi && lo && (pd == 1 || pu == 0)) {
		LOG_WRN("%s: pad tracks its OUT register but ignores its own "
			"pulls (pd=%d pu=%d): something external is holding it",
			name, pd, pu);
	}
}

static void pad_selftest_one(const char *name, const struct gpio_dt_spec *sp,
			     bool drive_high)
{
	const int n = 40;

	/* DIR=output with the input buffer connected: nrf_gpio_pin_read()
	 * then reports the pad, not the OUT register. Levels below are
	 * physical, so ACTIVE_LOW pins are comparable with ACTIVE_HIGH ones. */
	int rc = gpio_pin_configure_dt(sp, GPIO_OUTPUT | GPIO_INPUT);

	if (rc < 0) {
		LOG_ERR("pad %s: output loopback configure failed (%d)", name,
			rc);
		return;
	}

	pad_drive_phys(sp, false);
	k_usleep(200);
	int lo = pad_read_phys(sp);
	int hi = lo;

	if (drive_high) {
		pad_drive_phys(sp, true);
		k_usleep(200);
		hi = pad_read_phys(sp);
		pad_drive_phys(sp, false);
		k_usleep(200);
	}

	int np = pad_high_samples(sp, 0, n);
	int pd = pad_high_samples(sp, GPIO_PULL_DOWN, n);
	int pu = pad_high_samples(sp, GPIO_PULL_UP, n);

	LOG_INF("pad selftest %s: drive-low read %d, drive-high read %d; of %d samples high: nopull %d, pull-down %d, pull-up %d",
		name, lo, hi, n, np, pd, pu);

	if (lo != 0 || (drive_high && hi != 1)) {
		LOG_WRN("pad %s did not follow its own output -- the GPIO port "
			"is not doing what it is told, and EVERY reading from "
			"these pins is suspect, including the ones that made "
			"the panel look alive", name);
	} else if (pd > n / 4 || pu < 3 * n / 4) {
		LOG_WRN("pad %s ignores its internal pulls while nothing but "
			"us drives it (%d/%d high with pull-down, %d/%d with "
			"pull-up): something external holds it", name, pd, n,
			pu, n);
	} else {
		LOG_INF("pad %s is healthy: output, input and pulls all behave",
			name);
	}

	pad_reg_probe(name, sp);
}

static void gpio_pad_selftest(void)
{
	static const struct {
		const char *name;
		const struct gpio_dt_spec *sp;
		bool drive_high;
	} pads[] = {
		{ "BUSY(P2.06)", &busy_gpio, false },
		{ "CS(P2.10)", &cs_gpio, true },
		{ "DC(P1.09)", &dc_gpio, true },
		{ "RST(P1.12)", &rst_gpio, true },
	};

	for (size_t i = 0; i < ARRAY_SIZE(pads); i++) {
		pad_selftest_one(pads[i].name, pads[i].sp,
				 pads[i].drive_high);
	}

	/* Hand the pins back the way their owners expect them. */
	(void)gpio_pin_configure_dt(&busy_gpio,
				    GPIO_INPUT | EPD_BUSY_PULL_FLAGS);
	(void)gpio_pin_configure_dt(&cs_gpio, GPIO_OUTPUT);
	(void)gpio_pin_configure_dt(&dc_gpio, GPIO_OUTPUT);
	(void)gpio_pin_configure_dt(&rst_gpio, GPIO_OUTPUT_INACTIVE);
}

/* Watch BUSY for a fixed window without acting on it -- used to
 * answer "does it EVER go low, if we just wait and do not cut the
 * power under it". */
static void busy_trace(const char *what, int window_ms)
{
	struct busy_watch bw;

	busy_watch_start(&bw);
	(void)busy_wait_level(&bw, 0, BUSY_STABLE_LOW_MS, window_ms);
	busy_log_phases(&bw, what);
}

/* Wait until the panel is genuinely idle.
 *
 * expect_activity is the part the old code got wrong, and it is the
 * reason a draw could report success and paint nothing: right after
 * a master activation the panel takes a few milliseconds before it
 * starts driving BUSY, so a wait that returned as soon as the FIRST
 * sample read low returned immediately and verified nothing. Every
 * wait in this file did that, so none of them ever saw the update
 * that followed. With expect_activity the panel has to prove it is
 * working (BUSY high) within start_grace_ms first; without it, a
 * stable low from the very beginning is a legitimate answer ("no
 * update is in flight, power may be cut"). */
static int wait_panel_idle(struct busy_watch *bw, int start_grace_ms,
			   int timeout_ms, bool expect_activity,
			   const char *what)
{
	if (expect_activity) {
		int64_t rise = busy_wait_level(bw, 1, BUSY_POLL_MS,
					       start_grace_ms);

		if (rise < 0) {
			LOG_ERR("%s: BUSY never went high within %d ms -- the "
				"activation was ignored (%d/%d samples high)",
				what, start_grace_ms, bw->highs, bw->samples);
			return rise == -1 ? -ETIMEDOUT : (int)rise;
		}
	}

	int64_t at = busy_wait_level(bw, 0, BUSY_STABLE_LOW_MS, timeout_ms);

	if (at < 0) {
		LOG_ERR("%s: BUSY still high after %lld ms measured (asked for "
			"%d ms), high in %d/%d samples", what,
			k_uptime_get() - bw->t0, timeout_ms, bw->highs,
			bw->samples);
		busy_log_phases(bw, what);
		return at == -1 ? -ETIMEDOUT : (int)at;
	}
	return 0;
}

/* For the "nothing should be running, make sure before cutting
 * power" case: logs the phase history only when the panel was in
 * fact still busy, which is the news worth printing. */
static int wait_panel_idle_quiet(int timeout_ms, const char *what)
{
	struct busy_watch bw;

	busy_watch_start(&bw);

	int rc = wait_panel_idle(&bw, 0, timeout_ms, false, what);

	/* Only on the way out: wait_panel_idle() already dumps the phases
	 * when it times out, and this helper used to dump them a second
	 * time, doubling every timeout block in the log. That is not
	 * cosmetic -- the log runs in OVERFLOW mode over the network, so
	 * dropped messages are the cost of redundant ones. */
	if (rc == 0 && bw.highs > 0) {
		busy_log_phases(&bw, what);
	}
	return rc;
}

/* How long the activation is given to raise BUSY at all. Distinct from the
 * "is it over" wait, which is a per-mode Kconfig timeout: an update whose
 * activation the controller ignored and an update that finished instantly
 * look identical unless BUSY is required to rise first, and the whole 2026
 * bring-up of this panel was spent discovering that. */
#define BUSY_START_TIMEOUT_MS 2000
/* How long BUSY must stay down after the first low before the
 * update is believed over, and how many times it is allowed to
 * re-assert before the wait gives up on it. */
#define BUSY_CONFIRM_MS 1000
#define BUSY_MAX_RESTARTS 4

/* Wait for a master activation to have really run: BUSY rises, then
 * holds low for BUSY_STABLE_LOW_MS, then stays down through a
 * confirmation window -- a re-raise there means the waveform had
 * more phases and the update was NOT over, which is exactly what
 * the 2026-12-07 log caught (BUSY high again for 81 ms after
 * "refresh done"). Cutting power in one of those gaps leaves the
 * panel showing yesterday's image with a happy log behind it.
 *
 * The mode changes three things and only three: how long the update is
 * allowed to take, what duration is too short to have been a waveform, and
 * what the log calls it. The verdict rule is the same for both, and that is
 * the point -- a partial refresh is not allowed a weaker definition of
 * "it happened" than a full one, because the failure mode of a partial that
 * never started is indistinguishable, on the glass, from a partial that
 * painted the wrong thing.
 *
 * @bw is the caller's watch, started before MASTER_ACTIVATION was sent: a
 * watch begun after the command returns can miss BUSY's first rise, which is
 * the one edge that distinguishes "the controller ignored the activation"
 * from "the update finished instantly". That distinction is the entire reason
 * the check exists, so the watch has to cover the command.
 */
static int wait_refresh_done(const struct device *disp,
			     enum panel_epd_mode mode,
			     struct busy_watch *bw)
{
	const bool partial = mode == PANEL_EPD_PARTIAL;
	const int done_timeout_ms = partial ?
		CONFIG_PANEL_IL3895_PARTIAL_TIMEOUT_MS :
		CONFIG_PANEL_IL3895_FULL_TIMEOUT_MS;
	const int min_ms = partial ? PARTIAL_UPDATE_MIN_MS
				   : FULL_UPDATE_MIN_MS;
	int rc = wait_panel_idle(bw, BUSY_START_TIMEOUT_MS, done_timeout_ms,
				 true, panel_epd_mode_name(mode));

	for (int restart = 0; rc == 0 && restart < BUSY_MAX_RESTARTS;
	     restart++) {
		int64_t again = busy_wait_level(bw, 1, BUSY_POLL_MS,
						BUSY_CONFIRM_MS);

		if (again < 0) {
			break; /* stayed down: the update is over */
		}
		LOG_WRN("BUSY rose again at %lld ms -- the update had more "
			"phases, still waiting", again);
		rc = wait_panel_idle(bw, 0, done_timeout_ms, false,
				     "rest of update");
	}

	int64_t total = k_uptime_get() - bw->t0;

	if (rc != 0) {
		return rc;
	}
	if (total < min_ms) {
		/* The check that turned a 1-in-10 failure rate into a
		 * number. A partial update that "completed" in a few
		 * milliseconds painted nothing, and without this line the
		 * log would have said ok and the shadow would have been
		 * updated to match a panel showing something else -- which
		 * is how a partial-refresh project accumulates a week of
		 * ghosts and a clean log.
		 */
		LOG_ERR("%s \"finished\" in %lld ms -- below the %d ms a real "
			"%s waveform takes, so the pixel electrodes were never "
			"driven; not reporting success",
			panel_epd_mode_name(mode), total, min_ms,
			panel_epd_mode_name(mode));
		busy_log_phases(bw, "short update");
		return -EIO;
	}
	busy_log_phases(bw, panel_epd_mode_name(mode));
	LOG_INF("%s update ran %lld ms measured (ctrl2 0x%02x)",
		panel_epd_mode_name(mode), total, panel_epd_last_ctrl2(disp));
	return 0;
}

/* Sleep, and complain when the sleep did not last what it was told
 * to. Every timeout in this file is built out of these, so a
 * k_msleep() that returns early makes every wait a lie -- the
 * panel then gets milliseconds of the seconds its datasheet asks
 * for, and a reset pulse can be microseconds wide instead of
 * 20 ms. Silent when the kernel is behaving. */
static void nap(int ms, const char *why)
{
	int64_t t0 = k_uptime_get();

	k_msleep(ms);

	int64_t took = k_uptime_get() - t0;

	if (took < ms / 2 || took > 2 * (int64_t)ms + 5) {
		LOG_WRN("sleep of %d ms (%s) actually took %lld ms -- kernel "
			"tick is not what the waits assume", ms, why, took);
	}
}

#define EPD_WIDTH DT_PROP(DT_NODELABEL(epd), width)
/* SSD16xx only accepts whole 8-row pages (driver panel_h = height - height%8) */
#define EPD_HEIGHT (DT_PROP(DT_NODELABEL(epd), height) & ~7)

static uint8_t fb[EPD_WIDTH * EPD_HEIGHT / 8];

/* The frame the panel is showing, as far as we know.
 *
 * The panel has no memory of this: its VCC is removed between draws, and
 * with it both of its RAM planes, including the RED plane a partial update
 * diffs against. So the "previous frame" a partial update needs has to live
 * here, in the one memory that survives, and be written back to the panel
 * every time -- which is why panel_epd_write_frame() takes it as an
 * argument instead of assuming the controller remembers.
 *
 * The invariant is what makes this safe to use at all: shadow holds fb as
 * last *verified painted*, and it is updated only after wait_refresh_done()
 * has seen BUSY rise and hold low, and cleared on any failure. A shadow that
 * lies is worse than no shadow -- the panel would diff the new frame against
 * an image nobody painted, produce a plausible-looking result with ghosts of
 * a frame from three updates ago, and every log line would say success.
 */
static uint8_t shadow[EPD_WIDTH * EPD_HEIGHT / 8];
static bool shadow_valid;

/* Consecutive partial refreshes since the last full one. Charge builds up
 * in the crystal when pixels are not driven through both extremes, so this
 * is bounded by CONFIG_PANEL_IL3895_MAX_PARTIALS rather than by optimism.
 */
static unsigned int partials_since_full;
static uint64_t draws_full;
static uint64_t draws_partial;

/*
 * VTILED layout -- this was the bug. The ssd16xx driver reports
 * SCREEN_INFO_MONO_VTILED | SCREEN_INFO_MONO_MSB_FIRST, i.e.
 * one octet is 8 pixels ordered VERTICALLY, MSB first. So a
 * pixel's byte is (y/8)*WIDTH + x, and its bit is 0x80 >> (y%8).
 * The old code used the normal horizontal layout
 * (byte = y*(WIDTH/8) + x/8, bit = 0x80 >> (x%8)), so the
 * driver sent the bytes straight to the panel and the panel
 * read each byte as 8 vertical pixels -- the pattern came out
 * scrambled: black band with stacked white blocks on one side,
 * fine horizontal stripes on the other (photo 2026-11-26).
 * MONO01: 0 = black, 1 = white, so black clears the bit.
 */
static void set_px(int x, int y, bool black)
{
	if (x < 0 || x >= EPD_WIDTH || y < 0 || y >= EPD_HEIGHT) {
		return;
	}
	uint8_t *byte = &fb[(y / 8) * EPD_WIDTH + x];
	uint8_t mask = 0x80U >> (y % 8);

	if (black) {
		*byte &= (uint8_t)~mask;
	} else {
		*byte |= mask;
	}
}

static void fill_rect(int x0, int y0, int x1, int y1, bool black)
{
	for (int y = y0; y <= y1; y++) {
		for (int x = x0; x <= x1; x++) {
			set_px(x, y, black);
		}
	}
}

/*
 * Full printable ASCII font -- Adafruit's classic glcdfont, 95 glyphs
 * (0x20 space .. 0x7E tilde), 5 bytes each, one byte per column, bit 0
 * = top row. The cell is 5 x 8: rows 0..6 carry the body of every
 * glyph, and row 7 (bit 7) is the descender row that ",", "g", "p",
 * "q" and "y" need -- skipping it draws "g" as "q", "p" with a stubby
 * stem and "y" as a "v" with a loose leg. 475 bytes in flash, no RAM,
 * no Kconfig. Each glyph is labelled with its character, so the table
 * reads as a table; glyph_for() looks a character up by linear search.
 */
struct glyph5x7 {
	char c;
	uint8_t col[5];
};

static const struct glyph5x7 font5x7[] = {
	{ ' ', { 0x00, 0x00, 0x00, 0x00, 0x00 } },
	{ '!', { 0x00, 0x00, 0x5F, 0x00, 0x00 } },
	{ '"', { 0x00, 0x07, 0x00, 0x07, 0x00 } },
	{ '#', { 0x14, 0x7F, 0x14, 0x7F, 0x14 } },
	{ '$', { 0x24, 0x2A, 0x7F, 0x2A, 0x12 } },
	{ '%', { 0x23, 0x13, 0x08, 0x64, 0x62 } },
	{ '&', { 0x36, 0x49, 0x56, 0x20, 0x50 } },
	{ '\'', { 0x00, 0x08, 0x07, 0x03, 0x00 } },
	{ '(', { 0x00, 0x1C, 0x22, 0x41, 0x00 } },
	{ ')', { 0x00, 0x41, 0x22, 0x1C, 0x00 } },
	{ '*', { 0x2A, 0x1C, 0x7F, 0x1C, 0x2A } },
	{ '+', { 0x08, 0x08, 0x3E, 0x08, 0x08 } },
	{ ',', { 0x00, 0x80, 0x70, 0x30, 0x00 } },
	{ '-', { 0x08, 0x08, 0x08, 0x08, 0x08 } },
	{ '.', { 0x00, 0x00, 0x60, 0x60, 0x00 } },
	{ '/', { 0x20, 0x10, 0x08, 0x04, 0x02 } },
	{ '0', { 0x3E, 0x51, 0x49, 0x45, 0x3E } },
	{ '1', { 0x00, 0x42, 0x7F, 0x40, 0x00 } },
	{ '2', { 0x72, 0x49, 0x49, 0x49, 0x46 } },
	{ '3', { 0x21, 0x41, 0x49, 0x4D, 0x33 } },
	{ '4', { 0x18, 0x14, 0x12, 0x7F, 0x10 } },
	{ '5', { 0x27, 0x45, 0x45, 0x45, 0x39 } },
	{ '6', { 0x3C, 0x4A, 0x49, 0x49, 0x31 } },
	{ '7', { 0x41, 0x21, 0x11, 0x09, 0x07 } },
	{ '8', { 0x36, 0x49, 0x49, 0x49, 0x36 } },
	{ '9', { 0x46, 0x49, 0x49, 0x29, 0x1E } },
	{ ':', { 0x00, 0x00, 0x14, 0x00, 0x00 } },
	{ ';', { 0x00, 0x40, 0x34, 0x00, 0x00 } },
	{ '<', { 0x00, 0x08, 0x14, 0x22, 0x41 } },
	{ '=', { 0x14, 0x14, 0x14, 0x14, 0x14 } },
	{ '>', { 0x00, 0x41, 0x22, 0x14, 0x08 } },
	{ '?', { 0x02, 0x01, 0x59, 0x09, 0x06 } },
	{ '@', { 0x3E, 0x41, 0x5D, 0x59, 0x4E } },
	{ 'A', { 0x7C, 0x12, 0x11, 0x12, 0x7C } },
	{ 'B', { 0x7F, 0x49, 0x49, 0x49, 0x36 } },
	{ 'C', { 0x3E, 0x41, 0x41, 0x41, 0x22 } },
	{ 'D', { 0x7F, 0x41, 0x41, 0x41, 0x3E } },
	{ 'E', { 0x7F, 0x49, 0x49, 0x49, 0x41 } },
	{ 'F', { 0x7F, 0x09, 0x09, 0x09, 0x01 } },
	{ 'G', { 0x3E, 0x41, 0x41, 0x51, 0x73 } },
	{ 'H', { 0x7F, 0x08, 0x08, 0x08, 0x7F } },
	{ 'I', { 0x00, 0x41, 0x7F, 0x41, 0x00 } },
	{ 'J', { 0x20, 0x40, 0x41, 0x3F, 0x01 } },
	{ 'K', { 0x7F, 0x08, 0x14, 0x22, 0x41 } },
	{ 'L', { 0x7F, 0x40, 0x40, 0x40, 0x40 } },
	{ 'M', { 0x7F, 0x02, 0x1C, 0x02, 0x7F } },
	{ 'N', { 0x7F, 0x04, 0x08, 0x10, 0x7F } },
	{ 'O', { 0x3E, 0x41, 0x41, 0x41, 0x3E } },
	{ 'P', { 0x7F, 0x09, 0x09, 0x09, 0x06 } },
	{ 'Q', { 0x3E, 0x41, 0x51, 0x21, 0x5E } },
	{ 'R', { 0x7F, 0x09, 0x19, 0x29, 0x46 } },
	{ 'S', { 0x26, 0x49, 0x49, 0x49, 0x32 } },
	{ 'T', { 0x03, 0x01, 0x7F, 0x01, 0x03 } },
	{ 'U', { 0x3F, 0x40, 0x40, 0x40, 0x3F } },
	{ 'V', { 0x1F, 0x20, 0x40, 0x20, 0x1F } },
	{ 'W', { 0x3F, 0x40, 0x38, 0x40, 0x3F } },
	{ 'X', { 0x63, 0x14, 0x08, 0x14, 0x63 } },
	{ 'Y', { 0x03, 0x04, 0x78, 0x04, 0x03 } },
	{ 'Z', { 0x61, 0x59, 0x49, 0x4D, 0x43 } },
	{ '[', { 0x00, 0x7F, 0x41, 0x41, 0x41 } },
	{ '\\', { 0x02, 0x04, 0x08, 0x10, 0x20 } },
	{ ']', { 0x00, 0x41, 0x41, 0x41, 0x7F } },
	{ '^', { 0x04, 0x02, 0x01, 0x02, 0x04 } },
	{ '_', { 0x40, 0x40, 0x40, 0x40, 0x40 } },
	{ '`', { 0x00, 0x03, 0x07, 0x08, 0x00 } },
	{ 'a', { 0x20, 0x54, 0x54, 0x78, 0x40 } },
	{ 'b', { 0x7F, 0x28, 0x44, 0x44, 0x38 } },
	{ 'c', { 0x38, 0x44, 0x44, 0x44, 0x28 } },
	{ 'd', { 0x38, 0x44, 0x44, 0x28, 0x7F } },
	{ 'e', { 0x38, 0x54, 0x54, 0x54, 0x18 } },
	{ 'f', { 0x00, 0x08, 0x7E, 0x09, 0x02 } },
	{ 'g', { 0x18, 0xA4, 0xA4, 0x9C, 0x78 } },
	{ 'h', { 0x7F, 0x08, 0x04, 0x04, 0x78 } },
	{ 'i', { 0x00, 0x44, 0x7D, 0x40, 0x00 } },
	{ 'j', { 0x20, 0x40, 0x40, 0x3D, 0x00 } },
	{ 'k', { 0x7F, 0x10, 0x28, 0x44, 0x00 } },
	{ 'l', { 0x00, 0x41, 0x7F, 0x40, 0x00 } },
	{ 'm', { 0x7C, 0x04, 0x78, 0x04, 0x78 } },
	{ 'n', { 0x7C, 0x08, 0x04, 0x04, 0x78 } },
	{ 'o', { 0x38, 0x44, 0x44, 0x44, 0x38 } },
	{ 'p', { 0xFC, 0x18, 0x24, 0x24, 0x18 } },
	{ 'q', { 0x18, 0x24, 0x24, 0x18, 0xFC } },
	{ 'r', { 0x7C, 0x08, 0x04, 0x04, 0x08 } },
	{ 's', { 0x48, 0x54, 0x54, 0x54, 0x24 } },
	{ 't', { 0x04, 0x04, 0x3F, 0x44, 0x24 } },
	{ 'u', { 0x3C, 0x40, 0x40, 0x20, 0x7C } },
	{ 'v', { 0x1C, 0x20, 0x40, 0x20, 0x1C } },
	{ 'w', { 0x3C, 0x40, 0x30, 0x40, 0x3C } },
	{ 'x', { 0x44, 0x28, 0x10, 0x28, 0x44 } },
	{ 'y', { 0x4C, 0x90, 0x90, 0x90, 0x7C } },
	{ 'z', { 0x44, 0x64, 0x54, 0x4C, 0x44 } },
	{ '{', { 0x00, 0x08, 0x36, 0x41, 0x00 } },
	{ '|', { 0x00, 0x00, 0x77, 0x00, 0x00 } },
	{ '}', { 0x00, 0x41, 0x36, 0x08, 0x00 } },
	{ '~', { 0x02, 0x01, 0x02, 0x04, 0x02 } },
};

static const uint8_t *glyph_for(char c)
{
	for (size_t i = 0; i < ARRAY_SIZE(font5x7); i++) {
		if (font5x7[i].c == c) {
			return font5x7[i].col;
		}
	}
	return NULL; /* outside printable ASCII: blank */
}

static void draw_char(int x, int y, char c, int scale)
{
	const uint8_t *g = glyph_for(c);

	if (g == NULL) {
		return;
	}
	for (int col = 0; col < 5; col++) {
		/* 8 rows: row 7 is the descender used by , g p q y. */
		for (int row = 0; row < 8; row++) {
			if (g[col] & (1U << row)) {
				fill_rect(x + col * scale, y + row * scale,
					  x + col * scale + scale - 1,
					  y + row * scale + scale - 1, true);
			}
		}
	}
}

/*
 * Text drawing. The dashboard builds its strings by concatenation,
 * so a long value can overflow its cell; because the framebuffer is
 * VTILED, an unclipped draw_char does not just fall off the panel, it
 * smears onto the row below (byte (y/8)*EPD_WIDTH + x walks into the
 * next page). Everything here therefore clips.
 */
static void text_clip(int x, int y, const char *s, int scale)
{
	while (*s) {
		/* The cell is 8 rows tall (row 7 is the descender), so the
		 * last painted row is y + 8*scale - 1.
		 */
		if (x >= 0 && x + 5 * scale < EPD_WIDTH &&
		    y >= 0 && y + 8 * scale <= EPD_HEIGHT) {
			draw_char(x, y, *s, scale);
		}
		x += 6 * scale;
		s++;
	}
}

/* Centred on cx horizontally, top edge at y. */
static void text_centered(int cx, int y, const char *s, int scale)
{
	/* The painted span is n*6*scale - scale: the trailing 1 px
	 * inter-character gap after the last glyph is advance, not ink, and
	 * text_right() below subtracts exactly that. Centring on the advance
	 * width instead -- which this did -- biased every centred string
	 * scale/2 px to the left, 3 px at the headline's scale 6. At 256 px
	 * that was invisible; at the panel's real 250 it walked the leading
	 * digit of "100/300" off the left edge, where text_clip() drops a
	 * glyph whole rather than smearing it into the next VTILED page --
	 * so the panel read "00/300". Host sweep.py catches it. */
	text_clip(cx - ((int)strlen(s) * 6 * scale - scale) / 2, y, s, scale);
}

/* Right-aligned so its last pixel column lands on rx. */
static void text_right(int rx, int y, const char *s, int scale)
{
	text_clip(rx - ((int)strlen(s) * 6 * scale - scale), y, s, scale);
}

/* Largest scale in [min_scale, max_scale] that keeps s inside the
 * panel with a 2 px margin. */
static int fit_scale(const char *s, int max_scale, int min_scale)
{
	int n = strlen(s);

	while (max_scale > min_scale &&
	       n * 6 * max_scale - max_scale > EPD_WIDTH - 4) {
		max_scale--;
	}

	return max_scale;
}

/*
 * RST as a power switch -- the easy version, no PM hooks.
 *
 * "Not driving the pin when we are not drawing" is an app-level
 * job, not a Zephyr PM job: no CONFIG_PM, no pm_notifier, no
 * state locks, no callbacks running with interrupts locked.
 * The CPU already WFI-sleeps whenever it idles (k_cpu_idle),
 * PM or not -- CONFIG_PM only picks deeper states.
 *
 * epd_power_off(): only call it when BUSY is low, i.e. after a
 * refresh has finished. It disconnects RST
 * (gpio_pin_configure_dt(&rst_gpio, GPIO_DISCONNECTED)), so
 * nothing drives the pin: the HAT's base network pulls Q32
 * off, so the HAT's own Q31/Q32 switch opens and its LDO +
 * level shifter lose power -- total draw goes to ~0 instead
 * of ~2 mA. Both transistors are on the HAT, not on this
 * board. The e-paper image stays on screen; e-paper is
 * bi-stable.
 *
 * epd_power_on(): reconnect RST as an output, inactive
 * (physical high for an active-low pin), wait for the HAT
 * LDO to bring panel VCC up, then pulse RST low and release
 * it -- a hardware reset, the same one the driver does once
 * at boot (mipi_dbi_reset in ssd16xx_controller_init).
 *
 * The pulse is the fix for the second-render failure seen
 * 2026-11-27 on the LDO-powered board: first render after
 * boot worked, the next render did nothing -- driver log
 * showed both set_profile runs ("Select and load WS from
 * OTP" + "Setting BWF" twice, partial then full) and both
 * writes returning 0, but BUSY never went high and nothing
 * painted. The profile forcing was NOT the problem -- the
 * log proves both profile switches ran. The problem was
 * that on wake the panel never got a reset: epd_power_on
 * only drove RST high, so the panel powered up with RST
 * already high and no reset edge with stable VCC. Its
 * internal power-on reset is not reliable here, because
 * after power-off panel VCC may not even fall to zero:
 * the HAT rail caps discharge through microamps of
 * leakage, and the SPI lines can back-power the HAT rail
 * through the level shifter, so the panel can sit in a
 * brownout zombie state and ignore every command while
 * every display_write still returns 0 (SPI is write-only,
 * no readback). That also explains why a kernel reboot
 * did not help -- reboot never removes power, so the panel
 * never gets a clean power-on reset -- while a hard power
 * cycle (batteries out, caps drained) fixed it. On the DK
 * this never bit, most likely because the panel there never
 * actually lost power (stiff DK 3V3 rail back-powering it),
 * so its registers survived and the redraw worked -- the DK
 * "it worked" never really exercised the wake path.
 *
 * Why the forked driver is the fix, not the config. Under the Zephyr
 * v4.4 ssd16xx driver this whole path was a workaround:
 * ssd16xx_controller_init() ran once at boot, and after a power-off the
 * panel's registers were back at defaults while the driver's RAM still
 * believed the FULL profile was active -- ssd16xx_set_profile() returns
 * early when type == data->profile. A plain full refresh therefore did NOT
 * rewrite GDO / border waveform / entry mode. The LUT and temperature ARE
 * reloaded on every activation, so a redraw might still paint, but nothing
 * guaranteed it, so every draw paid for an extra full-frame write whose only
 * job was to make the driver resend registers it should have sent anyway --
 * and, because ssd16xx_write() activates when blanking is off, that write
 * was a refresh in its own right.
 *
 * panel_epd_configure() is that register write, as a call with no side
 * effects: no activation, no cache to be wrong about (the application calls
 * it after every power-up, which is when the hardware needs it), and a
 * bounded wait instead of an unbounded one wherever BUSY is consulted.
 * The extra write is gone, which is ~3.75 kB of SPI per plane per draw
 * at the 1 MHz this bus runs.
 */
static void epd_power_off_budget(int busy_budget_ms)
{
	/* Runtime if, not #if: both paths stay compiled, so flipping a
	 * knob can never hide a build error in the other one. */
	if (EPD_KEEP_POWERED) {
		/* Diagnostic baseline. RST is what gates the HAT's LDO,
		 * so leaving it connected keeps VCC up between draws and
		 * takes the whole power path out of the experiment: no
		 * rail ramping under the first activation, no VCC removed
		 * while the panel is mid-waveform, no half-powered
		 * controller. epd_power_on() still pulses a hardware
		 * reset, so the controller itself starts from a known
		 * state every draw. Costs about 2 mA of HAT quiescent
		 * current, which is the price of a baseline. */
		LOG_INF("power-off skipped (EPD_KEEP_POWERED): HAT stays on, "
			"BUSY reads %d", gpio_pin_get_dt(&busy_gpio));
		return;
	}

	/* Never cut power mid-refresh: wait for BUSY to drop --
	 * bounded, so a stuck BUSY cannot hang the app.
	 * (The old version waited here forever -- a stuck BUSY
	 * hung the MQTT thread.)
	 *
	 * Cutting on a controller that is driving waveforms is not free: it
	 * leaves the boost capacitors charged and the analog front end
	 * latched mid-operation, and a panel left like that can leak current
	 * it never stops leaking. But "wait, and if it never goes idle then
	 * leave the rail on" is a worse failure -- on a battery device that
	 * is a leak with no owner, and BUSY is high at boot routinely (the
	 * driver's init activation) or spuriously (panel unplugged, pad
	 * floating). So the wait is bounded, and the rail always comes off.
	 * Anything that must not be cut mid-waveform aborts its operation
	 * first -- epd_boot_power_off() drives a reset before calling this. */
	if (wait_panel_idle_quiet(busy_budget_ms,
				  "any update still in flight") < 0) {
		LOG_WRN("power off with BUSY still high -- cutting power anyway");
	}
	gpio_pin_configure_dt(&rst_gpio, GPIO_DISCONNECTED);

#if EPD_RELEASE_BUS
	/* "RST disconnected" is NOT "panel powered off" on its own.
	 * Only RST gates the HAT's LDO; CS, DC, SCK and MOSI stay
	 * driven by the MCU and feed the level shifter, which can
	 * back-power the controller through its input ESD diodes --
	 * enough to leave it half alive with registers in a state
	 * nobody configured, which is a good recipe for an
	 * activation that starts and never finishes. Tri-state the
	 * lot: the SPIM's sleep pinctrl state (low-power-enable)
	 * disconnects SCK/MOSI/MISO/CS, DC becomes an input too. */
	int bus = pm_device_action_run(epd_spi, PM_DEVICE_ACTION_SUSPEND);
	int dc = gpio_pin_configure_dt(&dc_gpio, GPIO_DISCONNECTED);

	LOG_INF("bus released on power-off: spim suspend %d, dc disconnect %d",
		bus, dc);
#endif

	/* With RST released and the bus released, a real power-down
	 * leaves BUSY undriven, and whatever pull EPD_BUSY_PULL
	 * configures then holds it low.
	 *
	 * What this CANNOT say is "the HAT is off". A powered, idle SSD1680
	 * drives BUSY low too, so 0 is consistent with both, and it is the
	 * reading to distrust whenever the current does not drop: the
	 * question is what the panel's VCC pin measures, and only a meter
	 * answers it. What a high reading here does say is unambiguous --
	 * something is still driving that pin, so the rail has not fallen,
	 * and the usual suspect is the MCU back-feeding the unpowered panel
	 * through its input ESD diodes from CS/DC/SCK/MOSI (the
	 * EPD_RELEASE_BUS experiment). */
	nap(50, "rails to fall");
	int level = gpio_pin_get_dt(&busy_gpio);

	LOG_INF("RST disconnected: HAT powered off, pin not driven; BUSY now "
		"reads %d (%s)", level,
		level > 0 ? "STILL DRIVEN -- the rail has not fallen"
			  : "low (does not prove the rail is down: an idle "
			    "panel drives it low too)");
}

void epd_power_off(void)
{
	/* After a draw: the update was just verified, so BUSY being low is a
	 * fact we are entitled to wait for, and an update still in flight
	 * earns the long rope before being cut off. */
	epd_power_off_budget(5000);
}

/* What the SoC is driving into the panel connector, read out of PIN_CNF
 * rather than out of what the code intended. Read-only -- it configures
 * nothing, so it is safe to call with a live panel.
 *
 * "Idle current is wrong" has two causes that no amount of reasoning about
 * the driver can tell apart: something on the board or panel leaks, or one of
 * our own pads is driving current into a net. A meter on the pad answers it;
 * this answers it from the log. With the panel unplugged the expected answer
 * is unambiguous -- DIR in, input disconnected or pulled, IN following the
 * pull. Anything else is us.
 */
static void panel_pads_log(const char *when)
{
	static const struct gpio_dt_spec *const pads[] = {
		&rst_gpio, &busy_gpio, &cs_gpio, &dc_gpio,
	};
	static const char *const names[] = { "RST", "BUSY", "CS", "DC" };
	static const char *const pulls[] = { "none", "down", "up", "??" };

	for (size_t i = 0; i < ARRAY_SIZE(pads); i++) {
		const struct gpio_dt_spec *sp = pads[i];
		volatile struct nrf_gpio_regs *r = pad_regs(sp);
		const uint32_t cnf = r->PIN_CNF[sp->pin];
		const uint32_t bit = BIT(sp->pin);

		LOG_INF("pad %-4s P%d.%02d %s: OUT %d IN %d DIR %-3s INPUT %-9s PULL %s (cnf %#x)",
			names[i],
			sp->port == DEVICE_DT_GET(DT_NODELABEL(gpio1)) ? 1 : 2,
			sp->pin, when, (r->OUT & bit) ? 1 : 0,
			(r->IN & bit) ? 1 : 0,
			(cnf & BIT(0)) ? "out" : "in",
			(cnf & BIT(1)) ? "disconn" : "connect",
			pulls[(cnf & PAD_CNF_PULL_MSK) >> 2], cnf);
	}
}

/* Leave the HAT switched off from boot, not from the first draw.
 *
 * RST is the HAT's power switch, and it belongs to the MIPI DBI SPI driver,
 * which configures it to its inactive level at init (drivers/mipi_dbi/
 * mipi_dbi_spi.c: gpio_pin_configure_dt(&config->reset, GPIO_OUTPUT_INACTIVE)).
 * RST is declared active-low, so "inactive" is physical high, which is the
 * LDO enabled. Without this function the board carried the HAT's whole
 * quiescent current from that moment until the first draw called
 * epd_power_off(), to serve a panel with nothing to show. On a device that
 * idles at 36 uA with the radio connected, that was the largest single
 * consumer between boots, paid purely for the privilege of having started up.
 *
 * The forked panel driver deliberately has no opinion about RST for this
 * reason: the rail is gated by a pin the DBI driver already owns and the
 * application already pulses, and a driver that touches it from init is how
 * a 40 uA device ends up refreshing at boot.
 *
 * APPLICATION/90, deliberately after CONFIG_DISPLAY_INIT_PRIORITY (85, also
 * APPLICATION) and after MIPI_DBI's own init: by then every driver that
 * wants these pins has taken them, and nothing that follows can be surprised
 * by the rail disappearing. Whatever the controller was configured with dies
 * with the rail, which is why every draw calls panel_epd_configure() rather
 * than assuming anything survived. Every draw powers the HAT up, pulses a
 * reset and configures the controller from scratch, so a panel switched off
 * here arrives at the next one in exactly the state a cold panel arrives in.
 * This runs on the main thread before main(), which is
 * also the safety argument: draws only start from the app thread after
 * main(), so no update can begin under this and get its power cut.
 *
 * Two failed versions, both mine, both from treating a safety rule as a
 * tunable:
 *
 * 1) Wait 1 s for BUSY, then cut regardless. The driver's init ends with
 *    ssd16xx_update_display() -- a master activation, a real full refresh
 *    (drivers/display/ssd16xx.c) -- so BUSY is legitimately high for seconds
 *    at boot. That budget was not tight, it was guaranteed to lose, and the
 *    rail came off while the controller was driving waveforms on every boot.
 *    Idle went 36 uA -> 150 uA and stayed there through a clean verified
 *    draw: the front end had been left latched mid-operation.
 * 2) Wait 5 s and, if BUSY was still high, LEAVE THE HAT ON. Fixed the latch,
 *    created a worse bug. "Leave it on" is not a fallback on a battery
 *    device, it is a leak with no owner -- and BUSY is high at boot both in
 *    the normal case (the init refresh) and in the fake one (panel unplugged,
 *    pad floating), so the board parked with the LDO enabled and RST actively
 *    driven high. That is consistent with 150 uA surviving even unplugging
 *    the panel, which is the observation that killed this version.
 *
 * So boot does not let BUSY veto anything, and cannot leave the HAT up. It
 * aborts whatever is running with the reset the chip already provides: a
 * master reset returns every register -- POWER_SETTING among them, which is
 * the analog front end -- to its power-on default, and that default is off.
 * Assert RST, hold past the driver's own reset delay, then release the pad:
 * the HAT's pull-down keeps it low, so the rail falls on a controller that is
 * already dark and held in reset rather than on one mid-waveform.
 *
 * (1) above is history now: the forked driver's init refreshes nothing, so a
 * BUSY that is high at boot has no benign cause left -- it is a panel left
 * latched mid-waveform by a rail that came off without a goodbye, or a
 * floating pad. The policy is unchanged either way, and deliberately so: a
 * boot sequence that depends on what the panel is doing is the one that
 * failed twice.
 *
 * The 250 ms BUSY wait inside the power-off below is a check, not a gate: on
 * a quiet panel it proves it was quiet before we cut, and on a busy or
 * floating one it costs 250 ms and we cut anyway. Boot ends HAT-off every
 * time -- that is the property this function exists to guarantee.
 */
static int epd_boot_power_off(void)
{
	int64_t t0 = k_uptime_get();

	LOG_INF("boot: aborting any refresh in flight, then HAT off");

	/* Active-low, so OUTPUT_ACTIVE is asserted: physical low. */
	int rc = gpio_pin_configure_dt(&rst_gpio, GPIO_OUTPUT_ACTIVE);

	if (rc < 0) {
		LOG_WRN("boot: cannot assert RST to abort the init refresh (%d)",
			rc);
	}
	nap(20, "RST asserted: controller reset, front end back to its default");

	epd_power_off_budget(250);

	panel_pads_log("at end of boot");
	LOG_INF("boot: HAT released after %lld ms", k_uptime_get() - t0);
	return 0;
}

SYS_INIT(epd_boot_power_off, APPLICATION, 90);

/* Does BUSY answer to RST at all?
 *
 * Every BUSY reading this file has produced has been read on its own, which
 * is how a pin nobody drives ended up supporting conclusions about waveforms.
 * Causality needs no such trust: an SSD1680 with RESET asserted drives BUSY
 * high, and lets go a few milliseconds after RESET is released. So assert
 * RESET, sample BUSY, release, sample again.
 *
 * Different windows: the panel is powered, sees RESET and its BUSY reaches us
 * -- three wires proven at once, and BUSY becomes worth listening to again.
 * Same windows: one of those three is not there, and no amount of BUSY timing
 * work can ever conclude anything about the panel.
 */
static void rst_busy_causality(void)
{
	const int n = 30;
	int asserted = 0, released = 0, edges = 0, prev = -1;
	int64_t fall_at = -1;

	pad_drive_phys(&rst_gpio, false);  /* RESET asserted, physical low */
	for (int i = 0; i < n; i++) {
		if (pad_read_phys(&busy_gpio) > 0) {
			asserted++;
		}
		k_usleep(1000);
	}

	const int64_t t0 = k_uptime_get();

	pad_drive_phys(&rst_gpio, true);   /* RESET released, physical high */
	for (int i = 0; i < 250; i++) {
		const int v = (pad_read_phys(&busy_gpio) > 0) ? 1 : 0;

		if (v) {
			released++;
		}
		if (prev >= 0 && v != prev) {
			edges++;
		}
		if (prev == 1 && v == 0 && fall_at < 0) {
			fall_at = k_uptime_get() - t0;
		}
		prev = v;
		k_msleep(2);
	}

	LOG_INF("RST/BUSY causality: BUSY high %d/%d while RESET asserted, "
		"%d/250 after release, %d edges, first fall %lld ms after "
		"release", asserted, n, released, edges, fall_at);

	if (asserted >= (3 * n) / 4 && fall_at >= 0) {
		LOG_INF("  -> BUSY follows RESET: the panel is powered, sees "
			"RESET and drives BUSY. These three wires are good.");
	} else if (asserted == released) {
		LOG_WRN("  -> BUSY did not react to RESET at all. Either RESET "
			"never reaches the panel, or BUSY never reaches us, or "
			"the panel has no power. No reading of this pin means "
			"anything until one of those is fixed.");
	} else {
		LOG_WRN("  -> BUSY moved with RESET but not the way a chip in "
			"reset does (high %d/%d asserted, first fall %lld ms): "
			"the pin is responding to something, but not to a "
			"controller coming out of reset", asserted, n, fall_at);
	}
}

void epd_power_on(void)
{
	int64_t t0 = k_uptime_get();

	/* Once, before anything is driven: are these pads even alive?
	 * Every fact this file has ever reported about the panel came
	 * through four GPIO pins, and none of them has been checked
	 * against the pins' own behaviour. */
	static bool pads_tested;

	if (!pads_tested) {
		pads_tested = true;
		if (EPD_HW_PROBES) {
			gpio_pad_selftest();
		}
	}

	if (EPD_RELEASE_BUS) {
		/* Undo epd_power_off() before anything touches the bus.
		 * The DC pin is configured by the mipi_dbi-spi driver at
		 * boot (GPIO_OUTPUT); restore exactly that so its own
		 * gpio_pin_set_dt() calls keep working. -EALREADY means
		 * the SPI driver already considers itself active, which
		 * is the state wanted anyway. */
		int bus = pm_device_action_run(epd_spi,
					       PM_DEVICE_ACTION_RESUME);
		int dc = gpio_pin_configure_dt(&dc_gpio, GPIO_OUTPUT);

		if ((bus < 0 && bus != -EALREADY) || dc < 0) {
			LOG_WRN("bus restore on power-on failed: spim resume "
				"%d, dc %d", bus, dc);
		}
	}

	/* BUSY's termination is a knob, not a decision -- see
	 * EPD_BUSY_PULL. The ssd16xx driver's own init uses a bare
	 * input; the pull-down added last commit may itself be loading
	 * a weak BUSY driver into noise; and a genuinely open-drain
	 * BUSY needs a pull-UP, which would invert every reading we
	 * have taken. busy_pin_scan() settles it, so run it once here,
	 * before RST is touched: with the panel idle, what the three
	 * pulls read is the baseline every refresh reading afterwards
	 * gets compared against. */
	static bool busy_configured;

	if (!busy_configured) {
		int cfg = gpio_pin_configure_dt(&busy_gpio,
						GPIO_INPUT |
						EPD_BUSY_PULL_FLAGS);

		LOG_INF("BUSY pin configured input|pull=%d: %d",
			EPD_BUSY_PULL, cfg);
		if (EPD_HW_PROBES) {
			busy_pin_scan("first power-on, panel idle");
		}
		busy_configured = true;
	}

	/* Before touching RST: if BUSY is high here, the panel never
	 * came down in epd_power_off(). */
	LOG_INF("power-on: BUSY before reset reads %d",
		gpio_pin_get_dt(&busy_gpio));

	gpio_pin_configure_dt(&rst_gpio, GPIO_OUTPUT_INACTIVE);
	/* HAT LDO + level shifter up, panel VCC ramping. Wait
	 * until VCC is actually at 3.3 V before any reset edge:
	 * the regulator + output caps need tens of ms. */
	nap(100, "HAT LDO and level shifter to come up");
	/* Hardware reset pulse -- same as the driver does once at
	 * boot (mipi_dbi_reset: RST low, wait, release). The panel
	 * needs this edge AFTER VCC is stable; on wake it never
	 * got one. gpio_pin_set_dt uses LOGICAL values: RST is
	 * active-low, so 1 = assert reset (physical low),
	 * 0 = release it (physical high).
	 *
	 * The width of this pulse is measured by nap() because a
	 * k_msleep() that returns early would make it microseconds
	 * rather than 20 ms: the panel would then not reset at all
	 * and every later command would be accepted by a controller
	 * that is still booting. */
	struct busy_watch bw;

	/* Start watching BEFORE the edge. The chip drives BUSY high while
	 * RESET is asserted, so a watch that starts after the release --
	 * as this one did -- cannot see the pulse and reported "BUSY never
	 * went high, panel may not be powered" on a panel that then
	 * painted perfectly. A check that cries wolf every draw is worse
	 * than no check, because it trains you to ignore the one that
	 * matters. */
	busy_watch_start(&bw);
	gpio_pin_set_dt(&rst_gpio, 1);
	nap(20, "RST asserted");
	gpio_pin_set_dt(&rst_gpio, 0);
	/* Two samples high to count as the pulse starting (a one-sample
	 * blip is not a boot), and BUSY_STABLE_LOW_MS low to count as
	 * it ending -- the same rule as everywhere else, so a gap
	 * between phases is never mistaken for "booted". */
	int64_t rise = busy_wait_level(&bw, 1, BUSY_POLL_MS, 200);

	if (rise < 0) {
		/* Not fatal, and not proof of anything either: the
		 * authoritative check is wait_refresh_done() after the
		 * activation below. This only says whether the chip was
		 * awake enough to answer its reset. */
		LOG_INF("reset pulsed, BUSY not seen during it (%d/%d samples "
			"high) -- the refresh verification below is the one "
			"that decides", bw.highs, bw.samples);
	} else {
		(void)busy_wait_level(&bw, 0, BUSY_STABLE_LOW_MS, 500);
		busy_log_phases(&bw, "boot pulse after reset");
	}

	/* Once per boot: is the panel, the RESET wire and the BUSY wire even
	 * connected to each other? ~550 ms, so it is a bring-up tool, not a
	 * per-draw cost -- see EPD_HW_PROBES. */
	static bool causality_tested;

	if (!causality_tested) {
		causality_tested = true;
		if (EPD_HW_PROBES) {
			rst_busy_causality();
			/* Back to the idle-high state the driver expects. */
			(void)gpio_pin_configure_dt(&rst_gpio,
						    GPIO_OUTPUT_INACTIVE);
		}
	}

	LOG_INF("RST reconnected (output inactive = high), HAT on, reset "
		"pulsed: power-on took %lld ms measured",
		k_uptime_get() - t0);
}

/* One draw at a time, and this is not ceremony: the app thread and the
 * shell can both want the panel, and two interleaved draws on this device
 * do not produce two pictures -- they produce a power cut in the middle of
 * someone else's waveform and a BUSY watch timing someone else's refresh.
 * The framebuffer belongs to whoever holds this, which is the whole
 * question: fb, shadow and the counters are one shared state machine.
 */
static K_MUTEX_DEFINE(draw_lock);

/*
 * How different fb is from what is on the glass, in percent of framebuffer
 * bytes. Bytes rather than pixels because a byte compare is 3750 loads with
 * no popcount, and because the question being asked is "is this a small
 * change or a big one" -- the answer is the same either way, and the byte
 * answer is the one the VTILED layout makes free.
 */
static unsigned int frame_diff_percent(void)
{
	unsigned int diff = 0;

	for (size_t i = 0; i < sizeof(fb); i++) {
		diff += fb[i] != shadow[i];
	}

	return (unsigned int)((diff * 100U) / sizeof(fb));
}

/* Shell override: -1 decides per frame, otherwise force full or partial.
 * Forced partial is not a toy -- it is how a bench run gets N consecutive
 * partials to look at for ghosting, instead of waiting for the policy to
 * choose one. */
static int forced_mode = -1;

/* Same idea for DEEP_SLEEP_MODE: -1 means "do what the devicetree says".
 * 1 and 0 are bench settings, because "does this panel behave differently
 * after 0x10" is a question you can only answer by flipping it between
 * draws on one battery, not by reflashing per data point. */
static int deep_sleep_override = -1;

static enum panel_epd_mode choose_mode(const struct device *disp)
{
	if (forced_mode >= 0) {
		return forced_mode == PANEL_EPD_PARTIAL ? PANEL_EPD_PARTIAL
							: PANEL_EPD_FULL;
	}

	if (!IS_ENABLED(CONFIG_PANEL_IL3895_PARTIAL) ||
	    !panel_epd_partial_supported(disp)) {
		return PANEL_EPD_FULL;
	}

	/* Nothing verified on the glass: there is nothing to diff against,
	 * and a partial update whose "previous frame" is a guess paints
	 * something plausible and wrong. */
	if (!shadow_valid) {
		return PANEL_EPD_FULL;
	}

	if (partials_since_full >= CONFIG_PANEL_IL3895_MAX_PARTIALS) {
		return PANEL_EPD_FULL;
	}

	if (frame_diff_percent() >
	    CONFIG_PANEL_IL3895_PARTIAL_MAX_DIFF_PERCENT) {
		return PANEL_EPD_FULL;
	}

	return PANEL_EPD_PARTIAL;
}

/*
 * Paint whatever is in fb with one verified refresh, and nothing else.
 *
 * Three calls, in this order, and only the last one can start a waveform:
 * configure (registers, from scratch, because the panel has been without
 * power since anything set them), write_frame (both RAM planes), activate
 * (0x22 + MASTER_ACTIVATION). That separation is the reason the driver was
 * forked: the call that used to stand here asked the upstream driver to
 * resend its profile registers and got, in addition, an unrequested
 * MASTER_ACTIVATION and 11250 bytes of SPI -- every draw, on a device whose
 * whole design is a duty cycle.
 *
 * @prev is the frame on the glass; required for a partial, ignored for a
 * full one. The caller passes the shadow, and only a verified draw may
 * update it.
 *
 * Returns 0 only if the refresh verifiably ran: BUSY rose, held low, and
 * stayed down through a confirmation window. A blind sleep used to stand
 * here, and it could not tell a real refresh from a lost activation --
 * which is how the 1-in-10 failures stayed invisible for a week.
 */
static int panel_draw(const struct device *disp, enum panel_epd_mode mode,
		      const uint8_t *prev)
{
	int64_t t0 = k_uptime_get();
	int err;

	err = panel_epd_configure(disp, mode);
	if (err < 0) {
		LOG_ERR("%s configure failed (%d) -- panel not listening?",
			panel_epd_mode_name(mode), err);
		return err;
	}

	err = panel_epd_write_frame(disp, fb, prev);
	if (err < 0) {
		LOG_ERR("%s frame write failed (%d)",
			panel_epd_mode_name(mode), err);
		return err;
	}

	/* Timing is evidence: every write here returns 0 whatever happened,
	 * because SPI is write-only, and "all writes returned 0" is only
	 * worth anything if the clock says they took the time their bytes
	 * cost. At the 1 MHz this runs at, one plane is ~30 ms of wire. */
	LOG_INF("%s: %zu bytes written in %lld ms", panel_epd_mode_name(mode),
		panel_epd_frame_size(disp) *
		(mode == PANEL_EPD_PARTIAL ? 2 : 1),
		k_uptime_get() - t0);

	struct busy_watch bw;

	/* Started before the activation, not after it. BUSY can rise within
	 * microseconds of MASTER_ACTIVATION, and a watch that begins when the
	 * command has returned can miss the beginning of the very thing it is
	 * here to confirm -- the same lesson epd_power_on() learned about the
	 * reset pulse. */
	busy_watch_start(&bw);

	err = panel_epd_activate(disp);
	if (err < 0) {
		LOG_ERR("%s activation failed (%d)",
			panel_epd_mode_name(mode), err);
		return err;
	}

	if (EPD_BLIND_REFRESH) {
		/* One refresh with BUSY as an observer only: watch the pin
		 * for statistics, act on nothing at all, and let the update
		 * take the time it takes. "ok" here means "the commands went
		 * out and the panel was left alone", NOT "the panel painted"
		 * -- only the glass can answer that one. */
		(void)busy_wait_level(&bw, 0, EPD_BLIND_WAIT_MS,
				      EPD_BLIND_WAIT_MS);
		if (EPD_HW_PROBES) {
			busy_pin_scan("mid blind wait, panel supposedly updating");
		}
		nap(200, "panel to settle after the blind update");
		LOG_INF("blind refresh: waited %d ms after activation without "
			"consulting BUSY; BUSY high in %d/%d samples over "
			"%lld ms", EPD_BLIND_WAIT_MS, bw.highs, bw.samples,
			k_uptime_get() - bw.t0);
		return 0;
	}

	return wait_refresh_done(disp, mode, &bw);
}

/*
 * One draw of whatever is in fb, verified, with retries. A single
 * failed draw is usually transient (reset landed before VCC was
 * stable, a command got corrupted, the rail sagged under the
 * refresh) and a fresh power cycle + reset pulse fixes it -- so
 * retry up to 3 times, repowering between attempts, before
 * giving up. 1/20 per attempt becomes ~1/8000 per draw, if the
 * attempts are independent -- that is why the spacing between
 * attempts is 500 ms, not 100 ms: a failure caused by a radio
 * burst or a rail sag can last a second or more, and retries
 * 100 ms apart all land inside the same bad window.
 * Powers the HAT off before returning, success or failure.
 *
 * The first draw ever also waits 500 ms before powering on:
 * at boot the 3.3 V rail is still ramping (LDO startup, input
 * caps charging through the AAA internal resistance) and the
 * radio is about to do its heaviest work (init/connect) at the
 * same time as the first refresh. The driver's own init already
 * ran milliseconds after power-on -- too early to trust -- so
 * the first draw gives the rail half a second to settle.
 * Later draws skip the wait; the rail is settled by then.
 *
 * Every retry is a FULL refresh. A failed attempt leaves the panel showing
 * something nobody can characterize -- it may have half-painted, or not have
 * painted at all -- and a partial update on top of an unknown frame is how
 * ghosting becomes permanent. So the shadow is dropped on any failure and
 * the next attempt pays full price, which is also the only price at which
 * the panel can be brought back to a known state.
 */
static int draw_with_retry_locked(const struct device *disp)
{
	static bool first_draw = true;

	if (first_draw) {
		first_draw = false;
		nap(500, "first draw, rail to settle");
	}

	for (int attempt = 1; attempt <= 3; attempt++) {
		enum panel_epd_mode mode = attempt == 1 ? choose_mode(disp)
							: PANEL_EPD_FULL;
		const uint8_t *prev = mode == PANEL_EPD_PARTIAL ? shadow
								: NULL;
		unsigned int changed = shadow_valid ? frame_diff_percent()
						    : 100;

		epd_power_on();

		int ret = panel_draw(disp, mode, prev);

		if (ret == 0) {
			draws_full += mode == PANEL_EPD_FULL;
			draws_partial += mode == PANEL_EPD_PARTIAL;
			partials_since_full = mode == PANEL_EPD_PARTIAL ?
				partials_since_full + 1 : 0;

			/* The glass now shows fb, and this is the only place
			 * that gets to say so.
			 *
			 * Blind mode is the one case that may not say it:
			 * with EPD_BLIND_REFRESH nothing verified the update,
			 * so a shadow certified here would be exactly the
			 * thing this file exists to prevent -- a "previous
			 * frame" that lies, and the next partial would paint
			 * against it and look plausible doing so.
			 */
			memcpy(shadow, fb, sizeof(shadow));
			shadow_valid = !EPD_BLIND_REFRESH;

			LOG_INF("draw ok on attempt %d: %s update, %u%% of the "
				"frame changed, %u partials since the last full",
				attempt, panel_epd_mode_name(mode), changed,
				partials_since_full);

			/* Ask the panel to sleep before the rail goes, if it
			 * wants to. It does not replace cutting power -- 40
			 * uA was measured with the rail removed -- it is the
			 * polite version, and the one to measure against the
			 * meter if the rail ever has to stay up
			 * (EPD_KEEP_POWERED), because a controller left
			 * awake on a live rail is the ~110 uA regression
			 * this project already found once.
			 */
			if (deep_sleep_override >= 0 ? deep_sleep_override
						     : panel_epd_wants_deep_sleep(disp)) {
				int ds = panel_epd_deep_sleep(disp);

				if (ds < 0) {
					/* Not a draw failure: the image is
					 * already on the glass and verified,
					 * and the rail is about to come off
					 * anyway. Worth logging, because a
					 * deep sleep that never completes is
					 * how a 0x10 that the controller
					 * ignores looks identical to one that
					 * worked, on a meter. */
					LOG_WRN("deep sleep did not complete "
						"(%d)", ds);
				}
			}

			/* Keep VCC on for a moment after the update is
			 * verifiably over, in both modes and deliberately
			 * unchanged between them: BUSY going low is the end of
			 * the drive phases, not necessarily the end of the
			 * controller's own work, and pulling VCC the instant
			 * BUSY falls is what a panel that "reported ok and
			 * painted nothing" looks like. Same cost per draw in
			 * both modes also means a current comparison measures
			 * the waveform and nothing else. */
			nap(200, "panel to settle after the update");
			epd_power_off();
			return 0;
		}

		/* Whatever is on the glass now, we cannot say what it is.
		 * Better an extra full refresh than a partial against a lie. */
		shadow_valid = false;
		partials_since_full = 0;

		/* A stalled refresh (BUSY high, -ETIMEDOUT) is the one case
		 * worth watching instead of repowering immediately:
		 * cutting power cannot tell "the update needs longer
		 * than we allowed" from "the update is dead", and the
		 * two need opposite fixes. On the first stall only,
		 * leave everything as it is and keep watching the pin
		 * -- if BUSY falls during this window, the panel was
		 * healthy and the old 10 s timeout was the whole
		 * bug. */
		if (ret == -ETIMEDOUT && attempt == 1) {
			busy_trace("stalled refresh, power left on", 30000);
		}
		LOG_WRN("draw attempt %d failed (%d), repowering and retrying",
			attempt, ret);
		epd_power_off();
		nap(500, "spacing between attempts");
	}
	LOG_ERR("draw failed after 3 attempts");
	return -EIO;
}

static int draw_with_retry(const struct device *disp)
{
	int ret;

	k_mutex_lock(&draw_lock, K_FOREVER);
	ret = draw_with_retry_locked(disp);
	k_mutex_unlock(&draw_lock);

	return ret;
}

/* --- what the policy layer decided, for the shell ---------------------
 *
 * These are accessors rather than globals because the two things worth
 * reading are invariants (shadow_valid) and the two things worth setting
 * change what the next draw does (forced_mode, deep_sleep_override). Going
 * through functions keeps the invariant in one file: nothing outside can
 * make a partial update believe there is a frame on the glass.
 */
void epd_policy_get(struct epd_policy_stats *s)
{
	s->shadow_valid = shadow_valid;
	s->partials_since_full = partials_since_full;
	s->draws_full = draws_full;
	s->draws_partial = draws_partial;
	s->forced_mode = forced_mode;
	s->deep_sleep_override = deep_sleep_override;
}

void epd_policy_set_forced_mode(int mode)
{
	forced_mode = mode;
	LOG_INF("refresh mode %s", mode < 0 ? "auto" :
		panel_epd_mode_name((enum panel_epd_mode)mode));
}

void epd_policy_invalidate(void)
{
	/* Not just the flag: zeroing the shadow means a partial that somehow
	 * happens later compares against all-white rather than against
	 * whatever the last verified frame was, which is wrong in a way that
	 * would be visible on the glass instead of silently plausible.
	 */
	memset(shadow, 0xff, sizeof(shadow));
	shadow_valid = false;
	partials_since_full = 0;
	LOG_INF("shadow dropped: next draw is a full refresh");
}

void epd_policy_set_deep_sleep(int on)
{
	deep_sleep_override = on;
}

int epd_policy_repaint(void)
{
	const struct device *disp = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

	return draw_with_retry(disp);
}

/*
 * Draw an arbitrary string from an MQTT payload, centered and as
 * big as the panel will take.
 *
 * This is the one the MQTT app calls. It used to be a single
 * unverified attempt: power on, full-refresh clear, then the
 * text as a PARTIAL write with blind 10 ms sleeps and no BUSY
 * check anywhere -- so a lost activation was invisible (all
 * writes return 0) and the text itself was drawn with the short
 * partial waveform regardless of what was on the glass, which
 * ghosts. It now renders the text into the framebuffer and paints
 * it with ONE verified refresh, retried up to 3 times with a fresh
 * power cycle + reset pulse between attempts.
 *
 * Whether that refresh is full or partial is draw_with_retry()'s call, and
 * the rule that makes a partial safe here is the one the old code lacked:
 * the shadow has to be verified-painted and the change has to be small. A
 * text payload that replaces a dashboard changes most of the frame and so
 * takes the full waveform anyway; the partial path is for the second and
 * third payload of a series, where the digits are what moved.
 *
 * The separate all-white clear is gone: a full refresh already rewrites
 * every pixel, so there is nothing for a clear to wipe.
 *
 * Returns 0 if the text is on the screen, -EIO/-ETIMEDOUT
 * after 3 failed attempts (the log says which one: "refresh
 * never started" = panel not listening, "refresh stuck" =
 * brownout mid-refresh). The HAT is powered off on return
 * either way.
 */
int draw_text_basic(const char *s)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	/*
	 * Scale 6: the glyph cell is 6*scale = 36 px wide, so
	 * a 7-char string fills 252 of the 256 px panel.  That
	 * is what "big centered string" looks like on this
	 * panel.  The old code used scale 3 -- unreadable from
	 * across the room and far smaller than intended.
	 *
	 * Anything longer than 7 characters shrinks instead of
	 * overflowing: a fixed scale 6 put the left edge at a
	 * negative x for a long payload, and draw_char does not
	 * clip, so with a VTILED buffer that corrupted the row
	 * below instead of just falling off the panel.
	 */
	int scale = fit_scale(s, 6, 1);

	memset(fb, 0xff, sizeof(fb)); /* all white */
	text_centered(EPD_WIDTH / 2, (EPD_HEIGHT - 8 * scale) / 2, s, scale);
	return draw_with_retry(display);
}

/* The divider and the progress bar both span these columns, inclusive,
 * so the panel has one content width rather than two that happen to
 * agree today.
 */
#define CONTENT_X0 6
#define CONTENT_X1 (EPD_WIDTH - 7)

/*
 * The progress bar, BAR_H rows thick, spanning x0..x1 inclusive at row
 * y: a one pixel outline with the earned part of the inside painted
 * solid. Four rows is the smallest thickness that reads as a bar rather
 * than a stray line -- one for the outline, two to fill, one more for
 * the outline -- and at five and up it starts competing with the digits
 * it stands in for.
 *
 * @p shown out of @p target. Both are bounded by the parser, but the
 * ratio is computed in 64 bits anyway: inner * target overflows 32 bits
 * as soon as the target is a few million, and a bar that saturates
 * silently is a bar that lies.
 */
#define BAR_H 4

static void progress_bar(int x0, int x1, int y, long shown, long target)
{
	int inner = x1 - x0 - 1; /* columns the fill can occupy */
	int64_t fill;

	if (target <= 0) {
		return; /* no goal to measure against, see dashboard.h */
	}

	if (shown <= 0) {
		fill = 0;
	} else if (shown >= target) {
		fill = inner; /* the wheel has passed the goal */
	} else {
		/* Round to nearest, and never let a cat that has run
		 * read as a bar that has not: one column minimum. */
		fill = ((int64_t)inner * shown + target / 2) / target;
		if (fill == 0) {
			fill = 1;
		}
	}

	fill_rect(x0, y, x1, y + BAR_H - 1, false);          /* clear */
	fill_rect(x0, y, x1, y, true);                       /* top edge */
	fill_rect(x0, y + BAR_H - 1, x1, y + BAR_H - 1, true); /* bottom */
	fill_rect(x0, y, x0, y + BAR_H - 1, true);           /* left cap */
	fill_rect(x1, y, x1, y + BAR_H - 1, true);           /* right cap */

	if (fill > 0) {
		fill_rect(x0 + 1, y + 1, x0 + (int)fill, y + BAR_H - 2, true);
	}
}

/*
 * Dashboard, stacked and centred. With both cats present and a reward
 * target of 300 (so the headline reads "12/300" at scale 6):
 *
 *   y  0.. 41   12/300         steps / target, scale 6 (the headline)
 *   y 44.. 47   [===       ]   progress toward the target, BAR_H rows
 *   y 51.. 78   5.322 kg       weight, scale 4          (desc 79..82)
 *   y 84        ---------      divider
 *   y  87..100  Rosy   4.312 kg    3200   \ scale 2, weight and
 *   y104..117   Chucky 5.123 kg    4100   / steps in columns
 *   (descenders 101..102 and 118..119)
 *
 * Without a target there is no bar, the headline goes back to scale 7
 * (rows 0..48) and everything under the gap stays exactly where it is.
 *
 * Steps is the largest because it is what the wheel measures and it
 * changes constantly; the bar under it is the same number as a shape,
 * so the state of the wheel reads from across the room without anyone
 * having to parse digits. The weight sits under that as the other half
 * of the reading, and the cats share the bottom band in the small font,
 * right-aligned in two columns so the numbers line up. "kg" labels the
 * weights, so no captions are needed and every pixel of height can go
 * to the digits.
 *
 * The rows are laid out from the bottom up -- cat rows, divider,
 * weight, bar -- so the block that reads as furniture stays put and the
 * headline gets whatever height is left over. Deriving the weight's row
 * from the headline's scale instead made the whole stack creep up the
 * panel every time the headline shrank a scale.
 *
 * Lines are stepped for the 7 body rows of the font, and the descender
 * row drops into the gap under each line. The one line that could not
 * spare those rows is the headline, which is a step count and a slash:
 * digits, "/" and the "--" placeholder have no descenders, so nothing
 * reaches for the rows above the bar. Give that line letters and it
 * will need more room.
 *
 * Without the cats the two numbers and the bar take the whole panel,
 * and the scales are picked to fill it; the steps scale also shrinks if
 * the number is too wide for the panel.
 */
int draw_dashboard(const struct dashboard_data *d)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	const int cat_scale = 2;
	char steps_s[24], target_s[24], ph_s[24], weight_s[24];
	const char *steps_txt, *weight_txt, *steps_wide;
	int steps_scale, weight_scale;
	int y_steps, y_weight, y_bar, y_rule;
	int cx = EPD_WIDTH / 2;

	if (d->show_target) {
		snprintf(steps_s, sizeof(steps_s), "%ld/%ld", (long)d->steps,
			 (long)d->reward_val);
		/* The widest this line can ever read: steps is not
		 * expected past the target, so both halves at the
		 * target is the longest reading of the day. */
		snprintf(target_s, sizeof(target_s), "%ld/%ld",
			 (long)d->reward_val, (long)d->reward_val);
	} else {
		snprintf(steps_s, sizeof(steps_s), "%ld", (long)d->steps);
	}

	dashboard_fmt_weight(weight_s, sizeof(weight_s), d->weight_g);

	/* A field no payload has ever carried shows as a placeholder.
	 * A missing count keeps the denominator: "nothing so far, out
	 * of 300" is worth saying, and it is what the panel reads on a
	 * cold start before the wheel has turned. */
	if (d->has_steps) {
		steps_txt = steps_s;
	} else if (d->show_target) {
		snprintf(ph_s, sizeof(ph_s), "--/%ld", (long)d->reward_val);
		steps_txt = ph_s;
	} else {
		steps_txt = "--";
	}
	weight_txt = d->has_weight ? weight_s : "-- kg";

	/* Sized for that widest reading rather than the current one, so
	 * the digits do not change size mid-day: 99/300 and 100/300
	 * differ by a column, and a headline that resizes on every
	 * payload never settles. The current reading is measured too,
	 * for the case where it does arrive past the target. */
	steps_wide = steps_txt;
	if (d->show_target && strlen(target_s) > strlen(steps_txt)) {
		steps_wide = target_s;
	}

	if (d->show_cats) {
		weight_scale = fit_scale(weight_txt, 4, 2);

		/* Bottom up: the cat rows end on the panel's last row,
		 * then the divider above them, the weight above that,
		 * the bar above that. Below the divider sit two blank
		 * rows, a row of glyphs, three blank rows, another row
		 * of glyphs and its descender: 2 + 7c + 3 + 7c + c, or
		 * 5 + 15c rows. */
		y_rule = EPD_HEIGHT - 1 - (5 + 15 * cat_scale);
		y_weight = y_rule - 5 - 7 * weight_scale;
		y_bar = y_weight - 3 - BAR_H;

		/* The headline gets what is left and no more than scale
		 * 7 however much that is: two rows clear of whatever
		 * sits under it, which is the bar when there is one and
		 * the weight when there is not. Leaving the bar's four
		 * rows reserved with no bar to draw cost the headline a
		 * scale and left a hole in the middle of the panel. */
		int room = (d->show_target ? y_bar : y_weight) - 2;
		int head_max = room / 7;

		if (head_max > 7) {
			head_max = 7;
		}
		if (head_max < 3) {
			head_max = 3;
		}

		steps_scale = fit_scale(steps_wide, head_max, 3);
		y_steps = 0;
	} else {
		/* No cats: the two numbers, and the bar when there is
		 * one, take the whole panel as one centred block. The
		 * bar sits closer to the headline than to the weight,
		 * because it is the headline's shape. */
		int above = d->show_target ? 2 : 8;
		int below = d->show_target ? BAR_H + 3 : 0;

		/* Floor 3, not 4: the headline is two counts and a slash,
		 * and parse_num() caps a count at nine digits, so the
		 * widest it can be asked for is "999999999/999999999".
		 * Past fifteen characters the line clips at the panel
		 * edge -- text_clip bounds every glyph, so that is a
		 * truncated number rather than corrupted memory, and a
		 * wheel with a fifteen character target is not a thing
		 * this panel is going to see. */
		steps_scale = fit_scale(steps_wide, 9, 3);
		weight_scale = fit_scale(weight_txt, 5, 3);

		y_steps = (EPD_HEIGHT - (7 * steps_scale + above + below +
					 7 * weight_scale)) / 2;
		y_bar = y_steps + 7 * steps_scale + above;
		y_weight = y_bar + below;
	}

	memset(fb, 0xff, sizeof(fb)); /* all white */

	text_centered(cx, y_steps, steps_txt, steps_scale);
	text_centered(cx, y_weight, weight_txt, weight_scale);

	if (d->show_target) {
		/* The same span as the divider, so the panel has one
		 * content width. No count yet means an empty track: the
		 * goal is known, the run is not. */
		progress_bar(6, EPD_WIDTH - 7, y_bar,
			     d->has_steps ? d->steps : 0, d->reward_val);
	}

	/* The cat rows themselves. A row is drawn only once that cat's
	 * numbers are both known, and the rows stack from the top so one
	 * missing collar does not leave a hole in the middle of the
	 * panel. Where the block sits is computed above, with the rest of
	 * the vertical layout. */
	if (d->show_cats) {
		/* Columns: names flush left, weights right-aligned at
		 * x=182, steps flush right. "Chucky" is the longest
		 * name and its last pixel is x=71, the widest weight
		 * "99.999 kg" is 9 glyphs and starts at x=76, and
		 * 5-digit steps start at x=195, so no column can reach
		 * its neighbour.
		 */
		const int label_x = 2;
		const int weight_rx = 182;
		const int steps_rx = EPD_WIDTH - 3;
		/* Rows are laid out on a 7-row stride with the glyph's
		 * 8th (descender) row falling into the gap below it.
		 * Three rows under the rule, not four, so the lower
		 * cat row's descenders -- the tail of "y" in Chucky, the
		 * bowl of "g" in kg -- end on y=119, the panel's last
		 * row, instead of running off it.
		 */
		int y = y_rule + 3;
		char buf[24];
		int i;

		for (int x = CONTENT_X0; x <= CONTENT_X1; x++) {
			set_px(x, y_rule, true);
		}

		for (i = 0; i < 2; i++) {
			const bool shown = i == 0 ? d->rosy_seen : d->chucky_seen;
			const char *name = i == 0 ? "Rosy" : "Chucky";
			long grams = i == 0 ? d->rosy_avg_weight_g
					     : d->chucky_avg_weight_g;
			long steps = i == 0 ? d->rosy_steps : d->chucky_steps;

			if (!shown) {
				continue;
			}

			text_clip(label_x, y, name, cat_scale);
			dashboard_fmt_weight(buf, sizeof(buf), grams);
			text_right(weight_rx, y, buf, cat_scale);
			snprintf(buf, sizeof(buf), "%ld", steps);
			text_right(steps_rx, y, buf, cat_scale);

			y += 7 * cat_scale + 3;
		}
	}

	return draw_with_retry(display);
}
