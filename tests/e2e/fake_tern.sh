#!/bin/sh
# the `tern` command for tests, beside $FAKE_TERN: its words go to $FAKE_TERN/calls, NUL-separated, a newline after each call
#   split, new: keeps the session file named last as $FAKE_TERN/forked.jsonl; $FAKE_TERN/refuse makes it fail with that text,
#               $FAKE_TERN/hang makes it answer nothing and survive a SIGTERM
#   open: saves "saved once" at once and in place, "saved twice" by replacing the file, once $FAKE_TERN/close exists closes
[ -n "$FAKE_TERN" ] || exit 9
printf '%s\0' "$@" >>"$FAKE_TERN/calls"; echo >>"$FAKE_TERN/calls"
for last; do :; done
case $1 in
split | new)
    if [ -f "$FAKE_TERN/hang" ]; then trap '' TERM; while [ -d "$FAKE_TERN" ]; do sleep 0.2; done; exit; fi
    if [ -f "$FAKE_TERN/refuse" ]; then cat "$FAKE_TERN/refuse" >&2; exit 1; fi
    cp "$last" "$FAKE_TERN/forked.jsonl" ;;
open)
    cp "$last" "$FAKE_TERN/opened"
    sleep 0.3; echo "saved once" >"$last"
    while [ ! -f "$FAKE_TERN/close" ]; do sleep 0.05; done
    echo "saved twice" >"$last.new"; mv "$last.new" "$last" ;;
esac
