#!/usr/bin/env bash
# Compares the terminal bytes of two omc binaries over scripted sessions (streaming, tool cards, overlays, resizes,
# fullscreen, a long resumed session) at 100x20 and 140x40, against the mock model. For changes that must not show.
#
#   tests/tui/bytediff.sh <baseline omc> [scenario...]     the other binary is build/omc (or $OMC_BIN)
#
# Env: BYTEDIFF_RUNS (runs of each binary before a difference counts, default 4), TMPDIR.
# Scenarios and what is normalised: tests/tui/bytediff.py; the pinned clock: tests/tui/detclock.c. Everything runs in throwaway HOME and agent dirs.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BASE=${1:?usage: bytediff.sh <baseline omc> [scenario...]}; shift
OMC=${OMC_BIN:-$ROOT/build/omc}
D=$(mktemp -d "${TMPDIR:-/tmp}/omc-bytediff.XXXXXX")
${CC:-cc} -O1 -shared -fPIC -o "$D/detclock.so" "$ROOT/tests/tui/detclock.c" || exit 2
trap 'kill "$MOCK" 2>/dev/null; rm -rf "$D"' EXIT
for _ in 1 2 3 4 5 6 7 8; do
    port=$((20000 + RANDOM % 10000))
    (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && continue
    MOCK_DELAY=0.12 MOCK_LOG="$D/req.jsonl" python3 -I "$ROOT/tests/e2e/mock_openai.py" $port >"$D/mock.log" 2>&1 & MOCK=$!
    for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && break; sleep 0.1; done
    kill -0 "$MOCK" 2>/dev/null && break
done
BYTEDIFF_PRELOAD="$D/detclock.so" BYTEDIFF_PORT=$port python3 -I "$ROOT/tests/tui/bytediff.py" "$BASE" "$OMC" "$D" "$@"
