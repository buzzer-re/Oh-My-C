#!/usr/bin/env bash
# gitlab tool + mr:// parity: runs tests/parity/gl_cases.py through tool_diff.sh with the fake `glab`
# (tests/e2e/bin-glab/glab) on PATH, `gitlab.enabled: true`, a throwaway glab config dir / worktree dir, and a fresh
# git checkout (bare "remote" + clone) per run.
#   tests/parity/gl_parity.sh [case-name]      (GL_FILTER=<regex> runs the matching cases)
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
export TD_DIR=${TD_DIR:-${TMPDIR:-/tmp}/omc-gldiff}
mkdir -p "$TD_DIR"
case "${1:-}" in --reset) ;; *) [ -n "${1:-}" ] && export TD_ONLY=$1 ;; esac
if [ "${1:-}" = "--reset" ]; then # internal: build the git fixture in $2
    W=$2; R=$(dirname "$W")/remote.git; S=$(dirname "$W")/seed
    rm -rf "$R" "$S" "$WT_DIR"; mkdir -p "$WT_DIR"
    export GIT_AUTHOR_DATE=2026-01-01T00:00:00Z GIT_COMMITTER_DATE=2026-01-01T00:00:00Z # stable SHAs across runs
    g() { git -c user.name=Fix -c user.email=fix@example.com -c init.defaultBranch=main -c commit.gpgsign=false "$@"; }
    g init -q --bare "$R"
    g init -q "$S"
    printf '# Proj\n' > "$S/README.md"; g -C "$S" add -A; g -C "$S" commit -qm init
    g -C "$S" checkout -qb feature/x; printf 'int init(void);\n' > "$S/init.h"; g -C "$S" add -A; g -C "$S" commit -qm init-h
    g -C "$S" checkout -qb fork-feature main; printf 'fork\n' > "$S/fork.txt"; g -C "$S" add -A; g -C "$S" commit -qm fork
    g -C "$S" push -q "$R" main feature/x fork-feature
    rm -rf "$W" "$(dirname "$W")/fork.git"; g clone -q "$R" "$W" 2>/dev/null
    g clone -q --bare "$R" "$(dirname "$W")/fork.git" 2>/dev/null
    g -C "$W" config user.name Fix; g -C "$W" config user.email fix@example.com; g -C "$W" config commit.gpgsign false
    # a branch with mr_checkout's push metadata (as if `op: mr_checkout` had run) plus one local commit
    g -C "$W" branch -q mr-pre origin/feature/x
    for kv in remote=origin merge=refs/heads/feature/x pushRemote=origin ompMrHeadRef=feature/x ompMrProject=gitlab.example.com/grp/sub/proj \
              ompMrUrl=https://gitlab.example.com/grp/sub/proj/-/merge_requests/7; do
        g -C "$W" config "branch.mr-pre.${kv%%=*}" "${kv#*=}"
    done
    g -C "$W" checkout -q mr-pre; printf 'x\n' > "$W/x.txt"; g -C "$W" add -A; g -C "$W" commit -qm local; g -C "$W" checkout -q main
    rm -rf "$S"
    exit 0
fi
export WT_DIR="$TD_DIR/wt"
export TD_SETUP="$TD_DIR/setup.sh" TD_RESET="$TD_DIR/reset.sh" TD_PATH="$ROOT/tests/e2e/bin-glab"
printf '#!/bin/sh\nprintf "gitlab:\\n  enabled: true\\n" >> "$1/config.yml"\n' > "$TD_SETUP"
printf '#!/bin/sh\nexec "%s" --reset "$1"\n' "$ROOT/tests/parity/gl_parity.sh" > "$TD_RESET"
chmod +x "$TD_SETUP" "$TD_RESET"
mkdir -p "$TD_DIR/glabconfig"
unset GITLAB_TOKEN GITLAB_ACCESS_TOKEN OAUTH_TOKEN GITLAB_HOST GITLAB_URI GITLAB_URL GL_HOST
export GLAB_CONFIG_DIR="$TD_DIR/glabconfig" OMP_GITHUB_CACHE_DB="$TD_DIR/gh-cache.db" OMP_WORKTREE_DIR="$WT_DIR" \
    OMC_WORKTREE_DIR="$WT_DIR" FAKE_GLAB_REMOTE="$TD_DIR/remote.git" FAKE_GLAB_FORK="$TD_DIR/fork.git"
# GL_FILTER=<regex> keeps only the cases whose name matches
python3 "$ROOT/tests/parity/gl_cases.py" | python3 -c '
import re, sys
pat = re.compile(sys.argv[1]) if sys.argv[1] else None
lines = sys.stdin.read().splitlines()
for i in range(0, len(lines), 2):
    if not pat or pat.search(lines[i][2:]): print(lines[i]); print(lines[i + 1])
' "${GL_FILTER:-}" > "$TD_DIR/cases.txt"
exec "$ROOT/tests/parity/tool_diff.sh" "$TD_DIR/cases.txt"
