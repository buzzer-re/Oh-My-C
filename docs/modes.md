# Run modes

`omc_main()` (`src/cli/cli.c`, omp `cli.ts`/`main.ts`) routes argv to a subcommand or to the launch
command, which creates one `app_t` and hands it to a mode in `src/modes/`. Every mode drives the same
session runtime ([agent.md](agent.md)). They differ only in how input arrives and how events leave. For
which commands are complete, see [status.md](status.md) (Modes & UI).

## Command line

`omc --help` and `omc <command> --help` print omp's help layout (USAGE / ARGUMENTS / FLAGS / EXAMPLES /
COMMANDS, then the environment and tool notes) listing only what omc implements.

```
omc [flags] [messages...]           interactive (TUI); each message is its own prompt; @file / @image args
omc -p [flags] <messages...>        print mode (piped stdin leads the first prompt; no TTY implies print)
omc --mode json -p <prompt>         print mode, JSON event lines
omc --mode rpc | rpc-ui             JSONL RPC on stdin/stdout (rpc-ui: the ask tool and tool approvals ask the client)
omc acp | --mode acp                Agent Client Protocol on stdio
omc <command> [args]                subcommand (see below)
```

Routing (`src/cli/args.c`, port of `cli-commands.ts resolveCliArgv`): a registered command name or alias
runs it, even behind leading launch flags (`omc --cwd x models` → `models`, launch-only flags dropped);
omp's plugin verbs (`list`, `remove`, `marketplace add …`) and omp commands omc does not port (`stats`,
`plugin`, `commit`, `session`, …) are refused with `error: …` (exit 1) instead of
reaching the model as a prompt; everything else is the launch command (`omc launch <words>` forces that).

Launch flags (`src/cli/args.c`, port of `cli/args.ts` + `flag-tables.ts`; `--flag=value` everywhere,
`--` ends options): `--model`, `--smol/--slow/--plan` (or `PI_SMOL_MODEL`/`PI_SLOW_MODEL`/`PI_PLAN_MODEL`;
runtime `modelRoles` overrides), `--preset <name>` (a saved model preset's roles replace the whole `modelRoles`
record and its `defaultThinkingLevel` the setting, as runtime overrides applied before `--smol/--slow/--plan`; a missing
or malformed preset stops the launch with exit 1), `--models a,b` (scope: a remembered default resolved within it, else its first model,
starts a fresh session at that entry's explicit `:level` (else the remembered role's); an explicit `--model` in the
scope without a level of its own starts at its entry's level, one outside the scope keeps its own), `--provider`, `--api-key`, `--thinking`, `--goal`, `--plan-yolo[-into]`,
`--system-prompt`, `--system-prompt-template <file>` (a Jinja-style template, docs/agent.md "Prompt templates",
replacing the bundled one and rendered leniently; one that does not compile fails the launch; a project or agent-dir
`SYSTEM_TEMPLATE.md` is discovered like `SYSTEM.md` and falls back to the bundled prompt with a warning when it does not
compile; failing those, the `systemPromptTemplates` setting maps
model substrings to template files, longest match wins, a missing, empty or broken file keeps the bundled prompt), `--append-system-prompt`, `--cwd`, `--mode`,
`--config` (repeatable), `-p`, `-c`, `-r/--resume [id|path]` (no value: the session picker; Esc prints
`No session selected`), `--restore <session>` (resume, then go on with the interrupted turn:
`src/coding/restore.c`, reading the branch's entries like omp's exit-diagnostics.ts, so a trailing eval runtime snapshot
after a finished answer, an older release's false abort over one, or a recorded normal exit leaves the session as it
is; a turn the host's SIGTERM/SIGHUP cut off is labelled interrupted on the way out, a quit or Ctrl+C stops it; once the
retry runs, each background bash job the branch shows running with no outcome is reported as a failed job, "its outcome
is unknown", delivered after the retried run), `--session-dir`, `--no-session`, `--fork`, `--tools`, `--no-tools`, `--no-lsp`,
`--untrusted-project` ([security.md](security.md)),
`--hide-thinking`, `--advisor`, `--skills <globs>` (`skills.includeSkills`), `--no-skills`, `--no-rules`,
`--no-context-files`, `--export <session> [out]`, `--no-title`, `--print-thoughts`, `--max-time 600|10m|1h`
(runs stop at the deadline), `--warn-cost` / `--max-cost` (`session.warnCost` / `session.maxCost`:
`src/coding/costgate.c`, one gate per session tree: subagents check it before each request, the cap is read on each check so one set mid-run applies to running subagents at once, and skill description compression is gated and counted too; a refused request ends print mode with exit 3), `--auto-approve`/`--yolo`,
`--approval-mode`. omc extras (not in the help): `--plan-mode`, `--max-turns`. Unknown flags and bad enum
values exit 2 with omp's `Error: …` lines.

Commands (`src/cli/commands.c`; parsed by `src/cli/cmd.c`, a port of pi-utils `Command.parse` over
node:util `parseArgs` strict mode, with its `error: … / USAGE / Run \`omc <cmd> --help\`` reports):
`acp`, `agents unpack`, `auth export|import`, `completions bash|zsh|fish` (+ hidden `__complete`),
`config list|get|set|reset|path` (`--json`, `--scope global|project`), `grep`, `login [provider]`,
`models [ls|find|refresh|<provider>]` (`--json`, `--kind`), `read`, `render-system` (the system prompt a fresh session
here sends, built like a launch in memory with MCP discovery settled: `-p` print mode's, `--model`,
`--system-prompt-template`, `--no-project`/`--no-skills`/`--no-rules`; `--tool-prompts` / `--tool <name>` print tool
prompts instead), `search` (`q`, `web-search`), `setup
[python]` (no component: the first-run wizard), `ssh add|remove|list`, `token <provider>`, `update [-c|--check] [-f|--force]` (omc's GitHub releases; see
[release.md](release.md#updating-omc-update)), `worktree
list|clear|add` (`wt`), `migrate`. Hidden omc extras: `mcp list|login|logout`, `export <session> [out]`,
`sessions`, `logout`, `glob`, `bash`, `version`, and `__omc_worker_auto_update` (the `update.auto` worker).

## Interactive (`modes/interactive.c`)

This ports omp's `InteractiveMode`. The UI thread runs the TUI ([tui.md](tui.md)). Prompts run on a
worker thread (`worker_main`; `retry_main` for F5 / `/retry`, after `app_retry_prepare` on the UI thread, else
`Nothing to retry`; `btw_main` for `/btw`), and agent events are
posted back to the UI thread. While a run is active, input typed in the composer is queued as steering
or follow-up (`steeringMode`, `followUpMode`, `interruptMode`). Esc aborts the run (and pauses an active
goal). Ctrl+C clears the input or exits. Background jobs that settle while the session is idle wake it
through `app_t.wake`. When a turn settles, and after every transcript replay (resume, `/tree`, session switch), the
status row shows omp's idle `F5 to retry` hint (`ui_sync_retry_hint`, `syncRetryHintRow`) if the last turn died on
a tool call; a loader (working, retry countdown, compaction) replaces it. A tool replay drops the previous run's card
for the re-executed call (`toolcard_prior_evict`, omp `#priorTurnToolComponents`); a call this run already
streamed (a read in the read group included) keeps the prior card, so a provider that reuses call ids across turns
does not lose earlier cards.

If no model is configured on a terminal, the TUI still starts so that `/login` and `/model` can fix
it, as omp does. A fresh agent dir shows the setup wizard (`OMC_SKIP_SETUP`/`OMP_SKIP_SETUP`,
`startup.setupWizard`). Slash commands come from one registry (`src/coding/slashcmd.c`, omp's
builtin-*.ts metadata filtered to what omc implements): `/name args` or `/name:args`, aliases
(`/models`, `/rewind`, `/q`), commands without allowArgs fall through to the model when given
arguments, and bare `exit`/`quit`/`q` quit an empty session (`input.bareExitOnEmptySession`;
`input.bareSlashCommands` extends this to every command with an Enter-twice confirm). RPC `prompt`
and ACP `session/prompt` run the builtins that have a text-mode handler (model, effort, advisor,
compact, shake, handoff, retry, memory, rename, fresh, pin, move, wt, add-dir, remove-dir, dirs): RPC answers `{"agentInvoked":false}` and emits
`command_output` frames, ACP streams the output as `agent_message_chunk` and ends the turn;
`get_available_commands` and ACP's `available_commands_update` (sent after session/new and
session/load) list those builtins, then (first name wins, builtin aliases reserved) `skill:<name>` for every
skill (`skills.enableSkillCommands`, hint `arguments`), MCP prompt commands (`<server>:<prompt>`,
source `mcp_prompt`) and file commands (source `file`, hint from `argument-hint`).

Non-builtin commands (`src/coding/commands.c`, port of omp's slash-command capability,
extensibility/slash-commands.ts and config/prompt-templates.ts):
- **File commands** are `commands/<name>.md` from the providers in omp's priority order: native
  (`<cwd>/.omc|.omp/commands`, then `<agentDir>/commands`), Claude Code (`<cwd>/.claude/commands` unless
  `commands.enableClaudeProject: false`; recursive, nested files also as `dir:name`), installed
  plugins (`<plugin>:<name>`), `.agent[s]/commands` (walk up to the repo root, then `~/`), OpenCode
  (`.opencode/commands`), and the bundled `/init`. Other agents' user-level commands are not read (omp 55237d7e69). Frontmatter: `description` (else the first body line, 60 characters), `argument-hint`
  / `argumentHint`, `side: true`; OpenCode honours `name` (and, like omp, take the description from
  the body). `disabledProviders` and `disabledExtensions: [slash-command:<name>]` apply (`skill:<name>` hides a
  skill); a non-empty project or `--config` `disabledExtensions` adds to the global list, an empty one replaces it,
  and `enabledExtensions` (merged the same way) re-enables ids a list disables (omp 19.4.11). The body renders as a
  lenient template (renderArgTemplate) with `args` (a list), `ARGUMENTS` and `arguments`; `$1`…, `$@`, `$ARGUMENTS`
  and `$@[start:len]` in its text become values, so argument text is never parsed as template syntax. Arguments are
  appended after a blank line when the body names none of these. A body that does not compile (old Handlebars
  blocks such as `{{#if}}`) fails the prompt with `/<name>: <TemplateError>`.
- **Prompt templates** are `<agentDir>/prompts/**/<name>.md` and `<cwd>/.omc|.omp/prompts`; they expand the
  same way after file commands (and also in RPC `steer`/`follow_up`).
- **MCP prompts** of connected servers (`prompts/list`) run as `/<server>:<prompt> key=value …`
  (`prompts/get`; text and resource text parts joined by blank lines; an empty result consumes the input).
  Positional tokens fill the prompt's declared `arguments` in order, skipping names a `key=value` token set
  (mapPromptArguments); positionals past the last free argument are ignored.
- **`/skill:<name> args`** (or a `/skill:<name>` token after prompt text) sends omp's user-invocation prompt
  (`prompts/skills/user-invocation.md`) as a `skill-prompt` custom message attributed to the user (the model
  sees a user turn; the session stores `custom_message` with `details {name, path, args, prompt, lineCount}`).

AgentSession.prompt's order is kept everywhere: TUI Enter, RPC `prompt` and ACP `session/prompt` try a skill
invocation first (RPC/ACP), builtins, then MCP prompt commands, file commands and templates; print mode
(`-p`) expands MCP/file/template commands. A CLI prompt (positional, also with `-p`) whose positional text is a
`/skill:<name> args` runs that skill (omp submitCliPrompt): piped stdin and `@file` text before it join the skill's
args as context (`<context>\n<args>`), and a `/skill:` token inside them never selects a skill. `!cmd` / `!!cmd` run shell
commands as user bash (`app_user_bash`), recorded as `bashExecution` messages (with `!!` they are kept out of
the model's context).

Workspace and session lifecycle (WP-21): the session's roots are its cwd plus the header's
`additionalDirectories` (`--add-dir`, `workspace.additionalDirectories`, `/add-dir`, `/remove-dir`; listed by
`/dirs`, rendered in the system prompt's `<workspace-roots>` with each root's context files; `/add-dir` and
`/remove-dir` take paths as pasted from a shell or Finder: one pair of enclosing quotes goes and, outside Windows, every
backslash escape is the character it escapes). `/move [dir]` and
`/wt [branch]` relocate the session (`app_move`: session file, artifacts and `local://` root to the new cwd's
session bucket, then `chdir` and a re-scope of project settings, discovery, file commands and the system
prompt; a failure moves the session back). A move records a `session-move` notice for the model, except to the
directory the session already ran in, or of a session with no message yet and no turn running (`app_move_is_quiet`),
which moves without a word: the TUI also skips its `Moved to` line. In the TUI `/move` without an argument opens the directory overlay
and offers to create a missing directory; `/wt` creates the worktree on the next tick so the `Creating worktree
on …` row paints (`git worktree add` with its hooks held back), then, once the session moved in, runs the
worktree's `post-checkout` hook as `git worktree add` would (`git hook run --ignore-missing post-checkout -- <null>
<base> 1`, or the hook file itself before git 2.36; `session_wt_run_hook`) off the UI thread under a `Running
post-checkout hook…` row (a turn starting meanwhile takes the row over), rescans skills and file commands
(`app_refresh_skills_and_commands`, after a turn that started meanwhile) and shows `Worktree created, but
post-checkout hook exited with N: <last line>` when it fails; RPC/ACP `/wt` runs it inline and adds `Warning: …`
lines. The worktrees a launch created are offered for removal on exit per `worktree.onExit` (planned in the TUI,
removed after the terminal is handed back, messages on stderr; one whose hook still runs is kept with `Kept worktree
…: its post-checkout hook is still running.`). `worktree.onStart` runs on
fresh launches only. `/restart` closes the TUI like `/exit` and `cli.c` execs `/proc/self/exe` with omp's
restartArgv (one-shot session selectors and positionals dropped, `--restore <session file>` right after the binary when the
session is on disk). The teardown is a process exit (omp f793019693): a running turn is cut off with the
interrupted-turn abort and the session's `session_exit` records `exit` / `process_exit`, so the relaunch's `--restore`
goes on with it exactly as after a crash; omp also revives the subagents it cut off, which omc does not. `.`/`c` on a running turn interrupts it like Esc and continues: input queued behind the turn continues the run
in place of the directive, else the continuation starts once the turn unwinds. `/local [name]` and Alt+G (`app.local.open`) open a `local://` file in $VISUAL/$EDITOR,
with a picker when no name is given.

`/fork` forks in place; `/fork pane|window|tab` (`src/coding/termlaunch.c`, omp `subprocess/terminal-launch*`) opens
the fork in the multiplexer omc runs in and leaves this session running: the session file is written first, then the
multiplexer CLI runs `env [-u …] OMC_CODING_AGENT_DIR=… OMC_CONFIG_DIR=… [PI_CODING_AGENT_SESSION_DIR, XDG_*] <omc>
<kept launch flags> [--config <abs>…] --model <provider/id> [--thinking <level>] --fork <session file>` in the
session's cwd (restartArgv minus omp's FORK_LAUNCH_OVERRIDES; omc has no profiles and no `--prompt-cache-key`, and
re-supplies `--config` overlays as flags since it reads no `PI_CONFIG_FILES`). Providers: tmux (`split-window -h` /
`new-window`), Zellij (`action new-pane --direction right` / `new-tab`, 0.44.0+), Herdr (TUI: `herdr pane split` /
`tab create` + `pane run`; desktop: `hc run` + `hc send`, both typing `/bin/sh <self-deleting script>`; not on
Windows), CMUX (`cmux --json new-split right` in the ambient workspace and surface / `workspace create --cwd`, after a
POSIX-grammar confirm), Orca (`terminal split` / `create --command=<POSIX shell text>`, after a POSIX-grammar confirm).
screen and wmux get omp's "does not support terminal launches" error; Tern is not detected. A provider CLI that has not
returned after 15 s is killed and reported as one that did not exit successfully (omp awaits it off its UI loop; omc
runs it on the UI thread).

Subagent visibility (WP-22, `src/ui/agenthub.c`): the status line counts running subagents (`👥 N`) and
other running jobs (`⚙ N`), the empty composer hints `←← to see N running agents`, and a "Subagents · N
running" block lists the running ones above the working row. Alt+A / Ctrl+S, `/hub` (Activity tab) and ←← on
an empty composer open the Agent Hub. Enter on a roster row focuses the main view on that agent's live session:
`u->view` holds the pinned child `app_t`, the transcript listener and the chat follow it, Enter in the composer
prompts the agent (`agents_prompt`: steer while it runs, else a new turn), an empty Enter interrupts it,
`/jobs` `/effort` `/export` `/usage` act on it and other commands answer with omp's "Only /btw, … run here"
status; Esc (empty composer) or ←← return to main. Enter on an Activity row opens the transcript viewer, whose
message box prompts the agent the same way.

## Print and JSON (`modes/print.c`)

This ports `print-mode.ts`. It runs the prompt(s) to completion. Text mode prints the final assistant
text to stdout; stderr gets `Working...`, `--print-thoughts` thinking, `Retrying (n/max): …` lines, session-store
failures, a refused prompt's reason, the terminal error line, and only the session notices omp's print mode writes:
the cost gate's (as is) and a credential sign-out (`Warning: …`, source `auth`, which omc never emits); every other
notice stays off text mode, as in omp. Notices carry omp's source tag through `app_notice_src`. JSON mode
(`--mode json`) writes one JSON object per line: first
`{"type":"session","id",...,"cwd","model"}`, then every agent event in omp's shape
(`agent_start`, `message_update`, `tool_execution_start`, ..., `agent_end`) and the session's own events
(`auto_retry_start` / `auto_retry_end`, `model_changed`, `thinking_level_changed`, `cache_warming_*`, `goal_updated`,
`queue_update`, `ttsr_triggered`). Streamed text is discardable there (omp TextOutputSink): a transient provider error after partial text
retries the turn, so an assistant `message_end` with `stopReason: "error"` followed by `auto_retry_start`, on an
attempt without tool calls, is discarded and replayed; a stall or socket close after text still continues from it with
the stream-stall reminder. Text mode buffers the answer (replay-safe, no continuation). Hidden follow-ups
(async job results, goal continuations) run before exit. Background jobs still running at the end are
waited for (`async.printWake`, on by default; `--wait-async` overrides it off), waking the session with each result
(with it off they are cancelled, a spawned `task` subagent too, and long bash calls stay in the foreground), without a time limit but `--max-time` (`Error: --max-time reached before the run ended; any
running jobs were cancelled.`, exit 1).
SIGTERM, SIGHUP and SIGINT go through `coding/postmortem.c` (omp `postmortem.ts`): every live session records its
`session_exit`, the turn stops (labelled interrupted for SIGTERM / SIGHUP, so `--restore` goes on with it), and after the
teardown the process exits 143 / 129 / 130; SIGTERM and SIGHUP first print `\n[Stopped by SIGTERM]` (or `SIGHUP`),
`[Recovery]` and `  Main: omc --resume <id>` for each session on disk (a subagent by its id) to stderr. The teardown has
omp's 10 s deadline. RPC and ACP mode record the exits and print the hints, then exit at once; the TUI prints the
hints on those signals instead of its quit line (`\nResume this session with\nomc --resume <id>`, dim, once the
session is on disk).

## RPC (`modes/rpc.c`)

This is omp's RPC protocol (`modes/rpc/*`). One JSON object per line on stdin, and responses plus
events on stdout. `rpc_attach()` / `rpc_handle_json()` make the same endpoint embeddable: the library
uses it ([below](#library-embedding)). `--mode rpc-ui` is the same protocol with the `ask` tool enabled
(its questions go to the client). When stdout stops taking frames (the client went away: a broken or closed pipe),
later frames are dropped, `RPC output delivery failed` goes to the log, the run in flight is aborted, the session
and its MCP servers are disposed and the process exits 1, like omp's `RpcOutputWriter` failure path; a closed stdin
instead lets the run in flight finish.

On start the endpoint emits `{"type":"ready","protocolVersion":1,"supportedProtocolVersions":[1,2],
"maxFrameBytes":1048576,"maxReassembledFrameBytes":67108864,"supportsBashExcludeFromContext":true}` (`bash`
takes `excludeFromContext: true` to keep a run out of model context, like `!!`; a non-boolean is rejected), then `advisor_cost_changed` and
`available_commands_update`. A stdin record (one line) over `maxReassembledFrameBytes` is refused as a `parse`
error once it passes the cap and skipped through its newline; one that is not UTF-8 is refused and dropped. **Commands** carry `{"type": "<command>", "id"?: "..."}` and get exactly one
response (`code` is a machine-readable reason on some errors):

```json
{"id":"1","type":"response","command":"prompt","success":true}
{"id":"2","type":"response","command":"set_model","success":false,"error":"Model not found: mock/nope"}
{"id":"3","type":"response","command":"get_entries","success":false,"error":"Unknown entries cursor: x","code":"unknown_since"}
```

| Group | Commands |
|---|---|
| Protocol | `negotiate_protocol` (only v2) |
| Prompting | `prompt`, `steer`, `follow_up`, `abort`, `abort_and_prompt`, `abort_and_deliver_queue` (empty Enter: `{aborted}`), `resume` (the `.`/`c` continue; `Nothing to resume`), `abort_retry`, `abort_bash`, `abort_branch_summary`, `abort_and_restore_queue`, `remove_queued_message`, `promote_queued_message`, `bash`, `btw` (`inject` omitted: the `btw.inject` setting decides; `true` / `false` override it for that call), `btw_cancel`, `predict_prompt` (omc extension: the composer prediction for a host with its own message box; `{prediction}` is the user's likely next message, or `null` when the model makes no guess, a new prompt / steer / abort / compaction / `predict_prompt` replaced it, or `composer.predictionTimeoutMs` passed; refused while the agent works), `predict_prompt_cancel`, `handoff` (`local: true`: the model-free `/handoff --local` brief, also while streaming, `{savedPath}` or `null` without a recorded task; refuses `customInstructions`), `compact` |
| State | `get_state`, `get_messages`, `get_messages_page`, `get_entries`, `get_last_assistant_text`, `get_session_stats`, `get_context_breakdown` (the numbers of the `/context` Overview, by category), `get_available_commands`, `get_btw_history`; `get_state` and subagent progress carry `compactionBoundaries` (`{thresholdPercent, speculationPercent}` or `null`), `get_state` also `modelPresets` (`{names, active}`) |
| Model | `set_model` (optional `thinkingLevel`, `role`), `cycle_model`, `get_available_models`, `get_model_picker` (`{rows, recent, total}`: the alt+p picker's order, ranking, role chips, thinking slider and `@` quick roles), `set_thinking_level` (accepts `auto`), `cycle_thinking_level`, `get_available_thinking_levels`; `get_state` carries `configuredThinkingLevel` and `thinkingLevels` (and `planModeEnabled`, switched by `/plan on|off`; `fastModeSupported`; `extendedContextEnabled`; `computerActive` and `dictationAvailable`, always `false`: omc has neither; `advisorEnabled` and `advisors`, the default advisor `{name: "default", status: "running" \| "no_model", model?}` while the setting is on) |
| Session | `new_session`, `clear_context` (in place like `/clear`: `{droppedCount}`, `session_busy` while a run, bash or compaction is in flight), `open_session`, `switch_session`, `fork`, `branch`, `get_tree`, `navigate_tree`, `get_branch_messages`, `set_label`, `set_session_name`, `export_html` |
| Behavior | `set_steering_mode`, `set_follow_up_mode`, `set_interrupt_mode`, `set_auto_compaction`, `set_auto_retry`, `set_event_filter`, `set_ask_dialog`, `set_todos`, `goal`, `set_advisor` |
| Auth | `get_login_providers`, `login`, `get_logout_accounts`, `logout` |
| Host tools / UI | `set_host_tools`, `host_tool_result`, `host_tool_update`, `extension_ui_response` |
| IRC bridge | `set_irc_bridge`, `irc_outgoing_result`, `irc_deliver` (omc only) |

`prompt`, `bash` and `login` answer off the reader thread, so `abort`, `abort_bash` and
`extension_ui_response` overtake them. Each accepted prompt gets one `prompt_result` (`agentInvoked`,
`status`, `sessionSettled`) after its work yields; a prompt sent while a run streams is queued into it and
reports at that run's yield. `abort` and `abort_and_restore_queue` answer like omp's awaited `session.abort`:
once the run's `agent_end` is out (from a helper thread), ahead of the aborted prompt's `prompt_result`; later
commands other than the control frames (`extension_ui_response`, `host_tool_*`) and omp's background commands
wait for that reply. A builtin slash command sent as `prompt` is answered after it ran (its `command_output`
first, `{agentInvoked: false}`); `/retry` answers `{agentInvoked: true}` just before the retried turn starts.
`get_available_commands` lists only the builtins the host runs: `/plan`, `/goal`, `/guided-goal` and `/loop` over RPC,
not `/goal`, `/guided-goal` or `/loop` over ACP, where they answer `Goal mode is not available in this mode.` / `Loop
mode is not available in this mode.` (their names stay reserved). `/session [info]` answers `Session:`, `Title:` (only
once the session is named), `CWD:`, `Fast tier:` and `Slow mode:` rows; `/session pin [account]`, `unpin` and `delete`
(refused while streaming or for an in-memory session; a fresh session replaces the deleted one) work as in the TUI.

`/goal <objective>` creates a goal and runs the objective as its first turn; `/goal set <objective>` replaces the active
goal the same way; `/goal show` (`Objective:`, `Status:`, `Tokens:`, `Time spent:` rows), `pause`, `resume`, `drop` and
`budget <N|off>` (a positive integer: `12k` is refused) answer with `command_output`. `/guided-goal [idea]` exposes the
`goal` tool and prompts the interview. Both are refused while `goal.enabled` is off, in plan mode or a `--no-tools`
session. `/loop` runs loop mode as the TUI does (rpc-loop.ts): `/loop [count|duration] [--while|--until '<cmd>']
[prompt]` turns it on (an inline prompt is sent; without one the next host prompt that reaches the agent becomes the
loop prompt, given back when it is refused before its turn), the prompt is re-sent at every yield (a `/skill:` prompt as
its skill), bounded and gated like the TUI's loop, compacting first under `loop.mode: compact` (`reset` is refused).
On an active loop `/loop <prompt>` replaces the prompt and a bare `/loop` ends it; `/loop off` always ends it.
`get_state.loop` is `null` or `{state: "waiting" | "running" | "paused", limit?, condition?}` (a duration limit's
`deadlineMs` in epoch ms), every change is a `{type: "loop_updated", loop}` frame, and why a loop ended is a `notice`
with `source: "loop"`. `abort`, `abort_and_restore_queue` and `abort_and_prompt` pause it (the next prompt resumes it),
as do a provider error and a repeat refused before its turn; a session change ends it. An iteration waits for any run
or compaction; while it is decided the session is not settled. Goal continuation waits while a loop is on. omc runs a
builtin only on an idle session (a prompt sent while a run streams joins it as text), so omp's busy refusal of these
commands never applies.

**Events** are agent events in omp's JSON shape. `message_start` / `message_update` / `message_end`
carry a `messageId` (`msg-N`, shared by one message's frames); `message_update.assistantMessageEvent`
carries the accumulated `partial`. `set_event_filter {events, messageUpdates: "delta"}` restricts the
event types and replaces the snapshots with increments (`*_start` carries the opened block, `*_end` the
block metadata). Session events: `model_changed`, `thinking_level_changed`, `goal_updated`, `ttsr_triggered` (`rules`: the matched rules),
`queue_update`, `auto_compaction_start/end`, `manual_compaction_start/end`, `auto_retry_start/end`,
`retry_fallback_applied/succeeded`, `todo_reminder`, `todo_updated` (`phases`: the list after a change made outside the
`todo` tool result, `set_todos`), `available_commands_update`, `notice`, plus
`command_output`, `prompt_result`, `session_settled`, `btw_delta` / `btw_record` and the host-tool frames.

**Framing.** A line is at most 1 MiB. After `negotiate_protocol {protocolVersion: 2}` larger frames
are split into `{"type":"rpc_chunk","chunkId","index","count","byteLength","data"}` lines (base64 of
the UTF-8 JSON, 256 KiB per chunk, 64 MiB per frame). Under v1 an oversized response becomes
`RPC response exceeded the transport limit`, an `agent_end` drops the messages already streamed, and
other frames are shrunk (`…[N chars elided for RPC frame]`).

**Dialogs.** Tools that need the user send `{"type":"extension_ui_request","id","method",...}` and
wait for `{"type":"extension_ui_response","id","value"|"confirmed"|"cancelled"|"answers"|"data"}`. The ask
tool sends its whole HTML form as one `form` request (`html`, `timeout` when `ask.timeout` applies), without an
opt-in; the host answers `{data}` (values by control name: a string, a number for `number`/`range` inputs, an array
for checkbox groups and multi-selects of 2+ options, one extra non-option string as a group's "Other" answer) or
`{cancelled: true}`. The data is checked field by field against the form (unknown names, wrong shapes, disabled
options and broken `required`/`min`/`max`/`minlength`/`maxlength`/`email`/`url`/`pattern` fail the call; hidden
inputs keep the form's values, an echoed hidden value counts as no selection); a timeout (omc's timer or `cancelled`
+ `timedOut`) submits the form's defaults, and a form whose frame exceeds the transport limit (1 MiB, 64 MiB after
`negotiate_protocol` v2) fails the call unsent. `set_ask_dialog {enabled: true}` only affects the questions
dialog of `cfg://` change approvals (one `ask` request); tool approvals
(`tools.approvalMode`) use a `select` with the full prompt as title and `Approve` / `Approve <tool>
for this session` / grant labels / `Deny`, marked `approval: true` (never sent as `false`) so hosts can render it as
a permission request, with `toolCallId` (the gated call; a call made from a `bash` tool command adds
`parentToolCallId`, the enclosing call, which is the one hosts saw start); a plan approval is an approval select with
`planFilePath` ([agent.md](agent.md) plan mode); `login` sends `open_url`, `notify` and `input`. A dialog
closed by an abort or timeout is followed by a `cancel` request; when stdin closes pending dialogs
fail.

**Host tools** let the client implement tools. `set_host_tools` registers `{name, description,
parameters}` definitions, plus the optional omc-only `exclusive` boolean (omp has no such field). By default, host
tools called in one assistant message run in parallel, so their `host_tool_call` frames can arrive in any order. An
`exclusive: true` tool waits for every earlier call of its message and every later call waits for it, so the client
gets that call only after the calls before it have been answered. Use it for calls that depend on each other. Names
are trimmed and must be unique, cannot conflict with an existing non-host tool, and cannot start with `mcp__`
(reserved for MCP tools); a violating request fails without changing the registered set. When the model calls one, omc sends
`{"type":"host_tool_call","id":"host-N","toolCallId","toolName","arguments"}` and blocks that tool
thread until the client answers `{"type":"host_tool_result","id":"host-N","result":{content,
details?},"isError":false}` (`host_tool_update` partial results stream as `tool_execution_update`).
On abort it sends `host_tool_cancel` with `targetId`.

**IRC bridge** (omc only). The agents of one process message each other with `write agent://<id>`. An embedder
that runs several sessions of its own, or links processes, can carry messages to addresses omc's registry does not
know. With `set_irc_bridge {enabled: true}` (answered with `{enabled, agentId}`), a message to `agent://#<room>` or
to a name that is no agent of this process sends `{"type":"irc_outgoing","id":"irc-N","from","to","body","progress"}`
and blocks that tool until the host answers `{"type":"irc_outgoing_result","id":"irc-N","ok","text"}` (10 s at most;
`text` is the tool's receipt). A direct message sent this way is owed an answer, so `wait` waits for it; a room post
is not. The host brings messages in with `irc_deliver {from, body, progress?, broadcast?}`, answered with
`{outcome: "injected" | "woken"}`: omc's own delivery applies (a running session reads it at its next step, a
`wait` takes it, an idle one wakes for a turn of its own; `progress` and `broadcast` arrive as quiet asides). `from`
must be the host's own name for the sender, never an id of this process's registry. Both control frames are
accepted from any thread and overtake a pending `abort`.

**Subagents** (port of `rpc-subagents.ts`). The registry of running subagents fills from the start;
`set_subagent_subscription {level: off|progress|events}` turns on `subagent_lifecycle` /
`subagent_progress` frames (`events` adds `subagent_event` with every child agent event). `get_subagents`
lists running snapshots (`{id, index, agent, agentSource, status, task, assignment, sessionFile,
lastUpdate, parentToolCallId, progress}`); `get_subagent_messages {subagentId | sessionFile, fromByte?}`
reads the persisted transcript (`{sessionFile, fromByte, nextByte, reset, entries, messages}`, complete
lines only); `cancel_subagent` kills a running one (`{cancelled}`), `steer_subagent` steers it like the
Agent Hub chat. A session change marks every known subagent stale.

When stdin closes, an in-flight run finishes before exit. Titles are disabled in RPC mode.
`tests/parity/rpc_diff.py` diffs omp's and omc's frame streams for a scripted session.

## ACP (`modes/acp.c`)

This is the Agent Client Protocol for editors such as Zed (omp `modes/acp/*`, `commands/acp.ts`): JSON-RPC 2.0
over newline-delimited JSON on stdio. Editors spawn `omc acp` (the same as `omc --mode acp`); with
`--acp-terminal-auth` (the client's terminal auth method) it opens the interactive TUI instead. Every frame is
written to a private dup of fd 1, and fd 1 itself is pointed at stderr so stray output cannot corrupt the stream.

**Methods.** `initialize` (records the client capabilities), `authenticate`, `session/new`, `session/load`
(replays the history: user and assistant messages, thinking, tool calls with their results, displayed extension
messages; developer reminders and hidden extension entries stay in the loaded context but are not replayed; displayed
custom messages, advisor notes and background-job deliveries also reach the client live, as `user_message_chunk`s: a
job delivery as one `Background job <id> finished|failed (exit code N)|was cancelled after <time>: <label>` line per
job, a note without its `<system-notice>` / `<system-reminder>` wrapper),
`session/resume` (no replay), `session/fork` (a loaded or forked session whose branch was left in plan mode opens in
Default on the journaled pre-plan model and thinking level, the exit journaled), `session/close` (a never-prompted
session's file, holding only startup metadata, is deleted; closing the connection keeps it; prompts queued behind the
running one are rejected with `-32002`), `session/list` (cwd filter, 50-entry pages with
`nextCursor`), `session/set_mode`, `session/set_config_option` (`mode`, `model`, `thinking`),
`session/prompt`, `session/cancel`, and the extension methods `_session/steering` (inject into a running client
turn, else `promptRequired`), `_omp/sessions/listAll`, `_omp/projects/list`, `_omp/chats/byCwd`, `_omp/usage` (`{reports}`, answered off the
reader thread). Errors use
omp's codes: `-32002` for an unknown session, `-32602` for steering validation, `-32603` with
`data.details` otherwise. Session responses carry `configOptions` and `modes`; 50 ms after them the bootstrap
updates follow (MCP connect failures, `available_commands_update`, `session_info_update`).
Automatic maintenance reaches the client as `_omp/compaction/start` (`sessionId`, `reason`, `action`) and
`_omp/compaction/end` (`sessionId`, `action`, `aborted`, `willRetry`, optional `skipped`, `errorMessage`, `tokensBefore`)
for the session's lifetime, buffered until the bootstrap updates or the first prompt.

**Sessions.** Each ACP session is its own `app_t`. Prompts run on a chain of worker threads (a prompt that
arrives while one runs cancels it and queues), so the stdin reader stays free for cancels, steering and the
client's responses. A turn tries a skill command, then a builtin (output as `agent_message_chunk`), then
file / template / MCP prompt commands and the model. It ends with `usage_update {size, used, cost}`,
`session_info_update`, and the response `{stopReason, usage}` (stop reasons: `cancelled`, `max_tokens`,
`refusal` for content-filter / refusal errors, else `end_turn`). MCP servers come only from the client
(`mcpServers`, stdio / http / sse); config-file servers are not loaded, as in omp.

**Updates.** Agent events map like acp-event-mapper.ts: message and thought chunks with a message id per
assistant message, `tool_call` (title, kind, `$ cmd` start content, locations), `tool_call_update` (in-progress
frames, `diff` content from edit results, `terminal` content, merged result text), `plan` for todo results and
reminders, `current_mode_update` and `config_option_update` when the mode, model or thinking level changes.

**Client bridges.** When the client advertises them, the read tool reads through `fs/read_text_file` (unsaved
editor buffers), write and edit write through `fs/write_text_file` (session artifacts stay local; a write the client
acknowledged while the file on disk kept its pre-image fails with `write through the editor appeared successful but file
content did not change on disk: <path>`, and the text read back afterwards is what the tools report), bash runs in
a client terminal (`terminal/create`, `wait_for_exit`, polled `terminal/output`, `kill` on timeout or abort,
`release`), and with form elicitation the `ask` tool and plan approval ask through `elicitation/create` (the ask form is one
elicitation: its sections and context blocks as the message, a property per named field with the preselected
values as defaults, an optional `<name>_other` string per radio/checkbox group, `required` from the form;
`ask.timeout` submits the form's defaults).
Bash and delete/move edits ask through `session/request_permission` first (Allow once / Always allow /
Reject / Always reject), unless an explicit yolo or `--auto-approve` is set.

## Library embedding

`make lib` builds `libomc.a` / `libomc.so.0` with the public header `include/omc.h`
([build.md](build.md#optional-library-make-lib)). The API is a thin layer over the RPC endpoint
(`src/lib/omc.c`):

| Function | Purpose |
|---|---|
| `omc_main(argc, argv)` | run the whole CLI/TUI in-process (`src/main.c` is just this); can run again in the same process, one run at a time |
| `omc_session_new(opts, on_event, ud, &err)` | create a session. `omc_options_t` (with `struct_size`) mirrors the CLI options: cwd, agent_dir, model, provider, api_key, thinking, system prompts, session dir/resume/no_session, tool allow-list, no_tools/context/skills/rules/mcp, plan_mode. Emits `{"type":"ready",...}` first |
| `omc_send(s, json)` | send any RPC command (asynchronous; the response arrives via `on_event`) |
| `omc_prompt(s, text, &answer)` | run a prompt to completion on the calling thread and return the final text |
| `omc_abort`, `omc_wait_idle`, `omc_busy` | control a running turn |
| `omc_register_tool(s, name, description, schema_json, fn, ud)` | native host tool. `fn(ud, args_json, &is_error)` returns malloc'd result text and runs on a worker thread |
| `omc_set_result_filter(s, fn, release, ud)` | rewrite every tool result's text blocks (built-in, MCP and host tools) before the model and the session see them. `fn(ud, tool_name, text)` returns replacement text or NULL to keep it; omc copies it and passes it to `release` (NULL: `free`) |
| `omc_set_tls(extra_ca_file, insecure_hosts)` | process-wide trust set of every HTTPS connection from the next one on: a PEM bundle trusted on top of the system's (NULL: `OMC_EXTRA_CA_CERTS`) and comma-separated hosts whose certificates are not verified. Idle pooled connections of the old trust set are dropped (`OMC_API_VERSION` 3) |
| `omc_reload_models(discover_local)` | re-read `models.yml` (removed models retire) and turn local model server discovery on (probing now, whatever `OMC_NO_LOCAL_DISCOVERY` says) or off (its models retire); blocks while the probes run (`OMC_API_VERSION` 3) |
| `omc_session_id`, `omc_version`, `omc_api_version`, `omc_free` | utilities |

`on_event` receives one JSON object per call (responses and events, exactly what `--mode rpc` would
print) on omc worker threads. Keep it short, and don't free the session from inside it. Settings,
credentials and the catalog are process-wide. The first session's `agent_dir` wins (it is applied as
`OMC_CODING_AGENT_DIR`). `examples/embed.c` shows a native tool and the RPC protocol, and the e2e suite
runs it.

## Provider usage (`omc usage`, `/usage` in RPC / ACP, `get_state.usageLimit`)

`omc usage` (`src/cli/sub_usage.c`, port of `cli/usage-cli.ts`) fetches every stored account's quota report through
`src/config/usage.c` and prints omp's breakdown: per provider `— N account(s)`, provider notes, one header per account
(status dot, identity, org / plan, Daybreak, saved resets, `fetched … ago` past 90 s), one row per meter (label, 28-cell
bar, amounts, reset countdown; `○ … not reported` for a meter another account has), accounts without a report
(`— no usage data`) and the `capacity:` line. `--json` (raw payloads dropped, `accountsWithoutUsage`, `capacity`),
`-p <provider>`, `-r` (minimal-reveal masks), `--history [--days N]` (hourly snapshots recorded in
`<agent>/usage-history.jsonl` whenever a report is fetched), `accounts` (identity keys), `reset` (lists Codex / Claude saved
resets, `reset <provider>/<credential id>` spends one; the credential id is the account's position in auth.json),
`invalidate [-p]` and `clients` (empty: omc has no auth broker). Reports are cached 5 minutes per credential in
`<agent>/usage-cache.json`, shared with the TUI and other omc processes. Google AI Ultra reports one pooled `Monthly
allowance` per account from a single `GET /v1alpha:getUsagePerUserQuota` (warning from 80% used); each model's share of
it rides the limit as `modelUsages: [{modelId, usedPercentage}]` (rounded to 0.1 points, dropped once nothing is
used), and an answer without `remainingPercentage` is no report rather than a spent allowance.

Text-mode `/usage` (RPC `prompt`, ACP `session/prompt`) is `helpers/usage-report.ts`: a fenced block per provider with the
models whose quotas the reports cover, each limit's account, amount, ASCII bar and reset; with no report it prints the
session tallies. `/usage reset [target]` lists or spends a saved reset. ACP `_omp/usage` answers `{reports}`. RPC
`get_state` carries `usageLimit` (`{stage: "wrap_up", resetsAtSec?, extraUsage}` or `{stage: "low_priority",
resetsAtSec, allowanceLeftPercent?}`) while the active Anthropic account is past its limit.
