#!/bin/sh
#
# Build and run the host-side parser suite twice: once against the stub
# json_obj_parse() in fake/, once against Zephyr's real lib/utils/json.c.
#
# Both have to pass. The stub pins the *contract* dashboard.c relies on (a
# present key sets its descriptor bit, an absent key leaves the field
# untouched so partial payloads stay sticky, unknown keys are skipped,
# malformed input returns -errno); the real build proves the contract is what
# the shipped parser actually does. Only the stub passing would let the
# parser change underneath us unnoticed.
#
#   ./run.sh                    build and run both
#   ZEPHYR=/path/to/zephyr ./run.sh
#
# See the header of test.c for the raw compile lines.
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
APP=$REPO/app/src
ZEPHYR=${ZEPHYR:-${ZEPHYR_BASE:-$REPO/../zephyr}}

if [ ! -f "$ZEPHYR/include/zephyr/kernel.h" ]; then
	echo "no Zephyr tree at $ZEPHYR" >&2
	echo "run 'source .../venv/bin/activate' (sets ZEPHYR_BASE) or set ZEPHYR" >&2
	exit 1
fi

: "${CC:=gcc}"
FLAGS="-std=gnu17 -Wall -Wextra -Wno-unused-parameter"

echo "== building =="
"$CC" $FLAGS -I "$HERE/fake" -I "$APP" \
	"$HERE/test.c" "$APP/dashboard.c" -o "$HERE/dash_stub"
"$CC" $FLAGS -Wno-unused-function \
	-DCONFIG_ARM=1 -DUSING_REAL_JSON=1 -include inttypes.h \
	-I "$HERE/shim" -I "$ZEPHYR/include" -I "$APP" \
	"$HERE/test.c" "$APP/dashboard.c" "$ZEPHYR/lib/utils/json.c" \
	-o "$HERE/dash_real"

echo
echo "== stub parser (fake json_obj_parse) =="
"$HERE/dash_stub"

echo
echo "== real parser (zephyr/lib/utils/json.c) =="
"$HERE/dash_real"
