#!/bin/sh
# Run rk3588_dmc.c on the build machine, against a simulated firmware that misbehaves.
#
# The driver source is compiled unmodified against mock kernel headers (mock.h). sim.c then
# plays the firmware, the DDR clock and the two supplies, and checks after every step that the
# voltages are high enough for the rate the memory may be at.
#
# It shows how the driver reacts to a failure. It can't show how the real firmware behaves, so
# it doesn't replace the test plan on hardware.
#
# Usage: tools/sim/run.sh [driver.c]     (default: this tree's rk3588_dmc.c)
# To check another version:
#   git show main:rk3588_dmc.c > /tmp/old.c && tools/sim/run.sh /tmp/old.c
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
driver="${1:-$here/../../rk3588_dmc.c}"
driver="$(cd "$(dirname "$driver")" && pwd)/$(basename "$driver")"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# Every kernel header the driver includes becomes a stub that pulls in mock.h.
sed -n 's/^#include <\(.*\)>.*/\1/p' "$driver" | sort -u | while read -r h; do
	mkdir -p "$tmp/inc/$(dirname "$h")"
	echo '#include "mock.h"' > "$tmp/inc/$h"
done

${CC:-cc} -std=gnu11 -w -O1 -g -fsanitize=address,undefined -I"$tmp/inc" -I"$here" \
	-DDRIVER="\"$driver\"" "$here/sim.c" -o "$tmp/sim"
"$tmp/sim"
