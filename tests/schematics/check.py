#!/usr/bin/env python3
"""Geometry check for the hand-written SVGs.

Catches the three ways a hand-laid-out diagram usually breaks:
  OFF CANVAS   text outside the canvas
  TEXT/TEXT    two labels on top of each other
  STRADDLE     a label crossing a box edge (half in, half out)
  WIRE/CROSS   a wire or lifeline running through a label

Widths are measured with DejaVuSansCondensed -- the family the SVGs ask for
-- plus 12% slack, because a browser may substitute a wider font.
"""
import re
import sys
import xml.etree.ElementTree as ET
from PIL import ImageFont

DEJAVU = "/usr/share/fonts/truetype/dejavu/DejaVuSansCondensed"
_cache = {}
NS = "{http://www.w3.org/2000/svg}"


def font(size, bold, italic):
    key = (round(size), bold, italic)
    if key not in _cache:
        path = DEJAVU + ("-Bold" if bold else ("-Oblique" if italic else ""))
        _cache[key] = ImageFont.truetype(path + ".ttf", max(6, int(round(size))))
    return _cache[key]


def main(path):
    root = ET.parse(path).getroot()
    W = float(re.sub(r"[^\d.]", "", root.get("width")))
    H = float(re.sub(r"[^\d.]", "", root.get("height")))

    styles = {}
    for st in root.iter(f"{NS}style"):
        for blk in re.finditer(r"\.([\w-]+)\s*\{([^}]*)\}", st.text or ""):
            styles[blk.group(1)] = dict(
                (d.split(":", 1)[0].strip(), d.split(":", 1)[1].strip())
                for d in blk.group(2).split(";") if ":" in d)

    rects, texts, wires = [], [], []

    def eff(el, prop):
        v = el.get(prop)
        if v is not None:
            return v
        for c in (el.get("class") or "").split():
            if c in styles and prop in styles[c]:
                return styles[c][prop]
        return None

    def num(v, d=None):
        try:
            return float(re.sub(r"[^\d.\-]", "", v or ""))
        except ValueError:
            return d

    def walk(el, dx=0.0, dy=0.0):
        tag = el.tag.replace(NS, "")
        tr = el.get("transform") or ""
        if tag == "g":
            m = re.search(r"translate\(\s*([-\d.]+)[ ,]+([-\d.]+)", tr)
            if m:
                dx += float(m.group(1))
                dy += float(m.group(2))
        if tag == "rect":
            x, y = num(el.get("x"), 0) + dx, num(el.get("y"), 0) + dy
            rects.append((x, y, x + num(eff(el, "width"), 0),
                          y + num(eff(el, "height"), 0)))
        elif tag == "text":
            size = num(eff(el, "font-size"), 12)
            cls = (el.get("class") or "").split()
            bold = "bold" in (eff(el, "font-weight") or "") or any(
                "bold" in styles.get(c, {}).get("font-weight", "") for c in cls)
            ital = "italic" in (eff(el, "font-style") or "") or any(
                "italic" in styles.get(c, {}).get("font-style", "") for c in cls)
            anchor = el.get("text-anchor") or "start"
            x, y = num(el.get("x"), 0) + dx, num(el.get("y"), 0) + dy
            tw = font(size, bold, ital).getlength("".join(el.itertext())) * 1.12
            th = size * 1.05
            x0 = x - (tw / 2 if anchor == "middle" else tw if anchor == "end" else 0)
            texts.append((x0, y - th * 0.8, x0 + tw, y + th * 0.25,
                          "".join(el.itertext()), el.get("class") or ""))
        elif tag in ("line", "polyline"):
            if tag == "line":
                pts = [(num(el.get("x1"), 0) + dx, num(el.get("y1"), 0) + dy),
                       (num(el.get("x2"), 0) + dx, num(el.get("y2"), 0) + dy)]
            else:
                f = [float(v) for v in re.split(r"[,\s]+", el.get("points", ""))]
                pts = list(zip(f[0::2], f[1::2]))
            pts = [(a + dx, b + dy) for a, b in pts]
            wires.extend(zip(pts, pts[1:]))
        elif tag in ("g", "svg"):
            for kid in el:
                walk(kid, dx, dy)

    walk(root)

    pad = 2.0
    inside = lambda a, b: (a[0] >= b[0] - pad and a[1] >= b[1] - pad
                           and a[2] <= b[2] + pad and a[3] <= b[3] + pad)
    hit = lambda a, b: not (a[2] <= b[0] or b[2] <= a[0]
                            or a[3] <= b[1] or b[3] <= a[1])

    bad = []
    for t in texts:
        if t[0] < 4 or t[1] < 4 or t[2] > W - 4 or t[3] > H - 4:
            bad.append(f"OFF CANVAS   {t[4]!r} at ({t[0]:.0f},{t[1]:.0f})")
    for i, a in enumerate(texts):
        for b in texts[i + 1:]:
            if hit(a, b):
                bad.append(f"TEXT/TEXT    {a[4]!r} x {b[4]!r}")
    for t in texts:
        for r in rects:
            if hit(t, r) and not inside(t, r):
                bad.append(f"STRADDLE     {t[4]!r} crosses box "
                           f"({r[0]:.0f},{r[1]:.0f},{r[2]:.0f},{r[3]:.0f})")
    for t in texts:
        for p, q in wires:
            x0, x1 = sorted((p[0], q[0]))
            y0, y1 = sorted((p[1], q[1]))
            if t[0] < x1 and x0 < t[2] and t[1] < y1 and y0 < t[3]:
                bad.append(f"WIRE/CROSS   {t[4]!r} x ({p[0]:.0f},{p[1]:.0f})"
                           f"-({q[0]:.0f},{q[1]:.0f})")

    print(f"{path}: {len(texts)} texts, {len(rects)} rects, "
          f"{len(wires)} segments -> {len(bad)} problems")
    for b in bad[:45]:
        print("    ", b)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(max([main(p) for p in sys.argv[1:]] or [0]))
