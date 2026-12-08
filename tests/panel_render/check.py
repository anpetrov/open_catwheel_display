#!/usr/bin/env python3
"""
Independent checks on the rendered PNG.

The pixels come from the PNG through Pillow, i.e. from a spec-conformant
decoder rather than from this repo's writer, and are cross-checked
against a second, independent decode of the raw framebuffer the driver
would push over SPI. That is what catches a framebuffer-format bug: the
panel buffer is VTILED (one byte per column of 8 vertical pixels, MSB
top), and writing it out as if it were a raster scrambles every glyph.

  check.py digits  font.png font.pbm.raw
  check.py layout  panel.png panel.pbm.raw
  check.py bar     panel.png panel.pbm.raw 12 300
  check.py ocr     panel.png            # read the panel back as text
  check.py show    panel.png            # ASCII from the decoded PNG
"""
import os
import re
import sys

from PIL import Image

# Geometry is read from the devicetree the firmware compiles against, so the
# checker and the panel can never drift apart. It used to say 256x120 here
# while the glass was 250 wide, and kept passing.
HERE = os.path.dirname(os.path.abspath(__file__))
OVERLAY = os.path.normpath(os.path.join(HERE, "..", "..", "app", "app.overlay"))


def _geom():
    src = open(OVERLAY).read()
    w = re.search(r"width\s*=\s*<\s*(\d+)", src)
    h = re.search(r"height\s*=\s*<\s*(\d+)", src)
    assert w and h, f"no width/height in {OVERLAY}"
    return int(w.group(1)), int(h.group(1)) & ~7   # display.c rounds to a byte


W, H = _geom()


def png_pixels(path):
    """(x, y) -> True for black, decoded by Pillow."""
    im = Image.open(path).convert("L")
    assert im.size == (W, H), f"{im.size}, expected {(W, H)}"
    data = im.load()
    return lambda x, y: data[x, y] == 0


def raw_pixels(path):
    """(x, y) -> True for black, decoded from the MONO01 VTILED buffer."""
    d = open(path, "rb").read()
    assert len(d) == W * H // 8, f"{len(d)} bytes, expected {W * H // 8}"
    return lambda x, y: not (d[(y // 8) * W + x] & (0x80 >> (y % 8)))


def agree_quiet(png, raw):
    """agree() without the line for the good case, for callers that check
    every pixel of a dozen panels."""
    p, r = png_pixels(png), raw_pixels(raw)
    bad = [(x, y) for y in range(H) for x in range(W) if p(x, y) != r(x, y)]
    if bad:
        x, y = bad[0]
        print(f"PNG and framebuffer disagree at ({x},{y}), {len(bad)} pixels")
        return False
    return True


def agree(png, raw):
    ok = agree_quiet(png, raw)
    if ok:
        print(f"PNG matches the framebuffer exactly ({W * H} pixels)")
    return ok


def font_table():
    src = open("display_drawing.inc").read()
    return {ch: [int(b, 16) for b in cols.split(",")]
            for ch, cols in re.findall(r"\{\s*'(.)'\s*,\s*\{\s*([^}]+?)\s*\}\s*\}", src)}


def bar_geom():
    """
    The progress bar's geometry, read out of the extracted firmware code
    rather than repeated here: the checker and the drawing have to be
    wrong in different ways for a bad bar to pass.
    """
    src = open("display_drawing.inc").read()

    def num(name):
        m = re.search(r"#define\s+" + name + r"\s+\(?([^)\n]+)\)?", src)
        assert m, f"{name} not in display_drawing.inc"
        # the values are "4", "6" and "(EPD_WIDTH - 7)"
        return eval(m.group(1).replace("EPD_WIDTH", str(W)), {"__builtins__": {}}, {})

    return num("BAR_H"), num("CONTENT_X0"), num("CONTENT_X1")


BAR_H, X0, X1 = bar_geom()
INNER = X1 - X0 - 1                      # columns the fill can occupy


def find_bars(black):
    """Row y of every band that is drawn like the bar: BAR_H rows whose top
    and bottom are one solid run across the content width, with blank rows
    immediately above and below."""
    found = []
    for y in range(BAR_H, H - BAR_H):
        run = range(X0, X1 + 1)
        if not (all(black(x, y) for x in run) and
                all(black(x, y + BAR_H - 1) for x in run)):
            continue
        if any(black(x, y - 1) for x in run) or any(black(x, y + BAR_H) for x in run):
            continue
        found.append(y)
    return found


def bar_fill(black, y):
    """(left-anchored run of solid interior columns, total solid interior
    columns). They differ as soon as the fill is not a clean block."""
    inside = [x for x in range(X0 + 1, X1)
              if all(black(x, y + r) for r in (1, BAR_H - 2))]
    run = 0
    while X0 + 1 + run in inside:
        run += 1
    return run, len(inside)


def bar_span(black, y):
    """(first, last, count) inked columns on a row -- enough to compare two
    full-width elements without printing two hundred and forty numbers."""
    xs = [x for x in range(W) if black(x, y)]
    return (xs[0], xs[-1], len(xs)) if xs else None


def expected_fill(shown, target):
    """What progress_bar() must paint, from its own arithmetic."""
    if target <= 0 or shown <= 0:
        return 0
    if shown >= target:
        return INNER
    return max((INNER * shown + target // 2) // target, 1)


def bar(png, raw, shown, target):
    """
    The bar on its own terms: outline complete and inset like the rule,
    the fill a left-anchored block of exactly the right width, and nothing
    else inked in those rows.
    """
    ok = agree(png, raw)
    black = png_pixels(png)
    shown, target = int(shown), int(target)

    found = find_bars(black)
    if len(found) != 1:
        print(f"expected exactly one progress bar, found {len(found)} at {found}")
        return False
    y = found[0]

    want = expected_fill(shown, target)
    run, total = bar_fill(black, y)

    checks = [
        ("bar spans the content width", X1 - X0 + 1, W - 2 * X0),
        ("inset from the panel edge", [black(X0 - 1, y + 1), black(X1 + 1, y + 1)],
         [False, False]),
        ("outline left cap solid", all(black(X0, y + r) for r in range(BAR_H)), True),
        ("outline right cap solid", all(black(X1, y + r) for r in range(BAR_H)), True),
        ("fill is one block from the left", run == total, True),
        (f"fill width for {shown}/{target}", run, want),
        ("track beyond the fill is white",
         all(not black(x, y + r)
             for x in range(X0 + 1 + run, X1) for r in (1, BAR_H - 2)), True),
    ]
    for what, got, exp in checks:
        mark = "ok  " if got == exp else "FAIL"
        print(f"  {mark} {what}: {got} (want {exp})")
        ok = ok and got == exp

    pct = 100.0 * run / INNER
    print(f"bar at rows {y}..{y + BAR_H - 1}, {run} of {INNER} columns filled "
          f"({pct:.1f}%) for {shown}/{target}")
    return ok


def digits(png, raw):
    """
    Pixels against the firmware's own font table: the ten digits, and
    the five glyphs that live on the font's 8th row ("," g p q y), which
    is the row a 7-row renderer silently drops.
    """
    ok = agree(png, raw)
    black = png_pixels(png)
    tbl = font_table()
    bad = 0

    def check(text, y0):
        nonlocal bad
        for i, ch in enumerate(text):
            cols = tbl[ch]
            for c in range(5):
                for r in range(8):
                    if black(i * 6 + c, y0 + r) != bool(cols[c] & (1 << r)):
                        bad += 1
                        print(f"'{ch}': col {c} row {r} wrong")
            for r in range(8):
                if black(i * 6 + 5, y0 + r):
                    bad += 1
                    print(f"'{ch}': gutter pixel lit at row {r}")
            if any(b & 0x80 for b in cols) and \
               not any(black(i * 6 + c, y0 + 7) for c in range(5)):
                bad += 1
                print(f"'{ch}': descender row not painted")

    check("0123456789", 0)
    check("gpqy,", 9)

    print("glyphs match the firmware font table, descenders included"
          if not bad else f"{bad} pixel mismatches")
    for label, y0 in (("digits", 0), ("descenders", 9)):
        print(f"{label}:")
        for r in range(8):
            print("  " + "".join("#" if black(x, y0 + r) else "."
                                 for x in range(60)))
    return ok and not bad


def ink_bands(black):
    """Contiguous bands of inked rows, as (first, last)."""
    out = []
    y = 0
    while y < H:
        if not any(black(x, y) for x in range(W)):
            y += 1
            continue
        y1 = y
        while y1 + 1 < H and any(black(x, y1 + 1) for x in range(W)):
            y1 += 1
        out.append((y, y1))
        y = y1 + 1
    return out


def layout(png, raw):
    """
    The panel's structure: what is where, and what is empty. Either layout
    is accepted -- with or without the cat block, with or without the bar --
    and the checks that only make sense for one are run when that one is
    on the panel.
    """
    ok = agree(png, raw)
    black = png_pixels(png)

    def ink(y0, y1, x0=0, x1=W):
        return sum(1 for y in range(y0, y1 + 1)
                   for x in range(x0, x1) if black(x, y))

    rows = [y for y in range(H) if any(black(x, y) for x in range(W))]
    bands = ink_bands(black)
    bars = find_bars(black)
    rule = [y for y in range(H)
            if sum(1 for x in range(W) if black(x, y)) > 200 and
            not any(black(x, y - 1) for x in range(W)) and
            not any(black(x, y + 1) for x in range(W))]
    has_cats = bool(rule)   # the divider belongs to the cat block and
                            # nothing else; the weight's rows would fool a
                            # "is there ink down there" test

    print(f"ink rows {rows[0]}..{rows[-1]}, {len(bands)} bands {bands}")
    print(f"{'cats' if has_cats else 'no cats'}, divider at {rule}, "
          f"progress bar at {bars}")

    def is_divider(band):
        """The one-row, near-full-width band."""
        a, b = band
        return a == b and (bar_span(black, a) or (0, 0, 0))[2] > (3 * W) // 4

    # Two blank rows between elements, so a descender, the bar and a glyph
    # can never run into each other. The divider is excepted: it is a row
    # of its own and the weight's descenders come within one row of it,
    # which is how it reads. Nothing, though, may touch anything.
    too_tight = [(a, b) for a, b in zip(bands, bands[1:])
                 if b[0] - a[1] < (1 if is_divider(a) or is_divider(b) else 2)]

    def band_fields(y0, y1, merge=8):
        """
        The column clusters that carry ink anywhere in a band, used to
        measure the space between the left-aligned and right-aligned parts
        of a row.

        `merge` is what makes this usable: a glyph cell is 6 px wide and a
        glyph can leave its last column blank, so parts of one field sit up
        to ~8 px apart. Merging at 8 px joins a field's own glyph gaps
        without reaching across a real field boundary -- and it must not be
        pushed higher, because the space inside "4.312 kg" is 14 px while
        the gap between two genuine fields here is 19 px. Above ~14 this
        stops being able to tell a space from a field, which is why nothing
        here counts clusters and calls that "the number of fields".
        """
        occ = [any(black(x, y) for y in range(y0, y1 + 1)) for x in range(W)]
        runs = []
        for x, on in enumerate(occ):
            if not on:
                continue
            if runs and x - runs[-1][1] <= merge:
                runs[-1][1] = x
            else:
                runs.append([x, x])
        return [(a, b) for a, b in runs if b - a >= 2]

    checks = [
        # Nothing may touch the edge columns: the framebuffer is VTILED,
        # so a glyph drawn past the panel's edge walks into the next page
        # rather than simply disappearing off the screen.
        ("left edge column x0", ink(0, H - 1, 0, 1), 0),
        ("right edge column x%d" % (W - 1), ink(0, H - 1, W - 1, W), 0),
        ("nothing collides, lines keep two blank rows", too_tight, []),
    ]

    if has_cats:
        checks.append(("top edge row 0 (headline pins to it)", ink(0, 0) > 0, True))
    else:
        checks.append(("top edge row 0", ink(0, 0), 0))

    if bars:
        y = bars[0]
        checks += [
            ("bar spans the content width", bar_span(black, y), (X0, X1, X1 - X0 + 1)),
            ("bar inset from the panel edge",
             [black(X0 - 1, y + 1), black(X1 + 1, y + 1)], [False, False]),
            ("bar outline is closed", all(black(X0, y + r) and black(X1, y + r)
                                          for r in range(BAR_H)), True),
        ]

    if has_cats:
        two = ink(104, 117) > 0
        checks += [
            ("one divider, on its row", rule, [84]),
            ("gap under the headline (49-50)", ink(49, 50), 0),
            ("gap above the divider (83)", ink(83, 83), 0),
            ("gap under the divider (85-86)", ink(85, 86), 0),
            ("gap between cat rows (103)", ink(103, 103), 0),
            # Three fields per cat row -- name, weight, steps -- and they
            # stay separated. This replaces the hardcoded gutters x72..87
            # and x183..206, which were really assertions about one payload
            # at one panel width: they went red the day the geometry moved
            # 256 -> 250, not because anything collided but because every
            # right-aligned field shifted 6 columns. Structure, not
            # coordinates, is what survives a payload or a re-spec.
            ("cat name keeps >=12 columns before the next field",
             all(len(band_fields(y0, y1)) >= 2 and
                 band_fields(y0, y1)[1][0] - band_fields(y0, y1)[0][1] - 1 >= 12
                 for y0, y1 in ([(87, 102), (104, 119)] if two else [(87, 102)])),
             True),
            ("rightmost ink keeps 2 columns clear of the edge",
             max((x for y in range(87, 120) for x in range(W) if black(x, y)),
                 default=0) <= W - 3,
             True),
            # descenders must actually be painted: the bowl of "g" in kg,
            # the tail of "y" in Chucky
            ("weight line descenders (79-82)", ink(79, 82) > 0, True),
            ("upper cat row descenders (101-102)", ink(101, 102) > 0, True),
            ("lower cat row descenders (118-119)", ink(118, 119) > 0, two),
            ("last panel row 119 carries ink", ink(119, 119) > 0, two),
            ("bar is between headline and weight",
             bool(bars) and 41 < bars[0] and bars[0] + BAR_H - 1 < 51,
             bool(bars)),
        ]
    else:
        checks += [
            ("no divider without the cat block", rule, []),
            ("headline, bar, weight stack in that order",
             [i for i, (a, _) in enumerate(bands) if a in bars],
             [1] if bars else []),
        ]

    for what, got, want in checks:
        mark = "ok  " if got == want else "FAIL"
        print(f"  {mark} {what}: {got} (want {want})")
        ok = ok and got == want
    return ok


def show(png):
    black = png_pixels(png)
    for y in range(H):
        row = "".join("#" if black(2 * x, y) or black(2 * x + 1, y) else "."
                      for x in range(W // 2))
        if "#" in row:
            lo, hi = row.index("#"), row.rindex("#")
            print(f"{y:3d} {row[lo:hi + 1]}")
    return True


def ocr(png):
    """
    Read the panel back out of the PNG, using nothing but decoded pixels
    and the firmware's font table.

    For each band of inked rows it looks for cells whose 7 body rows
    match a glyph exactly -- all (5*scale x 7*scale) subpixels -- at any
    x, so no assumption about alignment is needed (the cat rows
    right-align two columns, which puts them on their own pixel grid).
    The 8th row is checked one way only: where the font puts a descender
    there it must be painted, but a blank row 7 is not required to be
    blank in the image, because lines are stepped 7 rows apart and the
    descender of one line falls into the space the next line uses.

    A band is only accepted if every inked pixel in it is explained by a
    matched cell, so the picture contains exactly what is printed here
    and nothing else.
    """
    im = Image.open(png).convert("L")
    px = im.load()
    black = lambda x, y: px[x, y] == 0
    tbl = font_table()

    # keyed on the 7 body rows only; the descender row is checked apart
    pats = {}
    for s in range(1, 10):
        pats[s] = {}
        for ch, cols in tbl.items():
            if ch == " ":
                continue
            key = bytes(1 if cols[c] & (1 << r) else 0
                        for r in range(7) for c in range(5)
                        for _ in range(s) for _ in range(s))
            pats[s].setdefault(key, ch)

    def body(x0, y0, s):
        if x0 < 0 or y0 < 0 or x0 + 5 * s > W or y0 + 7 * s > H:
            return None
        return bytes(1 if black(x0 + c * s + dx, y0 + r * s + dy) else 0
                     for r in range(7) for c in range(5)
                     for dx in range(s) for dy in range(s))

    def tail(x0, y0, s, ch):
        """Where the font has a descender, it must be painted."""
        cols = tbl[ch]
        for c in range(5):
            if not cols[c] & 0x80:
                continue
            for dy in range(s):
                yy = y0 + 7 * s + dy
                if yy >= H:
                    return False
                for dx in range(s):
                    if not black(x0 + c * s + dx, yy):
                        return False
        return True

    # integral image: ink_rect() is then O(1), which matters because every
    # candidate alignment of every band is scored with it
    prefix = [[0] * (W + 1) for _ in range(H + 1)]
    for yy in range(H):
        acc = 0
        prow, crow = prefix[yy], prefix[yy + 1]
        for xx in range(W):
            acc += 1 if black(xx, yy) else 0
            crow[xx + 1] = prow[xx + 1] + acc

    def ink_rect(x0, y0, x1, y1):
        """Inked pixels inside a rectangle, clipped to the panel."""
        if x0 > x1 or y0 > y1:
            return 0
        x0, y0 = max(x0, 0), max(y0, 0)
        x1, y1 = min(x1, W - 1), min(y1, H - 1)
        if x0 > x1 or y0 > y1:
            return 0
        return (prefix[y1 + 1][x1 + 1] - prefix[y0][x1 + 1] -
                prefix[y1 + 1][x0] + prefix[y0][x0])

    ok = True
    y = 0
    while y < H:
        if not any(black(x, y) for x in range(W)):
            y += 1
            continue
        y1 = y
        while y1 + 1 < H and any(black(x, y1 + 1) for x in range(W)):
            y1 += 1
        height = y1 - y + 1

        if height == BAR_H and y in find_bars(black):
            run, total = bar_fill(black, y)
            print(f"rows {y:3d}..{y1:3d}: (progress bar, {run} of {INNER} "
                  f"columns filled"
                  + (", fill is not one block" if run != total else "") + ")")
            if run != total:
                ok = False
            y = y1 + 1
            continue

        band_ink = ink_rect(0, y, W - 1, y1)

        # Score an alignment by how much of the band's ink it accounts for,
        # not by how many glyphs it claims: a dash drawn at scale 6 is also
        # a "_" at scale 3 with blank rows above it, and the smaller scale
        # claims more cells while explaining a quarter of the pixels.
        # Ties go to the larger scale.
        best = (0, 0, 0, [])                   # ink, scale, y0, hits
        for s in range(1, 10):
            # A line's ink can be shorter than the cell (a line of "-"
            # only paints one font row), so the band has to fit inside
            # the 8-row cell rather than measure it.
            if height > 8 * s:
                continue
            for k in range(0, 9):              # blank font rows above the ink
                y0 = y - k * s
                if y0 < 0 or y0 + 8 * s - 1 < y1:
                    continue
                hits = []
                explained = 0
                x = 0
                while x + 5 * s <= W:
                    ch = pats[s].get(body(x, y0, s))
                    if ch is not None and tail(x, y0, s, ch):
                        hits.append((x, ch))
                        explained += ink_rect(x, max(y, y0),
                                              x + 5 * s - 1,
                                              min(y1, y0 + 8 * s - 1))
                        x += 6 * s             # next cell, skipping the gutter
                        continue
                    x += 1
                if (explained, s) > (best[0], best[1]):
                    best = (explained, s, y0, hits)

        explained, s, y0, hits = best
        stray = band_ink - explained

        text = ""
        prev = None
        for x, ch in hits:
            if prev is not None:
                text += " " * max((x - prev) // (6 * s) - 1, 0)
            text += ch
            prev = x

        if height <= 1:
            # A one-row band is the divider, not text: a long run of
            # dashes does match "-" glyphs, so do not hold it to the
            # cell grid.
            span = sum(1 for x in range(W) if black(x, y))
            print(f"rows {y:3d}..{y1:3d}: (not text: {span} px rule)")
        else:
            print(f"rows {y:3d}..{y1:3d}: scale {s}  \"{text}\""
                  + (f"   <-- {stray} unexplained pixels" if stray else ""))
            if stray:
                ok = False
        y = y1 + 1

    return ok


if __name__ == "__main__":
    mode = sys.argv[1]
    fn = {"digits": digits, "layout": layout, "show": show, "ocr": ocr,
          "bar": bar}[mode]
    sys.exit(0 if fn(*sys.argv[2:]) else 1)
