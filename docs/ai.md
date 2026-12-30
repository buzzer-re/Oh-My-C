# AI provider layer

`src/ai/` ports omp's `packages/ai` and `packages/catalog`. It turns a model plus a context
(system prompt parts, messages, tools) into a streamed assistant message, whatever the wire
protocol. The public surface is `src/ai/ai.h`. For which providers and APIs are complete, see
[status.md](status.md) (Providers).

## Data model

Messages, content blocks, tools and usage are `json_t` trees in omp's exact shapes (listed at the
top of `ai.h`): `user`, `developer`, `assistant` (`text`, `thinking`, `redactedThinking`, `toolCall`
blocks plus `api/provider/model/usage/stopReason/errorMessage`), and `toolResult` (`toolCallId`,
`content`, `isError`, `details`). Because the shapes match, omp and omc session files are
interchangeable and unknown fields survive a round trip.

`ai_transform_messages()` normalizes a history for the target model before every request. It
drops or converts foreign thinking blocks, synthesizes missing tool results, strips images for
models without image input, and drops errored or aborted assistant turns
(`providers/transform-messages.ts`). A foreign thinking block demoted to text carries the private
`__demotedThinking` key (omp `kDemotedThinking`; encoders build their own wire blocks, so it never leaves the
process): the Anthropic encoder counts those blocks, a refused request reports the count as
`demotedReasoningBlocks`, and `ai_stream_opts_t.omit_demoted_reasoning` leaves them out (see agent.md, classifier
refusals). On a target whose catalog policy has `classifierCotExtraction` (Claude), demoted foreign reasoning is
dropped from assistant turns, and a turn left with nothing else is dropped (omp 19.7 removed the
`relocateForeignReasoning` relocation into tool results). `wrapToolResultJson` (OpenRouter Gemini) sends tool output as `{"output":…}` /
`{"error":…}`. Two compat flags reshape the end result: `splitToolCalls` (Llama 3 rows: vLLM's chat templates take one
tool call per assistant message) replays each call of a multi-call turn as its own assistant message directly
followed by its result, text and thinking on the first call and without the turn's native Responses items; then
`foldUserAfterToolResult` folds user text that follows a tool result into that result.

## Model catalog (`catalog.c`)

- The bundled catalog is `assets/models.json.z` (5,948 models, 79 providers, from omp's
  `catalog/src/models.json`). Each model row carries `api`, `baseUrl`, costs per 1M tokens,
  `contextWindow`, `maxTokens`, `reasoning`, `input` modalities, `thinking` (mode, efforts,
  default level), headers and `compat` flags. Compat values shared by most models of an API are
  stored once per API (`defaults`), and `model_compat_get()` returns the row override or else the
  API default.
- A row's dated `cost.timeBased.effectiveRates` card already in force at load replaces its base rates (Jev 1.16's
  introductory price, Gemini 4's repricing); omp's peak/off-peak schedule is not carried.
- Provider metadata and login descriptors come from `assets/providers.json.z`: env var names,
  default models, base URLs, and the auth registry used by `omc login`.
- Stencil Cloud (omp's hosted pass) is not ported: its rows, provider entry, login descriptor and `stencil/...`
  role-chain entries are dropped at load, so nothing lists or resolves to it and each role chain starts at the entry
  omp falls through to without a Stencil login.
- Custom providers and models come from `<agent dir>/models.yml` (or `models.yaml` / `models.json`)
  in omp's format. `apiKey` is an env var name or a literal. `catalog_register()` adds discovered
  models at runtime. A provider's `modelOverrides` patch its bundled rows: a `*` in a key matches any run of
  characters (`/` included), every matching wildcard key layers in file order under the model's own key, and
  `compat`, `headers`, `cost`, `promptCache` and `remoteCompaction` merge per field while other fields replace.
  A `maxTokens` authored on a custom model or in `modelOverrides` opts the model into `compat.clampOutputToModelMax`
  (explicit `compat` keys still win), so OpenAI-family requests send it instead of the 64000 cap that guards catalog
  limits.
- Custom and discovered models have no bundled policy row, so `compat_detect.c` builds one the way omp does.
  `compat_finalize_custom()` (finalizeCustomModel, models.yml) first fills what the entry leaves out from its bundled
  reference (`compat_ref_lookup`: identity/reference.ts, tried through the bracket, namespace, `:cloud`, marker and
  case variants of the id; the largest limits win; `charm-hyper` rows are excluded because omp only discovers them
  online), else omp's defaults (free, text, 128000 / 16384; `reasoning` stays unset: no evidence, see
  "Thinking-capability probes"). `compat_resolve_model()`
  (buildModel, also used for discovered models) then computes the identity (taxonomy with overrides and variant
  collapse; a `collapsed` revision prefix, `gpt-` and `claude-`, reads two lone digits as major.minor, so `gpt-52-codex`
  is GPT-5.2 and `claude-opus-45` Claude 4.5, while `gpt-oss-20b` has no revision), resolves the rule cascade (`assets/compat_rules.json.z`: per axis, the matching rule with the greatest
  exactness, dimensions and priority wins), builds the API's compat record (loopback and private-network URLs count as a
  local backend: `replayReasoningContent`, `clampOutputToModelMax`, `grammar` tool schemas, a 300 s idle timeout (the
  first-event wait is unbounded only for the local serving engines whose rules declare it, not for any loopback URL); Qwen ids use the `qwen` dialect, so requests carry `enable_thinking`, on local backends
  `preserve_thinking`, and never `store`), applies wire axes and then `compat` (provider under model; known keys only),
  resolves the thinking ladder, and applies catalog corrections. Explicit prices, limits, kind and `promptCache` win
  afterwards. A resolved record is complete, so the per-API catalog defaults do not fill its unset keys; a custom
  model's context window has no inferred tiers. Legacy `thinking.minLevel`/`maxLevel`/`levels` become `efforts`. An
  `anthropic-messages` custom model without a provider `auth` is `isOAuth`: the cloaked Claude Code request shape.
- Session headers (`ai_apply_inference_headers`, omp applyInferenceHeaders): Anthropic-protocol requests carry
  `X-Claude-Code-Session-Id`, first-party OpenAI `session-id` / `thread-id` / `x-client-request-id`, OpenCode
  `x-opencode-session`; every other OpenAI- or Anthropic-protocol host without its own session header (compat
  `sessionHeader` / `promptCacheSessionHeader`) also gets `x-session-id`. A compat `additiveSessionHeader` rides next
  to them (GitHub Copilot's `/v1/messages` answers `msg_blocked` without `x-client-session-id`); the Copilot Messages
  path and hosted Anthropic web search apply them too. Side requests (`/btw`, recaps, other
  ephemeral turns) route by the parent session (`ai_cache_affinity_session`, omp resolveCacheAffinitySessionId): the
  routing headers `session-id` (first-party OpenAI and Codex), `x-session-id` and `x-opencode-session` carry the
  parent while `thread-id` / `x-client-request-id` keep the side request's own id; OpenRouter's Responses `session_id`
  body field follows the parent too. With `cacheRetention` "none" a side request keeps its own route.
- Responses system prompts: a leading `developer` input item per prompt when the model takes the developer role or
  compat `uncachedInstructions` is set (GPT-6.2 and later, catalog rule, every host: top-level `instructions` land after
  the input, beyond the cache breakpoints); otherwise the joined prompts ride top-level `instructions`. A proxy that
  rejects developer items opts out with `compat.uncachedInstructions: false`.
- Tool schema dialects (compat `toolSchemaFlavor`, omp applyToolSchemaFlavor): chat completions rewrites each tool's
  parameters into `moonshot-mfjs` (Moonshot/Kimi hosts: `moonshot_normalize_schema`, also on the Responses route after
  its sanitizer), `google` (Gemini behind GitHub Copilot: `google_normalize_schema`) or `grammar` (local backends).
- `catalog_resolve(pattern)` accepts `provider/id`, a bare id or a fuzzy substring.
- Context-window tiers (omp `model-registry.ts #applyContextWindowPolicies`): every row has a standard
  window (a premium long-context price tier, `cost.longContext.inputThreshold`, caps it unless
  `longContextWindowUncapped`) and an extended one (the larger of the row's advertised `maxContextWindow` and
  the compat rules' curated one, `compat_max_context_window()`).
  `catalog_apply_context_policy()` sets `context_window` to the extended window when `extendedContext`
  is on, or for one model whose `compaction.modelThresholds` entry reaches past its standard window
  (`cp_reaches`); `modelctl.c` re-applies it on every settings change. Authoritative windows and
  models.yml `modelOverrides` with a `contextWindow` keep one window. Matches omp for all 688 rows of
  openai / anthropic / amazon-bedrock / google with both settings.
- Service tiers (`service_tier.c`, omp `pi-ai/types.ts`): `ai_service_tier_family()` (openai /
  anthropic / google, OpenRouter by identity class, Claude on any `anthropic-messages` host, OpenAI-id
  relays), `ai_should_send_service_tier()` (the wire gate per provider: OpenAI and Codex (advertised
  `serviceTiers`; `ultrafast` also reaches an OpenAI-family relay row that lists it), OpenRouter flex/scale/priority, Google flex/priority, Vertex/Fireworks priority,
  never `auto`) and `ai_realizes_priority_tier()` (Anthropic direct → `speed: "fast"` + the fast-mode
  beta). A request carries the session's per-family map (`opts.service_tiers`); `ai_stream()` picks
  the entry for the request's model (Fireworks: `providers.fireworksTier`); an `ultrafast` selection the model cannot
  send resolves to `priority` where the model realizes Fast, so `/ultrafast`, `:ultrafast` and a switch keep Fast
  there (omp 6ef085418f). Gemini forwards `serviceTier` on every thinking path, budget thinking included (omp
  7c35cd32e4).
- Model speeds (`service_tier.c`, omp `config/service-tier.ts` / `model-selector.ts`): a `:<speed>` selector suffix
  (`fast` priority, `ultrafast`, `slow` flex, `std` clears; unambiguous 2+ character abbreviations), last or right
  before a thinking suffix (`opus:high:fast`). `ai_split_cli_model_speed()` keeps a literal model id whole;
  `ai_supported_model_speeds()` / `ai_model_speed_error()` refuse a speed the model cannot realize. `--model` applies
  it to the startup model's family tier and persists it with the session's tiers.

### Model selection and roles

`app_resolve_model_pattern()` (`src/coding/app.c`) resolves the user-facing pattern:

1. An optional leading `@`, then a role name looks up `modelRoles.<role>` in settings (`@smol`,
   `@default`, ...). This is recursive.
2. A trailing `:effort` (`opus:high`) sets the thinking level.
3. The rest goes to `catalog_resolve()`.

Roles read by omc: `default` (session model), `smol`, `tiny`, `commit`, `judge`, `advisor`,
`task`, `compaction`. Helpers walk role chains, for example the eval judge uses
`judge → tiny → smol → default → session model`, skill-description compression uses
`smol → default → tiny`, and title fallback uses `tiny/commit/smol`. Without `modelRoles.default`,
`app_default_model()` picks the first credentialed provider in a fixed order (anthropic, openai,
openai-codex, google, openrouter, ...) and uses its default model.

Thinking levels are `off, minimal, low, medium, high, xhigh, max` (`ai_effort_t`), plus the opt-in `persistent`
mode (`EFFORT_PERSISTENT`, never a depth: clamping, auto-thinking and budgets stop at `max`; a model without it
falls back to its declared `defaultLevel`, else none). `ai_stream` refuses `persistent` unless the model lists it, is
on `openai-codex-responses` and maps it to `disabled` (omp's `Thinking effort persistent is not supported by …`,
`Persistent reasoning requires a supported Codex model`, `Missing persistent reasoning mapping for …`); the catalog
compat resolution keeps it only on that wire. `model_clamp_effort()` maps a request onto what the model supports,
and `ai_thinking_budget()` gives token budgets for budget-style APIs (overridable with the `thinkingBudgets`
setting).

## API registry and dispatch

`ai_providers_init()` (`providers.c`) registers one stream function per wire API
(`ai_register_api`). `ai_stream()` refuses a paused provider, then sends a model with a provisional thinking ladder or
an unverified host dialect through its probed capability (`thinkprobe.c`, below; a provisional ladder without a
requested effort goes out as non-reasoning, the ladder stripped). `ai_stream_dispatch()` (omp `streamSimpleDispatch`) then:

1. runs `ai_transport_prepare()` (`provider_transport.c`), the provider-owned shaping step that
   turns structured credentials into the bearer, base URL and headers (see below);
2. looks up the function by `model->api` and calls it through `ai_stream_guarded()`
   (`stream_guard.c`, below), with its events and final message passed through the leaked-thinking
   projector (`leaked_thinking.c`, below) unless the request reaches the model's official endpoint;
3. lets the transport post-process the result (`ai_transport_finish`).

`ai_stream_guarded()` wraps every provider call:

- **Stream watchdog** (omp `register-builtins.ts forwardStream` + `idle-iterator.ts`): no semantic
  event (anything but `start`) within the first-event budget, or silence longer than the idle budget
  afterwards, cancels the request locally and ends it as an error with the provider's message
  (`Anthropic stream timed out while waiting for the first event`, `OpenAI completions stream stalled
  while waiting for the next event`, `Provider stream …`). Budgets: `opts.first_event_timeout_ms` /
  `idle_timeout_ms` (settings `providers.streamFirstEventTimeoutSeconds` / `streamIdleTimeoutSeconds`,
  -1 auto, 0 off), else `PI_STREAM_FIRST_EVENT_TIMEOUT_MS` / `PI_STREAM_IDLE_TIMEOUT_MS` (OpenAI-family
  APIs and Ollama prefer `PI_OPENAI_STREAM_*`), else the model's compat `streamIdleTimeoutMs` /
  `streamFirstEventTimeoutMs`, else 900 s (15 minutes since omp 19.1.0); the first-event budget never undercuts the idle one.
  Cursor and GitLab Duo have none. The byte-level HTTP read timeout is widened so it never fires first.
- **In-flight caps** (`providers.maxInFlightRequests`, `{provider: n}`): each process runs at most `n` requests to
  the provider; the rest wait in arrival order and start the moment a slot frees (a waiter with a higher limit passes
  one with a lower; a cancelled waiter ends aborted). An auth rule's `max-in-flight` plan cap (CoralBricks
  Subscription: one request at a time) applies without an entry, and an entry may lower it but never raise it
  (`ai_in_flight_limit`); side requests that avoid capped providers count plan caps too. omp shares the cap across
  processes, and keeps one lane per credential for plan caps, only through its daemon's slot broker, which omc does
  not have, so omc's plan cap is per process and per provider.

`ai_complete()` is the non-streaming wrapper used for one-shot side requests: titles, compaction
summaries, judges, the advisor and memory extraction.

### Thinking-capability probes (`thinkprobe.c`)

Port of omp `thinking-probe.ts` and `catalog/thinking-capability.ts` (omp 3f8862bf9e). A chat model whose reasoning
nothing establishes (a `models.yml` row without `reasoning` and no bundled reference, a discovered local model without
capability data: `reasoning` unset, not `false`) on openai-completions, openrouter, openai-responses,
azure-openai-responses, anthropic-messages or the Google APIs gets a provisional ladder,
`thinking: {mode, efforts: minimal..max, unverified: true}` (`resolve_thinking`; an explicit `reasoning: false` or an
explicit `thinking.efforts` list is authoritative). It follows the session's thinking level like any ladder, offers
`auto`, and the auto classifier and `chillax` apply to it.

A chat-completions model whose host dialect nothing establishes (no endpoint type, catalog provider entry or
endpoint-type rules for the provider id, known host, or rule- or config-set `thinkingFormat` / `reasoningDisableMode`;
loopback hosts included) also carries `thinking.dialectUnverified` (omp 6160f427fd, `markThinkingDialect`, derived afresh
on every build).

The first request with a thinking level (`tp_stream`, from `ai_stream`) on an unverified ladder or dialect first learns
the on controls:

- **Probes**: the prompt `prompts/ai/prompts/thinking-probe.md` ("What is 17 times 23? Answer with only the
  number.") as a lone user message, no tools, 1024 output tokens, 45 s (first-event, idle and total), one HTTP
  attempt (`max_http_attempts` 1, `single_http_attempt`: no transport retry, identity fallback or failure-hook
  replay; a second payload aborts the probe), no prompt cache, no stateful Responses, no websocket, empty answers
  accepted. Batch one is the API's first format at every tier of the ladder (an unverified ladder tries all six; a
  known ladder only its own), the requested one first, plus one plain control without any thinking field
  (openai-completions: `reasoning_effort` × 6 + a plain request = 7 parallel requests; a known ladder starts with its
  own resolved dialect); later batches run only when nothing was accepted (openai-completions: `openrouter`
  `reasoning.effort` × 6, `zai` `thinking`, `qwen` `enable_thinking`, `qwen-chat-template`, `chat-template` × 6 = 15;
  toggles send `high` when the ladder has it; anthropic adaptive then budget; Google level then budget; Responses has
  one). HTTP 400/422 rejects a tier; 500/501 rejects a format only beside a served plain control when the format was
  never accepted (a relay that crashes on unknown fields, omp 60ecb2bfba / fb84d6c689); any other failure (auth, quota,
  502-504, timeout) is inconclusive for that attempt's format only (omp 537c08fe41). The first accepted format in
  preference order is saved with the efforts it accepted, marked `partial` when its own ladder or a preferred format
  ahead of it did not finish (omp e2730cc6d9); with nothing accepted and a ladder unfinished, the turn uses the first
  format not refused, minus the efforts its probes refused, and the next request probes again. Observed reasoning is
  `reasoningTokens` > 0 or a non-empty thinking block. With nothing accepted but the control the verdict is `none`.
- **Off switch**: a thinking-off request (`disable_reasoning`) on a reasoning chat-completions model with an
  unverified dialect sends every off encoding at once (the resolved one first, then `reasoning_effort: "none"`,
  `chat_template_kwargs` `thinking`/`enable_thinking` false, top-level `enable_thinking: false`, `reasoning.enabled:
  false`; 128 output tokens); the first in that order accepted without observed reasoning is cached as the off switch
  (`"none"` when none worked). `force_reasoning_off` (the external-thinking scratchpad) never probes and only applies
  what earlier requests learned.
- **Cache**: `<agent dir>/thinking-capability.json`, `{"rows":[{provider_id, api, endpoint, wire_model_id,
  capability}]}`, mirroring omp's `thinking_capability` table in `models.db` (omc has no SQLite); `capability` is the
  same JSON text, `{enable?: {checkedAt, format, efforts, observed, attempts, partial?}, disable?: {checkedAt, mode,
  attempts, partial?}}` (a row in the older enable-only shape loads as `enable`). The endpoint is the base URL without
  userinfo, query, fragment or trailing slashes. Each half expires on its own: 30 days, 1 day when it settled on
  `none`, 30 minutes when partial; a write merges the given half into the stored row and partial evidence never
  replaces a fresh complete half. Rows are validated on read (omp `isCapability`). Written atomically under
  `thinking-capability.json.lock`.
- **Flights**: concurrent requests for the same direction and provider/api/base URL/wire id share one probe run (a
  detached worker); a caller that cancels leaves it, and the last one to leave aborts it.
- **Apply** (`tp_apply_raw`, omp `applyThinkingCapability`): an unverified ladder is rebuilt from its authored compat
  with `reasoning: format != none || observed`, the learned ladder (`effortMap` identity; Google budgets for
  `google-budget`) and the format's compat overrides (`thinkingFormat`, `reasoningDisableMode` (`omit` for a learned
  plain `openai`), `supportsReasoning*`, toggle-only `omitReasoningEffort`; `none`: no reasoning params,
  `trustExplicitThinkingOnly`; Anthropic adaptive / `disabledThinking: omit`). A known ladder keeps its tiers and wire
  values, narrowed to the accepted tiers, and takes the learned dialect's off switch only when the dialect changed; a
  learned off switch becomes `reasoningDisableMode` (`"none"` keeps the resolved one). The result keeps
  `dialectUnverified`, so a direction not yet learned can still be probed; limits, prices and kind stay. The request
  then clamps its level onto the learned ladder (omp `clampThinkingLevelForModel`).
- **Next start**: the catalog applies the fresh, complete cached halves to every unverified row it loads (custom
  models, `catalog_register`; omp `#finalizeModels`; partial halves stay request-time only), so the picker shows the
  learned ladder and no probe runs. Probes and the learned overlay never touch the session, its transcript or the TUI
  (omp logs only at debug level).

### Endpoint types (`endpoint_type.c`)

Port of omp's `provider-endpoint-type.ts`, `closest-value.ts`, `endpoint-type-probe.ts` and catalog
`compat/endpoint-detection.ts` (omp 6160f427fd). A models.yml provider's `type` names the serving engine or gateway
behind it (the `endpoint-type` ids of the provider rules: vllm, sglang, tensorrt-llm, dynamo, lmdeploy, mlx-lm,
mistral.rs, tabbyapi, koboldcpp, localai, xinference, llama.cpp, lm-studio, ollama, litellm, openrouter); otherwise a
`discovery.type` naming one, or a provider name that is, starts with (`X-…`) or ends with (`…-X`) a type or alias
(`aphrodite` → vllm), implies it, else the cached fingerprint of the endpoint. Its models carry it as `providerType`, so
that engine's rules resolve under any provider name, and a bundled reference lends thinking and the effort wire contract
(`supportsReasoningEffort`, `omitReasoningEffort`, `reasoningEffortMap`) only when it belongs to that host (omp
448d6414c7). An unknown `type` or `reasoningDisableMode` maps to its closest value (alias, spelling, unique
abbreviation, unique value within two edits) with a warning, else is dropped with one. The startup discovery pass
fingerprints every untyped custom provider serving chat completions over http(s) at once, in the background (omp's
refreshInBackgroundAfterStartup: a host that never answers does not delay startup; an explicit refresh such as F5 or
`omc models --refresh` waits), with GETs only (`{base}/models`, then every root route a `detect` rule reads when the
listing is not decisive; 3 s each; the provider's headers and key), the
strongest matching rule level winning (server identity over card `owned_by` over card shape); the outcome is cached in
`<agent dir>/endpoint-types.json` (omp keeps it in models.db) for 7 days with a type, 1 day without, and a new type
reloads the models config. The data (`endpointTypes`, `endpointTypeAliases`, `endpointTypeDetection`, the catalog
provider ids) rides in `assets/compat_rules.json.z`.

### Defused markup in requests (`markup_defuse.c`)

omp's `tool-markup-defuse.ts`: markup a reply's scanners act on, copied by the model out of a file, page or
message, must not heal into a call, an applied edit or hidden reasoning. So `ai_stream_dispatch` sends a defused
wire copy (every provider but `cursor-agent`; stored history is never touched, tool definitions never defused):
each opener gets a zero-width space (`<\u200bthink>`), an existing one is kept and one more added, and one is taken back
out of the arguments of the calls the reply makes (at `toolcall_end` and in the final message) and, after inline
edit recovery, out of the reply's visible text (the agent loop). The openers depend on the model:

- reasoning tags (`<think>`, `</think>`, `<thinking>`, `<scratchpad>`, ` ```thinking `, the Gemma and Harmony
  channels) off the official endpoint;
- the catalog's call grammar (`streamMarkupHealingPattern` `dsml`, `kimi` or `qwen`): DeepSeek's DSML bar, its
  template tokens in every spelling and its encoder-token shape; Kimi's section and call tokens; Qwen's
  `<tool_call(s)>`. A model with a call grammar also gets the sloppy edit headers defused;
- DeepSeek's encoder tokens (`neutralizeDeepseekSpecialTokens`: any fullwidth-bar `<｜…｜>` token and `｜DSML｜`);
  replayed reasoning is defused too there. This replaces the old outgoing neutralizer on chat completions;
- the sloppy edit headers (`@@:open`, `@@:find`, `@@:rep`, `@@:repn`, `@@:before`, `@@:after`) in messages when
  the request offers the sloppy edit tool (`agent_tool_t.edit_payload`), never in the system prompt (which
  documents the format). The edit tool's own calls keep only the other markup (a copied header stays defused in
  its `input`, and the sloppy parser reads `@@\u200b:` as a text row and restores it); its results keep column-zero
  headers live (copy-ready retries) while quoted file excerpts are defused.

DeepSeek moves the space when it copies (behind the bar of a template token, behind the `<` of a DSML tag): those
spellings are restored too, never written. A call refused for arguments that never parsed (`__parseError`) and
its result are shown as written. A request with nothing to defuse goes out unchanged.

A signed Anthropic Messages turn replayed to that API keeps its text as the model wrote it (a host may bind the
signature to it); what the model copied is recorded at restore (`restoredMarkup`: UTF-16 offsets of the spaces taken
out) and put back.

**Tool calls written as text** (`src/coding/texttools.c`, omp `text-tool-call-consent.ts`) are refused by default: a
file, page or image can get a model to write one out. `tools.textToolCallModels` (per `provider/model-id`) decides, else
`tools.textToolCalls` (default off); project settings have no say, and a host known to support native calls (catalog
`nativeToolCalls`, at its own endpoint) never runs them. omc's only text calls are edit payloads in a reply (inline edit
recovery, `edit.recoverInlineEdits`, for a model with `supportsTools: false` or a call grammar) and a magic edit applier's
written calls. The first attempt asks (once per process and model) unless the model made a native call before
(`native-tool-calls.json` in the agent directory) or the user configured the setting; with no one to ask it shows a
notice. Allowed just then, the payload in question is reported as a failed call and the next one runs. `/text-tools
[on|off|reset|status]` changes the choice for the current model.

### Leaked reasoning markup (`leaked_thinking.c`, `think_heal.c`)

Some models put their reasoning idioms into the visible text instead of a reasoning field: ` ```thinking `
fences, `<think>`, `<thinking>`, `<scratchpad>`, Gemma `<|channel>thought` and Harmony analysis channels.
Healing happens at two levels, as in omp:

- **Provider level** (`StreamMarkupHealing`): the chat-completions and Ollama providers feed the visible
  content through `think_heal.c` (omp's `ThinkingInbandScanner`) when the model's compat sets
  `streamMarkupHealingPattern` (every chat-completions model except the official OpenAI endpoint; Ollama
  always). Healed reasoning becomes a thinking block (chat completions marks
  it, like every reasoning-field block, `summary: false`: the model's own trace). Once a reasoning field
  (`reasoning_content`, Ollama `thinking`, Mistral thinking parts) has streamed, thinking the healer
  recovers from the content is dropped. Only the thinking scanner is ported: the Kimi, DeepSeek DSML and
  Qwen in-band tool-call grammars of the `kimi`/`dsml`/`qwen` patterns are not. The catalog assigns those
  grammars only by rule (`stream-markup-healing-pattern`: DeepSeek models, Kimi K2, Kimi and Qwen on Ollama's
  API); otherwise the pattern is `thinking` (none on the official OpenAI endpoint).
- **Central** (`wrapLeakedThinkingStream`, `healLeakedThinking`): `ai_stream()` re-projects every
  provider's stream unless `ai_reaches_official_endpoint()` (omp `reachesOfficialEndpoint`: compat
  `officialEndpoint`, and for a first-party Anthropic model the request-time base URL, `ANTHROPIC_BASE_URL`
  included, is `https://api.anthropic.com`). The projector owns the message: it feeds visible text deltas
  through `think_heal.c` with implied opens, opens and closes its own text/thinking blocks with its own
  content indexes, forwards native thinking (signature and `summary` adopted from the source block, its
  `thinking_end` held until the source's) and tool calls (fields assigned like `Object.assign`), and
  rebuilds the final content ordered by source position. A source `text_end` finalizes its block: the
  signature stamps every block projected from it, final text that never streamed as deltas is fed, and held
  markup is released and the projected blocks closed right there, so redaction can release the final text
  before the provider resumes. A bare `</think>` (DeepSeek-R1 / Qwen3-Thinking
  templates prefill the opener) turns the leading text block, when it is the message's only content and
  not blank, into a closed thinking block at the same index (`text_end`, then `thinking_start` /
  `thinking_delta` / `thinking_end` at index 0); anywhere else the stray tag is dropped. A signed thinking
  block that never streamed is still projected; blocks no event announced (`redactedThinking`) are left
  out, and an error with empty content passes through untouched. Healing is idempotent, so a stream
  already healed by its provider passes through.
- **Code awareness** (omp v19.4.0 scanner): a delimiter inside a Markdown code span or fence stays literal. An inline
  span left unmatched ends with its paragraph (a blank line, list item, heading, quote, fence or table row), so one stray
  backtick cannot shift later span pairing; an escaped backtick opens no span. Inside a leaked reasoning section the
  close tag is code-aware too: a close quoted in code that closes around it stays reasoning (the bytes after it are
  held until the code decides), while one in code that never closes (at a line start, with the span still open at the
  line end, or in a fence still open at stream end) ends the section; an answer fence never closes a reasoning fence.

### Stream events

Providers never emit events directly. They drive an `ai_builder_t` (`aib_text_delta`,
`aib_thinking_delta`, `aib_toolcall_start/delta`, `aib_usage`, `aib_finish`), which keeps the
partial message and emits omp's event sequence:

`start` → (`text_start` `text_delta`* `text_end` | `thinking_*` | `toolcall_start` `toolcall_delta`*
`toolcall_end`)* → `done` | `error`

Each event carries the content index, the delta, the finished block (on `*_end`) and the partial
message. `openai-completions` sets `defer_toolcall_end`: as in omp's `finishPendingToolCallBlocks`, tool calls stay
pending until the stream ends, so every `toolcall_end` comes from `aib_finish` (after the final `text_end`), in the
order the calls closed. `aib_finish()` computes cost from usage and the catalog prices and sets `stopReason`
(`stop`, `length`, `toolUse`, `error`, `aborted`). `ai_stream()` never returns NULL: failures come
back as an assistant message with `stopReason: "error"` and `errorMessage`.

## Providers

| API (`model.api`) | omc file | omp file(s) | Wire |
|---|---|---|---|
| `anthropic-messages` | `provider_anthropic.c` | `providers/anthropic.ts`, `anthropic-identity.ts`, `claude-code-fingerprint.ts` | SSE; API key or Claude OAuth identity (Claude Code headers/fingerprint) |
| `openai-completions`, `openrouter` | `provider_openai_completions.c` | `openai-completions.ts`, `openai-shared.ts` | SSE; per-model compat flags, reasoning formats; a provider's `reportedCost` (`total`: LiteLLM, `credits`: OpenRouter and ClinePass, which add a BYOK turn's `cost_details.upstream_inference_cost`) or LiteLLM's `reportsCompletionsCost` makes `usage.cost` replace the token-price estimate (Responses too), split across the components by share; with `encryptedReasoningTrace` (SubQ, or a models.yml `compat` override) each reasoning field's run is classified whole: it is held while its whole text can still be an `rt1.<version>.<base64>` trace and streams as thinking once it cannot; at the run's end (an answer, a tool call, the stream's end) a complete trace is stored as a `redactedThinking` block (a trace mirrored on a second field is dropped), and a turn's first trace replays on the reasoning field, winning over plain reasoning |
| `openai-responses`, `azure-openai-responses`, `openai-codex-responses` | `provider_openai_responses.c` | `openai-responses.ts`, `azure-openai-responses.ts`, `openai-codex-responses.ts` | SSE; GPT-5.6+ (`supportsPromptCacheBreakpoints`) sends no session `prompt_cache_key` (Chat Completions too) and marks the system prompt item before the first `<memories>` / `<project-context>` segment with `prompt_cache_breakpoint` (`ttl: "12h"` under long retention), the cache head sessions share; Azure api-version and deployment map, Codex ChatGPT backend (JWT account header, `store:false`, the session under `session-id` only, and the client `version` from `codex_version.c`: `PI_AI_CODEX_CLIENT_VERSION`, else the newer of the 0.169.0 pin and `<agent dir>/codex-client-version.json`, which a background fetch of npm's `@openai/codex` latest refreshes every 6 h; the system prompt rides as a leading `model.base_instructions` developer item with id `msg_<uuidv5(uuidv5(OID, prompt_cache_key), text)>` instead of top-level `instructions`, on `/responses/compact` too) |
| `google-generative-ai`, `google-vertex` | `provider_google.c` (+ `google_schema.c`, `google_auth.c`) | `google.ts`, `google-vertex.ts`, `google-shared.ts`, `google-auth.ts` | SSE `streamGenerateContent`; Vertex via API key or Application Default Credentials |
| `google-interactions` | `provider_google_interactions.c` (+ `dpop.c`, `config/auth_google_ultra.c`) | `google-interactions.ts`, `registry/oauth/google-ai-ultra.ts`, `dpop.ts` | SSE `interactions:createPerUserQuota` (Google AI Ultra sign-in): stateless step history with `store:false`, signed `thought` steps replayed ahead of what they sign, the plan's own refusal copy (Gemini's account-verification 403 keeps Google's text and verify-account link); a non-success `interaction.completed` status reports the interaction's own `errors` (`message (code)`), so `malformed_tool_call` gets the corrective retry; the refresh token is DPoP-bound (ES256 device key) |
| `ollama-chat` | `provider_ollama.c` | `ollama.ts` | NDJSON `POST /api/chat` |
| `bedrock-converse-stream` | `provider_bedrock.c` (+ `aws.c`) | `amazon-bedrock.ts`, `aws-*.ts` | AWS event-stream; SigV4 or bearer key |
| `cursor-agent` | `provider_cursor.c` (+ `cursor_proto.c`, `pb.c`) | `cursor.ts`, `connect-frame.ts`, `cursor-proto.ts` | Connect + protobuf over HTTP/1.1 RunSSE + BidiAppend |
| `devin-agent` | `provider_devin.c` | `devin.ts`, `catalog/src/wire/devin*.ts` | Connect + protobuf server stream |
| provider `gitlab-duo` (on anthropic/completions/responses APIs) | `provider_gitlab_duo.c` | `gitlab-duo.ts` | direct-access token exchange, then GitLab Cloud Connector proxy through the matching provider above |
| `gitlab-duo-agent` | `provider_gitlab_duo_workflow.c` | `gitlab-duo-workflow.ts` | Duo Workflow Service over WebSocket |
| `kiro-api` | `kiro.c` (+ `aws.c`; login `config/auth_kiro.c`) | `providers/kiro/{transform,stream}.ts`, `catalog/src/wire/kiro*.ts`, `discovery/kiro.ts` | AWS JSON 1.0 `GenerateAssistantResponse` with the Kiro CLI 3.2.0 identity headers, AWS event-stream reply; the roster is discovered per credential (below) |
| `typesafe`, `openrouter-decisions`, `openai-decisions`, `workers-ai-systemone`, `liquid-systemone`, `nace-systemone`, `subq-systemone`, `google-decisions` (judgment only) | `judgment_native.c` | `ai/src/judgment/{native,systemone,openai-decisions,google-decisions}.ts` | typed-question APIs used by the eval judge chain, not by chat; a gateway 502 `upstream_credentials_exhausted` is not retried; SubQ Snap posts beside the chat endpoint's `/v1` with `{mediaType, base64}` images; a `noul` answer outside [0, 1] fails the judgment, and a rejected response's billed usage still counts |

The catalog also lists APIs omc does not serve (`local-inference`, images, video, embeddings,
rerank, transcription, speech, `web-search`, `openai-decisions`). Selecting one yields an
"Unsupported API" error message.

Points worth knowing per provider:

- **Agent-style providers** (Cursor, Devin, GitLab Duo agent) run the agent loop on the server.
  Cursor asks the client to run tools mid-stream through exec frames. `ai_stream_opts_t.cursor_exec`
  is a bridge into the agent's local tools (`agent.c` `cursor_bridge_run`), and the resolved tool
  results are inserted after the assistant message. Exec frames run one at a time in arrival order
  (omp's `CursorExecOrder`); a native StrReplace/Write holds its place from its read frame until its
  write lands or the server completes it, so frames arriving in between wait. Its read and write run
  without tool events (`run_quiet`) and the write reports as the `edit` card's result with the diff
  against the file as it was (`edit_end`); a server-completed or dropped edit ends the card the same
  way. Cursor Shell deadlines stop at the bash tool's 3600 s ceiling. GitLab Duo agent turns end with a `runMCPTool`
  action (a normal tool call answered on the same socket), and `pause_turn` stops are re-sampled by
  the loop up to 8 times.
- **Loop guard** (`loop_guard.c`, omp `utils/thinking-loop.ts`): `ai_stream` runs every request under it at the
  model line's catalog level (`thinking-loop-guard`: off for Claude, semantic for Gemini / DeepSeek / Grok, else exact
  cycles; `model.loopGuard.enabled` / `checkAssistantContent` / `toolCallReminder` arrive as `ai_stream_opts_t.loop_guard_*`,
  `PI_NO_THINKING_LOOP_GUARD=1` disables). A looping attempt is aborted where the repetition began and the turn continues
  in one follow-up request with the same options: the context gains the progress before the loop as the model's reply
  and the `thinking-loop-continuation` notice. 16 identical tool calls in a row inside one reply are cut the same way at
  every level but off, keeping the reply's answer text (never on Cursor, which already ran them). Gemini reasoning that writes 64 planning headers without a tool call is
  cut on the first attempt with all its reasoning kept and the `thinking-planning-continuation` notice; a provider's own
  repetition stop (OpenAI-compatible `finish_reason`/`stop_reason` `repetition`, `repetition_detected`: an empty error
  with the ThinkingLoop flag) continues with nothing carried over. The follow-up streams behind a second `start`, block
  indexes shifted past the kept reasoning; its message leads with that reasoning, adds both requests' usage and is timed
  from the first. A follow-up that loops too ends as the empty retryable `Thinking loop detected` error; the session
  retry re-runs the turn unchanged.
- **Claude Code 2.1.336 OAuth shape** (`provider_anthropic.c`, omp 40201ec6ad): `claude-cli/2.1.336`; the
  `anthropic-beta` list in Claude Code's order (`claude-code`, `oauth`, interleaved thinking, context management,
  prompt-caching scope, `per-turn-control` for per-message effort, tool changes, `tool-provenance`, thinking-token
  count, system clear-at, `claude-code-side-query` on side queries, effort on thinking turns, structured outputs on
  side queries, thinking binding controls, `resumption`, `extended-cache-ttl` with a 1-hour breakpoint,
  `cache-diagnosis`, `cache-keepalive`, `fallback-credit`), then the request's own betas (`advanced-tool-use` with
  deferred tools, `thinking-display-updates`). Each request carries Claude Code's attribution derived from the
  conversation: `x-claude-1p-request-class`, `x-claude-code-prompt-id`, `x-claude-code-request-class`,
  `x-claude-code-sandy-plover` (the tools called) and a fresh `x-client-request-id` after `x-app`; the billing header
  adds `cc_prev_req`, `cc_prompt_id`, `cc_turn_origin`, `cc_prompt_index`, `cc_turn_index`; agent-loop requests to the
  first-party API send `diagnostics: {previous_message_id}` (never to a custom `baseUrl`, omp 78dc634a20);
  `metadata.user_id` keys are `device_id`, `account_uuid`, `session_id`. Thread fingerprints skip the billing block.
  The usage probe sends only the OAuth beta. A paused reply keeps its partial output: `pause_turn` ends the turn,
  `max_tokens` and `server_timeout` return it truncated, and no continuation request goes out (omp 19.7 removed reply
  resumption). `providers.anthropic.dumpRefusals` (off by default) saves each refused request, with the reply streamed before the refusal (request id, stop details, content), to `<root>/logs/http-400-requests/` like a rejected 400 (credential headers redacted, kept 7 days and 64 MB) and names the file on a `raw-http-request=` line of the error. `providers.anthropic.cacheKeepalive` (on by default since omp 19.7) keeps a session's
  1-hour cache warm (`anthropic_keepalive.c`: `POST /v1/messages/cache_touch` every 30 s while the session made a
  request within the hour). A session that switches or closes, a main turn that no longer qualifies (or the setting
  turned off) and a stream left unsettled for an hour without activity stop its touches; every attempt settles its
  record however it ends. `thinkingProgressUpdates` sends `thinking.display: "updates"` on models that write them;
  `thinkingTitles` (wins over it) sends `"titles"` with `thinking-display-titles-2026-12-01` on models KDL marks
  `supportsThinkingDisplayTitles` (Claude 4+ on the Anthropic API and Cloudflare AI Gateway), else summaries; title
  blocks carry `titles: true` and replay only signed to the same API. Prefix-binding models
  (`thinking.prefixBinding` with `supportsThinkingBindingControls`, Opus/Sonnet 5.5+, Fable/Mythos) send
  `thinking.block_binding {prefix_mismatch_behavior: "drop_block"}` with `thinking-binding-controls-2026-08-01` (an
  adaptive model sends adaptive thinking to carry it); a prefix-binding 400 resends once without the binding and
  without replayed thinking. Claude 5.6 sends empty `thinking_delta`s until a summary is ready: on
  `sendsThinkingHeartbeat` models they count as stream progress for up to an hour, and pings count after a real
  event within three idle budgets (the watchdog takes them through `ai_stream_opts_t.progress`).
  `schema_enforcement_failed` ends the turn as an error (Flag.ProviderFinishError, no provider retry): the session
  resends it at most three times, or, after shown text, continues with `schema-enforcement-retry.md` under the
  malformed-call cap. A disabled-thinking `low-effort` dialect omits `thinking` and pins `output_config.effort: low`.
- **Server-side compaction** (driven by `coding/compaction.c`): `ai_openai_remote_compact()` posts the
  Responses `/responses/compact` request (`<base>/v1/responses/compact`, or `remoteCompaction.endpoint`)
  with the history encoded as Responses input; a user message whose `providerPayload` is
  `{type: "openaiResponsesHistory", provider, items}` replays those items (ids and output statuses
  stripped) for the same provider. `ai_stream_opts_t.anthropic_compaction` turns an Anthropic request
  into an on-demand compaction (`compaction: {type: "summarize", instructions}`, no `context_management`,
  no stop sequences, the `compact-2026-09-04` beta); the streamed `compaction` block comes back as
  `stopDetails {type: "compaction"}` + `providerPayload {type: "anthropicCompaction", …}`, and a summary
  message carrying that payload replays as a `compaction` block opening the following assistant turn
  (its `filesText` queued as a user turn before the first newer message). `anthropic_compaction_supported()`
  is omp's `supportsAnthropicCompaction` for the model's own route; a gateway outside the known deployments qualifies
  only with `remoteCompaction: {api: "anthropic-messages", enabled: true}` for its own configured `baseUrl`. Bedrock Converse compaction (an
  InvokeModel side request) and the Codex V2 streaming compaction are not implemented.
- **Kiro** (`kiro.c`): the request key is the credential codec's JSON (`{kind:"oauth", token, region, loginId,
  profileArn?}` from a stored login, `{kind:"api_key", token, region?}` or a raw `ksk_` key; `KIRO_API_KEY`,
  `KIRO_API_REGION` pins an unpinned key). Requests go to `runtime.<region>.kiro.dev` (an unpinned key uses the region
  discovery found) with `tokentype: API_KEY` for keys and the login's `profileArn` in the body. The transform folds the
  transcript into alternating user/assistant turns (system prompt in the first user turn, the continuation prompt for
  an empty turn, images only on the current turn, retired tools declared as placeholders), cuts tool results at the
  800 KB service limit and, over the 850,000-bytes-per-200k-tokens budget, shrinks the oldest results to 25 KB; what
  still does not fit is a context overflow (as are HTTP 413, `CONTENT_LENGTH_EXCEEDS_THRESHOLD` and "Input is too
  long."). Thinking: adaptive models get `thinking`/`output_config.effort`/`max_tokens`, effort models
  `reasoning.effort`; thinking off sends the advertised off value. One replay before any visible or metered output
  for a capacity throttle, the transient "Invalid tool use format." rejection or a body cut off mid-frame.
  Unfinished tool calls of a truncated or filtered turn are dropped; a refusal ends as `stopDetails {type:
  "refusal"}`. Usage comes from `metadataEvent.tokenUsage`, `usage.contextTokens` from `contextUsageEvent`.
  **Discovery**: `kiro_discover()` (omp `kiroModelManagerOptions`) lists `ListAvailableModels` (paged) for the
  stored login or key, maps thinking controls from `additionalModelRequestFieldsSchema`, and registers the roster
  (unlisted earlier models are marked gone), cached 2 h per credential in `<agent dir>/kiro-models.json`; a failed
  refresh keeps the last cache. It runs at startup when Kiro has a credential, after `/login kiro`, on hub F5 and
  `omc models refresh`. omp unions the rosters of several Kiro accounts; omc stores one credential per provider.
- **Tool schemas** (`toolschema.c`, omp `utils/schema/{draft,dereference,wire,normalize}.ts`): every function returns
  a new tree in omp's key order. `ts_upgrade_2020_12` is omp's draft-07 upgrade (`definitions` → `$defs` with refs
  rewritten, tuple `items` → `prefixItems`, `dependencies` split, OpenAPI `nullable`). `ts_wire_schema` is
  `toolWireSchema` for a raw JSON Schema (upgrade, nullable-scalar `anyOf` → type array, described const unions →
  typed `enum`, bare enums typed, ArkType `name /** doc */` keys, `{}` → `true`); it runs once on MCP and RPC host
  tool schemas at registration. omc's built-in schemas are already omp's wire form, so omp's ArkType path has no
  counterpart. `ts_mcp_normalize` is `normalizeSchemaForMCP` (upgrade, local `$ref`s inlined, `$schema`/`nullable`
  dropped, `const` and all-`const` unions as typed `enum`). `ts_adapt_for_strict` / `ts_try_enforce_strict` are
  `adaptSchemaForStrict` / `tryEnforceStrictSchema`. An open keyset (`patternProperties`, `additionalProperties` true
  or a schema, a bare object), a boolean or `{}` branch, a schema that loops back into itself, or a node strict mode
  cannot type falls back to the upgraded schema, non-strict. Otherwise the result has validation and annotation
  keywords dropped, a `default` folded into the description as `(default: X)`, a `$ref` with siblings and a
  single-entry `allOf` inlined, type arrays split into `anyOf` variants, `const` turned into `enum`, and every object
  closed with all its keys required (optional ones nullable). Completions, Responses and Codex use it. Strict
  requests from a tool's own `strict` flag (`agent_tool_t.strict`, omp's per-tool `strict`): `TOOL_STRICT` tools
  (most built-ins, resolve/reject/propose/report_issue, RPC host tools) go strict wherever the provider supports it, and Codex
  and Devin send strict only for them. `TOOL_NOT_STRICT` tools (task, every MCP tool) are never
  strict and carry an explicit `strict: false`. Unset tools (omc-only ones such as `powershell` and library tools) go
  strict where the provider supports it, except on Codex and Devin.
- **Responses tool schemas** (`provider_openai_responses.c`, omp `sanitizeSchemaForOpenAIResponses`): on the
  Responses, Codex and Azure routes every tool's parameters are sanitized before strict adaptation: a well-formed
  `oneOf` becomes `anyOf`, every object node gets `properties` (a bare one also `additionalProperties: true`, which
  keeps it non-strict), `{}` becomes `true`, and `pattern`s OpenAI's validator rejects (lookarounds, an unescaped `[`
  inside a character class) are dropped, with such `patternProperties` keys folded under `.*`; Codex also gives
  itemless arrays `items: true`. Azure sends the sanitized schema with `strict: false`. Not ported:
  `rejectRootObjectUnion` flattening (xAI), Moonshot MFJS normalization, and the quarantine that drops a tool whose
  schema contradicts itself (`findStrictToolSchemaViolation`).
- **Gemini signatures on chat completions** (`provider_openai_completions.c`): a tool call's per-call signature
  (`extra_content.google|vertex`, or an encrypted `reasoning_details` entry naming the call), its
  `function.thought_signature` (Portkey without strict OpenAI compliance) and a message-level `thinking_signature` /
  `thought_signature` / `reasoning_signature` (stashed on the turn's first tool call) are merged into one
  `thoughtSignature` envelope `{perCall, function, message}`; replay puts each back where it came from. Legacy raw
  shapes (a bare `extra_content` object or detail) still read as `perCall`.
- **Transcript dialects** (`dialect.c`): each dialect's `renderTranscript` and
  `serializeConversationForSummary`, used for compaction and branch-summary input (not for in-band tool
  calls).
- **Leaked reasoning markup**: see "Leaked reasoning markup" above.
- **Schema normalization** for Google wires (`google_schema.c`) strips unsupported JSON Schema
  keywords and rewrites legacy `parameters` for Claude-on-CCA, porting
  `ai/src/utils/schema/*`.

## Credential transports (`provider_transport.c`)

Some login flows store structured credentials rather than a bare key. Before dispatch, the
transport layer turns them into the request shape. It ports the registry `prepareModel` /
`prepareRequest` hooks and the provider branches of `openai-shared.ts`:

- Cloudflare AI Gateway (`{token, accountId, gatewayId}` key or env vars; `anthropic/`, `openai/`,
  `workers-ai/` routes; `cf-aig-authorization` header)
- Muse Code key bundles, Snowflake account URLs (structured OAuth or `SNOWFLAKE_PAT`), QwenCloud and
  Xiaomi Token Plan keys (regional base URLs), Kilo device tokens
- GitHub Copilot: plan/enterprise endpoint from the stored key, Copilot CLI identity headers,
  per-turn `X-Initiator`, vision header, and a one-shot identity retry on 403 or
  `model_not_supported` with a per-credential cache. Hosted Anthropic web search on a Copilot Claude model goes through the
  same preparation (agent initiator, `<base>/v1/messages`, no Anthropic betas). Catalog `reports-aiu` models record the
  `copilot_usage` billing frame of the terminal event (`message_delta`, `response.completed`) as `usage.aiu`
  `{nano, nanoByType?}`, or `usage.aiuMissing` when a finished reply carried none; the premium-request estimate stays
  (omc does not learn the account's billing mode)

`AI_NO_AUTH_SENTINEL` (`"N/A"`) marks keyless providers: no Authorization header is sent.

## Credentials and login (`src/config/auth*.c`)

**Lookup order** (`auth_get_api_key(provider)`):

1. runtime override (`--api-key`, `omc_options_t.api_key`)
2. `<agent dir>/auth.json` (mode 0600, atomic rewrite):
   - `{type:"api_key", key}`, where `key` may be a literal, an env var name, or `!command` whose
     stdout is the key;
   - `{type:"oauth", access, refresh, expires, descriptor, ...}`, refreshed 60 s before expiry (the rule's
     `windowMs` when set: Anthropic renews 5 minutes ahead, as Claude Code does) using the stored descriptor's refresh
     rule: its `scopes` are requested (a 400 `invalid_scope` retries once without), a `deadGrant` rule decides whether
     a refusal proves the grant dead, and a failure that does not keeps the unexpired token in service and holds the
     exchange back 10 s. `refresh_token_expires_in` lands in `refreshExpires`, which a refresh can only bring forward.
     Anthropic's 1-year login (`anthropic-long-lived`, stored as `anthropic`) never refreshes. Structured descriptors
     (`apiKeyFormat: structured`) yield a JSON key for the transport layer.
3. environment variables named by the catalog's `envVars` for the provider (`ai_env_api_key`).

A provider its auth rule pauses (`disabled "<reason>"`; none at v19.4.0 since Google Antigravity was removed;
`catalog_provider_pause_reason`) is reached by none of these: no key resolves, no token refreshes, no usage probe
runs, no login list offers it and `omc login <id>` refuses it, and `ai_stream` answers "`<provider> is turned off:
<reason>`" without calling it even when a key is passed in. Stored logins stay in `auth.json` untouched.
`auth.unpausedProviders` (omp setUnpausedProviders) lists paused ids the operator turns back on: only the global
config, `--config` files and runtime overrides count (a project's `.omc/config.yml` cannot unpause; the settings
module pushes the operator value to `catalog_set_unpaused_providers` on every rebuild, so an edit applies at once).
An unpaused provider behaves like a login-warning one below. `/settings` offers it as the **Unpaused Providers**
membership picker (one choice per paused provider, its reason as the description), hidden while a project layer
supplies the list.

A provider whose auth rule carries `login-warning "<text>"` (at v19.4.0 `antigravity-cli`;
`catalog_provider_login_warning`) stays usable: stored logins, refresh and requests are not asked again, but a new
login first prompts `⚠ <name>: use at your own risk` + the text + `Type "yes" to accept the risk and continue` and
starts only on an explicit `yes` (any other answer or a cancel is "Login cancelled" and stores nothing). Login lists
(`/login`, `omc login`, RPC `get_login_providers`, the login dialog title) name it `<name> (at your own risk)`
(`auth_login_name`).

Provider display names (`catalog_provider_display_name`, providerDisplayName): the rule's `connected-name`, else its
`name`, else the exact provider id (never title-cased). Every surface outside sign-in prompts uses it: the login success
lines, `omc usage` and `/usage` headings, saved-reset lines (`OpenAI Codex · openai-codex/3`), `omc models` group
headings (a search also matches it), the model hub's provider rows, the status line's `showProvider` prefix in name
mode (`id` / `full` keep the id) and the tree's credential-pin entries.

The rule's account texts (`catalog_provider_auth_text`, compat/auth.ts `provider*` readers): `auth_login_follow_ups`
(loginFollowUps) prints under the login success line `<display name> is off: the sign-in did not grant
it. Run <login command> to turn it on.` when the stored grant's `scope` lacks the rule's `required-scope`
(`catalog_provider_access_off`), else the `login-notice` (both warning-toned, set apart from the routine lines), then
`Manage omc's access: <manage-url>` (dim). `active-notice` is a dim transcript line `<text> · <model name>` the TUI
shows once per model per session, when the session switches to one of the provider's models or a turn starts on one
(showActiveModelNotice; `app_model_state_changed` sends the TUI a `model_changed` notice).

**Login engines** port omp's declarative registry (`ai/src/registry/engine/*`, `registry/oauth/*`,
`registry/hooks/*`):

| Engine | File | Covers |
|---|---|---|
| `oauth-code` | `auth.c` + `auth_engine.c` | authorize URL with upstream param order/encoding, PKCE, state, local callback server with port fallback, paste-code, after-exchange hooks (Google project provisioning, Codex profile, Anthropic identity, Z.ai project access tokens: the biz token kept as `refresh` reissues them through the `zai` row's `zai-project-token` refresh hook; a rejected biz token or a login from before project tokens is definitive) |
| `device-code` | `auth_engine.c` | RFC 8628 with interval / `slow_down` / expiry / denial, templated endpoints, OIDC discovery (xAI), JWT-claim fields |
| `api-key` | `auth_engine.c` | prompt, normalization, optional validation probes (chat completions / anthropic messages / models endpoint / a one-question System One judgment for SubQ, whose model list is public; a models-endpoint probe naming a `model` rejects a key whose roster lacks it as not entitled to the login, 403) |
| custom hooks | `auth_custom.c` | GitHub Copilot, Cursor, Devin CLI seat key (`devin-cli`), Windsurf Enterprise (`devin-windsurf`), Codex device, Alibaba coding/token plan, Xiaomi, Perplexity, Cloudflare AI Gateway / Workers AI, Snowflake, Kilo, Mistral Vibe browser sign-in (mints a plain API key) |
| `kiro-login` / `kiro-refresh` | `auth_kiro.c` | Kiro: IAM Identity Center (Start URL + OIDC region, AWS SSO-OIDC device grant, then the profile picker over the partition's regions, GovCloud included), Builder ID, Google/GitHub (Kiro's social device flow; the poll's profile ARN, else a listed profile, else the CLI's default), `ksk_` API key (pinned to `KIRO_API_REGION` or the one bootstrap region that accepts it, stored as the codec JSON). Each login mints a random `accountId`. Refresh: the OIDC token endpoint for device logins, the Kiro auth service (which may move the profile) for social ones; unrecoverable failures say "run /login kiro again" (omp also disables the row) |

Entry points: `omc login [provider]`, `/login` in the TUI, the setup wizard, and RPC
`get_login_providers`. MCP servers reuse the same oauth-code machinery (`src/mcp/oauth.c`, see
[tools.md](tools.md)). Environment-only credential chains live next to their providers:
`aws.c` (env, web identity, profiles with SSO / `credential_process` / `role_arn`, ECS, IMDSv2) and
`google_auth.c` (ADC: service account RS256 JWT, authorized user, workforce `external_account_authorized_user` at its
STS `token_url` with Basic client auth and in-memory rotated refresh tokens, impersonation, gcloud file,
metadata server). Both have process-wide caches.

## Retries and fallback

A connection lost before any response names the elapsed time and the body size (`connection lost after 41.0s, 32.0MB
request body, no response received (ECONNRESET)`), and counts as a socket close. A stated wait adds up every unit
(`try again in 6m50.832s`).

Signed Claude thinking is bound to its conversation prefix. Replies older than the newest prune, compaction or shake
stamp in the history before them drop theirs (`ai_transform_messages`); behind an OpenAI-compatible gateway a 400 naming
`prefix_mismatch_behavior` strips the refused thinking and what follows (`reasoning_details`), retries, and the session
leaves it out from then on. A tool with a top-level parameter name Claude refuses (`$filter`) is left out of the request.

There are two levels:

1. **Transport** (`ai_sse_post_ex`, `ai_stream_post`, policies in `ai.h` `AI_RETRY_*`, helpers in `ai/retry.c`): a
   request that fails *before any response data arrived* is retried per provider like omp:
   - OpenAI chat completions / Responses / Azure (`postOpenAIStream` → pi-utils `fetchWithRetry`): 6 attempts at
     500 ms·2ⁿ for network errors and 408/429/5xx; a LiteLLM concurrency-admission 429 (`rate_limit_type:
     max_parallel_requests`) fails at once. Chat completions then retries one replay-safe provider error after
     500 ms (another 6 attempts) unless `max_http_attempts` (omp `maxHttpAttempts`; memory requests use 3) is set,
     but never an HTTP 408/429/5xx the transport already retried or declined (`x-should-retry: false`): only errors
     inside a 200 stream get it (omp 7c6642a39d); Azure Responses gets that one retry for every error. So a plain
     503 costs 6 requests per turn attempt.
   - Anthropic (anthropic.ts provider loop, client retries pinned to 0): 10 retries of provider-retryable errors
     (`isProviderRetryableError`: 408/429/5xx and transient wording, never usage limits or other 4xx) after
     min(0.5 s·2ⁿ, 8 s) with up to 25% jitter; a header retry-after wins when longer, one above `retry.maxDelayMs`
     fails at once (11 requests / ~48 s for a plain 503).
   - Codex SSE: 6 attempts at 500 ms·(n+1), 5 min cap. A tool call whose streamed input makes no progress (256
     whitespace-only argument deltas or 16 KiB of them, or a block of at most 8 lines repeated back to back 16 times
     over 1,024 lines or 64 KiB: `tool_input_loop.c`) is cut off and dropped, and the turn is replayed from scratch up
     to twice (250 ms·n apart) while only thinking was delivered; then `Interrupted OpenAI Codex response after …`
     stands. Ollama: 5 attempts at 2 s / 5 s / 10 s, llama.cpp tool-call
     parse 500s fail at once. Bedrock: fetchWithRetry defaults (5 attempts). Google generative AI / Vertex: no transport retries (one request). A segmented long decode
     (Gemini 4 Hydrogen: `finishReason: CONTINUATION` + `continuationToken` per 65,536-token segment) resumes with
     the token (top-level on the Gemini API / Vertex) into the same message, each resume with 4 attempts; usage sums every segment (each is billed) and
     `usage.contextTokens` is the last segment's own total; a CONTINUATION without a token is `length`. Vertex uses
     `v1beta1` (the only version that resumes long decodes).
   - fetchWithRetry delays use the server hint (`extractRetryHint`: retry-after-ms, Retry-After, x-ratelimit-reset*,
     then body text such as "Please retry in 250ms", `"retryDelay"`, "try again in 5 min", "reset after 1h2m3s",
     "Resets in 71h48m47s", `"quotaResetDelay"`, an absolute `"quotaResetTimeStamp": "…Z"`);
     a hint above the cap returns the response unretried. A final HTTP error whose headers carry retry timing gets
     omp's ` retry-after-ms=N` suffix (read by the turn level).
   - A captured `x-should-retry` header overrides the Anthropic loop's status and text heuristics (usage limits still stop),
     and `false` is terminal on the OpenAI wire.
   - Replay-safe stream retries (`ai_replay_safe_stream`, omp `withReplaySafeStreamRetry`): pre-output events of a
     discarded attempt never reach the agent; benign empty completions are retried twice (500 ms, 1 s) for OpenAI
     chat completions / Responses, Anthropic and Ollama (`accept_empty_response` turns it off).
   Once data has streamed, nothing is retried here. The e2e mock answers retryable `fail:` statuses with
   `retry-after-ms: 0` (`MOCK_FAIL_RETRY_AFTER_MS`) so these retries are immediate in the suite.
2. **Turn** (`hook_should_retry` in `app.c`, predicates in `coding/turn_recovery.c`): an assistant message that
   ended in error is classified with omp's `AIError.classifyMessage` / `retriable` (flags.ts patterns verbatim;
   usage-limit wording and the rate-limit reason stay the transport's approximations; omc's own connection wording
   from `net/http.c` counts as transient, and a premature stream close stands in for the `incomplete-stream` errorId
   omp's providers attach). Turn recovery (turn-recovery.ts) then decides:
   - `isRetryableError`: never replays a turn whose text was already shown (committed), or one with images, server
     tools or tool calls, unless every call is paired with a synthetic `executed: false` result and the error is
     retriable; replayed turns are dropped from the context. Text is not committed for subagents and print-mode text
     output (`app->text_buffered`, omp `setTextOutputCommitted(false)`), so their partial text replays.
   - A tool turn interrupted by a mid-stream transport failure (`classifyResolvedInterruptedToolTurn`: idle stall,
     HTTP/2 reset, premature close, truncated envelope) and any retriable failure whose calls never ran keep the
     failed turn and its synthetic results (`AGENT_RETRY_PRESERVE`): the next request shows the model its calls did
     not run.
   - `handleCommittedTextStreamStall`: a socket close, Codex steer rejection or mid-stream transport failure after
     text was shown keeps the partial turn, appends the hidden `stream-stall-continue.md` developer message (attempt
     n/3; `Agent.appendMessage`, so no message event and not persisted) and continues at once; at most 3 per prompt
     (`STREAM_STALL_CONTINUE_MAX_RETRIES`), then the error stays. `retry.enabled: false` turns it off.
   - A drop before any output is retried by the transport (item 1).
   Reasonless aborts, malformed-function-call and empty/unexpected-stop continuations, credential rotation and
   the Fireworks/usage-limit paths of omp's recovery are not part of this.
   Beyond that: context overflow (by message text, or a provider `errorFlags: ["contextOverflow"]`)
   runs the compaction ladder with a retry of the turn (see [agent.md](agent.md#compaction-srccodingcompactionc));
   a pass that cannot make progress ends the turn instead of retrying. Otherwise retryable errors are retried up to
   `retry.maxRetries` (10). The wait is omp's turn-recovery rule: `retry.baseDelayMs` (500) doubled per attempt,
   capped at 8 s, with up to 25% downward jitter (`mr_retry_backoff_ms`, fractional ms like omp's `delayMs`). A
   reason window raises it only when the error carries no parsed retry-after and is not a usage limit
   (`mr_reason_window_ms`): 5 s for concurrency caps, 30 s for rate limits, and 45–75 s for model capacity only
   with a 429/402 status or `429` / `MODEL_CAPACITY_EXHAUSTED` / `MODEL_CAPACITY_EXCEEDED` / resource-exhausted
   wording (a plain 503 or 529 keeps the exponential base). A provider retry-after wins when longer; a wait above
   `retry.maxDelayMs` (5 min) fails fast. `retry.enabled: false` turns this off. The transport retries of item 1 run under every turn attempt, as in
   omp.
   A usage-limit wait runs on a wall-clock deadline taken before `auto_retry_start`, so system sleep counts toward it;
   ordinary backoff stays monotonic.
3. **Model fallback** (`try_retry_fallback` in `app.c`, chains in `config/model_resolver.c`): `retry.fallbackChains`
   is walked on retryable and hard errors (see [status.md](status.md), "Retry model fallback"); `retry.fallbackOn`
   keys on the classifier's usage-limit flag, where a 402 counts only with a billing-cap body (opaque, `billing_error`
   / `billing_not_configured` in prose or JSON, payment / balance / credits wording: omp `is402BillingCapBody`). A
   billing cap is never retried on the same model: the chain runs, then the error surfaces. The chain key comes
   from the current selector, with the branch's last assigned role (`model_change` role, temporary `fallback` and
   `prewalk` switches skipped) as the hint while that role's configured model is the current one; `--model pi/<role>`
   (also `@<role>` or a bare configured role name) records that role after the default entry, on `--continue` too, so
   its retries walk the role's chain, not `default`'s. A switch is announced like a retry (`auto_retry_start` with no
   wait: the TUI retry row, print mode's `Retrying (n/max): <error>` line; print mode prints no Fallback line) and
   keeps the saga's attempt count; only a switch made once the budget is spent starts a fresh one. A prompt whose model
   has no usable credential (`auth_has_usable_credential`: none stored or in the environment, or an OAuth token still
   expired after its refresh) walks the same chain before it is sent (`credential_preflight` in `app.c`, omp
   `applyMissingCredentialFallback`), unpinned so the primary returns with its credential. With no candidate, or
   `retry.modelFallback: false`, the prompt is refused with `No API key found for <provider>` (`APP_PROMPT_REFUSED`).
   Each switch writes a `model_change` (role `fallback`, `resolvedModelIsFallback: true`) carrying its cause,
   `fallback: {from, trigger, reason}` (`request-error` with the failed turn's error, `missing-credential` with
   `no credential for <provider>`; omp's `agent-loop` and `usage-preflight` triggers have no source in omc), and
   `retry_fallback_applied` shows `Request failed: <error>` / the raw condition. The anonymizer keeps `from` as an
   identity and `trigger` as an enum and redacts `reason` like an error.

A connect failure on the OpenAI, Codex and Anthropic transports surfaces as omp's sentence
(`ai_network_failure_message`, omp `networkFailureMessage`): `Couldn't connect to <host> (connection refused)...`,
`Couldn't reach <host> (getaddrinfo ENOTFOUND)...`, `No internet connection: couldn't reach <host> (...)...`, `TLS
certificate verification failed for <host> (...)...`. A first-party `anthropic` request (omp's Cowork transport:
direct HTTPS, no proxy) whose connection was up and then lost before any response headers names how far the body got
(omp `ConnectionLostBeforeResponseError`; `net/http.c` records it in `http_resp_t`, a timeout or abort excepted):
`Connection error: connection lost after 1.2s while uploading the 32.0MB request body; no response received (EPIPE).`,
`... after the 32.0MB request body was written to the socket, before any response (ECONNRESET).` once the socket took
the whole body, or `... before any response` with no body. In `-p` text mode each automatic retry prints
`Retrying (n/m): <error>` to stderr, after one `Working...` line.

Before the transport retry decision, a provider hook (`ai_post_ex_t.on_failure`) may resend the
request itself or fail it at once. Anthropic uses it for:

- **Fast-mode fallback** (omp `anthropic-state.ts`): a 400 rejecting `speed` or a 429 fast-mode
  entitlement error before any content drops `speed` + the fast-mode beta, resends once, and remembers
  the endpoint+model for the session (the `/fast` badge then goes away); `/fast on` re-arms it. The turn carries
  `disabledFeatures: ["priority"]`, and the session records the refusal against the credential (omp
  `markServiceTierUnavailable`; omc has one credential per provider, so per provider, tier and model, in this process,
  for 30 minutes): `/fast` stays on, the latch is cleared, and later turns run at standard speed with
  `disabledFeatures: ["service-tier"]` (one "No available account offers the selected service tier…" notice per
  transition, badge off) until the refusal expires or `/fast` re-arms it. A refusal already on record turns `/fast`
  off ("Priority/fast mode rejected for this model…").
  Whether a request sends Fast is one rule shared by the encoder and `/fast` (omp `anthropicSendsFastMode`): a
  fast-mode SKU (compat `fastMode`) always does, a first-party host (compat `firstPartyProvider`) does for `priority`,
  Stencil never does. `/fast` and RPC `set_fast_mode` refuse to turn Fast on where it changes nothing (hosts that never
  receive it, such as Claude through a relay, and SKUs that always send it); a SKU reports Fast active even with
  `/fast` off until the endpoint latch drops it, and `get_state.fastModeSupported` says whether `/fast` would apply.
- **Strict tools** (omp `buildAnthropicToolSchemaPlans`): the allowlisted tools (`edit`, `find`, `python`, `yield`,
  at most 20, 24 optional and 16 union parameters in all; `uncappedStrictSchemas` models such as Claude 5.6: 256 tools,
  no parameter limits) whose schema has no `oneOf`/`allOf`/`$ref`/
  `patternProperties`/`propertyNames` and only closed objects go out with `strict: true` and the strict form of
  their schema (`required` in property order; optionals past the budget become nullable-required). A 400 refusing
  them (`matchesStrictToolsRejection`) before any output resends without strict tools and latches the endpoint+model
  off (process-wide; omp keeps it per session); `PI_NO_STRICT` and compat `disableStrictTools` turn them off.
- **Subscription slow mode** (`anthropic_slow.c`, omp `anthropic-slow-mode.ts` both halves): only for
  first-party OAuth requests to `api.anthropic.com`. Per account lane (process-wide), response headers
  track the wrap-up allowance (`anthropic-ratelimit-unified-grace-*`) and the slow-lane offer; with
  `providers.anthropic.slowMode: auto` (`/slow on`) a session-limit 429 offering `treatment` enters the
  lane and requests carry `anthropic-usage-limit: slow` until the limit resets; `slot_busy` / 529 become
  jittered server-paced waits within the max-wait budget; weekly/budget/off/ineligible/wall end it with
  omp's notices. The status line shows the lane label (`low priority until …`, `limit reached ·
  wrapping up · resets …`) and the model is steered once per wrap-up window
  (`anthropic-usage-wrap-up.md`). omp's sibling-account health gate before auto-accept is not ported
  (omc does not rotate Claude accounts).

The same header hook keeps the `request-id` of the response a turn streams from on the assistant message
(`requestId`, between `timestamp` and `responseId`), refusals and mid-stream failures included; a request that got no
successful response carries none. A turn that ends in a provider error logs one `agent turn ended with provider
error` line (provider, model, errorStatus, errorId, requestId, errorMessage; `OMC_LOG`).

## Server-side conversation state

Both are ports of omp 18.17 and keep the client as the source of truth: a turn sends only what it appends when its full
request extends what the server holds, and anything else (rewritten history, changed fixed fields, an expired or refused
anchor) falls back to a full upload.

**Anthropic message threads** (`src/ai/anthropic_threads.c`, `anthropic-threads.ts`). On by default for Claude 4.5 and newer
on the official endpoint (`supportsMessageThreads`); `PI_ANTHROPIC_MESSAGE_THREADS=0/1` or the `statefulResponses` option
override it, and a reroute through `ANTHROPIC_BASE_URL` turns it off. The first request carries `thread: {type: "create"}`, later
ones `thread: {type: "continue", previous_message_id}` with the appended messages only, without `system` and `tools` (OAuth
traffic keeps them) and with the `message-threads-2026-08-12` beta. A continue marks its first appended block besides its
newest one, so prompt cache reads survive turns of many parallel tool calls. A create after a thread expired, or the replay
of a refused continue, bridges the same way to the previous request's cache entry (a breakpoint on the first block after the
stored response, the newest kept, older ones newest first within 4 minus the system/tools breakpoints). Chains are capped at 16 per endpoint and model
(least recently used evicted); side requests release theirs. A refused continue replays as a create, two in a row or a
refused create stop threading the session, and an unexplained 400 gets one unthreaded resend. Only requests with
`provider_session_state` thread: the main loop, compaction and side requests without a per-call message.

**Standard Responses WebSockets** (`src/ai/responses_ws.c`, `openai-responses-session.ts`). Opt-in with
`providers.openaiResponsesWebsockets` on models whose rules set `supportsWebsockets`, a model's `preferWebsockets: false` vetoes
it. One socket per session, reused for 30 s between exchanges (checked when the next request asks for it: omc has no reader
thread), with `previous_response_id` turns unless `statefulResponses`, `PI_OPENAI_STATEFUL` or `compat.statefulResponses` opt out.
omc rebuilds history items instead of replaying native ones, so the baseline comparison goes by content (call id, name, parsed
arguments, text, encrypted reasoning) and any mismatch resends the full history. A first-frame stale-anchor rejection resends in
full on the same socket; three in a row stop anchoring. An upgrade rejection with 404/405/426/501 or a post-send transport failure
makes HTTP/SSE sticky for the session; a pre-send network failure falls back for that request and sticks on the second. Other
upgrade statuses are errors. The Codex WebSocket transport itself is not ported.

## Transports (`src/net/`)

| Transport | Implementation | Used by |
|---|---|---|
| HTTP/1.1 client | `net/http.c`: TLS via OpenSSL with hostname/IP verification, keep-alive pool (16), chunked and gzip decoding, a peer close (FIN before the last chunk / Content-Length, or RST) mid-body fails at once with Bun's `ECONNRESET: The socket connection was closed unexpectedly. …` (a silent connection is the stream watchdog's; `SO_KEEPALIVE` with the kernel's timers, as omp sets no TCP keepalive itself), `HTTP(S)_PROXY`/`NO_PROXY` (CONNECT for TLS), redirects, connect/idle/total timeouts, cancellation, body caps (64 MB buffered by default) | everything |
| SSE | `sse_parser_t` in `net/http.c`; `ai_sse_post` adds retries | Anthropic, OpenAI, Google, Copilot, ... |
| NDJSON / raw stream | `ai_stream_post` | Ollama |
| WebSocket (RFC 6455) | `net/ws.c`: masked client frames, fragmentation, ping/pong, close echo, 16 MiB message cap, wss via CONNECT proxy | GitLab Duo agent |
| Protobuf + Connect | `ai/pb.c` (schema-driven proto3 codec over `json_t`, unknown fields kept), `cursor_proto.c` (schema DSL from omp's `cursor-proto.ts`, same field order so bytes match), Connect envelopes and end-stream/error details | Cursor, Devin |
| AWS event-stream | `ai/aws.c` (prelude/message CRC32 via zlib) | Bedrock |

Extra CA bundles: `OMC_EXTRA_CA_CERTS`, `NODE_EXTRA_CA_CERTS` or `SSL_CERT_FILE`.
`OMC_INSECURE_TLS=1` disables verification (testing only).

Test hooks: `OMC_PROVIDER_URL_REWRITE="from=to,..."` redirects provider URLs and
`OMC_AUTH_URL_REWRITE` redirects login endpoints, so the e2e suite can point real-provider code
paths at local mocks (see [testing.md](testing.md)).

## Adding a provider

1. Write `src/ai/provider_<name>.c` with an `ai_stream_fn`, using `ai_builder_t` for events and
   `ai_sse_post` / `ai_stream_post` for HTTP. Expose request building and stream decoding in a
   header so they can be unit-tested offline.
2. Register the API in `ai_providers_init()`.
3. If logins store structured keys, add the shaping to `provider_transport.c`.
4. Add `tests/test_providers_*.c` cases (recorded streams) and, where a login or URL shape matters,
   a mock under `tests/e2e/`.
5. Update [status.md](status.md) and this file.

## Images at the provider boundary

Every request runs omp's image policy before the provider converts messages (`agent.c` →
`ai_prepare_context_images`, `ai/ai_images.c`):

1. **Count budget** (`clampProviderContextImages`): images in user/developer/tool-result messages past the
   host's `image-count-budget` are dropped oldest first (Anthropic 90, 600 on the official API / 100 for
   Claude < 4.6; OpenAI 200; Codex 200 / 2,000 official; Google 200; Bedrock 90;
   Cursor 60 / 20; OpenRouter 90; xAI 60; unknown hosts the models.yml root `fallbackImageCountBudget`, a positive
   count or `off` for no count limit, default 5; a model's own `imageCountBudget` wins). A message
   left without content becomes `[image omitted: provider image limit]`; any other ends with one
   `[N images omitted: provider image limit]`, whichever clamps dropped them.
2. **STB WebP rewrite** for llama.cpp-backed servers (Ollama, LM Studio, `imageInputDecoder: stb`): WebP history
   is re-encoded, or replaced by `[image omitted: WebP could not be decoded for this model]`.
3. **Undecodable images** (full decode, verdicts cached by payload hash) become
   `[image omitted: undecodable <mime> data (<reason>)]` so one bad payload cannot poison every later request.
4. **Byte budget** (`clampProviderContextImageBytes`) on budgeted hosts (official Anthropic 120 MB inline within
   the 128 MB body limit, keeping the newest user / tool-result images; Codex 24 MB; DeepSeek 40 MiB).

Both clamps evict in steps (`steppedExcess`, omp b71f0e1662): the excess is rounded up to a multiple of
`images.evictionStep` percent of the budget (default 25; `0` evicts exactly the excess), so while new images add less
than a step the same oldest images stay dropped and every request still extends the previous one; the sent prefix
moves once per step instead of once per image. The clamps also remember what they evicted per model
(`session_image_evictions`, `app_prepare_images`; omp fa42b655ce, 8faa516da1), keyed by the message (`toolResult:<id>`,
`user:<timestamp>`) and the image's content digest: an evicted image stays dropped on its branch, restarts included,
until a compaction or `/clear`; side requests (`/btw`, handoff, auto-learn) start from the record and add nothing to it. So a
request with fewer images (a pruned result, a removed attachment) never brings an old image back and rewrites the
cached prompt.

The Anthropic provider then applies Claude's per-image contract (`prepareAnthropicImageContext`): any image over
8000 px per side (2000 px when a request carries more than 20 images) or over 90% of the 10 MiB base64 cap is
re-encoded (PNG or JPEG q85, the smaller) up to four times, shrinking by the overshoot; compat
`maxImageDimension` / `maxImagePayloadBytes` override the limits. Images
entering the context are already normalized (read tool, composer attachments, RPC/ACP prompt images:
`ai_normalize_images` = `normalizeModelContextImages`): fit within 1568 px, at least 200 px on the short edge,
smallest of PNG / JPEG / WebP under 500 KiB with omp's quality and scale ladders (`img/imgpipe.c`).
