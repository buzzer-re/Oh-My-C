#!/usr/bin/env bash
# Dev-time only: sync the verbatim upstream prompt templates embedded under prompts/ from an omp checkout.
#   build-tools/sync_prompts.sh <omp checkout> [--apply]
# Layout: prompts/<package>/<path> mirrors packages/<package>/src/<path>; prompts/crates/pi-edit/<name>.md
# mirrors the file of that name under crates/edit/ (named crates/pi-edit/ before omp v19). Without --apply it only
# reports what differs.
# LOCAL lists the prompts omc changes on purpose (docs/status.md, "omc-only"): a sync never overwrites them; when
# upstream changes one, it is reported for a hand merge of the upstream change into omc's version.
set -eu
U=${1:?usage: sync_prompts.sh <omp checkout> [--apply]}
APPLY=${2:-}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
changed=0
LOCAL=(
    prompts/crates/pi-edit/hashline.md # the seen-lines rule spelled out (every model kept anchoring across grep gaps)
    prompts/coding-agent/prompts/tools/eval.md # `asyncio.run(…)` fails: omc's kernel has no worker thread for it
    prompts/coding-agent/prompts/system/system-prompt.md # no `agent://<id>` / `proc://<id>` live-status-chip line (omp 3165828793): omc draws no fleet chips in replies
    prompts/coding-agent/prompts/system/project-prompt.md # ends with omc's own paragraph for the main agent ("Treat my request as a goal")
    prompts/coding-agent/prompts/internal-urls/git-reference.md # no "JSON selectors also apply to files" on git://show (omp 470c0210ea): omc has no JSON query reads
    prompts/coding-agent/prompts/tools/media.md # images and Python only: no hosted jobs, speech, audio, video, meshes or JS
    prompts/coding-agent/prompts/tools/media-image.md # the same: gen and edit through role-based image models
    prompts/coding-agent/prompts/tools/read-sources.md # no JSON queries (jq), executable metadata, audio, clips or archives beyond zip, tar and gz: omc has none of them
    prompts/coding-agent/prompts/tools/read.md # the same
    prompts/coding-agent/prompts/tools/write.md # no .asar
)
is_local() { local l; for l in "${LOCAL[@]}"; do [ "$l" = "$1" ] && return 0; done; return 1; }
# existing prompts: changed or removed upstream
while IFS= read -r f; do
    rel=${f#prompts/}
    case "$rel" in
        crates/pi-edit/*) up=$(find "$U/crates/edit" "$U/crates/pi-edit" -name "$(basename "$rel")" -type f 2>/dev/null | head -1) ;;
        *) pkg=${rel%%/*}; up="$U/packages/$pkg/src/${rel#*/}" ;;
    esac
    if [ -z "${up:-}" ] || [ ! -f "$up" ]; then echo "removed upstream: $f"; changed=1; continue; fi
    if ! cmp -s "$up" "$f"; then
        if is_local "$f"; then
            echo "local edit, merge any upstream change by hand: $f"; changed=1; continue
        fi
        echo "changed: $f"; changed=1
        [ "$APPLY" = --apply ] && cp "$up" "$f"
    fi
done < <(find prompts -name '*.md' -type f | LC_ALL=C sort)
# new upstream prompts (packages/*/src/**/*.md that omc doesn't embed yet)
while IFS= read -r up; do
    rel=${up#"$U/packages/"}; pkg=${rel%%/src/*}; rest=${rel#*/src/}
    f="prompts/$pkg/$rest"
    [ -f "$f" ] && continue
    case "$pkg" in typescript-edit-benchmark|*bench*) continue ;; esac
    echo "new upstream: $f"; changed=1
    if [ "$APPLY" = --apply ]; then mkdir -p "$(dirname "$f")"; cp "$up" "$f"; fi
done < <(find "$U/packages" -path '*/node_modules' -prune -o -path '*/src/*' -name '*.md' -type f -print | LC_ALL=C sort)
[ $changed = 0 ] && echo "prompts are in sync"
exit 0
