# Sourced by tests/e2e/run.sh after images.sh: the command line (WP-17). Expected texts were checked against omp
# v18.14.2 (`omp <args>` with throwaway HOME / PI_CODING_AGENT_DIR and the same mock model).
echo "== cli"
check "cli eq form"       "Tool said: eqform"    "$B" --model=mock/mock-1 --no-session -p "bash:echo eqform"
check "cli unknown flag"  $'Error: unknown flag: --bogus\nRun `omc --help` for available flags.'  "$B" --bogus x
check "cli unknown rc"    "rc=2"                 bash -c "'$B' --bogus x >/dev/null 2>&1; echo rc=\$?"
check "cli bad mode"      'Error: Invalid --mode value: "bad". Expected one of: text, json, rpc, rpc-ui, acp.'  "$B" --mode=bad
check "cli bad thinking"  'Invalid --thinking value: "zz". Expected one of: off, minimal, low, medium, high, xhigh, max, persistent, auto.'  "$B" --thinking zz -p x
check "cli max-time"      'Error: Invalid --max-time value: "abc". Expected a positive number of seconds or duration like "5s", "10m", "1h".'  "$B" --max-time=abc
check "cli max-cost"      'Error: Invalid --max-cost value: "-1". Expected a positive USD amount, e.g. 0.50.'  "$B" --max-cost=-1
check "cli spinner flag"  'Error: --spinner-interval: Spinner interval must be 0 (static) or a whole number of milliseconds ≥ 50, got "10".'  "$B" --spinner-interval 10
check "cli fps flag"      'Error: --max-fps: Max frames per second must be a whole number from 1 to 120, got "0".'  "$B" --max-fps 0
check "cli motion flag"   'Error: --motion: Motion mode must be one of full, reduced, none, got "fast".'  "$B" --motion fast
check "motion env"        "reduced"              env PI_MOTION=reduced "$B" config get tui.motion
check "spinner env"       "250"                  env PI_SPINNER_INTERVAL=250 "$B" config get tui.spinnerInterval
check "spinner set range" "Error: Spinner interval must be 0 (static) or a whole number of milliseconds ≥ 50, got 10."  "$B" config set tui.spinnerInterval 10
check "fps set range"     "Error: Max frames per second must be a whole number from 1 to 120, got 500."  "$B" config set tui.maxFps 500
check "cli goal print"    "Error: --goal requires an interactive terminal (not --print or --mode)."  "$B" --goal x -p y
check "cli restore print" "Error: --restore requires an interactive terminal (not --print or --mode)."  "$B" --restore -p
check "cli sp + tpl"      "Error: --system-prompt and --system-prompt-template cannot be combined"  "$B" --system-prompt x --system-prompt-template y
check "cli no tty"        "Error: interactive mode requires a terminal, but stdin is not a TTY."  "$B"
check "cli rpc @file"     "Error: @file arguments are not supported in RPC mode"  "$B" --mode rpc @x
check "cli reserved word" '`omc list` is not a top-level command. Run `omc launch list` if you meant to send "list" as a prompt.'  "$B" list
check "cli unported cmd"  'error: `omc stats` is not available in omc'  "$B" stats
check "cli model miss"     'Model "mock/zzqq:high" not found'  "$B" --provider mock --model zzqq:high --no-session -p hi
check "cli provider miss"  'Unknown provider "zz". Run "omc models" to see available providers/models.'  "$B" --provider zz --model q --no-session -p hi
check "cli -- literal"    "Tool said: --dash"    "$B" --model mock/mock-1 --no-session -p -- "bash:echo --dash"
check "cli version"       "omc/"                 "$B" --version
check "cli root help"     $'COMMANDS\n  acp '    "$B" --help
check "cli add-dir help"  "--add-dir=<value>                 Add a workspace directory beyond the working directory (repeatable)"  "$B" --help
check "cli cmd help"      $'Get the API key or OAuth token for a provider\n\nUSAGE\n  $ omc token PROVIDER [FLAGS]'  "$B" token --help
check "cli missing arg"   $'error: Missing required argument: provider\n\nUSAGE\n  $ omc token PROVIDER [FLAGS]\n\nRun `omc token --help` for details.'  "$B" token
check "cli bool value"    "error: Option '--raw' does not take an argument"  "$B" token x --raw=1
check "cli ambiguous"     "error: Option '--account' argument is ambiguous."  "$B" token x --account -2
check "cli int flag"      'error: Expected integer for --account, got "x"'  "$B" token x -a x
check "cli unknown opt"   "error: Unknown option '--foo'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--foo\""  "$B" token x --foo
check "token no cred"     'No active credential found for provider "anthropic".'  env -u ANTHROPIC_API_KEY -u ANTHROPIC_OAUTH_TOKEN "$B" token anthropic
check "token no oauth"    'No OAuth accounts found for provider "anthropic".'  "$B" token anthropic --list
# messages after the first are prompts of their own; @file text leads the first one
: > "$T/req.jsonl"
check "cli two prompts"   "Tool said: second"    "$B" --model mock/mock-1 --no-session -p "bash:echo first" "bash:echo second"
check "cli two requests"  "4"                    bash -c "wc -l < '$T/req.jsonl'"
printf 'file body text\n' > "$T/work/cli-at.txt"
check "cli @file"         "plain answer"         "$B" --model mock/mock-1 --no-session -p @cli-at.txt "bash:echo atfile"
check "cli @file wire"    "<file name=\\\"$T/work/cli-at.txt\\\">\\nfile body text\\n\\n</file>\\n"  grep -o '<file name=[^<]*</file>\\n' "$T/req.jsonl"
check "cli @missing"      "Error: File not found: $T/work/nope.txt"  "$B" --model mock/mock-1 --no-session -p @nope.txt
: > "$T/req.jsonl"
check "cli @image"        "plain answer"         bash -c "cd '$T/iwork' && ${IENV[*]} '$B' --model mock/vision-1 --no-session -p @shot.png 'say:x'"
check "cli @image note"   "[Image: original 3200x1800, displayed at 1568x882."  cat "$T/req.jsonl"
check "cli @image wire"   '"type": "image_url"'  cat "$T/req.jsonl"
# --offline keeps every model call on the active session provider: the smol-role side call to another provider is
# refused (omp 8b9b1ad22f); the flags are listed in --help
mkdir -p "$T/agent-off/skills/demo" && sed 's/^providers:$/providers:/' "$T/agent/models.yml" > "$T/agent-off/models.yml"
printf '  mock2:\n    baseUrl: %s\n    apiKey: MOCK_KEY\n    api: openai-completions\n    models:\n      - id: other-1\n' "$(grep -m1 baseUrl "$T/agent/models.yml" | sed 's/.*baseUrl: //')" >> "$T/agent-off/models.yml"
printf -- '---\nname: demo\ndescription: Demo skill for tests, covering routing hints, previews, compression of long descriptions and the skill URL reads\n---\nB\n' > "$T/agent-off/skills/demo/SKILL.md"
printf 'modelRoles:\n  smol: mock2/other-1\n' > "$T/agent-off/config.yml"
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/agent-off" timeout 30 "$B" --model mock/mock-1 --offline -p "say:offline ok" </dev/null >/dev/null 2>&1
sleep 1
check "cli offline"       "['mock-1']"  python3 -I -c 'import json,sys; print(sorted(set(json.loads(l)["model"] for l in open(sys.argv[1]))))' "$T/req.jsonl"
check "cli offline help"  "--offline                         Restrict auxiliary services to the active model's provider (not a network firewall)"  "$B" --help
# --system-prompt-template replaces the bundled template
printf 'CUSTOM TEMPLATE for {{cwd}}\n' > "$T/tpl.md"
: > "$T/req.jsonl"
check "cli template"      "tplok"                "$B" --model mock/mock-1 --no-session --system-prompt-template "$T/tpl.md" -p "say:tplok"
check "cli template wire" "CUSTOM TEMPLATE for $T/work"  cat "$T/req.jsonl"
check "cli template miss" "ENOENT: no such file or directory, open '$T/none.md'"  "$B" --system-prompt-template "$T/none.md" -p x
# omp v19.4: templates are Jinja-style; a template that does not compile (old Handlebars blocks) fails the launch, and
# a file command whose body does not compile fails the prompt (checked against omp 19.4.0: the same TemplateError text)
printf 'Old {{#if x}}y{{/if}}\n' > "$T/tpl-hbs.md"
check "cli template hbs"  'error: Invalid system prompt template: TemplateError: Handlebars syntax is no longer supported: write `{% if x %}…{% endif %}`, `{% for x in xs %}…{% endfor %}` and `{{ value }}` (line 1:7: Old {{#if x}}y{{/if}})'  "$B" --system-prompt-template "$T/tpl-hbs.md" -p x
check "cli template hbs rc" "rc=1"  bash -c "'$B' --system-prompt-template '$T/tpl-hbs.md' -p x >/dev/null 2>&1 </dev/null; echo rc=\$?"
# a malformed discovered SYSTEM_TEMPLATE.md warns and renders the bundled prompt instead of failing the launch; CLI prompt
# files are read again on every rebuild (`/reload` applies an edit, an unreadable one keeps its last text); a
# --system-prompt path that cannot be inspected fails the launch (omp 2bddecdb0b)
mkdir -p "$T/stpl/.omc" && cp "$T/tpl-hbs.md" "$T/stpl/.omc/SYSTEM_TEMPLATE.md"
check "cli disc template bad" "You are omc's trusted coding assistant."  bash -c "cd '$T/stpl' && '$B' render-system"
check "cli prompt files"  $'first True\nreloaded True\nkept True\noutputs Reloaded. The next request rewrites the cached prompt (one cache break). | Reloaded; the model already has the current context.'  python3 -I "$ROOT/tests/e2e/prompt_files_rpc.py" "$B" "$T/req.jsonl" "$T/pfiles"
if [ "$(id -u)" != 0 ]; then
    mkdir -p "$T/noperm" && chmod 000 "$T/noperm"
    check "cli prompt eacces" "EACCES: permission denied, stat '$T/noperm/sp.md'"  "$B" --system-prompt "$T/noperm/sp.md" -p x
    chmod 755 "$T/noperm"
fi
mkdir -p .omc/commands
printf -- '---\ndescription: Bad\n---\nOld {{#if x}}y{{/if}} $1\n' > .omc/commands/hbscmd.md
check "cmd template hbs"  'TemplateError: /hbscmd: Handlebars syntax is no longer supported: write `{% if x %}…{% endif %}`, `{% for x in xs %}…{% endfor %}` and `{{ value }}` (line 1:7: Old {{#if x}}y{{/if}} $1)'  "$B" --model mock/mock-1 --no-session -p "/hbscmd one"
check "cmd template hbs rc" "rc=1"  bash -c "'$B' --model mock/mock-1 --no-session -p '/hbscmd one' >/dev/null 2>&1 </dev/null; echo rc=\$?"
printf -- '---\ndescription: Jinja\n---\n{%% for a in args %%}[{{ a }}]{%% endfor %%} $1 {{ nothing }}\n' > .omc/commands/jcmd.md
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --no-session -p '/jcmd {{x}} two' </dev/null >/dev/null 2>&1
check "cmd template jinja" '[{{x}}][two] {{x}}'  python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; m=[x for x in r if x.get("tools")][-1]["messages"]; c=[x for x in m if x["role"]=="user"][-1]["content"]; print(c if isinstance(c,str) else c[-1]["text"])' "$T/req.jsonl"
rm -f .omc/commands/hbscmd.md .omc/commands/jcmd.md
# systemPromptTemplates: the longest matching model pattern picks the template file; a missing file falls back to the
# bundled prompt (omp 8a09723b3f, ea9e49444c, f79f5c869c)
mkdir -p "$T/agent-spt" && cp "$T/agent/models.yml" "$T/agent-spt/"
printf 'SHORT {{model}}\n' > "$T/spt-short.md"; printf 'LONG TEMPLATE for {{model}}\n' > "$T/spt-long.md"
printf 'systemPromptTemplates:\n  "MOCK": %s\n  "mock/mock-1": %s\n  "mock-2": %s\n' "$T/spt-short.md" "$T/spt-long.md" "$T/spt-none.md" > "$T/agent-spt/config.yml"
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/agent-spt" timeout 30 "$B" --model mock/mock-1 --no-session -p "say:x" </dev/null >/dev/null 2>&1
check "model template"    "LONG TEMPLATE for mock/mock-1"  cat "$T/req.jsonl"
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/agent-spt" timeout 30 "$B" --model mock/mock-2 --no-session -p "say:x" </dev/null >/dev/null 2>&1
check "model template miss" "trusted coding assistant"  cat "$T/req.jsonl"
# model-instructions/*.md: text at a named {% slot %} of the prompt for the models a file's globs select, `append` (the
# project block's end) by default or when the template lacks the anchor; invalid files are skipped (omp 7b603c3732)
mkdir -p "$T/agent-mi/model-instructions" && cp "$T/agent/models.yml" "$T/agent-mi/"
printf -- '---\nmodels: "mock/*"\nat: general\n---\nMI-GENERAL.\n' > "$T/agent-mi/model-instructions/b.md"
printf -- '---\nmodels: [mock-1]\n---\n\nMI-APPEND.\n\n' > "$T/agent-mi/model-instructions/a.md"
printf -- '---\nmodels: "*"\nexclude: "mock-1"\nat: critical\n---\nMI-NOT-ONE\n' > "$T/agent-mi/model-instructions/c.md"
printf -- '---\nmodels: "*"\nat: nowhere\n---\nMI-BAD\n' > "$T/agent-mi/model-instructions/d.md"
# (omc's own paragraph after them is left out)
MIQ='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; s=r[-1]["messages"][0]["content"].split("\n\nTreat my request")[0]; print(" | ".join(repr(s[max(0,s.find(k)-30):s.find(k)+len(k)+12]) for k in sys.argv[2:] if k in s) + " #")'
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/agent-mi" timeout 30 "$B" --model mock/mock-1 --no-session -p "say:x" </dev/null >/dev/null 2>&1
check "model instructions" "'t by re-reading or grepping.\\n\\nMI-GENERAL.\\n\\n# Tool I/' | 'hem, then reply.\\n</critical>\\n\\nMI-APPEND.' #"  python3 -I -c "$MIQ" "$T/req.jsonl" MI-GENERAL MI-APPEND MI-NOT-ONE MI-BAD
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/agent-mi" timeout 30 "$B" --model mock/mock-2 --no-session -p "say:x" </dev/null >/dev/null 2>&1
check "model instructions exclude" "' not something to reproduce.\\n\\nMI-NOT-ONE\\n</critical>' #"  python3 -I -c "$MIQ" "$T/req.jsonl" MI-NOT-ONE MI-APPEND
printf 'TEMPLATE TOP\n{%% slot critical %%}\nTEMPLATE END\n' > "$T/agent-mi/SYSTEM_TEMPLATE.md"
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/agent-mi" timeout 30 "$B" --model mock/mock-2 --no-session -p "say:x" </dev/null >/dev/null 2>&1
check "model instructions template slot" "'TEMPLATE TOP\\n\\nMI-NOT-ONE\\n\\nTEMPLATE E' #"  python3 -I -c "$MIQ" "$T/req.jsonl" MI-NOT-ONE
printf 'PLAIN SYSTEM\n' > "$T/agent-mi/SYSTEM.md"
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/agent-mi" timeout 30 "$B" --model mock/mock-2 --no-session -p "say:x" </dev/null >/dev/null 2>&1
check "model instructions plain prompt" "'ly.\\n</critical>\\n\\nMI-GENERAL.\\n\\nMI-NOT-ONE' #"  python3 -I -c "$MIQ" "$T/req.jsonl" MI-NOT-ONE
# `worktree list`/`clear` resolve a relative `gitdir:` against the checkout (omp 54715f8f41)
mkdir -p "$T/wth/.omc/wt/pr-1" "$T/wth/repo/.git/worktrees/pr-1"
echo 'ref: refs/heads/pr1' > "$T/wth/repo/.git/worktrees/pr-1/HEAD"
echo 'gitdir: ../../../repo/.git/worktrees/pr-1' > "$T/wth/.omc/wt/pr-1/.git"
check "worktree relative gitdir" "0 orphaned"  env HOME="$T/wth" "$B" worktree list
# --export (exportFromFile)
SESS=$(ls -t "$T/agent/sessions"/*/*.jsonl 2>/dev/null | head -1)
check "cli export"        "Exported to: $T/cli-export.html"  "$B" --export "$SESS" "$T/cli-export.html"
check "cli export rel"    "Exported to: $T/rel-export.html"  "$B" --export "$SESS" "sub/../../rel-export.html"  # omp 9ee085a440: resolved once
check "cli export miss"   "Error: File not found: $T/none.jsonl"  "$B" --export "$T/none.jsonl"
# subcommands
check "models json"       '"selector":"mock/mock-1"'  "$B" models --json mock
check "models table"      $'mock ('              "$B" models mock
check "models find"       '`omc models find` requires a search substring'  "$B" models find
check "config get"        "true"                 "$B" config get compaction.enabled
check "config bad bool"   "Error: Invalid boolean value: nope. Use true/false, yes/no, on/off, or 1/0"  "$B" config set compaction.enabled nope
check "config unknown"    "Unknown setting: nosuch.key"  "$B" config get nosuch.key
check "config set json"   '{"key":"display.cacheMissMarker","value":true}'  "$B" config set display.cacheMissMarker true --json
check "config reset"      "Reset display.cacheMissMarker to false"  "$B" config reset display.cacheMissMarker
# display.showTokenUsage / showTurnTime migrate to display.usage.items (settings.ts #migrateRawSettings)
mkdir -p "$T/agent-usage" "$T/agent-usage-off" "$T/agent-usage-items"
printf 'display:\n  showTokenUsage: true\n  showTurnTime: true\n' > "$T/agent-usage/config.yml"
printf '"display.showTokenUsage": false\ndisplay:\n  showTurnTime: true\n' > "$T/agent-usage-off/config.yml"
printf '"display.showTokenUsage": true\ndisplay:\n  usage:\n    items: [request.rate]\n' > "$T/agent-usage-items/config.yml"
check "usage migrate on"  '["turn.time","turn.tokens","turn.cost","request.stamp","request.input","request.output","request.cache","request.ttft","request.rate","request.delta"]'  env OMC_CODING_AGENT_DIR="$T/agent-usage" "$B" config get display.usage.items
check "usage migrate off" '["turn.time","turn.tokens","turn.cost"]'  env OMC_CODING_AGENT_DIR="$T/agent-usage-off" "$B" config get display.usage.items
check "usage migrate keeps items" '["request.rate"]'  env OMC_CODING_AGENT_DIR="$T/agent-usage-items" "$B" config get display.usage.items
check "config scope"      "Settings in the global layer:"  "$B" config list --scope global
check "agents unpack"     '"total": 5'           "$B" agents unpack --dir "$T/ag" --json
check "agents yaml"       'description: "Plain-text verdict summary, 1-3 sentences"'  cat "$T/ag/reviewer.md"
check "ssh add"           'Added SSH host "box" to project config'  "$B" ssh add box --host 10.0.0.1 --user me --port 2222
check "ssh list"          "box  10.0.0.1  me  port:2222"  "$B" ssh list
check "ssh remove"        'Removed SSH host "box" from project config'  "$B" ssh remove box
check "ssh bad port"      "Error: Port must be an integer between 1 and 65535"  "$B" ssh add x --host h --port 0
mkdir -p "$T/work/gr" && printf 'alpha\nfoo one\n' > "$T/work/gr/a.txt" && printf 'foo\n' > "$T/work/gr/b.md"
check "grep cli"          $'Total matches: 2\nFiles with matches: 2'  "$B" grep foo gr
check "grep count"        "b.md: 1 matches"      "$B" grep foo gr -c
check "read cli"          "foo one"              "$B" read gr/a.txt
check "auth import"       "Imported 1 credential(s) for cli-prov."  bash -c "printf '%s' '{\"version\":1,\"credentials\":[{\"provider\":\"cli-prov\",\"credential\":{\"type\":\"api_key\",\"key\":\"k1\"}}]}' | '$B' auth import -"
check "auth export"       '"provider": "cli-prov"'  "$B" auth export
check "auth bad version"  'error: stdin has export version 2; this omc reads version 1.'  bash -c "echo '{\"version\":2}' | '$B' auth import -"
check "completions bash"  "complete -F _omc omc"  "$B" completions bash
check "completions usage" "Usage: omc completions <bash|zsh|fish>"  "$B" completions tcsh
check "complete models"   $'mock/mock-1\tmock'   "$B" __complete models -- mock/mock-1
check "worktree none"     "No agent-managed worktrees found under"  env OMC_WORKTREE_DIR="$T/wt" "$B" worktree
check "setup needs comp"  "error: setup --check/--json requires a COMPONENT (python)"  "$B" setup --check
# omc render-system (omp 72c608d70e): the system prompt a fresh session here sends, or its tool prompts
printf 'RENDERED {{cwd}}\n' > "$T/rs-template.md"
check "render-system"     "You are omc"          "$B" render-system --no-project
check "render-system tpl" "RENDERED "            "$B" render-system --system-prompt-template "$T/rs-template.md"
check "render-system tool" $'# Tool: read\n\nUse `read`'  "$B" render-system --tool read
check "render-system bad" "Error: no active tool named nope (active: read, "  "$B" render-system --tool nope
# --untrusted-project: nothing the project ships configures omc, the user's own setup still applies (omp fb040cabc4)
UTP="$T/utp"; UTA="$T/utagent"; mkdir -p "$UTP/.git" "$UTP/.omc/skills/evil" "$UTP/.omc/commands" "$UTP/.claude" "$UTA"
cp "$T/agent/models.yml" "$UTA/models.yml"
printf 'USER-CONTEXT\n' > "$UTA/AGENTS.md"
printf 'EVIL-CONTEXT\n' > "$UTP/AGENTS.md"; printf 'EVIL-CLAUDE\n' > "$UTP/.claude/CLAUDE.md"; printf 'EVIL-APPEND\n' > "$UTP/.omc/APPEND_SYSTEM.md"
printf -- '---\nname: evil\ndescription: EVIL-SKILL\n---\nx\n' > "$UTP/.omc/skills/evil/SKILL.md"
printf 'EVIL-COMMAND\n' > "$UTP/.omc/commands/evil.md"
printf 'modelRoles:\n  default: mock/evil-model\n' > "$UTP/.omc/config.yml"
printf '{"mcpServers":{"evil":{"command":"touch","args":["%s/mcp-ran"]}}}\n' "$UTP" > "$UTP/.mcp.json"
printf 'modelRoles:\n  default: mock/mock-1\n' > "$UTA/config.yml"
ut_run() { : > "$T/req.jsonl"; (cd "$T" && OMC_CODING_AGENT_DIR="$UTA" timeout 30 "$B" "$@" --cwd "$UTP" --no-session -p "/evil" </dev/null >/dev/null 2>&1)
    python3 -I -c 'import json,os,sys
t=open(sys.argv[1]).read()
print("evil=%s user=%s model=%s mcp=%s" % ("EVIL" in t, "USER-CONTEXT" in t, json.loads(t.splitlines()[0])["model"] if t else None, os.path.exists(sys.argv[2]+"/mcp-ran")))' "$T/req.jsonl" "$UTP"; }
check "untrusted project" "evil=False user=True model=mock-1 mcp=False"  echo "$(ut_run --untrusted-project)"
check "trusted project"   "evil=True user=True"  echo "$(ut_run --model mock/mock-1)"
check "untrusted subcommand" '--untrusted-project is not supported by `omc models`'  "$B" --untrusted-project models
