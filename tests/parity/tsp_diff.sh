#!/usr/bin/env bash
# Native (Tern) parity: runs omp and omc under the fake Tern (tests/e2e/mock_tern.py) with the same script against the same
# scripted mock model (tests/e2e/mock_openai.py) and diffs the documents they built: kinds, roles, props and order at every
# snapshot of the script, volatile values replaced (tests/parity/tsp_doc.py).
#   tests/parity/tsp_diff.sh [script]          both apps, live
#   tests/parity/tsp_diff.sh check [script]    omc against the saved capture of omp (no omp needed)
#   tests/parity/tsp_diff.sh main [script]     the same, but only the `main` region: the transcript's documents, props included
#                                              (the scripts main-* have no other capture)
#   tests/parity/tsp_diff.sh composer [script]  the same, but only the prompt field with its cards and popups, without the session's
#                                              facts in its bar (the scripts composer-*)
#   tests/parity/tsp_diff.sh dock [script]     the same, but only the `dock` region without the insides of the composer and the tray
#                                              (the scripts dock-*)
#   tests/parity/tsp_diff.sh layer [script]    the same, but only the overlays, and pages as a whole (the scripts layer-*)
#   tests/parity/tsp_diff.sh tray [script]     the same, but only the subagents' tray, receipts and Tape (the scripts tray-*)
#   tests/parity/tsp_diff.sh reports [script]  the same, but only what the terminal is told beside the surface: titles, directory, progress,
#                                              the session to resume (the scripts reports-*)
#   tests/parity/tsp_diff.sh outline [script]  the same, but only what surrounds the contents: surfaces, regions, the order of
#                                              the blocks and when they settle (the capture's .outline.txt)
#   tests/parity/tsp_diff.sh facts [script]    the same, but only the composer's facts: the context meter, the model, effort and rate
#                                              chips, the bar's items and the cost (the capture's .facts.txt)
#   tests/parity/tsp_diff.sh record [script]   omp only: writes the capture, twice over, and fails when the two runs differ
# `script` names tests/fixtures/tsp/<script>.script.json (default: session); its capture is <script>.omp.txt beside it.
# With a <script>.session.json (tests/tui/mksession.py's spec) beside it both apps resume that session; <script>.config.yml is
# added to both configurations, <script>.setup.sh is run like TSPD_SETUP, and <script>.args are options for both.
# Env: TSPD_DIR (scratch, default $TMPDIR/omc-tspdiff; the raw dumps with every message stay there as <app>.json), OMP_BIN
# (default omp), OMC_BIN (default build/omc), TSPD_SIZE (default 120x40), TSPD_CONFIG (extra config.yml lines for both),
# TSPD_SETUP (a command run as <command> <agent dir> <work dir> before each app starts: MCP servers, project files),
# TSPD_NATIVES=<dir> (omp's natives cache to link into the throwaway HOME), TSPD_ARGS (extra options for mock_tern.py).
# Each app gets a throwaway HOME, agent dir and work dir. Exit status: 0 the same documents, 1 a difference, a protocol
# error or a failed step.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
D=${TSPD_DIR:-${TMPDIR:-/tmp}/omc-tspdiff}
mode=both
case "${1:-}" in check | main | composer | dock | layer | tray | reports | outline | facts | record) mode=$1; shift ;; esac
name=${1:-session}
script=$ROOT/tests/fixtures/tsp/$name.script.json saved=$ROOT/tests/fixtures/tsp/$name.omp.txt
[ -f "$script" ] || { echo "no script $script" >&2; exit 2; }
size=${TSPD_SIZE:-120x40}
rm -rf "$D"; mkdir -p "$D"
D=$(cd "$D" && pwd -P)

run() { # name app binary: $D/<name>.json (the dump), $D/<name>.txt (its documents)
    local R=$D/$1 port mp= rc
    # a repo root of its own (a `.git` entry), so project discovery stops there instead of reaching the real home
    mkdir -p "$R/home/.omp" "$R/agent" "$R/work/.git" "$R/.git"
    [ -n "${TSPD_NATIVES:-}" ] && ln -s "$TSPD_NATIVES" "$R/home/.omp/natives"
    printf 'one\ntwo\nthree\n' > "$R/work/notes.txt"
    if [[ $name == composer-* ]]; then # a picture to attach; omc completes no words
        printf '%s' iVBORw0KGgoAAAANSUhEUgAAACgAAAAUCAIAAABwJOjsAAAAJElEQVR42mNQaDgwIIhh1OJRi0ctHrV41OJRi0ctHrV45FgMAH4GTD2y4IoxAAAAAElFTkSuQmCC | base64 -d > "$R/work/shot.png"
        TSPD_CONFIG="spelling:\n  autocomplete: false\n${TSPD_CONFIG:-}"
    fi
    for _ in 1 2 3 4 5 6 7 8; do # the mock exits when another harness took the port first
        port=$((30000 + RANDOM % 20000))
        (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && continue
        MOCK_DELAY=0.02 MOCK_LOG="$R/requests.jsonl" python3 -I "$ROOT/tests/e2e/mock_openai.py" $port >"$R/mock.log" 2>&1 &
        mp=$!
        for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && break; sleep 0.1; done
        kill -0 $mp 2>/dev/null && break
    done
    cat > "$R/agent/models.yml" <<YML
providers:
  mock:
    baseUrl: http://127.0.0.1:$port/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: mock-1
        name: Mock One
        reasoning: true
        contextWindow: 100000
        maxTokens: 4096
YML
    printf 'modelRoles:\n  default: mock/mock-1\nstartup:\n  checkUpdate: false\nsetupVersion: 3\n' > "$R/agent/config.yml"
    [ -f "$ROOT/tests/fixtures/tsp/$name.config.yml" ] && cat "$ROOT/tests/fixtures/tsp/$name.config.yml" >> "$R/agent/config.yml"
    [ -n "${TSPD_CONFIG:-}" ] && printf '%b\n' "$TSPD_CONFIG" >> "$R/agent/config.yml"
    [ -x "$ROOT/tests/fixtures/tsp/$name.setup.sh" ] && { "$ROOT/tests/fixtures/tsp/$name.setup.sh" "$R/agent" "$R/work" </dev/null || return 1; }
    [ -n "${TSPD_SETUP:-}" ] && { "$TSPD_SETUP" "$R/agent" "$R/work" </dev/null || return 1; }
    local var=PI_CODING_AGENT_DIR; [ "$2" = omc ] && var=OMC_CODING_AGENT_DIR
    local resume=()
    if [ -f "$ROOT/tests/fixtures/tsp/$name.session.json" ]; then
        python3 -I "$ROOT/tests/tui/mksession.py" "$ROOT/tests/fixtures/tsp/$name.session.json" "$R/work" "$R/session.jsonl" || return 1
        resume=(--resume "$R/session.jsonl")
    fi
    [ -f "$ROOT/tests/fixtures/tsp/$name.args" ] && read -ra resume < "$ROOT/tests/fixtures/tsp/$name.args"
    mkdir -p "$R/bin" # a sign-in opens no browser
    for p in xdg-open open; do printf '#!/bin/sh\n' > "$R/bin/$p"; chmod +x "$R/bin/$p"; done
    # shellcheck disable=SC2086 # TSPD_ARGS is a word list
    local given=()
    case $name in
    reports-*) given=(--env OSC7577_TOKEN=parity-token-of-no-terminal) ;; # what a terminal that resumes programs hands them (tsp_doc.py TOKEN)
    composer-paste-editor) mkdir -p "$R/tern"; given=(--env "TERN_EXE=$ROOT/tests/e2e/fake_tern.sh" --env "FAKE_TERN=$R/tern") ;;
    esac
    # shellcheck disable=SC2086
    (cd "$R/work" && env -u LM_STUDIO_BASE_URL PATH="$R/bin:$PATH" HOME="$R/home" "$var=$R/agent" MOCK_KEY=x SHELL=/bin/bash TZ=UTC LANG=C.UTF-8 PI_NO_TITLE=1 OMC_NO_TITLE=1 \
        OMC_NO_UPDATE_CHECK=1 PI_NO_DESKTOP_NOTIFY=1 timeout 240 python3 -I "$ROOT/tests/e2e/mock_tern.py" --tern-env "${given[@]}" --cols "${size%x*}" \
        --rows "${size#*x}" --timeout 200 ${TSPD_ARGS:-} --script "$script" --dump "$D/$1.json" -- "$3" "${resume[@]}" </dev/null) >"$D/$1.log" 2>&1
    rc=$?
    kill $mp 2>/dev/null; wait $mp 2>/dev/null
    # omp leaves a detached worker daemon behind: ours is the one whose environment names this run's directory
    for p in /proc/[0-9]*; do
        tr '\0' '\n' 2>/dev/null <"$p/environ" | grep -qF "$var=$R/agent" && kill "${p#/proc/}" 2>/dev/null
    done
    sed "s/^/$1: /" "$D/$1.log"
    [ -s "$D/$1.json" ] || { echo "$1: no dump"; return 1; }
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --outline "$script" >"$D/$1.outline.txt" || return 1
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.txt" || return 1
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --main --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.main.txt" || return 1
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --composer --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.composer.txt" || return 1
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --facts --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.facts.txt" || return 1
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --dock --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.dock.txt" || return 1
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --layer --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.layer.txt" || return 1
    python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --tray --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.tray.txt" || return 1
    [[ $name != reports-* ]] || python3 -I "$ROOT/tests/parity/tsp_doc.py" "$D/$1.json" --reports --strip "$R/work" --strip "$R/home" --strip "$R" >"$D/$1.reports.txt" || return 1
    return $rc
}

compare() { # expected actual
    if diff -u "$1" "$2" >"$D/diff.txt"; then echo "${3:-documents}: identical ($(grep -c . "$2") lines)"; return 0; fi
    echo "${3:-documents}: differ ($(grep -c '^[-+][^-+]' "$D/diff.txt") lines; $D/diff.txt)"
    head -n "${TSPD_LINES:-60}" "$D/diff.txt" | cut -c1-300
    return 1
}

OMP=${OMP_BIN:-omp} OMC=${OMC_BIN:-$ROOT/build/omc} bad=0
case $mode in
both)
    run omp omp "$OMP" || bad=1
    run omc omc "$OMC" || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.outline.txt" "$D/omc.outline.txt" outlines || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.main.txt" "$D/omc.main.txt" transcripts || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.composer.txt" "$D/omc.composer.txt" composers || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.facts.txt" "$D/omc.facts.txt" facts || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.dock.txt" "$D/omc.dock.txt" docks || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.layer.txt" "$D/omc.layer.txt" layers || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.tray.txt" "$D/omc.tray.txt" trays || bad=1
    [ ! -s "$D/omp.reports.txt" ] || compare "$D/omp.reports.txt" "$D/omc.reports.txt" reports || bad=1
    [ -s "$D/omp.txt" ] && [ -s "$D/omc.txt" ] && compare "$D/omp.txt" "$D/omc.txt" || bad=1 ;;
check)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.txt" ] && compare "$saved" "$D/omc.txt" || bad=1 ;;
main)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.main.txt" ] && compare "${saved%.txt}.main.txt" "$D/omc.main.txt" transcripts || bad=1 ;;
composer)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.composer.txt" ] && compare "${saved%.txt}.composer.txt" "$D/omc.composer.txt" composers || bad=1 ;;
facts)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.facts.txt" ] && compare "${saved%.txt}.facts.txt" "$D/omc.facts.txt" facts || bad=1 ;;
dock)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.dock.txt" ] && compare "${saved%.txt}.dock.txt" "$D/omc.dock.txt" docks || bad=1 ;;
layer)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.layer.txt" ] && compare "${saved%.txt}.layer.txt" "$D/omc.layer.txt" layers || bad=1 ;;
tray)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.tray.txt" ] && compare "${saved%.txt}.tray.txt" "$D/omc.tray.txt" trays || bad=1 ;;
reports)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.reports.txt" ] && compare "${saved%.txt}.reports.txt" "$D/omc.reports.txt" reports || bad=1 ;;
outline)
    run omc omc "$OMC" || bad=1
    [ -s "$D/omc.outline.txt" ] && compare "${saved%.txt}.outline.txt" "$D/omc.outline.txt" outlines || bad=1 ;;
record)
    part=
    for p in composer dock layer main tray reports; do [[ $name == $p-* ]] && part=.$p; done
    run omp omp "$OMP" && run again omp "$OMP" && compare "$D/omp$part.txt" "$D/again$part.txt" || exit 1
    if [ -n "$part" ]; then cp "$D/omp$part.txt" "${saved%.txt}$part.txt" && echo "wrote $name.omp$part.txt"; exit; fi
    cp "$D/omp.txt" "$saved" && cp "$D/omp.outline.txt" "${saved%.txt}.outline.txt" &&
        cp "$D/omp.main.txt" "${saved%.txt}.main.txt" && cp "$D/omp.facts.txt" "${saved%.txt}.facts.txt" && echo "wrote ${saved#"$ROOT"/}" ;;
esac
exit $bad
