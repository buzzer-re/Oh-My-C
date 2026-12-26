#!/usr/bin/env bash
# A deck of yes/no cards (tests/tui/fixtures/deck.html) in omp and build/omc side by side at several sizes, its box and key line compared
# with their colors after every step, without motion. Takes the environment of compare.sh.
#
#   tests/tui/deck.sh            exit status 1 when a step differs
#   tests/tui/deck.sh record     writes omp's boxes as tests/tui/golden/deck-<cols>x<rows>-<step>.ansi, which tests/test_deck.c draws again
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
D=${CMP_DIR:-${TMPDIR:-/tmp}/omc-tuicmp}
export CMP_DIR=$D CMP_CONFIG='tui:\n  motion: none' CMP_NAME=${CMP_NAME:-deck}
C=$HERE/compare.sh failed=0
CALL=$(python3 -I -c 'import json, sys; print("calls:" + json.dumps([["ask", {"html": sys.stdin.read()}]]))' < "$HERE/fixtures/deck.html")
cut_box() { # capture out: the box or the hidden deck's line, with the colors in effect at its top
    python3 -I - "$1" "$2" <<'PY'
import re, sys
lines = open(sys.argv[1], encoding="utf-8").read().replace("\x1b[49m", "").split("\n")
plain = [re.sub(r"\x1b\[[0-9;:]*m", "", l) for l in lines]
top = max((i for i, l in enumerate(plain) if "Ask · " in l), default=None)
if top is None:
    sys.exit("no deck in " + sys.argv[1])
end = next(i for i in range(top, len(plain)) if plain[i].startswith("╰")) if plain[top].startswith("╭") else top
open(sys.argv[2], "w", encoding="utf-8").write("\n".join(lines[top:end + 1]) + "\n")
PY
}
step() { # name keys...
    local name=$1 k; shift
    for k in "$@"; do
        case $k in text:*) "$C" keys -l "${k#text:}";; *) "$C" keys "$k";; esac
        sleep 0.4
    done
    sleep 0.6
    "$C" shot "$name" > /dev/null
    cut_box "$D/$name.omp.ansi" "$D/$name.omp.box" && cut_box "$D/$name.omc.ansi" "$D/$name.omc.box" || failed=1
    if cmp -s "$D/$name.omp.box" "$D/$name.omc.box"; then echo "ok   $size $name"; else echo "DIFF $size $name ($D/$name.*.box)"; failed=1; fi
    [ "$mode" = record ] && cp "$D/$name.omp.box" "$HERE/golden/deck-$size-$name.ansi"
}
mode=${1:-}
for size in 100x40 60x30 24x30 80x18; do
    "$C" start "${size%x*}" "${size#*x}" > /dev/null
    "$C" paste "$CALL"; sleep 1; "$C" keys Enter; sleep 3
    step open
    step note Right Up "text:list only ünï 漢"
    step revisit Enter Left Down
    step hidden M-h
    step tally M-h Right s y n
    "$C" stop
done
exit $failed
