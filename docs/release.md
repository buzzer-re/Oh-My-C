# CI and releases

## Versions

`OMC_VERSION` in `src/core/core.h` is omc's version, `OMC_OMP_VERSION` the omp release it matches, which equals the upstream pin in
[UPDATE.md](../UPDATE.md). They are the same unless omc releases twice on one omp release: then `OMC_VERSION` takes the next patch number
(v19.8.12 matches omp v19.8.11). It has to be three numbers and larger than the last one: the `omc update` people have refuses `19.8.11.1`
and reads `19.8.11-1` as older. The next update pass sets both to the new pin. `omc --version` prints `omc/<version>` and nothing else (the
updater checks it); the welcome banner and `omc --help` show `v<version> (OMP v<omp version> equivalent)`.

## CI (`.github/workflows/ci.yml`)

Every push to `main` and every pull request builds and tests on Linux x86_64 (`ubuntu-22.04`), Linux arm64
(`ubuntu-22.04-arm`), macOS arm64 (`macos-15`) and Windows x86_64 (`windows-2025`, see [Windows](#windows)):

1. `build-tools/ci.sh check-deps`: a C compiler, `python3`, OpenSSL 3 and zlib are present. Nothing is installed.
2. `build-tools/ci.sh build`: a single compiler warning fails the build.
3. `build-tools/ci.sh smoke`: `--version` and `--help` show the version, and the binary links nothing beyond libc,
   OpenSSL, zlib, pthread and libm (on macOS: the system libraries and Homebrew's OpenSSL; on Windows: only Windows'
   own DLLs).
4. `build-tools/ci.sh test`: `make test` on Linux; `make test-unit` on macOS, where the e2e suite hasn't been
   verified yet; `tests/windows/run-tests.ps1` on Windows. Tests that need Python's Pillow skip themselves on the runners (see [testing.md](testing.md)).

`build-tools/ci.sh` runs the same way locally (`JOBS=3 build-tools/ci.sh build`).

## Releases (`.github/workflows/release.yml`)

Pushing a tag `v<OMC_VERSION>` (for example `v18.18.7`) publishes a GitHub release with a prebuilt binary per platform
and the source:

1. `prepare` checks the tag against `OMC_VERSION` and creates a **draft** release, with notes from
   `build-tools/release_notes.sh <version>`: `docs/releases/v<version>.md` when it exists (hand-written for readers,
   one line per paragraph since GitHub keeps line breaks in release text), otherwise install steps plus the
   `## omp v<version> update` section of [status.md](status.md), which must then exist. It refuses to overwrite an existing release.
2. `build` runs on Linux x86_64 (`ubuntu-22.04`), Linux arm64 (`ubuntu-22.04-arm`), macOS arm64 (`macos-15`) and
   Windows x86_64 (`windows-2025`, a zip instead of a tarball: see [Windows](#windows)): the CI
   steps, then `build-tools/ci.sh dist` (`make dist`: the binary, README and omp's license notice in
   `omc-<version>-<os>-<arch>.tar.gz`, smoke-tested as packaged) and uploads the archive with its `.sha256`. The
   macOS binary links Homebrew's OpenSSL statically (`STATIC_OPENSSL=1`), so it needs no Homebrew on the target Mac;
   the Linux binaries link the system's OpenSSL 3 and zlib, built against glibc 2.35.
3. `source` runs `build-tools/ci.sh dist-src` (`make dist-src`: `git archive` of the tagged commit into
   `omc-<version>.tar.gz`, then the extracted archive is built on its own and smoke-tested) and uploads it.
4. `publish` collects `SHA256SUMS` over every asset, uploads it and publishes the release, only after all of the above
   succeeded.

A failed job leaves a draft: fix it, delete the draft and the tag, and tag again:

```sh
make version                                   # e.g. 18.18.7, from src/core/core.h
build-tools/release_notes.sh 18.18.7 | less    # preview the notes
git tag -a v18.18.7 -m "omc v18.18.7"
git push origin main v18.18.7
```

`build-tools/ci.sh dist` and `build-tools/ci.sh dist-src` build the same archives locally into `build/dist/`.

### Windows

The `windows-x86_64` job builds natively on GitHub's `windows-2025` runner: Git Bash runs `build-tools/ci.sh`, and the
image's MinGW-w64 gcc (`C:\mingw64`), `make` and Python do the rest (`make WINDOWS=1 MINGW= HOSTCC=gcc`; nothing is
installed). It runs `tests/windows/run-tests.ps1` (unit tests, tools, TUI on a console and through ConPTY, libomc,
TLS, `omc update` and `install.ps1` via `irm | iex` against the release mock), then `make WINDOWS=1 dist` packs
`build/dist/omc-<version>-windows-x86_64.zip` (+ `.sha256`) with everything under `omc-<version>-windows-x86_64/`:
`omc.exe`, `README.md`, `OMP-LICENSE`, `lib\` (`libomc.dll`, `libomc.dll.a`, `libomc.a`, `libomc.def`, `omc.pc`) and
`include\omc.h`. The smoke step checks that `omc.exe` and `libomc.dll` import only Windows' own DLLs. `install.ps1`
and `omc update` on Windows install from that zip.

The same zip builds anywhere with MinGW-w64: `make WINDOWS=1 dist` (cross, in WSL or Linux) or `build-tools/ci.sh dist`
from Git Bash / MSYS2.

## Install script (`install.sh`)

`curl -fsSL https://raw.githubusercontent.com/buzzer-re/Oh-My-C/main/install.sh | sh` installs the latest release's
prebuilt binary for the OS and architecture (Linux x86_64 / arm64, macOS arm64). It verifies the archive against the
release's `SHA256SUMS` (a mismatch installs nothing), checks on Linux that the system has the libraries omc links,
checks that the binary runs, and renames it over the old one so a running omc keeps working.

`--build` (`./install.sh --build`, `... | sh -s -- --build`, or `OMC_BUILD=1`) installs from source instead: it checks
that `make` and a C compiler exist, downloads and verifies `omc-<version>.tar.gz`, builds it in a temporary directory
with `OMC_JOBS` jobs (default: every CPU) and installs `build/omc`. A failed build prints the end of the build log and
which packages provide the compiler, OpenSSL and zlib headers on common systems; the script never installs them
itself. A platform without a prebuilt binary (e.g. an Intel Mac) is told to use `--build`.

It is plain POSIX `sh`, and the whole body runs from `main()`, so a download cut off halfway executes nothing.
`OMC_VERSION`, `OMC_INSTALL_DIR`, `OMC_BUILD`, `OMC_JOBS`, `OMC_REPO` and `OMC_DOWNLOAD_URL` override the defaults. The
latest release is found by following GitHub's `releases/latest` redirect, so it needs no API token. The raw URL serves
`main`, so the script only works once the repository is public (a private repository's raw files and release assets
need authentication).

## Updating (`omc update`)

`omc update` (`src/cli/sub_update.c`, mechanics in `src/coding/selfupdate.c`) is omp's `omp update` over these
releases instead of omp's build service and npm:

1. The latest version comes from the same `releases/latest` redirect `install.sh` follows (`/tag/v<version>`; no API,
   no token) and is compared with the running version part by part (omp's `compareVersions`). `--check` (`-c`) stops
   after reporting it; `--force` (`-f`) reinstalls the current version.
2. It downloads `omc-<version>-<os>-<arch>.tar.gz` and `SHA256SUMS`, checks the SHA-256 with OpenSSL (a mismatch or a
   missing entry installs nothing), inflates the archive with zlib in memory under size caps and takes the one
   regular file `omc-<version>-<os>-<arch>/omc` with a strict tar reader (`src/core/tarx.c`: checksums, bounds, no
   links, no duplicates; nothing in the archive names a path on disk).
3. The new binary is written beside the real path of the running one (`/proc/self/exe`; `_NSGetExecutablePath` and
   `realpath` on macOS), made executable, must print `omc/<version>` for `--version`, and is then renamed over the
   old one, so a running omc keeps working. One installer runs at a time (`~/.omc/update/install.lock`).

It refuses, with a message saying what to do instead, on a platform without a prebuilt binary (`install.sh --build`),
in a directory it cannot write (permissions, or reinstall somewhere you own), and for a source checkout's
`build/omc` (a git work tree with omc's Makefile: `git pull && make`).

Interactive launches also check on startup (`startup.checkUpdate`, default on), on a detached thread with a 5 s
timeout, and show omp's "Update Available" notice after the startup transcript when a newer release exists; failures
are silent, and a source checkout is never checked. `update.auto: true` installs it in the background instead
(a detached worker, `~/.omc/update/auto-update.json` / `.log`), with progress after the welcome banner's version
label; the next launch runs it. There is one channel, so `update.channel` and `--canary` / `--stable` don't exist.

Environment: `OMC_REPO` and `OMC_DOWNLOAD_URL` as in `install.sh`; `OMC_LATEST_URL` replaces the `releases/latest`
URL (plain `http://` is accepted, for local mocks); `OMC_UPDATE_TARGET` names the binary to replace instead of the
running one (a testing hook; its own `--version` is the current version); `OMC_NO_UPDATE_CHECK=1` turns off the
startup check and `update.auto` (the test suites set it, so `make test` never contacts GitHub).

## Supply chain

The workflows use no third-party actions: the code is checked out with `git`, the token is passed as a one-off
header and never stored, and releases are published with the `gh` CLI that GitHub's runners ship with. The binaries are
built and tested by the release workflow from the tagged commit, and `SHA256SUMS` covers every asset; `install.sh
--build` compiles the verified source archive on the user's own machine instead, for anyone who prefers not to run a
binary built on a CI runner.

## Platforms and limits

- **Linux binaries** link the system's OpenSSL 3 and zlib dynamically, so they get the distribution's security updates.
  Built on Ubuntu 22.04, they need glibc 2.35+ and OpenSSL 3.
- **The macOS binary** targets macOS 15+ on Apple silicon (the runner's release: Homebrew's static OpenSSL is built for
  it) and has OpenSSL built in. It isn't signed or notarized: a copy downloaded with a browser needs
  `xattr -d com.apple.quarantine omc` once. There is no Intel macOS binary (`install.sh --build` covers it).
- **The Windows binary** (x64, Windows 10 1809+ / 11) is built with MinGW-w64 on a Windows runner and imports only system DLLs
  (TLS through Schannel, no OpenSSL). It is not code-signed, so SmartScreen may warn when it is run from a browser
  download. See [windows.md](windows.md).
- omc builds from source on Linux (glibc; checked on Ubuntu 22.04 with gcc 11 and bash 5.1, and newer) and macOS with
  Homebrew's OpenSSL 3.
- **`ubuntu-22.04-arm`** runners are free only for public repositories. For a private repository, remove the
  `linux-arm64` entries from both workflows, or the job waits for a runner that never comes.
- **macOS minutes** cost about ten times Linux minutes on private repositories.
