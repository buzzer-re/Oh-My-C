# Agent runtime

There are two layers here. `src/agent/agent.c` is the generic turn loop (omp `packages/agent`).
`src/coding/app.c` is the coding-agent session (omp `AgentSession`, `session/agent-session.ts`, and
`sdk.ts`): it installs tools, hooks and persistence around the loop. Feature completeness is tracked
in [status.md](status.md) (Agent & session).

## The turn loop (`agent.c`)

`agent_prompt(agent, messages)` blocks until the run ends. `run_loop()` does this:

```
agent_start                             # a continue onto an assistant tail with tool calls (a tool replay)
                                        # runs that batch first: resumedToolCallIds, turn_start, tools, turn_end
loop:
  turn_start
  assistant = stream_assistant()        # transform_context → prepare_request → ai_stream
  message_end(assistant)
  if TTSR aborted the stream → should_retry(-1) injects the rule, restart the turn
  if error/aborted: each tool call gets a synthetic never-ran result (emitted now, added below), then
    should_retry(attempt) → REPLAY: drop the turn and request again
                          → PRESERVE / CONTINUE: keep the turn + results (+ the hook's reminder), continue
  run tool calls (see below) → toolResult messages
  turn_end
  aborted during the tool batch? → the aborted boundary turn (see Abort), stop
  stop if error, aborted, or max_turns reached
  steering queued?      → turn_start, append, continue
  tool calls made?      → continue
  stopReason pause_turn → re-sample (up to 8 times)
  stopReason length with tool calls → the calls get never-ran results, re-sample (up to 3 times in a row)
  follow-up queued?     → turn_start, append, continue
  else break
agent_end(messages added in this run)
```

- **Replay policy** (`agent_provider_replay`, replay-policy.ts): the request context (app.c's transform hook, after the
  image placeholders) and the `/context` view drop API-level provider refusals (`stopReason` error with
  `stopDetails.type` `refusal`/`sensitive`), and a provider-error placeholder result (`source: assistant_stop_error`)
  replays only "Tool call was not executed because the provider stream ended with an error before the tool could run.";
  the provider's text stays in `details.upstreamError` for the UI.
- **Classifier refusals** (Anthropic `stop_reason` `refusal`/`sensitive`; the provider keeps the wire `stop_details` as
  `stopDetails`): the refused turn is never a session message; app.c writes a `provider_refusal` custom entry (api,
  provider, model, stopType, category, explanation, errorMessage, usage, timing, streamed content; no fallback-credit
  token). A `reasoning_extraction` refusal that stopped output already streaming is resampled at once on the same model,
  once per retry saga, before the fallback walk. Before that, a `reasoning_extraction` refusal of a request that
  replayed other models' reasoning as text (the Anthropic encoder counts the demoted blocks it sent into the refused
  turn's in-memory `demotedReasoningBlocks`) is resent at once on the same model without that reasoning, whatever the
  model id (the category proves the classifier). From then on the session (`app_t.demoted_omitted_for`, a session id;
  a whole-session fork carries it to the new id) sets `omit_demoted_reasoning` on every request to a model whose
  catalog policy has `classifierCotExtraction` or that refused it (`demoted_refused_models`, `provider/id`, restored
  from the branch's `provider_refusal` entries on resume): main turns, compaction and branch summaries, native
  compaction, handoff and ephemeral side turns. Any other
  refusal walks `retry.fallbackChains` (the refusal walk, turn-recovery.ts `#refusalWalkTried`): it never retries the
  refused model, visits each model (provider/id) at most once per retry saga, so chains naming each other stop, puts
  no cooldown on the refused selector and pins the fallback (no revert on cooldown expiry). The resend without
  demoted reasoning and the mid-stream resample both count as the model's one retry of a `reasoning_extraction`
  refusal in the saga; when the same model then refuses a thinking-only turn again and no fallback takes over, the
  second attempt runs one request at the model's lowest effort (a different adaptive wire effort on adaptive models),
  and the next tool round goes back to the session's effort. With no candidate left the refusal ends the turn (a saga
  an earlier attempt announced closes with `auto_retry_end` failure). `/handoff --local` saves a reviewable JSON brief
  (cwd, the requests, images to reattach, paths named by read/write/edit calls, per-tool outcomes since the last
  `/clear`) as a session artifact without a model call, for a fresh session in the same workspace.

- **Steering** (`agent_steer`) is delivered at the batch boundary, after the current turn's tools: the next turn opens
  (`turn_start`) and the steer is emitted into it. A steer queued while a batch runs (or while its calls were still
  streaming) never skips an already-emitted call (agent-loop.ts runTool, omp #10439): the expensive part, generating
  the call, is paid, and a skip only makes the model re-emit it. Before each tool starts, the steering queue is peeked
  without consuming it (`steeringQueueState`: user, agent, system, or `irc` for a peer's record) and the first hit
  latches the batch's interrupt. Only an `interruptible` tool (`agent_tool_t.interruptible`; omc's `wait`) is cut
  short, in either `interruptMode`; a not-yet-started one is skipped unless it `handles_tool_interrupt` (`wait` does:
  it runs and returns `Wait interrupted by message.`). A skipped one gets omp's `createSkippedToolResult` text
  (`Skipped due to <reason>. Do not count this skipped result as completed work or verification. After the <blocker>
  is handled on the next step, retry the skipped tool if it is still needed.`, details `{__synthetic, source:
  interrupt_skipped, executed: false}` or `{__interrupted, ..., execution: started}`). Outside `interruptMode` "wait"
  the latch also raises the cooperative steering signal (`agent_tool_steering_signal`): an auto-backgroundable bash
  backgrounds itself (`Backgrounded early to handle an incoming message; …`); in "wait" mode foreground tools finish
  undisturbed unless a peer IRC is queued (`interruptMode` is the user's steering preference only). Each tool's result
  message is emitted as soon as it and every earlier call have results.
  **Follow-ups** (`agent_follow_up`) are delivered only when the run would otherwise stop. Modes expose these as RPC
  `steer` / `follow_up`, and the TUI queues them from the composer.
- **Fallback primary restore** (`retry.fallbackRevertPolicy` `cooldown-expiry`): a retry fallback goes back to the
  primary once its cooldown ended, at the next prompt, a scheduled continuation, or (omp 3302291966) where a tool batch
  leads into a new turn of a running tool loop (not after a `pause_turn` reply, nor during an open retry saga).
- **Failed turns** (agent-loop.ts `createAbortedToolResult`): every tool call of a turn that ended in error or
  aborted gets a synthetic error result (`Tool call was not executed because the provider stream ended with an error
  before the tool could run: <error>` / `Tool execution was aborted: <error>`, details `{__synthetic, source:
  assistant_stop_error|assistant_stop_aborted, executed: false, upstreamError}`), emitted as a tool execution. The
  request transform keeps an errored turn's calls paired with these results (or `aborted`), so turn recovery can
  continue a preserved turn without re-running anything.
- **Cut-off turns** (omp bf774d23a3): a turn that ended with `length` may hold truncated arguments, so none of its calls
  runs, whole or not. A reply with visible text resets the count of consecutive re-samples.
- **Abort** (`agent_abort`) sets `agent->cancel`, which providers, tools, HTTP and retry waits
  poll. An interrupt with queued user input (interrupt-and-send: the empty Enter, RPC `abort_and_deliver_queue`, `.`/`c`
  resume; and Esc / RPC `abort_and_restore_queue` returning input) first calls `agent_detach_tools` (omp
  `abort({detachTools})`): it raises the running batch's cooperative steering signal (source `user`) in either
  `interruptMode` and gives the tools up to 250 ms, so an auto-backgroundable bash moves into a background job instead of
  being killed; Esc with nothing queued still cancels. Pending tool calls get `Tool execution was aborted`. `agent_abort_user` is omp's
  `abort({reason: USER_INTERRUPT_LABEL})` (Esc, `.`/`c`, loop-mode Esc, a cancelled ask form, RPC `abort`): the
  aborted assistant message reads `Interrupted by user` with errorId `Flag.UserInterrupt` instead of
  `Request was aborted`. A run aborted during a tool batch ends with agent-loop's `endAbortedBeforeModel` boundary:
  one more turn holding an empty aborted assistant message (no errorId on its `message_start`).
  An abort ends the stream at once (omp's abort race): nothing the provider pushes after `agent->cancel` reaches the
  listeners, and the aborted message is the partial as it stood, without the provider's `duration`/`ttft`. As in
  agent-loop's `retainCompletedToolCalls`, only tool calls that reached `toolcall_end` before the abort (or before an
  error) survive in an aborted or errored message; dropping one adds `stopDetails: {type:
  stream_interrupted_after_content, category, explanation}`, so a call still streaming when Esc lands leaves no
  synthetic result and no `F5 to retry` row. `turn_end`/`agent_end` carry the loop's own copy of a user-interrupted
  message, without the `UserInterrupt` errorId the session stamps on `message_end`.
- **Manual retry** (`app_retry_prepare`, omp `TurnRecovery.retry`; the tail rules are `tr_*` in
  `coding/turn_recovery.c`): the failed/aborted last turn, looked up past its synthetic tool results and any trailing
  context-only custom messages, is dropped and the agent continues. A fully failed tool batch of a completed
  `toolUse`/`stop` turn (optionally behind the aborted boundary, with only eval snapshots after it) is replayed
  instead: its results are stripped, the session leaf moves back to the calling turn and the continue re-executes the
  calls. When the live context has no failed tail, the session's display transcript (`transcript_messages`) decides,
  as for a restored session. `app_has_aborted_tool_call_tail` (omp `hasAbortedToolCallTail`) drives the TUI's idle
  `F5 to retry` row.
- **Events** (`agent_event_t`, serialized by `agent_event_to_json` in omp's shape): `agent_start`,
  `agent_end`, `turn_start`, `turn_end`, `message_start`, `message_update` (wraps the `ai` stream
  event), `message_end`, `tool_execution_start` (with the extracted intent),
  `tool_execution_update` (partial results), `tool_execution_end`. Listeners subscribe with
  `agent_subscribe()`. Delivery from tool threads is serialized by `ev_mu`.

### Tool execution

The tool calls of one assistant message all start at once, each in its own thread (omp f972b51d69). A call whose
result depends on an earlier call's effect waits for it (`tool_ctx_wait_earlier`, omp `ctx.toolCall.earlierSettled`).
Each call has an effect (`tool_effect_t`): the tool's declared `effect`, else its approval tier asked with the call's
arguments (the `tool_effect` hook), else `exec`; an unknown tool counts as `read`. The rule (`tool_effect_waits_for`,
omp `effectWaitsFor`): a write follows everything before it and everything after it follows a write; a read follows
earlier commands (`exec`). Built-in tools apply it themselves (`tools/earlier.c`):

- `read`, `edit`, `write` name the files a call touches (`touched_files`, the approval cache keys) and wait only for
  earlier calls on the same files (members of one archive share its key; a `;` list or a `conflict://` target is
  unknown and overlaps everything); a single web URL read waits for nothing.
- `grep`, `glob`, `find`, `ast_grep`, `lsp` wait for earlier writes and commands; `ast_edit` for every earlier call
  (the write rule); `bash`/`powershell` for earlier writes (a `pty` call for every earlier call), so commands run
  side by side: a call that overlaps another on the session shell runs in a copy of
  it (`[shell busy; state not kept]`); `eval` for earlier cells and writes.
- `todo`, `ask`, `debug`, `wait` wait for every earlier call; `ask`, `todo` and `web_search` touch no file, and
  `wait` counts as a write so later reads of `proc://`/`agent://` see what it waited for.
- `goal`, `checkpoint`, `rewind` and RPC host tools with `exclusive: true` keep omc's `exclusive` flag: they wait for
  every earlier call and count as writes (omc-only, for the session state they change).

An interrupt already pending when the batch starts skips its interruptible calls; a call the run's abort reaches
before it starts returns `Tool execution was aborted`. A call's `tool_execution_end` and the result messages it
releases go out together: a `toolResult` message joins the history once it and every call before it finished, so
results keep call order whatever the completion order. omc has no LSP writethrough batch, so the batch's last
`edit`/`write` does not wait for the others (omp's `fileWriteOrder` flush rule).

Each call goes through: intent extraction → `before_tool` hook (may block with a reason) → JSON
Schema validation (`schema_validate_args`, `agent/validate.c`: a port of omp's
validateToolArguments with its argument clean-ups — double-encoded keys, null/"null"/rejected ""
optionals, numeric strings, enum whitespace — up to 5 coercion passes, and omptype's messages such as
`pattern must be a string (was missing)`) → `execute` → `after_tool` hook. Validation errors return
`Validation failed for tool "<name>": ...` with the received arguments (2-space indented JSON,
`{original, normalized}` when something was coerced), as omp does. Unknown tools return `Tool <name> not found`.
The text of a result the tool returned (and of every partial result) is sanitized where it enters the loop, like
omp's `coerceToolResult`: ANSI sequences, CR, the other C0 controls but `\t`/`\n`, DEL and C1 controls are dropped
(`out_sanitize`, installed by the coding layer through `agent_set_text_sanitizer`), so the events, the history and
the session file carry the clean text. A thrown error (omc's detail-less error result) keeps its text.

### The intent field `i`

This ports `agent-loop.ts` `injectIntentIntoSchema` / `extractIntent`. When
`tools.intentTracing` is on (unset, it follows the host since omp 96078472c4: on in the interactive TUI and its
subagents, off in print, RPC, ACP and library sessions; the setting or `PI_INTENT_TRACING` wins, and `PI_NO_INTENT=1` /
`OMC_NO_INTENT=1` disable it), every
tool's wire schema gets a leading `i: {type: string, description: "concise intent"}` property,
required unless the tool sets `INTENT_OPTIONAL` / `INTENT_OMIT`. The loop strips `i` from the
arguments before validation and reports it on `tool_execution_start`, where the TUI shows it. A
value over 200 characters is rejected without running the tool. Tool `examples` are rendered into
the wire description as Python-style calls (`ai/src/dialect/examples.ts`).

### Hooks (`agent_hooks_t`)

The loop's only coupling to the coding agent is these callbacks, all installed by `install_agent()`
in `app.c`:

| Hook | omc implementation |
|---|---|
| `transform_context` | date/cwd `<system-reminder>` injection (below) |
| `prepare_request` | resolve the API key per request (OAuth refresh), cache retention (`providers.cacheRetention` / `PI_CACHE_RETENTION`), thinking budgets, temperature, text verbosity, OpenAI service tier |
| `prepare_context` | Persistent-mode controls over the prepared request (below) |
| `on_stream_delta` | TTSR matching: sees deltas and block starts/ends; `AGENT_STREAM_INTERRUPT` aborts the stream and runs `should_retry(-1)` |
| `message_ready` | TTSR `astCondition` rules over a complete response before its calls run; true interrupts it the same way |
| `before_yield` | waits (bounded) for the judge's answers to `question` rules before a run ends |
| `before_tool` | plan-mode gating (read-only working tree) |
| `after_tool` | central output post-processing and artifact spill (`tool_postprocess_result`, [tools.md](tools.md)), TTSR tool reminders |
| `should_retry` | TTSR injection (`attempt == -1`; `_REPLAY` or, with `ttsr.contextMode: keep`, `_CONTINUE`), overflow → compaction, turn recovery and transient error backoff ([ai.md](ai.md#retries-and-fallback)); returns `AGENT_RETRY_NONE`, `_REPLAY` (drop the failed turn), `_PRESERVE` (keep it with its synthetic tool results, spends a retry attempt) or `_CONTINUE` (keep it and add `*append`, the stream-stall reminder); a retried `Thinking loop detected` turn re-runs unchanged (the request loop guard, [ai.md](ai.md), already continued once) |

omp's user-facing extension system (TypeScript hooks, custom tools and commands under
`extensibility/`) is not ported. Host programs add tools through the RPC `set_host_tools` command or
`omc_register_tool()` ([modes.md](modes.md)). RPC host tools are strict like omp's `RpcHostToolAdapter`, and their
schemas get omp's wire pass when registered.

## Session runtime (`app.c`)

`app_create()` resolves the model and thinking level, creates the `tool_env_t`, runs discovery,
connects MCP servers, opens or creates the session, installs the agent, restores goal state and
builds the system prompt. Its listener (`on_agent_event`) then:

- persists every `message_end` to the session (hidden steering messages with a `customType` become
  `custom_message` entries, as in omp);
- accumulates cost, output tokens and the last context size;
- feeds the goal, title, advisor and auto-learn controllers;
- delivers settled background jobs as steering (`async-result`);
- applies checkpoint/rewind cuts.

Automatic titles run only in the interactive TUI, like omp's `autoTitle` (print, json, RPC and ACP set
`OMC_NO_TITLE`). Under `title.generator: fork` the title request starts when the first reply begins
(`text_start` / `toolcall_start`) as an ephemeral side turn (`app_ephemeral_turn`: session model, system prompt, tool
catalog, history, the streaming reply so far, the side-channel no-tools reminder and the session thinking level).
After `agent_prompt()` returns, `app_prompt()` runs title generation and post-turn context maintenance. The modes
then call `app_after_run()`, which may return a hidden follow-up prompt (async job results, an
advisor continuation, or a goal continuation) that the mode runs with `app_prompt_hidden()`.

Other entry points: `app_set_model`, `app_set_thinking`, `app_compact`, `app_new_session`,
`app_switch_session`, `app_fork_from`, `app_branch_to`, `app_clear_context`, `app_handoff_background`,
`app_retry`, `app_shake` (elide large tool results from the live context), `app_side_question`
(`/btw`: answer from context, reading through its own slate of `read`, `grep`, `glob`, `find`, `ast_grep`, `lsp` and
`web_search`, as far as the session has them, for as many rounds as it needs; every other tool and any call above the read
approval tier is refused, the user's approval rules apply; not added to history) and `app_user_bash` (`!cmd`).

## Auto thinking, magic keywords and agent guards

These ports of omp's AgentSession behaviour are on by default and keep the model requests identical to omp's
(verified with `tests/parity/request_diff.sh`; `RD_MODE=rpc` drives `--mode rpc` for the session
continuations print mode suppresses).

- **`thinking: auto`** (`coding/autothink.c`; omp `auto-thinking/classifier.ts`, `model-controls.ts`). `app->auto_thinking`
  keeps a provisional effort (the model's `thinking.defaultLevel`, else high, clamped below max) until the first user
  turn. `app_prompt` then classifies the prompt (`tiny_preprocess`, the `level` question of
  `prompts/coding-agent/prompts/judge/auto-thinking.json` narrowed to the model's ladder, `providers.autoThinkingMaxEffort`
  ceiling) through `evalhost_judge` with a 4 s budget, or jumps to the model's max on `ultrathink`. Failures keep the
  last classified level. Resolutions are persisted as `thinking_level_change {configured: "auto"}`; an abort during
  classification drops the prompt (`abort_gen`), and a classification that ends after another model was selected is
  dropped (the turn keeps the new model's provisional level). `app_set_thinking_level("auto")` / `app_set_thinking_auto` serve
  `/thinking`, the selector, Shift+Tab and RPC. A run no classification resolved (IRC wakes, resumed, synthetic turns)
  settles auto on the level it starts at (`settleAutoThinkingLevel`, at `agent_start`).
- **Thinking across model switches** (`reapply_thinking` in `coding/app.c`; omp `#reapplyThinkingLevel`). Every switch
  (`/model`, `/switch`, the picker, RPC `set_model`, role picks without a level) keeps auto, else carries the level
  that was effective on the previous model, clamped to the nearest effort the new one supports. The new model's
  `thinking.defaultLevel` applies only when no level is set (the previous model had no thinking). A session-only pick
  no longer borrows the level of a role that names the picked model; quick-role picks and role cycling still apply
  their role's explicit suffix.
- **Model presets** (`coding/modelpreset.c`; omp `config/model-presets.ts`). `/modelpreset switch` previews the roles the
  write would leave in effect (`previewModelRoles`: a runtime override takes the preset's selector or goes away, the
  `modelRoleStorage` layer takes the preset's roles, `env`/`--config`/project layers above it keep deciding) and checks
  the preset's default and that effective default against the candidates (`enabledModels`, `@role` aliases read
  through the previewed roles via `mr_set_role_overlay`, else every available model) before writing; a refused default
  another layer decides names it (`(default set by --config file)`). omc has no settings-derived cycling scope to
  refresh afterwards (RPC `cycle_model` reads `enabledModels` live).
- **Magic keywords** (`coding/keywords.c`; omp `modes/magic-keywords.ts`, `markdown-prose.ts`). `keywords_notices`
  turns standalone prose `ultrathink` / `orchestrate` / `jevify` (never inside code fences, code spans or XML/HTML
  sections) into hidden developer messages (`attribution: user`, `customType: <id>-notice`) placed ahead of the user
  message, when the keyword's tools are enabled (active tools plus mounted tool commands). `workflowz` is recognised
  but not injected: its notice teaches eval `agent()`/`workpool()`, which omc lacks.
- **Guards** (`coding/guards.c`). `guards_on_event` runs the cross-turn tool-call loop guard at each turn end
  (`model.toolCallLoopGuard.*`, exempt by default `wait` and `vibe_wait`; identical calls repeated `threshold` turns, or
  `threshold` consecutive turns made only of exempt polls whose result is flagged `noop` (an empty wait: transparent to
  the repetition count otherwise), or `threshold` consecutive turns whose every call named no tool, which the agent
  reports at turn end and which redirect
  with `unresolved-tool-call-loop-redirect.md`; the redirect is steered in and persisted as a `tool-call-loop-redirect`
  custom_message with its `kind`) and counts mutating tool results for the todo tracker; `guards_mid_run_nudge` steers the hidden
  `mid-run-todo-nudge`. After every run `app_prompt` / `app_prompt_hidden` call `guards_after_run`, which may append a
  hidden developer message and continue the agent: the empty-stop retry (`empty-stop-retry.md`, 3 attempts, each
  logged as `Empty-stop retry scheduled` with the reply's model, provider and stop metadata; the capped error is logged
  as a warning and the budget starts over), the
  unexpected-stop retry (`features.unexpectedStopDetection`: mechanical for signed-thinking-only stops, smart judges
  text stops with `judge/unexpected-stop.json`), and the stop-time todo reminder (`todo.reminders`, `remindersMax`,
  skipped when the reply waits for the user, while async jobs run, after a goal pause, in plan mode and in print mode;
  surfaced as the TUI's todo-reminder notice card and RPC `todo_reminder`).
- **Length stops** (`handle_length_stop`): a reply cut off by the output limit is continued, or, when the window itself is
  full, compacted first; the streak limit resets on every delivered turn, not on a dropped or cut-off one.
- **Yield to ask** (`coding/yieldask.c`, `features.yieldToAsk`): when the judge says a final reply leaves a decision to the
  user in prose, the smol model extracts it and the `ask` form opens with it; commit/push wrap-ups are left alone. `auto`
  runs it only when the judge role has a native backend.
- **Stream loop guard** (`ai/loop_guard.c`, inside every `ai_stream` request; see [ai.md](ai.md)). Exact suffix
  cycles for every guarded model, plus near-duplicate and low-information paragraph heuristics for Gemini/DeepSeek/Grok;
  the heuristics skip structured answer content (segments that are mostly pipe-led markdown table rows or JSON
  key/value fields, including fragments the 700-character chunker cut from them), so long tables and same-shape JSON
  records do not read as a loop. Claude is never guarded. A hit is cut where the repetition began and continued once in
  a follow-up request; a second hit ends the turn as a retryable `Thinking loop detected` error that the session retry
  re-runs unchanged.

## Sessions (`src/session/session.c`)

Sessions are omp-compatible JSONL (format version 3, `session/session-manager.ts`) at
`<agent dir>/sessions/<encoded cwd>/<timestamp>_<id>.jsonl`. The cwd is encoded relative to `$HOME`
or `$TMPDIR` when inside them. Files are created lazily: nothing is written until the session has an
assistant message, and then the whole session is written at once.

```
{"type":"title","v":1,"title":"…","source":"auto","updatedAt":"…","pad":"   …"}   ← fixed 256-byte slot
{"type":"session","version":3,"id":"<uuidv7>","timestamp":"…","cwd":"…"}
{"type":"model_change","id":"a1b2c3d4","parentId":null,"timestamp":"…","model":"anthropic/…"}
{"type":"message","id":"…","parentId":"a1b2c3d4","timestamp":"…","message":{role,content,…}}
…
```

- The **title slot** is the first line, padded to exactly 256 bytes, so a rename rewrites it in
  place with `pwrite()` and no full rewrite is needed (`session-title-slot.ts`). A `title_change`
  entry records the history. User-set titles beat automatic ones.
- **Entries** form a tree through `id` / `parentId`. Types: `message`, `model_change`,
  `thinking_level_change`, `compaction`, `branch_summary`, `custom`, `custom_message`, `label`,
  `reset_boundary`, `title_change`, `mode_change` (goal/plan state), `model_usage`.
- **`model_usage`** (off-transcript requests: titles, predictions, compaction, cache warms, captions; omp
  `appendModelUsage`) hangs off the leaf the request started from (`session_append_usage`): settling after the leaf
  moved, it is a side branch carrying `activeLeafId` (the leaf it left) and keeps the leaf; the loader replays an
  off-branch tail's `activeLeafId` as the leaf. Fields: `purpose`, `api`, `provider`, `model`, `usage`, `stopReason`,
  `errorMessage?`, `duration?`, `ttft?`, `conversationReadAt?` (the send time of a side turn that replayed the live
  conversation, see [Prompt-cache warming](#prompt-cache-warming-codingcachewarmc)), and for titles and ephemeral side turns `completion: {prompt?, reply}` (prompt
  only when the request did not read the conversation; each kept up to 4,000 characters). The title fork is
  `title-fork` (owned by the prompt it forked from), the title model `title`. `/session` and RPC
  `get_session_stats` add the usage of `model_usage` entries on the active branch since the latest compaction's kept
  window or `/clear` (omp `forEachActiveModelUsage`), and `/session` counts a `task` result's subagent usage.
- **`committed-head`** custom entry: the request head a primary request first sent (see Committed request heads); omp
  19.7 dropped the `system-prompt-digest` record it replaces.
- **`image-evictions`** custom entry (`{model, evicted: [keys]}`): the images a request left out for the provider's limits,
  written just before its reply; `session_image_evictions` collects a branch's since the last compaction or `/clear`, and a
  checkpoint rewind writes them again.
- **Rewrite stamps**: a message a history rewrite changed carries `historyRewriteAt` (user), `prunedAt` / `compactedAt` (tool
  result) or `shakeRewriteAt` (any), so signed thinking produced after it is not replayed against another prefix. An
  assistant message without a `model` loads as `unknown`.
- **User bash** output too long for the transcript is kept whole in a session artifact (`artifactId` on the
  `bashExecution` message).
- **Exit diagnostics** (`coding/restore.c`, omp `session/exit-diagnostics.ts`): every `tool_execution_start` event
  appends a `tool_execution_start` custom entry before the tool runs (`{toolCallId, toolName, startedAt, args?, intent?}`,
  `args` only the `command` / `path` arguments, each cut at 200 UTF-16 units plus `…`), so the result follows it on the
  branch. When an app is torn down (`app_free`: a normal end, kind `normal`, reason `dispose`; a running subagent its
  top-level session's teardown cut off, `exit` / `process_exit`) or a termination signal ends the process
  (`coding/postmortem.c`: every live session, `sigterm` / `sighup` / `sigint`, kind `signal`), a `session_exit` custom
  entry `{reason, kind, recordedAt, pendingToolCalls?}` closes the current branch, once per app and before the turn is
  stopped, so the aborted results follow it. `pendingToolCalls` is omp's collectPendingToolCalls (the last assistant's
  calls without results, merged with their start markers, in omp's key order). Nothing is written without an
  assistant message or a pending call, or for a session another running process holds the lease of. A fatal signal
  (omp's uncaught exception, kind `fatal`) records nothing: the crash handler cannot append async-signal-safely.
  Reading them back: a `-c` / `-r` / `--fork` launch warns `Previous session ended while N tool call(s) remained
  pending: …` (describePendingToolCalls; a TUI warning, else a yellow stderr line), and any resumed session whose
  recorded exit follows a non-terminal tail (an RPC / ACP process a signal ended) gets "outcome unknown" results and the
  interrupted-turn abort appended before its context loads (sdk.ts; `app_recover_exited_turn`); `--restore` reads
  the same entries with the exit assumed.
- **Model on resume** (startup and session switches, omp's getRestorableSessionModels + resolveSessionModelSelector):
  the model of the last `model_change` on the branch when its role is not `default` or `fallback` (a `/switch` pick,
  the plan model, a cycled role), then the default role's (legacy sessions: the newest assistant message's model);
  the first that names a registered model (exact `provider/id`, a registered literal id beating a `:level` suffix, an
  `@upstream` one naming its aggregator base) whose provider has credentials. The session's thinking entry sets the
  level, else that selector's `:level`.
- **Write failures** (disk full, a read-only session dir) never leave a hole in the parent chain: like omp's
  `#rewriteRequired`, the entries stay in memory and the next entry rewrites the whole file (temp file + rename). The
  first failure of an episode is reported once (`session_take_persist_error` → a `session-persistence` notice: an
  interactive warning, print mode's stderr line, an RPC `notice` frame with `source: "session-persistence"`); print mode
  retries at shutdown and, if the store still fails, prints omp's "still failing at shutdown" line and exits 1.
- **Context rebuild** (`session_build_context`) walks root → current leaf. It restarts after a
  `reset_boundary`, replaces everything before a `compaction`'s `firstKeptEntryId` with the summary
  (rendered through `compaction-summary-context.md`), includes branch summaries, and reports the
  latest model and thinking selections.
- **Branching**: `session_branch()` moves the leaf (`/tree`, RPC `navigate_tree`); new
  entries then grow a new branch. `session_fork()` writes a new file containing only root → leaf
  (`--fork`, `/fork`, and the rewind selector's `/branch` / Esc Esc pick). Labels (`set_label`) annotate entries.
- **Ownership lease**: the first write of a session takes an exclusive `flock` on
  `<agent dir>/run/session-owners/<id>` (omp's `sessionLeasePath`), held until the session is freed or the process
  exits; `session_lease_held()` probes it. A switch opens its target before it lets the current session go, so a
  failed switch keeps the lease; a reload of the same session hands the open lease over (`session_hand_over_lease`)
  with no gap another process could claim it in.
- **Listing / resume**: `session_list` (one project) and `session_list_all`; `-c` continues the
  newest one for the cwd that no other running process writes (its lease is free), else starts a new one;
  `-r <id-prefix|path>` resumes. Export to Markdown/HTML lives here too.
- **Threads**: one thread writes a session at a time (the prompt worker during a run, the UI or RPC thread while
  idle) and may read `session_t` fields directly. Other threads read through the locked calls
  (`session_current_path`, `session_leaf_dup`, `session_title_dup`, `session_path_to`, `session_get`,
  `session_build_context*`): the TUI rebuilds the transcript on `auto_compaction_end` while the worker keeps
  appending, the status line shows the title the worker may rename, RPC `get_entries` / `get_tree` run beside a
  prompt. Every mutation holds the session's recursive mutex, and code that edits entries in place (the dead-end warning
  stamp in `compaction.c`) or plans on the branch before appending (shake, the stale-result prune) wraps the edit in `session_lock` / `session_unlock`. Never
  hold the session lock while waiting on the UI thread.

### Compaction (`src/coding/compaction.c`)

Context maintenance ports omp's `session-maintenance.ts`, `compaction-methods.ts`, `session-handoff.ts`
and `agent/compaction/{compaction,shake,pruning,openai,anthropic}.ts`. Token counts are local
chars/4 estimates (omp uses its tokenizer); provider usage floors them where omp does.

- **Preparation** (`prepareCompaction`): the branch after the latest readable compaction (or reset
  boundary) is cut with omp's `findCutPoint`: the oldest suffix fitting `compaction.keepRecentTokens`
  (shrunk to the recovery band under the trigger and by the billed/estimated ratio), cut only at
  user/assistant/custom turns, so a cut inside a turn is a *split turn*. The files results name (`details.readTarget`,
  `editedPaths`; the call's own path for older sessions) plus the previous summary's lists become the `<files>` section.
- **Soft summary** (`compact()`): the summarized messages are serialized in the summarizer's transcript
  dialect (`src/ai/dialect.c`: xml, anthropic, glm, gemini, gemma, kimi, qwen3, deepseek, minimax,
  harmony, hermes; shared with branch summaries) into omp's `<conversation>` /
  `<previous-summary>` prompt with `summarization-system.md`, `maxTokens = min(0.8 × reserve, 16384)`
  and the session thinking level. A split turn adds a turn-prefix summary; a short summary
  (`compaction-short-summary.md`) labels the entry. Oversized histories are folded through
  input-budget windows. Candidates follow `app_compaction_candidates()` (the model's compaction
  target, the session model, chat roles, the largest window).
- **Provider-native ("remote")**: OpenAI Responses `POST …/responses/compact` (provider `openai`, or a
  model with `remoteCompaction.enabled`) stores `preserveData.openaiRemoteCompaction`
  (`replacementHistory`, `compactionItem`) whose items replay verbatim on later requests; the Anthropic
  compaction beta (`compat.supportsServerCompaction` on a supported route) sends `compaction:
  {type: "summarize", instructions}` with `compact-2026-09-04`, keeps the signed block in
  `preserveData.anthropicCompaction` and replays it as a `compaction` block at the head of the kept
  tail. A native failure falls through to the next method. The context is built for the model that reads
  it (`session_build_context_as`): a model that cannot replay the newest OpenAI payload (another provider, or a
  non-Responses API) stands on the newest compaction it can read and carries the raw history behind the
  unreadable one, a model switch rebuilds the agent's messages when the two models stand on different
  boundaries, and compaction preparation re-expands a trailing payload the active model cannot reuse. A session-only
  switch (`/switch`, Alt+P) to a model that cannot read the current OpenAI-native compaction and cannot hold the history
  behind it compacts first, starting with a handoff by the current model (one request instead of a summary of all that
  history, even outside `methodOrder`); when that pass fails the switch still runs (omp e5014b6962, dce1b54a61).
- **Method ladder** (`compaction.methodOrder`, default remote → handoff → snapcompact → shake → soft):
  manual `/compact` (and plan approval) uses remote/soft and ends an order that omits `soft` with it, so a manual
  pass always compacts (a `/compact <mode>` keeps the mode's pinned chain); a failed method warns and falls through only
  when a runnable method follows, else its own error stands; automatic passes
  (`cmp_auto`) run the first usable method and fall through on failure or when a pass would not reduce
  the context. Handoff is skipped for overflow; snapcompact is not implemented (explicit
  `/compact snapcompact` reports it, the ladder passes over it). Shake elides tool results and large
  fenced/XML regions outside a protected recent tail into a `local://N.log` spill and falls back when the
  context stays above the recovery band. A shake (and `/shake images|thinking`) never rewrites history: it appends a
  `shake-delta-v1` custom entry whose ops (`src/session/shakedelta.c`, omp `shake-delta.ts`) edit only the model's view
  of the entries before it, each checked by a wyhash digest of the text it replaces (block splices address UTF-16
  offsets), with a `{method: "shake", trigger: "shake", tokensBefore, tokensFreed}` marker. Every context build and the
  next shake read that projected view, so the transcript keeps the original messages; omp's sessions replay the same
  way, including its collapsed tool exchanges (emptied call, `[collapsed 1 tool call (<tool>) — recover: …]` in the
  result) and its legacy-free op set (a `toolCallArg` op is never replayed, omp efd53c27ef). A delta is a prompt-cache
  prefix boundary like a compaction. Summaries say "model context" ("Dropped N images from the model context."). Handoff generates the document over the live context
  (`tool_choice: none`, `auto-handoff-threshold-focus.md`; `compaction.handoffSaveToDisk` writes
  `handoff-<time>.md` to the session artifacts) and commits it with `method: "handoff"`, rendered
  through `handoff-summary-context.md`. A document without a `## Goal` heading line (text before it is allowed) is
  rejected (an automatic handoff moves on to the next method, `/handoff` reports "Compaction failed: Handoff generation
  produced an invalid document"). Before sending, the prepared request (system prompt, tool schemas, transformed
  history, handoff prompt) is counted against the model's window without usage anchors or a tokenizer margin, stopping
  at the first message past it (omp `countContextOverrun`); one that leaves less than the smallest output a request
  asks for (window − 64 − 1024) is refused locally ("Handoff input does not fit …"), so automatic and speculative
  passes move on without calling the provider. The document is capped at 16,384 output tokens; one cut off there fails
  as `Handoff generation failed: model output ended incomplete (stopReason: length)`, and with
  `compaction.handoffTimeoutSeconds` (> 0) a generation running longer fails as `Handoff timed out after Ns
  (compaction.handoffTimeoutSeconds)` (a failure, not a cancel: the ladder moves on). Regular history summaries ask for
  `min(0.8 × reserveTokens, 16384)` output tokens, or `compaction.summaryMaxTokens` (clamped to the summarizer's
  `maxTokens`); each summarization window is packed against the summarizer's input budget (`0.8 × window − output`)
  less the summary it actually carries, and a provider context overflow halves the window and retries it. While a
  retry fallback stands in for a primary that cannot replay the fallback's OpenAI-native compaction (another provider,
  or not a Responses api), `remote` drops out of the configured order (`soft` when it was the only method).
- **Triggers**: after each turn (`cmp_after_turn`: stale-read supersession and useless-result elision
  with `compaction.supersedeReads` / `dropUseless`, appended as a branch-local `shake-delta-v1` of `prune` ops so the
  transcript and other branches keep the original outputs, then the threshold), between
  tool-loop turns (`cmp_mid_turn`, `compaction.midTurnEnabled`, through the agent's `turn_boundary`
  hook), before a prompt (`cmp_before_prompt`), and on context overflow (every attempt, with a retry
  of the failed turn). With `compaction.asyncEnabled`, a background thread prepares the summary or
  handoff document inside `[threshold − lead, threshold)` and a threshold pass in the grace band
  defers to it; the armed result is committed by the next pass when still valid for the branch. A remote speculation
  that fails for a reason a retry would hit again (anything but a 429, 5xx, timeout or network error, e.g. a 404 for
  the model) latches remote compaction off for that session and model until a compaction commits: speculation runs
  the next method instead, and a threshold pass skips remote while a later method can run.
- **Failed passes** (omp 29deb9c7a9, 271a49053a): an automatic pass that failed is not repeated at every step. The same
  context is tried again at the end of the next turn, or after it was rewritten; a speculation method that failed is skipped for
  that epoch. A blank summary or one cut off by the output limit never replaces the conversation, and no request goes out once
  the pass is cancelled. A pass that needs the summary a running speculation is writing waits for it.
- `cmp_boundaries` gives the positions a session would run at (`{thresholdPercent, speculationPercent}`).
- **Dead ends**: when preparation finds nothing or a commit leaves no headroom (or no retry fit), a
  rescue always elides text inside the kept tail before it drops images; otherwise omp's dead-end warning is shown
  and stamped on the compaction entry. A threshold pass is not started at all while the system prompt and
  tool schemas alone exceed the recovery band: it blocks automatic continuation and warns once per session
  (`Compaction cannot create headroom …`), so it never loops every turn.
- **Commit**: `session_append_compaction_ex()` writes omp's entry fields (`shortSummary`,
  `tokensAfter`, `method`, `providerReplayThroughEntryId`, `details`, `fromExtension`, `preserveData`),
  the context is rebuilt and `auto_compaction_start` / `auto_compaction_end` events (omp's shapes) go to
  RPC and the TUI.

`app_compaction_threshold()` gives the trigger (`compaction.thresholdTokens`, `thresholdPercent`,
per-model `compaction.modelThresholds`, else the reserve-based budget, which stops at 690K tokens on 1M-class
windows since omp 19.3; a percentage, a fixed trigger or a model base is not capped); the status-line gauge uses the
same value.

**`/handoff` = `/compact handoff`** (`app_handoff_background`; omp `compact(focus, {mode: "handoff"})`) is a background
compaction: it prepares against a snapshot of the branch (the cut point and the handoff request built from the live
messages) and generates the document on its caller's thread without interrupting the live turn or holding follow-ups.
The result applies at the first safe boundary: between tool turns (`cmp_mid_turn`), at the run's end
(`cmp_after_turn`), or once idle through the mode's hook (the TUI's UI thread, RPC under its run lock). Messages that
arrived meanwhile stay after the summary verbatim. A newer compaction, a reset or a branch change that dropped the
snapshot discards it ("Conversation changed while compacting; discarded the summary"); Esc in the TUI, `abort` and
`abortCompaction` cancel it ("Compaction cancelled"). A threshold pass waits for it (omp bc5b941da7) rather than discarding its snapshot. The TUI shows
`Compacting context in the background… (Esc to cancel)` in the working row while idle and a right-aligned HUD row with
its clock above the working row beside a turn; it reports "Compaction complete" or "Compaction failed: …". RPC
`handoff` runs in the background with one `manual_compaction_start {mode: "handoff"}` / `_end` pair.

## System prompt assembly (`src/coding/discovery.c`)

`discover_all()` collects three kinds of input. `build_system_prompt()` then renders omp's
templates with the result. The system prompt is a list of parts:

1. `system-prompt.md`, or `custom-system-prompt.md` when a custom prompt is given (`--system-prompt`
   text or file, or `SYSTEM.md` in `.omc/`, `.omp/` or the agent dir), or a user template
   (`--system-prompt-template`, `SYSTEM_TEMPLATE.md`, the `systemPromptTemplates` setting), with tool inventory and
   labels, tool-command docs, skills, rules, internal-URL docs, delegation settings (`delegationTier`:
   the catalog delegation bias, `balanced` without a rule, lifted to `eager` by `task.eager` in the main
   agent only; `task.*`), personality (`personality` setting or `PERSONALITY.md`) and the model name;
2. `project-prompt.md` (workstation: OS, arch and, on Linux, a cgroup `Memory limit` / `CPU limit` below the host's,
   since `free` and `nproc` inside a container show the host's; context files, cwd), a prompt document whose `{% slot append %}` anchor gets the
   append prompt (`--append-system-prompt` or `APPEND_SYSTEM.md`) as a verbatim block. Generated memory, auto-learn and
   MCP blocks come first; with user text as well, `user-append.md` places them in its `{% slot generated %}` anchor
   and the user text under `## User Instructions`. omc ends the document with a paragraph of its own for the main agent ("Treat my
   request as a goal, not a literal spec…"); subagents don't get it.

Each context file is closed (`prompt_close_code_fence`: a fence it leaves open) and formatted (`prompt_format`) on
its own before it is placed, since rendering no longer formats the prompt. A user template renders leniently (a
missing value is nothing); a `--system-prompt-template` that does not compile fails the launch (`error: Invalid system
prompt template: TemplateError: …`), a discovered `SYSTEM_TEMPLATE.md` or `systemPromptTemplates` file that fails to
render is logged and the bundled prompt is used.

Per-model instructions (omp 7b603c3732): each Markdown file in `model-instructions/` under the agent dir (user) or the
project's `.omc/` (or `.omp/`) adds its trimmed body while a model its frontmatter selects is active. `models`
(required) and `exclude` take a glob or a list of globs, matched like `enabledModels` (case-insensitive, against
`provider/id` and the bare id); every matching file applies, user files first, then project files, each by name, and a
project file shadows the user file of the same name. `at` names the `{% slot %}` anchor of `system-prompt.md` the text
goes to the end of (`engineering`, `skills_rules`, `tools`, `general`, `tool_io`, `specialized_tools`, `exploration`,
`delegation`, `before_editing`, `verify`, `cleanup`, `delivery`, `critical`), default `append`: the project block after
the append prompt. A user template may declare the same anchors; text for an anchor the rendered template lacks
(every anchor under a plain `SYSTEM.md`) goes to `append`. A file with an unknown key, an unknown anchor, missing or
malformed globs, malformed frontmatter or an empty body is skipped with a log warning naming every problem. The files
are read on every rebuild; a retry fallback keeps its primary model's instructions, so the hop reuses the prompt.

Every rebuild reads the prompt files from disk (promptFiles): `--system-prompt` and `--append-system-prompt` values
that name a regular file at launch (kept as absolute paths; a path that cannot be inspected, e.g. permission denied,
fails the launch with `EACCES: permission denied, stat '<path>'`), the `--system-prompt-template` file, `SYSTEM.md`,
`SYSTEM_TEMPLATE.md`, `APPEND_SYSTEM.md` and `PERSONALITY.md`. A CLI file that turns unreadable (or a template that
turns empty or malformed) keeps its last loaded text (`prompt_files`). `/reload` applies such an edit now.

`app_rebuild_system_prompt()` proposes a re-render when tools, MCP servers, skills, memory, settings or workspace roots
change; whether it reaches the model now is the committed head's decision (below). The prompt is byte-stable across
turns: the volatile date and cwd ride on user messages instead (below).

### Committed request heads (`src/coding/head.c`)

Every request is an extension of the last, except at a sanctioned fold (omp b71f0e1662; `session-tools.ts`
`#commitHead`, `agent-session.ts` `headFoldAllowed`). Each model has a committed head: the base system prompt and the
pinned tool specs (`agent_t.wire_tools`, omp `WireTools`) its requests send, keyed by provider, model id and upstream
pin (`agent_model_key`, omp `wireModelKey`). Calls always execute against the live tools; only the wire moves at a fold.

- **Fold or hold.** A live change renders a candidate over live state (`app_render_base`) and folds it when allowed:
  the head was never sent, the model's prompt cache is persistent, cold (`cachewarm_prefix_warm`: the branch's newest
  cached reply of that model, or the warmer's live entry, is past its lifetime, or a compaction or missed refresh
  followed it) and no dispatched request is writing it, or a forced event happened since the head was folded.
  `context.applyToolChangesImmediately` also folds a change of the declared tools. Otherwise the change is held:
  the hidden `tool-roster-notice` (tools enabled, withdrawn, with changed parameters, or restored, each told once),
  the `mcp-instructions-notice`, the tool-command mount notice and the `skill-notice` tell the model, with the next
  user prompt and at the next tool-loop boundary. Reverting a change clears what it held. The notice baselines
  (skills, MCP instructions and routes, mounted commands) follow only what a fold declared (`app_render_commit`).
- **Reconcile** (`head_before_call`, the agent's `before_request` hook): before each model call held drift folds once
  allowed (a cache that went cold during a pause), an unsent head re-pins the live tools for free, and a model change
  takes that model's own head: one still warm from earlier in this process (or persisted on the branch) is reused
  unchanged, so a round trip back reads its cache.
- **Forced events** (`head_force`): compaction, shake, tool-output pruning (`app_reload_context`), `/memory clear`,
  plan mode changes and `/reload`.
- **`/reload [tree] [keep]`** (alias `/refresh`; `app_reload`, `head_reload`, omp `foldHead` / `reloadContext`): a main
  session runs the host's reload first (the TUI reconnects its MCP servers; the TUI and ACP republish the task agents
  in the `task` description; skills and file commands everywhere, re-advertised to RPC/ACP clients), a subagent (its
  focused view) reloads only its own skills; then context files and rules are read again and the head folds when the
  live head differs ("Reloaded. The next request rewrites the cached prompt (one cache
  break)."), else "Reloaded; the model already has the current context.". `keep` only proposes the new head,
  held while the cache is warm ("Reloaded. Changes are held for the warm prompt cache; `/reload` applies them now." or
  "Reloaded; the model already has the current context."). `tree` repeats it on every live subagent below the session
  (`agents_each_descendant`): "Reloaded N subagent(s) (M changed)." (no count with `keep`) or "No live subagents to
  reload.". Another word: "Usage: /reload [tree] [keep]". The TUI completion reads "Reload: changes held to fold;
  /reload applies them now" / "Reload: nothing held to fold; picks up disk edits" for the focused session, and the
  option rows add "(changes held to fold)" / "(nothing held to fold)". While the main session works, the TUI says "Reload
  queued; it runs once the agent yields." and runs it then.
- **Persistence.** The first request that sends a fold writes a `committed-head` custom entry
  (`{version, modelKey, systemPrompt, wire: {modelKey, tools, standby: [], intentTracing, pruned: false},
  parameterHashes}`; parameter hashes are `Bun.hash(JSON.stringify(schema))` in base 36, so omp reads them), placed
  before the prompt's user message as omp's queued write lands. A transcript change (resume, `/new`, a switch,
  branch or tree move, `/clear`) restarts the heads: the branch's newest head for the current model (searched back to a
  `/clear` boundary) stays committed while its cache may be warm; one another version rendered counts as folded before
  the restart, so it folds at its next use. HTML exports keep the entry with its data cleared (`entriesForExport`).
- Side requests that share the conversation prefix (compaction summaries, handoff, ephemeral turns) send the
  committed tool head too.
- Not ported: provider tool carries (Anthropic tool controls, OpenAI Responses `additional_tools`, standby tools),
  extension prompt rewrites, security-setting and account-failover folds (omc has neither the security scan,
  secret obfuscation nor retry account rotation). A tool redefined mid-conversation breaks no cache: its pinned spec
  stays and the `tool-roster-notice` tells the model (omp also sends the new definition inline where the API takes one).
- A fork inherits its parent's prompt-cache key (header `providerPromptCacheKey`: the parent's own inherited key, else its
  id) and sends it until a request goes out with another model or thinking level (`app_fork_cache_key`); on Codex it is
  also the `session-id` route (`cache_affinity_session_id`), since the backend routes caches by that header.

### Prompt templates (`src/prompt/template.c`)

Port of omp's renderer (`utils/src/template.ts`, `prompt.ts`, v19.4), a strict subset of Jinja2 with renderer-owned
layout. `{{ expr }}` outputs a value; `{% if %}`/`{% elif %}`/`{% else %}`, `{% for x in xs [if cond] [sep "…"] %}`
(with `{% else %}`, `loop.index/index0/first/last/length`, `{% for k, v in obj %}`), `{% set x = … %}` and
`{% set x %}…{% endset %}`, `{% filter name(args) %}`, `{% block name %}…{% endblock %}` and `{% slot name %}`
anchors, `{% raw %}` and `{# comments #}`; `{%-`/`-%}` strip the neighbouring whitespace. Expressions: literals
(`none`, `true`, lists, dicts), `.attr`, `[index]`, `not`/`and`/`or`, `??`, comparisons, `in`/`not in`,
`is [not] defined`, `~`, `+`, `-`, `a if c else b`. Filters: `join`, `length`, `default`, `tojson`, `plural`,
`wrap`, `trim`, `verbatim`, `fence`, `tagged`, `indent`, `level`, `format` (omp's `yield_schema` is not
registered: omc never passes `outputSchema` to the subagent prompt). Scope is lexical: `set` and loop variables never
reach the caller's context.

Values are strict: outputting or iterating an undefined or null value, or outputting an array/object, is a
`TemplateError` with omp's text and position (`` `{{ x }}` is undefined (line 3:5: a {{ x }}) ``); Handlebars tags get
the migration hint. Bundled prompts render strictly (`tpl_render`, `prompt_render`); an error is logged and the
prompt re-rendered leniently, and `OMC_TEMPLATE_STRICT=1` (set by `make test`) aborts instead (`warn` prints every
error and goes on). User templates render with `lenient`, a `name` for diagnostics and, for commands, a
`substituteText` hook (`tpl_opts_t`).

Layout belongs to the renderer: a line that holds only tags and renders blank disappears, blank lines collapse to
one and are dropped at the edges and before a closing `</tag>` line, a heading left empty by an optional value is
dropped, a standalone `{{ value }}` is laid out as an indented block, and interpolated values are opaque (never
trimmed, collapsed or parsed). `prompt_format` (omp `format`, the old post-render pass) now runs only through the
`format` filter and for context files. Prompt documents (`tpl_doc_*`, `prompt_doc`) fill named anchors with text
blocks or heading-aware fragments (prepend / replace / append, headings re-levelled under the anchor);
`tpl_parameters_ex` is `Template.parameters` (root names, and which are required).

**Context files.** User level: `<agent dir>/AGENTS.md`, `~/.agent(s)/AGENTS.md`. Project level,
farthest ancestor first: `.agents/AGENTS.md`, `.agent/AGENTS.md`, `AGENTS.md`,
`CLAUDE.md` (the first wins at one depth). Also the nearest `.omc/` / `.omp/` copy,
`.claude/CLAUDE.md` and `contextFiles.extra`. Other agents' user-level config (`~/.claude`, `~/.codex`,
`~/.config/opencode`, `~/.cursor`, `~/.codeium/windsurf`, `~/.copilot`) is never read (omp 55237d7e69, which also
removed the Gemini, Copilot, Cursor, Windsurf, VS Code and Cline providers); see the first-launch offer below.

**First-launch offer for inherited config** (`coding/foreigncfg.c`, omp modes/foreign-config-migration.ts). A user
whose global or project config opted into another agent's `~/` config (`enabledProviders`, a legacy
`skills.enableClaudeUser` / `skills.enableCodexUser` / `commands.enableClaudeUser` / `commands.enableOpencodeUser`, or
`CLAUDE_CONFIG_DIR`; `disabledProviders` wins) is asked once per tool, on the next interactive launch (after the
`worktree.onStart` question), whether to keep what was inherited: context files (as `<agent dir>/AGENTS.md`),
skills, commands (nested ones flattened to `ns:name`), Codex prompts, Cursor/Windsurf rules and MCP servers from
`mcpServers` JSON files. "Keep, symlinked" links each file, "Keep, copied" copies it; MCP servers are added to the
user `mcp.json` either way; taken targets are left alone and reported. Codex/OpenCode MCP servers and Claude Code
plugins are only named. `<agent dir>/foreign-config-reviewed` records that the offer ran.

Project discovery has three ancestor walks, each with omp's bound (`coding/discovery.c`):
- `.agent(s)/` dirs and `.claude/skills` (agents.ts `getProjectPathCandidates`, claude.ts `loadSkills`): the cwd up to
  the repo root (a `.git` entry), else up to home, else up to `/`; home itself is skipped.
- native `.omc/` / `.omp/` dirs and their skills (builtin.ts `getProjectAncestorDirs`): the same, but never at or past a
  ceiling (home, `os.tmpdir()`, `/tmp`, `/var/tmp`), and without a repo an inactive user layout (`<dir>/.omc/agent`,
  `<dir>/.omp/agent` that is not the agent dir) is skipped.
- `AGENTS.md`, `CLAUDE.md` and `contextFiles.extra` (helpers.ts `loadStandaloneContextFiles`): without a repo up to home
  (included) under it, else up to `/` (excluded); a repo nested below home continues to home (excluded); other repos
  stop at their root; dot-named directories are skipped, except the project root itself (the repo root, or the cwd
  without one), so a repo cloned to `~/.dotfiles` loads its own files.

`@path` imports (`coding/atimports.c`, discovery/at-imports.ts) expand in context files, `SYSTEM.md`, `APPEND_SYSTEM.md`
and a file given to `--append-system-prompt` (its literal text is left as is): an `@` at line start or after a space or
tab whose token starts with `./~A-Za-z0-9_-` inlines that file, resolved against the importing file's directory (`~/`
against home; `\ ` is a space; trailing punctuation is grammar). Fenced code and inline code spans stay as written;
imports nest 5 hops, a cycle or an unreadable file leaves the token, and at most 256 files expand per document.

**Skills** (`SKILL.md` with frontmatter). Sources: `.omc/skills`, `.omp/skills`,
`<agent dir>/skills`, `.claude/skills` up the tree, `.agents/skills`, plugins installed through omc's
registries (`coding/plugins.c`; Claude Code's own `~/.claude/plugins` registry is not read), `.codex/skills`,
`.opencode/skills`, and auto-learn managed skills (lowest priority). The first name wins. `--skill <path>` (repeatable;
also under `--no-skills`) adds a skill directory, a `SKILL.md` (its directory) or a skills root outside discovery; such a
skill replaces a discovered one of the same name and survives every rediscovery (`/new`, skill writes, `skill://`
misses); a missing path or a file not named `SKILL.md` is logged as a warning. The system prompt lists each
skill's description as authored, whitespace collapsed to one line, never cut or model-condensed, so its trigger words
reach the model (omp 5ad9e0ab89 removed the routing-hint compression); the `/skillful` notice lists them the same way.

The system prompt lists the skills its committed head declared. A skill that `learn` or `manage_skill` writes or
deletes mid-session reloads the registry only, so `skill://` and `/skill:` find it at once while the prompt keeps its
list until the next fold. A `skill://` name no loaded skill owns rediscovers the
main session's skills (at most once every 2 seconds; a subagent's list is fixed). The model learns of what changed
through a hidden `skill-notice` message (`prompts/system/skill-notice.md`) that rides with the next user prompt:
skills added, skills whose description changed, and skills removed, compared with the prompt's list plus the notices
still in context. It is sent only while `skillful` is on and `read` is active (session-tools.ts `takeSkillNotice`).

**Rules** (`*.md` or `*.mdc` with `description`, `globs`, `alwaysApply`, `condition`, `scope`, `agents`, ... frontmatter).
Sources, the first rule of a name wins: `.omc|.omp/rules`, `<agent dir>/rules`, `RULES.md`, `.agent/rules` and `.agents/rules` up to
the repository root and in home, and omp's built-in rules (`ttsr.builtinRules`). `ttsr.disabledRules` drops rules by name, and
`agents` keeps a rule to the agents it names. Rules with a stream trigger become [TTSR](#ttsr-time-traveling-stream-rules-codingttsrc-codingttsr_sessionc)
rules. The others are listed in the prompt; all are readable as `rule://<name>`.

**Plugins** (`coding/plugins.c`): installed Claude Code plugins and omc's own registry are read for
their skills and slash commands (`coding/commands.c`). `${CLAUDE_PLUGIN_ROOT}` / `${OMP_PLUGIN_ROOT}` in a Claude
plugin's command file and in its skill body (a `/skill:` invocation) resolve to the plugin's install path; a `read` of
`skill://` serves the file as it is on disk, as omp's located read does. Plugin hooks, agents and marketplaces are not
ported.

### Date/cwd reminder

This ports `session/date-cwd-reminder.ts` (`coding/dcr.c`). The `transform_context` hook prepends
`date-cwd-reminder.md` (date and cwd in a `<system-reminder>`) to the first user turn of each
request, so the system prompt stays byte-stable. Every turn keeps the reminder it was first sent with. A changed
reminder (new day, new cwd) goes on a newly appended user turn, or on a hidden developer turn after the last turn when
there is none. Turns are recognised by a key (role, timestamp, attribution, ordinal), and state is held per
conversation root, up to 8.

The main loop journals each placement as a `date-cwd-reminder` custom entry, so a resumed session or revived subagent
resends its turns with the same bytes. While the session is still in memory (before its first reply) the placement is
inserted before the prompt it stamps, as omp's queued message persistence leaves it. The state resets when the history is replaced rather than continued: a switched
session, a tree move, or another writer's placements after a reload. Placements before the latest `reset_boundary`
are ignored. The auto-learn capture keeps an unjournaled injector. Side requests running next to the turn (`/btw`,
speculative compaction) never touch the session: their placements wait for the next request on the writer's thread.
The setting is `dateCwdReminder`.

### Persistent mode

This ports `session/persistent-thinking.ts` (`coding/persistent.c`). The `persistent` effort (`/effort persistent`,
`--thinking persistent`, `defaultThinkingLevel: persistent`, the pickers and Shift+Tab cycle on a model that offers it)
is an opt-in long-running mode, not a reasoning depth: only Codex models whose catalog thinking lists it run it
(`reasoning.effort: "disabled"`, with summaries), and elsewhere it falls back to the model's declared default level,
else none. While it is on, the `prepare_context` hook adds synthetic developer controls (`persistent-thinking.md`) to
each main-loop request: the instructions when it turns on, `Current time:` once a later turn follows the last control
by a second, and a task deadline (the model's `persistentTurnBudget`, else 24 hours renewed every 12, never past
`--max-time`; subagents get none). Turning it off sends one "disabled" control. Controls are not saved in the
session; each stays after the message it followed (role and timestamp, a trailing date/cwd control excluded), so
later requests resend the same bytes, and a rewritten history drops the ones it no longer anchors. Ephemeral side
turns (`/btw`), the handoff request and the auto-learn capture replay the controls up to their first own message and
add "disabled"; native compaction requests replay the ones inside their cut. A new provider session id rekeys them.

### Continue shortcut and rejected prompts

Typing `.` or `c` (`c` is a normal reply during a `/guided-goal` interview) resumes without a visible user message: a
prompt the model has not answered runs again as is, otherwise the hidden `manual-continue.md` directive goes out, and an
empty conversation reports "Nothing to resume". A compaction or branch summary is not a prompt to run again: a
conversation left with only a summary (after `/handoff` or a compaction) resumes with the directive. An empty Enter
while input is queued interrupts the turn and forces the queue into the continuation: user follow-ups move behind the
steers, and a message the loop took into the turn it aborted runs again. A prompt rejected before dispatch for a missing model or credential goes
back to the editor, never over a draft typed meanwhile. With `retry.fallbackChains` set the prompt goes out instead, so
the retry path can fall back. Background results that settle during a manual compaction wait for it to replace history.

## TTSR: time-traveling stream rules (`coding/ttsr.c`, `coding/ttsr_session.c`)

This ports `export/ttsr.ts`, `session/ttsr-coordinator.ts`, `session/ttsr-outputs.ts` and `cli/ttsr-cli.ts`. A rule with a
trigger in its frontmatter leaves the prompt's rule list and reacts to what the assistant writes:

| Key | Trigger |
|---|---|
| `condition` | regexes (JS syntax, a leading `(?ims)`, look-around allowed) against the stream while it arrives. A file glob (`*.rs`) means any edit or write of such a file |
| `astCondition` | structural patterns against the source an edit or write is about to land, once per call, before it runs |
| `question` | a yes/no question for the judge about completed output; the rule's other triggers then only decide whether it is asked |

`scope` names the streams: `text`, `thinking`, `tool`, `tool:edit(*.rs)`, `bash` (default: text and every tool). `globs` further
require a matching file, `agents` the agent (`main`, an agent definition's name, `sub`; globs allowed). Path globs match the
path as written, its absolute and project-relative forms, and its base name.

**What a call is checked as.** `edit` and `write` are read as the text they write, one check per file, whatever `edit.mode`
is: replacement bodies, added rows, created files. What an edit removes, its anchors and its headers are never matched. A
`magic` payload only describes its changes, so like any other tool it is matched as its JSON arguments.

**What a match does** (`interruptMode`, else `ttsr.interruptMode`: `always`, `prose-only`, `tool-only`, `never`):

- **interrupt**: the stream is aborted, or the call does not run. The response is dropped (`ttsr.contextMode: discard`) or
  stays with "aborted" results for its calls (`keep`), a hidden `ttsr-injection` developer message (`ttsr-interrupt.md`,
  quoting what matched) follows, and the turn runs again. Rules that do not interrupt but matched the same output ride along;
- **a quiet match on a tool call**: the call runs and its result stays as it is. One developer message after the batch's
  results carries the reminders (`ttsr-tool-reminder.md`), in call order; a rule is attached to one call of a response;
- **a quiet match in prose**: `ttsr-prose-notice.md` follows once the run would end;
- **calls outside the loop**: a match refuses an `eval` bridge call or a bash tool command with the rule as its error. A quiet
  one leads the bridge call's result; a tool command's joins the developer message.

Every match an interrupt or a call announces is a `ttsr_triggered` event with the whole rules (RPC, `--mode json`), and the
TUI's rule notice.

**Judged rules.** After a response that neither failed nor was aborted, each output (reply, reasoning, each call's files) that
reaches a question gets one judge request, in the background, with all its questions. A yes-probability of 0.7 or more
delivers `ttsr-warning.md` at the next step. A run about to end waits up to 5 seconds for the verdicts; a later one starts a
turn of its own. A failed request delivers nothing. `ttsr.judge`: `auto` asks only when the `judge` role resolves to a native
judgment model, `on` whatever it resolves to, `off` never.

**Repeats.** `ttsr.repeatMode` (`once`, or `after-gap`: again after `ttsr.repeatGap` completed turns), overridden per rule by
`repeatMode` (also `always`, a one-turn gap). The record is the turn the reminder lands in, so a reminder never re-fires its
rule. A match whose response failed leaves no record. Records are saved as `ttsr_injection` entries: a resumed session does
not repeat a `once` rule, `/new` starts over, `/reload` and `/move` keep the records of rules that remain.

**Structural patterns.** omp matches these with ast-grep. omc has no parsers: it compares token trees (`tools/astgrep.c`,
strict mode in `tools/astpat.h`), where `$X` must read as one expression, type or name, repeated metavariables must be equal,
and a match must stand where the pattern's node could stand (`foo($X)` is neither `a.foo(1)` nor `function foo(x) {`). When
that is unclear it does not match, so it misses some code ast-grep would find:

- the language only decides comments, strings and statement ends; node kinds (`kind`, `inside`, `has`) cannot be asked for;
- `$X` stands for a run of tokens within one statement, not for a whole statement, except as the only content of a block;
- optional parts that ast-grep skips are part of the text: type arguments (`foo<T>(x)` is not `foo($X)`), type annotations,
  parentheses, and quotes (`'a'` is not `"a"`);
- nested generics that close with `>>`, JSX text with an apostrophe, and nested template literals can hide code after them.

A pattern the token tree cannot express rejects the whole rule with a logged reason (`omc ttsr test -r <file>` prints it): a
metavariable inside a string or in lower case, unbalanced brackets, comments, a fragment such as `.unwrap()` or `$A +`, or a
lone metavariable. A rejected rule with a description is listed in the prompt like one without triggers.

**`omc ttsr`**: `list` shows the rules the project loads, `test` runs a snippet, file or stdin through them (or through one rule
file with `-r`), `scan` looks for matches in a directory. Judged rules are shown but never asked.

## Goal mode (`coding/goal.c`)

This ports `goals/*`: one persistent objective per session, with `active`, `paused`,
`budget-limited`, `complete` and `dropped` states. It provides the `goal` tool (`exclusive`), hidden
goal and todo context per prompt, token/time budget accounting with a budget-limit steer, and
automatic continuation turns after a run (stopping when there is no progress). Interrupts pause the
goal. State persists as `mode_change` entries and is restored on resume. Entry points: `/goal`,
`/guided-goal`, `--goal <objective>`, RPC `goal`. Continuations are allowed in the modes listed in
`goal.continuationModes`.

## Advisor (`coding/advisor.c`)

This ports `advisor/*`. A second model (`modelRoles.advisor`) shadows the primary agent on its own
thread. It receives incremental transcript updates, can verify suspicions with read-only
`read`/`grep`/`glob`, and reports through an `advise` tool with severity `nit`, `concern` or
`blocker`. Notes reach the primary as hidden `<advisory>` messages: steered mid-run, or (at or above
`advisor.continueSeverity`, default `concern`) as a continuation turn after the run.
Lower-severity notes appear as notices. It is enabled with `advisor.enabled`, `/advisor` or RPC
`set_advisor`.
A continuation an advisor note starts supersedes the reviews of the work it revises still queued (the one whose
note started it is kept): they are held and reviewed with the continuation's final boundary, so they cannot re-raise
what is being fixed. An `advise` call from a cancelled review records nothing (`Dropped: this review was cancelled.`).

## Memory and auto-learn (`coding/memory.c`, `memstore.c`, `autolearn.c`)

- `memory.backend` selects `off` (default) or `local`. The other omp backends (hindsight, mnemopi,
  sharpshooter) are recognized and treated as off.
- The **local** backend runs omp's startup pipeline in the background. Stage 1 extracts summaries
  from idle past sessions (`stage_one_*` prompts, leases, retries, watermarks). Phase 2 consolidates
  them into `MEMORY.md`, `memory_summary.md`, `skills/` and `rollout_summaries/` under the memory
  root, with secrets redacted. A per-session memory block is added to the system prompt append, and
  `memory://root` exposes the files. The block a session's first prompt build read is recorded on its branch as a
  `memory-snapshot` custom entry `{root, summary, learned}` (again when the startup refresh changes it); later builds
  of that session, a resumed process included, reuse the latest record for the same memory root instead of rereading
  the files another session may have changed. `/memory clear` appends an empty record, so the next build rereads them.
- omp keeps job state in SQLite. omc stores the same tables in `<agent dir>/memory-state.json`,
  with `flock` plus atomic rewrite per transaction (`memstore.h`).
- **Auto-learn** (`autolearn.enabled`) adds the `learn` and `manage_skill` tools, isolated managed
  skills in `<agent dir>/managed-skills` (strict names, symlink and size checks), standing prompt
  guidance, and a post-stop private capture turn.
  The private capture turn advertises the main turn's tool list in its order, so it reuses that turn's prompt cache
  (it sends the main session id as the cache key and keeps its own provider session id); every tool but `learn` and
  `manage_skill` is a copy that refuses the call without running anything. A capture stops after `autolearn.maxTurns`
  model requests that went on with tool calls (default 10, read per capture), or once it repeats a tool call by the
  `model.toolCallLoopGuard` rules, with an `auto-learn:` info notice saying why.

## Prompt-cache warming (`coding/cachewarm.c`)

The main loop's latest request is kept warm (`providers.cacheWarming`: `off`, `streaming`, `idle`; task subagents are
capped at `streaming`) only when the catalog declares the provider's refresh (`promptCacheRefresh`): `prewarm`, a
`max_tokens: 0` request on the provider's own HTTPS endpoint (first-party Anthropic; sent non-streaming, it returns
usage; a 400 stops warming the model for the rest of the session, with no replay fallback), or `replay` (Bedrock
Converse), the request under the wire API's minimum output cap (16 tokens on Responses, OpenRouter's Responses route
included; one on Messages and Converse, with adaptive thinking counted against it and an empty reply accepted) read to
its terminal usage and priced with the session's mean
billed replay output (512 tokens before the first). Other providers (OpenRouter, gateways) let entries
expire ("provider has no prompt-cache refresh"). A side turn (recap, composer prediction, first `/btw`, title fork) that
read the whole cached conversation restarts the entry's lifetime (its usage entry's `conversationReadAt`), until a model,
thinking or tier change, or a side turn that wrote an entry of its own. A decision is due at 90% of the tier's lifetime (the model's
`promptCache`, else five minutes; at least ten seconds before expiry). While Anthropic's cache keepalive renews the
entry's request (`cache_touch`, `providers.anthropic.cacheKeepalive`, on by default) the entry lives at least until the
renewal lapses, and decisions wait until a minute before it. A completed response that neither read nor wrote the
cache stops warming. Idle phase: refresh while 15% of the miss cost minus the refresh clears $0.05, for 30 minutes.
Streaming phase (ski rental): refresh while the refresh spend since the last request plus the next refresh stays
within the cheaper buy-out: letting the entry expire, or a bridge compaction (`providers.cacheWarmingStrategy`
`auto`/`keepalive`/`compact`, prompts past min(`cacheWarmingCompactPercent` of the window,
`cacheWarmingCompactTokens`)). A bridge is decided a minute before expiry and runs as a background speculation
(`cmp_bridge_start`, remote or handoff, never soft) over the history before the pending tool call; its armed result
commits at the next mid-run boundary whatever the threshold, and one that failed before a provider accepted it is
replaced by one refresh. `cache_warming_start`/`_end` carry the `method`.

## Titles (`coding/title.c`)

Under `title.generator: fork` (the default), when the reply to the user's first substantive message
begins, a side request on the same model, system prompt, tools and history asks for a card title
such as `🧪 FLAKY: Fix flaky park tests` (a code of 1-8 capitals or digits; a longer one keeps its first character
and drops later vowels before the cut, `NOTIFICATIONS` → `NTFCTNS`). This reuses the prompt cache. Low-signal input
(greetings, acks) is skipped. The `tiny` generator and the fallback use the title model with
`title-system.md`: the tiny/commit/smol role candidates are asked in turn, and a provider error or an unusable reply
(empty, cut off after `<title>`, over the length limits, or, under the default prompt, a copy of one of its
`<title>` examples: `title_copies_example`, which custom prompts such as `/tan`'s skip) moves on to the next one, while a clean decline (a closed
empty `<title/>` / `<title></title>` or `none`, quoted or with a trailing `.!?`) ends the search without asking a
fallback model (`title_judge_reply`, omp `extractGeneratedTitle`). Titles are applied on the agent thread and written
to the title slot.
`OMC_NO_TITLE=1` disables them (RPC mode always does). Every billed title request (the fork, each
title-model attempt, errors included) is journaled as an off-transcript `model_usage` entry with
`purpose: "title-fork"` (the fork) or `"title"` (the title model) and charged to the session's cost gate, so `/usage` and `--max-cost` count it.
Compaction requests are journaled the same way (usage only), under the method that made them:
`compaction:remote` (provider-native, including OpenAI `/responses/compact`, priced from its `usage`),
`compaction:soft` (local summary requests) and `compaction:handoff` (the handoff document).

## Plan mode

`src/coding/planmode.c` holds the state; the TUI flow is in `src/modes/interactive.c` and the review
overlay in `src/ui/planreview.c`. `/plan`, `plan.defaultOnStartup` (fresh interactive sessions only),
omc's `--plan-mode` flag, ACP `session/set_mode` or the API option enter it. In RPC and ACP, `/plan on`, `/plan off`
and a bare `/plan` (toggle) set it (`Plan mode on.` / `Plan mode off.`; `/plan <task>` turns it on and prompts the
task); entering is refused while `plan.enabled` is off (`Plan mode is disabled. Enable it in settings
(plan.enabled).`), in a `--plan-yolo` or `--no-tools` session, or while a goal is set (`Exit goal mode first.`), and
print mode answers `Plan mode is not available in this mode.`. RPC plan mode keeps the session's model, starts on
`local://PLAN.md`, and belongs to one transcript: a new, switched, forked or reopened session starts outside it (a
transcript whose branch ends in plan mode gets its exit journaled). Entering interactively first
switches to the `plan` role model (restored on exit), then appends a `mode_change` entry (`plan`,
`data.planFilePath`, default `local://PLAN.md`, plus `prePlanModelIdentity` / `prePlanThinkingLevel` when the plan role
replaced a model). Resuming re-enters the mode recorded by the last `mode_change` on the branch and takes the pre-plan
model and level from it, so ending plan mode in the resumed session restores them (an identity that names no available
model restores nothing; an `@upstream` one names its aggregator base); a recorded `plan_paused` (older sessions) reads
as inactive, since one `/plan` now ends plan mode; `/new` (and RPC `new_session`) ends plan mode and restores the
pre-plan model before the new session records it. Each prompt carries
`plan-mode-active.md` as a hidden developer message (`plan-mode-context`, attribution `agent`, after the
`plan-mode-reference` and before the goal context; `app_plan_mode_message`), steered into a running turn when plan mode
starts mid-turn; it is never persisted, legacy persisted copies are left out of restored context, and every exit
(`/plan` off, approval, `--plan-yolo` hand-off, a session switch) drops it from live history and the queues
(omp `#dropModeContext`). The `before_tool` hook
enforces a read-only working tree:

- `write` only to `local://…` (the plan is submitted with the `propose` command);
- `edit` only on `local://` files;
- `bash` commands that look state-changing (rm, mv, git commit/push/checkout, package installs,
  `sed -i`, redirections to files, ...) are refused.

A plan turn that ends in plain text gets the decision reminder (a developer message) and one more
turn with `tool_choice: required`, at most three times before a user turn, `ask` or a proposal.

**Proposal.** The agent writes `local://<slug>-plan.md`, then runs `propose <slug>` (a bash tool command; a top-level
`propose` tool when `bash` is off). The plan is resolved like omp's `resolveApprovedPlan` (supplied slug, a state plan
the scan cannot see, `local://*plan.md` newest first, the state plan); the dispatch record on the bash result
(`details.toolCommands[]`, or the direct tool's details) carries
`{tool: "propose", mode: "execute", args: {title}, inner: {planFilePath, title, planExists}}`.
What happens next depends on the host:

- **TUI** (`plan_review_ui`): the result is `Plan ready for review.` and the next model request is
  aborted as an internal transition (`agent_abort_next_silently`: the empty aborted message is stamped
  `__omp.silent_abort__`). Once the run settles the reviewed path is promoted into the plan state and
  the Plan Review overlay opens on the alternate screen. Its choices: *Approve and execute* (new
  session, local artifacts copied, plan rewritten there), *Approve and compact context* (compaction
  with `plan-mode-compact-instructions.md`), *Approve and keep context* (its context estimate dim
  beside it; disabled above 95% usage), *Refine plan* (listed first and preselected only while the plan
  has annotation/deletion feedback, which becomes the next prompt) and *Save* (path prompt, write; the
  review stays open, plan mode and the session are untouched). Approvals exit plan mode, apply the slider's role model,
  autosave (`plan.autosave`), name an unnamed session after the plan and run the hidden
  `plan-mode-approved.md` developer prompt; the overlay stays up (`— submitting…`) until then.
- **RPC plan mode** (entered with `/plan`, omp `RpcPlanController`): the host gets an approval-flagged `select`
  titled `Approve plan "<title>" and start implementation?` over the plan's first 12 lines (`…` past them), options
  `Approve and execute` / `Refine plan`, and `planFilePath` (absolute) so it can open the plan. Only the approve option
  approves: the plan file is re-read (host edits count), plan mode ends (`mode_change` `none` with
  `approvedPlanFilePath`), autosave runs and the result is `plan-mode-approved.md` (context preserved). Any other
  answer, a dismissal or an abort keeps plan mode on the reviewed plan and returns `rpc-plan-not-approved.md`; the
  decision reminder then waits for the user's next message. An answer to a review whose plan mode ended meanwhile
  approves nothing.
- **No review surface** (print, ACP, omc's `--plan-mode` in RPC): approved at once (`Plan approved at …`), the plan
  becomes the reference, ACP reports `current_mode_update`.
- **`--plan-yolo`**: the plan phase is armed before the first prompt; the first proposal autosaves,
  leaves plan mode, switches to `--plan-yolo-into` (default `@smol`) and steers `plan-yolo-handoff.md`.

After approval the plan file is the session's plan reference: `plan-mode-reference.md` is injected
(hidden) once per history rewrite (new session, compaction) unless the approval prompt already carried
it.

## Checkpoint and rewind

These are off by default (`checkpoint.enabled`) and limited to top-level sessions. `checkpoint`
records the boundary (message count and session entry). `rewind` with a report cuts the live context
back to that boundary at the end of the turn, branches the session to the checkpoint entry, and
appends the report (`rewind-report.md`). The exploration in between is replaced by its summary. Both
tools are `exclusive` and mountable as bash tool commands.

## Subagents and background jobs

- **Agent definitions** (`tools/task.c` `agent_defs_load`): the bundled `scout`, `reviewer`,
  `security-reviewer`, `task` and `sonic` (omp `task/agents.ts` order), then user agents
  from `<agent dir>/agents` and project agents from `.omc/agents`, `.omp/agents`, `.claude/agents`
  (markdown with frontmatter: tools, model, ...). `memory: false` runs the child with the memory backend and
  autolearn off (no memory instructions or `memory://` namespace, no `learn`/`manage_skill`); a `skills` list (names or
  globs, array or CSV) filters the child's skills to the ones it admits (`skills: []` passes none, absent passes all).
  `mcp:` (or a `task.agentMcp` entry, which replaces it) names the MCP servers the child and its own subagents see:
  absent, `*` or `true` every server, `none`, `false`, an empty or malformed value none; other servers' tools,
  instructions and `mcp://` resources are hidden, and with none the `mcp://` listing goes too.
  The task tool's agent list names each agent's configured model candidates in spawn order (`task.agentModelOverrides`,
  else the frontmatter `model`; role aliases expanded, the role shown when the whole selector is one alias, e.g.
  `` (configured models: `@slow` = `p/m`; your model if none is usable) ``), from static config only so the description
  stays cache stable (`mr_agent_configured_patterns`, shared with the spawn path).
  `task.agentCacheRetentionOverrides` sets one agent's `providers.cacheRetention` (not its children's).
  `task.maxIdleAgents` (default 16) caps the finished subagents kept live: past it the longest idle release their
  session (status `parked`) and a message revives them.
  `task.pendingJobs`: `handoff` (default) passes a finishing subagent's running background bash jobs (the processes
  its bash calls left running, `cmd &` and the like, and other commands in a process of their own) to its spawner's
  job manager and names them in the task result (`<handed-off-jobs>`, observe-only ones marked); their processes
  outlive the subagent's session end (its shell teardown and leftover reaping spare them), and a root whose exit
  status the closed shell held ends `lost: the shell ended`. Commands still running inside its persistent shell and
  child agents still hold the run. `block` answers every turn end with `subagent-jobs-block.md` while a job runs.
- **task.steps** (off by default): items carry `steps` instead of `task` (schema and description switch). The steps
  go out in at most 4 prompts (`subagent-step.md`, earlier prompts taking the extra steps); the first is the
  assignment, each later one is sent once the child delivered the previous one with a clean final message, whose text
  reaches the spawner as an IRC progress note (`subagent-step-report.md`). The last prompt's result is the spawn's;
  `task-steps` custom entries record the prompts and how many went out. omc has no `--restore` of subagents, so they
  are written but not read back. A lone step is its own brief and goes out verbatim (trimmed, CRLF as LF), without
  the assignment wrapper or step framing.
- **Spawning** (`coding/agents.c`, the process-wide agent registry, port of `AgentRegistry` plus the
  IRC bus): `task` creates child `app_t`s via `app_subagent_new()`. Children share the parent's MCP,
  LSP and artifact store, run at most `task.maxRecursionDepth` deep (default 1 since omp 19.4: subagents spawn no subagents), and use the `task` model role
  or the definition's model. A child starts at its spawner's thinking selector. With `task.capEffortAtParent` (default
  on) it never thinks harder than the spawner's effective effort (its resolved level under `auto`): that effort caps the
  child's `auto` turns and later effort changes (`agent://<id>/effort`, fallbacks), a spawner thinking `off` spawns it
  with thinking off, and a child model whose lowest effort is above the cap runs at that floor; off, later changes are
  not capped. An effort the user picks for a subagent may exceed the cap and survives a revive. With `async.enabled` (the default), each spawn becomes a background
  job and the result is delivered automatically. Otherwise the call blocks.
- **`wake: "all"` waves** (batch shape, top level and per item; an item's `wake` overrides the call's): the background
  spawns of one call that resolve to `"all"` share a wave keyed fresh per call (`jobs_set_wave`). A member that settles
  while a sibling still runs is held for a quarter of its run (5-60 s); each later settle restarts the window for every
  member held, and the window's end or no member running (a cancelled one need not finish unwinding) releases them,
  so the owner gets one `async-result` follow-up for the batch. A held member stays out of `jobs_undelivered`, so a
  `wait` keeps blocking until the release and returns the batch; one held when the wait began reads `Delivery:
  delivered by this wait with the rest of its wave.`. The spawn feedback says how many share the wave. Like omp, the
  task description never renders its `wake` guidance (its `asyncEnabled` flag is never set).
- **Agent ids** (output-manager.ts): a requested name is trimmed and cut to `A-Za-z0-9_-` (48 chars; nothing left: a
  generated name), and is unique without regard to letter case against every id the process handed out and the
  `<id>.jsonl`/`<id>.md` stems already in the artifacts folder; repeats get `-2`, `-3`, … A top-level id also avoids the
  artifacts folder's fixed entries (`local`, `btw-history`, `annotation-drafts`, `blobs`, `changes`, `mcp`,
  `url-search`), `__advisor` and Windows device names (`con` → `con-2`). Every child's system prompt names the
  directory its relative paths resolve against.
- **Peer messaging**: subagents stay alive and idle after their run. `write agent://<id>` (or
  `agent://all`, main agent only) sends a message, an idle agent wakes to answer, and `wait` collects replies.
  `task.peerMessaging: false` stops subagents messaging (no peer roster in their prompt; `write agent://` fails with
  "Peer messaging is unavailable in this session."); a top-level session messages while it can spawn.
  `agent://<id>?progress` is an interim note. Progress notes, and broadcast legs from a peer rather than the recipient's
  ancestor, ask nothing, so they queue as asides (`agent_aside`) for the next step boundary: they never end a `wait` or
  interrupt bash. A broadcast from the recipient's ancestor (the main agent, the only broadcaster) interrupts: it ends a
  `wait` and steers a busy subagent, still as a peer message answered in its own turn (never replacing a finished
  report), and draws no automatic relay. `write agent://<id>/model` (`kind[:effort]`, a permitted task agent kind: depth,
  `PI_BLOCKED_AGENT`, `task.disabledAgents`, then the kind's model patterns as a spawn resolves them) and
  `write agent://<id>/effort` (`off` … `max`, `auto`) switch the caller or one of its live direct children for that
  session only (`agents_model_control`; never in plan mode, never `all`/`peers` or with a query) and answer
  `<id>: <provider>/<model> (effort: <level>|default).`. A direct message ends a wait, whose
  result carries every queued message (`details.waited`).
- **`wait`** (`tools/write_bash.c`, port of `tools/wait.ts`): with nothing new it returns after a window that climbs 5s, 10s,
  30s, 1m, 4m (inside a 5-minute prompt cache) across back-to-back idle waits, restarting after news or a 60 s gap; a
  back-to-back wait that is the only tool call of its turn takes the 4m top rung at once. The elapsed line says what to do
  once nothing else is left: the top-level interactive session is told to end its turn (results and messages start its
  next one; the description says so too), every other caller to call `wait` right away alone. From the second rung it
  appends the `wait-idle.md` nudge. A wait woken by a job keeps collecting for up to 1.5 s while other watched jobs run. A wait for a reply
  ends at once when the asked agent can no longer answer soon: it finished its turn, it waits on the caller (directly or
  through a ring of agents waiting on each other, `agents_awaits_blocked`), or a dialog of
  its own (`ask`, an approval) waits on the user.
  Outputs are readable at `agent://<id>`, transcripts at `history://<id>`, and running agents at
  `proc://`.
- **Registry for the UI and RPC** (WP-22): every spawn keeps an omp `AgentProgress` of its current
  executor run (task spawn, IRC wake or a chat prompt from the hub: status, current tool, recent tools
  and output, request/tool/token counts, context, cost, active time, resolved model, `modelOverride`).
  `agents_list()` returns omp `AgentRecordLike` rows (status `running` / `idle` / `parked` (session
  released) / `aborted` (killed)); `agents_kill` aborts and tombstones an agent, `agents_revive`
  (ensureLive) reopens a killed one or rebuilds a parked one from its transcript, `agents_prompt` revives
  and steers a running turn or starts a turn of an idle agent (a quiet job: nothing is delivered to the
  parent), `agents_pin` keeps a session alive while the UI views it. `agents_listen` notifies the UI of
  every change (coalesced on the UI loop); `agents_observe` feeds the RPC subagent channels with omp's
  `SubagentLifecyclePayload` / `SubagentProgressPayload` / `{id, event}`. `agents_job_tree` collects the
  jobs of a session and every subagent below it for `/jobs` and the jobs badge (each omc session has its
  own job manager; omp shares one).
- **Transcripts** of subagents persist next to the parent's artifacts as `<artifacts>/<id>.jsonl`
  (`app_subagent_new_at`, `session_create_file`), like omp; RPC `get_subagent_messages` reads them.
  The run's output lands beside it as `<artifacts>/<id>.md` (executor finalize: always for the spawn's
  own run, for a follow-up only when it is a successful, non-empty reply the user or the spawner asked
  for); the hub inspector's Output row shows it.
- **Waiting on background work** (WP-22b, task/executor.ts quiescence barrier + agent-session.ts
  `#hasPendingAsyncWake`): a subagent's run completes only after the jobs it owns settle; each settled
  batch is folded into its run as an `async-result` follow-up turn, so its answer is the last turn
  after every result (`settle_owned_jobs`). The main session's run that ends while jobs can still wake
  it is a scheduling pause: RPC reports `agent_end {isTerminal: false, yielded: true,
  awaitingAsyncWork: true}` and `prompt_result {sessionSettled: false}`, the wake run reports no
  `prompt_result` and its terminal `agent_end` emits `session_settled`; the TUI keeps the working row
  ("Waiting for background job <id>" / "Waiting for N background jobs: a, b, c +N") and the status-line
  activity window open, Esc ends the wait ("Stopped waiting · N background jobs still running (/jobs)")
  and later results fold into context without starting a turn until a turn ends on its own. In the TUI, job
  results, notify matches and peer messages that land within a second of each other start one turn (the 1 s idle
  delivery window); a prompt submitted while they wait takes them along ahead of its message. RPC wakes at once.
  An RPC `prompt` without `streamingBehavior` that lands while only a run the agent started streams (a background
  delivery, a `resume`, a goal continuation) waits for it and takes the next turn (an `abort` meanwhile drops it
  with `prompt_result {status: "aborted"}`); during a client prompt's run it still joins that run.
- **Task result advisories** (task/index.ts `composeSpawnAdvisory`): a call that resolves ≥2 items to the
  generic `task`/`sonic` agents gets the `Tip:` specialization nudge (scout hint while scout is
  spawnable); a call with ≥2 async siblings gets the `Coordinate:` line (peer messaging on, spawn
  capacity left). Before returning, the call reports `Spawned agent `<id>`...` / `Spawned N agents...`;
  afterwards its card frames carry omp's texts (`Running background task <id>...`, `Running agent
  <id>...`, `Background task <id> complete.` / `failed.`), forwarded to RPC as `tool_execution_update`.
- **Print runs** (`-p`, `--mode json`; sdk.ts `printMode`) render the system prompt without the LaTeX/color line
  (`interactiveChrome` off) and without the personality block; the TUI, RPC and ACP keep both.
- **Subagent sessions** carry no personality block (sdk.ts passes `personality: "none"` for subagents),
  no `todo` tool (parent-owned bookkeeping); they always get the shared `lsp` tool, while `task.enableLsp` (off)
  only turns on LSP formatting/diagnostics after their edits and writes; the peer roster lists
  `main` / agent-type display names with kind `main` / `sub`, running before idle, and the progress gist
  as activity. `agent://`, `history://` and `proc://` are always listed in the internal-URL docs.
- **Jobs** (`tools/jobs.c`, port of `async/` AsyncJobManager): bash commands promoted past the 60 s foreground window
  (`FOREGROUND_WINDOW_MS`, bounded by the deadline less a second), the shell children a command leaves running
  (`cmd &`, `nohup`, `disown`, `(cmd &)`: `tools/shjobs.c`, found from the process side after each command, with exit
  status, output streams and targeted cancel), task jobs, and service watchers. A shell child holds its run only when it
  has a finite `timeout` (or strict scope) and the session is interactive or a print run under `--wait-async`
  (`tools_wait_shell_jobs`, omp 03a15bf967, 1867f70e9f); otherwise it is observe-only and keeps no run open. A
  settled shell child's result shows its last 20 output lines and `Output: local://<N>.log`, its whole kept text output
  saved as a session spill (omp 6cc982530c, f41c01863a); without a spill (binary output, no store) it names
  `proc://<id>/streams/<n>` and the row keeps the full 5-minute retention instead of the 30 s consumed grace, so the
  handle stays readable. Settled results go to the owning agent as an `async-result`
  follow-up, or wake an idle session through `app_t.wake`. The `wait` tool (whose elapsed returns show new output
  lines as `<tail src=… offset=N>` blocks) and `/jobs` inspect them. Print mode keeps running while the run's
  run-holding jobs are active (`async.printWake`, on by default; `--wait-async` forces it) until no job or result is
  pending (each result wakes another turn; `--max-time` ends the wait with an error). With it off, the teardown cancels
  the jobs and long bash calls stay in the foreground. Interactive sessions kill unregistered leftovers (`nohup`
  included) at session end; other hosts leave them running.
- **Services** (`tools/services.c`, port of `launch/`): named long-lived processes under a detached
  supervisor with log/port readiness checks, controlled through `proc://`.
