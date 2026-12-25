#!/bin/sh
# The composer's facts: a model that costs something, in a checkout with one change of each kind.
sed -i 's/^        contextWindow: 100000$/&\n        cost: {input: 1000, output: 2000, cacheRead: 100, cacheWrite: 1000}/' "$1/models.yml"
cd "$2" && rm -rf .git || exit 1
export GIT_AUTHOR_DATE='2026-01-01T00:00:00Z' GIT_COMMITTER_DATE='2026-01-01T00:00:00Z' GIT_CONFIG_GLOBAL=/dev/null
g='git -c user.name=t -c user.email=t@t -c init.defaultBranch=main'
$g init -q && echo a >a && echo b >b && $g add . && $g commit -qm one && echo c >>a && echo d >>b && $g add b && echo e >new
