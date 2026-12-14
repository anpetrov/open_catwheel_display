# Host tests

Three suites that run on a dev machine, with no board, no debugger and no
flashing. They exist because the failure modes on this device are invisible
from the firmware's own point of view: `display_write()` returns 0 whether or
not the panel received anything, a payload that parses "successfully" can
still mean the wrong number, and a hand-drawn schematic can say the wrong
thing in a perfectly well-formed file.

Run them before flashing. Together they take a couple of seconds.

```sh
tests/dash_test/run.sh                    # the parser, against stub and real json
tests/panel_render/build.sh               # render the default payload
python3 tests/panel_render/sweep.py       # 21 payloads + a monotone bar sweep
tests/schematics/run.sh                   # the drawings: no label lost, no wire through a word
```

The first two need a Zephyr tree for `lib/utils/json.c`. That comes from the
usual `source .../venv/bin/activate` (which exports `ZEPHYR_BASE`); otherwise
set `ZEPHYR=/path/to/zephyr`. The third needs nothing but PIL.

## `dash_test/` — does a payload become the right number?

Compiles `app/src/dashboard.c` **unmodified** against stub Zephyr headers and
runs it, twice: against a stub `json_obj_parse()` that encodes the contract
we rely on, and against Zephyr's real `lib/utils/json.c`.

Both have to pass. The stub is the specification (a present key sets its
descriptor bit so an absent key leaves the field *sticky* across payloads;
unknown keys are skipped; malformed input returns `-errno`); the real build
proves the shipped parser actually honours it. Passing only the stub would let
the library change underneath us unnoticed.

What it locks down, among other things: whole-integer semantics (`weight` in
grams, `5322` → `5.322 kg`; `reward_val` of 0 means "no target", which removes
the headline fraction and the bar), rejection of negative/fractional values
where they are not allowed, and that a partial payload never blanks a field
it did not carry.

`./run.sh` builds and runs both. The raw compile lines are in the header of
`test.c`.

## `panel_render/` — is the panel picture the picture we think it is?

The renderer is not a reimplementation. `extract.sh` carves `set_px`,
`fill_rect`, the `font5x7[]` table, `draw_char`, `text_clip`,
`text_centered`, `text_right`, `fit_scale` and `draw_dashboard` **out of
`app/src/display.c` itself**, by their definitions rather than by line
number, and `render.c` paints with that exact code. So the PNG is produced by
the same C that drives the panel — if the drawing is wrong, the PNG is wrong
in the same way, which is the whole point.

| Command | Proves |
|---|---|
| `./build.sh '<json>' /tmp/test.png` | renders a payload; prints the geometry it used |
| `./check_font.py font.pbm` | every glyph pixel matches `font5x7[]`, descender row included |
| `./check.py digits font.png font.pbm.raw` | the PNG and the SPI framebuffer decode to the same pixels (Pillow vs our own VTILED decode) |
| `./check.py layout panel.png panel.pbm.raw` | 19 structural checks: margins, gutters, divider, descenders, nothing colliding |
| `./check.py bar panel.png panel.pbm.raw 290 300` | the bar's outline, inset and fill width for a given `steps/target` |
| `./sweep.py` | 21 payloads: the headline reads as expected, at one stable scale, and the bar matches `round(INNER * steps / target)`; plus a 0→target monotone sweep |

`panel.png` vs `panel.pbm.raw` matters: the framebuffer is `MONO01` **VTILED**
(one byte per column of 8 vertical pixels, MSB = top, set bit = white).
Writing it out as if it were a raster scrambles every glyph, so the checks
decode both and require them to agree pixel for pixel.

### Geometry comes from the devicetree

`build.sh` reads `width`/`height` out of `app/app.overlay` and passes them to
the renderer as `-DEPD_WIDTH`/`-DEPD_HEIGHT`; `check.py` and `check_font.py`
read the same file. Nothing in this directory repeats a dimension.

That rule was earned. When the panel turned out to be 250 wide rather than the
256 the overlay claimed, the hardcoded copies in this directory kept certifying
a 256-wide frame the panel could not show — and it was `sweep.py`, reading the
panel back as text, that caught the real bug behind it (centred text was
centred on the advance width, not the painted width, so the leading digit of
`100/300` fell off the panel edge and `text_clip` dropped it). See
[`docs/HARDWARE.md`](../docs/HARDWARE.md).

### Generated, not committed

`display_drawing.inc`, `render`, `*.pbm`, `*.pbm.raw` and `*.png` are build
output — delete them freely, `build.sh` regenerates them.

## `schematics/` — does the drawing say what it says?

`run.sh` checks every SVG in `docs/schematics/` and fails on the four ways a
hand-laid-out diagram breaks: text off the canvas, two labels on top of each
other, a label straddling a box edge, or a wire running through a word.

Widths come from DejaVuSansCondensed — the family the SVGs ask for — plus 12 %
slack, because a browser may substitute a wider font. It is a layout check,
not a correctness check: it cannot tell you the panel is 250 wide rather than
256, only that the picture says something and says it legibly. The geometry
itself comes from `app/app.overlay`, the same source `panel_render/` reads.
