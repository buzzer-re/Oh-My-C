# AGENTS.md — omc (oh-my-c)

omc is a from-scratch C11 rewrite of [oh-my-pi](https://github.com/can1357/oh-my-pi) (omp) that must
behave 1:1 like omp: same TUI, same model-facing prompts/tools/output, same sessions and config.

**Upstream pin — last omp commit ported:** `6259f6795b7c0f28665ff973957047270044e850` (`v19.8.11`, 2026-12-23).
To pull later upstream fixes in, follow [UPDATE.md](UPDATE.md) and move this pin (and the one in
UPDATE.md) when done.

## Rules

- **Dependencies:** runtime links only libc, OpenSSL (libssl/libcrypto), zlib, pthread and libm. No Node/Bun,
  no vendored third-party code, no new libraries. Python is allowed only for dev-time tools in
  `build-tools/` and test mocks/fixtures in `tests/`.
- **No package managers, ever, for anything:** never run `cargo`, `rustup`, `npm`, `bun`, `pip`, etc. to build, fetch or
  install code, not even in a temp dir or as a one-off comparison tool. Fetching third-party code and running its build
  scripts is the supply-chain exposure omc exists to avoid. To check behaviour against omp, run the installed `omp`
  binary and read the upstream sources as text; if something can only be checked by compiling upstream, port it from
  the source and report it as unverified.
- **Parity is the spec.** Port behaviour, exact strings, glyphs, colors and layout from the upstream
  source; when omc and omp differ, omc is wrong. Never advertise (in prompts/tool descriptions) a
  capability omc doesn't implement.
- **Exception: the shell is real bash.** omp v18.17.0 moved to its own Rust shell engine (`crates/pi-shell`); omc keeps
  running the system's `bash`, on purpose. Don't copy that engine's behaviour, even where omp's output differs: real bash
  decides things like `EXIT` trap timing and status, `jobs`, `$SHLVL`, `$-` and `BASH_SOURCE`. The tool's output format
  (truncation, notices, exit lines) still follows omp. Don't port `omp zsh`/`bash`/`sh` or the shell visualization.
- **omc supports Tern.** In a [Tern](https://stencil.so/tern) terminal omc draws omp's native UI (the Tern Surface Protocol), everywhere else its terminal
  rows. Upstream changes to native views, roles, props and Tern reports are ported like any other. Every screen has both sides: a change
  to one is checked in both (see [docs/porting.md](docs/porting.md), "Tern").
- **Never touch the user's real omp or omc setup** (`~/.omp`, `~/.omc`) or real model credentials/tokens in tests or
  comparisons; use the mocks under `tests/e2e/` and throwaway agent dirs.
- **Default build stays a single binary:** `make` → `build/omc`. The library (`make lib`, public API in
  `include/omc.h`) is opt-in.
- Code style and conventions: [docs/CONVENTIONS.md](docs/CONVENTIONS.md).

## Build and test

```sh
make -B -j8        # -B: the shared filesystem has clock skew; must build with zero warnings
make test          # unit tests + tests/e2e/run.sh (mock servers, no network)
make lib           # optional: build/libomc.a, build/libomc.so.0, build/omc.pc
make windows       # optional: build/omc.exe with MinGW-w64 (WINDOWS=1 lib/test-build/dist), see docs/windows.md
```

Windows code lives behind `_WIN32` (mostly in `src/plat/win/`); a change must keep `make windows` building with zero
warnings too. CI builds and tests Windows natively (`tests/windows/run-tests.ps1`).

Parity harnesses (both run the installed `omp` next to `build/omc` against the same scripted mock model):

- `tests/tui/compare.sh` — TUI side by side in tmux (see its header for options).
- `tests/parity/request_diff.sh` — diff of the model request (tools, schemas, system prompt, messages).
- `tests/parity/tsp_diff.sh` — diff of what each sends a Tern terminal, under the fake one of `tests/e2e/mock_tern.py`.

## Documentation

- [docs/status.md](docs/status.md) — implementation status vs omp (single source of truth; update it in
  every change).
- [docs/](docs/) — architecture and module docs (keep them current when you change behaviour).
- [UPDATE.md](UPDATE.md) — how to track and port upstream omp commits; holds the upstream pin.
- [docs/porting.md](docs/porting.md) — the whole port-and-release workflow for an agent doing the next upstream port.
