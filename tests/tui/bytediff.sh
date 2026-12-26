#!/usr/bin/env bash
# Compares the terminal bytes of two omc binaries over scripted sessions (streaming, motion, tool cards, overlays, resizes,
# fullscreen, a long resumed session) at 100x20 and 140x40, against the mock model. For changes that must not show.
#
#   tests/tui/bytediff.sh <baseline omc> [scenario...]     the other binary is build/omc (or $OMC_BIN)
#
# Time stands still while anything runs (tests/tui/detclock.c, Linux only), so the result does not depend on the machine's load.
# Another schedule shows other frames: BYTEDIFF_ORDER=newest turns the order around in which omc's threads run at one instant,
# BYTEDIFF_PACE (seconds between the model's chunks, default 0.12; 0.005: several to a frame) moves what shares a frame.
# Env: BYTEDIFF_JOBS (scenarios at once, default 3), BYTEDIFF_SCREENS (a prefix for files with the screen after every step), TMPDIR. Scenarios: tests/tui/bytediff.py. Everything runs in throwaway HOME
# and agent dirs.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BASE=$(realpath "${1:?usage: bytediff.sh <baseline omc> [scenario...]}"); shift
OMC=$(realpath "${OMC_BIN:-$ROOT/build/omc}")
D=$(mktemp -d "${TMPDIR:-/tmp}/omc-bytediff.XXXXXX")
trap 'rm -rf "$D"' EXIT
${CC:-cc} -O1 -shared -fPIC -o "$D/detclock.so" "$ROOT/tests/tui/detclock.c" || exit 2
BYTEDIFF_PRELOAD="$D/detclock.so" python3 -I "$ROOT/tests/tui/bytediff.py" "$BASE" "$OMC" "$D" "$@"
