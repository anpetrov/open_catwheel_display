#!/bin/sh
# Geometry check for the schematics in docs/schematics/.
#
# Hand-laid-out SVG breaks in three ways that are invisible until you look at
# it: a label off the canvas, two labels on top of each other, or a wire
# running through a word. Widths are measured with DejaVuSansCondensed -- the
# family the SVGs ask for -- plus 12% slack, because a browser may substitute
# a wider font.
set -e
cd "$(dirname "$0")/../.."
exec python3 tests/schematics/check.py docs/schematics/*.svg
