# Porting an omp release into omc, and releasing it

The whole workflow, written for an agent doing the next port on its own (the v19.4.0 port was the last one run from
Claude Code). [UPDATE.md](../UPDATE.md) holds the pin and the data-refresh commands; this file is everything around
them: the rules, how to split the work, how to check it, and how to release.

## Rules that never bend

- **C11 only**, linking libc, OpenSSL, zlib, pthread and libm. No new libraries, no vendored code. Python only for
  `build-tools/` and test mocks under `tests/`.
- **No package managers, ever**: never run `cargo`, `rustup`, `npm`, `npx`, `bun`, `pip`, `uv` or similar, not even
  in a temp dir or for a one-off comparison.
- **Never execute upstream code.** Read omp's sources as text. Don't run its scripts or tests, don't use the Bun inside
  the `omp` binary, don't run `build-tools/extract_settings.sh`.
- **1:1 with omp.** Exact strings, glyphs, colors, layout, wire shapes. When omc and omp differ, omc is wrong.
- **Never advertise what omc can't do.** When a synced prompt describes a feature omc lacks, port the feature or keep
  the old text until it lands (v19.4.0 kept the diff-only `internal-urls/mr.md` until the `gitlab` stream ported the
  listings).
- **Real bash, on purpose.** omc runs the system's `bash`, never omp's Rust shell engine (`crates/pi-shell`). Don't copy
  its behaviour even where omp's output differs (EXIT traps, `jobs`, `$SHLVL`, its built-ins' GNU-compat fixes, its
  `timeout` built-in). The bash *tool*'s output format and policy checks still follow omp.
- **Too expensive?** A missing base subsystem or Rust natives: skip it, write a one-line reason, keep going. A feature
  omc has the base for is ported even when it is large (the user insists; the @ mention palette and fullscreen mode
  were sent back for this in v19.4.0).
- **Windows must pass.** `make -B windows` with zero warnings next to the Linux build; new POSIX calls need a
  `src/plat/win` path or a `_WIN32` branch. Two CRTs: CI's gcc 15 uses UCRT, local cross builds msvcrt; differences go
  behind `#ifdef _UCRT`. Run `build-tools/check_apple.sh` too: it catches `_GNU_SOURCE` and clang-only warnings
  (`-Wunused-but-set-variable`, `-Wstring-concatenation`) the Linux build misses.
- **Never touch the user's real `~/.omp` or `~/.omc`**, real credentials or real providers. Mocks only.
- **Never run `omp` with the real HOME**, not even `omp --version`: it self-updates and writes `~/.omp`. Never run
  `omp update` unless the user asks. Use a wrapper that refuses the real HOME and symlinks the shared natives:
  ```sh
  #!/bin/sh
  case "$HOME" in "$REAL_HOME" | "$REAL_HOME/" | "") echo "refusing the real HOME" >&2; exit 2 ;; esac
  mkdir -p "$HOME/.omp"
  [ -e "$HOME/.omp/natives" ] || ln -s "$NATIVES" "$HOME/.omp/natives"
  exec omp "$@"
  ```
  `tests/tui/compare.sh` takes `CMP_NATIVES=<natives dir>`, `tests/parity/request_diff.sh` takes `OMP_BIN=<wrapper>`.
  Always `unset LM_STUDIO_BASE_URL` and use `CMP_CONFIG='display:\n  shellVisualization: false'`.
- **Commits** end with `Co-Authored-By: <the model> <noreply@anthropic.com>` and nothing else: never a
  `Claude-Session:` trailer. Don't change the git identity. Push only when the user asks.
- **Foreign commits**: commits on `main` you didn't make may come from another agent of the user's (the Rikugan
  project). Check trailers and reflog, never call them the user's, ask before publishing them.

## Machine limits (the dev VM)

- At most 4 parallel agents, builds at `-j3`, the full suite one at a time under `flock`
  (`flock -o <lock> make test`), `TMPDIR` on disk (not tmpfs). Kill only PIDs you started, never by pattern.
- **Stay off the Mac share.** The repo's main checkout lives on a virtiofs share; every file the VM touches there can
  hold a file open on the Mac host, and on 2026-12-01 the host panicked from it. Keep port work on the VM's own disk:
  a local bare clone (`git clone --bare <main checkout> omc.git`, copy `user.name`/`user.email` into its config) and
  worktrees from it. Never build or run tests in the main checkout; bring the result back with `git fetch` at release
  time. While agents run, drop the guest's inode cache when `fuse_inode` in `/proc/slabinfo` passes ~40k
  (`echo 2 | sudo tee /proc/sys/vm/drop_caches`).
- Each worktree's build is ~1.5 GB: delete `build/` of finished worktrees.

## 1. Triage

1. Fetch upstream, pick the newest release tag that the installed omp matches (`omp-wrap.sh --version`; the user updates
   omp), and list `git log --no-merges --reverse $PIN..$TAG`.
2. Classify every commit by the files it touches into streams, and auto-skip what can't apply: changelog-only, upstream
   tests and CI, docs-only, Rust natives (`crates/`), the Rust shell, browser, JS eval, stats, collab, robomp, speech,
   metaharness. v19.4.0: 2,126 commits, 1,019 skipped. **Tern commits are not skipped any more**: omc supports Tern, see "Tern" below
   for the few that still are.
3. Hand-classify the rest (a script of overrides), and check that unknown folders under
   `packages/coding-agent/src` get a stream.
4. Write one list per stream (`stream-<x>.txt`, one `<hash> <subject>` per line), ending with an "overlap" section of
   commits that touch another stream's area.

Streams that worked well (v19.4.0 sizes after skips): **a** providers/catalog/auth/wire (232), **b** tools/LSP/MCP
tool side (186), **c** TUI rendering: cards, markdown, status line, themes, `packages/tui` (173), **d** agent core,
sessions, compaction, subagents, config (253), **e** modes, CLI, slash commands, overlays, pickers (259). Since omc draws natively in
Tern, add **n**: `packages/tui/src/native`, `packages/wire/src/tsp.ts` and every commit that names Tern. Split any
stream over ~250 commits. A foundational change goes first in its own stream (v19.4.0: **j**, the Jinja renderer that
every prompt needed), and streams that depend on it start from its branch.

## 2. The base branch

One branch on top of `main` with only the embedded data refreshed (UPDATE.md step 5): catalog (keep the
`charm-hyper` rows, which upstream only discovers online), compat rules, providers, symbols, themes
(the 100 named themes come from `defaults.json`, not just dark/light), tips, settings tables, slash commands, export
viewer, changelog. Then:

- Annotate every new setting `inert` in `build-tools/settings_audit.tsv` with the stream that owns it.
- Run the full suite and write `base-notes.md`: every failing check with its owning stream.
- Watch the extractors: upstream refactors silently break them (v19.4.0: `extract_slash_commands.py` dropped every
  subcommand after a spec refactor; the base kept the old file and stream e fixed the extractor). Diff each refreshed
  file and investigate large deletions.
- Prompts move with the stream that can render them when the template engine changes.

## 3. Briefing the agents

A shared `BRIEF.md` (every rule above, paths, VM limits, commits, notes format, finishing) plus `task-<x>.md` per
stream (scope, the big items, decisions already made, what's out of scope). Repeat the hard rules in each agent's
prompt too: agents skip them otherwise. Each agent:

- works only in its worktree, commits small units (`upstream: <what> (omp <hash>)`), never merges or pushes;
- keeps `notes-<x>.md`: one line per commit in its list, sections `ported`, `skipped (no observable behaviour)`, `too
  expensive / base feature absent` (with reasons), `recapture pending`, `unverified`, `status.md lines`;
- doesn't edit `docs/status.md`, `docs/gaps.md`, `UPDATE.md`, `AGENTS.md`, README, release files or `OMC_VERSION`;
- checks every visible change side by side with `tests/tui/compare.sh` at two terminal sizes and, when omp's component tree changed, with
  `tests/parity/tsp_diff.sh`; model-facing changes with `tests/parity/request_diff.sh` across feature configs;
- finishes with `make -B -j3`, `make -B -j3 windows`, the full suite under the lock, and a short report.

The coordinator relays cross-stream needs (v19.4.0: c's fork cost display needed d to write `forkBaseline`).

## Tern

omc draws natively in a Tern terminal, as omp does. A screen has two sides, kept in the files omp keeps them in, so a commit maps file to file:

| omp | omc | Checked with |
|---|---|---|
| `ui/**/*.tsx`, `ui/tools/*.tsx`: the nodes a component returns | the component's `describe`: `ui/messages/`, `ui/tools/tc_*.c` (presenters), `ui/composer/`, `ui/status/`, `ui/dock/`, `ui/overlays/`, `ui/forms/`, `ui/setup/` | `tests/parity/tsp_diff.sh`, `tests/e2e/native_tui.py` |
| `ui/styles/**`: the look of those nodes in an ordinary terminal | the painter of the same role, or the component's `render` where the terminal's rows never came from nodes (docs/tui.md says which) | `tests/tui/compare.sh`, goldens, `tests/tui/bytediff.sh` |
| `packages/tui/src/native/**` | `tui/native/` files of the same names | `test_native`, `test_tsp`, `mock_tern.py` |
| `packages/tui/src/term/painters/**`, `widgets/**` | `tui/term/*.c` | `test_paint`, `test_tui` |
| `packages/wire/src/tsp.ts` | the kinds and props used above; `tui/native/connection.c` holds the list of kinds | read Tern's `app/tern-surface` for what it accepts |

- **A commit that changes a `.tsx` view changes both renderers' source**: port the tree, then the look. Never send a prop, action or button omc does
  not act on; an action that does nothing is worse than none.
- **Values**: Tern ignores or rejects malformed props silently. `mock_tern.py` rejects what Tern rejects; extend it when the vocabulary grows.
- **Captures** in `tests/fixtures/tsp/` hold omp's documents. When the installed omp moves, `tsp_diff.sh record <script>` writes them again (it
  runs omp twice and refuses when the runs differ). What only one product has is left out in `tests/parity/tsp_doc.py`, by name and with a reason.
- **Reports to the terminal** (OSC 7, 7577, 9;4, 1337, 7501) go where omp sends them, but with omc's own command. Never send the session file
  (OSC 1337 `omp_session_file`) without a program resume record (OSC 7577): Tern would type `omp --resume` into the pane.
- **A terminal change must not show in Tern work and the other way round**: `bytediff.sh` with the last release as the baseline proves the first.
- **Still skipped**: what needs a browser, voice, the shell engine's trace, Stencil Cloud, or the git screen.

## 4. Merging

Merge into one integration branch in a local worktree, finished streams first, and run the full suite after each
merge. Expect two kinds of conflicts:

- **Two streams porting the same upstream commit** (v19.4.0: the U+FE0F emoji width in c and e; the loop guard in a
  and d). Read omp's final code and combine, don't pick a side blindly.
- **Tests written against one stream's behaviour** that another stream changes (v19.4.0: print mode waking for
  background jobs elided results a wait test read; a startup clear re-sent Kitty images). Bisect by merging the test's
  stream onto earlier merge points and building only `omc` (`E2E_BIN=<binary>` runs a check with another build).

Then run `build-tools/check_apple.sh`, `make windows`, and the full suite once more.

## 5. Recording

- `docs/status.md`: a `## omp vX update (date)` section above the previous one, built from the streams' `status.md
  lines`, plus what wasn't ported and why; update the header's reference version.
- UPDATE.md pin table and AGENTS.md pin line (full hash from `git rev-parse <tag>^{commit}`, tag, upstream date, today).
- `OMC_VERSION` and `OMC_OMP_VERSION` in `src/core/core.h`, both to the new pin, and the README version lines ("Current equivalent OMP
  release" and the sentence on omc's version). They differ only when omc releases twice on one omp release ([release.md](release.md)).
- Module docs under `docs/` change with the behaviour they describe.
- README stays brief: a few words, the command, a link to docs. Explanations go to `docs/`.

## 6. CI and release

1. Push the integration result to a probe branch with a temporary CI trigger and get all four jobs green
   (linux-x86_64, linux-arm64, macos-arm64, windows-x86_64 running `tests/windows/run-tests.ps1`). CI runners are slower
   than the VM: no tight wall-clock bounds in tests. Never release with a platform red or skipped.
2. Bring the result into `main` (fast-forward from the local clone), push `main`, then tag `vX` and push the tag; the
   release workflow builds the archives (`omc-X-linux-x86_64.tar.gz`, `-linux-arm64`, `-macos-arm64`,
   `-windows-x86_64.zip`, the source tarball, `SHA256SUMS`) and publishes `docs/releases/vX.md` as the notes.
3. "Republish" means: delete the release, move the tag, let the workflow rebuild.

Release notes (`docs/releases/vX.md`) follow the previous ones: a first paragraph saying which omp release omc matches
and how many upstream commits there were, the install block and archive table, a few `###` sections for what a user
notices most, "Other things worth knowing" as short bullets, and "Not in omc". No bug-fix lines; plain words.

## 7. Afterwards

Clean up: remove the worktrees and their builds, keep the branches, keep the workspace's notes and lists until the
next port. Move the pin in UPDATE.md only to a commit whose changes are all ported or triaged.
