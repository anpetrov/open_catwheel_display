#!/usr/bin/env python3
"""
Checks that the host renderer paints what the firmware's font table
says it should, which is what proves the extracted drawing code and the
MONO01 page/bit mapping agree with the panel:

  ./render --font-test font.pbm   then   ./check_font.py font.pbm

It compares every pixel of the ten rendered digits against the
font5x7[] bytes in display_drawing.inc, including the blank gutter
column between glyphs.
"""
import re
import sys

import check as C

W, H = C.W, C.H		# from app/app.overlay, the same single source check.py uses


def load_pbm(path):
    """
    The framebuffer the renderer dumps alongside the PBM (path + ".raw").

    Not the PBM itself: that is a raster with every row padded to a byte
    boundary, while black() below indexes MONO01 VTILED -- one byte per
    column of 8 vertical pixels, the layout the driver pushes over SPI. The
    two only ever looked interchangeable while the panel width was a
    multiple of 8, because then both files were W*H/8 bytes long and the
    length assert could not tell them apart.
    """
    raw = path if path.endswith(".raw") else path + ".raw"
    return open(raw, "rb").read()


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "font.pbm"
    px = load_pbm(path)
    assert len(px) == W * H // 8, f"{len(px)} bytes, expected {W * H // 8}"

    def black(x, y):
        """MONO01: a set bit is white, so ink is a cleared bit."""
        return not (px[(y // 8) * W + x] & (0x80 >> (y % 8)))

    src = open("display_drawing.inc").read()
    tbl = {ch: [int(b, 16) for b in cols.split(",")]
           for ch, cols in re.findall(r"\{\s*'(.)'\s*,\s*\{\s*([^}]+?)\s*\}\s*\}", src)}

    bad = 0
    for i, dg in enumerate("0123456789"):
        cols = tbl[dg]
        for c in range(5):
            for r in range(7):
                got, want = black(i * 6 + c, r), bool(cols[c] & (1 << r))
                if got != want:
                    bad += 1
                    print(f"{dg}: col {c} row {r} rendered {int(got)} font {int(want)}")
        for r in range(7):  # the 6th column is spacing and must stay clear
            if black(i * 6 + 5, r):
                bad += 1
                print(f"{dg}: gutter pixel lit at row {r}")

    print("digits match the firmware font table exactly" if not bad
          else f"{bad} MISMATCHES")

    for r in range(7):
        print("".join("#" if black(x, r) else "." for x in range(60)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
