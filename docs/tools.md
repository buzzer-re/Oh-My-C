# Tools

Tools are `agent_tool_t` objects (`src/agent/agent.h`): name, label, description, JSON Schema
`parameters`, an `execute` function, and flags (`exclusive`, `hidden`, `discoverable`, `mounted`,
`intent_mode`, `examples`). The built-ins live in `src/tools/` and share a per-session `tool_env_t`
(`src/tools/tools.h`): cwd, hashline snapshot store, todo state, persistent shell, jobs, artifact
store, discovery results, and callbacks into the session (subagents, completions, eval bridge,
plan proposals, UI `ask`). Per-tool completeness is tracked in [status.md](status.md) (Tools).

## Registration and wire parity

- `tools_register_builtin()` (`tools_common.c`) constructs the enabled built-ins. Gating follows
  omp's `resolveBuiltinToolPlan()`: `bash.enabled`, `todo.enabled`, `glob.enabled`,
  `grep.enabled`, `astGrep.enabled` (off), `astEdit.enabled`, `web_search.enabled`, `ask.enabled`
  (needs a UI), `find.enabled` (`auto` follows the judge role: on when it resolves first to a native judgment backend),
  `wait` (needs jobs), and `task` (depth below `task.maxRecursionDepth`). `--tools a,b` restricts
  the set. `--no-tools` makes a restricted session (omp's `restrictToolNames`): exactly the built-ins `--tools`
  names (none without it), no MCP, LSP, memory, auto-learn or think tools, no tool commands or special
  tools, no memory instructions or consolidation, no goal or plan mode, and subagents inherit the restriction.
- `install_agent()` (`coding/app.c`) adds the session-level tools: `lsp`, `debug`,
  `checkpoint`/`rewind`, `goal`, `learn`/`manage_skill`, MCP tools, and host tools.
- `tools_finalize()` sorts tools into omp's canonical `BUILTIN_TOOLS` order, then the other host-native tools
  (`think`, `goal`, ...) in registration order, then every non-built-in tool (`agent_tool_t.external`: MCP,
  RPC/library host tools) sorted by name (omp's `presentationOrder`), then the special tools
  (`resolve`, `reject`, `propose`, `report_issue`; SessionTools appends them after the selection), and mounts discoverable tools as bash tool commands. RPC `set_host_tools` and the library's
  tool registration re-run it. The model therefore sees the same tool list, order and
  descriptions as omp.
- Descriptions are omp's markdown (`prompts/coding-agent/prompts/tools/<name>.md`, rendered by
  `tool_prompt()`, `omp://` → `omc://`). Schemas are omp's exact wire schemas written as JSON
  literals (`schema_lit`), including `additionalProperties`. Each tool also carries omp's `strict` flag
  (`TOOL_STRICT` / `TOOL_NOT_STRICT`, [ai.md](ai.md), tool schemas). The `i` intent field is injected
  separately ([agent.md](agent.md#the-intent-field-i)). `tests/parity/request_diff.sh` diffs the
  whole request against omp.

## Tool table

| Tool | omc source | omp counterpart | Notes |
|---|---|---|---|
| `read` | `tools/read.c`, `readfmt.c`, `summary.c`, `web.c` | `tools/read.ts`, `read-archive.ts`, `sqlite-reader.ts`, `read-pdf.ts`, `read-summary.ts`, `read-selector.ts` | Line selectors (`:50` one line, `:50-` onward, `:50-80`, `:-20`, `:raw`, `:conflicts`; continuation hints say `:N-`; a `:raw` read keeps its notices in `details.notes`, except that a model-facing raw read whose every range starts past the end of a non-empty source explains that in the body), hashline headers `[path#TAG]`, structural summaries of whole code files, directories, images, URLs (HTML → markdown), zip/jar/whl/tar/tar.gz/gz members, SQLite tables and rows via an on-disk-format parser (paged totals come from a count that reads at most 50001 rows: past it the footer reads `N+ more rows`, a filtered count runs only on a table under that cap), PDF text, `.ipynb` cells, `<image>?q=<question>` (`coding/imgquestion.c`, omp `utils/image-question.ts`: a vision model answers as text; `images.questionRouting` `auto` tries the vision role, the default role and the active model, then an image model of the active provider, then any, `active` keeps the active model; `models.offline` keeps the active provider; `images.questionTimeoutMs`, `images.blockImages`, the cost cap and a `model_usage` entry of purpose `image-question`; PDF page screenshots and `.svg:img` are not rendered, so `?q=` refuses them), and every internal URL below |
| `write` | `tools/write_bash.c` | `tools/write.ts` | Waits for earlier calls touching the same file. Also `agent://` messages, `proc://` control, and staged `ssh://` writes |
| `edit` (absent under `edit.mode: none`, which also keeps `bash` on) | `tools/edit.c`, `hashline.c`, `patch.c`, `sloppy.c`, `fuzzy.c`, `diff.c` | `coding-agent/src/edit/*`, `crates/pi-edit` | Waits for earlier calls touching the same files. One call edits one repository: sections outside the repository of its first file are refused by name before anything is written. `details.editedPaths` lists the files changed. The mode follows omp's `resolveEditMode` for the session's model: an `edit.modelVariants` entry (longest case-insensitive substring of `provider/id`), else `PI_EDIT_VARIANT` (pins the mode exactly), else `edit.mode`: `sloppy` (default: `@@:open path`, then `@@:find` literal old lines and `@@:rep` (one match), `@@:repn` (every match, whole words for a bare identifier), `@@:before` or `@@:after`; a `…` row captures omitted text and `…` in the new side re-emits it; a backslash escapes a literal header row; blank rows ending a replacement past those ending its find are spacing, not text (one stays when they are all it holds, all stay when they are its only change); every operation matches the original file and an operation overlapping an earlier one is located again in its result; fuzzy matching forgives only whitespace and punctuation and notes approximate and partial-line matches; diff-style `-`/`+` prefixes are dropped when the literal form does not match; update-only `*** Update File:` patches are placed exactly), `hashline` (PUT/CUT/REM/MV ops anchored on the read tag; a rejected op on unseen lines reveals them with two context rows each (80 rows at most, then recorded as seen) and a header-only op lists the op forms; anchors a resend shifted by an earlier op of the call are rebased when every shifted line matches its old content; a settings-derived hashline falls back to `replace` for Kimi, MiMo, MiniMax, DeepSeek, StepFun, Codex Spark, GLM 5.3 Flash and Qwen 3.8 unless `PI_STRICT_EDIT_MODE` is set), `replace`, `patch`, `apply_patch` (Codex envelope). The mode is resolved when the tools are registered, not again on a mid-session model switch. All-or-nothing staging (except `sloppy`, which rejects a failing operation alone and applies the rest: the result is then an error that still carries the applied diff and `details.rejected`), fuzzy matching ladder, numbered diffs, error strings byte-identical to pi-edit. A local update whose write left the file at its pre-image fails with `edit appeared successful but file content did not change on disk: <path>` (omp's post-write disk verification; creates, deletes, moves and ssh:// writes are not checked, and omp's exception for a format-on-write that restores the pre-image does not apply: omc has no format-on-write). Passes the upstream pi-edit fixture suites (`tests/fixtures/pi-edit`). `edit.blockAutoGenerated` refuses generated files (also in `write`); in `sloppy` mode `edit.recoverInlineEdits` turns payloads the model wrote as plain text into an `edit` call. A sloppy call also recovers misformatted payloads (omp f53e423de9): `*** Update File:`, `*** Begin Edit File:`, `*** Begin File:`, `*** Input - File:` or `*** Patch File:` headers (or a `*** Begin` / `*** Input` / `*** Start Patch` wrapper) followed by `*** Find`, and update-only patches of bare `@@` hunks closed by `*** End Patch`, each hunk's old/context lines matching exactly once; recovery never guesses a missing target, creates, deletes or moves files, and a canonical payload keeps such header spellings in its bodies as text. Sloppy follows omp 19.4.8's engine (`crates/edit/src/modes/sloppy`; `sloppy.c` parses, `sloppy_apply.c` locates and applies): `*** Find all` changes every match (whole words for a bare identifier), a Find of a first line, a `…` line and a last line addresses a block and closes at that block's own closing line (not a nested or `} else {` one), `*** Cut` with a later `*** Paste Before`/`*** Paste After` moves whole lines (a failed paste leaves the block in place), and `*** Replace|Delete|Cut|Paste Before|Paste After|Insert Before|Insert After Block: <opening-line prefix>` select a whole syntax block by its literal opener (only in files with a grammar; lines under a body-less block header continue the selector and pick the block the file shows them under; rows quoted between `*** Replace Block` and a `*** Replace` are read as a `*** Find`, and a `*** Replace` right under a body-less `*** Replace Block` restates it). A `*** Cut` above the lines it cuts moves them, `*** Insert Before` and `*** Insert After` under one Find wrap it, a Find and Replace differing only in trailing blank lines change those lines, and an edit the file already shows (its Find gone, its Replace there once) is a note beside other changes or the failure when nothing changes. In a multi-file payload a file whose section does not parse is rejected alone and the other files still apply. Parsing is lenient: an operation that does not parse is rejected alone, a Find without an action is dropped with a warning while its file has other operations (or ignored when an end marker such as `*** End Patch` closes it), and the legacy recoveries apply (⟪old│new⟫ selections, ＋/－ rows, desired text without markers, diff-shaped bodies, punctuation typos, a trailing `all` line under an ambiguous Replace). Identical no-op payloads escalate to `STOP` on the third repeat through the session edit store. Block selectors find the closing line with a string- and comment-aware bracket scanner (indentation for Python/YAML-like files, headings for Markdown) where omp uses tree-sitter; they accept the files omp's extension table names a language for. `magic` (`tools/magic.c`, omp `edit/magic*.ts`, v19.1.1): the model describes changes in words under one `# path` heading per file; an apply model (`edit.magic.model`, a selector or role alias, else the configured `smol` role; `models.offline` keeps it on the session's provider) carries each file's change out on an in-memory draft through a tool loop: it sees the numbered file (`N│text`; an excerpt of the named lines for files of 200+ lines when that leaves out half of it, a head+tail preview when neither fits in half its context window, at 3 characters a token) and calls `search`, `read` and exact `replace` on the draft, up to 12 turns in one 120 s budget. A failed replace comes back with the likeliest cause (copied gutter, whitespace drift, an already-present replacement) while earlier replaces stay in the draft; `DONE` commits the draft as one `replace_all` edit of the snapshot, refused when the file changed meanwhile; `CANNOT: …` on an uninspected excerpt starts over with the whole file. Models without native calls may write them as fenced JSON or Python call lines. A `.json` file that parsed and whose draft stops parsing is sent back with the replace that broke it (tree-sitter-json's grammar, checked against omp 19.1.1; omp's parse guard covers every tree-sitter language, omc's only JSON). Completions run concurrently across files, writes serialized, usage journaled as `magic-edit`. Not ported: the Lark grammar of the freeform wire (omc sends no custom tools); the TUI's live Markdown view of the payload is stream c (`magic_split_sections` is the hook) A write into a sibling worktree of the session's repository (same git common dir, another git dir; paths canonicalized) adds a text block `Edited worktree: <branch> (session: <branch>)` (`… — <file>` per file, `moved a → b` forms for moves; omp checkout-notice.ts); not in magic mode. |
| `bash` | `tools/write_bash.c`, `shell.c`, `jobs.c`, `services.c` | `tools/bash.ts`, `async/*`, `launch/*` (`crates/pi-shell`) | Waits for earlier calls that write or run (a `pty` call for every earlier call). Persistent `bash --noprofile --norc` session (env, functions and aliases survive across calls), with a per-command nonce marker, timeouts and PTY. A call overlapping one that holds the session shell (an auto-backgrounded command) runs in a copy seeded from the state that command started from (`declare -p`/`-f`, aliases, `shopt`, `set +o`, published before each command); what the copy sets stays in it. A leading `cd <dir> &&` / `cd <dir>;` hoists into the cwd (`;` only onto an existing directory). Agent commands run with `LANG`/`LC_ALL=C.UTF-8`. On Linux the shells, named services, user `!` commands, `/loop` conditions, eval kernels and DAP adapters start with `oom_score_adj` 1000 (set in the child before exec, inherited by what they start), so the OOM killer picks them over omc (omp e5a732ed9e). `async: true` jobs, auto-background after `bash.autoBackground.*` (job ids are 1-2 token slugs of the command, `cargo-build`, `sleep`, `-2`/`-3` on collision and never reused in a session: `tools/jobid.c`), named services (`launch.enabled`; with `launch.ownerNotifications: false` they start unowned, so no session gets their exit events unless the call set `notify`). `notify` (a regex; implies `async` for a finite command) reports matching output lines while a job or service runs (`tools/notify.c`, omp `async/notify.ts`): lines within 200 ms batch (50 lines of 400 chars, the rest counted), 30 batches then `stopped` (a job's allowance refills one per 20 s, a service's once per start); batches queue on the jobs and reach the session as one `async-notify` follow-up (injected at the next turn boundary, starting a turn when idle, ending a blocked `wait`); a service's log is tailed by its watcher. A cd target the shell would expand (globs, braces, `$`, directory-stack operands, `~user`) is not hoisted. Each call starts with `set -e` off; a call that leaves a `cd` or `set -e` behind gets `[next call: cwd → <session cwd>, set -e off]` (the status line reports both). Notices are bracketed like omp 19.3's: `[took 1.23s]`, `[exit code 3]`, `[timed out after 30s]`, `[cancelled]`/`[aborted]`, `[timeout clamped: 7200s → 3600s]` (`timeout: 0` means no deadline unless a positive `tools.maxTimeout` caps it; the schema then names that ceiling), `[backgrounded as cargo-build (incoming message), deadline 300s total; result arrives as follow-up; never poll]`, `[shell busy; state not kept]`. The tool takes no `cwd` (omp 558861fbe5): commands start in the session directory, `cd <dir> && …` runs them elsewhere; omc's Windows `powershell` tool keeps `cwd`. `name` without a readiness condition (`ready.log` or `ready.port`) refuses `async`/`timeout`. Every run carries omp's session identity (`PI_SESSION_ID`, `OMP_BASH_SESSION`, `PI_SESSION_FILE`, `PI_TOOL_CALL_ID`; exported on the run line of the persistent shell, in the environment of a spawned one, and of a named service); eval `sh()`, user `!` commands and `/loop` conditions get `PI_SESSION_ID` and `PI_SESSION_FILE` (omp `sessionShellEnv`; empty file without a session file). Leftover processes (`tools/leftover.c`, `coding/leftovers.c`; omp `exec/session-processes.ts`, `session/leftover-processes.ts`): processes tagged `OMP_BASH_SESSION=<session id>@<omc pid>` (/proc on Linux, sysctl on macOS; nothing on Windows) that this omc owns: its own tags and those of an omc that is gone (no process holds the pid, or a newer one reuses it), never another live omc's on the same session; a tagged session leader whose parent is not omc detached itself (`setsid`, a daemon) and is spared with the root above it plus the persistent shell's descendants, minus omc's shells, what a busy shell's running command started and service processes; only roots (a member whose parent is not one), `nohup` when it ignores SIGHUP. With `bash.reapBackground` (default on, forced off in every non-interactive run: print, JSON, RPC, ACP) the main agent gets `system/leftover-processes.md` as a developer message when it yields (each `pid:start` once), and at session end the `&` roots are SIGKILLed with their process trees; `nohup` ones and what descends from them survive, also when the session shell's process group goes; with reaping off a shell teardown kills only the shell and its running command, so `cmd &` servers outlive the run. `o2ctl services add <name> <pid|%job>` / `ls` / `stop <name>` (a session command defined on each run's line while `launch.enabled`, served by `services_o2ctl`; a `%job` resolves through the shell's `jobs -p`) adopts a running process as a service without restarting it: watched by pid, its stdout (else stderr) file linked as `output.log`, stopped by SIGTERM to its tree then SIGKILL to its family, never relaunched, ` — adopted` in its status line |
| `wait` | `tools/write_bash.c`, `jobs.c` | `tools/wait.ts` | Waits for background jobs, services or agent replies. With nothing new a wait returns after the ladder's 5 s, a back-to-back one after the top window: 4 m, or the session's prompt-cache lifetime less 1 m (up to 10 m) when longer, for job/service and reply waits alike. `wait.idleTimeout` (`ladder`, a duration such as `90s`/`30m`/`1h30m`, or `none`) replaces the ladder for job and service waits: one fixed window, or none (only a finished job or service, a message, steering or an interrupt ends it); reply waits keep the ladder. The description is rendered for the mode when the tool is built. |
| `grep` | `tools/grep_glob.c`, `text/search.c`, `text/regex.c` | `tools/grep.ts` (`crates/pi-natives`) | Rust-regex syntax, gitignore-aware parallel search. Port of grep.ts: the path-utils scope pipeline (`;`/`,`/whitespace lists, JSON-array paths, `!glob` exclusions, `path:N-M` ranges, exact-file / fan-out / common-base walks), grouped `# dir/` `## file#TAG` tree (flat `[path#TAG]` for one file), `grep.contextBefore/After` context (0/0 by default), 10-per-file / 50-single-file caps, 20-file pages (`skip`), 2000-match cap, 512-byte windowed lines, 50 KB head cap; a cross-line match gets one numbered row per line (rows outside a `path:N-M` range hidden); rows are sanitized; hashline rows count as seen only when the byte cap keeps them; binary files (NUL bytes) are skipped in walks and named in `Binary files also match …` when their content matches, while a named file is searched as text. Model text byte-identical to omp |
| `glob` | `tools/grep_glob.c`, `text/walker.c`, `text/glob.c` | `tools/glob.ts` (`crates/pi-walker`) | Port of glob.ts: mtime-ordered (ms, then path bytes) matches rendered with `formatGroupedPaths` (`format_grouped_paths`), `!glob` entries exclude matching files and folders (a matched folder is not entered; one without `/` matches at any depth, one with `/` is rebased onto each search root, as grep does; only exclusions globs cwd; a real `!name` path is still globbed), `limit` (any positive integer, clamped to 200; the clamp shows on the result-limit notice, `[200 results limit reached (limit=N clamped to the max of 200)]`), `/` aliased to cwd, missing-path notes. grep, glob, ast_grep and ast_edit refuse a scope that resolves to a filesystem root (`/usr/..`, `../../..`, `C:\`) with `root-search-refused.md`; its whole-disk advice drops omp's builtin opt-in flags (`find -allow-root`, `rg --allow-root`), which real find and rg do not have. The walker honors `.gitignore` everywhere (pi-walker), not only inside repositories |
| `find` | `tools/find.c` | `tools/jfind/*` | Port of omp's jfind cascade: keyword extraction, eligible-file filters, lexical prior, filename / sketch / verify judge waves through the judge role chain (`evalhost_judge`; `find.verifyModel` is tried first for verification), hit cutoff `find.hitThreshold` (0 < τ ≤ 1, default 0.2); a `path` naming one file skips the filename and sketch waves and verifies every window of it, or refuses a file it cannot judge whole (over 320 KB, a line over 8 KB, more than 40 passages); omp's report text and `FindToolDetails` The call has a wall-clock budget, `find.timeoutMs` (20000, an integer 1000-600000); a no-hit result notes when passages were verified in fewer files than were eligible (`not exhaustive: …`), and the stats line reads `listed N · scored N filenames · read N files (…) · verified N passages · …`. |
| `ast_grep`, `ast_edit` | `tools/astgrep.c` | `tools/ast-grep.ts`, `ast-edit.ts` (`crates/pi-ast`) | Bracket-aware token-tree matcher with ast-grep metavariables (not tree-sitter). `ast_edit` stages a proposal that is applied by `resolve` or discarded by `reject` |
| `todo` | `tools/todo_ask.c` | `tools/todo.ts` | Port of todo.ts: phased task list (`pending`/`in_progress`/`completed`/`abandoned`), lenient args re-validated with omp's `Invalid todo arguments: …`, missing-`op` inference, omp error texts |
| `ask` | `tools/todo_ask.c`, `text/htmlform.c`, `ui/formdlg.c`, `ui/forms/` | `tools/ask.ts`, `tui/src/html-form/*`, `tui/src/tools/ask.ts` | Waits for every earlier call. One HTML `<form>` (`{html}`), parsed by a from-scratch HTML tree builder (`hf_parse`); opened whole through `tool_ui_t.form` (TUI form dialog, ACP elicitation) or walked field by field through `select`/`input`/`editor` (RPC). Returns `ask-result.md`: `User answers:` + the form data as `JSON.stringify(data, null, 2)`, then `Option notes:` lines for notes on chosen options (TUI form only; pasted note images are not ported), details `{answers: [{name, question, answer}], notes?: [{name, question, option, value, text}], timedOut?}`; `ask.timeout` (off in plan mode) submits the current values. The dialog's signal is the run's abort or a message the user steers in (`agent_tool_steering_signal` with source `user`, polled by a watcher thread; peer IRC and asides leave the form open): a steer closes the form without cancelling the turn and the result is the error `Ask interrupted by message`, or in the TUI `Ask interrupted by message. Answers the user gave before it:` with the answers changed from the form's defaults and the notes on chosen options (the form's givenAnswers); an aborted turn reads `Ask input was cancelled`; a cancel by the host (RPC/ACP client) aborts the run as before. Only with a UI that can answer |
| `web_search` | `tools/websearch.c`, `tools/web.c` | `web/search/*` | With `providers.webSearchProviderChoice` on (default off) the schema offers `provider`: `auto` plus the search families of the configured `web` chain; a named family runs only its own chain entries (falling back within the family, never outside it), skips the X reorder, stays behind `providers.webKeyless` and the 429 cooldown (only `omc search --model` bypasses those). `details.failures` lists providers that failed before the one that answered. `web/keenable` runs keyed (`KEENABLE_API_KEY` or a stored credential) or, on explicit selection only, keyless; it parses `site:` and date operators itself, because omc has no central query post-filter (`web/search/query.ts`). A space-separated value (`site: example.com`) is taken only when it fits (a hostname, a date), so prose like `host: tgrep` stays in the query. omp's `web` role chain (modelRoles.web, else web/parallel, web/hosted, web/exa, …); hosted search grounding of chat models (Anthropic, OpenAI API (`providers.openaiExternalWebAccess: false` sends `external_web_access: false`), Codex, Gemini, xAI; `web/hosted` = the session model's `webSearchModel` swap, then the session model) and engines (Parallel: keyless `mcp.parallel.ai/mcp` or the GA `v1/search` with `max_chars_total` 100000; Brave, Tavily, Exa: `exa.searchMode` `lite` sends `type: "lite"` with 500-char highlights, `full` sends `type: "auto"` with per-result summaries and synthesizes an answer from up to 3; DuckDuckGo, Perplexity, Kimi Code, Z.AI, SearXNG via `searxng.*`, Sofya via `SOFYA_API_KEY` or a stored `sofya` key: phrases and `-` exclusions kept, `site:`/`-site:` as include/exclude_domains, `after:`/`before:` as a closed freshness range); fallback note and failure texts like omp; omp's `formatForLLM` result text. A source snippet over 240 characters is cut in the text; the full ones are saved once per search as a session spill, and the text ends with a raw `local://<N>.log` line range per shortened source (`ws_link_full_excerpts`). `omc search` uses the same code. Requests honor `OMC_PROVIDER_URL_REWRITE` (tests) |
| `task` | `tools/task.c`, `coding/agents.c` | `task/*` | Subagents ([agent.md](agent.md#subagents-and-background-jobs)); spawn feedback + `Tip:` / `Coordinate:` advisories, post-return progress frames |
| `eval` | `tools/eval.c`, `coding/evalhost.c`, `assets/eval_kernel.py` | `tools/eval.ts`, `eval/*` | Waits for earlier `eval` calls and calls that run commands. Persistent Python kernel (below), started with omp's filtered environment (an allowlist plus `LC_`/`XDG_`/`PI_`, provider API keys never, extra names and prefixes from `eval.envPassthrough.names`/`.prefixes`); not registered when no Python is found |
| `lsp` | `lsp/lsp.c` | `coding-agent/src/lsp/*` | 14 actions (definition, references, hover, symbols, diagnostics, rename, code_actions, capabilities, ...); 55 bundled server definitions (`assets/lsp-servers.json`) plus `lsp.json`/`lsp.yml`. File actions go to the first server that advertises the method (static capability or registration), else the first that started; a method-not-found answers "No configured language server for .ext supports <action>". Servers whose root marker is not in the cwd at load (monorepo packages, a manifest created later, one above a cwd that is a project subdirectory) join on the first file looked up whose nearest ancestor up to the filesystem root holds a marker (binaries from the nearer of that project and the cwd first); a file outside the cwd looks for a marker up to the filesystem root and gets its own project's servers (resolved per marker directory from PATH, rebuilt when another server's marker appears there, never shared with another project or the cwd's list); "no server" says why (no marker, binary not on PATH). `rename_file` keeps a bare `new_name` beside the source and says when no server rewrites imports; `rename` opens every file its edit touches that the server did not have open and asks again, so ranges come from disk text rather than a stale index (omp 63506a4795); `status` names an unusable rustup proxy. A server that never begins a `$/progress` counts as loaded 2 s after its first opened document (else progress ends the load, or the 15 s fallback); the initialize handshake is bounded by the call's deadline (under 300 s, else 30 s), a failure reads `Failed to initialize LSP server <command>: <cause>` (`The operation timed out.` when the call's deadline cut it short, which is not remembered as a failure) and the launcher's process group is terminated at once; an aliased TypeScript install (`.bin/tsc` from another package) gives typescript-language-server `initOptions.tsserver.fallbackPath`. Headless runs use plain ✓/⚠/✗. Not ported: the per-user LSP mux, off-target location notes (`completeness.ts`), workspace-symbol non-provider skipping, DAP adapter stderr A server idle for `idleTimeoutMs` (lsp.json/yml; default 15 min, `0` or negative keeps it) with no request in flight shuts down; a checker runs every minute while no LSP operation is running, and the next call starts the server again. |
| `debug` | `dap/dap.c` | `tools/debug.ts`, `dap/*` | Waits for every earlier call. DAP client, one active session, 28 actions; bundled adapters (`assets/dap-adapters.json`) plus `debug.adapters` |
| `checkpoint`, `rewind` | `coding/app.c` | `tools/checkpoint.ts` | Off by default ([agent.md](agent.md#checkpoint-and-rewind)) |
| `goal` | `coding/goal.c` | `goals/tools` | Goal mode only |
| `learn`, `manage_skill` | `coding/autolearn.c` | `tools/learn.ts`, `manage-skill.ts` | `autolearn.enabled` |
| `advise` | `coding/advisor.c` | `advisor/*` | Only inside the advisor's own agent |
| `think` | `tools/think.c`, `coding/app.c` | `tools/think.ts` | `externalThinking` on a model that can suppress reasoning: forced on the first request of each user turn, every request sends forceReasoningOff |
| `mcp__<server>_<tool>` | `mcp/mcp.c` | `mcp/*` | One per MCP server tool |
| host tools | `modes/rpc.c` (`set_host_tools`), `lib/omc.c` (`omc_register_tool`) | `modes/rpc/host-tools.ts` | Executed by the embedding program |

omp tools with no omc implementation (`security_scan`, `ida`, `context_notes`, `new_context`,
the hindsight/mnemopi memory tools, `yield`, `browser`, `computer`, `tts`) are
listed in [status.md](status.md). Their names stay in `BUILTIN_ORDER` so ordering remains canonical.

## Tool commands (`tools/toolcmd.c`, `tools/toolcli.c`)

This ports `tools/tool-commands.ts`, `exec/tool-cli.ts`, `exec/tool-command-host.ts`, `tools/resolve.ts` and
`tools/report-tool-issue.ts` (omp v19 replaced the `xd://` devices with them). With `tools.commands` on (the default)
and `bash` active, *discoverable* tools are taken off the request's top-level tool list and run as bare commands
inside a `bash` call:

| Command | Effect |
|---|---|
| `<tool> --help` | usage derived from the tool's live JSON schema (required scalars are positionals, every leaf a `--flag`, nested objects `--a.b`, `-j/--json` merges a raw object, `@FILE` / `-` merge a JSON object or bind text) |
| `<tool> args…` | argv parsed against the schema (usage errors exit 2), validated like a normal call (a mismatch returns the help text), approved, executed; text goes to stdout (stderr and exit 1 on error), images to stdout as Kitty graphics; the bash result carries them as PNG blocks and saves each to `$TMPDIR/omc-image-<Bun.hash>.<ext>` with an `Image saved: <path>` line after the output (omp `utils/image-temp.ts` names them `omp-image-…`) |
| `resolve <reason>`, `reject <reason>` | apply or discard a staged preview (`ast_edit`) |
| `propose <title>` | plan-mode approval ([agent.md](agent.md#plan-mode)); while it waits on the user's verdict the bash call's deadline is paused (`proc_opts_t.paused`) and its auto-background wait holds, a queued message included, then restarts its threshold (a zero threshold backgrounds first) |
| `report_issue <tool>: <report>` | automated-QA report, recorded locally to `autoqa.jsonl` after consent and never sent anywhere; identifiers (`local://` names, credentials, URL credentials, emails, UUIDs, non-loopback IP and MAC addresses, long opaque IDs) and the home directory and login name are redacted first, and a `tool` over 128 bytes is cut (its line kept atop the report) |

Every dispatch is recorded on the bash result as `details.toolCommands` (`{tool, mode: help|execute, exitCode, args?,
tier?, inner?}`, in invocation order). Without `bash` (or with `tools.commands` off) every tool is an ordinary tool, and
`resolve`/`reject` (while `ast_edit` is active) and `propose` (in plan mode) are presented top-level. A direct call by a
mounted command's exact name still runs it. Doc topics moved to `help://<tool>/<topic>` (`read`, with line selectors).
Every live frame of the call carries the dispatches so far (`toolcmd_run_on_change` re-emits the frame when one
starts, progresses or finishes), and the bash card (`ui/tools/tc_shell.c`, port of tui `tools/tool-commands.ts`) draws
each as a nested card between the command and the Output section: an executed command through the wrapped tool's own
renderer (its parsed args as the call, `inner` as the details; the generic card without args), `--help` as one
`✔ <label>: --help` row, the label the mounted tool's (else `server/tool` for MCP names). A call that is one simple
invocation of one executed command (`isSoleInvocation`) gives that card the whole output and drops the Output section.

**How a call reaches omc.** omp runs its own shell engine with the session commands built in; omc runs the real
`bash` (AGENTS.md). Each `bash` call that has tool commands begins a run (`toolcmd_run_begin`): the persistent shell
gets one function per command name, defined on the wrapper line right before the command file is sourced
(`proc_opts_t.shell_preamble`, so the command's own line numbers stay as written), that execs
`omc __tool-command <socket> <run> <name> "$@"`. That helper (handled first thing in `omc_main`) sends
`{run, name, argv, cwd, stdin?}` (stdin only when argv holds a bare `-`) over a private unix socket
(`$TMPDIR/omc-tc-*/s`, one listener per process) and prints the tool's stdout/stderr and exit status like a command
would. Functions are ordinary shell functions: they work in pipelines, `&&` chains, loops and subshells, but not in
child processes (`xargs`, `bash -c`), and not under `pty` (a line naming one is refused there). An auto-backgrounded
command keeps its run until its shell run ends; a run whose call is over answers `<name>: command is no longer
available`. Approval: a line made only of tool commands is read tier; each command passes its own approval
(`hooks.approve_tool`) when it runs.

The default mounts are `ast_grep`, `ast_edit`, `debug`, `lsp`, `checkpoint`, `rewind`, `github`, `gitlab` (with
`gitlab.enabled`) and MCP tools. `todo`, `ask`, `grep`, `web_search` and `yield` stay top-level (omp's `TOOL_COMMAND_KEEP_TOP_LEVEL`), as do
`bash` itself and any tool named explicitly in `--tools`. The system prompt carries inline help sections and a
catalog (`tools.commandDocs`: `inline`/`builtins`/`catalog`, `tools.commandInline` globs; 48,000-character budget,
10,000 per tool, 200-character descriptions for third-party tools); mounted MCP tools are listed once, in the
`## MCP Tool Commands` append part with their catalog summary. When the mounted set changes mid-session
(`coding/xdnotice.c`) the UI shows `toolCommands: Tool commands: added …; removed …` (`tools.commandNotices`) and the
next user prompt carries a hidden `tool-command-mount-notice` naming the net change the model has not seen yet.

A mounted MCP server with more than `mcp.namespaceThreshold` tools (default 12; `0` disables) presents as one
`mcp-<server>` command (omp 67cd01da3c, `mcp/namespaces.ts`, `tools/mcp-commands.ts`): its tools (sanitized, the
server prefix stripped) split into prefix groups (`auth_*`, `cloud_*`) when at least two non-verb prefixes of three or
more tools cover half the server; `mcp-<server> [<group>] <command> ARGS` runs one tool through the usual dispatch under
that command path, `<group>_<command>` and dashes for underscores also resolve, `--help` works at every level
(`prompts/tools/mcp-command-help.md`, `mcp-command-group-help.md`) and an unknown word exits 2. The catalog, route
guidance, `/tools` and the mount notices list the `mcp-<server>` command (summary `mcp-command-summary.md`) instead of
its members.

Not ported: the eval shell bridge's tool commands (omp `eval/shell-bridge.ts`) and the eval-side MCP namespaces.

## Internal URLs

`read` (and `write`/`edit` where noted) accept these schemes. They are resolved in
`read_execute()`, `tool_resolve_path()` / `tool_resolve_internal_url()` (`tools_common.c`) and
`tools/vurl.c`. The system prompt's "Internal URLs" section is generated by `internal_url_docs()`
from omp's `prompts/internal-urls/*.md`, listing only what the session can serve.

| URL | Served by | Meaning | omp |
|---|---|---|---|
| `skill://<name>[/file]` | `tools_common.c`, `read.c` | the skill's `SKILL.md`, or a file inside its dir (no escape); located, unbounded | `skill-protocol.ts` |
| `rule://<name>` | `read.c` (`read_rule`) | the rule body without its frontmatter (virtual resource) | `rule-protocol.ts` |
| `local://<path>` | `tool_resolve_path` | per-session scratch dir `<session dir>/<id>/local` (plans live here); paths clamped to the root; read/write/edit | `local-protocol.ts` |
| `memory://root[/…]` | `coding/memory.c` | local-backend memory files | `memory-protocol.ts` |
| `agent://<id>[/json/path]`, `agent://all` | `read.c`, `vurl.c`, `coding/agents.c` | subagent outputs (a published, current `<id>.md` is located; JSON paths, progress and superseded outputs render through `vurl.c`); `write` sends a peer message (result `details.message`: `op`, `from`, `to`, `receipts`) | `agent-protocol.ts` |
| `history://[<id>]` | `vurl.c`, `coding/transcript_view.c` | subagent transcripts: omp's budgeted transcript view (numbered turns, grouped read/glob/grep/find runs with merged path trees, per-kind detail; to fit a budget, blocks too large for it alone drop first, then from the middle outward; bare = user and assistant text whole, one line per call, thinking and results left out; `?budget=` (≥ 500; compacts the visible kinds, still no thinking or results), `?detail=` (`brief` sets every visible kind, `user:full,call:brief` overrides named kinds; thinking only on a per-kind request and never for a reader whose classifier refuses reasoning), `?turns=` (`3`, `3,5`, `-1`)); checked against omp 19.2.1 on mock sessions | `history-protocol.ts`, `session/transcript-view.ts` |
| `session://[<id>]` | `session_url.c`, `coding/transcript_view.c` | past conversations of the project: bare = `# Recent Sessions` table (id, title, age; 30 rows); `<id>` (full or unique prefix, this project first, then every project) = history://'s transcript view with session:// option errors; byte-identical to omp 19.4.0 for the listing and errors | `session-protocol.ts` |
| `git://…` | `git_url.c` | repository overview (working tree summary, 20 local branches, worktrees), `status` (`?untracked=`, `?path=`), `log[/<rev>\|<a..b>]` (`?limit=` 1-200, `?path=`, `?grep=`), `commit/<rev>` and `diff[/staged\|/unstaged\|/<base>\|/<a..b>\|/<a...b>]` (numstat + patch, `?stat=1`, `?path=`; patches past 64 KiB spill to `local://<N>.log` up to 64 MiB), `branch/<name>`, `tag/<name>`, `show/<rev>:<path>` (a file or directory at a revision without checkout; binary blobs, images and PDFs go through the file pipeline) over the git CLI (omp's vcs natives use the same forms for reftable repos); mutable views are numbered without a snapshot anchor, `show` and full-sha commits/ranges are immutable; `help://read/urls` carries the route reference | `git-protocol.ts` |
| `proc://[<id>[/…]]` | `vurl.c`, `jobs.c`, `services.c` | jobs, agents and services: listing, status, output streams, `stdin`, `kill`, mode | `proc-protocol.ts` |
| `mcp://<resource-uri>` | `read.c`, `mcp.c` | MCP resource read (the server owning the URI answers) | `mcp-protocol.ts` |
| `mr://`, `mr://[<host>/<group…>/<project>/]<iid>[/diff[/i\|all]]` | `tools/mr.c`, `tools/gl.c` | GitLab merge requests through `glab`: recent listing (`?state=&limit=&author=&reviewer=&label=&source_branch=`), an explicit project's listing, MR overview with discussions (`?comments=0&unresolved=1`), changed files and diffs (advertised, with `mr-reference.md` in the URL reference, only with glab on PATH) | `mr-protocol.ts`, `gl-view.ts` |
| `attachment://N` | `coding/imgattach.c`, `tools_common.c` | the file behind the newest message's `Image #N` (the attachment notice's path, else a session blob) | `attachment-protocol.ts` |
| `pr://[owner/repo/]N[/diff[/i\|all]]`, `issue://[owner/repo/]N` | `tools/github.c` | GitHub REST; repo defaults to the cwd's github.com remote; token from `GITHUB_TOKEN`, `GH_TOKEN` or `gh` | `issue-pr-protocol.ts` |
| `ssh://[user@]host[:port]/path` | `tools/ssh.c` | remote UTF-8 text (≤1 MiB) and directory listings through OpenSSH (ControlMaster unless `ssh.multiplexing: false`, `BatchMode=yes`, hosts from `ssh.json`); byte-exact staged writes; read/write/edit | `ssh-protocol.ts` |
| `cfg://[namespace\|setting][/save]` | `cfg_url.c` | settings view over omp's registry (`assets/config/settings-registry.json`): tree, namespace, setting detail with source; writes need the top-level TUI and the user's approval (runtime override, `/save` → config.yml) | `cfg-protocol.ts` A record setting's write is a patch: only the entries it names change, `null` removes one, the prompt and result show just those entries (previous value as the restoring patch); `/save` keeps the global record's other entries; a session write that would remove an entry the config files supply fails before asking (`cfg-entry-configured.md`). |
| `conflict://N[/ours\|theirs\|base]`, `conflict://*` | `conflict.c` | git conflict blocks registered by `read` (window footer, `<path>:conflicts` index); `write` splices the block (`@ours`/`@theirs`/`@base`/`@both`) | `conflict-protocol.ts` |
| `omc://[doc]` | `read.c` | the embedded README and `docs/*.md` (omp's `omp://`) | `omp-protocol.ts` |
| `help://[tool[/topic]]` | `read.c` | a session tool's doc topics (`help://read/sources`, `help://eval/judge`; `help://<tool>` lists them); line selectors page a doc | `help-protocol.ts` |
| `http(s)://…` | `tools/web.c` | page as reader markdown, `:raw` for the original | `tools/read.ts` URL path |
| `file://…` | `tool_resolve_path` | plain path | |

**Located reads** (omp `read.ts` `LocatedRead`). A file-backed scheme (`skill://`, `memory://`,
`agent://` with a published output, `attachment://`, `local://`) resolves to its backing file and `read_located()`
reads that file through the filesystem pipeline (`read_path()`) under the URL's identity, with the scheme's spec:

- *immutable* (all but `local://`): no hashline header or `N:` anchors (`resolveFileDisplayMode({immutable})`; line
  numbers only with `readLineNumbers`), no conflict scan; a file over 50 KB gets the `[Backing file: … Use <url>:raw:1-3000
  …]` notice, and a bare `:raw` of one is refused with omp's `Unbounded raw read blocked for <url> …` notice.
- *unbounded* (`skill://`): read whole through the in-memory builder (entity `file`, no summary, no result limits,
  `[N more lines in file. Use :N to continue]`); a non-`:raw` read starts with `[Skill file: <backing path>]`.
- *unspilledPages* (`local://`, where spills live): pages keep the full page budget and are never spilled.
- in-body hints (`Line N is beyond end of file … Use <url>:1 …`, `more lines in file`, budget / omitted-line notices,
  the column-cap selector) name the URL; the summary footer names it too.
- details: `meta.source = {type: internal, value: <url>}`, `contentType: text/markdown` for a Markdown backing file,
  `resolvedPath`, `displayContent` / `rowPrefixes` / `fileSize` / `truncation`, and `displayTarget` for `memory://` and
  `local://`, in omp's key order.

`rule://` and `omc://` are virtual resources paged by the in-memory builder (`[N more lines in resource …]`, details
`{resolvedPath?, contentType, totalLines, rowPrefixes, displayContent, meta.source}`). In the TUI, every read that
renders full (an internal URL, a Markdown resource) is omp's `readToolRenderer` card (`tc_files.c` `read_full_card`):
a Markdown cell or a code cell numbered from `displayContent`, an Output section with `⟦Resolved path: …⟧` and the
truncation warning, and a framed `✘ Read <url>` card for an error.

Block context (omp `buildLineEntriesWithBlockContext`): a numbered page (hashline or `readLineNumbers`, not `:raw`, not
plain rows) of a file up to 4 MiB or of an in-memory source that shows less than the whole text also shows the hidden
line opening or closing each `()`/`[]`/`{}` pair it cuts, with a `…` row across every gap; those rows count as seen for
hashline edits. omc has no tree-sitter, so the boundaries come from omp's lexical bracket fallback (shared with edit
diffs' enclosing-bracket rows, `block_context_mark` in `diff.c`): indentation blocks (Python bodies, YAML) and syntax
nodes whose first and last lines belong to different bracket pairs (an `if` with an `else` arm) get no boundary rows
where omp's tree-sitter adds them.
A multi-range read of a larger file joins its range blocks with a blank-line-framed `…`.

Not ported: the `history://` read frame (omp names the subagent's session file in a hashline header and numbers the
lines; omc subagents keep no session file, so the transcript comes plain), `omp://` as an alias of `omc://`, and the
routed `proc://` / `cfg://` read cards.

## Tool approval

`tools/approval.c` ports omp's `tools/approval.ts`, `approval-cache.ts`, `approval-targets.ts`,
`search-approval-targets.ts`, every tool's `approval` / `formatApprovalDetails` / `approvalCacheTargets`
declaration and the bash approval patterns. The gate itself is `hook_approve_tool` in `coding/app.c`
(omp's `ExtensionToolWrapper.execute`): the agent loop calls it through the `approve_tool` hook once the
arguments validated, right before the tool runs, so the user approves exactly what executes.

**Resolution** (`approval_resolve`, omp `resolveApproval`): the tool's own decision (tier `read` /
`write` / `exec`, optional policy, override, reason, policy key), then the user's
`tools.approval.<tool>` (`allow` / `prompt` / `deny`, case-folded), then the mode
(`tools.approvalMode`: `always-ask` and `always-ask-cached` approve read, `write` read+write, `yolo`
everything; default `yolo`), then `tools.restrictedFolders`, which turns any non-deny result into a
per-call prompt. In yolo a tool's override prompt (critical bash) is ignored; a tool's own deny
(`skill://` writes: "`<scheme>:// URLs are read-only`") and a user deny win everywhere.
`--auto-approve` / `--yolo` force yolo; `--approval-mode <mode>` is a runtime override.

| Tool | Tier |
|---|---|
| `read` | read (an `ssh://` path, or a legacy PDF image member `x.pdf:page2.png`: exec) |
| `write` | the target's write tier: plain path write, `local://`/`agent://` read, `cfg://`/`conflict://`/`vault://` write, `proc://`/`ssh://` exec, other registered schemes deny |
| `edit`, `ast_edit` | the strictest write tier over every target (and move destination) |
| `resolve`, `reject`, `propose` / `report_issue` | read / write |
| `bash` | exec (read for a line made only of session tool commands, each of which passes its own approval); `bash.patterns` (`*` globs: `allow` must match the whole command without shell control, a `#` comment, `{a,b}` brace expansion, a `!`/`time` prefix or a glob in the command name (`$'…'` is literal; matching is linear-time), `deny`/`prompt` any segment, with a `deny` on any segment outranking another segment's `prompt`; operator (non-project) `deny`/`prompt` rules outrank a project-layer `allow`; an `allow` also matches after leading `NAME=value` assignments whose exact names its `env` list or `bash.allowedEnvVars` names, and `deny`/`prompt` segments match with or without leading assignments; a `prompt` rule's reason wins over a critical pattern; project and `--config` overlay lists prepend onto the global one, `[]` resets, runtime overrides replace; entries with `path`/`paths`/`pathPrefix`/`pathPrefixes` apply only under that tree, inline or through nested `patterns`/`values`/`items`), a line made only of tool commands skips `bash.patterns` and the critical patterns; the critical patterns (`rm -rf` of `/`, system directories, home roots or macOS `/private` paths, `--no-preserve-root`, `sudo rm`, `curl … \| sh`, `mkfs`, `dd of=/dev/…`, fork bomb, `reboot`, `nc -e`, …) |
| `grep`, `glob`, `ast_grep`, `find` | read (exec when a path names `ssh://`) |
| `github`, `gitlab`, `debug`, `lsp` | read for their read-only ops/actions, else exec (`lsp`: write) |
| `goal` (`get`), `learn` (project scope, no local backend), `todo`, `ask`, `wait`, `checkpoint`, `rewind`, `web_search` | read |
| `goal`, `learn` (global / skill / local backend), `manage_skill`, MCP tools | write |
| `eval`, `task` and any tool that declares nothing | exec |

**Prompting**: a call that resolves to `prompt` asks through `tool_env.ui.approve` (the TUI dialog,
`ui/approval.c`). Without a UI (print mode, RPC, subagents) it fails with omp's text
(`Tool "<t>" requires approval but no interactive UI available.` + options, or the restricted-folder
variant); a deny is `Tool "<t>" is blocked by user policy.` / `… by tool policy.\nReason: …`; a user
denial is `Tool call denied by user: <t>`. A prompt the mode raised can be approved "for this session"
(key = subject + tier). In `always-ask-cached`, a call with cache targets (the file, folder or search
tree it touches; public `http(s)` reads have none) offers grants instead: *Approve Directory* (the one
folder covering every target, listed in the prompt: up to 24 entries, 200 scanned), *Approve File* /
*Approve*, each "for this session" or, with the *Remember across sessions* toggle, in
`<agentDir>/approval-cache.json`. A grant covers its tier and the tiers below; a folder grant covers the
folder's own entries, never subfolders; a recursive search has its own tree key. `/forget-approvals`
clears every grant. Every wait is recorded in the session file (tool-approval-records.ts): a
`tool_approval_requested` custom entry (`toolCallId`, `toolName`, `approvalMode`, `reason?`, `requestedAt`) is on
disk before the prompt opens (the file is created if no assistant message wrote it yet), and
`tool_approval_resolved` (`approved`, `reason?`: `denied by user`, `approval aborted`, `no interactive UI available`,
`resolvedAt`) ends it. An ACP permission wait is journaled the same way: requested before `session/request_permission`
goes out, resolved once on every exit (the client's answer, `Permission request cancelled`, an unknown option).

**ACP** (`modes/acp.c`, omp `#wrapToolForAcpPermission`): `bash` (resolved with `always-ask` unless the
yolo mode was configured explicitly or `--auto-approve` given) and edits that delete or move a file ask
the client with `session/request_permission` (`Allow once` / `Always allow` / `Reject` /
`Always reject`, title = the command's first 80 chars, `rawInput`, `$ <cmd>` content, absolute
locations); "always" answers persist per session and cache key; a client approval also satisfies the
inner gate. Rejections read `Tool call rejected by user (<t>)` (or `(preference)`).

**Tool interceptor** (`tools/interceptor.c`, omp `tools/tool-interceptor.ts`; `toolInterceptor.enabled`, default
off): after the deny check and before any prompt, `toolInterceptor.rules` (default: one rule per entry of
`prompts/judge/tool-interceptor.json`, which steers `eval` away from wrapping read/write/shell/glob work) can block
a call. A rule targets `tools` (names or `*` globs; the policy key counts too), optionally only `whenPolicy:
prompt|allow` and only while its `suggestedTool` is active. A `pattern` alone (a JS regex with `flags`) blocks on a
match against eval's code, bash's command, or the primary string arguments and the arguments as JSON; a `question`
asks the judge role in one batched request (a `pattern` then only prefilters) and blocks at `threshold` (0.7). The
first blocking rule in order wins; question rules fail open (no judge, an error, or `judgment.attemptTimeoutMs`).
A block reads `Tool "<t>" is blocked by tool policy.\nReason: <message>` (` (Suggested tool: \`<t>\`)` when the
message does not name it). The list is path-scoped (`path`/`paths`/`pathPrefix`/`pathPrefixes` with nested
`rules`) and higher layers prepend; a list of only scoped entries keeps the defaults. Under ACP it runs before the
client is asked. Not ported: the `validateRaw` errors for malformed rules (they never fire).

Not ported: `bash.allowCompoundCommands` (per-segment `&&` chains), provider safety checks (computer use), extension `tool_approval_*` events,
the Cursor bridge's own approval path, RPC `extension_ui_request` prompts (RPC has no UI: prompts fail
like print mode; WP-15).

## Output capture and artifacts (`tools/outsink.c`, `tools/artifacts.c`)

These port omp's `OutputSink` (`tui/src/tools/streaming-output.ts`), `output-meta.ts` and
`session/artifacts.ts`, so bash, eval and read results are byte-identical to omp's:

- `sanitizeText`: UTF-8 repair, ANSI/OSC/DCS/APC stripping, C0/C1 removal, CR/CRLF → LF.
- Per-line cap `tools.outputMaxColumns` (768 bytes) with a `…` marker and a `local://N.log:raw:L-L`
  recovery notice.
- Head window `tools.artifactHeadBytes` plus a rolling tail within
  `tools.artifactSpillThreshold` (50 KB). The middle is elided as `[…Nln elided…]` with a
  `Read local://N.log for full output` notice (`[raw output: local://N.log]` on a capped bash result).
  Once output passes the spill threshold, the tail window is cut to `tools.artifactTailBytes` (20 KB) and each of the
  head and tail windows to `tools.artifactTailLines` (500) lines (omp d41848a506). Bytes past the head window close it,
  so a later chunk never lands ahead of the tail (omp 7739966d35). A numbered row the cut hides or shortens is not editable
  (`edit_store_forget_cut_rows`): an edit there asks for a read first.
- `proc://<id>/kill` (`job_kill_report`): a kill waits up to 2 s for a shell child (SIGTERM, SIGKILL after 1 s) and reports how it
  ended with its last output; that report is its only delivery. A job that outlives the kill is listed as still running and
  delivered later. A task job's agent is killed with it. A service that fails before it is ready makes its launch an error.
- Spills (omp b279532036 folded `artifact://` into `local://`) are the files `<N>.log` at the session's `local://` root
  (`<session file minus .jsonl>/local`, or `$TMPDIR/omc-local/<session id>` without a session file), read, listed and
  written like any `local://` file. Ids are a per-session counter shared with subagents (they adopt the parent's store
  and `local://` root); each id's file is created exclusively, so a model-written `N.log` is skipped, never clobbered.
  A bash/eval call claims its id on the first overflow (omp 4fa93996d4), so output that fits inline leaves no file. Files are capped at `tools.artifactMaxBytes`, and the session directory
  (spills included) is copied recursively when a session is forked or moved. Old sessions' `artifact://N` links are
  not migrated.
- `tool_postprocess_result()` (the `after_tool` hook) spills any oversized result from any tool
  the same way and writes omp's `details.meta`.

### Read page budget and the write projection guard

`read` pages through the budget of omp's `collectLineWindow`: `max(50 KB, lines * 512)`, capped by the spill threshold less
the row-prefix reserve. A numbered page charges a line cut to `tools.outputMaxColumns` the UTF-8 bytes of its cut display
(stray bytes count as 3-byte U+FFFD), `:raw` reads and a cap of `0` charge source bytes. A first line that neither form
fits gets the partial preview (`Showing line N (partial, …)`), or the "Hashline output requires full lines" refusal. A
leading context line that leaves no room for the requested line is dropped (retried from the requested start). The
column notice names the byte cap when the first cut line is larger than one raw read returns. Raw and
past-the-4-MiB-cap multi-range reads budget each range and append `[Range A-B stopped before line N at the … read budget.
Use :N-B to continue]` (`:raw:N-B` for a raw read). A comma-separated range the line limit cuts says so in the same words. Spill reads (`local://<N>.log`) keep full-width lines and multi-range
spill reads share one budget (`max(50 KB, min(Σ range lines, 3000) * 512)`): the continuation names every range not read,
and a line larger than the whole budget gets `[Line N is …, exceeds the … read budget. Use local://N.log:raw:N-N to read it
byte-capped]`. omc holds the whole file in memory, so the streaming display-head logic of omp (`prefixLines`) has
no counterpart.

`write` refuses a payload that ends with a read notice when it would lose content (`read_projection_refusal`): a truncation
notice whose shown payload is shorter than the file, or any column-cap clause (a cut line ends in `…` in place of its tail).
Matching is exact (`out_is_column_truncation_notice`, `out_has_column_truncation_clause`): bracketed, with a stated cap and
unit.

### Job intents and captions

A bash job keeps the call's `i` intent as one line of plain text with home paths shortened (`job_clean_intent`). `/jobs`,
`/jobs full`, `proc://` listings, the wait card and `wait` results (omp `buildJobResult`: `## Completed`, `Intent:`,
`Label:`, `Delivery:`, `## Still Running`) lead with it ahead of the raw command line. The `Delivery:` line says how the
result reached the call: `delivered by this wait — it finished while you were waiting.` for a job that settled after
the call began, else `handed over by this snapshot (it finished <age> before this call) — this snapshot superseded its
queued completion push.` (settled jobs are delivered at the next turn boundary, so an earlier one always had its push
queued). `/jobs full` also asks the `widget`
role's model (role, then the `smol` defaults, first with a credential; `models.offline` keeps the chain on the requesting
session's provider) for a one-line caption of each running command that
ran 15 s and needs explaining (`job_caption_needed`), at most two requests at once and once per job; the caption shows on a
later listing, under the intent, while `async.widgets` is on. omp also requests it when a job's widget is shown; omc has no
job widgets, so `/jobs full` is the only trigger. Requests are off-transcript `model_usage` entries, purpose `job-caption`.

## Images in eval (`coding/media.c`, `coding/imagegen.c`)

`media.image.gen(prompt, …)` and `media.image.edit(images, prompt, …)` are globals of the Python kernel while `media.enabled` is on (the
default) and some image model can run: `media_availability()` asks the `image` role chain (explicit entries, the session model's
`imageModel`, the session model itself when it carries the hosted image tool, then the role defaults) for one with a login, on the
session's own provider only under `models.offline`. `default` means a call may leave `model` out, `explicit` that it must name one.
Then the eval description lists `media`, and `help://eval/media` and `help://eval/media.image` document it.

The host sends the methods of each group with every cell and the kernel adds or removes `media`; it passes the arguments on as written
(`__prelude__`), and `media.c` binds them, heals aliases and spellings, and reports what it changed or dropped in `adjustments`. A
call is approved as `media` (write tier, `tools.approval.media`), once per call. Images are saved under `$TMPDIR/omc-media/<call>/` or at
`output_path`, whose extension picks PNG, JPEG or WebP, and up to four are shown to the model. Transports: openai-images, openrouter-images,
google-generative-ai, and the Responses `image_generation` tool of OpenAI and Codex. omp's hosted fal models, speech, audio, video, meshes
and jobs are not in omc. In the composer `@int:media` inserts the `help://eval/media` mention; sending it turns `media.enabled` on for the
session.

## Eval kernel protocol (`tools/eval.c`, `assets/eval_kernel.py`)

The kernel is a persistent Python process started as `python3 -u -c <embedded source>` (interpreter
from `python.interpreter`, else `python3`/`python` on `PATH`; each candidate must be Python 3.9+). At startup it keeps private
duplicates of its stdin/stdout pipes for the protocol, points fd 0 at `/dev/null` and fd 1 at fd 2.
Anything user code, C extensions or subprocesses print lands on the stderr pipe, which the host
captures as raw cell output, so stray output can never corrupt the framing.

Newline-delimited JSON on the private channel:

```
kernel → host   {"type":"ready"}
                {"type":"call","id":M,"name":"read"|"__judge__"|…,"args":{…}}
                {"type":"cancel","id":M}
                {"type":"result","id":N,"stdout":"…","error":null|"…","images":[…]}
host → kernel   {"type":"exec","id":N,"code":"…"}
                {"type":"reply","id":M,"ok":true,"value":…} | {"type":"reply","id":M,"ok":false,"error":"…"}
```

- A host reader thread owns the read side. Each bridge `call` runs on its own worker thread, so
  concurrent helper calls (`asyncio.gather` over `judge()`) never block each other.
- `tool.<name>(...)` calls session tools (also edit's wire alias `tool.apply_patch`); a FREEFORM tool (edit in
  hashline/apply_patch/sloppy/magic mode) takes its raw text as `{input}`. Bridged calls are programmatic
  (`tool_ctx_t.programmatic`): a `:raw` read and a web page come back whole, and `read()` asks delegated URLs for `:raw`.
  Each bridged call is validated against the tool's schema and passes the same `before_tool` and approval checks as a call
  of the model (`bridge_admit`), so a tool that is denied or needs an answer is no way around them. Bash jobs such calls
  leave running are recorded in the cell's `details.backgroundJobs`, which a resumed session reads.
  `checkpoint`, `rewind` and `yield` are left out of the bridge's tool names and refused (they need direct tool
  events). Every session tool but an MCP one pauses the cell deadline while it runs. Session helpers go through
  `coding/evalhost.c`:
  `completion()` handles (default/smol/slow tiers, `schema` via a forced `respond` tool) with
  `wait()`/`.status`/`.cancel()` (`wait()` of settled handles returns their kept results; `raise_errors=False` reports a lost
  handle in its own slot), `judge()` typed choice/bool/score answers (text judge with keyword
  prompts, `coding/judgment.c`, or native judgment APIs), `judge_batch()` host-owned async batches,
  `budget`, and `output()` over `agent://` outputs. Also `%load`, `%pip`, `%time`, `!cmd`, figures
  and printed images.
- `sh(command, timeout?)` runs a command in the session cwd to completion on a persistent bash of the eval tool's own
  (`tools/eval.c` `__shell__`, apart from the bash tool's shell): output capped at 16 MiB, a non-zero
  exit or timeout raises `ShellError`.
- Interrupts (timeout or abort) send SIGINT and cancel the cell's in-flight calls. A kernel that
  doesn't answer within 5 s is killed. Waiting on helpers pauses the cell deadline. The kernel-restart notice is
  keyed by session id: a session switched away from (its kernel released) and back reports the loss; only `reset`
  forgets it.

omp's JS/Bun eval runtime and the `agent()`/`workpool()`/browser preludes are not implemented and are
not advertised in the description.

A kernel that died (crash, kill, out-of-memory, or a cancel/timeout that ended it) is replaced on the next call; the first
cell on the replacement opens with `[Python kernel restarted; earlier state gone]`, once per
replacement. A `reset` gives no notice. `CompletionHandle.attempts` lists the candidates tried so far, without waiting:
`{model, effort, outcome, error?}`; omc tries one candidate (no completion fallback chain yet).

## MCP client (`src/mcp/`)

Subagents share the parent's connections, each with its own view of the tools (`agent_t.mcp_scope`,
`mcp_open_tool_scope`): a tool a server adds while a call to it runs reaches a session only once that session's own
call to the server completes (the call waits for the refresh it provoked, and the session re-registers its tools at the
next turn boundary). A new view starts from its spawner's. Tools present at connect, and tools a server adds while no
call to it runs, every session sees.

- Transports: stdio (`command` + `args`, a reader thread per server), streamable HTTP (`url`,
  `type: http|streamable-http`) and legacy SSE (`type: sse`). Servers stay per session (omp's daemon-shared MCP
  host is out of scope), but they are spoken to as omp's host speaks to them (protocol.ts, host/peers.ts):
  - Era probe: stdio opens the `initialize` session first (strict servers such as rmcp exit on any other first
    request), sends `notifications/initialized`, then asks `server/discover` (with the request `_meta`) and waits up to
    250 ms: a discover answer listing `2026-07-28` in `supportedVersions` (with `capabilities`) makes it a modern server,
    anything else keeps the handshake-era session (one process, where omp's host probes on a throwaway one). A server
    that refuses `initialize` still gets `server/discover`: a discover answer or a 2026-07-28 error (-32020/-32021, or
    -32022 unless its `data.supported` is a list of strings naming a handshake-era revision: `2025-11-25`,
    `2025-06-18`, `2025-03-26`, `2024-11-05`) means a modern server, else the initialize error is the connect error.
    Streamable HTTP POSTs `server/discover` first (an answer without `2026-07-28` is handshake-era); a 400/404/405 or a
    JSON-RPC error falls back to the handshake, and so does -32022 listing a handshake-era revision under any status; anything
    else (an OAuth challenge, an outage) is the connect error. A modern request answered by an error status whose body
    is a JSON-RPC error (not 401/403) fails as that JSON-RPC error, the status its cause (`#statusError`). Legacy SSE
    always handshakes. omp's host re-probes a modern unit whose server later refuses with -32022; omc probes on every
    connect and caches no era, so there is no verdict to expire.
  - Handshake era: `initialize` with protocol `2025-11-25`, `roots` capability, then `notifications/initialized`; the
    negotiated version rides on HTTP requests as `MCP-Protocol-Version`.
  - Modern (2026-07-28): no session; every request's `_meta` carries `io.modelcontextprotocol/protocolVersion`,
    `clientCapabilities` and `clientInfo`; HTTP adds `MCP-Protocol-Version`, `Mcp-Method` and `Mcp-Name`
    (`name` of tools/call and prompts/get, `uri` of resources/read, Base64-wrapped when not plain ASCII) and never
    sends `Mcp-Session-Id`. Capabilities, instructions and serverInfo come from the discover answer. `tools/call`,
    `prompts/get` and `resources/read` answered `input_required` are retried with `inputResponses` and the echoed
    `requestState`, up to 8 rounds. List changes arrive on one `subscriptions/listen` stream (stdio: notifications
    tagged with its id; HTTP: the listen POST's SSE response on a thread of its own).
  - A request declares exactly the capabilities of the asks it can answer: `roots` always, and `elicitation.form` for
    a tool call or an `mcp://` read whose session can show a form (the TUI, `--mode rpc-ui`, an ACP client with form
    elicitation; never print/JSON mode, tool calls in plain RPC or subagents). An `elicitation/create` ask
    (`src/mcp/elicit.c`, `src/coding/mcpelicit.c`) is decoded to form mode (unknown keys dropped; URL mode, a required
    field it does not define or a repeated `oneOf` choice fail the call), drawn as an HTML form through the session's
    `formDialog` (the message's inline Markdown as emphasis/code, choices as selects labelled by `oneOf` titles or
    paired `enumNames`), and the submitted data typed back and checked against the schema: a breaking answer reopens
    the form with the problem and the draft. Answers are `accept` with the content, or `cancel` when the form is closed,
    times out or the user sends a message; an aborted call fails. omc has no Decline button (a declined ACP form reads
    as `cancel`), and MCP prompt commands declare no elicitation (they expand on the TUI thread, which cannot block on
    a form). A `-32021` refusal names the capabilities in its `data.requiredCapabilities`.
  - `roots/list` (and the roots input) answer the project directory as one `file://` root.
  - Not ported: result caching by `ttlMs`/`cacheScope` (each session lists afresh), resource subscriptions through
    `subscriptions/listen` (`resources/subscribe` is a handshake-era request), `Mcp-Param-*` headers from tool
    schemas. clientInfo is omp's own, `omp-coding-agent`/`1.0.0`, in both eras (initialize and request `_meta`).
- Config discovery (project first, then user; `mcp_discover_config`): `.omc/mcp.json`,
  `.omp/mcp.json`, `mcp.json`, `.mcp.json`, `.claude/.mcp.json`, `.claude/mcp.json` and `<agent dir>/mcp.json`.
  Other agents' user-level configs (`~/.claude.json`, `~/.cursor/mcp.json`, ...) and the Cursor / VS Code project
  files are not read since omp 19.3 (55237d7e69); the first-launch offer below copies their servers over.
- Servers connect in parallel at session start (`mcp.startupTimeoutMs`). Their tools become
  `mcp__<server>_<tool>` (mounted as bash tool commands by default) and their instructions are appended to
  the system prompt. A server that connects, reconnects with new instructions or disconnects proposes a head fold
  ([agent.md](agent.md#committed-request-heads-srccodingheadc)): while the prompt cache is warm the committed head
  keeps the instructions and route guidance it rendered, and a hidden `mcp-instructions-notice`
  (`prompts/system/mcp-instructions-notice.md`) names what was added, changed or withdrawn since the head and the
  notices still in context; it rides with the next user prompt, or is steered in at the run's next step boundary (with
  the pending tool-command mount and tool-roster notices) when the change landed mid-run
  (`app_take_mcp_instructions_notice`). Like omp's `MCPTool`, a tool keeps the server's description (else `MCP tool from <server>`),
  its input schema goes through `normalizeSchemaForMCP` and the wire pass ([ai.md](ai.md), tool schemas), and it is
  never sent strict (`strict: false`). Resources are read through `mcp://`. Subagents share the parent's connections.
- A failed tool call returns omp's `formatMCPToolFailure` block (`src/mcp/mcperr.c`, `mcp/errors.ts`): `MCP failure`,
  server, tool, transport, stage, failure class, retryable, the sanitized message, code, trace id, bounded and
  credential-redacted JSON-RPC `data`, and the next step. A retryable connection-class failure gets one reconnect and
  replay (`isRetriableConnectionError`, which also covers an expired HTTP session: `Unknown or expired session`, as a
  JSON-RPC error or HTTP status); a stdio server that exits mid-call reports its exit code and is never replayed.
- Arguments (tool-bridge.ts `omitUnusedOptionalArgs`): an optional property left as `""` or `{}` is a harness
  placeholder and is not sent, unless the property's schema pins `""` (an `enum`, a `const`, or a non-empty
  `pattern`) and validates it as a whole; a pattern that does not compile fails that validation.
- Deadlines (timeout.ts `resolveMCPRequestDeadline`): handshakes and listings use the configured timeout
  (`OMP_MCP_TIMEOUT_MS`, else the server's `timeout`, else 30 s). A `tools/call` without a configured timeout gets
  10 minutes, raised to the wait its own arguments ask for plus 30 s (`timeout`, `timeout_ms`, `timeoutInSeconds`,
  `wait_seconds`, ...; a bare `timeout` reads as seconds up to 1000) and restarted by `notifications/progress` for its
  `_meta.progressToken` (the request id) up to one hour; a configured timeout is a hard cap. A timed-out stdio/SSE call
  sends `notifications/cancelled` (`Request timed out after Nms`). Progress is not displayed (omc has no MCP progress
  rows).
- OAuth for remote servers (`mcp/oauth.c`, port of `mcp/oauth-discovery.ts` and `oauth-flow.ts`):
  RFC 9728 resource metadata → RFC 8414/OIDC metadata → RFC 7591 dynamic registration (`client_name` `Codex`,
  `application_type` `native`; a rejected registration or a missing endpoint fails with omp's `OAuth provider requires
  client_id, …` diagnostic naming the endpoint, status and first body line, passed through `/mcp reauth` unchanged.
  omp instead goes on clientless after a non-`unapproved_client` rejection and only fails if the authorize endpoint
  asks for a client id) (or a configured client) → authorization code + PKCE with the RFC 8707 `resource` indicator, through the
  shared login engine. Credentials are stored in `auth.json` under `mcp:<server url>` and refreshed
  automatically; a credential keeps the grant's `scope` (the token response's, else the authorize request's), which
  each refresh repeats and a refresh response's scope replaces. The authorize request asks for the configured
  `oauth.scope` (exact), else the 401 challenge's `scope` (MCP scope selection: it may add `offline_access`), else the
  resource's `scopes_supported`; an `insufficient_scope` challenge never sets the baseline. `omc mcp login` probes the
  server anonymously for that challenge, as `/mcp reauth` does. A token response without `expires_in` gets a
  one-hour guess (`expiresInferred`). Each connect rereads `auth.json`, so a login another process saved is used. A
  stored login that can no longer authorize a request is not sent: one its authorization server refused on refresh
  (`invalid_grant` and the like) is replaced by a `refused` row that every process honours until a new login, and
  one expired at a lifetime the token endpoint named with no refresh token is skipped (a guessed or unrecorded
  lifetime keeps the token sent). The server is then tried without credentials: connected, the TUI warns once per
  reason `MCP <name> connected without credentials: <reason> (/mcp reauth <name>)`; refused (401), the connect error
  is that reason. Managed with `omc mcp list|login|logout` and `/mcp reauth|unauth`.
- `mcp.enableProjectConfig` (on) gates every project-level source; a server named in the user
  `mcp.json` `disabledServers` list or set `enabled: false` is not connected; the user `enabledServers` list
  overrides `enabled: false` (never the denylist). A disabled project entry still shadows a same-named user entry.
  `/mcp enable` writes `enabled` on the first config holding the server (its source, project, user) and clears the
  denylist entry, force-enabling a server no config holds; `/mcp disable` clears the force entry and denylists a
  server no config holds. Only a native `mcp.json` entry is written: a server discovered from another tool's config
  toggles through the user lists, never by copying its definition into the user config. A server held off by the
  denylist is never reported as already enabled, and disabling one a leftover allowlist entry would revive clears it.
- `platforms` (OMP-specific: native `.omc`/`.omp` files, `mcp.json`/`.mcp.json`; Claude Code's configs ignore it): the
  `process.platform` values a server runs on (`aix android cygwin darwin freebsd haiku linux netbsd openbsd sunos
  win32`; a list naming anything else is ignored, so the server runs everywhere). On another OS the server is skipped
  without starting and `/mcp list` shows it under **Other platforms** (`◌ skipped: configured for …, not <os>`). The
  entry's own `enabled: true` does not outrank `platforms`; `/mcp enable <name>` does, through the user `enabledServers`
  list, and `/mcp disable` takes that allowlist entry back off.
- `mcp.allowedServers` (`--only-mcp a,b` for one run): while non-empty, only the discovered servers with these names
  load; the other filters still apply to them. `mcp.acpServers`: ACP sessions load only the client's
  `session/new.mcpServers`, plus the on-disk servers named here (a client server of the same name wins).
- Manager (`mcp.c`): servers are refcounted and named by the tool bridges, so `/mcp reload`,
  `reconnect`, `enable`/`disable` replace connections without invalidating tools in flight. Per
  server it keeps the initialize capabilities and serverInfo, the tool / prompt / resource / template
  catalogs, the connection state (connecting, connected, disconnected) and the subscribed URIs. A
  server still connecting after the startup window keeps connecting; its tools bind when it is ready.
- Tool cache (`toolcache.c`, port of `mcp/tool-cache.ts`; on for the session manager, off for ACP client
  servers like omp): every successful `tools/list` is stored in `<agent dir>/mcp-tool-cache.json` as
  `{"<server>": {version: 1, configHash, tools, expiresAt}}` (SHA-256 of the config's sorted-key JSON without
  omc's `_source`/`_provider` annotations, 30-day TTL, expired entries pruned on write). A server still
  connecting when the startup window closes gets its cached catalog as deferred tools (`cached_tools`,
  registered by `mcp_register_tools` like live ones): the bridge resolves the server by name, waits for the
  connection (`waitForConnection`, up to the server timeout, Esc aborts), tries one reconnect when it failed,
  then calls. The next tool sync swaps in the live catalog (`#replaceServerTools`); a reconnect with the same
  config keeps the cached catalog until then. The TUI shows omp's `toolCommands: Tool commands: added …` line for them
  at startup and the late `Connected to MCP server` status once the running turn's refresh settles.
- Print mode waits for MCP startup before the first turn (`mcp_wait_startup`, up to `OMP_MCP_TIMEOUT_MS`,
  default 30 s), binds the tools, and warns `MCP server "x" not ready after Nms` / `failed to connect: …;
  its tools are unavailable for this run.`; `OMP_MCP_REQUIRE_READY=1` exits 1 with
  `Error: MCP servers not ready: …` instead of prompting.
- Server notifications: `notifications/tools/list_changed`, `prompts/list_changed` and
  `resources/list_changed` re-list that catalog (on a worker thread); prompt changes show up in the
  MCP prompt commands immediately (ACP re-sends `available_commands_update`). With
  `mcp.notifications` on, every connected server that supports `resources.subscribe` is subscribed to
  its resources, and `notifications/resources/updated` for a subscribed URI is debounced
  (`mcp.notificationDebounceMs`) and delivered to the TUI session as omp's `[MCP notification] N
  resource(s) updated: …` user message (a follow-up while a turn runs, else a new turn).
- Prompt commands (`mcp_map_prompt_arguments`): `name=value` tokens go by name when the name is declared or could be one (any other
  `=` belongs to a value), the rest fill the declared arguments in order; a missing required argument fails before the request
  with the command's usage.
- Config files (`mcpcfg.c`, port of `mcp/config-writer.ts`): the user file is `<agent dir>/mcp.json`,
  the project file `<cwd>/.omc/mcp.json`; atomic writes with `$schema` first; server-name and
  config validation with omp's messages. `/mcp add` (wizard or quick add), `remove`, `enable`,
  `disable`, `unauth` and `reauth` write them. omc keeps OAuth credentials url-keyed, so a signed-in
  server is saved without an `auth` block.
- `/mcp` in the TUI is `src/ui/mcpcmd.c` (+ the add wizard, `mcpwizard.c`); RPC/ACP use the text
  handlers in `src/coding/slashmcp.c` (one-off connections for `test`/`resources`/`prompts`).

## SSH hosts (`ssh.json`)

`tools/ssh.c` owns the `ssh.json` writer (`ssh_config_*`, port of `ssh/config-writer.ts`): user
`<agent dir>/ssh.json`, project `<cwd>/.omc/ssh.json`. `/ssh add|list|remove` (TUI: `ui/sshcmd.c`;
RPC/ACP: `coding/slashmcp.c`) and `omc ssh` share it; `ssh://` reads the same files plus the legacy
`ssh.json` / `.ssh.json` in the project root (listed as read-only "Discovered" hosts).

## LSP client (`src/lsp/lsp.c`)

JSON-RPC over stdio to language servers chosen by file type from `assets/lsp-servers.json` (omp's
definitions) merged with user `lsp.json`/`.lsp.json`/`lsp.yml`. Servers start lazily and are shared
with subagents. A server whose root holds a Python venv (`.venv/` or `venv/` with `pyvenv.cfg`) starts with it
activated (`VIRTUAL_ENV`, its `bin`/`Scripts` first on `PATH`). Operator-only switches (a project config layer cannot
set them, `settings_operator_get`): `lsp.projectConfig: false` loads user-level config only (no cwd `lsp.*`, project
config dirs or project `lsp.servers`), `lsp.localBinaries: false` resolves binaries from `PATH` only, and
`lsp.workspaceDiagnostics: false` refuses `diagnostics` with `file: "*"`. Workspace diagnostics run the project's checkers (`cargo check`, `tsc --noEmit`,
`go build`, `pyright`); `tsc` is resolved like a server binary (project `node_modules/.bin`, then `PATH`, never `npx`), and
without one the TypeScript check is reported skipped. `lsp_after_write()` syncs written files and returns diagnostics, which are appended to
write results (`lsp.diagnosticsOnWrite`, on) and to edit results only with `lsp.diagnosticsOnEdit`
(off by default, like omp). The wait is `lsp.diagnosticsWaitMs`.
A `code_actions` request's context carries only the diagnostics at the request: those covering the symbol's
position, else those with content on the requested line; with neither line nor symbol, the whole file's.
Timeouts follow omp's `resolveLspTimeouts`. A request a server cancels with ContentModified (-32801) is retried up to six
times, each after a pause (0 to 800 ms) and the project load, within the first attempt's budget (never
`workspace/executeCommand`). A failed lookup or an action that applied nothing (`details.success: false`) is a tool error. A
symbol missing from its line names the nearest lines that hold it. `code_actions` waits for fresh diagnostics when the
cached ones are older than the open document or missing, for at most half the time left; `apply` without a query takes the
only action or the server's one preferred action. `reload` rereads the config, resolves again the projects earlier files
led to, and stops the clients whose server changed (`refresh_config`). rust-analyzer is started as the program behind
rustup's proxy (`rustup which`), and an empty lookup in a file no crate contains says so.
Both the LSP and DAP readers use `src/core/rpcframe.c` (omp `jsonrpc/message-framing.ts`): headers are capped at
16 KiB, exactly one numeric `Content-Length` up to 256 MiB is accepted, a header block without one is dropped as
stdout noise, and anything else ends the reader with a MessageFramingError ("LSP connection closed: …" / "DAP
connection closed: …" for the requests in flight).

## DAP client (`src/dap/dap.c`)

The `debug` tool drives one active Debug Adapter Protocol session (launch/attach, breakpoints,
stepping, stack, scopes, variables, evaluate, ...). Adapters come from
`assets/dap-adapters.json` plus the `debug.adapters` setting, and are selected by `fileTypes`. A
reader thread handles events. The e2e suite runs it against a scripted adapter
(`tests/e2e/mock_dap.py`).

## Adding a tool

1. Implement `agent_tool_t *tool_<name>_new(tool_env_t *)` in `src/tools/`. Use omp's description
   file via `tool_prompt()` and omp's exact schema via `schema_lit()`. Set `strict` as omp's tool declares it,
   `effect` when omp's tool declares one (else its approval tier stands for it), and wait on the earlier calls of the
   batch it depends on at the top of `execute` (`tools_wait_*`, `tools/earlier.c`) as omp's tool does.
2. Add it to `CTORS` and gating in `tools_common.c` (and `TOOL_META` for label/summary). Keep
   `BUILTIN_ORDER` canonical.
3. Report failures with `tool_result_error()` using omp's wording. Put renderer data in
   `details` in omp's shape so the TUI card (and omp's card on a shared session) render it.
4. Add a card renderer in `src/ui/tools/` ([tui.md](tui.md)), an e2e check in
   `tests/e2e/run.sh`, and a request-parity check if the wire changes.
5. Update [status.md](status.md) and this file.

### Images in `read`

Images are recognized by magic bytes (PNG, JPEG, GIF, WebP), never by extension (a `.png` holding text reads
as text). Files over 20 MB fail with `Image file too large: <size> exceeds 20.0MB limit.`; an image that does not
decode fails with `<path> is not a decodable <mime> image: Image: decode failed`. Otherwise the image is
normalized for the model unless `images.noAutoResize` is on (default off) and the result is the text note
`Read image file [<mime>]`, ` (displayed as <mime>)` when re-encoded, and on a size change
`[Image: original WxH, displayed at wxh. Multiply coordinates by S to map to original image.]`, followed by the
image block. Models without image input get `Image metadata:` (MIME, bytes, dimensions, channels, alpha)
instead. SVG rasterization (`:img`), HEIC/AVIF via ffmpeg, video frames and `?q=` image questions are not
implemented.
