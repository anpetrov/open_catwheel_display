#!/bin/sh
# Regenerate, build and run the host renderer.
#
#   ./build.sh '<json payload>' /tmp/test.png
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
APP=$REPO/app/src
# The Zephyr tree lives outside this repo (the workspace keeps zephyr/, nrf/
# and this project as siblings). Honour what west exports, then an explicit
# override, then the sibling checkout -- and fail with a usable message
# rather than a compiler error about missing headers.
ZEPHYR=${ZEPHYR:-${ZEPHYR_BASE:-$REPO/../zephyr}}
if [ ! -f "$ZEPHYR/include/zephyr/kernel.h" ]; then
	echo "no Zephyr tree at $ZEPHYR" >&2
	echo "run 'source .../venv/bin/activate' (sets ZEPHYR_BASE) or set ZEPHYR" >&2
	exit 1
fi
OVL=$(dirname "$APP")/app.overlay

# The panel geometry comes from the devicetree, in one place, for both the
# renderer and the checkers. Reading it rather than repeating it is the whole
# point: when the overlay moved 256 -> 250 (the Waveshare panel's real source
# count) hardcoded copies would have kept certifying a frame the panel cannot
# show.
EPD_W=$(sed -n 's/.*width[[:space:]]*=[[:space:]]*<\([0-9]\{1,\}\)>.*/\1/p' "$OVL" | head -1)
EPD_H=$(sed -n 's/.*height[[:space:]]*=[[:space:]]*<\([0-9]\{1,\}\)>.*/\1/p' "$OVL" | head -1)
if [ -z "$EPD_W" ] || [ -z "$EPD_H" ]; then
	echo "could not read width/height from $OVL" >&2
	exit 1
fi
EPD_H=$(( EPD_H & ~7 ))	# display.c: EPD_HEIGHT rounds down to a whole byte
echo "geometry from $(basename "$OVL"): ${EPD_W}x${EPD_H}"

sh "$HERE/extract.sh" "$APP/display.c"

gcc -std=gnu17 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
    -DCONFIG_ARM=1 -include inttypes.h \
    -DEPD_WIDTH=$EPD_W -DEPD_HEIGHT=$EPD_H \
    -I "$HERE" -I "$HERE/../dash_test/shim" -I "$ZEPHYR/include" -I "$APP" \
    "$HERE/render.c" "$APP/dashboard.c" "$ZEPHYR/lib/utils/json.c" \
    -o "$HERE/render"

PAYLOAD=${1:-'{"steps":4100,"weight":5322,"rosy_avg_weight":4312,"rosy_steps":3200,"chucky_avg_weight":5123,"chucky_steps":4100}'}
OUT=${2:-$HERE/panel.pbm}

"$HERE/render" "$PAYLOAD" "$OUT"
