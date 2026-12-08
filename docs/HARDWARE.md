# Hardware

Catwheel display: an nRF54L15 driving a monochrome e-paper panel (SSD1680
controller), on 3×AAA, on OpenThread, drawing Home Assistant MQTT payloads.

The authoritative source for every connection below is
[`app/app.overlay`](../app/app.overlay), which overrides the pin assignment
that the build's board target brings in. Where this page and the overlay
disagree, the overlay is right and this page is a bug.

```
 3x AAA ──► LDO (TPS7A05, EN must be driven high) ──► 3V3 ──┬──► ME54BS01 VCC (pin 14)
                                                            └──► HAT input ──► HAT LDO ──► panel VCC
                                                                                   ▲
                                                    RST  P1.12 ─────────────────────┘  Q31/Q32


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

## Signals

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

The overlay declares `compatible = "gooddisplay,gdey0213b74", "solomon,ssd1680"`
with `width = <250>`, `height = <122>`. The geometry is the vendor's; the
compatible string is not, and both matter:

- **The panel is the [Waveshare 2.13inch e-Paper HAT](https://www.waveshare.com/2.13inch-e-paper-hat.htm)**
  — 250 × 122, IL3895 controller. `GDEY0213B74` in the compatible string is a
  **212 × 104** Good Display part, and Waveshare's 2.13" family ships in both
  sizes, so searching for that string buys the wrong panel. What the code
  actually uses is `width`/`height` (the driver's RAM/window setup and the
  app's framebuffer both read them) plus the SSD1680 waveforms; the SSD1680
  and IL3895 command sets are close enough that this has always worked, which
  is why the wrong string has never bitten.
- **`width` is the source axis and it has to be 250.** It was 256 because the
  SSD1680 drives up to 296 sources, so the driver's out-of-range check let it
  through and nothing complained -- but columns 250..255 are beyond the glass.
  The right-aligned fields (headline, cat weights, steps) were drawing off
  the right edge of the panel, invisibly: every write returned 0 and no log
  line can show a pixel that does not exist. If you re-widen it, the host
  `sweep.py` is what catches it -- it read the panel back as text and saw
  `100/300` arriving as `00/300`.
- `height` 122 is not a multiple of 8. `EPD_HEIGHT` rounds it down to 120 and
  the driver clears the 16th RAM page so the two unused gates stay white, so
  the framebuffer is 250 × 120 = 3750 bytes. A non-multiple-of-8 width is
  fine -- `ssd16xx_clear_cntlr_mem()` writes exactly `width` bytes per page --
  but it *is* a trap for anything that dumps the framebuffer as a PBM, where
  rows are padded to a byte boundary.

## Power

The panel is *not* always powered, and RST is the switch:

```
3xAAA -> LDO -> 3V3 -> module VCC           (MCU always on this rail)
                 \
                  -> HAT input -> HAT LDO -> panel VCC
                               ^
                               |
                     gated by RST (P1.12) through Q31/Q32
```

Releasing `P1.12` (the pin goes high-impedance, the HAT's own pull-down takes
over) turns `Q31`/`Q32` off, which drops the HAT's LDO and its level shifter.
That is the difference between roughly 0 µA and roughly 2 mA with the radio
asleep. `epd_power_off()` does exactly that.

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
- **The TPS7A05 has an internal pulldown on EN.** Unlike the 3-pin MCP1702 it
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

**2. `display_write()` returning 0 proves nothing.** It means the MCU's FIFO
drained. All bytes go out one pad, there is no readback, and the panel has no
interrupt line other than BUSY. Timing is the only cheap truth: 3750 bytes
over a 1 MHz SPI is ~30 ms of wire time, so a `display_write` that returns in
no time at all did not move the frame.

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
| Panel full-refresh waveform (BUSY high) | ~2.5 s |
| `display_write()` of one frame | ~62 ms |
| Awake time per draw | ~3.5 s |
| Designed refresh rate | ≤100 updates/day |
| Estimated drain at 100 draws/day | ~3 mAh/day → ~1.1–1.3 years on 3×AAA |

The `~25 mA` panel draw during a refresh that the last two rows rest on is an
assumption, not a measurement — it is the controller's boost stage generating
±20 V, and it is worth ten seconds on a PPK to replace.

## Bring-up knobs

In [`app/src/display.c`](../app/src/display.c), all default-off since the
panel was proven working on 2026-12-08:

| Knob | Meaning |
|---|---|
| `EPD_HW_PROBES` | pad selftest, raw register probe, RST/BUSY causality test, three-pull BUSY scans. The tooling that tells you whether a pin is being read honestly |
| `EPD_KEEP_POWERED` | leave the HAT rail up between draws (~2 mA standing) to take the power path out of an experiment |
| `EPD_BLIND_REFRESH` | run one refresh on a fixed timer instead of trusting BUSY |
| `EPD_BUSY_PULL` | terminate BUSY with no pull / pull-down / pull-up — decides whether a high reading is real |
| `EPD_RELEASE_BUS` | tri-state CS/DC/SCK/MOSI on power-off, to test ESD back-feeding |

## Further reading

- [`app/app.overlay`](../app/app.overlay) — the pin truth, with the reasoning
  for each override in comments
- [`app/src/display.c`](../app/src/display.c) — power sequencing, BUSY
  protocol, refresh verification, the diagnostics above
- [`app/src/low_power.c`](../app/src/low_power.c) — the three switches
- `zephyr/drivers/display/ssd16xx.c` (in the workspace, outside this repo) —
  the controller driver. Note that
  `ssd16xx_controller_init()` **ends with a master activation**, so BUSY is
  legitimately high for seconds at boot; and that it auto-activates on every
  write when blanking is off
- [ME54BS01 datasheet](https://store.minewsemi.com/wp-content/uploads/2025/02/ME54BS01-nRF54L15_Datasheet_K_EN.pdf)
