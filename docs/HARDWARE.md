# Hardware

Catwheel display: an nRF54L15 driving a monochrome e-paper panel (SSD1680
controller), on 3×AAA through a single **TPS7A0533PDBZR** LDO that powers both
the MCU and the panel HAT, on OpenThread, drawing Home Assistant MQTT payloads.

The authoritative source for every connection below is
[`app/app.overlay`](../app/app.overlay), which overrides the pin assignment
that the build's board target brings in. Where this page and the overlay
disagree, the overlay is right and this page is a bug.

![The whole device: cells, the one LDO, the module, the HAT, the panel, and where Home Assistant sits](schematics/system.svg)

*The whole device on one page — three cells, the single TPS7A0533PDBZR, the
module, the HAT, the panel, and where Home Assistant sits. The ASCII map
below carries the same wiring in plain text, with the module pin numbers.*

```
 3x AAA ──► LDO (TPS7A0533PDBZR, EN driven high) ──► 3V3 ──┬──► ME54BS01 VCC (pin 14)
                                                           └──► HAT VCC ──► Q31/Q32 (HAT) ──► HAT LDO ──► panel VCC
                                                                                  ▲
                                                           RST P1.12 ─────────────┘


 ME54BS01 (nRF54L15)          SPIM22 @ 1 MHz                    SSD1680 panel
 ──────────────────                                            ───────────────
 P1.11  SCK    ─────────────────────────────────────────────►    SCK
 P1.06  MOSI   ─────────────────────────────────────────────►    SDI
 P1.07  MISO   ── ── not wired ── ── ── ── ── ── ── ── ── ──     (n/c)
 P2.10  CS     ─────────────────────────────────────────────►    CS
 P1.09  DC     ─────────────────────────────────────────────►    DC
 P1.12  RST    ─────────────────────────────────────────────►    RES    (also HAT LDO enable)
 P2.06  BUSY   ◄─────────────────────────────────────────────    BUSY
                                                             
 P1.04  TX     ──► console, uart20, 115200
 P1.05  RX     ◄── console, uart20, 115200
 
 2.4 GHz       802.15.4 / OpenThread MTD sleepy end device (no GPIO)
 SWD           module pins 25/26
```

## Schematics

Four drawings in [`docs/schematics/`](schematics/). None of them is a
redrawn datasheet page: every pin, level and number in them comes from
`app/app.overlay` or from the bench log. `system.svg` is embedded under the
heading above; the other three are embedded at the head of the section each
one documents. This is the index.

| Drawing | What it shows | Where it is embedded |
|---|---|---|
| [`system.svg`](schematics/system.svg) | the whole device — cells, the one LDO, the module, the HAT, the panel, and where Home Assistant sits | under the heading above |
| [`panel-interface.svg`](schematics/panel-interface.svg) | every wire with its pin, its level and its direction, including the pad that is declared and never wired | [Signals](#signals) |
| [`power.svg`](schematics/power.svg) | the rail tree, RST as the HAT's power switch (Q31/Q32 live on the HAT), and the back-feed path | [Power](#power) |
| [`draw-cost.svg`](schematics/draw-cost.svg) | what one draw costs, segment by segment, measured | [Refresh](#refresh-what-a-draw-actually-costs) |

They are plain SVG, so a change to one is a readable diff.

## Signals

The drawing below is the table's information as a picture: every wire, its
pin, its level and its direction — including MISO, which the pinctrl group
declares and no trace carries. Read it together with the table: the picture
shows what is connected, the table says which overlay node owns each pad.

![Every wire pin-to-pin with its level and direction](schematics/panel-interface.svg)

| nRF54L15 | Function | Direction | Node in the overlay | Notes |
|---|---|---|---|---|
| `P1.11` | SPI SCK | MCU → panel | `spi22_epd_default` (`SPIM_SCK`) | 1 MHz, from `mipi-max-frequency` |
| `P1.06` | SPI MOSI | MCU → panel | `spi22_epd_default` (`SPIM_MOSI`) | **The panel's only data path.** A cold joint here produces a silent panel and perfectly healthy-looking firmware |
| `P1.07` | SPI MISO | — | `spi22_epd_default` (`SPIM_MISO`) | **Not wired.** The panel has no MISO. The pad is configured because the pinctrl group declares it; nothing drives it |
| `P2.10` | SPI CS | MCU → panel | `spi22` `cs-gpios`, active low | |
| `P1.09` | DC | MCU → panel | `dbi` `dc-gpios`, active high | Command/data select |
| `P1.12` | RST | MCU → panel | `dbi` `reset-gpios`, **active low** | Also the HAT's power switch — see below |
| `P2.06` | BUSY | panel → MCU | `epd` `busy-gpios`, active high | **The only signal coming back from the panel.** Read it; there is no other feedback |
| `P1.04` | UART TX | MCU → | `uart20` (console, 115200) | DK-assigned pin |
| `P1.05` | UART RX | → MCU | `uart20` (console, 115200) | DK-assigned pin, pull-up |
| — | 802.15.4 radio | | | OpenThread MTD sleepy end device; no GPIO |

Module pin numbers, where the datasheet is unambiguous: `14` = VCC (supply
*input*, 1.8–3.6 V), `20` = NRESET, `18`/`19` = `P2.06`/`P2.07`, `25`/`26` =
SWD. The `P1.02`–`P1.14` group is the contiguous row at module pins 2–12.
Confirm against the [ME54BS01 datasheet](https://store.minewsemi.com/wp-content/uploads/2025/02/ME54BS01-nRF54L15_Datasheet_K_EN.pdf)
before probing or cutting anything: **the nRF pin names above are the
authoritative ones**, because they are what the overlay compiles.

### The panel

The overlay declares `compatible = "catwheel,il3895"` with `width = <250>`,
`height = <122>`. The geometry is the vendor's; the compatible string is ours,
and both matter:

- **The panel is the [Waveshare 2.13inch e-Paper HAT](https://www.waveshare.com/2.13inch-e-paper-hat.htm)**
  — 250 × 122, IL3895 controller. It used to claim
  `compatible = "gooddisplay,gdey0213b74", "solomon,ssd1680"`.
  `GDEY0213B74` in that string is a **212 × 104** Good Display part, and
  Waveshare's 2.13" family ships in both sizes, so searching for that string
  buys the wrong panel. What the code actually uses is `width`/`height` (the
  driver's RAM/window setup and the app's framebuffer both read them) plus the
  SSD1680-class waveforms; the SSD1680 and IL3895 command sets are close
  enough that this has always worked, which is why the wrong string has never
  bitten.
- **The node no longer binds `zephyr/drivers/display/ssd16xx.c`.** It binds
  [`app/drivers/display/panel_il3895.c`](../app/drivers/display/panel_il3895.c),
  a fork of that driver, and `CONFIG_SSD16XX=n`. Two drivers on one SPI node
  would be worse than either, so the compatible is ours; see
  [Refresh](#refresh-what-a-draw-actually-costs) for what the fork changed and
  why a comparison with upstream is a `git revert`, not a Kconfig flip.
- **`width` is the source axis and it has to be 250.** It was 256 because the
  SSD1680 drives up to 296 sources, so the driver's out-of-range check let it
  through and nothing complained -- but columns 250..255 are beyond the glass.
  The right-aligned fields (headline, cat weights, steps) were drawing off
  the right edge of the panel, invisibly: every write returned 0 and no log
  line can show a pixel that does not exist. If you re-widen it, the host
  `sweep.py` is what catches it -- it read the panel back as text and saw
  `100/300` arriving as `00/300`.
- `height` 122 is not a multiple of 8. `EPD_HEIGHT` rounds it down to 120 and
  the driver leaves the two unused gates alone, so the framebuffer is
  250 × 120 = 3750 bytes. A non-multiple-of-8 width is
  fine -- `ssd16xx_clear_cntlr_mem()` writes exactly `width` bytes per page --
  but it *is* a trap for anything that dumps the framebuffer as a PBM, where
  rows are padded to a byte boundary.

## Refresh: what a draw actually costs

The chart below is measured, not modelled: every segment comes from the
2026-12-09 bench log, and the two bars are one draw each in the two modes
the policy further down chooses between. The fixed parts — the 322 ms
power-on and the 1159 ms BUSY confirmation — are the same in both, which is
the point of the chart.

![What one draw costs, segment by segment, measured](schematics/draw-cost.svg)

Two modes, chosen per draw by [`app/src/display.c`](../app/src/display.c):

| | what goes to the panel | waveform |
|---|---|---|
| **full** | 3750 B to the B/W plane (0x24) | 2279 ms measured, one phase — drives every pixel through both extremes |
| **partial** | 3750 B of the previous frame to the RED plane (0x26) + 3750 B of the new one to B/W | 595 ms measured, one phase — diffs the two planes |

The reason both planes go on a partial, and the reason there is a 3750-byte
`shadow[]` in the application at all: **the panel keeps neither.** RST is the
HAT's power switch, so VCC comes off between draws and both RAM planes die
with it. A controller with no memory of the current image cannot diff against
it, so the frame that is on the glass is kept in the one memory that survives
and resent every time. A partial update therefore saves the *waveform*, which
is ~90 % of a draw's energy, and pays for it in ~3750 extra bytes of SPI,
which is not.

The invariant that makes `shadow[]` safe: it is written only after
`wait_refresh_done()` has seen BUSY rise, hold low, and stay down through a
confirmation window, and it is dropped on any failure. A shadow that lies
produces a plausible, ghosted picture with a log line saying success -- the
one failure mode this file has been fighting all week.

Policy, in `choose_mode()`: full if there is no verified shadow, if
`partials_since_full` has reached `CONFIG_PANEL_IL3895_MAX_PARTIALS` (default
20 — short waveforms leave charge in the crystal and ghosts accumulate), or if
more than `CONFIG_PANEL_IL3895_PARTIAL_MAX_DIFF_PERCENT` (default 40) of the
framebuffer bytes changed. Every retry is a full refresh, because a failed
attempt leaves the panel showing something nobody can characterize.

The driver is a command sequencer and nothing more:
`panel_epd_configure()` → `panel_epd_write_frame()` → `panel_epd_activate()`,
then the *application* watches BUSY and decides whether the refresh happened.
Three things from `ssd16xx.c` are deliberately not in it:

1. `ssd16xx_write()` calls `ssd16xx_update_display()` whenever "blanking"
   happens to be off, so a function named *write* could start a 2.3 s
   waveform. The application was calling `display_write()` purely to make the
   driver resend its profile registers after a power cycle, and paying for an
   unrequested refresh plus 11250 bytes of SPI on every draw.
2. `ssd16xx_set_profile()` returns early when the requested profile matches
   its cache — a cache that survives the panel losing power. So after a rail
   cycle the driver believed the registers were loaded while the controller
   had none of them. There is no cache in the fork; the application
   reconfigures after every power-up, because that is what the hardware needs.
3. `ssd16xx_write_cmd()` waits for BUSY with `while (pin > 0) k_msleep(10)` —
   no bound. Every wait in the fork is bounded, and the timeout is a verdict
   the caller acts on, not a hang.

The command layer itself is upstream's, transcribed: same `DRIVER_OUTPUT_CONTROL`
arithmetic, same RAM window and pointer values (`0x44/0x45/0x4E/0x4F`, pages
descending, gate 0..249), same `ENTRY_MODE` 0x06, same `DISPLAY_UPDATE_CONTROL_2`
bit formula — verified against `ssd16xx.c` byte for byte, because a byte
stream that is merely *plausible* is how this panel spent a week painting
nothing while every call returned 0.

Waveforms come from the controller's OTP in both modes, as they always did —
the `full {}` / `partial {}` children in the overlay carry only the border
waveform. `display-mode` (the low bits of 0x22) and `update-ctrl1` (0x21,
which upstream never writes) are per-profile overrides for the day a partial
reports success and paints nothing.

## Power

The panel is *not* always powered, and RST is the switch. The rail tree
below is the whole power story as a picture: the cells, the one LDO on this
board, the switching done by the HAT's own transistors, and the one path
that keeps an "off" panel from being fully off — back-feed through the
level shifter's ESD diodes. The rest of this section is the argument for
each of those.

![The rail tree, RST as the HAT's power switch, and the back-feed path](schematics/power.svg)

One LDO for the whole board. The TPS7A0533PDBZR's 3V3 rail powers both the
MCU **and** the HAT; the panel's own VCC comes from the HAT's LDO downstream
of the RST-gated switch, which is why cutting the rail costs the MCU nothing.

```
3xAAA -> TPS7A0533PDBZR -> 3V3 ─┬-> module VCC      (MCU always on this rail)
                                └-> HAT input -> HAT's Q31/Q32 -> HAT LDO -> panel VCC
                                                  RST (P1.12) drives Q32's base:
                                                  driven high = HAT powered,
                                                  low or floating = HAT off
```

Releasing `P1.12` (the pin goes high-impedance) turns the HAT's switch off,
which drops its LDO and its level shifter. That is the difference between
roughly 0 µA and roughly 2 mA with the radio asleep, and `epd_power_off()`
does exactly that.

**Q31 and Q32 are on the HAT, not on this board.** There is no load switch on
this board at all. The vendor schematic for the 2.13inch e-Paper HAT (V2.2)
wires `EPD_RST` through a 1 k base resistor into `Q32` (S8050); `Q32`'s
collector pulls `VCC_EN`, which drives the gate of `Q31` (AO3401, P-channel)
between the input rail and `VCC_INT`, the HAT's switched panel rail. RST high
(released — RES# is active low) powers the HAT; RST low or floating powers it
off. So the switch is real and the mechanism above was right, and what was
wrong was the location: the pair belongs to the HAT, and this board only ever
drove its base.

**One consequence worth a scope.** The same edge that resets the panel turns
`Q32` off, so `VCC_INT` droops for as long as RST is asserted: the ~20 ms
reset pulse in `epd_power_on()` is, briefly, a power cut too. Either the HAT's
caps hold that rail up through the pulse or the panel's boot never drives
BUSY, and the log cannot tell which — BUSY has never been seen during the
pulse (0/21 samples high, in every log so far). A scope on `VCC_INT` would,
and it is the one place where the vendor schematic and the firmware's
assumptions could still disagree.

Consequences worth remembering:

- **A low RST does not mean "panel idle". It means "panel unpowered".** BUSY
  read in that state is a signal measured through a level shifter with no
  supply — it is not data.
- **Never drop the rail while the controller is driving waveforms.** Cut it
  mid-activation and the analog front end can latch with its boost capacitors
  charged, and the panel then leaks current that no amount of later software
  can take back down. To stop an in-flight refresh, pulse RST first: a master
  reset returns `POWER_SETTING` — the front end — to its power-on default,
  which is off. `epd_boot_power_off()` does exactly that.
- **The TPS7A0533PDBZR has an internal pulldown on EN.** Unlike the 3-pin MCP1702 it
  replaces, a floating EN means off or marginal. It also has an output
  capacitance floor (0.47 µF *effective*, after DC-bias derating) and a
  foldback current limit.
- Between draws the MCU still drives DC/SCK/MOSI/CS into an unpowered level
  shifter, which can back-feed the panel through its input ESD diodes. If a
  "powered off" panel still reads BUSY high, that is the first suspect
  (`EPD_RELEASE_BUS` in `display.c` tri-states the whole bus to test it).

## Two hazards this board has already been bitten by

**1. The build target is a DK, the hardware is a module.**
The firmware builds `nrf54l15dk/nrf54l15/cpuapp` while running on a Minew
ME54BS01, so the DK's entire devicetree compiles in — including its
`uart20_default`, which routes UART RTS to `P1.06` and CTS to `P1.07`. Those
are the panel's MOSI and MISO. `PIN_CNF` is one register per pin, so the last
driver to apply its pinctrl state owns the pad — and the console does so
repeatedly at runtime, because `low_power.c` suspends
`DT_CHOSEN(zephyr_console)` when OpenThread reaches CHILD. Result: every
`display_write()` returned 0 (the SPIM's EasyDMA happily drains its FIFO into
pads it no longer holds) while the panel sat unaddressed. The overlay gives
`uart20` its own `uart20_epd_default`/`uart20_epd_sleep` with TX and RX only,
and disables the DK's `button0-3` (one sits on `P1.09`, the panel's DC) and
`led0-3`. **Do not re-enable flow control, buttons or LEDs on this target
without re-checking this page.**

**2. A write returning 0 proves nothing.** It means the MCU's FIFO
drained. All bytes go out one pad, there is no readback, and the panel has no
interrupt line other than BUSY. Timing is the only cheap truth: 3750 bytes
over a 1 MHz SPI is ~30 ms of wire time, so a `panel_epd_write_frame()` that
returns in no time at all did not move the frame -- which is why the draw
path logs the byte count and the elapsed time together, and why
`wait_refresh_done()` refuses an update that "finished" in less time than a
waveform takes.

## Low power: how 40 µA is reached

Idle current is dominated by three switches, all in software:

| What | Where | Cost of missing it |
|---|---|---|
| Console UART suspended | `low_power.c` | the UARTE and its pads stay powered |
| Unused RAM sections powered down | `power_down_unused_ram()` | a fixed step of ~100 µA — it is layout-based (everything above `_image_ram_end`, `nrf/lib/ram_pwrdn.c`), so it is a binary, not a gradient |
| HAT rail off (RST released) | `epd_power_off()` | ~2 mA, continuously |

All three must be entered, and the first two happen on the OpenThread CHILD
transition. `low_power_enable()` therefore *reads the role* as well as
registering the callback: the callback is an edge, an edge missed while
`main()` is delayed is never re-sent, and the board then sits at ~150 µA for
the rest of its life with the panel looking innocent — which is exactly what
it was.

## Known numbers

| | |
|---|---|
| Idle, connected | ~40 µA |
| Panel full-refresh waveform (BUSY high) | 2279 ms measured, one high phase |
| Panel partial-refresh waveform (BUSY high) | **595 ms measured, one high phase** (2026-12-09) — 3.8× shorter than a full |
| SPI bytes per draw | 3750 full, 7500 partial (was ~18750, including the 11250-byte profile-forcing write the fork deleted) — **33 ms and 63 ms** on the wire at 1 MHz |
| `panel_epd_write_frame()` of one plane | 33 ms of wire at 1 MHz, measured |
| Awake time per draw | **3793 ms full, 2139 ms partial** — 322 ms power-on + SPI + waveform + a fixed 1159 ms BUSY confirmation window |
| Frame diff of a real update | 2–29 % over a day of payloads. Nothing crosses the 40 % threshold, so the periodic full comes from `MAX_PARTIALS`, not from the size of the change |
| Designed refresh rate | ≤100 updates/day |
| Estimated drain at 100 draws/day | ~3 mAh/day → ~1.1–1.3 years on 3×AAA |

Roughly 90 % of a *full* draw's energy is its waveform. A partial changes
that arithmetic, and now that both are measured it is worth saying so: 595 ms
of waveform against 322 ms of power-on and a fixed 1159 ms of BUSY
confirmation. On a partial the two fixed parts are the majority of the awake
time, so the thing left to optimize is the confirmation window, not the
waveform. The SPI clock stays a rounding error either way — 4 MHz would take
a partial's 63 ms to about 16 ms, under 1 % of the draw.

The one figure the model still lacks is the ~20–25 mA a refresh draws from
the boost stage, which is an assumption, not a measurement. It is the
controller generating ±20 V, and it is worth ten seconds on a PPK to replace.

## Bench commands

`CONFIG_PANEL_IL3895_SHELL=y`, so `panel` is a shell command:

| | |
|---|---|
| `panel status` | geometry, policy, counters, the last activation's ctrl2 byte |
| `panel full` / `panel partial` | force that mode and repaint — two presses, two waveforms, for the meter |
| `panel auto` | hand the decision back to `choose_mode()` |
| `panel redraw` | repaint in whatever mode is currently selected |
| `panel invalidate` | drop the shadow, so the next draw cannot use a partial |
| `panel sleep on\|off\|auto` | DEEP_SLEEP_MODE (0x10) after a draw, for the Tier-2 measurement |
| `panel busy` | sample BUSY 8× — settles "is it stuck busy" with a number |

## Bring-up knobs

Kconfig, under `Panel drivers` (all in
[`app/drivers/display/Kconfig`](../app/drivers/display/Kconfig)):

| Knob | Default | Meaning |
|---|---|---|
| `CONFIG_PANEL_IL3895_PARTIAL` | y | allow the short waveform at all |
| `CONFIG_PANEL_IL3895_MAX_PARTIALS` | 20 | force a full refresh after this many partials, to keep ghosting from accumulating |
| `CONFIG_PANEL_IL3895_PARTIAL_MAX_DIFF_PERCENT` | 40 | above this share of changed framebuffer bytes, pay for a full refresh |
| `CONFIG_PANEL_IL3895_PARTIAL_TIMEOUT_MS` | 2000 | how long a partial may hold BUSY |
| `CONFIG_PANEL_IL3895_FULL_TIMEOUT_MS` | 60000 | the same for a full refresh; generous on purpose, a cold OTP waveform is slower |
| `CONFIG_PANEL_IL3895_RED_RAM_ON_FULL` | n | also write the RED plane on a full refresh — 3750 bytes nothing here reads, see the help text |
| `CONFIG_PANEL_IL3895_SHELL` | y | the `panel` commands above |

Compile-time, in [`app/src/display.c`](../app/src/display.c), all default-off
since the panel was proven working on 2026-12-08:

| Knob | Meaning |
|---|---|
| `EPD_HW_PROBES` | pad selftest, raw register probe, RST/BUSY causality test, three-pull BUSY scans. The tooling that tells you whether a pin is being read honestly |
| `EPD_KEEP_POWERED` | leave the HAT rail up between draws (~2 mA standing) to take the power path out of an experiment. This is also the setting that measures the HAT's powered-idle current, which is the go/no-go for keeping RAM alive across draws |
| `EPD_BLIND_REFRESH` | run one refresh on a fixed timer instead of trusting BUSY. Note that it also certifies nothing: with it on, the shadow is not updated and no draw can use a partial |
| `EPD_BUSY_PULL` | terminate BUSY with no pull / pull-down / pull-up — decides whether a high reading is real |
| `EPD_RELEASE_BUS` | tri-state CS/DC/SCK/MOSI on power-off, to test ESD back-feeding |

## Further reading

- [`app/app.overlay`](../app/app.overlay) — the pin truth, with the reasoning
  for each override in comments
- [`app/drivers/display/panel_il3895.c`](../app/drivers/display/panel_il3895.c)
  — the forked controller driver, and at the top of it the three things it
  exists to not do
- [`app/dts/bindings/display/catwheel,il3895.yaml`](../app/dts/bindings/display/catwheel,il3895.yaml)
  — the binding, including what each profile property is for
- [`app/src/display.c`](../app/src/display.c) — power sequencing, BUSY
  protocol, refresh verification, the full/partial policy, the diagnostics above
- [`app/src/low_power.c`](../app/src/low_power.c) — the three switches
- `zephyr/drivers/display/ssd16xx.c` (in the workspace, outside this repo) —
  what the fork was forked from, and the reference the command layer was
  checked against. Note that
  `ssd16xx_controller_init()` **ends with a master activation**, so BUSY is
  legitimately high for seconds at boot; and that it auto-activates on every
  write when blanking is off

- [ME54BS01 datasheet](https://store.minewsemi.com/wp-content/uploads/2025/02/ME54BS01-nRF54L15_Datasheet_K_EN.pdf)
