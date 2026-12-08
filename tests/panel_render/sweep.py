#!/usr/bin/env python3
"""
Render a matrix of payloads and say what the panel actually shows.

Each case states what the headline must read as, at what scale, and how far
the progress bar must be filled. All three are measured off the decoded PNG
-- the pixels Pillow sees, not the renderer's own bookkeeping -- which is
the point: the two things this feature rests on are that the fraction
always fits at one stable size, and that the bar is that same number as a
shape. A case fails if the digits are drawn at any other size, if the bar
is missing when a target is known, present when it is not, or filled by a
different width than round(INNER * steps / target) -- INNER being the bar's
fillable columns, C.INNER, derived from the devicetree like everything else.

  ./sweep.py            all cases
  ./sweep.py -v         also print every band the OCR found
"""
import contextlib
import io
import json
import os
import subprocess
import sys

import check as C

HERE = os.path.dirname(os.path.abspath(__file__))
TMP = f"{HERE}/sweep"

CATS = {"rosy_avg_weight": 4312, "rosy_steps": 3200,
        "chucky_avg_weight": 5123, "chucky_steps": 4100}


def render(payload):
    subprocess.run([f"{HERE}/render", json.dumps(payload), f"{TMP}.pbm"],
                   check=True, stdout=subprocess.DEVNULL)
    with open(f"{TMP}.png", "wb") as f:
        subprocess.run(["pnmtopng", f"{TMP}.pbm"], check=True, stdout=f)
    return f"{TMP}.png", f"{TMP}.pbm.raw"


def bands(png):
    """What check.py's reader makes of the panel, as [(y0, y1, scale, text)]."""
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        ok = C.ocr(png)
    rows = []
    for line in out.getvalue().splitlines():
        head, _, rest = line.partition(":")
        rng = head.replace("rows", "").strip()
        y0, _, y1 = rng.partition("..")
        if "scale" in rest:
            scale = int(rest.split("scale")[1].split()[0])
            text = rest.split('"')[1] if '"' in rest else ""
        else:
            scale, text = None, rest.strip()
        rows.append((int(y0), int(y1), scale, text, line.strip()))
    return ok, rows


def run(case, payload, headline, scale):
    """One panel: check the headline, the scale and the bar."""
    png, raw = render(payload)
    problems = []

    if not C.agree_quiet(png, raw):
        problems.append("PNG and framebuffer disagree")

    ok, rows = bands(png)
    if not ok:
        problems.append("unexplained pixels")

    text = rows[0][3] if rows else None
    got_scale = rows[0][2] if rows else None
    if headline is not None and text != headline:
        problems.append(f"headline {text!r}, expected {headline!r}")
    if scale is not None and got_scale != scale:
        problems.append(f"headline scale {got_scale}, expected {scale}")

    black = C.png_pixels(png)
    bars = C.find_bars(black)
    target = payload.get("reward_val")
    shown = payload.get("steps", 0)

    if target and target > 0:
        if len(bars) != 1:
            problems.append(f"{len(bars)} progress bars, expected 1")
        else:
            run_px, total = C.bar_fill(black, bars[0])
            want = C.expected_fill(shown, target)
            if run_px != total:
                problems.append("fill is not one block from the left")
            if run_px != want:
                problems.append(f"fill {run_px} columns, expected {want}")
    elif bars:
        problems.append(f"progress bar drawn with no target (rows {bars})")

    state = "ok  " if not problems else "FAIL"
    detail = f"{text!r} scale {got_scale}"
    if bars:
        detail += f", bar {C.bar_fill(black, bars[0])[0]}/{C.INNER}"
    print(f"{state} {case:34s} {detail}")
    for p in problems:
        print(f"       - {p}")
    if VERBOSE:
        for _, _, _, _, line in rows:
            print(f"       {line}")
    return not problems


VERBOSE = "-v" in sys.argv

CASES = [
    # the case the feature is for, straight off the user's example
    ("12 of 300, both cats", dict(CATS, steps=12, weight=5322, reward_val=300),
     "12/300", 6),
    ("no steps yet", dict(weight=5322, reward_val=300, **CATS),
     "--/300", 6),
    ("steps zero", dict(CATS, steps=0, weight=5322, reward_val=300),
     "0/300", 6),
    ("one step", dict(CATS, steps=1, weight=5322, reward_val=300),
     "1/300", 6),
    ("just under a digit", dict(CATS, steps=99, weight=5322, reward_val=300),
     "99/300", 6),
    ("just over a digit", dict(CATS, steps=100, weight=5322, reward_val=300),
     "100/300", 6),
    ("half way", dict(CATS, steps=150, weight=5322, reward_val=300),
     "150/300", 6),
    ("one short of the goal", dict(CATS, steps=299, weight=5322, reward_val=300),
     "299/300", 6),
    ("at the goal", dict(CATS, steps=300, weight=5322, reward_val=300),
     "300/300", 6),
    ("past the goal", dict(CATS, steps=347, weight=5322, reward_val=300),
     "347/300", 6),
    ("steps far past the goal", dict(CATS, steps=4100, weight=5322,
                                     reward_val=300),
     "4100/300", 5),
    ("big target", dict(CATS, steps=6127, weight=5322, reward_val=10000),
     "6127/10000", 3),
    ("four digit target", dict(CATS, steps=1, weight=5322, reward_val=4100),
     "1/4100", 4),
    # no target: the panel has to be exactly what it was before
    ("no reward_val (was scale 7)", dict(CATS, steps=4100, weight=5322),
     "4100", 7),
    ("reward_val zero", dict(CATS, steps=4100, weight=5322, reward_val=0),
     "4100", 7),
    ("no target, no steps", dict(CATS, weight=5322), "--", 7),
    # the bar on its own, with no cat block to share the panel with
    ("no cats", dict(steps=12, weight=5322, reward_val=300),
     "12/300", 6),
    # sized for "12000/12000", the widest it can read when the cat hits
    # the target, so the digits do not change size during the day
    ("no cats, big numbers", dict(steps=9841, weight=6127, reward_val=12000),
     "9841/12000", 3),
    # a target far past any wheel: the headline has to clip at the panel
    # edge, and everything else still has to be intact
    ("absurd target (clips, must not corrupt)",
     dict(steps=12, weight=5322, reward_val=999999999), None, None),
    ("one cat", dict(steps=12, weight=5322, reward_val=300,
                     chucky_avg_weight=5123, chucky_steps=4100),
     "12/300", 6),
    ("no cats, no target (was scale 9)", dict(steps=9841, weight=6127),
     "9841", 9),
]

print(f"panel {C.W}x{C.H}, bar {C.BAR_H} rows over x={C.X0}..{C.X1} "
      f"({C.INNER} fillable columns)\n")

failed = [case for case, payload, headline, scale in CASES
          if not run(case, payload, headline, scale)]

# The bar has to be a monotone function of the count: same payload, more
# steps, never a shorter bar.
print("\nmonotone fill, 0 to 300 of 300:")
prev = -1
mono_ok = True
for steps in sorted(set(range(0, 301, 25)) | {299, 300}):
    png, _ = render(dict(CATS, steps=steps, weight=5322, reward_val=300))
    black = C.png_pixels(png)
    got = C.bar_fill(black, C.find_bars(black)[0])[0]
    if got < prev or got != C.expected_fill(steps, 300):
        print(f"  FAIL {steps}: fill {got}, previous {prev}, "
              f"expected {C.expected_fill(steps, 300)}")
        mono_ok = False
    prev = got
print(f"  ok   0..300 filled {prev} of {C.INNER} columns, never went back"
      if mono_ok else "  fill went backwards or was off formula")

print()
if failed or not mono_ok:
    print(f"{len(failed) + (0 if mono_ok else 1)} case(s) failed: "
          f"{', '.join(failed) if failed else ''}")
    sys.exit(1)
print(f"{len(CASES)} payloads and a fill sweep, all as expected")
