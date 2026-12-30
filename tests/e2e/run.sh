#!/usr/bin/env bash
# End-to-end tests: drive build/omc against a local mock OpenAI-compatible server.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
# OMC_BIN: `make test` passes this platform's binary (build/obj/<os>-<arch>/omc), because build/omc is shared with
# other machines building from the same checkout (a macOS make replaces it mid-run)
B="${OMC_BIN:-$ROOT/build/omc}"
T=$(mktemp -d "${TMPDIR:-/tmp}/omc-e2e.XXXXXX")
# $T is a repo root (a `.git` entry, as omp's findRepoRoot sees it) and the TMPDIR of everything below: project
# discovery walks ancestors up to the repo root (else to /), so without it a TMPDIR under the real home would reach
# its .claude/.agents skills and commands. Product behaviour is unchanged; only the harness bounds the walk.
mkdir "$T/.git"
export TMPDIR="$T"
# mocks listen on PORT and PORT + offsets up to 499 (thinking_probe.sh): the whole span stays below Linux's ephemeral
# range (32768+), where the suite's own client connections would hold a mock's port ("Address already in use")
PORT=$((20000 + RANDOM % 12000))
mkdir -p "$T/agent" "$T/work"
cat > "$T/agent/models.yml" <<YML
providers:
  mock:
    baseUrl: http://127.0.0.1:$PORT/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: mock-1
        contextWindow: 100000
        maxTokens: 4096
      - id: mock-2
        contextWindow: 100000
        maxTokens: 4096
      - id: mock-flaky
        contextWindow: 100000
        maxTokens: 4096
      - id: mock-think
        contextWindow: 100000
        maxTokens: 4096
        reasoning: true
        thinking:
          mode: effort
          efforts: [low, medium, high, xhigh]
YML
MOCK_LOG="$T/req.jsonl" python3 -I "$ROOT/tests/e2e/mock_openai.py" $PORT & MPID=$!
trap 'kill $(jobs -p) $MPID 2>/dev/null; rm -rf "$T"' EXIT
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break; sleep 0.1; done
# OMC_NO_UPDATE_CHECK: no interactive launch looks for a new omc release (tests/e2e/update.sh lifts it against a mock)
# PI_INTENT_TRACING=1: tools.intentTracing is off by default outside the TUI since omp 96078472c4; the checks below were
# written against tool calls that carry `i` (the "intent default" check runs without it)
# the suite may run under an agent's bash tool: its session identity must not reach the commands checked below (omp's
# `!` commands inherit PI_TOOL_CALL_ID, as omc's do)
unset PI_SESSION_ID PI_SESSION_FILE PI_TOOL_CALL_ID OMP_BASH_SESSION
# nor the terminal it runs in: in a Tern pane omc draws natively, and the ptys below are none. A test of one sets its own
unset TERM_PROGRAM TERM_PROGRAM_VERSION PI_TUI_NATIVE $(env | sed -n -e 's/^\(TERN_[A-Za-z0-9_]*\)=.*/\1/p' -e 's/^\(KITTY_[A-Za-z0-9_]*\)=.*/\1/p')
# the checks were written against hashline edits and reads; omp 19.7 made `@@:open` sloppy the default (f45b353eba), so
# the suite pins hashline and the checks of another mode set theirs (a config `edit.mode` check unsets the pin)
export PI_EDIT_VARIANT=hashline
export OMC_CODING_AGENT_DIR="$T/agent" MOCK_KEY=x OMC_NO_TITLE=1 OMC_NO_LOCAL_DISCOVERY=1 OMC_NO_UPDATE_CHECK=1 PI_INTENT_TRACING=1
# the Codex client version stays at the pin unless a check unsets this (its npm refresh would reach the registry)
export PI_AI_CODEX_CLIENT_VERSION=0.169.0
cd "$T/work"
fail=0
check() { # name expected-substring command...
    local name=$1 want=$2; shift 2
    local out; out=$(timeout "${CHECK_TIMEOUT:-30}" "$@" </dev/null 2>&1) # CHECK_TIMEOUT=<s> check ...: a driver running many cases
    if [[ "$out" == *"$want"* ]]; then echo "   ok  $name"; else echo "   FAIL $name: got: $out"; fail=1; fi
}
echo "== e2e"
check "bash tool"      "Tool said: hello-e2e"            "$B" --model mock/mock-1 -p "bash:echo hello-e2e"
# commands run for the model are the OOM killer's first pick, omc itself is not (omp e5a732ed9e)
[ "$(uname)" = Linux ] && check "oom score" "Tool said: 1000"  "$B" --model mock/mock-1 -p "bash:cat /proc/self/oom_score_adj"
check "write tool"     "Successfully wrote 14 bytes to a/b.txt" "$B" --model mock/mock-1 -p "write:a/b.txt:written by omc"
check "file content"   "written by omc"                  cat a/b.txt
# a result carries the time its own call finished, also when it waits for an earlier call of the batch to go out (omp agent-loop.ts emitToolResult)
check "result times"   "quick first"  python3 -I -c 'import json,subprocess,sys
o=subprocess.run([sys.argv[1],"--model","mock/mock-1","--no-session","--mode","json","-p","batch:"+json.dumps([["bash",{"command":"sleep 1"}],["bash",{"command":"echo quick"}]])],stdin=subprocess.DEVNULL,stdout=subprocess.PIPE).stdout
e=[json.loads(l) for l in o.splitlines()]
t={m["toolCallId"]:m["timestamp"] for m in (x.get("message",{}) for x in e if x.get("type")=="message_end") if m.get("role")=="toolResult"}
print("quick first" if t["call_1"]-t["call_2"]>500 else "times %s" % t)' "$B"
check "read hashline"  "1:written by omc"                "$B" --model mock/mock-1 -p "read:a/b.txt"
# omc's own closing paragraph: last in the main agent's system prompt, never in a subagent's; GPT answers are verbose unless configured
timeout 60 "$B" --model mock/mock-1 --no-session -p 'calls:[["task",{"context":"c","tasks":[{"task":"say:goal-sub"}]}],["wait",{}]]' </dev/null >/dev/null 2>&1
check "goal paragraph"  "main=last sub=absent"  python3 -I -c 'import json,sys
r=[json.loads(l) for l in open(sys.argv[1])]; r=[x.get("body",x) for x in r]; r=[q for q in r if q.get("messages")]
t=lambda c: c if isinstance(c,str) else "".join(p.get("text","") for p in c)
sy=lambda q: "\n".join(t(m["content"]) for m in q["messages"] if m["role"] in ("system","developer"))
users=lambda q: " ".join(t(m["content"]) for m in q["messages"] if m["role"]=="user")
end="This does not override approval rules for installs or destructive actions."
r=[q for q in r if "goal-sub" in users(q)]; main=[q for q in r if "calls:" in users(q)][-1]; sub=[q for q in r if "calls:" not in users(q)][-1]
print("main="+("last" if sy(main).rstrip().endswith(end) and "Treat my request as a goal, not a literal spec." in sy(main) else "missing"),"sub="+("present" if "Treat my request as a goal" in sy(sub) else "absent"))' "$T/req.jsonl"
# a print run's reply is read as plain text: no LaTeX/color line, no personality in the system prompt (omp e96464cc33)
check "print prompt"   "latex=False personality=False"  python3 -I -c 'import json,sys
r=[json.loads(l) for l in open(sys.argv[1])]; s=json.dumps(r[-1]["messages"][0])
print("latex=%s personality=%s" % ("Final chat MAY use LaTeX" in s, "Evidence-first terse engineer" in s))' "$T/req.jsonl"
# intent field: injected (required) into tool schemas, stripped before execution
check "intent schema"  '"i": {"type": "string", "description": "concise intent"}'  bash -c "python3 -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; t=[x for x in r if x.get(\"tools\")][-1][\"tools\"][0][\"function\"][\"parameters\"]; print(json.dumps(t[\"properties\"][\"i\"]) if \"i\" in t[\"required\"] else \"no i\")' '$T/req.jsonl' | sed 's/^/\"i\": /'"
# unset tools.intentTracing follows the host: off in print mode (omp 96078472c4)
check "intent default" "no i"  bash -c "env -u PI_INTENT_TRACING '$B' --model mock/mock-1 -p 'say:x' >/dev/null 2>&1 </dev/null; python3 -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; t=[x for x in r if x.get(\"tools\")][-1][\"tools\"][0][\"function\"][\"parameters\"]; print(\"has i\" if \"i\" in t[\"properties\"] else \"no i\")' '$T/req.jsonl'"
check "intent stripped" "Tool said: hi-intent"           "$B" --model mock/mock-1 -p 'call:bash:{"i":"Checking echo","command":"echo hi-intent"}'
# a leading `cd <dir> &&` always hoists into cwd; `cd <dir>;` only onto an existing directory (omp 6ad51806eb)
check "bash cd hoist"  "Tool said: Working directory does not exist: /nonexistent-omc-cd" "$B" --model mock/mock-1 -p 'call:bash:{"command":"cd /nonexistent-omc-cd && echo hi"}'
check "bash cd semi"   "after-cd"                         "$B" --model mock/mock-1 -p 'call:bash:{"command":"cd /nonexistent-omc-cd; echo after-cd"}'
check "bash cd root"   "Tool said: /"                     "$B" --model mock/mock-1 -p 'call:bash:{"command":"cd /; pwd"}'
# a call that leaves a cd or `set -e` behind says the next call resets them; each call starts with `set -e` off
# (omp cc3a18faa4)
check "bash reset notice" $'hi\n\n\n[next call: cwd \u2192 '"$PWD"', set -e off]'  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"echo hi; cd /; set -e"}'
check "bash reset errexit" $'x\n\n\n[next call: set -e off]'  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"set -e; echo x"}'
# the bash.patterns guidance shows only when an allow rule can spare a prompt (omp b1e010c4fa, 8fb21c5b3e); omc offers
# no per-clause && exception (bash.allowCompoundCommands is not implemented)
BASHDESC='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; t=[x for x in r if x.get("tools")][-1]["tools"]; d=[x["function"]["description"] for x in t if x["function"]["name"]=="bash"][0]; print("guide" if "allow rules auto-approve only one plain" in d else "none", "chain" if "Exception: a one-line" in d else "nochain")'
"$B" --model mock/mock-1 --no-session -p 'say:x' >/dev/null 2>&1 </dev/null
check "bash guide off" "none nochain"  python3 -I -c "$BASHDESC" "$T/req.jsonl"
printf 'tools:\n  approvalMode: always-ask\nbash:\n  allowCompoundCommands: true\n  patterns:\n    - match: "git status*"\n      approval: allow\n' > "$T/agent/config.yml"
"$B" --model mock/mock-1 --no-session -p 'say:x' >/dev/null 2>&1 </dev/null
check "bash guide on"  "guide nochain"  python3 -I -c "$BASHDESC" "$T/req.jsonl"
rm -f "$T/agent/config.yml"
# a positive tools.maxTimeout caps `timeout: 0` and is named in the schema (omp 1984760ff6, bb2d66db39)
printf 'tools:\n  maxTimeout: 60\n' > "$T/agent/config.yml"
check "bash max timeout" $'Tool said: ok\n\n\n[timeout clamped: 0s \u2192 60s]'  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"echo ok","timeout":0}'
check "bash max schema" "configured tools.maxTimeout: 60s (effective ceiling 60s)"  python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; print([t["function"]["parameters"]["properties"]["timeout"]["description"] for t in r[-1]["tools"] if t["function"]["name"]=="bash"][0])' "$T/req.jsonl"
rm -f "$T/agent/config.yml"
check "bash errexit off" 'Tool said: survived'  "$B" --model mock/mock-1 --no-session -p 'seq:[["bash",{"command":"set -e; echo x"}],["bash",{"command":"false; echo survived"}]]'
# a stray `\` after `<<EOF &&` is dropped with a notice when the result parses (omp 362e328e68); `| \` whose repair
# would not parse runs as written
check "heredoc cont" $'Tool said: fix(js): x\nafter\n\n\n[dropped stray `\\` after `<<EOF &&`]'  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"cat <<'"'"'EOF'"'"' && \\\nfix(js): x\nEOF\necho after"}'
HC_OUT=$(timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"cat <<EOF | \\\ncat\nhi\nEOF"}' </dev/null 2>&1)
[[ $HC_OUT == *"dropped stray"* ]] && HC_OUT="unexpected notice"
check "heredoc cont kept" "Tool said: hi"  echo "$HC_OUT"
# bash `notify` (omp ab21189ab7): matching output of a background job arrives as an async-notify follow-up and ends a
# blocked wait; a bad regex fails the call; cd targets the shell expands stay in the command (omp 25ba9cbe22). notify
# no longer backgrounds a call: a 2 s deadline promotes it after 1 s, before the match (omp c1bd7059c0)
NOTIFYQ='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; print("\n".join((m["content"] if isinstance(m["content"],str) else "".join(b.get("text","") for b in m["content"])) for m in r[-1]["messages"] if m["role"] in ("user","tool")))'
check "bash notify"    $'Wait interrupted by message.\n<system-notice>\nBackground job echo-start (echo start; sleep 1.5; echo ERROR one; sleep 1) is still running. Its output matched /ERROR/:\nERROR one\n</system-notice>'  bash -c "'$B' --model mock/mock-1 --no-session -p 'seq:[[\"bash\",{\"command\":\"echo start; sleep 1.5; echo ERROR one; sleep 1\",\"notify\":\"ERROR\",\"timeout\":2}],[\"wait\",{}]]' >/dev/null 2>&1 </dev/null; python3 -I -c '$NOTIFYQ' '$T/req.jsonl'"
# a service whose ready.port another process already listens on is refused before it starts (omp 04833e5623)
BUSYP=$((PORT + 23))
python3 -I -c 'import socket,sys,time; s=socket.socket(); s.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1); s.bind(("127.0.0.1",int(sys.argv[1]))); s.listen(); time.sleep(15)' $BUSYP & BUSYPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$BUSYP) 2>/dev/null && break; sleep 0.1; done
check "service busy port" "Tool said: Port $BUSYP already accepts connections on 127.0.0.1 before busysvc started; another process holds it, so ready.port cannot tell when busysvc is ready. Stop that process or use another port."  "$B" --model mock/mock-1 --no-session -p "call:bash:{\"command\":\"sleep 5\",\"name\":\"busysvc\",\"ready\":{\"port\":$BUSYP}}"
kill $BUSYPID 2>/dev/null; wait $BUSYPID 2>/dev/null
check "bash notify bad" "Invalid notify regex: "  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"true","notify":"(unclosed"}'
check "bash cd glob"   "Tool said: /"  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"cd /* 2>/dev/null; cd /; pwd"}'
# tool commands: discoverable tools run as bash commands (`<tool> --help`, `<tool> args`, `-j` JSON), recorded on the
# bash result as details.toolCommands; doc topics are help://<tool>/<topic> (omp de21c0ac45)
tc() { python3 -I -c 'import json,shlex,sys; print("call:bash:"+json.dumps({"command": sys.argv[1]+" -j "+shlex.quote(sys.argv[2])}))' "$1" "$2"; }
check "tc help"        $'Usage:\n  debug <action> [OPTIONS] [@FILE] [-]'  "$B" --model mock/mock-1 -p "bash:debug --help"
check "tc dispatch"    'Invalid arguments for lsp: Validation failed for tool "lsp":'  "$B" --model mock/mock-1 -p "$(tc lsp '{"action":"bogus"}')"
check "tc usage"       $'lsp: invalid value for `bogus`; expected an enum member\nlsp: run `lsp --help`'  "$B" --model mock/mock-1 -p "bash:lsp bogus"
# after a `cd` a tool command refuses a path argument that would resolve against the session directory (omp 9b5ae70e0f)
check "tc shell cwd"   'lsp: `--file (omitted)` would resolve against the session directory `'"$PWD"'`, not the shell'"'"'s `'"$PWD"'/tcsub`; pass an absolute path or cd back first'  "$B" --model mock/mock-1 -p "bash:mkdir -p tcsub && cd tcsub && lsp status"
# lsp rename_file: a bare new name stays beside the source; a rename no server rewrites imports for says so (omp 290d787845)
mkdir -p rnf && echo x > rnf/old.txt
check "lsp rename bare" $'Tool said: Renamed rnf/old.txt \u2192 rnf/new.txt; imports NOT rewritten: no language server handles these files'  "$B" --model mock/mock-1 -p "$(tc lsp '{"action":"rename_file","file":"rnf/old.txt","new_name":"new.txt"}')"
rm -rf rnf
# the final entry is moved, not followed: a dangling symlink moves as the link (omp c8471758f9)
mkdir -p rnl && ln -s missing-target rnl/dangling.txt
check "lsp rename dangling" $'Tool said: Renamed rnl/dangling.txt \u2192 rnl/moved.txt'  "$B" --model mock/mock-1 -p "$(tc lsp '{"action":"rename_file","file":"rnl/dangling.txt","new_name":"moved.txt"}')"
check "lsp rename dangling moved" "missing-target"  readlink rnl/moved.txt
rm -rf rnl
# no server for a file says why: none claims the type, or a claiming one lacks its root marker / binary (omp 290d787845)
echo x > nols.zzz; echo 'package main' > nols.go
check "lsp no server"  'Tool said: ✗ nols.zzz: No language server handles .zzz files'  "$B" --model mock/mock-1 -p "$(tc lsp '{"action":"diagnostics","file":"nols.zzz"}')"
check "lsp no marker"  $'Tool said: No language server for .go:\n  gopls: no go.mod, go.work, go.sum in the file\'s directory or its parents'  "$B" --model mock/mock-1 -p "$(tc lsp '{"action":"hover","file":"nols.go","line":1}')"
rm -f nols.zzz nols.go
check "tc pipeline"    $'No active debug session.\nok'  "$B" --model mock/mock-1 -p "bash:echo x | debug sessions && echo ok"
check "tc report"      "Noted, thanks!"                   "$B" --model mock/mock-1 -p 'bash:report_issue "read: wrong output"'
# a recorded report has identifiers redacted: local:// names, credentials, emails, UUIDs, non-loopback IPs (omp bf253fe9a6)
check "tc report redacts"  '"report": "local://*** at <email> from <ip> and 127.0.0.1 for <uuid>"'  bash -c "PI_AUTO_QA_PUSH=1 '$B' --model mock/mock-1 -p 'bash:report_issue \"read: local://3.log at a@b.io from 10.0.0.9 and 127.0.0.1 for 123e4567-e89b-12d3-a456-426614174000\"' >/dev/null 2>&1 </dev/null; tail -1 '$T/agent/autoqa.jsonl' | python3 -c 'import json,sys; print(json.dumps({\"report\": json.loads(sys.stdin.read())[\"report\"]}))'"
# a direct call by a mounted command's exact name still runs it (sdk.ts resolveToolCommandTool)
check "tc direct call" "Tool said: No active debug session."  "$B" --model mock/mock-1 -p 'call:debug:{"action":"sessions"}'
check "tc records"     '"toolCommands":[{"tool":"debug","mode":"help","exitCode":0},{"tool":"debug","mode":"execute","exitCode":0,"args":{"action":"sessions"},"tier":"read","inner":{"action":"sessions","success":true}}]'  "$B" --model mock/mock-1 --mode json -p "bash:debug --help >/dev/null; debug sessions"
# every live frame of the bash card carries the dispatches so far (bash.ts withReplies), so the nested card shows mid-run
check "tc live frame"  'live debug' bash -c '"$0" --model mock/mock-1 --mode json -p "bash:debug sessions; sleep 0.3" </dev/null 2>/dev/null | python3 -I -c "
import json,sys
for l in sys.stdin:
    try: e=json.loads(l)
    except Exception: continue
    d=((e.get(\"partialResult\") or {}).get(\"details\") or {}) if e.get(\"type\")==\"tool_execution_update\" else {}
    if d.get(\"toolCommands\"): print(\"live\", d[\"toolCommands\"][0][\"tool\"]); break"' "$B"
check "help topics"    $'Tool said: help://read/sources\nhelp://read/urls'  "$B" --model mock/mock-1 -p "read:help://read"
check "help unknown"   "Unknown topic 'nope' for read. Available: sources, urls."  "$B" --model mock/mock-1 -p "read:help://read/nope"
check "glob tool"      $'Tool said: # a/\nb.txt'          "$B" --model mock/mock-1 -p "glob:**/*.txt"
check "grep tool"      "*1:written by omc"               "$B" --model mock/mock-1 -p "grep:written"
# grep / glob result text as omp words it (grouped path tree, errors, empty results)
check "grep grouped"   $'Tool said: # a/\n## b.txt#'      "$B" --model mock/mock-1 -p "grep:written"
# mr:// (WP-27): GitLab MR diffs through a fake glab (tests/e2e/bin-glab)
GLP="$ROOT/tests/e2e/bin-glab:$PATH"
check "mr listing"     $'Tool said: # Merge Request Diff: gitlab.example.com/grp/sub/proj!7 (2 files)\n\n1. src/app.c  +1 -0  [modified]\n   mr://gitlab.example.com/grp/sub/proj/7/diff/1' env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://7/diff"
check "mr slice"       $'Tool said: diff --git a/docs/old.md b/docs/new.md\nsimilarity index 90%' env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://gitlab.example.com/grp/sub/proj/7/diff/2"
check "mr range"       "mr://gitlab.example.com/grp/sub/proj/7/diff/5 is out of range; MR has 2 files." env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://7/diff/5"
check "mr auth"        'GitLab CLI is not authenticated for gitlab.example.com. Run `glab auth login --hostname gitlab.example.com`.' env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://9/diff"
# an expired or revoked glab OAuth grant gets the same host-specific login guidance (omp f3fa62f334)
check "mr oauth grant" 'GitLab CLI is not authenticated for gitlab.example.com. Run `glab auth login --hostname gitlab.example.com`.' env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://10/diff"
check "mr overview"    $'Tool said: # Merge Request !7: Add init\n\nState: opened\nBranch: feature/x \u2192 main' env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://7"
check "mr list"        $'# Merge Requests in gitlab.example.com/grp/sub/proj (opened, up to 30)\n\n- [opened] !7  feature/x \u2192 main  Alice (@alice)  2026-11-02T09:00:00Z\n    Add init  labels: feature, p2\n    mr://gitlab.example.com/grp/sub/proj/7' env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://"
check "mr invalid"     "Invalid mr:// URL. Expected mr://, mr://<iid>, mr://<iid>/diff, mr://<host>/<group>/<project>, or" env PATH="$GLP" "$B" --model mock/mock-1 -p "read:mr://bad"
# attachment:// (WP-27): the image file behind the prompt's Image #N
check "attachment none" "Available attachment URIs: none. Use one of the listed attachment URIs"  "$B" --model mock/mock-1 -p "read:attachment://1"
mkdir -p "$T/agent-img" && sed 's/^\(      - id: mock-1\)$/\1\n        input: [text, image]/' "$T/agent/models.yml" > "$T/agent-img/models.yml"
python3 -c 'import base64,sys; open(sys.argv[1],"wb").write(base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAQAAAADCAIAAAA7ljmRAAAAEElEQVR4nGP4z8AARww4OQD1MQv1NXv7ggAAAABJRU5ErkJggg=="))' "$T/work/red.png"
env OMC_CODING_AGENT_DIR="$T/agent-img" "$B" --model mock/mock-1 -p "attach:read:attachment://1" @red.png >/dev/null 2>&1 </dev/null
check "attachment read" "Read image file [image/"  python3 -I -c 'import json,sys; r=[x for x in map(json.loads, open(sys.argv[1])) if any(m.get("role") == "tool" for m in x.get("messages", []))][-1]; print([m["content"] for m in r["messages"] if m.get("role") == "tool"][-1])' "$T/req.jsonl"
check "attachment list" "Available attachment URIs: attachment://1."  env OMC_CODING_AGENT_DIR="$T/agent-img" "$B" --model mock/mock-1 -p "attach:read:attachment://3" @red.png
# read `<image>?q=` (omp utils/image-question.ts): a vision model answers about the image; mock-2 reads images here
mkdir -p "$T/agent-vq" && sed 's/^\(      - id: mock-2\)$/\1\n        input: [text, image]/' "$T/agent/models.yml" > "$T/agent-vq/models.yml"
printf 'images:\n  questionRouting: active\n' > "$T/vq-active.yml"; printf 'images:\n  questionTimeoutMs: 1000\n' > "$T/vq-timeout.yml"; printf 'images:\n  blockImages: true\n' > "$T/vq-block.yml"
check "image question"  "Tool said: vision says: what color (1 image data:image/"  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session -p "read:red.png?q=what+color"
check "image question hint" 'To analyze the image, read `red.png?q=<question>`'  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session -p "read:red.png"
check "image question active"  "Active model mock/mock-1 does not support image input, and images.questionRouting=active keeps image questions on the active model."  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session --config "$T/vq-active.yml" -p "read:red.png?q=what"
check "image question none"  "Resolved model mock/mock-1 does not support image input. Configure a vision-capable model for modelRoles.vision."  "$B" --model mock/mock-1 --no-session -p "read:red.png?q=what"
check "image question text"  "The ?q= selector only supports images (raster files, .svg:img, file-backed image URLs, PDF page screenshots)."  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session -p "read:a/b.txt?q=what"
check "image question timeout"  "Image question timed out after 1s. Increase images.questionTimeoutMs (currently 1000ms; 0 disables) or check the vision model provider."  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session --config "$T/vq-timeout.yml" -p "read:red.png?q=SLOWVISION"
check "image question empty"  "Vision model returned no text output."  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session -p "read:red.png?q=EMPTYVISION"
check "image question blocked"  "Image submission is disabled by settings (images.blockImages=true). Disable it to ask about images."  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session --config "$T/vq-block.yml" -p "read:red.png?q=what"
# (a text-only prompt with an attached image carries a placeholder after the scripted path, so only the start is checked)
check "image question attachment"  "Tool said: vision says: what color"  env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 --no-session -p "attach:read:attachment://1?q=what+color" @red.png
env OMC_CODING_AGENT_DIR="$T/agent-vq" "$B" --model mock/mock-1 -p "read:red.png?q=journal+me" >/dev/null 2>&1 </dev/null
check "image question usage"  '"purpose":"image-question"'  bash -c "grep -rh 'journal me' '$T/agent-vq/sessions' | grep -o '\"purpose\":\"image-question\"' | head -1"
# an input modality the catalog cannot express is dropped with a warning instead of failing models.yml (omp 69dbcc599f)
mkdir -p "$T/agent-vid" && sed 's/^\(      - id: mock-1\)$/\1\n        input: [text, video]/' "$T/agent/models.yml" > "$T/agent-vid/models.yml"
check "models.yml modality" "Warning: $T/agent-vid/models.yml: provider \"mock\", model \"mock-1\": input modality \"video\" is not supported yet (allowed: text, image) — ignoring"  env OMC_CODING_AGENT_DIR="$T/agent-vid" "$B" --model mock/mock-1 -p "say:modality ok"
rm -f "$T/work/red.png"
check "grep file"      $'[a/b.txt#'                      "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"written","path":"a/b.txt:1-5"}'
check "grep no match"  "Tool said: No matches found"     "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"zzq_none"}'
check "grep missing"   "Path not found: nope/x"          "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"x","path":"nope/x"}'
# an unknown tool name names the tool its tail matches (agent-loop.ts formatToolNotFoundMessage)
check "tool suggest one"  "Tool ast_grep not found. Did you mean grep?"  "$B" --model mock/mock-1 --no-session -p 'call:ast_grep:{"pat":"x"}'
check "tool suggest none" "Tool zzz_nope not found"  "$B" --model mock/mock-1 --no-session -p 'call:zzz_nope:{}'
check "tool suggest mcp"  "Tool mcp__srv__read not found. Did you mean read?"  "$B" --model mock/mock-1 --no-session -p 'call:mcp__srv__read:{}'
check "grep partial"   "Skipped missing paths: nope"     "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"written","path":"a;nope"}'
# a missing part of a `;` list stays whole: `notes/ wanted.md` is not searched as `notes/` + `wanted.md` (omp 09c6c3fb10)
mkdir -p gl/notes && echo "GLMARK one" > gl/one.md && echo "GLMARK root" > gl/wanted.md && echo "GLMARK notes" > gl/notes/wanted.md
check "grep list whole" 'Tool said: [one.md#H]|*1:GLMARK one||Skipped missing paths: notes/ wanted.md'  bash -c "cd gl && '$B' --model mock/mock-1 --no-session -p 'call:grep:{\"pattern\":\"GLMARK\",\"path\":\"one.md;notes/ wanted.md\"}' </dev/null | tr '\n' '|' | sed -E 's/#[0-9A-F]{4}/#H/'"
rm -rf gl
# grep v18.22: 10 matches per file across several files, cross-line rows numbered, binary files named only when they
# match (a named one is searched as text), match lines only by default (omp 53058a755c, 1b7b9a6860, 390d9cd437)
mkdir -p gq; for i in $(seq 1 12); do echo "gqx $i"; done > gq/many.txt; printf 'gqa\ngqb\nctx\n' > gq/x.txt; printf 'gqx\0bin\n' > gq/d.bin
check "grep per-file cap" $'*10:gqx 10\n## x.txt#'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"gqx|gqa","path":"gq"}'
check "grep cap notice" "More than 10 matches in gq/many.txt; grep keeps the first 10 per file when searching several. Search one file alone for up to 50."  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"gqx","path":"gq"}'
check "grep binary note" 'Binary files also match (name one as `path` to search it as text): gq/d.bin'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"gqx","path":"gq"}'
check "grep binary only" $'Tool said: No matches in text files\nBinary files also match'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"bin$","path":"gq"}'
check "grep named binary" '*1:gqxbin'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"bin","path":"gq/d.bin"}'
check "grep cross-line"  $'*1:gqa\n 2:gqb'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"gqa\\ngqb","path":"gq/x.txt"}'
check "grep url;path list" $'## x.txt#'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"gqa","path":"local://nope.md;gq"}'
# a gitignore-respecting directory search that found nothing names a gitignored match (omp 1d9d5d1d46)
mkdir -p gig/gen && (cd gig && git init -q . 2>/dev/null; echo "gen/" > .gitignore; echo zqxtoken > gen/x.txt; echo other > y.txt)
check "grep gitignored" $'Tool said: No matches found\nGitignored files match (e.g. gig/gen/x.txt); pass `gitignore: false` to search them.'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"zqxtoken","path":"gig"}'
rm -rf gig
check "glob none"      "No files found matching pattern" "$B" --model mock/mock-1 -p 'call:glob:{"path":"*.zzq"}'
# a bare glob part splits off a spaced entry only when it opens with a glob token (omp a4029b20d9)
mkdir -p gsp && : > "gsp/a deep research b.md" && : > gsp/x.ts
check "glob spaced name" 'a deep research b.md'  "$B" --model mock/mock-1 -p 'call:glob:{"path":"gsp/*deep research*.md"}'
check "glob bare globs split" 'x.ts'  bash -c "cd gsp && '$B' --model mock/mock-1 -p 'call:glob:{\"path\":\"*.ts *.md\"}' </dev/null"
# `!glob` entries exclude files and folders below the searched paths; an anchored one is rebased per root (omp f8f88c9518)
mkdir -p gex/src/gen gex/gen && touch gex/src/a.ts gex/src/a.test.ts gex/src/gen/b.ts gex/gen/c.ts
check "glob exclusions" $'Tool said: # src/\na.ts'  bash -c "cd gex && '$B' --model mock/mock-1 -p 'call:glob:{\"path\":\"**/*.ts;!*.test.ts;!gen\"}' </dev/null"
check "glob anchored exclusion" $'Tool said: # src/\na.test.ts\na.ts\n## gen/\nb.ts'  bash -c "cd gex && '$B' --model mock/mock-1 -p 'call:glob:{\"path\":\"**/*.ts;!./gen\"}' </dev/null"
check "glob only exclusions" $'Tool said: # gen/\nc.ts'  bash -c "cd gex && '$B' --model mock/mock-1 -p 'call:glob:{\"path\":\"!src\"}' </dev/null"
check "grep anchored exclusion" "No matches found"  bash -c "cd gex && echo hit > src/gen/b.ts && '$B' --model mock/mock-1 -p 'call:grep:{\"pattern\":\"hit\",\"path\":\"src;!./src/gen\"}' </dev/null"
rm -rf gsp
# the schema bounds limit to 1-200 (omp 1d9d5d1d46: no silent clamp); glob validates its own arguments: a `pattern` is
# scoped under `path`, other unknown keys are refused, a list of missing paths names each
# an edit in a sibling worktree of the session's repository names it (omp 4fa2df9495, 9d5fcdebb3)
mkdir -p "$T/wtr" && (cd "$T/wtr" && git init -q -b main . && git config user.email a@b && git config user.name a && echo one > f.txt && git add f.txt && git commit -qm i && git worktree add -q -b feat ../wtr2 2>/dev/null)
printf 'edit:\n  mode: replace\n' > "$T/agent/config.yml"
check "edit worktree note" $'\n'"Edited worktree: feat (session: main)"  bash -c "cd '$T/wtr' && env -u PI_EDIT_VARIANT '$B' --model mock/mock-1 --no-session --mode json -p 'call:edit:{\"path\":\"../wtr2/f.txt\",\"old_string\":\"one\",\"new_string\":\"two\"}' </dev/null | python3 -I -c 'import json,sys
for l in sys.stdin:
    e=json.loads(l)
    if e.get(\"type\")==\"tool_execution_end\": print(\"\\n\".join(c.get(\"text\",\"\") for c in e[\"result\"][\"content\"]))'"
check "edit same checkout" "no note"  bash -c "cd '$T/wtr' && env -u PI_EDIT_VARIANT '$B' --model mock/mock-1 --no-session --mode json -p 'call:edit:{\"path\":\"f.txt\",\"old_string\":\"one\",\"new_string\":\"two\"}' </dev/null | grep -q 'Edited worktree' && echo note || echo no note"
# plain-display ranged reads join their ranges with a `…` row and add no off-window block lines (omp b9cb7b16eb);
# readLineNumbers rows outside hashline mode are `N|text` (formatSingleLine)
printf 'function outer() {\n  const a = 1;\n  const b = 2;\n  const c = 3;\n  return a;\n}\n' > blk.js
check "read plain ranges" $'const a = 1;\n…\n  return a;\n}'  env -u PI_EDIT_VARIANT "$B" --model mock/mock-1 --no-session -p 'read:blk.js:2-2,5-6'
printf 'edit:\n  mode: replace\nreadLineNumbers: true\n' > "$T/agent/config.yml"
check "read numbered rows" $'Tool said: 2|  const a = 1;\n…\n5|  return a;'  env -u PI_EDIT_VARIANT "$B" --model mock/mock-1 --no-session -p 'read:blk.js:2-2,5-5'
rm -f blk.js
# a blank glob pattern keeps the search path (omp 41a8470214)
mkdir -p gblank && touch gblank/q.txt
check "glob blank pattern" $'Tool said: # gblank/\nq.txt'  "$B" --model mock/mock-1 --no-session -p 'call:glob:{"path":"gblank","pattern":" ; "}'
rm -rf gblank
rm -f "$T/agent/config.yml"
# URL reads keep cookies across redirects and follow refresh redirects (omp 791261a9b9's reader)
PPORT=$((PORT + 7)); python3 -I "$ROOT/tests/e2e/mock_pages.py" $PPORT & PPID_=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$PPORT) 2>/dev/null && break; sleep 0.1; done
check "url cookies"    "cookie ok"   "$B" --model mock/mock-1 --no-session -p "read:http://127.0.0.1:$PPORT/redir"
check "url meta refresh" "final page" "$B" --model mock/mock-1 --no-session -p "read:http://127.0.0.1:$PPORT/meta"
check "url refresh header" "final page" "$B" --model mock/mock-1 --no-session -p "read:http://127.0.0.1:$PPORT/header"
check "url refresh loop" "looping"   "$B" --model mock/mock-1 --no-session -p "read:http://127.0.0.1:$PPORT/loop"
# a delayed refresh is followed only within the host: elsewhere it is a page shown before it moves on (omp fa18e012c4)
check "url delayed away" "download page" "$B" --model mock/mock-1 --no-session -p "read:http://127.0.0.1:$PPORT/delayed-away"
check "url delayed here" "final page" "$B" --model mock/mock-1 --no-session -p "read:http://127.0.0.1:$PPORT/delayed-here"
check "url agent ladder" "agents curl/8.0,TextBot,Mozilla/5.0" "$B" --model mock/mock-1 --no-session -p "read:http://127.0.0.1:$PPORT/picky"
kill $PPID_ 2>/dev/null
# a limit above 200 is clamped, and the clamp rides on the result-limit notice once the cap is reached (omp 55133239fe,
# 1439af228e); filesystem-root scopes are refused, a bare `/` stays the workspace (omp de3ae67ff8)
mkdir -p glc && for i in $(seq 1 205); do : > glc/f$i.txt; done
check "glob limit"     "[200 results limit reached (limit=500 clamped to the max of 200)]" "$B" --model mock/mock-1 -p 'call:glob:{"path":"glc","limit":500}'
check "glob limit under" "Tool said: # a/"$'\n'"b.txt" "$B" --model mock/mock-1 -p 'call:glob:{"path":"a","limit":500}'
rm -rf glc
check "glob root"      'Tool said: Refusing to search the filesystem root `/`. You most likely did not mean this. Never search a full disk: walking every file on the machine can take hours to days.'$'\n''Search the directory you actually need instead: the workspace (omit `path` or pass `.`), the project root, or a specific subdirectory.'$'\n''Only when the user explicitly asked for a whole-disk search, run it in bash.'  "$B" --model mock/mock-1 -p 'call:glob:{"path":"/usr/.."}'
check "grep root"      'Tool said: Refusing to search the filesystem root `/`.'  "$B" --model mock/mock-1 -p 'call:grep:{"pattern":"x","path":"/etc/.."}'
check "glob bare root" "b.txt"  "$B" --model mock/mock-1 -p 'call:glob:{"path":"/"}'
check "glob pattern"   $'Tool said: # a/\nb.txt'  "$B" --model mock/mock-1 -p 'call:glob:{"path":"a","pattern":"*.txt"}'
check "glob unknown"   'Tool said: glob has no `bogus` argument; put the glob in `path`'  "$B" --model mock/mock-1 -p 'call:glob:{"path":"a","bogus":1}'
check "glob missing"   $'Tool said: None of the 2 paths exist:\n- nope/*.ts\n- also/*.ts'  "$B" --model mock/mock-1 -p 'call:glob:{"path":"nope/*.ts;also/*.ts"}'
check "plain answer"   "plain answer"                    "$B" --model mock/mock-1 -p "hi"
check "continue"       "plain answer"                    "$B" --model mock/mock-1 -c -p "again"
check "json mode"      '"type":"agent_end"'              "$B" --model mock/mock-1 --mode json -p "bash:echo j"
# U+0085/U+2028/U+2029 in tool output are escaped, so line readers (Python splitlines) keep each event whole (omp a887bf01e9)
check "json line breakers" "lines ok"  bash -c "'$B' --model mock/mock-1 --no-session --mode json -p \"bash:printf 'a\\\\342\\\\200\\\\250b\\\\342\\\\200\\\\251c'\" </dev/null | python3 -I -c 'import json,sys
t = sys.stdin.read()
ok = all(json.loads(l) is not None for l in t.splitlines() if l) and \"\\\\u2028b\\\\u2029c\" in t
print(\"lines ok\" if ok else t[-400:])'"
check "rpc mode"       '"status":"completed"'            bash -c "printf '%s\n' '{\"id\":\"1\",\"type\":\"prompt\",\"message\":\"bash:echo r\"}' | (cat; sleep 2) | '$B' --model mock/mock-1 --mode rpc"
check "sessions list"  "msgs"                            "$B" sessions
check "no-session"     "plain answer"                    "$B" --model mock/mock-1 --no-session -p "x"
# a session dir omc cannot write: omp's persistence failure line, then the durability line at shutdown (exit 1)
if [ "$(id -u)" != 0 ]; then
    mkdir -p "$T/rosess" && chmod 555 "$T/rosess"
    check "session ro"     "Session persistence failed: EACCES: permission denied, open '" "$B" --model mock/mock-1 --session-dir "$T/rosess" -p "say:hi"
    check "session ro end" "Session persistence is still failing at shutdown: EACCES" bash -c "'$B' --model mock/mock-1 --session-dir '$T/rosess' -p 'say:hi'; echo rc=\$?"
    check "session ro rc"  "rc=1" bash -c "'$B' --model mock/mock-1 --session-dir '$T/rosess' -p 'say:hi' 2>/dev/null; echo rc=\$?"
fi
# a provider behind a self-signed certificate: omp's network-cause sentence with Bun's error code
if command -v openssl >/dev/null 2>&1; then
    TLS_PORT=$((PORT + 101)) TLS_DIR="$T/tlsagent"
    mkdir -p "$TLS_DIR"
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TLS_DIR/k.pem" -out "$TLS_DIR/c.pem" -days 2 -subj /CN=localhost >/dev/null 2>&1
    openssl s_server -accept $TLS_PORT -cert "$TLS_DIR/c.pem" -key "$TLS_DIR/k.pem" -www -quiet >/dev/null 2>&1 & TLS_PID=$!
    printf 'providers:\n  mock:\n    baseUrl: https://127.0.0.1:%s/v1\n    apiKey: MOCK_KEY\n    api: openai-completions\n    models:\n      - id: mock-1\n' $TLS_PORT > "$TLS_DIR/models.yml"
    printf 'retry:\n  enabled: false\n' > "$TLS_DIR/config.yml"
    for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$TLS_PORT) 2>/dev/null && break; sleep 0.1; done
    # (the transport retries a TLS failure like omp: ~32 s in both, past check's 30 s limit)
    tls_out=$(OMC_CODING_AGENT_DIR="$TLS_DIR" timeout 120 "$B" --model mock/mock-1 --no-session -p "hi" </dev/null 2>&1)
    if [[ "$tls_out" == *"TLS certificate verification failed for 127.0.0.1:$TLS_PORT (DEPTH_ZERO_SELF_SIGNED_CERT). If you're behind"* ]]; then
        echo "   ok  tls self-signed"
    else
        echo "   FAIL tls self-signed: got: $tls_out"
        fail=1
    fi
    kill $TLS_PID 2>/dev/null
fi
# hashline edit: read to get the tag, then replace line 1 and append after it
printf 'alpha\nbeta\ngamma\n' > e.txt
TAG=$(timeout 30 "$B" --model mock/mock-1 -p "read:e.txt" </dev/null | grep -o 'e.txt#[0-9A-F]*' | head -1 | cut -d'#' -f2)
check "edit apply"     "[e.txt#"  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]\nPUT 2.=2:\n+BETA\nPUT >3:\n+delta"
check "edit result"    $'alpha\nBETA\ngamma\ndelta'  cat e.txt
check "edit stale tag" "is not from this session."  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]\nPUT 1.=1:\n+x"
# hashline engine messages (omp pi-edit wording): no-op, header-only, parse errors, unseen-line reveal, blocks
TAG=$(timeout 30 "$B" --model mock/mock-1 -p "read:e.txt" </dev/null | grep -o 'e.txt#[0-9A-F]*' | head -1 | cut -d'#' -f2)
check "edit no-op"     "parsed and applied cleanly, but produced no change"  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]\nPUT 1.=1:\n+alpha"
check "edit hdr only"  "no ops follow the header; put them under this file's current tag, #$TAG."  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]"
check "edit no header" 'input must begin with "[PATH#HASH]" on the first non-blank line'  "$B" --model mock/mock-1 -p "edit:PUT 1.=1:\n+x"
check "edit bare row"  'line 1: payload line has no preceding hunk header. Use `PUT N.=M:`'  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]\nfoo"
# a header-shaped row that does not parse fails whole; a repeated `[path]` header ends the previous hunk, so its bare
# rows are not that hunk's body (omp 319ad7812e, f32206740d)
check "edit bad op"    'line 1: "PUT 2.= junk:" is not a valid op or file header; nothing was applied.'  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]\nPUT 2.= junk:\n+x"
check "edit repeat hdr" 'line 3: payload line has no preceding hunk header.'  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]\nPUT 1.=1:\n+one\n[e.txt#$TAG]\ny"
check "edit range"     "Line 9 does not exist (file has 5 lines)"  "$B" --model mock/mock-1 -p "edit:[e.txt#$TAG]\nPUT 9.=9:\n+x"
seq 1 30 > big.txt
BTAG=$(timeout 30 "$B" --model mock/mock-1 -p "read:big.txt" </dev/null | grep -o 'big.txt#[0-9A-F]*' | head -1 | cut -d'#' -f2)
check "edit unseen"    "This edit anchors to lines 20 of big.txt that [big.txt#$BTAG] never displayed"  "$B" --model mock/mock-1 --mode json -p "calls:[[\"read\",{\"path\":\"big.txt:1-3\"}],[\"edit\",{\"input\":\"[big.txt#$BTAG]\\nPUT 20.=20:\\n+X\"}]]"
printf 'int f(void) {\n    return 1;\n}\n' > blk.c
CTAG=$(timeout 30 "$B" --model mock/mock-1 -p "read:blk.c" </dev/null | grep -o 'blk.c#[0-9A-F]*' | head -1 | cut -d'#' -f2)
check "edit block"     "PUT 1*: → resolved lines 1-3 (3 lines)"  "$B" --model mock/mock-1 -p "edit:[blk.c#$CTAG]\nPUT 1*:\n+int f(void) { return 2; }"
# a cell added to an nbformat 4.5 notebook gets a fresh UUID id; existing ids stay (omp 225e5c6249, b0d8da6569)
printf '{"cells":[{"id":"a","cell_type":"markdown","metadata":{"k":1e-23},"source":["hi"]}],"metadata":{},"nbformat":4,"nbformat_minor":5}' > nbid.ipynb
NTAG=$(timeout 30 "$B" --model mock/mock-1 -p "edit:[nbid.ipynb#0000]\nPUT 2.=2:\n+hi" </dev/null | grep -o 'hashes to #[0-9A-F]*' | head -1 | cut -d'#' -f2)
timeout 30 "$B" --model mock/mock-1 -p "edit:[nbid.ipynb#$NTAG]\nPUT >2:\n+# %% [markdown]\n+new" </dev/null >/dev/null 2>&1
check "edit notebook id"  "a 32 1e-23"  python3 -I -c 'import json,re,sys; t=open(sys.argv[1]).read(); c=json.loads(t)["cells"]; print(c[0]["id"], len(c[1]["id"]) if re.fullmatch("[0-9a-f]{32}", c[1].get("id","")) else c, re.search(r"1e-23", t).group(0))' nbid.ipynb
printf 'a\r\nb\r\n' > crlf.txt
check "write crlf"     "Note: kept the replaced file's CRLF line endings."  "$B" --model mock/mock-1 -p 'call:write:{"path":"crlf.txt","content":"x\ny\n"}'
# foreign read range arguments become inline selectors, or are refused naming the selector (omp b0c37c2531)
seq 1 40 | sed 's/^/line /' > ranged.txt
check "read range args"   "line 20 line 21"  bash -c "'$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"ranged.txt:raw\",\"offset\":20,\"limit\":2}' </dev/null | tr '\n' ' '"
check "read range refusal" "read takes no \`limit\` argument. Put the line range in path instead: ranged.txt:raw:A-B"  "$B" --model mock/mock-1 --no-session -p 'call:read:{"path":"ranged.txt:raw","limit":"all"}'
# help:// docs take line selectors (omp c51e68b454, de21c0ac45)
check "help doc range"  "more lines in resource. Use :6- to continue]"  "$B" --model mock/mock-1 --no-session -p 'call:read:{"path":"help://read/sources:1-2"}'
# git:// and session:// internal URLs (omp 82fa4b5298)
mkdir -p "$T/gitrepo" && (cd "$T/gitrepo" && git init -q -b main . && git -c user.email=t@t -c user.name=t commit -q --allow-empty -m "first commit" && git tag v1) >/dev/null 2>&1
check "git:// overview" "## Tags (1)"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://\"}'"
check "git://commit"    ": first commit"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://commit/HEAD\"}'"
# git://show/<rev>:<path>, status, log and ranges (omp de03322b35, 43e6c3ba1e)
(cd "$T/gitrepo" && printf 'one\ntwo\n' > s.txt && git add s.txt && git -c user.email=t@t -c user.name=t commit -q -m "add s" && printf 'one\nTWO\n' > s.txt) >/dev/null 2>&1
check "git://show file"  "one two"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://show/HEAD:s.txt\"}' </dev/null | tr '\n' ' '"
check "git://show dir"   "s.txt"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://show/v1:\"}' </dev/null; '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://show/HEAD:\"}' </dev/null"
check "git://show missing" "Path not found at git revision v1: s.txt"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://show/v1:s.txt\"}' </dev/null"
check "git://status"     "## Unstaged (1)"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://status\"}' </dev/null"
check "git://log range"  "add s"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://log/v1..HEAD\"}' </dev/null"
check "git://diff stat"  "Files changed: 1 (+2 -0)"  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://diff/v1..HEAD?stat=1\"}' </dev/null"
check "git://tree gone"  "git://tree/ is not supported. Use git://show/<rev>:<path> instead."  bash -c "cd '$T/gitrepo' && '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://tree/HEAD\"}' </dev/null"
check "git:// no repo"  "git:// requires a git repository"  bash -c "cd '$T' && mkdir -p nogit && cd nogit && GIT_CEILING_DIRECTORIES='$T' '$B' --model mock/mock-1 --no-session -p 'call:read:{\"path\":\"git://diff\"}'"
check "session://"      "# Recent Sessions"  "$B" --model mock/mock-1 --no-session -p 'call:read:{"path":"session://"}'
# session://<id> renders the whole branch, each compaction inline as its summary, so turns number across compactions;
# one detail level combines with kind:level pairs (omp bbd292745c)
mkdir -p "$T/sescmp" && (cd "$T/sescmp" && timeout 60 "$B" --model mock/mock-1 -p "say:first answer" </dev/null >/dev/null 2>&1)
SCF=$(ls -t "$T"/agent/sessions/*sescmp*/*.jsonl 2>/dev/null | head -1)
SCID=$(python3 -I - "$SCF" <<'PY'
import json,sys
p=sys.argv[1]; L=[json.loads(l) for l in open(p) if l.strip()]
for i,e in enumerate([{"type":"compaction","summary":"SUMMARY ONE","firstKeptEntryId":"","tokensBefore":100},
          {"type":"message","message":{"role":"user","content":[{"type":"text","text":"second question"}],"timestamp":1}}]):
    e.update(id="sc%d"%i, parentId=L[-1]["id"], timestamp="2026-12-15T10:00:00.000Z"); L.append(e)
open(p,"w").write("".join(json.dumps(x)+"\n" for x in L))
print(next(e["id"] for e in L if e.get("type")=="session"))
PY
)
check "session:// compacted turns" $'5:[compaction] SUMMARY ONE\n6:#2 · '  "$B" --model mock/mock-1 --no-session -p "call:read:{\"path\":\"session://$SCID?turns=1,2\"}"
check "session:// mixed detail" 'Detail: user full, assistant brief'  "$B" --model mock/mock-1 --no-session -p "call:read:{\"path\":\"session://$SCID?detail=brief,user:full\"}"
check "write no content" "content: content must be a string (was missing)"  "$B" --model mock/mock-1 -p 'call:write:{"path":"nc.txt"}'
check "write eisdir"   "EISDIR: illegal operation on a directory, open '"  "$B" --model mock/mock-1 -p "write:a:x"
# non-interactive env: a config-file sequence.editor and GCM prompts must not hang a command
check "bash env"       "true never" "$B" --model mock/mock-1 --no-session -p 'bash:echo $GIT_SEQUENCE_EDITOR $GCM_INTERACTIVE'
mkdir -p "$T/rebase" && (cd "$T/rebase" && git init -q . && git config user.email a@b && git config user.name a && git config sequence.editor "sleep 300" && echo 1 > a && git add a && git commit -qm one && echo 2 > a && git commit -qam two)
check "rebase -i"      "Successfully rebased" "$B" --model mock/mock-1 --no-session -p "bash:cd $T/rebase && git rebase -i HEAD~1 2>&1"
# read page budget (column-cut lines, :raw byte cap, multi-range stop) and the write read-projection guard
check "read budget" "read budget ok"  python3 -I "$ROOT/tests/e2e/read_budget.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/rb"
# edit modes: apply_patch via config.yml (edit.mode), patch / replace / sloppy via PI_EDIT_VARIANT
unset PI_EDIT_VARIANT # the config's edit.mode, not the suite's pin
printf 'edit:\n  mode: apply_patch\n' > "$T/agent/config.yml"
printf 'one\ntwo\nthree\n' > ap.txt; printf 'bye\n' > ap-gone.txt
check "apply_patch run" "[ap-moved.txt]"  "$B" --model mock/mock-1 -p 'call:edit:{"input":"*** Begin Patch\n*** Update File: ap.txt\n*** Move to: ap-moved.txt\n@@\n one\n-two\n+TWO\n*** Delete File: ap-gone.txt\n*** Add File: ap-new.txt\n+fresh\n*** End Patch"}'
check "apply_patch out" $'one\nTWO\nthree'  cat ap-moved.txt
check "apply_patch add" "fresh"  cat ap-new.txt
[[ ! -e ap.txt && ! -e ap-gone.txt ]] && echo "   ok  apply_patch move/delete" || { echo "   FAIL apply_patch move/delete"; fail=1; }
grep -q 'stripped-down, file-oriented diff' "$T/req.jsonl" && echo "   ok  apply_patch prompt" || { echo "   FAIL apply_patch prompt"; fail=1; }
check "apply_patch err" "Failed to find expected lines in ap-moved.txt"  "$B" --model mock/mock-1 -p 'call:edit:{"input":"*** Begin Patch\n*** Update File: ap-moved.txt\n@@\n-missing\n+x\n*** End Patch"}'
# apply_patch typed as a shell command runs the apply_patch tool (omp 04833e5623)
check "bash apply_patch" $'Tool said: [bp.txt]\n1:hello'  "$B" --model mock/mock-1 --no-session -p "$(python3 -I -c 'import json; print("call:bash:" + json.dumps({"command": "apply_patch <<'"'"'EOF'"'"'\n*** Begin Patch\n*** Add File: bp.txt\n+hello\n*** End Patch\nEOF"}))')"
check "bash apply_patch arg" "Tool said: apply_patch is a tool, not a shell command: call it with the patch text."  "$B" --model mock/mock-1 --no-session -p "bash:apply_patch --help"
rm -f "$T/agent/config.yml" bp.txt
export PI_EDIT_VARIANT=hashline
printf 'def greet():\n    print("Hi")\n' > pm.py
check "patch mode"      '2:    print("Hello")'  env PI_EDIT_VARIANT=patch "$B" --model mock/mock-1 -p 'call:edit:{"path":"pm.py","edits":[{"op":"update","diff":"@@ def greet():\n def greet():\n-    print(\"Hi\")\n+    print(\"Hello\")\n"}]}'
check "patch result"    'print("Hello")'  cat pm.py
printf 'alpha = 1\nbeta = 2\n' > rp.txt
check "replace mode"    "[rp.txt]"  env PI_EDIT_VARIANT=replace "$B" --model mock/mock-1 -p 'call:edit:{"path":"rp.txt","old_string":"beta = 2","new_string":"beta = 3"}'
check "replace result"  "beta = 3"  cat rp.txt
check "replace error"   "Could not find a close enough match in rp.txt"  env PI_EDIT_VARIANT=replace "$B" --model mock/mock-1 -p 'call:edit:{"path":"rp.txt","old_string":"gamma = 9","new_string":"x"}'
printf 'start();\nconst timeout = 1000;\nfinish();\n' > sl.ts
# the payload spells `@` as \u0040: a header the prompt shows live reaches the model defused, and a copy stays text
check "sloppy mode"     "[sl.ts]"  env PI_EDIT_VARIANT=sloppy "$B" --model mock/mock-1 -p 'call:edit:{"input":"\u0040\u0040:open sl.ts\n\u0040\u0040:find\nconst timeout = 1000;\n\u0040\u0040:rep\nconst timeout = 5000;\n\u0040\u0040:find\nfinish();\n\u0040\u0040:before\nlog();\n"}'
check "sloppy result"   $'start();\nconst timeout = 5000;\nlog();\nfinish();'  cat sl.ts
# the default edit mode is the `@@:open` sloppy format (omp f45b353eba)
printf 'x = 1\n' > dflt.txt
check "default edit mode" "[dflt.txt]"  env -u PI_EDIT_VARIANT "$B" --model mock/mock-1 -p 'call:edit:{"input":"\u0040\u0040:open dflt.txt\n\u0040\u0040:find\nx = 1\n\u0040\u0040:rep\nx = 2\n"}'
check "default edit result" "x = 2"  cat dflt.txt
rm -f dflt.txt
check "todo tool"      "Remaining items (2)"  "$B" --model mock/mock-1 -p "todo:first,second"
# done/drop/rm take several tasks: an array or a flattened list (omp f87959c6a6)
check "todo several"   "Overall: 2/3 done, 1 open."  "$B" --model mock/mock-1 --no-session -p 'seq:[["todo",{"op":"init","items":["ta","tb","tc"]}],["todo",{"op":"done","task":"ta; tb"}]]'
# the whole operation JSON-encoded into `op` is unwrapped (omp 6908d3a94d)
check "todo encoded op" "Remaining items (2)"  "$B" --model mock/mock-1 --no-session -p 'seq:[["todo",{"op":"{\"op\":\"init\",\"items\":[\"ea\",\"eb\"]}"}]]'
# tool output parity (omp OutputSink): middle elision + session spill (local://N.log since omp b279532036), column cap,
# sanitizing, exit notice
LASTMSG='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; m=[x for x in r[-1]["messages"] if x.get("role")=="tool"][-1]; c=m["content"]; print(c if isinstance(c,str) else "".join(b.get("text","") for b in c), end="")'
"$B" --model mock/mock-1 --session-dir "$T/sink" -p "bash:seq 1 30000" >/dev/null 2>&1 </dev/null
check "sink elision"   "[Showing lines 1-500 and 29501-30000 of 30000; 29,000 middle lines (160.2KB) elided. Read local://0.log for full output]"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
check "sink marker"    "500"$'\n'"[…29000ln elided…]"$'\n'"29501"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
check "sink spill"     "168894"  bash -c "wc -c < \"\$(ls $T/sink/*/local/0.log)\""
"$B" --model mock/mock-1 --session-dir "$T/sink" -c -p "read:local://0.log:raw:29999-29999" >/dev/null 2>&1 </dev/null
check "spill read"     "29999"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --session-dir "$T/sink" -c -p "read:local://0.log:5-6" >/dev/null 2>&1 </dev/null
check "spill page"     $'#'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
check "spill lines"    $']\n4:4\n5:5\n6:6\n7:7\n8:8\n9:9\n\n[Showing lines 4-9 of 30000. Use :10- to continue]'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
check "spill source"   '"source":{"type":"internal","value":"local://0.log"}'  bash -c 'cat "$0"/sink/*.jsonl' "$T"
"$B" --model mock/mock-1 --session-dir "$T/sink" -c -p "read:local://0.log:raw" >/dev/null 2>&1 </dev/null
check "spill raw cap"  'Unbounded raw read blocked for local://0.log (164.9KB). Reading the whole file verbatim can exhaust memory.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# spill reads keep full-width lines and their ranges share one read budget (omp 50e131e326)
"$B" --model mock/mock-1 --session-dir "$T/sink2" -p "bash:python3 -c \"[print(str(i)+'x'*1000) for i in range(1,201)]; print('y'*60000)\"" >/dev/null 2>&1 </dev/null
"$B" --model mock/mock-1 --session-dir "$T/sink2" -c -p "read:local://0.log:1-1,3-3" >/dev/null 2>&1 </dev/null
check "spill full width" "1:1$(printf 'x%.0s' $(seq 1000))"$'\n'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --session-dir "$T/sink2" -c -p "read:local://0.log:1-60,100-110" >/dev/null 2>&1 </dev/null
check "spill shared budget" $'x\n[Range 1-60 stopped before line 52 at the 50.0KB read budget. Use local://0.log:52-60,100-110 to continue]'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --session-dir "$T/sink2" -c -p "read:local://0.log:1-1,201-201" >/dev/null 2>&1 </dev/null
check "spill huge line" '[Line 201 is 58.6KB, exceeds the 50.0KB read budget. Use local://0.log:raw:201-201 to read it byte-capped]'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# a raw read whose every range is past the end of a non-empty file explains it in the body (omp 40aac1efa7); raw
# line numbers count the returned lines, not the kept terminator (omp a3832643aa)
printf 'line %s\n' 1 2 3 4 5 6 7 8 9 10 > ten.txt
check "read raw past eof"  'Tool said: Line 20 is beyond end of file (10 lines total). Use :1 to read from the start, or :10 to read the last line.'  "$B" --model mock/mock-1 -p 'call:read:{"path":"ten.txt:raw:20-30"}'
check "read raw ranges past eof" $'Tool said: [Range 20-30 is beyond end of file (10 lines total); skipped]\n[Range 40-41 is beyond end of file (10 lines total); skipped]'  "$B" --model mock/mock-1 -p 'call:read:{"path":"ten.txt:raw:20-30,40-41"}'
check "read raw line numbers" '"lineNumbers":[5,6,7,8,9]'  bash -c '"$0" --model mock/mock-1 --mode json -p "$1" | grep -o "\"lineNumbers\":\[[0-9,]*\]"' "$B" 'seq:[["write",{"path":"local://ten.md","content":"l1\nl2\nl3\nl4\nl5\nl6\nl7\nl8\nl9\nl10\n"}],["read",{"path":"local://ten.md:raw:5-9"}]]'
"$B" --model mock/mock-1 --session-dir "$T/sink" -c -p "read:local://0.log:40000" >/dev/null 2>&1 </dev/null
check "spill eof"      'Line 40000 is beyond end of file (30000 lines total). Use local://0.log:1 to read from the start, or local://0.log:30000 to read the last line.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --session-dir "$T/sink" -c -p "read:local://99.log" >/dev/null 2>&1 </dev/null
check "spill miss"     "Path 'local://99.log' not found"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# a local:// write (no approval tier) is still a write for later calls of its message (omp eefe1ff73d)
check "local write order" $'1:ordered-body'  "$B" --model mock/mock-1 --no-session -p 'seq:[[["write",{"path":"local://ord.md","content":"ordered-body\n"}],["read",{"path":"local://ord.md"}]]]'
# a model-written N.log is never clobbered: the next spill id skips it
"$B" --model mock/mock-1 --session-dir "$T/sink" -c -p 'seq:[["write",{"path":"local://1.log","content":"mine\n"}],["bash",{"command":"seq 1 30000"}]]' >/dev/null 2>&1 </dev/null
check "spill skips"    "Read local://2.log for full output]"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
check "spill kept"     "mine"  bash -c 'cat "$0"/sink/*/local/1.log' "$T"
"$B" --model mock/mock-1 --no-session -p "bash:python3 -c \"print('x'*2000)\"; printf 'a\\033[31mb\\rc\\n'; exit 3" >/dev/null 2>&1 </dev/null
check "sink columns"   "…"$'\n'"ab"$'\n'"c"$'\n\n\n'"[ended by exit/errexit]"$'\n\n'"[exit code 3]"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
check "sink col note"  "[Some lines truncated to 768 bytes. Use local://0.log:raw:1-1 to read line 1 whole]"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# tool result text parity with omp: argument validation (omptype messages, coercion, received args), todo/task
# errors, bash without bash's job-status notices
"$B" --model mock/mock-1 --no-session -p 'call:grep:{}' >/dev/null 2>&1 </dev/null
check "args missing"   "  - pattern: pattern must be a string (was missing)"  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p 'call:grep:{"pattern":true,"case":3}' >/dev/null 2>&1 </dev/null
check "args coerced"   $'  - case: case must be boolean (was a number)\n\nReceived arguments:\n{\n  "original": {\n    "pattern": true,'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p 'call:todo:{"op":"bogus"}' >/dev/null 2>&1 </dev/null
check "todo bad op"    'Invalid todo arguments: op must be "init", "start", "done", "rm", "drop", "append" or "view" (was "bogus")'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p 'seq:[["todo",{"op":"init","items":["a"]}],["todo",{"op":"start","task":"nope"}]]' >/dev/null 2>&1 </dev/null
check "todo errors"    $'Errors: Task "nope" not found; `task` must be a task\'s exact text. Open tasks: "a"\nRemaining items (1):'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# an index miss names the label format and quotes at most 5 open tasks (omp 2847f53b50, todo.test.ts)
"$B" --model mock/mock-1 --no-session -p 'seq:[["todo",{"op":"init","items":["a1","a2","a3","a4","a5","a6","a7"]}],["todo",{"op":"done","task":"a1"}],["todo",{"op":"done","task":"1"}]]' >/dev/null 2>&1 </dev/null
check "todo index miss"  'Task "1" not found; Tasks are referenced by their exact text, not by index or ID (task-1). Open tasks: "a2", "a3", "a4", "a5", "a6" (+1 more; use view)'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# an empty init phase name is `Tasks`; append without a phase joins the active task's phase (omp 60441bea29, 694e9e2079)
"$B" --model mock/mock-1 --no-session -p 'seq:[["todo",{"op":"init","list":[{"phase":"A","items":["a"]},{"phase":"","items":["b"]}]}],["todo",{"op":"append","items":["c"]}]]' >/dev/null 2>&1 </dev/null
check "todo append"    $'  - a [in_progress] (A)\n  - c [pending] (A)\n  - b [pending] (Tasks)'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# a blank append phase is an omitted one (omp 6b7b973a90)
"$B" --model mock/mock-1 --no-session -p 'seq:[["todo",{"op":"init","list":[{"phase":"A","items":["a"]},{"phase":"B","items":["b"]}]}],["todo",{"op":"append","phase":" ","items":["x"]}]]' >/dev/null 2>&1 </dev/null
check "todo append ''" $'  - a [in_progress] (A)\n  - x [pending] (A)\n  - b [pending] (B)'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# unknown fields are named with the expected shape; JSON objects as task entries are refused (omp ff5c9b2754, 1c479ebe85)
"$B" --model mock/mock-1 --no-session -p 'call:todo:{"op":"init","tasks":["a"]}' >/dev/null 2>&1 </dev/null
check "todo unknown field" 'Invalid todo arguments: unknown field "tasks"; init wants list: [{"phase": "Name", "items": ["task", ...]}] or flat items: ["task", ...] (JSON arrays, not strings)'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p 'call:todo:{"op":"init","items":["{\"phase\":\"A\",\"items\":[\"x\"]}"]}' >/dev/null 2>&1 </dev/null
check "todo object entry" 'Errors: Task entries must be plain strings, got {"phase":"A","items":["x"]}; init wants list: [{"phase": "Name", "items": ["task", ...]}] or flat items: ["task", ...] (JSON arrays, not strings)'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# launch.persist (omp 5bc2903877): a print-mode run starts its services persistent, so they outlive the process
"$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 3","name":"e2e-persist"}' </dev/null >/dev/null 2>&1
check "service persists" '"persist": true'  bash -c "cat \$(find '$T/agent' -name '*.json' -path '*e2e-persist*' | head -1)"
# a service's ready.log matches line anchors after earlier startup output (omp cf93771fa1)
check "service ready per line" 'e2e-ready: ready'  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"echo starting; sleep 0.3; echo ready; sleep 5","name":"e2e-ready","ready":{"log":"^ready$","timeout":5}}'
# launch.ownerNotifications: false starts services unowned: no session receives their exit events, so wait has nothing
# to deliver (omp 1eac58bdcd); by default the exit reaches the owner
mkdir -p "$T/ag-own" && cp "$T/agent/models.yml" "$T/ag-own/" && printf 'launch:\n  ownerNotifications: false\n' > "$T/ag-own/config.yml"
check "service owner events"  "Delivery: delivered by this wait"  "$B" --model mock/mock-1 --no-session -p 'seq:[["bash",{"command":"sleep 0.5","name":"e2e-own1"}],["wait",{}]]'
check "service unowned"  "Nothing to wait for: no background job or service you started is running"  env OMC_CODING_AGENT_DIR="$T/ag-own" "$B" --model mock/mock-1 --no-session -p 'seq:[["bash",{"command":"sleep 0.5","name":"e2e-own2"}],["wait",{}]]'
# todo.midRunNudges (omp a80b985192, dab28d7222): 26 bash results after a todo init nudge twice when capped (at 12, 24),
# once with backoff (12, then 36) and never when off
NUDGE_SCRIPT=$(python3 -I -c 'import json; print("calls:"+json.dumps([["todo",{"op":"init","items":["a","b"]}]]+[["bash",{"command":"echo %d"%i}] for i in range(26)]))')
for mode in off capped backoff; do
    mkdir -p "$T/ag-nudge-$mode"; cp "$T/agent/models.yml" "$T/ag-nudge-$mode/"
    printf 'todo:\n  midRunNudges: %s\n' "$mode" > "$T/ag-nudge-$mode/config.yml"
    OMC_CODING_AGENT_DIR="$T/ag-nudge-$mode" timeout 120 "$B" --model mock/mock-1 --no-session -p "$NUDGE_SCRIPT" </dev/null >/dev/null 2>&1
    check "todo nudges $mode" "nudges=$(case $mode in off) echo 0;; capped) echo 2;; *) echo 1;; esac) tools=27" python3 -I -c 'import json,sys; r=[x for x in map(json.loads, open(sys.argv[1])) if x.get("tools")][-1]["messages"]; print("nudges=%d tools=%d" % (sum("todo items still open" in json.dumps(m) for m in r), sum(m.get("role") == "tool" for m in r)))' "$T/req.jsonl"
done
"$B" --model mock/mock-1 --no-session -p 'call:task:{}' >/dev/null 2>&1 </dev/null
check "task shape"     'Missing `tasks`. Provide a `tasks` array (one subagent per item) with a shared `context`.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# a task result names the model that served it (omp 2f908adfab)
: > "$T/req.jsonl"; timeout 60 "$B" --model mock/mock-1 --no-session -p 'calls:[["task",{"context":"c","tasks":[{"task":"say:done"}]}],["wait",{}]]' </dev/null >/dev/null 2>&1
check "task result model" 'status=\"completed\" model=\"mock/mock-1\" duration='  cat "$T/req.jsonl"
# wake: "all": a result that lands while a sibling runs is held for it, and `wait` returns the wave together; one held
# when the wait began went out with the rest of its wave (omp 19dabf1021, 2e48e0cd58)
WAVE='calls:'$(python3 -I -c 'import json; print(json.dumps([["task",{"context":"ctx","wake":"all","tasks":[{"name":"Fast","task":"say:fast done"},{"name":"Slow","task":"seq:"+json.dumps([["bash",{"command":"sleep 3"}]])}]}],["bash",{"command":"sleep 1"}],["wait",{}]]))')
: > "$T/req.jsonl"; timeout 120 "$B" --model mock/mock-1 --no-session -p "$WAVE" </dev/null >/dev/null 2>&1
check "task wave"      $'## Completed (2)\n\n### Fast [task] — completed\nLabel: Fast\nDelivery: delivered by this wait with the rest of its wave.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
check "task wave spawn" '2 of them share one wave (`wake: \"all\"`): results that land close together deliver as one batch.'  cat "$T/req.jsonl"
# task.steps: items take ordered steps; each prompt goes out once the previous one was delivered, earlier reports reach
# the spawner as progress notes (omp 02e8cb9939)
mkdir -p "$T/steps" && cp "$T/agent/models.yml" "$T/steps/" && printf 'task:\n  steps: true\n' > "$T/steps/config.yml"
STEPS='calls:'$(python3 -I -c 'import json; print(json.dumps([["task",{"context":"ctx","tasks":[{"steps":["first stage","second stage"],"solutionSpace":"one fix"}]}],["wait",{}]]))')
: > "$T/req.jsonl"; OMC_CODING_AGENT_DIR="$T/steps" timeout 120 "$B" --model mock/mock-1 --no-session -p "$STEPS" </dev/null >/dev/null 2>&1
check "task steps" "steps schema True, step 2 True, report True" python3 -I -c '
import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
main=[r for r in rs if r.get("tools") and any("calls:" in json.dumps(m) for m in r["messages"][:3])]
task=[t for t in main[0]["tools"] if t["function"]["name"]=="task"][0]["function"]["parameters"]
subs=[r for r in rs if any("# Step 1 of 2" in json.dumps(m) for m in r["messages"])]
s2=bool(subs) and any(m.get("role")=="user" and json.dumps(m).find("# Step 2 of 2\\nsecond stage\\nLast step") >= 0 for m in subs[-1]["messages"])
rep=any("Finished a step; the next one is underway" in json.dumps(m) for r in main for m in r["messages"])
print("steps schema %s, step 2 %s, report %s" % ("steps" in json.dumps(task), s2, rep))' "$T/req.jsonl"
# a lone step goes out verbatim: no `Complete assignment thoroughly:` wrapper, no `# Step 1 of 1` framing (omp 1a910940b0)
LONE='calls:'$(python3 -I -c 'import json; print(json.dumps([["task",{"context":"ctx","tasks":[{"steps":["only stage\r\nline two"]}]}],["wait",{}]]))')
: > "$T/req.jsonl"; OMC_CODING_AGENT_DIR="$T/steps" timeout 120 "$B" --model mock/mock-1 --no-session -p "$LONE" </dev/null >/dev/null 2>&1
check "task lone step" "lone verbatim True" python3 -I -c '
import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
def blocks(m):
    c=m.get("content"); return [c] if isinstance(c,str) else [b.get("text","") for b in c or []]
users=[t for r in rs for m in r["messages"] if m.get("role")=="user" for t in blocks(m)]
print("lone verbatim %s" % ("only stage\nline two" in users and not any("Step 1 of 1" in u for u in users)))' "$T/req.jsonl"
# write agent://<id>/model and /effort: session-only switches of the caller or a live direct child (omp 074ad89ee4)
"$B" --model mock/mock-think --no-session -p 'call:write:{"path":"agent://Main/effort","content":"low"}' </dev/null >/dev/null 2>&1
check "agent effort write" "Main: mock/mock-think (effort: low)."  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-think --no-session -p 'call:write:{"path":"agent://Main/model","content":"task:medium"}' </dev/null >/dev/null 2>&1
check "agent model write" "Main: mock/mock-think (effort: medium)."  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-think --no-session -p 'call:write:{"path":"agent://Main/model","content":"nosuch"}' </dev/null >/dev/null 2>&1
check "agent model unknown" 'Unknown agent kind "nosuch". Use a permitted task agent kind, optionally with :effort.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-think --no-session -p 'call:write:{"path":"agent://Main/effort","content":"bogus"}' </dev/null >/dev/null 2>&1
check "agent effort unknown" 'Unknown effort "bogus". Use off, minimal, low, medium, high, xhigh, max, persistent, auto.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# a main agent's agent:// view is its progress and promises no output (omp 8ae2a28308)
check "agent main progress" $'Tool said: # Main (running)\n\nA main agent publishes no output; below is its progress. Concise transcript: `history://Main`.'  "$B" --model mock/mock-1 --no-session -p 'call:read:{"path":"agent://Main"}'
check "agent main path" 'Main is a main agent; it publishes no output. Read agent://Main for its progress.'  "$B" --model mock/mock-1 --no-session -p 'call:read:{"path":"agent://Main/a"}'
# history://<id>: omp's budgeted transcript view (numbered turns, grouped lookups, ?budget/?detail/?turns), output
# checked against omp 19.2.1 on the same mock session (omp e9af982f6a)
mkdir -p "$T/histw/src/x" && printf 'alpha\n' > "$T/histw/a.txt" && printf 'beta\n' > "$T/histw/b.txt" && printf 'c\n' > "$T/histw/src/x/c.txt" && printf 'd\n' > "$T/histw/src/d.txt"
HSEQ='seq:'$(python3 -I -c '
import json
sub=json.dumps([["read",{"path":"a.txt"}],["read",{"path":"b.txt"}],[["read",{"path":"src/x/c.txt"}],["read",{"path":"src/d.txt"}]],["grep",{"pattern":"alpha","path":"."}],["bash",{"command":"echo hi"}],["bash",{"command":"false"}]])
main=[["task",{"context":"ctx","tasks":[{"name":"Sub","task":"seq:"+sub}]}],["wait",{}]]
for q in ["","?detail=brief","?budget=500&detail=full","?turns=2,3","?detail=bogus","?detail=brief,user:full","?detail=brief,full"]: main.append(["read",{"path":"history://Sub"+q}])
print(json.dumps(main))')
: > "$T/req.jsonl"; (cd "$T/histw" && timeout 120 "$B" --model mock/mock-1 --no-session -p "$HSEQ" </dev/null >/dev/null 2>&1)
python3 -I -c '
import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
txt=lambda m: m["content"] if isinstance(m["content"],str) else "".join(b.get("text","") for b in m["content"])
r=max((r for r in rs if r.get("tools") and any(m.get("role")=="user" and txt(m).find("[[\"task\"")>=0 for m in r["messages"])), key=lambda r: len(r["messages"]))
out=[]
for m in r["messages"]:
    if m.get("role")=="tool":
        c=m["content"]; t=c if isinstance(c,str) else "".join(b.get("text","") for b in c)
        if t.startswith("# Sub") or t.startswith("history://"): out.append(t)
open(sys.argv[2],"w").write("\n=====\n".join(out))' "$T/req.jsonl" "$T/hist.out"
check "history view complete" $'Detail: user full, assistant full, thinking omit, call normal, result omit\n#1 · '  cat "$T/hist.out"
check "history view lookups" $'call read ×4: a.txt, b.txt, src/{x/c.txt, d.txt} · ✓81\ncall grep: `alpha` · ✓21\ncall bash: echo hi · ✓3\ncall bash: false · ✗26\nassistant: Tool said: (no output)'  cat "$T/hist.out"
# a global detail level and a budget leave thinking out; only a per-kind request quotes it (omp 2eafa38324)
check "history view brief" $'Detail: user brief, assistant brief, thinking omit, call brief, result brief\n'  cat "$T/hist.out"
check "history view budget" $'Detail: user full, assistant full, thinking omit, call full, result full · 9 records dropped to fit 500 chars\n[… 1 record dropped, turn 1]\ncall read ✓20: {"path":"a.txt"}'  cat "$T/hist.out"
check "history view turns" '# Sub (idle): no turn selected of 1 turn.'  cat "$T/hist.out"
check "history view bad detail" 'history:// detail takes one level (auto, omit, brief, normal, full), kind:level pairs with kinds user, assistant, thinking, call, result, or both, like brief,user:full; got "bogus"'  cat "$T/hist.out"
# a global level combines with per-kind overrides; a second global level is refused (omp bbd292745c)
check "history view mixed detail" $'Detail: user full, assistant brief, thinking omit, call brief, result brief\n'  cat "$T/hist.out"
check "history view two levels" 'got "brief,full"'  cat "$T/hist.out"
# task.file is gone; a task item takes `task` or `steps` (omp 02e8cb9939)
"$B" --model mock/mock-1 --no-session -p 'call:task:{"context":"c","tasks":[{"task":"a","steps":["x"]}]}' >/dev/null 2>&1 </dev/null
check "task or steps"  'Task 1 takes `task` or `steps`, not both.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p 'call:task:{"context":"c","tasks":[]}' >/dev/null 2>&1 </dev/null
check "task empty batch" 'Missing `tasks`. Provide at least one task item with `task`.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# --no-tools is a restricted session: exactly the built-ins --tools names, no goal mode (omp 8f6cd5955d)
TOOLNAMES='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; print(",".join(t["function"]["name"] for t in (r[-1].get("tools") or [])) or "none")'
timeout 60 "$B" --model mock/mock-1 --no-session --no-tools --tools read,bash -p 'say:x' </dev/null >/dev/null 2>&1
check "no-tools tools"  "read,bash"  python3 -I -c "$TOOLNAMES" "$T/req.jsonl"
timeout 60 "$B" --model mock/mock-1 --no-session --no-tools -p 'say:x' </dev/null >/dev/null 2>&1
check "no-tools none"   "none"  python3 -I -c "$TOOLNAMES" "$T/req.jsonl"
check "no-tools goal"   "Goal mode is unavailable in a --no-tools session."  bash -c "printf '%s\n' '{\"id\":\"1\",\"type\":\"goal\",\"op\":\"create\",\"objective\":\"x\"}' | timeout 20 '$B' --mode rpc --model mock/mock-1 --no-session --no-tools 2>/dev/null"
# a JSON-string `tasks` is promoted to an array before validation; any other string is a type error (omp 5bac5cef1e)
timeout 60 "$B" --model mock/mock-1 --no-session -p 'call:task:{"context":"c","tasks":"[{\"task\":\"a\",\"steps\":[\"x\"]}]"}' >/dev/null 2>&1 </dev/null
check "task string tasks" 'Task 1 takes `task` or `steps`, not both.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
timeout 60 "$B" --model mock/mock-1 --no-session -p 'call:task:{"context":"c","tasks":"do it"}' >/dev/null 2>&1 </dev/null
check "task string not array" '`tasks` must be an array of task items, not a JSON string. Pass a real JSON array, e.g. [{"task":"instructions","solutionSpace":"Open-ended"}].'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p "bash:sh -c 'kill -9 \$\$'; printf 'x'; sh -c 'kill -SEGV \$\$'; echo after-kill" >/dev/null 2>&1 </dev/null
check "bash no notice" "xafter-kill"  python3 -I -c "$LASTMSG; import re; sys.exit(1) if re.search('Killed|Segmentation', c) else None" "$T/req.jsonl"
# skills + internal URLs + context files
mkdir -p "$T/agent/skills/demo"
# (a description past 100 characters: rendered whole, never cut or model-condensed (omp 5ad9e0ab89))
printf -- '---\nname: demo\ndescription: Demo skill for tests, covering routing hints, previews, compression of long descriptions and the skill URL reads\n---\nSKILL BODY LINE\n' > "$T/agent/skills/demo/SKILL.md"
printf 'Project rule: always test.\n' > AGENTS.md
check "skill url"      "SKILL BODY LINE"  "$B" --model mock/mock-1 -p "read:skill://demo"
check "unknown skill"  $'Unknown skill: nope\nAvailable: demo'  "$B" --model mock/mock-1 -p "read:skill://nope"
# --skill <path> loads a skill outside discovery, also under --no-skills, replacing a discovered one of the same name (omp 8255f2bbac)
mkdir -p "$T/xskill/extra" "$T/xskill/demo"
printf -- '---\nname: extra\ndescription: Explicit skill\n---\nEXTRA BODY\n' > "$T/xskill/extra/SKILL.md"
printf -- '---\nname: demo\ndescription: Replacement demo\n---\nREPLACED DEMO\n' > "$T/xskill/demo/SKILL.md"
check "skill flag"     "EXTRA BODY"     "$B" --model mock/mock-1 --no-session --no-skills --skill "$T/xskill/extra/SKILL.md" -p "read:skill://extra"
check "skill replaces" "REPLACED DEMO"  "$B" --model mock/mock-1 --no-session --skill "$T/xskill/demo" -p "read:skill://demo"
# located internal URLs read under the URL's identity (omp read.ts LocatedRead): an immutable scheme mints no
# ranged :raw keeps each line's terminator, per-range :raw lists, an extensionless SQLite file (omp 49018fe880)
printf 'A\nB\nC\nD\n' > rawr.txt
RAWQ='import json,sys
for l in sys.stdin:
    try: e=json.loads(l)
    except Exception: continue
    if e.get("type")=="tool_execution_end": print(repr("".join(b.get("text","") for b in e["result"]["content"])))'
check "raw terminators" "'A\\nC\\n'"  bash -c "'$B' --model mock/mock-1 --no-session --mode json -p 'read:rawr.txt:1-1:raw,3:raw' </dev/null 2>/dev/null | python3 -I -c '$RAWQ'"
python3 -I -c 'import sqlite3,sys; c=sqlite3.connect(sys.argv[1]); c.execute("create table users(id integer primary key, name text)"); c.executemany("insert into users(name) values (?)",[("a",),("b",)]); c.commit()' state.vscdb 2>/dev/null
check "sqlite noext"   "users (2 rows)"  "$B" --model mock/mock-1 --no-session -p "read:state.vscdb"
check "sqlite noext q" $'| --- |\n| 2   |'  "$B" --model mock/mock-1 --no-session -p "read:state.vscdb?q=SELECT count(*) AS n FROM users"
rm -f rawr.txt state.vscdb
# hashline anchors, skill:// carries its provenance (not under :raw), hints name the URL
printf 'extra file\nsecond\n' > "$T/agent/skills/demo/notes.txt"
"$B" --model mock/mock-1 --no-session -p "read:skill://demo" >/dev/null 2>&1 </dev/null
check "skill located"  "[Skill file: $T/agent/skills/demo/SKILL.md]"$'\n---\nname: demo\n'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p "read:skill://demo/notes.txt:9" >/dev/null 2>&1 </dev/null
check "skill eof"      $'/notes.txt]\nLine 9 is beyond end of file (2 lines total). Use :1 to read from the start, or :2 to read the last line.'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 --no-session -p "read:skill://demo:raw" >/dev/null 2>&1 </dev/null
check "skill raw"      $'SKILL BODY LINE\n|raw-ok'  python3 -I -c "$LASTMSG; print('|raw-ok' if c.startswith('---') else '|raw-bad')" "$T/req.jsonl"
mkdir -p "$T/agent/rules"
printf -- '---\ndescription: Lint rule\n---\nRULE BODY\nrule line 2\n' > "$T/agent/rules/e2e-lint.md"
"$B" --model mock/mock-1 --no-session -p "read:rule://e2e-lint" >/dev/null 2>&1 </dev/null
check "rule resource"  $'RULE BODY\nrule line 2'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
rm -rf "$T/agent/rules"
grep -q "Demo skill for tests, covering routing hints, previews, compression of long descriptions and the skill URL reads" "$T/req.jsonl" \
    && echo "   ok  skill in system prompt" || { echo "   FAIL skill in system prompt"; fail=1; }
# a prompt on a provider with no usable credential walks retry.fallbackChains (no request reaches its host)
mkdir -p "$T/nocred"
cat > "$T/nocred/models.yml" <<YML
providers:
  mock:
    baseUrl: http://127.0.0.1:$PORT/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: mock-1
YML
: > "$T/nocred/config.yml"
NOCRED=(env -u SCW_SECRET_KEY -u SCW_API_KEY HOME="$T/nocred" OMC_CODING_AGENT_DIR="$T/nocred")
out=$("${NOCRED[@]}" "$B" -p "hello" --model scaleway/glm-5.3 2>&1 </dev/null); nrc=$?
[[ $nrc == 1 && "$out" == *"No API key found for scaleway."* && "$out" == *"Use /login, set an API key environment variable"* ]] && echo "   ok  no credential refuses the prompt" || { echo "   FAIL no credential refuses the prompt: $nrc $out"; fail=1; }
printf 'retry:\n  fallbackChains:\n    scaleway/glm-5.3:\n      - mock/mock-1\n' > "$T/nocred/config.yml"
: > "$T/req.jsonl"
out=$("${NOCRED[@]}" "$B" -p "hello" --model scaleway/glm-5.3 2>&1 </dev/null); nrc=$?
[[ $nrc == 0 && "$out" != *"Fallback:"* && "$out" != *"No API key"* ]] && echo "   ok  no credential walks the chain" || { echo "   FAIL no credential walks the chain: $nrc $out"; fail=1; }
tail -1 "$T/req.jsonl" | grep -q '"model": "mock-1"' && echo "   ok  no credential fallback used" || { echo "   FAIL no credential fallback used"; fail=1; }
printf 'retry:\n  modelFallback: false\n  fallbackChains:\n    scaleway/glm-5.3:\n      - mock/mock-1\n' > "$T/nocred/config.yml"
out=$("${NOCRED[@]}" "$B" -p "hello" --model scaleway/glm-5.3 2>&1 </dev/null); nrc=$?
[[ $nrc == 1 && "$out" == *"No API key found for scaleway."* ]] && echo "   ok  modelFallback off refuses" || { echo "   FAIL modelFallback off refuses: $nrc $out"; fail=1; }
# `auth: none` needs no credential
cat >> "$T/nocred/models.yml" <<YML
  noauth:
    baseUrl: http://127.0.0.1:$PORT/v1
    auth: none
    api: openai-completions
    models:
      - id: mock-1
YML
out=$("${NOCRED[@]}" "$B" -p "hello" --model noauth/mock-1 2>&1 </dev/null); nrc=$?
[[ $nrc == 0 && "$out" != *"No API key"* ]] && echo "   ok  auth none is keyless" || { echo "   FAIL auth none is keyless: $nrc $out"; fail=1; }
# a foreground command past the foreground window (here 1 s: the deadline less a second) becomes a job: detaching it
# used to loop forever holding the jobs lock
check "bash auto-background" "plain answer"  "$B" --model mock/mock-1 --no-session --wait-async -p 'call:bash:{"command":"sleep 1.5; echo finished","timeout":2}'
# async.printWake off: print mode cannot deliver a job's result, so the call stays in the foreground (omp b03254abac)
printf 'async:\n  printWake: false\n' > "$T/agent/config.yml"
check "print foreground"   "Tool said: finished-fg"  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 1.5; echo finished-fg","timeout":2}'
rm -f "$T/agent/config.yml"
# an overflow known only from the error text while the context fits walks the fallback chain (omp 44a52fe4f5)
mkdir -p "$T/prefill" && sed 's/^\(      - id: mock-2\)$/      - id: mock-prefill\n        contextWindow: 100000\n        maxTokens: 4096\n\1/' "$T/agent/models.yml" > "$T/prefill/models.yml"
printf 'retry:\n  fallbackChains:\n    mock/mock-prefill:\n      - mock/mock-1\n' > "$T/prefill/config.yml"
check "text overflow chain" "prefill fallback ok"  env OMC_CODING_AGENT_DIR="$T/prefill" "$B" --model mock/mock-prefill --no-session -p "say:prefill fallback ok"
# retry model fallback: a rate-limited model walks retry.fallbackChains; print mode shows the switch as omp's
# auto_retry_start line (no Fallback warning)
printf 'retry:\n  fallbackChains:\n    mock/mock-flaky:\n      - mock/mock-2\n' > "$T/agent/config.yml"
out=$(timeout 60 "$B" --model mock/mock-flaky -p "bash:echo fb-ok" </dev/null 2>&1)
[[ "$out" == *"Tool said: fb-ok"* && "$out" == *"Retrying (1/10): 429 Rate limit exceeded for mock-flaky"* && "$out" != *"Fallback:"* ]] && echo "   ok  retry fallback" || { echo "   FAIL retry fallback: $out"; fail=1; }
tail -1 "$T/req.jsonl" | grep -q '"model": "mock-2"' && echo "   ok  fallback model used" || { echo "   FAIL fallback model used"; fail=1; }
# omp 19.7's session order: the date/cwd placement and the committed head (system prompt + pinned tool specs, written as
# the first request sends it) before the prompt they precede, the exit record (session_exit) at the end; the head names
# its model (provider NUL id NUL pin) and the declared tools' parameter hashes (Bun.hash base36)
mkdir -p "$T/sessord"
timeout 60 "$B" --model mock/mock-1 --session-dir "$T/sessord" -p "say:order" </dev/null >/dev/null 2>&1
check "session entry order" "custom:date-cwd-reminder custom:committed-head message:user message:assistant custom:session_exit head mock|mock-1| True True"  python3 -I -c '
import glob,json,re,sys
f=glob.glob(sys.argv[1]+"/**/*.jsonl", recursive=True)[0]
es=[json.loads(l) for l in open(f)]
es=[e for e in es if e.get("type") in ("custom","message")]
seq=" ".join(e["type"]+":"+(e.get("customType") or e["message"]["role"]) for e in es)
d=[e["data"] for e in es if e.get("customType")=="committed-head"][0]
print(seq, "head", d["modelKey"].replace("\0","|"), d["wire"]["tools"][0]["name"]=="read" and bool(d["systemPrompt"]), re.fullmatch("[0-9a-z]+", d["parameterHashes"]["read"]) is not None)' "$T/sessord"
# the fallback's model_change records why it switched (omp 32707b85d7): {from, trigger, reason}
mkdir -p "$T/fbcause"
timeout 60 "$B" --model mock/mock-flaky --session-dir "$T/fbcause" -p "say:fb cause" </dev/null >/dev/null 2>&1
check "fallback cause entry" '"fallback": {"from": "mock/mock-flaky:high", "trigger": "request-error", "reason": "429 Rate limit exceeded for mock-flaky'  python3 -I -c '
import glob,json,sys
for f in glob.glob(sys.argv[1]+"/**/*.jsonl", recursive=True):
    for l in open(f):
        e=json.loads(l)
        if e.get("type")=="model_change" and e.get("resolvedModelIsFallback"): print(json.dumps({k:e[k] for k in ("fallback",)}))' "$T/fbcause"
# a plain 503 retries after the exponential base (retry.baseDelayMs), not the 45-75 s capacity window
# (the transport's own retries of each request come on top; the mock's retry-after-ms: 0 makes them immediate)
printf 'retry:\n  maxRetries: 1\n  baseDelayMs: 10\n' > "$T/agent/config.yml"
s0=$(date +%s%N); out=$(timeout 40 "$B" --model mock/mock-1 --no-session -p "fail:503:try again later" </dev/null 2>&1); s1=$(date +%s%N)
(( (s1 - s0) / 1000000 < 30000 )) && [[ "$out" == *"Retrying (1/1): 503 try again later"* ]] && echo "   ok  503 retry backoff" || { echo "   FAIL 503 retry backoff ($(( (s1 - s0) / 1000000 )) ms): $out"; fail=1; }
# OpenCode Console's (formerly Zen) free-tier refusal explains itself and points at /model (omp 6f0910dd9a, 53041387c8)
check "zen free tier" $'OpenCode Console only serves its free models to the OpenCode app, so omp cannot use this one; your key still works for paid Console models. Pick another model with /model, or run this one in OpenCode.\n403 OpenCode\'s free tier can only be used from within OpenCode' \
    "$B" --model mock/mock-1 --no-session -p "fail:403:OpenCode's free tier can only be used from within OpenCode"
# a rejected request: omp's error text, the dump line and file with its credentials redacted, no `omc:` prefix
printf 'retry:\n  enabled: false\n' > "$T/agent/config.yml"
out=$(timeout 30 "$B" --model mock/mock-1 --no-session -p "fail:400:bad things" </dev/null 2>&1)
dump=$(printf '%s\n' "$out" | sed -n 's/^raw-http-request=//p')
if [[ "$out" == *$'\n400 bad things (type=invalid_request_error)\nraw-http-request='* && -f "$dump" ]] && python3 -I -c '
import json, sys
d = json.load(open(sys.argv[1]))
assert d["provider"] == "mock" and d["errorResponse"]["status"] == 400 and d["errorResponse"]["message"].startswith("400 bad things")
assert d["headers"].get("Authorization", d["headers"].get("authorization")) == "[redacted]" and "messages" in d["body"]' "$dump"
then echo "   ok  rejected request dump"; else echo "   FAIL rejected request dump: $out"; fail=1; fi
# transport retries like omp (postOpenAIStream): 6 attempts; the replay-safe provider retry skips an HTTP status the
# transport already retried (omp 7c6642a39d; 6 requests with omp 19.2.1 against this mock); a 400 is sent once
printf 'retry:\n  enabled: false\n' > "$T/agent/config.yml"
s0=$(date +%s%N); out=$(timeout 30 "$B" --model mock/mock-1 --no-session -p "fail:503:transport-probe" </dev/null 2>&1); s1=$(date +%s%N)
n=$(grep -c "fail:503:transport-probe" "$T/req.jsonl")
(( n == 6 )) && [[ "$out" == *"503 transport-probe"* ]] && echo "   ok  transport retries (6 requests)" || { echo "   FAIL transport retries: $n requests in $(( (s1 - s0) / 1000000 )) ms: $out"; fail=1; }
timeout 30 "$B" --model mock/mock-1 --no-session -p "fail:400:transport-once" </dev/null >/dev/null 2>&1
n=$(grep -c "fail:400:transport-once" "$T/req.jsonl")
(( n == 1 )) && echo "   ok  400 not retried" || { echo "   FAIL 400 not retried: $n requests"; fail=1; }
rm -f "$T/agent/config.yml"
# a 429 with a zero x-ratelimit-limit-* allowance fails on the first request, naming the header (omp 03a02d0926)
out=$(timeout 30 "$B" --model mock/mock-1 --no-session -p "fail:429:Rate limit exceeded ZEROALLOW" </dev/null 2>&1)
n=$(grep -c "ZEROALLOW" "$T/req.jsonl")
(( n == 1 )) && [[ "$out" == *"(x-ratelimit-limit-req-minute: 0 — this plan grants no allowance for the model; switch models or upgrade the plan)"* ]] \
    && echo "   ok  zero allowance fails fast" || { echo "   FAIL zero allowance fails fast: $n requests: $out"; fail=1; }
# without a header hint the delay comes from the body text ("Please retry in 100ms"): 5 x 100 ms between 6 requests
TR_PORT=$((PORT + 600)) # past every PORT + offset mock, still below 32768
mkdir -p "$T/agent-tr"
sed "s#127.0.0.1:$PORT/#127.0.0.1:$TR_PORT/#" "$T/agent/models.yml" > "$T/agent-tr/models.yml"
printf 'retry:\n  enabled: false\n' > "$T/agent-tr/config.yml"
MOCK_FAIL_RETRY_AFTER_MS=none MOCK_LOG="$T/req-tr.jsonl" python3 -I "$ROOT/tests/e2e/mock_openai.py" $TR_PORT & TR_MPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$TR_PORT) 2>/dev/null && break; sleep 0.1; done
s0=$(date +%s%N); out=$(OMC_CODING_AGENT_DIR="$T/agent-tr" timeout 30 "$B" --model mock/mock-1 --no-session -p "fail:503:Please retry in 100ms" </dev/null 2>&1); s1=$(date +%s%N)
n=$(grep -c "Please retry in 100ms" "$T/req-tr.jsonl"); ms=$(( (s1 - s0) / 1000000 ))
(( n == 6 && ms >= 450 && ms < 8000 )) && echo "   ok  transport retry hint from the body" || { echo "   FAIL transport retry hint: $n requests in $ms ms: $out"; fail=1; }
kill $TR_MPID 2>/dev/null; wait $TR_MPID 2>/dev/null
grep -q "Project rule: always test." "$T/req.jsonl" && echo "   ok  AGENTS.md in prompt" || { echo "   FAIL AGENTS.md in prompt"; fail=1; }
# a context file that leaves a code fence open has it closed at its end (omp e11a302d3a)
mkdir -p "$T/fence" && printf 'Use this:\n\n```sh\nmake  test   \n' > "$T/fence/AGENTS.md"
(cd "$T/fence" && timeout 30 "$B" --model mock/mock-1 --no-session -p "say:fenced" </dev/null >/dev/null 2>&1)
check "context fence closed" 'make  test\n```\n</file>'  cat "$T/req.jsonl"
# TTSR: a stream-triggered rule interrupts, injects and retries
mkdir -p .omc/rules
printf -- '---\ndescription: no forbidden word\ncondition: "FORBIDDEN"\nscope: text\n---\nNever say the forbidden word.\n' > .omc/rules/no-forbidden.md
check "ttsr retry"     "complied with rule"  "$B" --model mock/mock-1 -p "say:this is FORBIDDEN text"
grep -q 'Never say the forbidden word' "$T/req.jsonl" && echo "   ok  ttsr injection sent" || { echo "   FAIL ttsr injection sent"; fail=1; }
check "builtin rule"   "Box::leak"  "$B" --model mock/mock-1 -p "write:src/x.rs:fn f() { Box::leak(v); }"
# TTSR repeat policy (omp 8c71a84a79, ba99634f57, e792797d1c): a rule's repeatMode frontmatter overrides
# ttsr.repeatMode; once fires once, always every turn, after-gap every ttsr.repeatGap (2) completed turns
for mode in once always after-gap; do
    mkdir -p "$T/rep-$mode/.omc/rules" "$T/rep-$mode/agent"
    printf -- '---\ndescription: no forb\ncondition: "FORB"\nscope: tool:bash\ninterruptMode: never\nrepeatMode: %s\n---\nAvoid the forb marker.\n' $mode > "$T/rep-$mode/.omc/rules/forb.md"
    cp "$T/agent/models.yml" "$T/rep-$mode/agent/"; printf 'ttsr:\n  repeatGap: 2\n' > "$T/rep-$mode/agent/config.yml"
    (cd "$T/rep-$mode" && OMC_CODING_AGENT_DIR="$T/rep-$mode/agent" timeout 60 "$B" --model mock/mock-1 --no-session -p 'seq:[["bash",{"command":"echo FORB1"}],["bash",{"command":"echo FORB2"}],["bash",{"command":"echo FORB3"}]]' </dev/null >/dev/null 2>&1)
    check "ttsr repeat $mode" "reminders=$(case $mode in once) echo 1;; always) echo 3;; *) echo 2;; esac)" python3 -I -c 'import json,sys; r=[x for x in map(json.loads, open(sys.argv[1])) if x.get("tools")][-1]["messages"]; print("reminders=%d" % sum("Avoid the forb marker" in json.dumps(m) for m in r if m.get("role")=="tool"))' "$T/req.jsonl"
done
# MCP stdio server bridged as mcp__<server>_<tool>
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s"]}}}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/agent/mcp.json"
check "mcp tool"       "mcp echo: hi-mcp"  "$B" --model mock/mock-1 -p 'call:mcp__mockmcp_echo_text:{"text":"hi-mcp"}'
# an MCP server with more than mcp.namespaceThreshold (12) tools presents as one `mcp-<server>` bash command whose tools
# group by shared name prefixes, with help at every level (omp 67cd01da3c)
mkdir -p "$T/mcpns" && cp "$T/agent/models.yml" "$T/mcpns/"
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s","--many"]}}}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/mcpns/mcp.json"
NS=(env OMC_CODING_AGENT_DIR="$T/mcpns" "$B" --model mock/mock-1 --no-session -p)
check "mcp ns help"    $'Groups:\n  auth: get_user, list_roles, rotate_key\n  cloud: list_zones, resize_disk, start_vm, stop_vm\n\nCommands:\n  echo_text  Echo text back'  "${NS[@]}" 'bash:mcp-mockmcp --help'
check "mcp ns catalog" "- \`mcp-mockmcp\` — MCP server mockmcp: 13 tools as subcommands in groups auth, cloud member=False"  python3 -I -c 'import json,sys
s=[json.loads(l) for l in open(sys.argv[1])][-1]["messages"][0]["content"]
s=s if isinstance(s,str) else json.dumps(s, ensure_ascii=False)
print(next(l for l in s.split("\n") if "mcp-mockmcp" in l), "member=%s" % ("mcp__mockmcp_auth_get_user" in s))' "$T/req.jsonl"
check "mcp ns run"     $'Tool said: auth_get_user {"id": "7"}\ncloud_list_zones {}\nping {}\nmcp-mockmcp: unknown command `nope` (groups: auth, cloud; commands: echo_text, get_status, list_items, ping, search_docs, send_mail)\nmcp-mockmcp: run `mcp-mockmcp --help`\nrc=2'  "${NS[@]}" 'bash:mcp-mockmcp auth get-user --id 7; mcp-mockmcp cloud_list_zones; mcp-mockmcp ping; mcp-mockmcp nope; echo rc=$?'
# MCP tool failures as omp's formatMCPToolFailure diagnostics (mcp/errors.ts): the server dies mid-call; a JSON-RPC
# error whose data carries secrets and a request id
check "mcp tool eof"   'Tool said: MCP failure\nserver: mockmcp\ntool: echo_text\ntransport: stdio\nstage: receive\nfailure: eof\nretryable: no\nmessage: MCP subprocess exited with code 3 before responding\ncode: 3\nnext: The connection was lost after the request was sent, so it may already have run; check its effect before retrying.' \
    "$B" --model mock/mock-1 --mode json -p 'call:mcp__mockmcp_echo_text:{"text":"__crash__"}'
check "mcp tool rpc"   'message: MCP error -32000: boom Bearer [redacted]\ncode: -32000\ntrace_id: req-42\ndata: {\"requestId\":\"req-42\",\"apiKey\":\"[redacted]\",\"detail\":\"x?token=[redacted]\",\"n\":[1,2]}\nnext: Address the server-reported MCP error before retrying.' \
    "$B" --model mock/mock-1 --mode json -p 'call:mcp__mockmcp_echo_text:{"text":"__rpcerror__"}'
# tools/call carries a progress token (progress restarts its deadline); a configured timeout is a hard cap with omp's
# next step; an expired session is re-initialized and the call retried once (omp e86bc4fe6e)
check "mcp progress token" 'Tool said: meta {"progressToken": '  "$B" --model mock/mock-1 -p 'call:mcp__mockmcp_echo_text:{"text":"__meta__"}'
check "mcp expired session" 'recovered after re-initialize'  "$B" --model mock/mock-1 -p 'call:mcp__mockmcp_echo_text:{"text":"__expired__"}'
# optional "" and {} are harness placeholders the server never sees, unless the property's schema pins "" (an enum, a
# const or a pattern accepting it: omp 351525ffe9, cce9b8edab)
python3 -I - "$T/pinmcp.json" "$ROOT/tests/e2e/mock_mcp.py" <<'PY'
import json, sys
schema = {"type": "object", "properties": {"text": {"type": "string"}, "note": {"type": "string"}, "keep": {"type": "string", "enum": ["", "a"]},
                                           "bad": {"type": "string", "pattern": "^x"}, "any": {"type": "string", "pattern": "^x?$"},
                                           "meta": {"type": "object"}}, "required": ["text"]}
json.dump({"mcpServers": {"mockmcp": {"command": "python3", "args": ["-I", sys.argv[2]],
                                      "env": {"MOCK_MCP_EXTRA_TOOL": "pin", "MOCK_MCP_EXTRA_SCHEMA": json.dumps(schema)}}}}, open(sys.argv[1], "w"))
PY
cp "$T/agent/mcp.json" "$T/mcp.json.keep"; cp "$T/pinmcp.json" "$T/agent/mcp.json"
check "mcp optional placeholders" 'args {"any": "", "keep": "", "text": "__args__"}' \
    "$B" --model mock/mock-1 --no-session -p 'call:mcp__mockmcp_pin:{"text":"__args__","note":"","keep":"","bad":"","any":"","meta":{}}'
cp "$T/mcp.json.keep" "$T/agent/mcp.json"
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s"],"timeout":1000}}}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/agent/mcp.json"
check "mcp call timeout" 'failure: timeout\nretryable: no\nmessage: Request timeout after 1000ms\nnext: Raise this server'"'"'s `timeout` (ms) in its MCP config or set OMP_MCP_TIMEOUT_MS; the request outcome is unknown.' \
    "$B" --model mock/mock-1 --mode json -p 'call:mcp__mockmcp_echo_text:{"text":"__slow__"}'
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s"]}}}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/agent/mcp.json"
# agent `mcp:` frontmatter and task.agentMcp scope a subagent's MCP servers (omp 1541f0deef, f2a53d5794)
check "agent mcp scope" $'override-none: main True | sub False False\noverride-list: main True | sub True True\noverride-other: main True | sub False True\nfrontmatter-none: main True | sub False False\nfrontmatter-override: main True | sub True True' \
    python3 -I "$ROOT/tests/e2e/agent_mcp.py" "$B" "$T/amcp" "$T/agent/models.yml" "$ROOT/tests/e2e/mock_mcp.py" "$T/req.jsonl"
# MCP results as omp's buildResult renders them: structured content as a fenced JSON block unless a text block
# carries it (an SDK {result: [...]} wrapper matching item by item: omp 3e2ba2dd2c), "Error: " lead, [Resource: uri]
check "mcp wrapped list" 'Tool said: a'  "$B" --model mock/mock-1 -p 'call:mcp__mockmcp_echo_text:{"text":"struct:list"}'
check "mcp list dedup"   'no json'  python3 -I -c 'import json,sys; r=[x for x in map(json.loads, open(sys.argv[1])) if x.get("tools")][-1]; c=[m for m in r["messages"] if m.get("role")=="tool"][-1]["content"]; print("json!" if "```json" in json.dumps(c) else "no json")' "$T/req.jsonl"
"$B" --model mock/mock-1 -p 'call:mcp__mockmcp_echo_text:{"text":"struct:obj"}' >/dev/null 2>&1 </dev/null
check "mcp structured"   $'x\n```json\n{\n  "k": 1,\n  "s": "v"\n}\n```'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 -p 'call:mcp__mockmcp_echo_text:{"text":"struct:err"}' >/dev/null 2>&1 </dev/null
check "mcp error result" $'Error: bad\n\n[Resource: mem://r]\nrt'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
"$B" --model mock/mock-1 -p 'call:mcp__mockmcp_echo_text:{"text":"struct:link"}' >/dev/null 2>&1 </dev/null
check "mcp resource link" $'[Resource: file:///r.csv (text/csv)]\nReport\nMonthly totals\n\n[Resource: file:///n.txt]\nn.txt'  python3 -I -c "$LASTMSG" "$T/req.jsonl"
# `platforms` (omp 2847f53b50): a server for other operating systems does not start unless the user enabledServers
# list names it; a list naming an unknown platform is ignored; --only-mcp / mcp.allowedServers scope a session
mkdir -p "$T/mcpplat" && cp "$T/agent/models.yml" "$T/mcpplat/"
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s"],"platforms":["aix"]}}}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/mcpplat/mcp.json"
check "mcp other platform" 'Tool mcp__mockmcp_echo_text not found'  env OMC_CODING_AGENT_DIR="$T/mcpplat" "$B" --model mock/mock-1 --no-session -p 'call:mcp__mockmcp_echo_text:{"text":"plat"}'
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s"],"platforms":["aix"]}},"enabledServers":["mockmcp"]}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/mcpplat/mcp.json"
check "mcp platform forced" 'Tool said: mcp echo: plat'  env OMC_CODING_AGENT_DIR="$T/mcpplat" "$B" --model mock/mock-1 --no-session -p 'call:mcp__mockmcp_echo_text:{"text":"plat"}'
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s"],"platforms":["windows"]}}}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/mcpplat/mcp.json"
check "mcp platform typo" 'Tool said: mcp echo: plat'  env OMC_CODING_AGENT_DIR="$T/mcpplat" "$B" --model mock/mock-1 --no-session -p 'call:mcp__mockmcp_echo_text:{"text":"plat"}'
check "mcp only-mcp other" 'Tool mcp__mockmcp_echo_text not found'  "$B" --model mock/mock-1 --no-session --only-mcp other -p 'call:mcp__mockmcp_echo_text:{"text":"only"}'
check "mcp only-mcp named" 'Tool said: mcp echo: only'  "$B" --model mock/mock-1 --no-session --only-mcp ' other, mockmcp' -p 'call:mcp__mockmcp_echo_text:{"text":"only"}'
check "mcp only-mcp help" '--only-mcp=<value>                Comma-separated MCP server names; load only these, skipping every other discovered server'  "$B" --help
# a stdio server that exits before answering is reported with its exit status (omp b45330e867)
mkdir -p "$T/mcpexit" && cp "$T/agent/models.yml" "$T/mcpexit/"
printf '{"mcpServers":{"bad":{"command":"sh","args":["-c","read x; exit 3"]}}}' > "$T/mcpexit/mcp.json"
check "mcp exit status"  'MCP server "bad" failed to connect: MCP subprocess exited with code 3 before responding'  env OMC_CODING_AGENT_DIR="$T/mcpexit" "$B" --model mock/mock-1 --no-session -p "say:x"
# also when it is gone before the request is written, which happens to some of the runs
printf '{"mcpServers":{"bad":{"command":"false"}}}' > "$T/mcpexit/mcp.json"
check "mcp exit at once" '20 MCP subprocess exited with code 1 before responding'  bash -c "for i in \$(seq 20); do OMC_CODING_AGENT_DIR='$T/mcpexit' timeout 20 '$B' --model mock/mock-1 --no-session -p say:x 2>&1 </dev/null; done | grep -oE 'MCP subprocess exited with code 1 before responding|write to bad failed.*' | sort | uniq -c"
grep -q "Mock MCP server instructions" "$T/req.jsonl" && echo "   ok  mcp instructions in prompt" || { echo "   FAIL mcp instructions"; fail=1; }
rm -f "$T/agent/mcp.json"
# mcp:// byte resources read like files under the URL (omp 578b47d077): images by content, other bytes as binary files
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s","--full","--blobs"]}}}' "$ROOT/tests/e2e/mock_mcp.py" > "$T/agent/mcp.json"
check "mcp blob image" 'read `mcp://mem://blob/logo.png?q=<question>`'  "$B" --model mock/mock-1 --no-session -p "read:mcp://mem://blob/logo.png"
check "mcp blob binary" "Tool said: [Cannot read binary file 'mcp://mem://blob/data' (6B); not valid UTF-8 text. Use ':raw' to read bytes verbatim.]"  "$B" --model mock/mock-1 --no-session -p "read:mcp://mem://blob/data"
# a bare mcp:// lists every connected server's resources and templates (omp 7b1236c60a)
check "mcp bare list" $'Tool said: MCP resources (read one with mcp://<uri>; fill a template\'s {placeholders} first):\n  mem://notes (mockmcp)'  "$B" --model mock/mock-1 --no-session -p "read:mcp://"
rm -f "$T/agent/mcp.json"
# MCP OAuth: discovery -> dynamic registration -> PKCE code (curl plays the browser) -> bearer token
OPORT=$((PORT + 1)); python3 -I "$ROOT/tests/e2e/mock_mcp_oauth.py" $OPORT & OPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$OPORT) 2>/dev/null && break; sleep 0.1; done
printf '{"mcpServers":{"oa":{"type":"http","url":"http://127.0.0.1:%s/mcp"}}}' $OPORT > "$T/agent/mcp.json"
check "mcp oauth needed" "Warning: MCP server \"oa\" failed to connect: HTTP 401: {\"error\": \"unauthorized\"} [WWW-Authenticate: Bearer resource_metadata=\"http://127.0.0.1:$OPORT/.well-known/oauth-protected-resource/mcp\", scope=\"mcp.read offline_access\"]"  bash -c "'$B' --model mock/mock-1 -p 'say:x' </dev/null 2>&1"
( sleep 20 | OMC_NO_BROWSER=1 "$B" mcp login oa > "$T/mcplogin.log" 2>&1 ) & LPID=$!
for _ in $(seq 100); do grep -q "authorize?" "$T/mcplogin.log" 2>/dev/null && break; sleep 0.1; done
curl -s -L -o /dev/null "$(grep -o 'http://127.0.0.1:[0-9]*/authorize?[^ ]*' "$T/mcplogin.log" | head -1)"
for _ in $(seq 100); do kill -0 $LPID 2>/dev/null || break; sleep 0.1; done
check "mcp oauth login" "Authorized oa"  cat "$T/mcplogin.log"
check "mcp oauth tool"  "authorized as tok-1"  "$B" --model mock/mock-1 -p 'call:mcp__oa_whoami:{}'
check "mcp oauth list"  "[oauth: logged in]"  "$B" mcp list
python3 -I -c 'import json,sys; p=sys.argv[1]; d=json.load(open(p)); [v.update(expires=1) for k,v in d.items() if k.startswith("mcp:")]; json.dump(d,open(p,"w"))' "$T/agent/auth.json"
check "mcp oauth refresh" "authorized as tok-2"  "$B" --model mock/mock-1 -p 'call:mcp__oa_whoami:{}'
# a stored login that can no longer authorize a request is not sent: an expired one whose lifetime the token endpoint
# named and that holds no refresh token, and one its authorization server refused on refresh (cleared, and reported by
# the next process too); the server, refusing the credential-less connect, reports the login (omp 2d154512cc, a84e70c233)
MCPROW='import json,sys; p=sys.argv[1]; d=json.load(open(p)); [v.update(json.loads(sys.argv[2])) for k,v in d.items() if k.startswith("mcp:")]; json.dump(d,open(p,"w"))'
python3 -I -c "$MCPROW" "$T/agent/auth.json" '{"expires":1,"refresh":"","expiresInferred":false}'
check "mcp oauth expired" 'Warning: MCP server "oa" failed to connect: MCP OAuth login expired at 1970-01-01T00:00:00.001Z and holds no refresh token to renew it; log in again'  "$B" --model mock/mock-1 -p 'say:x'
python3 -I -c "$MCPROW" "$T/agent/auth.json" '{"refresh":"ref-dead","expiresInferred":true}'
check "mcp oauth refused" 'Warning: MCP server "oa" failed to connect: MCP OAuth login was refused by its authorization server on refresh and has been cleared; log in again'  "$B" --model mock/mock-1 -p 'say:x'
check "mcp oauth refused kept" 'failed to connect: MCP OAuth login was refused by its authorization server on refresh and has been cleared'  "$B" --model mock/mock-1 -p 'say:x'
# a closed registration endpoint (403) names the endpoint, the status and the body's first line (omp d08f8f6c09)
printf '{"mcpServers":{"dn":{"type":"http","url":"http://127.0.0.1:%s/deny/mcp"}}}' $OPORT > "$T/agent/mcp.json"
check "mcp oauth dcr rejected" "OAuth provider requires client_id, and dynamic client registration was rejected (POST http://127.0.0.1:$OPORT/deny/register → HTTP 403 — Forbidden). The server likely restricts registration to pre-approved clients."  env OMC_NO_BROWSER=1 "$B" mcp login dn
kill $OPID $LPID 2>/dev/null; rm -f "$T/agent/mcp.json"
# persistent bash: state survives across calls in one session
check "bash persists"  "FOO=kept"  bash -c "( printf '%s\n' '{\"id\":\"1\",\"type\":\"prompt\",\"message\":\"bash:export FOO=kept\"}'; sleep 2; printf '%s\n' '{\"id\":\"2\",\"type\":\"prompt\",\"message\":\"bash:echo FOO=\$FOO\"}'; sleep 2 ) | '$B' --model mock/mock-1 --mode rpc"
check "bash exit code" "[exit code 3]"  "$B" bash 'exit 3'
# plan mode: read-only gating (approval checks below)
check "plan blocks"    "working tree is read-only"  "$B" --model mock/mock-1 --plan-mode -p "write:real.txt:x"
# eval (python kernel) when python3 is available
if command -v python3 >/dev/null; then
    check "eval python"    "Tool said: 42"  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"6*7"}'
    # cells are `<cell-N>` in linecache (inspect.getsource, numbered frames); wait() refuses a number (omp 325470758a, c4d4c72cd2)
    check "eval cell source" $'Tool said: def g():\n    return 41'  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"import inspect\ndef g():\n    return 41\nprint(inspect.getsource(g))"}'
    check "eval cell frames" $'Traceback (most recent call last):\n  File "<cell-4>", line 1, in <module>\n    1/0'  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"1/0"}'
    check "eval wait number" "TypeError: wait() takes agent or completion handles; it is not a sleep."  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"wait(3)"}'
    # a leading // or /* */ comment preamble is blanked, keeping line numbers (omp a17519a489); a stray `await` on a
    # synchronous prelude helper is dropped unless the cell rebinds the name (omp 74e40bc198)
    check "eval c comments" $'Tool said: Traceback (most recent call last):\n  File "<cell-4>", line 3, in <module>\n    1/0'  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"// setup\n/* note */\n1/0"}'
    check "eval sync await" "Tool said: 'hi\\n'"  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"r = await sh(\"echo hi\")\nr"}'
    # a timeout that moves under the 1-3600 s range or tools.maxTimeout leads the result (omp eval.ts timeoutNotice)
    check "eval timeout clamp" $'Tool said: [timeout clamped: 5000s \u2192 3600s]\n\n42'  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"6*7","timeout":5000}'
    # a Python kernel sees an allowlisted environment plus eval.envPassthrough names/prefixes; provider keys never
    # (omp eval/py/runtime.ts filterEnv, 2847f53b50)
    printf 'eval:\n  envPassthrough:\n    names: [PASS_ME, OPENAI_API_KEY]\n    prefixes: [ATRIUM_]\n' > "$T/agent/config.yml"
    check "eval env filter" "Tool said: None None y z PI1 True"  env OPENAI_API_KEY=sk-x OTHER_SECRET=s PASS_ME=y ATRIUM_A=z PI_FOO=PI1 "$B" --model mock/mock-1 --no-session -p 'call:eval:{"language":"py","code":"import os; print(os.environ.get(\"OPENAI_API_KEY\"), os.environ.get(\"OTHER_SECRET\"), os.environ.get(\"PASS_ME\"), os.environ.get(\"ATRIUM_A\"), os.environ.get(\"PI_FOO\"), \"PATH\" in os.environ)"}'
    rm -f "$T/agent/config.yml"
    # sh(): a command run to completion on the eval session's shell; a failure raises ShellError (omp d013a0a269)
    check "eval sh"        "Tool said: 'hi\\n/tmp\\n' 3 'bad\\n'"  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"x = sh(\"cd /tmp && echo hi; pwd\")\ntry:\n    sh(\"echo bad; exit 3\")\nexcept ShellError as e:\n    print(repr(x), e.exit_code, repr(e.output))"}'
    # the bridge (omp 3967d6bcc6, 6b4d6f3122): a FREEFORM tool takes its raw text (`tool.apply_patch(...)` is edit's
    # wire alias), a program's `:raw` read comes back whole, checkpoint/rewind/yield are refused
    check "eval freeform"  $'Tool said: [ev-ap.txt]\n1:hi'  env PI_EDIT_VARIANT=apply_patch "$B" --model mock/mock-1 --no-session -p 'call:eval:{"language":"py","code":"print(await tool.apply_patch(\"*** Begin Patch\\n*** Add File: ev-ap.txt\\n+hi\\n*** End Patch\"))"}'
    seq 4000 > ev-big.txt
    check "eval raw whole" "Tool said: 4000 4000"  "$B" --model mock/mock-1 --no-session -p 'call:eval:{"language":"py","code":"x = await tool.read({\"path\":\"ev-big.txt:raw\"})\nprint(len(x.splitlines()), len(read(\"ev-big.txt\").splitlines()))"}'
    printf "checkpoint:\n  enabled: true\n" > "$T/agent/config.yml"
    check "eval no checkpoint" 'ERR `checkpoint` cannot run through the eval bridge; call the direct `checkpoint` tool.'  "$B" --model mock/mock-1 --no-session -p 'call:eval:{"language":"py","code":"try:\n    await tool.checkpoint({\"goal\":\"g\"})\nexcept Exception as e:\n    print(\"ERR\", e)"}'
    rm -f "$T/agent/config.yml" ev-big.txt ev-ap.txt
    # a kernel that exits during startup says why: its exit code and the end of its stderr (omp af92dbc0b2)
    # (it passes the 3.9+ version probe, omp 3967d6bcc6, then dies starting the kernel)
    printf '#!/bin/sh\ncase "$*" in *version_info*) exit 0;; esac\necho "no module named boom" >&2\nexit 3\n' > "$T/fakepy" && chmod +x "$T/fakepy"
    printf "python:\n  interpreter: $T/fakepy\n" > "$T/agent/config.yml"
    check "eval init exit" "Python kernel init failed: Python kernel exited with code 3; its last stderr output: no module named boom"  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"1"}'
    rm -f "$T/agent/config.yml"
    # eval helpers: completion/wait, judge, judge_batch (drain/iter/attach/cancel/min_ok), budget, timeouts, help://eval docs
    python3 -I "$ROOT/tests/e2e/eval_client.py" "$B" || fail=1
fi
# checkpoint / rewind (off by default: checkpoint.enabled)
printf "checkpoint:\n  enabled: true\n" > "$T/agent/config.yml"
check "rewind"         "Rewinding to checkpoint"  bash -c "( for m in 'call:checkpoint:{\"goal\":\"g\"}' 'read:a/b.txt' 'call:rewind:{\"report\":\"done\"}'; do python3 -c 'import json,sys; print(json.dumps({\"id\":\"x\",\"type\":\"prompt\",\"message\":sys.argv[1]}))' \"\$m\"; sleep 2; done ) | '$B' --model mock/mock-1 --mode rpc"
rm -f "$T/agent/config.yml"
# ast_grep structural search (off by default: astGrep.enabled)
printf "astGrep:\n  enabled: true\n" > "$T/agent/config.yml"
printf 'function f(a) {\n  console.log(a, 1);\n  if (q == q) {}\n}\n' > s.ts
check "ast_grep"       '$A = q'  "$B" --model mock/mock-1 -p 'call:ast_grep:{"pat":"$A == $A","path":"s.ts"}'
check "ast_grep root"  'Tool said: Refusing to search the filesystem root `/`.'  "$B" --model mock/mock-1 -p 'call:ast_grep:{"pat":"x","path":"/tmp/.."}'
rm -f "$T/agent/config.yml"
# find: jfind cascade through the judge role (off by default: find.enabled)
printf "find:\n  enabled: on\n" > "$T/agent/config.yml"
mkdir -p fnd && printf 'int parse_token(const char *raw) {\n  return raw[0];\n}\n' > fnd/tok.c && printf 'int other(void) { return 1; } /* FAILJUDGE */\n' > fnd/fail.c
check "find hits"      $'1 hit(s) for "where are tokens parsed" in fnd/ (\xcf\x84 0.20), strongest first\npartial: 2 of 4 judge requests failed; unjudged files may still match\n\nfnd/tok.c  1.00  3 lines judged\n  fnd/tok.c:1-3  1.00  int parse_token(const char *raw) {\n\nlisted 2 \xc2\xb7 scored 2 filenames \xc2\xb7 read 2 files' "$B" --model mock/mock-1 -p 'call:find:{"query":"where are tokens parsed","grep_keywords":["parse_token"],"path":"fnd"}'
# find's deadline: the hits verified before it come back marked partial; none verified is an error naming the phase
mkdir -p fnd2 && printf 'int parse_token(const char *raw) {\n  return raw[0];\n}\n' > fnd2/tok.c && printf 'int parse_tokens_slow(void) { return 1; } /* STALLVERIFY */\n' > fnd2/stall.c
check "find deadline"  "partial: timed out after 3.0s with 1 of 2 passages verified; unverified files may still match. Narrow \`path\` for a complete search."  env OMC_FIND_TIMEOUT_MS=3000 "$B" --model mock/mock-1 -p 'call:find:{"query":"where are tokens parsed","grep_keywords":["parse_token"],"path":"fnd2"}'
# find.timeoutMs sets that budget (omp 82baa3329d)
printf "find:\n  enabled: on\n  timeoutMs: 3000\n" > "$T/agent/config.yml"
check "find timeout setting"  "partial: timed out after 3.0s with 1 of 2 passages verified"  "$B" --model mock/mock-1 -p 'call:find:{"query":"where are tokens parsed","grep_keywords":["parse_token"],"path":"fnd2"}'
printf "find:\n  enabled: on\n" > "$T/agent/config.yml"
rm -f fnd2/tok.c
# find.hitThreshold sets the hit cutoff; find.verifyModel answers verification ahead of the judge role (omp 3dd907fb25, 904824b03a)
printf "find:\n  enabled: on\n  hitThreshold: 1\n  verifyModel: mock/mock-2\n" > "$T/agent/config.yml"
: > "$T/req.jsonl"
check "find threshold" $'(\xcf\x84 1.00), strongest first'  "$B" --model mock/mock-1 -p 'call:find:{"query":"where are tokens parsed","grep_keywords":["parse_token"],"path":"fnd"}'
check "find verify model" "verify=mock-2"  python3 -I -c 'import json,sys
ms=[json.loads(l).get("model") for l in open(sys.argv[1]) if "This passage only mentions" in l]
print("verify=" + (ms[0] if ms else "none"))' "$T/req.jsonl"
printf "find:\n  enabled: on\n" > "$T/agent/config.yml"
check "find deadline, no hits" 'find timed out after 2.0s at "verifying 1 passages in 1 files", before any hit was verified. Narrow `path` to a smaller tree, or use grep.'  env OMC_FIND_TIMEOUT_MS=2000 "$B" --model mock/mock-1 -p 'call:find:{"query":"where are tokens parsed","grep_keywords":["parse_token"],"path":"fnd2"}'
# an explicitly named file is judged whole (no filename or sketch wave) or refused (omp 56962c8327)
check "find one file"  $'fnd/tok.c  1.00  3 lines judged\n  fnd/tok.c:1-3  1.00  int parse_token(const char *raw) {\n\nlisted 1 \xc2\xb7 scored 0 filenames \xc2\xb7 read 1 files'  "$B" --model mock/mock-1 -p 'call:find:{"query":"where are tokens parsed","grep_keywords":["parse_token"],"path":"fnd/tok.c"}'
check "find one file, long line"  'Tool said: find cannot judge the whole explicit file: a line exceeds the 8.0KB passage limit'  bash -c "head -c 9000 /dev/zero | tr '\\0' x > fnd3.txt; '$B' --model mock/mock-1 -p 'call:find:{\"query\":\"x\",\"grep_keywords\":[\"x\"],\"path\":\"fnd3.txt\"}' </dev/null; rm -f fnd3.txt"
check "find one file, too big"  'Tool said: find cannot judge the whole explicit file: exceeds the 320.0KB read limit'  bash -c "yes 'int parse_token(void);' | head -c 400000 > fnd3.c; '$B' --model mock/mock-1 -p 'call:find:{\"query\":\"x\",\"grep_keywords\":[\"x\"],\"path\":\"fnd3.c\"}' </dev/null; rm -f fnd3.c"
check "find empty"     '`query` must be a non-empty description'  "$B" --model mock/mock-1 -p 'call:find:{"query":"  ","grep_keywords":[]}'
rm -f "$T/agent/config.yml"
# toolInterceptor (omp 82e74d45c8): a pattern rule blocks at once, a question rule asks the judge (the mock answers
# YES when the state says yes), a rule whose suggestedTool is not active never fires; the default rules cover eval
printf 'toolInterceptor:\n  enabled: true\n  rules:\n    - tools: bash\n      pattern: "rm -rf"\n      message: Use trash instead.\n      suggestedTool: bash\n    - tools: [ba*]\n      question: Does this command delete files?\n      message: Asked the judge.\n' > "$T/agent/config.yml"
check "interceptor pattern"  $'Tool said: Tool "bash" is blocked by tool policy.\nReason: Use trash instead. (Suggested tool: `bash`)'  "$B" --model mock/mock-1 -p 'call:bash:{"command":"echo rm -rf x"}'
check "interceptor judge"  $'Tool said: Tool "bash" is blocked by tool policy.\nReason: Asked the judge.'  "$B" --model mock/mock-1 -p 'call:bash:{"command":"echo yes"}'
check "interceptor pass"  'Tool said: fine'  "$B" --model mock/mock-1 -p 'call:bash:{"command":"echo fine"}'
printf 'toolInterceptor:\n  enabled: true\n' > "$T/agent/config.yml"
check "interceptor default"  $'Tool said: Tool "eval" is blocked by tool policy.\nReason: Do not use `eval` to run standalone shell commands; use the `bash` tool directly.'  "$B" --model mock/mock-1 -p 'call:eval:{"language":"py","code":"print(sh(\"echo yes\"))"}'
rm -f "$T/agent/config.yml"
check "ast_edit stage" "(proposed) 1 replacement" "$B" --model mock/mock-1 -p 'call:ast_edit:{"ops":[{"pat":"console.log($$$X)","out":"log($$$X)"}],"paths":["s.ts"]}'
# debug tool (DAP) against a scripted mock adapter
printf 'debug:\n  adapters:\n    mockdap:\n      command: python3\n      args: ["-I", "%s"]\n      fileTypes: [".mock"]\n' "$ROOT/tests/e2e/mock_dap.py" > "$T/agent/config.yml"
touch prog.mock
check "debug session"  "x = 60"  bash -c "( for m in 'call:debug:{\"action\":\"launch\",\"program\":\"prog.mock\"}' 'call:debug:{\"action\":\"set_breakpoint\",\"file\":\"prog.mock\",\"line\":5}' 'call:debug:{\"action\":\"continue\"}' 'call:debug:{\"action\":\"step_over\"}' 'call:debug:{\"action\":\"variables\",\"variable_ref\":7}'; do python3 -c 'import json,sys; print(json.dumps({\"id\":\"x\",\"type\":\"prompt\",\"message\":sys.argv[1]}))' \"\$m\"; sleep 2; done ) | '$B' --model mock/mock-1 --mode rpc"
rm -f "$T/agent/config.yml"
# ssh:// internal URLs through a fake ssh client that runs the remote command locally
printf 'remote one\nremote two\n' > "$T/remote.txt"
printf '{"hosts":{"box":{"host":"localhost","username":"me","description":"test box"}}}' > ssh.json
check "ssh hosts"      "[box](ssh://box/)"  env PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "read:ssh://"
# ~/.ssh/config Host aliases (Include followed; wildcards, negations skipped) join the host index; ssh.json wins on a
# clash (omp 2cbe2f5f46)
mkdir -p "$T/sshhome/.ssh/conf.d" && printf 'Host cfgalias box *.corp !neg\n  HostName 10.0.0.1\nInclude conf.d/*.conf\n' > "$T/sshhome/.ssh/config"
printf 'Host included\n' > "$T/sshhome/.ssh/conf.d/a.conf"
check "ssh config hosts" $'- [box](ssh://box/) — `me@localhost` (test box)\n- [cfgalias](ssh://cfgalias/)\n- [included](ssh://included/)'  env HOME="$T/sshhome" PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "read:ssh://"
check "ssh read sel"   "2:remote two"       env PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "read:ssh://box$T/remote.txt:2"
# ssh.multiplexing: false passes no ControlMaster/ControlPath/ControlPersist (omp #17532)
printf 'ssh:\n  multiplexing: false\n' > "$T/agent/config.yml"
env FAKE_SSH_ARGV="$T/sshargv" PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "read:ssh://box$T/remote.txt:2" </dev/null >/dev/null 2>&1
rm -f "$T/agent/config.yml"
check "ssh no multiplexing" "plain"  bash -c 'grep -q ControlMaster "$0" && echo multiplexed || echo plain' "$T/sshargv"
env FAKE_SSH_ARGV="$T/sshargv2" PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "read:ssh://box$T/remote.txt:2" </dev/null >/dev/null 2>&1
check "ssh multiplexing" "ControlMaster=auto"  cat "$T/sshargv2"
# a directory listing's script goes to the remote shell over stdin (fish/csh login shells, omp 34bcf8dde8)
mkdir -p "$T/sshlsd/inner"
check "ssh listing"    "inner/"  env PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "read:ssh://box$T/sshlsd/"
check "ssh write"      "Successfully wrote 7 bytes to ssh://box"    env PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "call:write:{\"path\":\"ssh://box$T/sub/w.txt\",\"content\":\"via ssh\"}"
check "ssh write file" "via ssh"            cat "$T/sub/w.txt"
# a read projection written to a new remote file would be an incomplete copy (omp 4719ce36c0); over a longer one it is refused
SSHPROJ='remote one\n\n[Showing lines 1-1 of 60. Use :2- to continue]'
check "ssh projection new" "from an incomplete read projection: the content ends with an omp read truncation notice, so the new file would be missing the omitted content and contain the notice."  env PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "call:write:{\"path\":\"ssh://box$T/sub/newproj.txt\",\"content\":\"$SSHPROJ\"}"
check "ssh projection over" "Refusing to overwrite"  env PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "call:write:{\"path\":\"ssh://box$T/remote.txt\",\"content\":\"$SSHPROJ\"}"
check "ssh edit refused" 'is written through `write`, not edited'  env PI_EDIT_VARIANT=replace PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "call:edit:{\"path\":\"ssh://box$T/sub/w.txt\",\"old_string\":\"via ssh\",\"new_string\":\"replaced over ssh\"}"
check "ssh file kept"  "via ssh"            cat "$T/sub/w.txt"
check "ssh override"   "overrides are not allowed"  env PATH="$ROOT/tests/e2e/bin:$PATH" "$B" --model mock/mock-1 -p "read:ssh://me@box/etc/hosts"
rm -f ssh.json
# goal mode over RPC: hidden context, auto-continuation (stops on no progress), completion, resume pauses
printf 'goal:\n  continuationModes: ["rpc"]\n' > "$T/agent/config.yml"
check "goal continue"  '"customType":"goal-continuation"'  bash -c "( echo '{\"id\":\"g\",\"type\":\"goal\",\"op\":\"create\",\"objective\":\"Ship it\"}'; sleep 0.5; echo '{\"id\":\"1\",\"type\":\"prompt\",\"message\":\"bash:echo step\"}'; sleep 4 ) | '$B' --model mock/mock-1 --mode rpc"
check "goal resumed paused" '"status":"paused"'  bash -c "( echo '{\"id\":\"s\",\"type\":\"goal\",\"op\":\"get\"}'; sleep 1 ) | '$B' --model mock/mock-1 -c --mode rpc"
check "goal complete"  'Status: complete'  bash -c "( echo '{\"id\":\"r\",\"type\":\"goal\",\"op\":\"resume\"}'; sleep 0.5; echo '{\"id\":\"1\",\"type\":\"prompt\",\"message\":\"call:goal:{\\\"op\\\":\\\"complete\\\"}\"}'; sleep 3 ) | '$B' --model mock/mock-1 -c --mode rpc"
# a goal whose token budget is spent stays budget-limited across pause/resume (omp f00126007d)
GSR=$( ( echo '{"id":"g","type":"goal","op":"create","objective":"Tiny budget","token_budget":1}'; sleep 0.5; echo '{"id":"1","type":"prompt","message":"say:spend"}'; sleep 2; echo '{"id":"p","type":"goal","op":"pause"}'; sleep 0.3; echo '{"id":"r","type":"goal","op":"resume"}'; sleep 0.5 ) | timeout 20 "$B" --model mock/mock-1 --no-session --mode rpc 2>&1 | python3 -I -c '
import json,sys
for l in sys.stdin:
    try: o=json.loads(l)
    except Exception: continue
    if o.get("id")=="r" and o.get("type")=="response": print("resume status", o["data"]["goal"]["status"])' )
check "goal spent resume status" "resume status budget-limited"  echo "$GSR"
# the goal tool's pause op stops continuation while blocked on the user (omp e86bc4fe6e)
check "goal pause op"  'Status: paused'  bash -c "( echo '{\"id\":\"g\",\"type\":\"goal\",\"op\":\"create\",\"objective\":\"Wait for the user\"}'; sleep 0.5; echo '{\"id\":\"1\",\"type\":\"prompt\",\"message\":\"call:goal:{\\\"op\\\":\\\"pause\\\"}\"}'; sleep 3 ) | timeout 20 '$B' --model mock/mock-1 --no-session --mode rpc"
# goal-tool.ts: a completed goal's budget report is in the details too (the card's Report section); a dropped one is still shown
GTR=$( ( echo '{"id":"g","type":"goal","op":"create","objective":"Small task","token_budget":5000}'; sleep 0.5; echo '{"id":"1","type":"prompt","message":"call:goal:{\"op\":\"complete\"}"}'; sleep 2; echo '{"id":"h","type":"goal","op":"create","objective":"Never mind"}'; sleep 0.5; echo '{"id":"2","type":"prompt","message":"call:goal:{\"op\":\"drop\"}"}'; sleep 2 ) | timeout 20 "$B" --model mock/mock-1 --no-session --mode rpc 2>&1 | python3 -I -c '
import json,sys
for l in sys.stdin:
    try: o=json.loads(l)
    except Exception: continue
    if o.get("type")=="tool_execution_end":
        r=o["result"]; d=r["details"]; t=r["content"][0]["text"]; rep=d["completionBudgetReport"]
        print(d["op"], list(d), d["goal"]["status"], bool(rep) and rep.startswith("Goal achieved. Report final budget usage to the user: tokens used: ") and t.endswith("\n\n"+rep), repr(t.split("Tokens")[0]))' )
check "goal tool results" "complete ['op', 'goal', 'remainingTokens', 'completionBudgetReport'] complete True 'Goal: Small task\\nStatus: complete\\n'
drop ['op', 'goal', 'remainingTokens', 'completionBudgetReport'] dropped False 'Goal: Never mind\\nStatus: dropped\\n'"  echo "$GTR"
rm -f "$T/agent/config.yml"
# advisor: shadow model reviews the turn, its concern continues the run as an <advisory>
# omp resolves the advisor only through the `advisor` role (no fallback to the session model)
printf 'advisor:\n  enabled: true\nmodelRoles:\n  advisor: mock/mock-1\n' > "$T/agent/config.yml"
check "advisor note"   "acknowledged advisory"  "$B" --model mock/mock-1 --no-session -p "bash:echo ADVISE_ME"
rm -f "$T/agent/config.yml"
# RPC: host-implemented tools, tree navigation, paging
check "rpc host tool"  "Tool said: host says hi"  python3 -I "$ROOT/tests/e2e/rpc_client.py" "$B"
check "rpc navigate"   '"editorText": "second"'   python3 -I "$ROOT/tests/e2e/rpc_client.py" "$B"
# set_todos commits the list outside the todo tool: a todo_updated event before the response (omp 664faef090)
check "rpc todo_updated" 'todo_updated [{"name": "P", "tasks": [{"content": "a", "status": "pending"}]}] before response' python3 -I "$ROOT/tests/e2e/rpc_client.py" "$B"
check "rpc host exclusive"  "host exclusive ok"  python3 -I "$ROOT/tests/e2e/host_exclusive_rpc.py" "$B"
# one message's tool calls start together; each waits only on the earlier calls it depends on (omp f972b51d69)
check "batch order"  $'read after bash: ok\nbash beside bash: parallel, one copied\nwrite after bash: c | ok'  python3 -I "$ROOT/tests/e2e/batch_order.py" "$B" "$T/req.jsonl"
# branch summary on navigation (WP-8): omp's branch_summary entry at the new leaf and summarizer request
check "branch summary entry" $'summary leaf True fromId parent True\nsummary "User explored another conversation branch, then returned here.\\nExploration summary:plain answer"\ndetails {"readFiles": [], "modifiedFiles": []} fromExtension False' python3 -I "$ROOT/tests/e2e/rpc_tree.py" "$B" "$T/req.jsonl"
check "branch summary request" 'request "<conversation>\n\n\nAssistant: plain answer\n</conversation>\n\nYou MUST create a structured summary' python3 -I "$ROOT/tests/e2e/rpc_tree.py" "$B" "$T/req.jsonl"
check "branch messages skill" "['/skill:demo go now', 'after']" python3 -I "$ROOT/tests/e2e/rpc_tree.py" "$B" "$T/req.jsonl" skill
# plan mode without a review surface: `propose` auto-approves (ACP-without-elicitation semantics)
check "plan propose"   'Tool said: Plan approved at local://retry-plan.md. Plan mode exited; proceed with the implementation.' python3 -I "$ROOT/tests/e2e/plan_rpc.py" "$B" --plan-mode
check "plan propose dispatch" '"toolCommands": [{"args": {"title": "retry"}, "exitCode": 0, "inner": {"planExists": true, "planFilePath": "local://retry-plan.md", "title": "retry"}, "mode": "execute", "tier": "read", "tool": "propose"}]' python3 -I "$ROOT/tests/e2e/plan_rpc.py" "$B" --plan-mode
# a `propose` waiting on the user's verdict holds bash's foreground window and pauses the deadline (omp 5eaae4803a,
# 83922ad416); the call's 2 s deadline leaves a 1 s window
check "acp propose wait" "propose wait ok"  python3 -I "$ROOT/tests/e2e/acp_propose_wait.py" "$B"
# the plan mode rules ride as a hidden per-prompt developer message (`plan-mode-context`), never in the system prompt,
# never persisted, and leave live history once plan mode ends (omp c228352c6e)
: > "$T/req.jsonl"; python3 -I "$ROOT/tests/e2e/plan_rpc.py" "$B" --plan-mode >/dev/null 2>&1 </dev/null
check "plan context message" "first True system False last False persisted False"  python3 -I -c '
import glob,json,os,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
rs=[r for r in rs if r.get("tools")]
has=lambda m: "Plan mode active." in json.dumps(m)
first=any(m.get("role")!="system" and has(m) for m in rs[0]["messages"][1:])
system=any(has(r["messages"][0]) for r in rs)
last=any(has(m) for m in rs[-1]["messages"])
f=max(glob.glob(sys.argv[2]+"/agent/sessions/*/*.jsonl"), key=os.path.getmtime)
print("first %s system %s last %s persisted %s" % (first, system, last, "plan-mode-context" in open(f).read()))' "$T/req.jsonl" "$T"
# omp 5fd26783af: the approval is recorded, so a resumed session trusts only an approved plan as its reference
check "plan approval entry" '"mode":"none","data":{"approvedPlanFilePath":"local://retry-plan.md"}' bash -c 'grep -ho "\"mode\":\"none\",\"data\":{[^}]*}" $(ls -t "$0"/agent/sessions/*/*.jsonl | head -1)' "$T"
check "plan propose off" 'No plan is awaiting approval' python3 -I "$ROOT/tests/e2e/plan_rpc.py" "$B"
check "plan ends at new"  'plan new ok' python3 -I "$ROOT/tests/e2e/plan_new_rpc.py" "$B" "$T/req.jsonl"
# `/plan on|off` over RPC, approved by the host through an approval select naming the plan file (omp 50c7d024db)
check "plan over rpc" $'state False\non [\'Plan mode on.\'] True\non again [\'Plan mode on.\'] True\nrequest True [\'Approve and execute\', \'Refine plan\'] True "Approve plan \\"retry\\" and start implementation?\\n\\n# Retry plan\\n\\n## Steps\\n\\n1. Add retry.\\n"\nrefined "The user did not approve plan retry. Plan mode stays on.\\nReply in one short sentence that you will wait for their feedback, then end your turn. Do not call `ask` or `propose` until the user writes again; then update the plan from their message.\\n" True\ndismissed True True\napproved True False\noff [\'Plan mode off.\'] False\ntoggle [\'Plan mode on.\'] True\nnew session False' python3 -I "$ROOT/tests/e2e/plan_host_rpc.py" "$B" --no-session
check "rpc prompt after builtin" "prompts after a builtin ok" python3 -I "$ROOT/tests/e2e/rpc_prompt_after_builtin.py" "$B"
# --plan-yolo: plan phase first, approved on the first propose, then implemented on the hand-off model
check "plan yolo"      '"wallTimeNoticeEmitted": false} Plan approved. Implementing now with mock-1.' python3 -I "$ROOT/tests/e2e/plan_rpc.py" "$B" --plan-yolo --plan-yolo-into mock/mock-1
check "plan yolo into" '--plan-yolo-into requires --plan-yolo' "$B" --model mock/mock-1 --plan-yolo-into mock/mock-1 -p hi
check "plan yolo model" 'Model "nope/none" not found' "$B" --model mock/mock-1 --plan-yolo --plan-yolo-into nope/none -p hi
# /loop and /goal over RPC (omp 3c9222b864, 344e067a8a, d598746b27, 6e6bc804a1)
check "rpc loop goal"  "loop goal ok"             python3 -I "$ROOT/tests/e2e/rpc_loop_goal.py" "$B"
# btw.inject is on by default (omp 9316056c9b): an omitted `inject` follows it, `inject: false` in the config turns it off
check "rpc btw inject setting" "btw ok"           python3 -I "$ROOT/tests/e2e/rpc_btw.py" "$B" setting-on
printf 'btw:\n  inject: false\n' > "$T/agent/config.yml"
check "rpc btw"        "btw ok"                   python3 -I "$ROOT/tests/e2e/rpc_btw.py" "$B"
check "rpc predict_prompt" "predict ok"           python3 -I "$ROOT/tests/e2e/rpc_predict.py" "$B"
rm -f "$T/agent/config.yml"
# WP-22: RPC subagent frames / commands, persisted subagent transcripts
check "rpc subagents"  $'level {\'level\': \'events\'}\nstarted task True 0 True\nlisted 1 True running task\nsteer True\nprogress True True slow:2:first answer\nevent True True\ncompleted True\nafter 0\ntranscript 0 True False user True True True\ntail True 0\nreset True 0\ncancel {\'cancelled\': True}\naborted True\ncancel again {\'cancelled\': False}\nlevel off {\'level\': \'off\'}' python3 -I "$ROOT/tests/e2e/rpc_subagents.py" "$B"
# task.maxIdleAgents parks the longest-idle finished subagents past the cap; a message revives them (omp 3308f53110)
check "rpc idle cap"   "idle cap ok"  python3 -I "$ROOT/tests/e2e/rpc_idle_cap.py" "$B" "$T/agent-ic"
# task.agentCacheRetentionOverrides is validated at spawn with omp's message (omp a6d59f7a2d)
mkdir -p "$T/agent-cr" && cp "$T/agent/models.yml" "$T/agent-cr/" && printf 'task:\n  agentCacheRetentionOverrides:\n    task: forever\n' > "$T/agent-cr/config.yml"
OMC_CODING_AGENT_DIR="$T/agent-cr" timeout 60 "$B" --model mock/mock-1 --no-session -p 'call:task:{"context":"ctx","tasks":[{"task":"say:child"}]}' </dev/null >/dev/null 2>&1
check "cache retention override" "Invalid cache retention for task.agentCacheRetentionOverrides.task: forever. Expected one of: auto, short, long, none."  tail -1 "$T/req.jsonl"
# a task cancelled while it waits for a task.maxConcurrency permit settles and stops counting as running (omp 72eaa5c790)
check "task unstarted settle" "stale running False"  python3 -I "$ROOT/tests/e2e/task_unstarted.py" "$B" "$T/agent-tu" "$T/agent/models.yml"
# /shake elide drops an older turn's thinking whole and saves it to the artifact; the protected tail keeps its own (omp 276b053c4c)
check "shake thinking" $'Shook 1 thinking block (~1500 tokens freed).\nold False True\ntail True\ntranscript True\nartifact True'  python3 -I "$ROOT/tests/e2e/shake_thinking.py" "$B" "$T/shk"
# task.pendingJobs: handoff passes a finished subagent's background bash job to its parent; block reminds (omp b21bae3d38)
check "pending jobs"   $'handoff True True\nblock True'  python3 -I "$ROOT/tests/e2e/pending_jobs.py" "$B" "$T/agent-pj" "$T/agent/models.yml" "$T/req.jsonl"
# WP-22b: parent waits on background subagents (awaitingAsyncWork, deferred session_settled), nested settle, advisories, <id>.md
check "rpc async wait" $'advisories True True\nfirst end False True\nprompt_result False\ndelivery True custom True agent background job delivery completed\nlast end True True\nwake prompt_results 0\nnested waited True\noutput md True True\nsubagent request True True True True'  python3 -I "$ROOT/tests/e2e/rpc_async_wait.py" "$B" "$T/req.jsonl"
# RPC wire parity (omp modes/rpc): framing v1/v2, messageId + delta, session events, response shapes, async bash,
# ask / approval dialogs over extension_ui_request
check "rpc wire"       "rpc wire ok"              python3 -I "$ROOT/tests/e2e/rpc_wire.py" "$B"
# message queue: steering / follow-ups sent mid-run are delivered one per turn (steeringMode/followUpMode
# one-at-a-time), steering first; "all" folds the queued steering into one turn
qrun() { # extra-commands...
    ( echo '{"id":"1","type":"prompt","message":"slow:1.5:x"}'; sleep 0.4
      for c in "$@"; do echo "$c"; done
      echo '{"id":"s1","type":"steer","message":"s1"}'; echo '{"id":"s2","type":"steer","message":"s2"}'
      echo '{"id":"f1","type":"follow_up","message":"f1"}'; sleep 5 ) | "$B" --model mock/mock-1 --no-session --mode rpc | python3 -I "$ROOT/tests/e2e/queue_events.py"
}
check "queue one-at-a-time" "slow:1.5:x,s1,s2,f1 / 4"  env B="$B" ROOT="$ROOT" bash -c "$(declare -f qrun); qrun"
check "queue steer all"     "slow:1.5:x,s1,s2,f1 / 3"  env B="$B" ROOT="$ROOT" bash -c "$(declare -f qrun); qrun '{\"id\":\"m\",\"type\":\"set_steering_mode\",\"mode\":\"all\"}'"
# a steer queued mid-batch never skips the already-emitted calls (omp #10439): bash backgrounds itself early only outside
# interruptMode "wait", the write still runs, results flush per tool and the steer opens the next turn
check "steer batch"    $'immediate: bash=backgrounded write=ok file=yes skipped=0 order=ok\nwait: bash=finished write=ok file=yes skipped=0 order=ok' python3 -I "$ROOT/tests/e2e/steer_batch_rpc.py" "$B"
# interrupting with queued input backgrounds a running bash instead of cancelling it, in either interruptMode (omp
# 79ed8f2d32, d514f0660c); with nothing queued the abort still cancels
check "detach on interrupt" $'deliver backgrounded=True\nrestore backgrounded=True\nplain backgrounded=False' python3 -I "$ROOT/tests/e2e/detach_rpc.py" "$B"
# background jobs: a bash command promoted past its foreground window (the deadline less a second, so a 1 s deadline
# backgrounds it at once) is delivered as a follow-up (print mode waits for it with --wait-async: async.printWake); wait
# with nothing running returns at once
: > "$T/req.jsonl"
check "async bash"     "[backgrounded as sleep"  bash -c "'$B' --model mock/mock-1 --mode json --wait-async -p 'call:bash:{\"command\":\"sleep 1.5; echo bgdone\",\"timeout\":2}' | grep -o '.backgrounded as sleep'"
grep -q "Background job sleep-1 (sleep 1.5; echo bgdone) has completed" "$T/req.jsonl" && echo "   ok  async delivered" || { echo "   FAIL async delivered"; fail=1; }
# the start notice no longer echoes the command; the completion header names it on one line, middle elided past 400 chars
check "async start plain" "[backgrounded as echo-one, deadline 1s total;" bash -c "'$B' --model mock/mock-1 --mode json -p 'call:bash:{\"command\":\"echo one; echo two\",\"timeout\":1}' | grep -o '.backgrounded as echo-one, deadline [0-9]*s total;'"
check "async multi-line"  "async ok" bash -c "'$B' --model mock/mock-1 --wait-async -p 'call:bash:{\"command\":\"echo a\\necho b\",\"timeout\":1}' >/dev/null; grep -qF 'Background job echo-a (echo a\\\\necho b) has completed' '$T/req.jsonl' && echo async ok"
long_cmd=": $(printf 'x%.0s' $(seq 500))"
check "async long cmd"    "async ok" bash -c "'$B' --model mock/mock-1 --wait-async -p 'call:bash:{\"command\":\"$long_cmd\",\"timeout\":1}' >/dev/null; python3 -I -c 'import sys;d=open(sys.argv[1],encoding=\"utf-8\").read();x=\"x\"*198;sys.exit(0 if \": \"+x+\"\\\\u2026\"+\"x\"*200+\") has completed\" in d or \": \"+x+\"…\"+\"x\"*200+\") has completed\" in d else 1)' '$T/req.jsonl' && echo async ok"
# a shell job an explicit `&` leaves running with a finite timeout holds a print run under --wait-async, so its
# completion reaches the model; without it the job is observe-only (omp 03a15bf967, 1867f70e9f)
check "shell job wait-async" "held ok"  bash -c ": > '$T/req.jsonl'; '$B' --model mock/mock-1 --no-session --wait-async -p 'call:bash:{\"command\":\"(sleep 1; echo shdone) &\",\"timeout\":5}' </dev/null >/dev/null 2>&1; grep -q 'has completed' '$T/req.jsonl' && echo held ok"
check "shell job observe-only" "observe ok"  bash -c ": > '$T/req.jsonl'; '$B' --model mock/mock-1 --no-session -p 'call:bash:{\"command\":\"(sleep 1; echo shdone) &\",\"timeout\":5}' </dev/null >/dev/null 2>&1; grep -q 'has completed' '$T/req.jsonl' || echo observe ok"
check "wait nothing"   "Nothing to wait for"  "$B" --model mock/mock-1 -p 'call:wait:{}'
check "edit none" "edit none ok"  python3 -I "$ROOT/tests/e2e/edit_none.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/en"
check "shell scope" "shell scope ok"  python3 -I "$ROOT/tests/e2e/shell_scope.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/ss"
# a call overlapping a backgrounded one runs in a copy of the busy session shell: it sees the session's variables and
# functions, and what it sets stays in the copy (omp 1e2fbfd2e2); the sleep's 3 s deadline leaves a 2 s window
( for m in 'bash:export FORKV=bar; forkf() { echo fn-$FORKV; }' 'call:bash:{"command":"sleep 4; echo slow","timeout":3}' 'bash:echo got-$FORKV; forkf; FORKB=1' 'bash:echo forkb=[$FORKB]'; do python3 -c 'import json,sys; print(json.dumps({"id":"x","type":"prompt","message":sys.argv[1]}))' "$m"; sleep 2.5; done ) | timeout 60 "$B" --model mock/mock-1 --mode rpc >/dev/null 2>&1
check "bash fork"      "got-bar|fn-bar|||[shell busy; state not kept]##forkb=[]"  python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; m=[x for x in r[-1]["messages"] if x.get("role")=="tool"]; t=[x["content"] if isinstance(x["content"],str) else "".join(b.get("text","") for b in x["content"]) for x in m]; print("##".join(t[2:4]).replace("\n","|"))' "$T/req.jsonl"
# wait: idle ladder and its nudge; settle window, progress notes vs direct messages, no broadcast from a subagent
check "wait ladder" "wait ok"  python3 -I "$ROOT/tests/e2e/wait_ladder.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/wl1" ladder
check "wait lone"   "wait ok"  python3 -I "$ROOT/tests/e2e/wait_ladder.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/wl3" lone
check "wait idle"   "wait ok"  python3 -I "$ROOT/tests/e2e/wait_ladder.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/wl4" idle
check "wait peers"  "wait ok"  python3 -I "$ROOT/tests/e2e/wait_ladder.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/wl2" peers
# background jobs carry the call's intent: proc://, wait, /jobs; /jobs full requests the widget role's caption
check "jobs intent" "jobs intent ok"  python3 -I "$ROOT/tests/e2e/jobs_intent.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/ji"
# display.stepSummaries: a tool-calling step's caption above its usage row (tiny role), journaled and redrawn on resume
check "step summary" "step summary ok"  python3 -I "$ROOT/tests/e2e/step_summary_tui.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/ss"
# lsp: payload "null" stays JSON null; reload restarts rust-analyzer when a new crate appeared
check "lsp sync" "lsp sync ok"  python3 -I "$ROOT/tests/e2e/lsp_sync.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/ls"
check "lsp reload" "lsp reload ok"  python3 -I "$ROOT/tests/e2e/lsp_reload.py" "$B" "$T/req.jsonl" "$T/agent/models.yml" "$T/lr"
# a server that never reports $/progress counts as loaded 2 s after its first opened document, not at the 15 s
# fallback (omp 4f6df4feec, f3c925b4da): the fake rust-analyzer reports none
mkdir -p lsl/src && printf '[package]\nname = "a"\nversion = "0.1.0"\n' > lsl/Cargo.toml && printf 'pub fn a() {}\n' > lsl/src/a.rs
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
LSL_T=$SECONDS
LSL_OUT=$(cd lsl && PATH="$ROOT/tests/e2e/bin-lsp:$PATH" timeout 30 "$B" --model mock/mock-1 --no-session -p "$(tc lsp '{"action":"hover","file":"src/a.rs","line":1,"symbol":"a"}')" </dev/null 2>&1)
(( SECONDS - LSL_T < 10 )) || LSL_OUT="slow: $((SECONDS - LSL_T)) s"
check "lsp silent load" "Tool said: No hover information"  echo "$LSL_OUT"
rm -f "$T/agent/config.yml"
rm -rf lsl
# an aliased TypeScript install (`.bin/tsc` links a package with tsserver.js) points typescript-language-server's
# tsserver.fallbackPath at that package (omp 4f0912a8ca); the fake server logs initialize
mkdir -p tsa/node_modules/@typescript/old/bin tsa/node_modules/@typescript/old/lib tsa/node_modules/.bin tsa/fakebin
echo '{"name":"a"}' > tsa/package.json && echo '{"name":"@typescript/old"}' > tsa/node_modules/@typescript/old/package.json
: > tsa/node_modules/@typescript/old/lib/tsserver.js && echo 'export const x = 1;' > tsa/a.ts
printf '#!/bin/sh\nexit 0\n' > tsa/node_modules/@typescript/old/bin/tsc && chmod +x tsa/node_modules/@typescript/old/bin/tsc
ln -s ../@typescript/old/bin/tsc tsa/node_modules/.bin/tsc && ln -s "$ROOT/tests/e2e/bin-lsp/rust-analyzer" tsa/fakebin/typescript-language-server
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
(cd tsa && FAKE_LSP_LOG="$PWD/lsp.log" PATH="$PWD/fakebin:$PATH" timeout 30 "$B" --model mock/mock-1 --no-session -p "$(tc lsp '{"action":"symbols","file":"a.ts"}')" </dev/null >/dev/null 2>&1)
check "lsp tsc fallback" '/tsa/node_modules/@typescript/old/lib/tsserver.js"}'  python3 -I -c 'import json,sys; [print(json.dumps(m["params"]["initializationOptions"]["tsserver"])) for m in map(json.loads, open(sys.argv[1])) if m.get("method")=="initialize"]' tsa/lsp.log
rm -f "$T/agent/config.yml"
rm -rf tsa
# a handshake the call's deadline cuts short names the launcher, kills its process group and is retried by the next
# call (omp a007ea07a1)
mkdir -p hang && echo x > hang/a.hng
printf '#!/bin/sh\nsleep 120 &\necho $! > "$HANG_PIDS"\nexec cat >/dev/null\n' > hang/hang-lsp && chmod +x hang/hang-lsp
printf '{"hang":{"command":"%s/hang/hang-lsp","fileTypes":[".hng"],"rootMarkers":["a.hng"]}}\n' "$PWD" > hang/lsp.json
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
for i in 1 2; do
    HANG_OUT=$(cd hang && HANG_PIDS="$PWD/pids" timeout 40 "$B" --model mock/mock-1 --no-session -p "$(tc lsp '{"action":"symbols","file":"a.hng","timeout":5}')" </dev/null 2>&1)
    check "lsp startup timeout $i" "Tool said: Failed to initialize LSP server $T/work/hang/hang-lsp: The operation timed out."  echo "$HANG_OUT"
    check "lsp startup group $i" "gone"  bash -c 'sleep 0.3; kill -0 $(cat hang/pids) 2>/dev/null && echo alive || echo gone'
done
rm -f "$T/agent/config.yml"
rm -rf hang
# a server whose directory holds a Python venv (.venv/pyvenv.cfg) starts with it activated (omp dafc3535bf)
mkdir -p venvp/.venv && : > venvp/.venv/pyvenv.cfg && echo x > venvp/a.vv
printf '#!/bin/sh\necho "$VIRTUAL_ENV|${PATH%%%%:*}" > "$VENV_OUT"\nexec "%s/tests/e2e/bin-lsp/rust-analyzer"\n' "$ROOT" > venvp/venv-lsp && chmod +x venvp/venv-lsp
printf '{"vv":{"command":"%s/venvp/venv-lsp","fileTypes":[".vv"],"rootMarkers":["a.vv"]}}\n' "$PWD" > venvp/lsp.json
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
(cd venvp && VENV_OUT="$PWD/venv.out" timeout 30 "$B" --model mock/mock-1 --no-session -p "$(tc lsp '{"action":"symbols","file":"a.vv"}')" </dev/null >/dev/null 2>&1)
check "lsp venv"  "$PWD/venvp/.venv|$PWD/venvp/.venv/bin"  cat venvp/venv.out
rm -f "$T/agent/config.yml"
rm -rf venvp
# a file outside the session cwd finds its root marker above it and gets its own project's server; no marker up to the
# filesystem root names the missing marker (omp ece667e63c, 6f4dbf5fd2)
mkdir -p extcwd extA/sub extB && : > extA/ext.mark && echo x > extA/sub/a.ext && echo x > extB/b.ext
printf '#!/bin/sh\necho started >> "%s/ext.out"\nexec "%s/tests/e2e/bin-lsp/rust-analyzer"\n' "$PWD" "$ROOT" > extA/ext-lsp && chmod +x extA/ext-lsp
printf '{"ext":{"command":"%s/extA/ext-lsp","fileTypes":[".ext"],"rootMarkers":["ext.mark"]}}\n' "$PWD" > extcwd/lsp.json
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
check "lsp external project"  "Tool said: No symbols found"  bash -c 'cd extcwd && "$0" --model mock/mock-1 --no-session -p "$1"' "$B" "$(tc lsp '{"action":"symbols","file":"'"$PWD"'/extA/sub/a.ext"}')"
check "lsp external started"  "started"  cat ext.out
check "lsp external no marker"  "ext: no ext.mark in the file's directory or its parents"  bash -c 'cd extcwd && "$0" --model mock/mock-1 --no-session -p "$1"' "$B" "$(tc lsp '{"action":"symbols","file":"'"$PWD"'/extB/b.ext"}')"
rm -f "$T/agent/config.yml"
rm -rf extcwd extA extB ext.out
# root markers are searched up to the filesystem root, so a manifest above a cwd that is a project subdirectory starts
# the server (omp b0f5b85700)
mkdir -p upm/sub && : > upm/up.mark && echo x > upm/sub/a.upm
printf '#!/bin/sh\necho started >> "%s/upm.out"\nexec "%s/tests/e2e/bin-lsp/rust-analyzer"\n' "$PWD" "$ROOT" > upm/up-lsp && chmod +x upm/up-lsp
printf '{"upm":{"command":"%s/upm/up-lsp","fileTypes":[".upm"],"rootMarkers":["up.mark"]}}\n' "$PWD" > upm/sub/lsp.json
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
check "lsp marker above cwd"  "Tool said: No symbols found"  bash -c 'cd upm/sub && "$0" --model mock/mock-1 --no-session -p "$1"' "$B" "$(tc lsp '{"action":"symbols","file":"a.upm"}')"
check "lsp marker above started"  "started"  cat upm.out
rm -f "$T/agent/config.yml"
rm -rf upm upm.out
# lsp.workspaceDiagnostics / lsp.projectConfig are operator-only: a user config turns them off, the project layer
# cannot (omp 2847f53b50)
printf 'lsp:\n  enabled: true\n  workspaceDiagnostics: false\n' > "$T/agent/config.yml"
check "lsp workspace diag off" 'Tool said: Workspace diagnostics are disabled (lsp.workspaceDiagnostics). Pass a file path or glob instead of "*".'  "$B" --model mock/mock-1 -p "$(tc lsp '{"action":"diagnostics","file":"*"}')"
mkdir -p lpc/.omc && echo x > lpc/a.pcx && : > lpc/pcx.mark
printf '{"pcx":{"command":"%s/tests/e2e/bin-lsp/rust-analyzer","fileTypes":[".pcx"],"rootMarkers":["pcx.mark"]}}\n' "$ROOT" > lpc/lsp.json
printf 'lsp:\n  workspaceDiagnostics: false\n' > lpc/.omc/config.yml
printf 'lsp:\n  enabled: true\n  projectConfig: false\n' > "$T/agent/config.yml"
check "lsp project config off" 'No language server handles .pcx files'  bash -c 'cd lpc && "$0" --model mock/mock-1 -p "$1"' "$B" "$(tc lsp '{"action":"diagnostics","file":"a.pcx"}')"
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
check "lsp project config on" 'served'  bash -c 'cd lpc && "$0" --model mock/mock-1 -p "$1" | grep -q "No language server" && echo unserved || echo served' "$B" "$(tc lsp '{"action":"diagnostics","file":"a.pcx"}')"
check "lsp project layer ignored" 'allowed'  bash -c 'cd lpc && "$0" --model mock/mock-1 -p "$1" | grep -q "Workspace diagnostics are disabled" && echo refused || echo allowed' "$B" "$(tc lsp '{"action":"diagnostics","file":"*","timeout":5}')"
rm -f "$T/agent/config.yml"
rm -rf lpc
# workspace diagnostics resolve `tsc` (project bin, then PATH), never `npx tsc`, which would fetch the registry package
# `tsc`; without one the TypeScript check is reported skipped (omp d87622bdd7)
mkdir -p wtsc/node_modules/.bin && echo '{}' > wtsc/tsconfig.json && echo '{}' > wtsc/package.json
printf 'lsp:\n  enabled: true\n' > "$T/agent/config.yml"
check "lsp tsc skipped" 'Tool said: Workspace diagnostics (TypeScript (tsc --noEmit)):'$'\n''TypeScript check skipped: no `tsc` in node_modules/.bin or on PATH, so the workspace was not type checked. Install `typescript` to enable it.'  bash -c 'cd wtsc && env PATH=/usr/bin:/bin "$0" --model mock/mock-1 --no-session -p "$1"' "$B" "$(tc lsp '{"action":"diagnostics","file":"*"}')"
printf '#!/bin/sh\necho "local tsc $*"; exit 2\n' > wtsc/node_modules/.bin/tsc && chmod +x wtsc/node_modules/.bin/tsc
check "lsp tsc local" 'Tool said: Workspace diagnostics (TypeScript (tsc --noEmit)):'$'\n''local tsc --noEmit'  bash -c 'cd wtsc && "$0" --model mock/mock-1 --no-session -p "$1"' "$B" "$(tc lsp '{"action":"diagnostics","file":"*"}')"
rm -f "$T/agent/config.yml"
rm -rf wtsc
# automatic session title (interactive only, like omp's autoTitle): fork side request returns a card title
: > "$T/req.jsonl"
check "print no title"  "0"  bash -c "env -u OMC_NO_TITLE '$B' --model mock/mock-1 -p 'bash:echo untitled' >/dev/null; grep -c '<title-request>' '$T/req.jsonl'"
check "fork title req"  "title request sent"  python3 -I "$ROOT/tests/e2e/tui_title.py" "$B" "$T/req.jsonl" "bash:echo titled"
check "fork title"     "🧪 PARK: Fix flaky park tests"  bash -c "'$B' sessions | head -3"
# omc migrate: a synthetic omp agent dir (SQLite credential/history stores built here, fake secrets)
OMPD="$T/ompdir"; mkdir -p "$OMPD/skills/demo" "$OMPD/sessions/--x--" "$OMPD/blobs"
printf 'theme:\n  dark: amethyst\n' > "$OMPD/config.yml"; printf '{"mcpServers":{}}' > "$OMPD/mcp.json"
printf 'app.retry: alt+r\n' > "$OMPD/keybindings.yml"
printf -- '---\nname: demo\ndescription: d\n---\nbody\n' > "$OMPD/skills/demo/SKILL.md"; echo '{}' > "$OMPD/sessions/--x--/s.jsonl"; echo junk > "$OMPD/blobs/b"
python3 -I - "$OMPD" <<'PY'
import sqlite3, sys, json
d = sys.argv[1]
a = sqlite3.connect(d + "/agent.db")
a.execute("CREATE TABLE auth_credentials (id INTEGER PRIMARY KEY AUTOINCREMENT, provider TEXT NOT NULL, credential_type TEXT NOT NULL, data TEXT NOT NULL, disabled_cause TEXT DEFAULT NULL, identity_key TEXT DEFAULT NULL, created_at INTEGER NOT NULL DEFAULT 0, updated_at INTEGER NOT NULL DEFAULT 0)")
a.execute("INSERT INTO auth_credentials (provider, credential_type, data, updated_at) VALUES ('openrouter','api_key',?,1)", (json.dumps({"key": "sk-old"}),))
a.execute("INSERT INTO auth_credentials (provider, credential_type, data, updated_at) VALUES ('openrouter','api_key',?,2)", (json.dumps({"key": "sk-new"}),))
a.execute("INSERT INTO auth_credentials (provider, credential_type, data, updated_at, disabled_cause) VALUES ('xai','api_key',?,3,'revoked')", (json.dumps({"key": "x"}),))
a.execute("INSERT INTO auth_credentials (provider, credential_type, data, updated_at) VALUES ('anthropic','oauth',?,1)", (json.dumps({"access": "at", "refresh": "rt", "expires": 1}),))
a.commit()
h = sqlite3.connect(d + "/history.db")
h.execute("CREATE TABLE history (id INTEGER PRIMARY KEY AUTOINCREMENT, prompt TEXT NOT NULL UNIQUE, created_at INTEGER NOT NULL DEFAULT 0, cwd TEXT, session_id TEXT, use_count INTEGER NOT NULL DEFAULT 1)")
h.executemany("INSERT INTO history (prompt, created_at, cwd) VALUES (?,?,?)", [("second", 20, "/w"), ("first", 10, "/w")])
h.commit()
PY
MIG="$T/migagent"
check "migrate dry run"   "credentials: would import 2 (anthropic, openrouter)"  env OMC_CODING_AGENT_DIR="$MIG" "$B" migrate --from "$OMPD" --dry-run
check "migrate run"       "prompt history: imported 2 entries"  env OMC_CODING_AGENT_DIR="$MIG" "$B" migrate --from "$OMPD"
check "migrate config"    "amethyst"   cat "$MIG/config.yml"
check "migrate skill"     "body"       cat "$MIG/skills/demo/SKILL.md"
check "migrate keybindings" "app.retry: alt+r"  cat "$MIG/keybindings.yml"
check "migrate creds"     '"key": "sk-new"'  cat "$MIG/auth.json"
check "migrate oauth"     '"type": "oauth"'  cat "$MIG/auth.json"
check "migrate history"   $'"text":"first"'  head -1 "$MIG/prompt-history.jsonl"
check "migrate no blobs"  "absent"     bash -c "[ -e '$MIG/blobs' ] && echo present || echo absent"
check "migrate idempotent" "kept omc's existing anthropic, openrouter"  env OMC_CODING_AGENT_DIR="$MIG" "$B" migrate --from "$OMPD"
# libomc embedding (built by `make test` via `make lib`)
if [ -x "$ROOT/build/examples/main_twice" ]; then
    check "lib main twice"  "main twice ok"  python3 -I "$ROOT/tests/e2e/main_twice_tui.py" "$ROOT/build/examples/main_twice" "$T/main_twice"
    check "lib sigpipe"     "host handler kept"  "$ROOT/build/examples/main_twice" --sigpipe-check
fi
if [ -x "$ROOT/build/examples/embed" ]; then
    check "lib host tool"  "hello from the host app, Ada"  "$ROOT/build/examples/embed" 'call:greet:{"name":"Ada"}' mock/mock-1
    check "lib rpc send"   '"command":"get_state","success":true'  "$ROOT/build/examples/embed" 'hi' mock/mock-1
    # omc_set_result_filter: a host tool's and a built-in tool's results reach the model through the filter
    check "lib result filter"  "hello from the host app, [redacted]"  env EMBED_REDACT=Ada "$ROOT/build/examples/embed" 'call:greet:{"name":"Ada"}' mock/mock-1
    check "lib filter builtin" "Tool said: [redacted] and [redacted]"  env EMBED_REDACT=Ada "$ROOT/build/examples/embed" 'bash:echo Ada and Ada' mock/mock-1
    # the session keeps its own allow-list: the host frees its copy at once, and registering a tool afterwards
    # (tools_finalize over the allow-list) still keeps bash
    check "lib owns its options" "Tool said: kept"  env EMBED_TOOLS=bash,read "$ROOT/build/examples/embed" 'bash:echo kept' mock/mock-1
fi
# the RPC IRC bridge: rooms and host-named peers go to the host, its answers come back with irc_deliver
if [ -x "$ROOT/build/examples/irc_bridge" ]; then
    "$ROOT/build/examples/irc_bridge" mock/mock-1 > "$T/irc_bridge.out" 2>&1 </dev/null
    for c in "unbridged room" "bridge on" "room post" "host refusal" "wait waits" "answer delivered" "idle woken" \
             "woken has message" "own name refused"; do
        check "lib irc $c" "ok $c" cat "$T/irc_bridge.out"
    done
fi
# ACP --api-key without a launch model: the launch scope names its provider (omp b0d9551f7d, e1e34b825f)
printf 'enabledModels:\n  - mock/mock-1\n  - mock/mock-2\n' > "$T/acp-one.yml"
printf 'enabledModels:\n  - openai/gpt-5.2\n  - anthropic/claude-opus-4-6\n' > "$T/acp-two.yml"
check "acp api-key no scope" "--api-key requires a model to be specified via --model, --provider/--model, or --models"  "$B" --mode acp --api-key k
check "acp api-key one provider" "rc=0"  bash -c "'$B' --mode acp --api-key k --config '$T/acp-one.yml' </dev/null >/dev/null 2>&1; echo rc=\$?"
check "acp api-key two providers" "--api-key requires exactly one enabled provider in the launch scope"  env -u OPENAI_API_KEY -u ANTHROPIC_API_KEY "$B" --mode acp --api-key k --config "$T/acp-two.yml"
# ACP (Agent Client Protocol): permission request answered by the test client
check "acp prompt"     "tool_call_update completed acp-ok"  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "bash:echo acp-ok"
check "acp reject"     "tool_call_update failed Tool call rejected by user (bash)"  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "bash:echo no" reject_once
check "acp permission" "permission echo acp-title"  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "bash:echo acp-title"
# the ACP permission wait is journaled: tool_approval_requested before the client's dialog, one resolved record (omp d56747bbc8)
timeout 60 python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "bash:echo acp-journal" reject_once >/dev/null 2>&1 </dev/null
check "acp approval journal" "requested resolved approved=False Tool call rejected by user (bash)" python3 -I -c '
import glob, json, os, sys
fs = [f for f in glob.glob(sys.argv[1] + "/sessions/**/*.jsonl", recursive=True) if "acp-journal" in open(f).read()]
es = [json.loads(l) for l in open(max(fs, key=os.path.getmtime))]
rec = [e for e in es if e.get("type") == "custom" and e.get("customType", "").startswith("tool_approval_")]
d = rec[-1]["data"] if rec else {}
print(" ".join(e["customType"][len("tool_approval_"):] for e in rec), "approved=%s" % d.get("approved"), d.get("reason"))' "${OMC_CODING_AGENT_DIR:-$HOME/.omc/agent}"
check "acp yolo"       "tool_call_update completed acp-yolo"  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "bash:echo acp-yolo" reject_once --yolo
# the call's intent label rides _meta.intent beside a command title (omp 6dba3e097e)
check "acp intent"     'tool_call execute $ echo acp-intent pending intent=Echoing a marker'  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" 'call:bash:{"command":"echo acp-intent","i":"Echoing a marker"}'
check "acp forget"     "Remembered approvals forgotten; the next read or write asks again."  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "/forget-approvals"
# automatic retries reach ACP clients as _omp/retry/start / _omp/retry/end (omp 2530993d44)
check "acp retry"      "acp retry ok"  python3 -I "$ROOT/tests/e2e/acp_retry.py" "$B" "$T/agent-ar"
# ACP parity (WP-16): `omc acp`, session lifecycle (load replay / resume / fork / close), configOptions, steering,
# stop reasons, usage_update, and the fs / terminal / elicitation client bridges and client mcpServers
timeout 120 python3 -I "$ROOT/tests/e2e/acp_session.py" "$B" "$ROOT/tests/e2e/mock_mcp.py" > "$T/acp_session.out" 2>&1 </dev/null
for c in init configOptions bootstrap "fs read" "fs write" "fs write saved bytes" "fs write unpersisted" terminal usage_update "turn usage" "terminal signal" "steering idle" \
         set_config_option "plan no form" "empty session" refusal "provider failure" "fork close" "stub close" "load replay" resume elicitation "deck elicitation" "mcp servers" "mcp details" "mcp acp servers" \
         "plan role model" "cancel tool update" "plain replay" "hidden replay" "note replay" "symlink cwd"; do
    check "acp $c" "ok $c" cat "$T/acp_session.out"
done
# tool approval (WP-10): tools.approvalMode tiers, tools.approval policies, restricted folders, CLI flags
check "approval no ui" 'Tool "bash" requires approval but no interactive UI available.'  "$B" --model mock/mock-1 --no-session --approval-mode always-ask -p "bash:echo x"
# the wait is recorded in the session file (tool_approval_requested / _resolved custom entries, omp 2ecc358ae5)
mkdir -p "$T/apagent" && cp "$T/agent/models.yml" "$T/apagent/"
OMC_CODING_AGENT_DIR="$T/apagent" timeout 30 "$B" --model mock/mock-1 --approval-mode always-ask -p "bash:echo x" </dev/null >/dev/null 2>&1
check "approval records" "requested=bash/always-ask resolved=False/no interactive UI available by=local same=True"  python3 -I -c '
import json,glob,sys
es=[json.loads(l) for f in glob.glob(sys.argv[1]+"/sessions/*/*.jsonl") for l in open(f) if l.strip()]
c=lambda t:[e["data"] for e in es if e.get("type")=="custom" and e.get("customType")==t]
q,r=c("tool_approval_requested"),c("tool_approval_resolved")
print("requested=%s/%s resolved=%s/%s by=%s same=%s" % (q[0]["toolName"], q[0]["approvalMode"], r[0]["approved"], r[0].get("reason"), r[0].get("by"), q[0]["toolCallId"]==r[0]["toolCallId"] and "requestedAt" in q[0]))' "$T/apagent"
check "approval write" "Successfully wrote 3 bytes to ap.txt"  "$B" --model mock/mock-1 --no-session --approval-mode=write -p "write:ap.txt:abc"
check "approval yolo"  "Tool said: yolo-ok"  "$B" --model mock/mock-1 --no-session --approval-mode always-ask --yolo -p "bash:echo yolo-ok"
check "approval flag"  'Invalid --approval-mode value: "nope". Expected one of: always-ask, always-ask-cached, write, yolo.'  "$B" --approval-mode nope -p x
check "approval cached" 'Tool "read" requires approval'  "$B" --model mock/mock-1 --no-session --approval-mode always-ask-cached -p "read:ap.txt"
printf 'tools:\n  approval:\n    bash: deny\n  restrictedFolders: ["a"]\n' > "$T/agent/config.yml"
check "approval deny"  'To allow: remove "tools.approval.bash: deny" from config.'  "$B" --model mock/mock-1 --no-session -p "bash:echo x"
check "approval restricted" "A restricted folder (tools.restrictedFolders) asks in every approval mode."  "$B" --model mock/mock-1 --no-session -p "read:a/b.txt"
rm -f "$T/agent/config.yml"
if python3 -c 'import pty' 2>/dev/null; then
    check "approval dialog"  "approval ok kinds=permission"  python3 -I "$ROOT/tests/e2e/approval_tui.py" "$B" "bash:echo dialog-ok" '\x11' "Tool said: dialog-ok" --approval-mode always-ask
    check "approval deny key" "approval ok"  python3 -I "$ROOT/tests/e2e/approval_tui.py" "$B" "bash:echo nope" '\x1b' "Tool call denied by user: bash" --approval-mode always-ask
    # a draft open: select up/down reach the choices and Enter takes the navigated one; an arrow before the draft does
    # not count, so Enter denies and steers (omp 43af7cede4, 1025282423)
    check "approval draft nav" "approval ok"  python3 -I "$ROOT/tests/e2e/approval_tui.py" "$B" "bash:echo draft-ok" 'x\x1b[B\x1b[A\r' "Tool said: draft-ok" --approval-mode always-ask
    check "approval draft latch" "approval ok"  python3 -I "$ROOT/tests/e2e/approval_tui.py" "$B" "bash:echo nope" '\x1b[Ax\r' "Tool call denied by user: bash" --approval-mode always-ask
    # a tool command's approval dialog pauses its bash run's deadline (omp df191c0cbd): answered after 4 s, the 3 s
    # run (a job after its 2 s window) still finishes
    printf 'tools:\n  approval:\n    debug: prompt\n' > "$T/agent/config.yml"
    check "approval pauses deadline" "paused ok"  bash -c 'APPROVAL_DELAY=4 python3 -I "$0" "$1" "$2" "\x11" "plain answer" >/dev/null 2>&1 </dev/null; grep -q "using the result below.\\\\nafter-approval" "$3" && echo paused ok' "$ROOT/tests/e2e/approval_tui.py" "$B" 'call:bash:{"command":"debug sessions >/dev/null && echo after-approval","timeout":3}' "$T/req.jsonl"
    rm -f "$T/agent/config.yml"
    # WP-22: badge / hint / HUD, Agent Hub (Alt+A, /hub, ←←), kill/revive, transcript viewer chat, session focus
    check "agent hub tui" $'hud ok\nhub ok\nactivity ok\nfilter ok\nagents ok\nkill ok\nrevive ok\ntree ok\nclose ok\nslash hub ok\nviewer ok\nchat ok\nviewer close ok\nhub close ok\nleft left ok\nfocus ok\nunfocus ok\nspawn again ok\nhub again ok\nfocus running ok\nreturned ok'  python3 -I "$ROOT/tests/e2e/agenthub_tui.py" "$B"
    # WP-22b: "Waiting for background job …" row, Esc stops waiting, /agents hub (strips, enable/disable -> config.yml)
    check "agents tui" $'waiting ok\ndelivered ok\nwaiting again ok\nstop waiting ok\nfolded ok\nagents ok\nstrip ok\nmodel strip ok\nback ok\ntoggle ok\nconfig True\nenable ok\nclose ok'  python3 -I "$ROOT/tests/e2e/agents_tui.py" "$B" "$T/agent"
    # Alt+P model picker: Tab provider scopes, ←/→ thinking slider, the pick applies the slider's level (omp 94a10c5b22)
    check "model picker tui" $'footer ok\nno thinking ok\nslider ok\nstep right ok\nprovider scope ok\nnext provider ok\nall again ok\nshift tab ok\npick applies level ok\npicked level kept ok\nstep right again ok\nesc keeps level ok'  python3 -I "$ROOT/tests/e2e/model_picker_tui.py" "$B" "$T/mpick"
    # plan mode journals the pre-plan model; a resumed plan session runs the plan model (the last model change) and
    # restores the pre-plan model when planning ends (omp 05aca3f69c, sdk.ts restoreSessionModel)
    mkdir -p "$T/planres/agent" && cp "$T/agent/models.yml" "$T/planres/agent/"
    check "plan resume tui" $'composer ok\nplan on ok\nturn ok\njournal ok\nplan model ok\nresumed in plan ok\nresumed on plan model ok\nplan off ok\nrestored ok\nplan exit journal ok'  python3 -I "$ROOT/tests/e2e/plan_resume_tui.py" "$B" "$T/planres/agent"
    # /settings: option-less string rows are text fields; Todo Backend offers Native (omp b0d3834d78)
    check "settings rows tui" $'text field ok\ntodo backend row ok\nnative choice ok\nmenu no matches ok\nmenu filter ok\ncondition ok\nchoice condition ok\nhidden choice kept ok'  python3 -I "$ROOT/tests/e2e/settings_rows_tui.py" "$B" "$T/setrows"
    # /modelpreset opens on the active preset and filters as you type (omp 0c0f19b591)
    check "modelpreset tui" $'opens on active ok\nfilters ok\nswitches ok'  python3 -I "$ROOT/tests/e2e/modelpreset_tui.py" "$B" "$T/mptui"
    # Models hub: Enter Enter on a just-assigned row keeps its role; moving the strip or the cursor re-arms it (omp bb6d78c023)
    check "model hub repeat" $'search ok\nrole strip ok\nassigned ok\nchip reads assigned ok\nrepeat keeps role ok\nstrip move re-arms ok\nassigned again ok\ncursor move re-arms ok\nassigned before close ok\nesc esc closes ok\neditor after close ok'  python3 -I "$ROOT/tests/e2e/model_hub_repeat_tui.py" "$B" "$T/mhub"
    # WP-29: inline images per protocol, cache-miss marker, Ctrl+Shift+O tool activity, tui.mouse capture
    mkdir -p "$T/agent-disp" "$T/disp" && cp "$T/agent/models.yml" "$T/agent-disp/"
    check "display kitty" $'kitty transmit once ok\nkitty placement ok\ncache miss ok\nkitty placeholders ok'  env OMC_CODING_AGENT_DIR="$T/agent-disp" python3 -I "$ROOT/tests/e2e/display_tui.py" "$B" "$T/disp" kitty
    check "display sixel/iterm2" $'sixel ok\niterm2 ok\nfallback text ok'  env OMC_CODING_AGENT_DIR="$T/agent-disp" python3 -I "$ROOT/tests/e2e/display_tui.py" "$B" "$T/disp" other
    check "display keys" $'concise tool activity ok\nhide tool activity ok\nexpand while hidden ok\nshow tool activity ok\nmouse capture ok'  env OMC_CODING_AGENT_DIR="$T/agent-disp" python3 -I "$ROOT/tests/e2e/display_tui.py" "$B" "$T/disp" keys
    # settled resize per tui.resizeScrollback: alternate-screen borrow, then rebuild (default) / append / preserve
    mkdir -p "$T/resize" && for m in default append preserve; do
        check "resize $m" "resize $m ok"  python3 -I "$ROOT/tests/e2e/resize_tui.py" "$B" "$T/agent/models.yml" "$T/resize" $m
    done
fi
# slash commands (WP-4): one registry behind RPC/ACP advertising and builtin dispatch
check "acp commands"   "available_commands_update"  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "bash:echo cmds"
check "acp slash"      "agent_message_chunk Workspace directories:"  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "/dirs"
check "rpc slash"      "ok unknown slash goes to the model"  python3 -I "$ROOT/tests/e2e/slash_rpc.py" "$B"
# WP-28: /changelog, /skillful, /force over RPC (forced tool_choice then "none" on the wire)
check "rpc extracmds"  "extracmds rpc ok"  python3 -I "$ROOT/tests/e2e/extracmds_rpc.py" "$B" "$T/req.jsonl"
check "tui extracmds"  "extracmds tui ok"  python3 -I "$ROOT/tests/e2e/extracmds_tui.py" "$B" "$T/xc"
# workspace and session lifecycle (WP-21): --add-dir, /add-dir, /remove-dir, /dirs, /pin, /fresh, /move, /wt
check "rpc workspace"  "workspace rpc ok"  python3 -I "$ROOT/tests/e2e/workspace_rpc.py" "$B" "$T/req.jsonl"
# RPC exits 1 once stdout cannot take a frame (omp RpcOutputWriter onFailure: dispose, then exit 1)
check "rpc output fail"  "rpc output fail ok"  python3 -I "$ROOT/tests/e2e/rpc_output_fail.py" "$B"
# /wt runs the new worktree's post-checkout hook once with git's arguments, rescans skills, warns on failure (omp 911a80022a)
check "wt post-checkout hook"  "wt hook rpc ok"  python3 -I "$ROOT/tests/e2e/wt_hook_rpc.py" "$B" "$T/req.jsonl"
# model switching (WP-19): /switch, /modelpreset, prewalk handoff, in a throwaway agent dir
mkdir -p "$T/agent-ms" && cp "$T/agent/models.yml" "$T/agent-ms/"
check "rpc model switch" "ok prewalk session entries"  env OMC_CODING_AGENT_DIR="$T/agent-ms" python3 -I "$ROOT/tests/e2e/model_switch_rpc.py" "$B" "$T/agent-ms" "$T/req.jsonl"
# /modelpreset is checked against the scope it produces before anything is written (omp e157dad27a, a5f0144cf2)
mkdir -p "$T/agent-ps" && cp "$T/agent/models.yml" "$T/agent-ps/"
printf 'enabledModels: [mock/mock-1]\nmodelRoles:\n  default: mock/mock-1\nmodelPresets:\n  wide:\n    modelRoles:\n      default: mock/mock-2\n  alias:\n    modelRoles:\n      default: "@slow"\n      slow: mock/mock-1\n  nodefault:\n    modelRoles:\n      smol: mock/mock-1\n' > "$T/agent-ps/config.yml"
printf 'modelRoles:\n  default: mock/zzqq\n' > "$T/ps-overlay.yml"
check "preset scope" "preset scope ok"  env OMC_CODING_AGENT_DIR="$T/agent-ps" python3 -I "$ROOT/tests/e2e/preset_scope_rpc.py" "$B" "$T/agent-ps" "$T/ps-overlay.yml"
# switching models keeps the thinking level, clamped; a model's defaultLevel applies only when none is set (omp 5b4fb78a55)
check "thinking carry" "thinking carry ok"  python3 -I "$ROOT/tests/e2e/thinking_carry_rpc.py" "$B" "$T/agent-tc" "$PORT"
# /handoff runs as a background compaction: applied at the next turn boundary, the turn goes on (omp 9ed87e0c21)
check "handoff background" "handoff bg ok"  python3 -I "$ROOT/tests/e2e/handoff_bg_rpc.py" "$B" "$T/agent-hb" "$T/req.jsonl"
# abort_retry ends a retry saga with "Retry cancelled" and the run; with no retry open it is a no-op (omp fbce40a8bf)
check "retry cancel"   "retry cancel ok"  python3 -I "$ROOT/tests/e2e/retry_cancel_rpc.py" "$B" "$T/agent-rc"
# RPC stdin records: one that is not UTF-8 is refused as a parse error and dropped (omp e07ee033a9)
check "rpc non-utf8"   '"command":"parse","success":false,"error":"Failed to parse command: line is not valid UTF-8"'  bash -c "printf '\\xff\\xfe\\n' | timeout 20 '$B' --model mock/mock-1 --no-session --mode rpc 2>&1"
# custom commands (WP-9): file commands, prompt templates, /skill:, MCP prompts over RPC, ACP and print mode
check "rpc commands"   "ok empty MCP prompt consumed"  python3 -I "$ROOT/tests/e2e/commands_rpc.py" "$B" "$T/req.jsonl" "$ROOT/tests/e2e/mock_mcp.py"
# MCP and SSH management (WP-18): /mcp and /ssh over RPC (text mode) and in the TUI (wizard, test, cancel)
check "mcp tool scope" "mcp scope ok"  python3 -I "$ROOT/tests/e2e/mcp_scope_rpc.py" "$B" "$T/req.jsonl" "$ROOT/tests/e2e/mock_mcp.py" "$T/mcp_scope"
check "rpc mcp/ssh"    "ok mcp rpc done"  python3 -I "$ROOT/tests/e2e/mcp_rpc.py" "$B" "$ROOT/tests/e2e/mock_mcp.py"
# abort during a tool: the aborted boundary turn; /retry re-executes the failed batch (resumedToolCallIds)
check "rpc retry"      "retry rpc ok"  python3 -I "$ROOT/tests/e2e/retry_rpc.py" "$B" "$T/req.jsonl"
# --continue passes over a session another running process writes (ownership lease, omp 6dbf727b49)
check "continue lease" "continue lease ok"  python3 -I "$ROOT/tests/e2e/continue_lease.py" "$B" "$T/req.jsonl" "$T/clease"
if python3 -c 'import pty' 2>/dev/null; then
    check "tui mcp/ssh"  "mcp tui ok"  python3 -I "$ROOT/tests/e2e/mcp_tui.py" "$B" "$ROOT/tests/e2e/mock_mcp.py" "$T/req.jsonl"
    check "tui quiet"    "quiet tui ok"  python3 -I "$ROOT/tests/e2e/quiet_tui.py" "$B" "$ROOT/tests/e2e/mock_mcp.py" "$T/quiet"
    check "tui mentions"  "mentions tui ok"  python3 -I "$ROOT/tests/e2e/mentions_tui.py" "$B" "$T/mentions"
    check "tui resume"   "resume tui ok" python3 -I "$ROOT/tests/e2e/resume_tui.py" "$B" "$T/req.jsonl" "$T/resume"
    check "tui transcript" "transcript tui ok" python3 -I "$ROOT/tests/e2e/transcript_tui.py" "$B" "$T/req.jsonl" "$T/transcript"
    check "tui switch folder" "switch folder tui ok" python3 -I "$ROOT/tests/e2e/switch_folder_tui.py" "$B" "$T/req.jsonl" "$T/switch_folder"
    check "tui btw inject"  "btw inject tui ok"  python3 -I "$ROOT/tests/e2e/btw_inject_tui.py" "$B" "$T/req.jsonl" "$T/btw_inject"
    CHECK_TIMEOUT=240 check "tui omfg"  "omfg tui ok"  python3 -I "$ROOT/tests/e2e/omfg_tui.py" "$B" "$T/req.jsonl" "$T/omfg"
    check "tui rewind branch" "rewind tui ok"  python3 -I "$ROOT/tests/e2e/rewind_tui.py" "$B" "$T/rewind"
    check "tui predictions"  "predict tui ok"  python3 -I "$ROOT/tests/e2e/predict_tui.py" "$B" "$T/req.jsonl" "$T/predict"
    check "tui prediction timeout"  "predict timeout ok"  python3 -I "$ROOT/tests/e2e/predict_tui.py" "$B" "$T/req.jsonl" "$T/predict" timeout
    # the ask tool's HTML form (omp 18.18 html-form/dialog.ts): submit, validation, Other, inactivity timeout, cancel
    mkdir -p "$T/ask_form" && CHECK_TIMEOUT=120 check "tui ask form" "ask form tui ok"  python3 -I "$ROOT/tests/e2e/ask_form_tui.py" "$B" "$T/req.jsonl" "$T/ask_form"
    # manual retry (omp TurnRecovery.retry, syncRetryHintRow): the idle "F5 to retry" row, tool replay, -c, nothing to retry
    mkdir -p "$T/retry_tui" && check "tui retry"  "retry tui ok"  python3 -I "$ROOT/tests/e2e/retry_tui.py" "$B" "$T/req.jsonl" "$T/retry_tui"
    # bare autolinks in assistant markdown: git@host addresses, www. addresses, a scheme glued to a word (omp lexer.ts)
    check "tui autolinks"  "autolink tui ok"  python3 -I "$ROOT/tests/e2e/autolink_tui.py" "$B" "$T/autolink"
    # --restore (omp 97c79a0673, 54e5ba00a6, e88d3525d8): an idle eval snapshot after a finished turn is not replayed; a
    # background job the killed process left without an outcome is reported failed after the replayed call
    mkdir -p "$T/restore_tui" && check "tui restore"  "restore tui ok"  python3 -I "$ROOT/tests/e2e/restore_tui.py" "$B" "$T/req.jsonl" "$T/restore_tui"
    # quieter auto-retries: the retry row names the reason, the failed attempt's error stays out of the transcript (omp 5ad164a69e)
    mkdir -p "$T/retry_quiet" && check "tui quiet retry"  "retry quiet ok"  python3 -I "$ROOT/tests/e2e/retry_quiet_tui.py" "$B" "$T/retry_quiet"
    check "tui fs stall"  "fs stall ok"  python3 -I "$ROOT/tests/e2e/fs_stall_tui.py" "$B" "$T/fs_stall"
    # quit lines (omp shutdown / postmortem): a silent close, Resume this session with; SIGTERM's recovery hints
    check "tui quit"  "quit tui ok"  python3 -I "$ROOT/tests/e2e/quit_tui.py" "$B" "$T/quit_tui"
    # /fork pane|window|tab (omp #handleForkTerminalCommand): a fake tmux records `split-window … -- env … omc … --fork
    # <file>`, the session keeps running, the recorded command opens the fork; errors without a multiplexer
    check "tui fork pane"  "fork pane ok"  python3 -I "$ROOT/tests/e2e/fork_pane_tui.py" "$B" "$T/fork_pane"
fi
# exit diagnostics (omp exit-diagnostics.ts, postmortem.ts): tool_execution_start markers, session_exit on a normal end,
# SIGTERM (exit 143, recovery hints, pending tool calls, interrupted turn) and SIGINT
check "exit records"   "exit records ok"  python3 -I "$ROOT/tests/e2e/exit_records.py" "$B" "$T/exit_records"
check "acp file cmd"   "stop end_turn"  python3 -I "$ROOT/tests/e2e/acp_client.py" "$B" "/init"
grep -q "synthesize findings into one AGENTS.md" "$T/req.jsonl" && echo "   ok  acp /init expanded" || { echo "   FAIL acp /init expanded"; fail=1; }
mkdir -p .omc/commands
printf -- '---\ndescription: Print cmd\n---\nPrinted $1 and $2\n' > .omc/commands/pc.md
check "print file cmd" "plain answer"  "$B" --model mock/mock-1 -p "/pc one two"
grep -q "Printed one and two" "$T/req.jsonl" && echo "   ok  print /pc expanded" || { echo "   FAIL print /pc expanded"; fail=1; }
rm -rf .omc/commands
# Claude plugin command and skill bodies resolve ${CLAUDE_PLUGIN_ROOT} / ${OMP_PLUGIN_ROOT} to the install path (omp 5a5b5a4e22)
mkdir -p "$T/plgwork/.omc/plugins" "$T/plgpkg/commands" "$T/plgpkg/skills/greet" "$T/plgpkg/.claude-plugin"
printf '{"name":"demo"}' > "$T/plgpkg/.claude-plugin/plugin.json"
printf '{"version":2,"plugins":{"demo@mk":[{"scope":"project","installPath":"%s"}]}}' "$T/plgpkg" > "$T/plgwork/.omc/plugins/installed_plugins.json"
printf -- '---\ndescription: Plugin cmd\n---\nRun ${CLAUDE_PLUGIN_ROOT}/bin/tool and ${OMP_PLUGIN_ROOT}/x\n' > "$T/plgpkg/commands/hello.md"
printf -- '---\nname: greet\ndescription: Greets\n---\nScript at ${CLAUDE_PLUGIN_ROOT}/scripts/g.sh\n' > "$T/plgpkg/skills/greet/SKILL.md"
(cd "$T/plgwork" && timeout 30 "$B" --model mock/mock-1 --no-session -p "/demo:hello" </dev/null >/dev/null 2>&1)
check "plugin cmd root"   "Run $T/plgpkg/bin/tool and $T/plgpkg/x"  cat "$T/req.jsonl"
(cd "$T/plgwork" && ( echo '{"id":"1","type":"prompt","message":"/skill:greet"}'; sleep 2 ) | timeout 30 "$B" --model mock/mock-1 --no-session --mode rpc >/dev/null 2>&1)
check "plugin skill root" "Script at $T/plgpkg/scripts/g.sh"  cat "$T/req.jsonl"
# a positional /skill: runs the skill in print mode, the piped text joins its args; piped text never selects one
# (omp 883e5dd019, 5982a5adca, 92f05bc345, 2ef4227f95; checked against omp 19.4.0)
(cd "$T/plgwork" && echo "PIPED CTX" | timeout 30 "$B" --model mock/mock-1 --no-session -p "/skill:greet do it" >/dev/null 2>&1)
check "print skill ctx"   'User: PIPED CTX\ndo it'  cat "$T/req.jsonl"
(cd "$T/plgwork" && echo "/skill:greet" | timeout 30 "$B" --model mock/mock-1 --no-session -p "piped only" >/dev/null 2>&1)
check "piped no skill"    'plain prompt'  bash -c "tail -n 1 '$T/req.jsonl' | grep -q 'skill; follow its instructions' && echo skill || echo plain prompt"
# Amazon Bedrock ConverseStream against a mock that verifies SigV4 independently and speaks event-stream
BPORT=$((PORT + 1))
MOCK_LOG="$T/bedrock.jsonl" MOCK_BEDROCK_BEARER=br-token python3 -I "$ROOT/tests/e2e/mock_bedrock.py" $BPORT & BPID=$!
trap 'kill $(jobs -p) $MPID $BPID 2>/dev/null; rm -rf "$T"' EXIT
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$BPORT) 2>/dev/null && break; sleep 0.1; done
cp "$T/agent/models.yml" "$T/models.yml.bak"
printf '  amazon-bedrock:\n    baseUrl: http://127.0.0.1:%s\n' $BPORT >> "$T/agent/models.yml"
BM=amazon-bedrock/us.anthropic.claude-sonnet-4-5-20250929-v1:0
BENV=(env -u AWS_PROFILE -u AWS_SESSION_TOKEN -u AWS_BEARER_TOKEN_BEDROCK -u AWS_DEFAULT_REGION -u AWS_WEB_IDENTITY_TOKEN_FILE \
    -u AWS_CONTAINER_CREDENTIALS_RELATIVE_URI -u AWS_CONTAINER_CREDENTIALS_FULL_URI -u AWS_ACCESS_KEY_ID -u AWS_SECRET_ACCESS_KEY \
    HOME="$T" AWS_REGION=us-west-2 AWS_EC2_METADATA_DISABLED=true AWS_CONFIG_FILE="$T/none" AWS_SHARED_CREDENTIALS_FILE="$T/none")
check "bedrock models"  "Amazon Bedrock ("      "${BENV[@]}" AWS_ACCESS_KEY_ID=AKIDMOCK AWS_SECRET_ACCESS_KEY=mock-secret "$B" models sonnet-4-5
check "bedrock text"    "plain bedrock answer"  "${BENV[@]}" AWS_ACCESS_KEY_ID=AKIDMOCK AWS_SECRET_ACCESS_KEY=mock-secret "$B" --model "$BM" --no-session -p "hi"
check "bedrock tool"    "Tool said: br-e2e"     "${BENV[@]}" AWS_ACCESS_KEY_ID=AKIDMOCK AWS_SECRET_ACCESS_KEY=mock-secret "$B" --model "$BM" --no-session -p "bash:echo br-e2e"
check "bedrock bearer"  "plain bedrock answer"  "${BENV[@]}" AWS_BEARER_TOKEN_BEDROCK=br-token "$B" --model "$BM" --no-session -p "hi"
check "bedrock bad sig" 'Bedrock HTTP 403: {"message": "The request signature we calculated does not match'  "${BENV[@]}" AWS_ACCESS_KEY_ID=AKIDMOCK AWS_SECRET_ACCESS_KEY=wrong "$B" --model "$BM" --no-session -p "hi"
check "bedrock no creds" "No API key found for amazon-bedrock."  "${BENV[@]}" "$B" --model "$BM" --no-session -p "hi"
grep -q '"path": "/model/us.anthropic.claude-sonnet-4-5-20250929-v1%3A0/converse-stream"' "$T/bedrock.jsonl" && echo "   ok  bedrock request path" || { echo "   FAIL bedrock request path"; fail=1; }
grep -q '"toolResult": {"toolUseId": "tooluse_mock1"' "$T/bedrock.jsonl" && echo "   ok  bedrock toolResult replay" || { echo "   FAIL bedrock toolResult replay"; fail=1; }
cp "$T/models.yml.bak" "$T/agent/models.yml"
# Google: Vertex AI via Application Default Credentials (service-account RS256 JWT -> token endpoint), against a local
# mock; no real creds. omp 8203466db6 removed google-antigravity and the Cloud Code Assist api (google-gemini-cli).
GPORT=$((PORT + 2))
MOCK_LOG="$T/google.jsonl" python3 -I "$ROOT/tests/e2e/mock_google.py" $GPORT & GPID=$!
trap 'kill $(jobs -p) $MPID $BPID $GPID 2>/dev/null; rm -rf "$T"' EXIT
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$GPORT) 2>/dev/null && break; sleep 0.1; done
printf '  google-vertex:\n    baseUrl: http://127.0.0.1:%s\n' $GPORT >> "$T/agent/models.yml"
GENV=(env -u GOOGLE_APPLICATION_CREDENTIALS -u GOOGLE_CLOUD_ACCESS_TOKEN -u CLOUDSDK_AUTH_ACCESS_TOKEN -u GOOGLE_CLOUD_API_KEY \
    -u GOOGLE_CLOUD_PROJECT -u GCP_PROJECT -u GCLOUD_PROJECT -u GOOGLE_VERTEX_LOCATION -u GOOGLE_CLOUD_LOCATION -u VERTEX_LOCATION \
    HOME="$T" GCE_METADATA_HOST=127.0.0.1:1)
if openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$T/sa.pem" 2>/dev/null; then
    python3 -I -c 'import json,sys; print(json.dumps({"type":"service_account","client_email":"sa@mock.iam.gserviceaccount.com","private_key":open(sys.argv[1]).read(),"private_key_id":"k1","token_uri":"http://127.0.0.1:%s/token" % sys.argv[2]}))' "$T/sa.pem" $GPORT > "$T/sa.json"
    VENV=("${GENV[@]}" GOOGLE_APPLICATION_CREDENTIALS="$T/sa.json" GOOGLE_CLOUD_PROJECT=proj-v GOOGLE_CLOUD_LOCATION=us-central1)
    check "vertex models"     "Google Vertex AI ("       "${VENV[@]}" "$B" models gemini-3.1-pro-preview
    check "vertex adc text"   "plain google answer"   "${VENV[@]}" "$B" --model google-vertex/gemini-3.1-pro-preview --no-session -p "hi"
    check "vertex adc tool"   "Tool said: vx-e2e"     "${VENV[@]}" "$B" --model google-vertex/gemini-3.1-pro-preview --no-session -p "bash:echo vx-e2e"
    # a long decode split into segments (Gemini 4 Hydrogen, finishReason CONTINUATION + continuationToken) resumes
    # with the token into one answer (omp 1aa73b27a5)
    check "vertex continuation" "seg1 seg2 seg3"  "${VENV[@]}" "$B" --model google-vertex/gemini-3.1-pro-preview --no-session -p "segments:3"
    grep -q '"continuationToken": "tok-2"' "$T/google.jsonl" && echo "   ok  vertex continuation token" || { echo "   FAIL vertex continuation token"; fail=1; }
    check "vertex no project" "No API key found for google-vertex."  "${GENV[@]}" GOOGLE_APPLICATION_CREDENTIALS="$T/sa.json" "$B" --model google-vertex/gemini-3.1-pro-preview --no-session -p "hi"
    grep -q '"path": "/v1beta1/projects/proj-v/locations/us-central1/publishers/google/models/gemini-3.1-pro-preview:streamGenerateContent?alt=sse", "ua": "[^"]*", "auth": "Bearer ya29.mock-sa"' "$T/google.jsonl" \
        && echo "   ok  vertex request path" || { echo "   FAIL vertex request path"; fail=1; }
fi
check "vertex no adc"     "No models matching \"gemini-3.1-pro-preview\""      "${GENV[@]}" "$B" models gemini-3.1-pro-preview
cp "$T/agent/auth.json" "$T/auth.json.bak" 2>/dev/null
FAR=$(( $(date +%s) * 1000 + 3600000 ))
printf '{"google-gemini-cli":{"type":"oauth","access":"cca-token","refresh":"r1","expires":%s,"projectId":"proj-cca","email":"me@example.com"},"google-antigravity":{"type":"oauth","access":"cca-token","refresh":"r2","expires":%s,"projectId":"proj-cca"}}' \
    $FAR $FAR > "$T/agent/auth.json"
# stored google-gemini-cli / google-antigravity logins are inert: both providers are gone (omp 8203466db6)
check "gemini-cli retired" 'No models matching "google-gemini-cli/"'  "${GENV[@]}" "$B" models google-gemini-cli/
check "antigravity retired" 'No models matching "google-antigravity/"'  "${GENV[@]}" "$B" models google-antigravity/
check "antigravity login"  "Unknown OAuth provider 'google-antigravity'"  "${GENV[@]}" bash -c 'printf "no\n" | "$0" login google-antigravity' "$B"
if [ -f "$T/auth.json.bak" ]; then mv "$T/auth.json.bak" "$T/agent/auth.json"; else rm -f "$T/agent/auth.json"; fi
# wildcard modelOverrides keys layer in file order under the model's own key (omp 756bd6a05d)
mkdir -p "$T/wovr"
printf 'providers:\n  anthropic:\n    modelOverrides:\n      "claude-*":\n        contextWindow: 123000\n        maxTokens: 1111\n      "*-opus-4-6":\n        maxTokens: 2222\n      claude-opus-4-6:\n        contextWindow: 333000\n' > "$T/wovr/models.yml"
check "wildcard overrides" $'claude-opus-4-5          │    123K │    1.1K'  env OMC_CODING_AGENT_DIR="$T/wovr" ANTHROPIC_API_KEY=x "$B" models claude-opus-4-
check "wildcard own key"  $'claude-opus-4-6          │    333K │    2.2K'  env OMC_CODING_AGENT_DIR="$T/wovr" ANTHROPIC_API_KEY=x "$B" models claude-opus-4-
# an authored maxTokens is the request's cap on openai-compatible hosts, not the 64k catalog clamp (omp b973420c70)
mkdir -p "$T/amax" && sed 's/^        maxTokens: 4096$/        maxTokens: 131072/' "$T/agent/models.yml" > "$T/amax/models.yml"
check "authored maxTokens" "cap 131072"  bash -c "OMC_CODING_AGENT_DIR='$T/amax' timeout 30 '$B' --model mock/mock-1 --no-session -p 'say:x' >/dev/null 2>&1 </dev/null; python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])][-1]; print(\"cap\", r.get(\"max_completion_tokens\", r.get(\"max_tokens\")))' '$T/req.jsonl'"
# Cursor agent (Connect + protobuf over HTTP/1.1: RunSSE stream + BidiAppend unary appends, exec channel, KV blobs)
CPORT=$((PORT + 3))
MOCK_LOG="$T/cursor.jsonl" MOCK_CURSOR_TOKEN=cur-token python3 -I "$ROOT/tests/e2e/mock_cursor.py" $CPORT & CPID=$!
trap 'kill $(jobs -p) $MPID $BPID $GPID $CPID 2>/dev/null; rm -rf "$T"' EXIT
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$CPORT) 2>/dev/null && break; sleep 0.1; done
printf '  cursor:\n    baseUrl: http://127.0.0.1:%s\n' $CPORT >> "$T/agent/models.yml"
CENV=(env HOME="$T" CURSOR_ACCESS_TOKEN=cur-token)
CM=cursor/claude-4.5-sonnet
mkdir -p "$T/cur" && printf 'cursor line one\ncursor line two\n' > "$T/cur/r.txt"
check "cursor text"     "plain cursor answer"   "${CENV[@]}" "$B" --model "$CM" --no-session -p "hi"
check "cursor shell"    "Tool said: cur-e2e"    "${CENV[@]}" "$B" --model "$CM" --session-dir "$T/cur" -p "bash:echo cur-e2e"
check "cursor history"  "user,assistant,tool,assistant"  "${CENV[@]}" "$B" --model "$CM" --session-dir "$T/cur" -c -p "history"
check "cursor read"     "Read said: cursor line one"     "${CENV[@]}" "$B" --model "$CM" --no-session -p "read:$T/cur/r.txt"
check "cursor help read" "Read said: help://read/sources"  "${CENV[@]}" "$B" --model "$CM" --no-session -p "read:help://read"
printf 'orig\n' > "$T/cur/e.txt"
check "cursor edit order" "Order: write,shell; Shell said: edited"  "${CENV[@]}" "$B" --model "$CM" --no-session -p "editorder:$T/cur/e.txt"
printf 'orig\n' > "$T/cur/e2.txt"
"${CENV[@]}" timeout 30 "$B" --model "$CM" --no-session --mode json -p "editorder:$T/cur/e2.txt" </dev/null > "$T/cur/edit.jsonl" 2>&1
check "cursor edit card" "edit -1|orig\n+1|edited; no read/write cards"  python3 -I -c 'import json,sys
ev=[json.loads(l) for l in open(sys.argv[1]) if l.startswith("{")]
ex=[(e["type"],e.get("toolName")) for e in ev if e.get("type","").startswith("tool_execution") and e.get("toolCallId")=="call_edit_1"]
end=[e for e in ev if e.get("type")=="tool_execution_end" and e.get("toolCallId")=="call_edit_1"]
print(end[0]["toolName"], end[0]["result"]["details"]["diff"].split("\n",1)[1].replace("\n","\\n") if ex==[("tool_execution_end","edit")] else ex, end="; no read/write cards\n")' "$T/cur/edit.jsonl"
check "cursor mcp"      "MCP said: "            "${CENV[@]}" "$B" --model "$CM" --no-session -p 'mcp:glob:{"path":"**/*.txt"}'
check "cursor end err"  "Connect error resource_exhausted: Error"  "${CENV[@]}" "$B" --model "$CM" --no-session -p "fail"
check "cursor retry"    "recovered"             "${CENV[@]}" "$B" --model "$CM" --no-session -p "flaky"
check "cursor 401"      "Cursor RunSSE failed with HTTP 401"  env HOME="$T" CURSOR_ACCESS_TOKEN=wrong "$B" --model "$CM" --no-session -p "hi"
check "cursor effort"   "plain cursor answer"   "${CENV[@]}" "$B" --model cursor/gpt-5.4 --thinking high --no-session -p "hi"
# omitThinking: Cursor's thinking streams as empty deltas and the block stays empty (omp c97e3834dc)
[ -f "$T/agent/config.yml" ] && cp "$T/agent/config.yml" "$T/agent/config.yml.bak"
printf 'omitThinking: true\n' >> "$T/agent/config.yml"
check "cursor omit thinking" "thinking blocks: ['']"  bash -c "${CENV[*]} timeout 30 '$B' --model '$CM' --no-session --mode json -p hi </dev/null 2>/dev/null | python3 -I -c 'import json,sys
ev=[json.loads(l) for l in sys.stdin if l.startswith(\"{\")]
m=[e[\"message\"] for e in ev if e.get(\"type\")==\"message_end\" and e[\"message\"].get(\"role\")==\"assistant\"][-1]
print(\"thinking blocks:\", [b[\"thinking\"] for b in m[\"content\"] if b[\"type\"]==\"thinking\"])'"
if [ -f "$T/agent/config.yml.bak" ]; then mv "$T/agent/config.yml.bak" "$T/agent/config.yml"; else rm -f "$T/agent/config.yml"; fi
check "cursor json"     '"toolName":"bash"'     "${CENV[@]}" "$B" --model "$CM" --no-session --mode json -p "bash:echo j"
check "cursor 24h cap"  '"timeout":3600'       "${CENV[@]}" "$B" --model "$CM" --no-session --mode json -p "bash24h:echo j"
grep -q '"requestedModel": "gpt-5.4", "maxMode": false, "parameters": \[{"id": "context", "value": "272k"}, {"id": "reasoning", "value": "high"}, {"id": "fast", "value": "false"}\]' "$T/cursor.jsonl" \
    && echo "   ok  cursor effort parameters" || { echo "   FAIL cursor effort parameters"; fail=1; }
grep -q '"modelDetails": "gpt-5.4-high"' "$T/cursor.jsonl" && echo "   ok  cursor model details" || { echo "   FAIL cursor model details"; fail=1; }
grep -q '"clientVersion": "cli-2026.09.02-c22c1a3", "clientType": "cli", "streaming": "true"' "$T/cursor.jsonl" \
    && echo "   ok  cursor client headers" || { echo "   FAIL cursor client headers"; fail=1; }
# the built-in bash rides along with the pi-agent tools: staged previews resolve through its commands (omp de21c0ac45)
grep -q '"requestContext": {"tools": \[[^]]*"bash"' "$T/cursor.jsonl" && echo "   ok  cursor request context" || { echo "   FAIL cursor request context"; fail=1; }
# pi-agent dynamic tools get their signature rule, and direct mode scopes Cursor's native tools to the granted ones
# (omp d719ad4444, f65fd09117)
grep -q '"dynamicRule": true' "$T/cursor.jsonl" && echo "   ok  cursor dynamic tools rule" || { echo "   FAIL cursor dynamic tools rule"; fail=1; }
check "cursor allowed tools" "shell=True mcp=True res=True" python3 -I -c 'import json,sys
r=[json.loads(l) for l in open(sys.argv[1])]; a=[x["allowedTools"] for x in r if x.get("allowedTools") is not None][-1].split(",")
print("shell=%s mcp=%s res=%s" % ("shell_tool_call" in a, "mcp_tool_call" in a, "read_mcp_resource_tool_call" in a))' "$T/cursor.jsonl"
grep -q '"originalRequestId": "[0-9a-f-]\{36\}"' "$T/cursor.jsonl" && echo "   ok  cursor retry original id" || { echo "   FAIL cursor retry original id"; fail=1; }
# Cursor login hook (deep-control browser login polled with the PKCE verifier) and token refresh, against the mock
CAUTH=(env HOME="$T" OMC_TEST_CURSOR_API="http://127.0.0.1:$CPORT" OMC_NO_BROWSER=1)
check "cursor login"    "Logged in to Cursor as dev@example.com"  "${CAUTH[@]}" "$B" login cursor
grep -q '"email": "dev@example.com"' "$T/agent/auth.json" && echo "   ok  cursor login email" || { echo "   FAIL cursor login email"; fail=1; }
grep -q '"verifier": 128' "$T/cursor.jsonl" && echo "   ok  cursor login verifier" || { echo "   FAIL cursor login verifier"; fail=1; }
python3 -I -c 'import json,sys; p=sys.argv[1]; d=json.load(open(p)); d["cursor"]["expires"]=1; json.dump(d,open(p,"w"))' "$T/agent/auth.json"
check "cursor refresh"  "plain cursor answer"   "${CAUTH[@]}" "$B" --model "$CM" --no-session -p "hi"
grep -q '"refresh": {"grant_type": "refresh_token"' "$T/cursor.jsonl" && echo "   ok  cursor refresh request" || { echo "   FAIL cursor refresh request"; fail=1; }
"$B" logout cursor >/dev/null 2>&1 </dev/null
cp "$T/models.yml.bak" "$T/agent/models.yml"
# structured reads: archives, SQLite, PDF, notebooks (fixtures generated with Python's zipfile/tarfile/sqlite3)
if python3 -I "$ROOT/tests/readfmt_fixtures.py" fx >/dev/null 2>&1; then
    check "read zip list"     "hello.txt (16B)"                "$B" --model mock/mock-1 -p "read:fx/t.zip"
    check "read zip member"   "row 12"                         "$B" --model mock/mock-1 -p "read:fx/t.zip:many.txt:12-12"
    check "read zip missing"  "not found inside archive"       "$B" --model mock/mock-1 -p "read:fx/t.zip:nope.txt"
    check "read tgz symlink"  "alpha tar"                      "$B" --model mock/mock-1 -p "read:fx/t.tgz:d/link.txt"
    check "read sqlite list"  "users (3000 rows)"              "$B" --model mock/mock-1 -p "read:fx/t.db"
    check "read sqlite table" "[2995 more rows; append :users?limit=20&offset=5"  "$B" --model mock/mock-1 -p "read:fx/t.db:users"
    check "read sqlite row"   "name: user0042"                 "$B" --model mock/mock-1 -p "read:fx/t.db:users:42"
    check "read sqlite query" "| key499 | 249001 |"           "$B" --model mock/mock-1 -p "read:fx/t.db?q=SELECT * FROM kv ORDER BY v DESC LIMIT 1"
    check "read sqlite wal"   "wal row 5"                      "$B" --model mock/mock-1 -p "read:fx/wal.db:events?where=id%3E4"
    check "read pdf"          "Hello PDF world"                "$B" --model mock/mock-1 -p "read:fx/simple.pdf"
    check "read pdf page"     "From the form"                  "$B" --model mock/mock-1 -p "read:fx/simple.pdf:page2.png"
    check "read pdf objstm"   "Ünïcode ✓ ok"                   "$B" --model mock/mock-1 -p "read:fx/objstm.pdf"
    check "read pdf in zip"   "Second line"                    "$B" --model mock/mock-1 -p "read:fx/docs.zip:papers/simple.pdf"
    check "read notebook"     "# %%% [code] cell:9"            "$B" --model mock/mock-1 -p "read:fx/t.ipynb"
fi
# Memory (memory.backend=local): learn -> learned.md, startup pipeline (phase 1 + 2) -> memory_summary.md / skills,
# memory block in the next system prompt, memory:// reads; auto-learn manage_skill + private capture turn
MA="$T/magent"; mkdir -p "$MA" "$T/mwork"
cp "$T/agent/models.yml" "$MA/models.yml"
printf 'modelRoles:\n  default: mock/mock-1\nmemory:\n  backend: local\nmemories:\n  minRolloutIdleHours: 0\n  stage1LeaseSeconds: 1\n  phase2LeaseSeconds: 1\nautolearn:\n  enabled: true\n  autoContinue: true\n  minToolCalls: 1\n' > "$MA/config.yml"
MENV=(env OMC_CODING_AGENT_DIR="$MA")
MROOT="$MA/memories/--$(cd "$T/mwork" && pwd | sed 's#^/##; s#[/:]#-#g')--"
pushd "$T/mwork" >/dev/null
check "learn tool"      "Lesson stored."        "${MENV[@]}" "$B" --model mock/mock-1 -p 'call:learn:{"memory":"Run <make test> before commit; key_ab12cd34ef56gh78","context":"ci"}'
check "learned.md"      "- Run make test before commit; [REDACTED] _(context: ci)_"  cat "$MROOT/learned.md"
check "manage_skill"    'Created managed skill "e2e-skill" (managed-skills/e2e-skill/SKILL.md)'  "${MENV[@]}" "$B" --model mock/mock-1 -p 'call:manage_skill:{"action":"create","name":"e2e-skill","description":"Use for e2e <tests>","body":"Do the thing."}'
check "managed SKILL.md" $'---\nname: e2e-skill\ndescription: Use for e2e tests\nx-omp-provenance:\n  generator: manage_skill\n  created: '  cat "$MA/managed-skills/e2e-skill/SKILL.md"
check "managed SKILL.md body" $'\n---\n\nDo the thing.'  cat "$MA/managed-skills/e2e-skill/SKILL.md"
check "managed listed"  "Do the thing."         "${MENV[@]}" "$B" --model mock/mock-1 -p "read:skill://e2e-skill"
check "manage dup"      "already exists"        "${MENV[@]}" "$B" --model mock/mock-1 -p 'call:manage_skill:{"action":"create","name":"e2e-skill","description":"d","body":"b"}'
# the previous runs are idle rollouts now: a slow prompt keeps this process alive while startup consolidates them.
# Each short -p run above also starts the memory pipeline and is torn down mid-flight; like omp, an aborted phase
# leaves its lease until it expires, which would block this run's consolidation. Short leases + a 2 s wait make
# that deterministic (it used to depend on how fast the filesystem under TMPDIR is).
sleep 2
check "memory startup"  "done"                  "${MENV[@]}" "$B" --model mock/mock-1 -p "slow:10:done"
for _ in $(seq 50); do [ -f "$MROOT/memory_summary.md" ] && break; sleep 0.2; done
check "memory summary"  "MOCK SUMMARY from consolidation"  cat "$MROOT/memory_summary.md"
check "memory skill"    "echo mock"             cat "$MROOT/skills/mock-skill/scripts/run.sh"
check "memory rollout"  "Mock rollout summary." bash -c "cat '$MROOT'/rollout_summaries/*-mock_slug.md"
check "memory raw"      "[REDACTED]"            cat "$MROOT/raw_memories.md"
check "memory evil path" "absent"               bash -c "[ -e '$MROOT/skills/evil' ] || [ -e '$MROOT/skills/mock-skill/evil' ] && echo present || echo absent"
check "memory read url" "MOCK SUMMARY"          "${MENV[@]}" "$B" --model mock/mock-1 -p "read:memory://root"
check "memory url trav" "not allowed"           "${MENV[@]}" "$B" --model mock/mock-1 -p "read:memory://root/../x"
"${MENV[@]}" "$B" --model mock/mock-1 -p "hello memory" </dev/null >/dev/null 2>&1
python3 -I -c '
import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
r=[x for x in rs if x.get("tools") and "hello memory" in json.dumps(x["messages"][-1])][-1]
s=r["messages"][0]["content"]; s=s if isinstance(s,str) else "".join(p.get("text","") for p in s)
ok="Memory summary:\nMOCK SUMMARY from consolidation" in s and "Learned lessons" in s and "## Auto-Learn (experimental)" in s and "- memory://root: project-memory summary." in s
print("ok" if ok else "missing memory block")' "$T/req.jsonl" | grep -q '^ok$' && echo "   ok  memory prompt block" || { echo "   FAIL memory prompt block"; fail=1; }
# resumed sessions reuse the memory block their first request carried (omp b8bdf256a2, 52fc22b028): a lesson another
# session adds later reaches a new session, not the resumed one's system prompt
printf -- '- Late lesson from another session\n' >> "$MROOT/learned.md"
timeout 60 "${MENV[@]}" "$B" --model mock/mock-1 -c -p "say:resumed memory" </dev/null >/dev/null 2>&1
timeout 60 "${MENV[@]}" "$B" --model mock/mock-1 -p "say:fresh memory" </dev/null >/dev/null 2>&1
check "memory snapshot resume" "resumed=False fresh=True recorded=True" python3 -I -c '
import glob,json,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
def sysp(w):
    r=[x for x in rs if x.get("tools") and w in json.dumps(x["messages"][-1])][-1]
    s=r["messages"][0]["content"]; return s if isinstance(s,str) else "".join(p.get("text","") for p in s)
rec=any("\"customType\": \"memory-snapshot\"" in l.replace("\"customType\":\"", "\"customType\": \"") for f in glob.glob(sys.argv[2] + "/sessions/*/*.jsonl") for l in open(f))
print("resumed=%s fresh=%s recorded=%s" % ("Late lesson" in sysp("say:resumed memory"), "Late lesson" in sysp("say:fresh memory"), rec))' "$T/req.jsonl" "$MA"
# auto-continue capture: one tool call reaches minToolCalls; rpc mode keeps the session alive for the private turn
printf '%s\n' '{"id":"1","type":"prompt","message":"bash:echo cap"}' | (cat; sleep 3) | "${MENV[@]}" "$B" --model mock/mock-1 --mode rpc >/dev/null 2>&1
grep -q 'Automated capture turn' "$T/req.jsonl" && echo "   ok  autolearn capture turn" || { echo "   FAIL autolearn capture turn"; fail=1; }
python3 -I -c '
import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
c=[x for x in rs if "Automated capture turn" in json.dumps(x.get("messages",[])[-1:])]
main=[x for x in rs if x.get("tools") and "Automated capture turn" not in json.dumps(x.get("messages",[]))]
same=bool(c) and bool(main) and c[-1]["tools"]==main[-1]["tools"]
print("capture tools same-as-main=%s has=%s" % (same, {"learn","manage_skill"} <= {t["function"]["name"] for t in c[-1]["tools"]} if c else None))' "$T/req.jsonl" | grep -q "same-as-main=True has=True" && echo "   ok  autolearn capture tools" || { echo "   FAIL autolearn capture tools"; fail=1; }
popd >/dev/null
# LSP (only when clangd is installed)
if command -v clangd >/dev/null; then
    # omp only configures servers whose root markers exist in the cwd (.clangd here)
    mkdir -p lspw && pushd lspw >/dev/null && : > .clangd
    printf 'static int add(int a, int b) { return a + b; }\nint main(void) { return add(1, 2); }\n' > l.c
    lsp() { tc lsp "$1"; }
    check "lsp status"      "Language servers: clangd (configured, not started)" "$B" --model mock/mock-1 -p "$(lsp '{"action":"status"}')"
    check "lsp definition"  $'Found 1 definition(s):\n  l.c:1:12\n    1: static int add'  "$B" --model mock/mock-1 -p "$(lsp '{"action":"definition","file":"l.c","line":2,"symbol":"add"}')"
    check "lsp symbols"     $'Symbols in l.c:\n\xe2\x9f\xb2 add int (int, int) @ line 1'  "$B" --model mock/mock-1 -p "$(lsp '{"action":"symbols","file":"l.c"}')"
    check "lsp no symbol"   'LSP error: Symbol "nope" not found on line 2; occurs nowhere in the file'  "$B" --model mock/mock-1 -p "$(lsp '{"action":"hover","file":"l.c","line":2,"symbol":"nope"}')"
    printf 'int main(void) { return nope; }\n' > bad.c
    check "lsp diagnostics" $'1 error(s):\n# bad.c\n  1:25 [error] [clang] Use of undeclared identifier \'nope\' (undeclared_var_use)' \
        "$B" --model mock/mock-1 -p "$(lsp '{"action":"diagnostics","file":"bad.c"}')"
    check "lsp write diags" $'\n\nLSP Diagnostics (1 error(s)):\n# bad2.c\n  1:25 [error] [clang] Use of undeclared identifier'  "$B" --model mock/mock-1 -p 'write:bad2.c:int main(void) { return nope; }'
    popd >/dev/null
fi
# credential shapes from logins -> provider request URL/headers (mock_providers.py)
source "$ROOT/tests/e2e/providers_transport.sh"
source "$ROOT/tests/e2e/tools_1990.sh"
source "$ROOT/tests/e2e/providers_devin.sh"
source "$ROOT/tests/e2e/providers_gitlab.sh"
source "$ROOT/tests/e2e/providers_kiro.sh"
source "$ROOT/tests/e2e/images.sh"
source "$ROOT/tests/e2e/compaction.sh"
source "$ROOT/tests/e2e/magic_edit.sh"
source "$ROOT/tests/e2e/date_reminder.sh"
source "$ROOT/tests/e2e/leaked_thinking.sh"
source "$ROOT/tests/e2e/cli.sh"
source "$ROOT/tests/e2e/leftover.sh"
source "$ROOT/tests/e2e/session_env.sh"
source "$ROOT/tests/e2e/provider_knobs.sh"
source "$ROOT/tests/e2e/provider_threads.sh"
source "$ROOT/tests/e2e/provider_wire.sh"
source "$ROOT/tests/e2e/provider_responses_ws.sh"
source "$ROOT/tests/e2e/usage.sh"
source "$ROOT/tests/e2e/websearch.sh"
source "$ROOT/tests/e2e/settings.sh"
source "$ROOT/tests/e2e/update.sh"
source "$ROOT/tests/e2e/stall.sh"
source "$ROOT/tests/e2e/mcp_cache.sh"
source "$ROOT/tests/e2e/mcp_modern.sh"
source "$ROOT/tests/e2e/first_request.sh"
source "$ROOT/tests/e2e/thinking_probe.sh"
source "$ROOT/tests/e2e/agent_core.sh"
source "$ROOT/tests/e2e/refusal.sh"
source "$ROOT/tests/e2e/cachewarm.sh"
# provider logins over stdin (omc login) against tests/e2e/mock_auth.py
APORT=$((PORT + 7)); python3 -I "$ROOT/tests/e2e/mock_auth.py" $APORT & APID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$APORT) 2>/dev/null && break; sleep 0.1; done
AB="http://127.0.0.1:$APORT"
mkdir -p "$T/lagent"
LENV=(env OMC_CODING_AGENT_DIR="$T/lagent" OMC_NO_BROWSER=1 OMC_AUTH_POLL_SCALE_MS=20 KIMI_CODE_OAUTH_HOST="$AB/kimi"
      OMC_AUTH_URL_REWRITE="https://api.x.ai=$AB/xaiapi,https://github.com=$AB/gh,https://api.github.com=$AB/ghapi,https://api.individual.githubcopilot.com=$AB/capi")
check "login api key"      "Logged in to xAI API"          bash -c "printf 'good-key\n' | ${LENV[*]} '$B' login xai"
check "login key stored"   '"key": "good-key"'            cat "$T/lagent/auth.json"
check "login key rejected" "xAI API key validation failed (401)"  bash -c "printf 'bad\n' | ${LENV[*]} '$B' login xai"
check "login device code"  "Enter code: ABCD-1234"        bash -c "${LENV[*]} '$B' login kimi-code </dev/null"
check "login device saved" '"refresh": "kimi-r1"'         cat "$T/lagent/auth.json"
check "login copilot"      "Logged in to GitHub Copilot" bash -c "printf '\n' | ${LENV[*]} '$B' login github-copilot"
check "login list"         "ChatGPT Plus/Pro (Codex, headless/device)"          "$B" login
kill $APID 2>/dev/null
# github tool + pr:// / issue:// through the fake `gh` (tests/e2e/bin-gh: canned acme/widgets data, never GitHub)
mkdir -p "$T/ghagent" "$T/ghcfg"; cp "$T/agent/models.yml" "$T/ghagent/"; printf 'github:\n  enabled: true\n' > "$T/ghagent/config.yml"
GENV=(env -u GH_TOKEN -u GITHUB_TOKEN -u GH_HOST PATH="$ROOT/tests/e2e/bin-gh:$PATH" GH_CONFIG_DIR="$T/ghcfg" OMC_CODING_AGENT_DIR="$T/ghagent")
check "gh repo_view"     "Default branch: main"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"repo_view","repo":"acme/widgets"}')"
check "gh search"        "Labels: bug, p1"       "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"search_issues","query":"crash","repo":"acme/widgets"}')"
check "gh run_watch"     "All jobs passed."      "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"run_watch","run":"1001","repo":"acme/widgets"}')"
check "gh bad op"        "op must be github operation (was \"nope\")"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"nope"}')"
# file_read lists directories and slices line ranges; search_code cites the matched line and explains OR/quotes; pr_update
# edits, then marks ready, in one call (omp 238dc71e77 and follow-ups)
check "gh file_read range"  $'Tool said: 2|\n3|Hello\twidgets.\n\n[Showing lines 2-3 of 3]'  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"file_read","repo":"acme/widgets","path":"README.md:2-"}')"
check "gh file_read tail"  $'Tool said: 3|Hello\twidgets.\n\n[Showing lines 3-3 of 3]'  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"file_read","repo":"acme/widgets","path":"README.md:-1"}')"
check "gh file_read dir"  $'Tool said: # Directory / in acme/widgets\n\nEntries: 3\n\n- [dir] src/\n- [file] README.md\n- [submodule] vendor'  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"file_read","repo":"acme/widgets"}')"
check "gh file_read dir range"  "Line range is not supported for directory 'src'."  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"file_read","repo":"acme/widgets","path":"src/:1-2"}')"
check "gh search_code match"  "  Match: return 1;"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"search_code","query":"frob","repo":"acme/widgets"}')"
check "gh search_code OR"  "Note: GitHub REST /search/code treats OR as a literal word (run separate queries) and requires double quotes for phrases."  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"search_code","query":"nothing OR other","repo":"acme/widgets"}')"
check "gh pr_update"  $'Tool said: # Updated Pull Request #12: Add frobnicator\n\nURL: https://github.com/acme/widgets/pull/12'  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"pr_update","repo":"acme/widgets","pr":"12","title":"Renamed","draft":false}')"
check "gh pr_update partial"  "GraphQL: Could not resolve to a PullRequest with the number of 99. (repository.pullRequest)"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"pr_update","repo":"acme/widgets","pr":"99","state":"closed"}')"
check "gh pr_update empty"  "pr_update requires at least one field to update"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"pr_update","repo":"acme/widgets","pr":"12","body":"  "}')"
check "pr:// view"       "Review Comments (2)"   "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "read:pr://acme/widgets/12"
check "pr:// diff list"  "3. new.txt  +0 -0  [renamed]  (renamed from old.txt)"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "read:pr://acme/widgets/12/diff"
check "issue:// list"    "# Issues in acme/widgets (open, up to 30)"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "read:issue://acme/widgets"
check "issue:// error"   "issue:// resolution failed: GraphQL: Could not resolve"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "read:issue://acme/widgets/999"
# a read is tried once more when its connection dropped; a write is not (omp bbda4e5b6f); search IDs are blob SHAs (f836dcc4e8)
mkdir -p "$T/ghdrop" && printf '#!/bin/sh\necho "$*" >> "%s/log"\nif [ ! -e "%s/dropped" ]; then : > "%s/dropped"; echo "Get https://api.github.com: unexpected EOF" >&2; exit 1; fi\nexec "%s/tests/e2e/bin-gh/gh" "$@"\n' "$T/ghdrop" "$T/ghdrop" "$T/ghdrop" "$ROOT" > "$T/ghdrop/gh" && chmod +x "$T/ghdrop/gh"
check "gh read retried"  "Default branch: main"  "${GENV[@]}" PATH="$T/ghdrop:$PATH" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"repo_view","repo":"acme/widgets"}')"
rm -f "$T/ghdrop/dropped" "$T/ghdrop/log"
check "gh write not retried"  "unexpected EOF"  "${GENV[@]}" PATH="$T/ghdrop:$PATH" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"pr_update","repo":"acme/widgets","pr":"12","title":"Renamed"}')"
check "gh blob sha"  "  Blob SHA: "  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"search_code","query":"frob","repo":"acme/widgets"}')"
check "pr:// encoded slash"  "Invalid pr:// URL: malformed repository"  "${GENV[@]}" "$B" --model mock/mock-1 --no-session -p "read:pr://acme/widgets%2F..%2Fother/12"
# gh's default repo pick: origin over an upstream it is no fork of; a fork's upstream stays (fake gh logs its argv)
mkdir -p "$T/ghorigin/bin" "$T/ghorigin/w" && cat > "$T/ghorigin/bin/gh" <<'SH'
#!/bin/sh
echo "$*" >> "$FAKE_GH_LOG"
case "$*" in
    "repo view --json url -q .url") echo https://github.com/merged/from ;;
    "repo view git@github.com:me/fork.git --json url,parent") printf '{"url":"https://github.com/me/fork","parent":%s}\n' "$FAKE_GH_PARENT" ;;
    api*) echo '{"items":[],"total_count":0}' ;;
esac
SH
chmod +x "$T/ghorigin/bin/gh"
(cd "$T/ghorigin/w" && git init -q . && git remote add origin git@github.com:me/fork.git && git remote add upstream https://github.com/merged/from.git)
GORIGIN=(env -u GH_TOKEN -u GITHUB_TOKEN -u GH_HOST HOME="$T" PATH="$T/ghorigin/bin:$PATH" GH_CONFIG_DIR="$T/ghcfg" OMC_CODING_AGENT_DIR="$T/ghagent" FAKE_GH_LOG="$T/ghorigin/log")
gh_search_q() { : > "$T/ghorigin/log"; (cd "$T/ghorigin/w" && "${GORIGIN[@]}" FAKE_GH_PARENT="$1" timeout 30 "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"search_prs","query":"bug"}')" </dev/null >/dev/null 2>&1); cat "$T/ghorigin/log"; }
gh_search_q null > "$T/ghorigin/a"
check "gh prefers origin"  "repo:me/fork"  cat "$T/ghorigin/a"
gh_search_q '{"name":"from","owner":{"login":"merged"}}' > "$T/ghorigin/b"
check "gh keeps fork parent"  "repo:merged/from"  cat "$T/ghorigin/b"
check "gh needs enable"  "github: command not found"  env PATH="$ROOT/tests/e2e/bin-gh:$PATH" "$B" --model mock/mock-1 --no-session -p "$(tc github '{"op":"repo_view"}')"
# gitlab tool through the fake `glab` (tests/e2e/bin-glab: canned gitlab.example.com/grp/sub/proj data, never GitLab)
mkdir -p "$T/glagent" "$T/glcfg"; cp "$T/agent/models.yml" "$T/glagent/"; printf 'gitlab:\n  enabled: true\n' > "$T/glagent/config.yml"
LENVG=(env -u GITLAB_TOKEN -u GITLAB_ACCESS_TOKEN -u OAUTH_TOKEN -u GITLAB_HOST PATH="$ROOT/tests/e2e/bin-glab:$PATH" GLAB_CONFIG_DIR="$T/glcfg" OMC_CODING_AGENT_DIR="$T/glagent")
check "gl repo_view"     "Default branch: main"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"repo_view"}')"
check "gl mr_discussions" "Summary: 2 unresolved, 1 resolved (4 shown)"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"mr_discussions","mr":"!7"}')"
check "gl search_mrs"    "Scope: gitlab.example.com (global)"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"search_mrs","query":"init"}')"
check "gl pipeline_view" "- [failed] test (30s) — script_failure  id:201"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"pipeline_view","pipeline":"100"}')"
check "gl pipeline_watch" "Last 3 log lines:"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"pipeline_watch","pipeline":"100","tail":3}')"
check "gl job_log"       "Last 5 of 251 log lines:"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"job_log","job":"201","tail":5}')"
# an image a tool command returns is saved to the temp dir, its path on a line after the output (utils/image-temp.ts)
check "bash image saved"  "Image saved: ${TMPDIR:-/tmp}/omc-image-"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"file_read","path":"logo.png"}')"
check "gl mr_note"       "Discussion ID: new0discussion0000000000000000000000000001"  "${LENVG[@]}" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"mr_note","mr":"7","body":"hi"}')"
check "gl needs enable"  "gitlab: command not found"  env PATH="$ROOT/tests/e2e/bin-glab:$PATH" "$B" --model mock/mock-1 --no-session -p "$(tc gitlab '{"op":"repo_view"}')"
# implicit local servers (ollama / llama.cpp / LM Studio discovery) against tests/e2e/mock_local.py
DPORT=$((PORT + 9)); python3 -I "$ROOT/tests/e2e/mock_local.py" $DPORT & DPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$DPORT) 2>/dev/null && break; sleep 0.1; done
mkdir -p "$T/dagent"
DENV=(env -u OMC_NO_LOCAL_DISCOVERY OMC_CODING_AGENT_DIR="$T/dagent" OLLAMA_BASE_URL="http://127.0.0.1:$DPORT/ollama"
      LLAMA_CPP_BASE_URL="http://127.0.0.1:$DPORT/llama" LM_STUDIO_BASE_URL="http://127.0.0.1:$DPORT/lms/v1")
# omp's loopback metadata probes (ollama /api/show, LM Studio /api/v0/models) have 150-250 ms budgets, which a loaded
# test machine can miss (the model then falls back to defaults); retry the fresh discovery until every provider's
# detail probe landed, so the checks test parsing, not scheduling
# `models --json` rows as "provider id ctx=N [reasoning] [vision]"
mrows() { python3 -I -c 'import json,sys
for m in json.load(sys.stdin)["models"]:
    print(m["provider"], m["id"], "ctx=%s" % m["contextWindow"], *(["reasoning"] if m["reasoning"] else []), *(["vision"] if "image" in m["input"] else []))'; }
dmodels() { local o; for _ in 1 2 3 4 5; do rm -f "$T/dagent/local-models.json"; o=$("${DENV[@]}" "$B" models --json 2>/dev/null | mrows)
            [[ $o == *"ctx=40960 reasoning"* && $o == *"qwen2.5-vl-7b ctx=12000"* && $o == *"ctx=16384"* ]] && break; done; printf '%s\n' "$o"; }
DOUT=$(dmodels)
check "discover ollama"    "ollama qwen3:8b ctx=40960 reasoning"  printf '%s\n' "$DOUT"
check "discover llama.cpp" "llama.cpp gemma-local.gguf ctx=16384"  printf '%s\n' "$DOUT"
check "discover lm-studio" "lm-studio qwen2.5-vl-7b ctx=12000 reasoning vision"  printf '%s\n' "$DOUT"
check "discover reported limits" "lm-studio reported-limits ctx=54321"  printf '%s\n' "$DOUT"
check "discover flat window" "lm-studio flat-window ctx=1000000"  printf '%s\n' "$DOUT"
check "discovery cache"    '"baseUrl": "http://127.0.0.1:'"$DPORT"'/lms/v1"'  python3 -I -m json.tool "$T/dagent/local-models.json"
kill $DPID 2>/dev/null
check "cached when down"   "│ llava:7b"  "${DENV[@]}" "$B" models
# listing never runs a `!command` API key; only `models refresh` may (omp d2135f0649)
printf '{"lm-studio":{"type":"api_key","key":"!touch %s"}}' "$T/dagent/cmd-ran" > "$T/dagent/auth.json"
check "models no command"  "not run"  bash -c "${DENV[*]} '$B' models >/dev/null 2>&1 </dev/null; [ -e '$T/dagent/cmd-ran' ] && echo ran || echo 'not run'"
check "refresh runs command" "ran"  bash -c "${DENV[*]} '$B' models refresh >/dev/null 2>&1 </dev/null; [ -e '$T/dagent/cmd-ran' ] && echo ran || echo 'not run'"
rm -f "$T/dagent/auth.json"
# an env var that redirects a built-in local provider to a dead endpoint: omp's header config warning
if python3 -c 'import pty' 2>/dev/null; then
    check "discover warning" "localdisc warn tui ok"  python3 -I "$ROOT/tests/e2e/localdisc_warn_tui.py" "$B" "$T/ldwarn" "$((PORT + 43))"
fi
# a login refreshes that provider's models in the running session (selector-controller.ts refreshProvider), with its key
mkdir -p "$T/lragent" "$T/lrwork"; cp "$T/agent/models.yml" "$T/lragent/"; printf 'setupVersion: 2\n' > "$T/lragent/config.yml"
LRPORT=$((PORT + 41))
( cd "$T/lrwork" && check "login refresh" "login refresh ok" python3 -I "$ROOT/tests/e2e/login_refresh.py" "$B" "$ROOT/tests/e2e/mock_local.py" "$T/lragent" "$LRPORT" )
# Alt+P past the discovery TTL re-runs discovery in the background and the open picker lists a newly loaded local model
# (omp c9e8ae3134)
if python3 -c 'import pty' 2>/dev/null; then
    check "picker refresh" $'picker ok\nrefreshed ok'  python3 -I "$ROOT/tests/e2e/picker_refresh_tui.py" "$B" "$ROOT/tests/e2e/mock_local.py" "$T/pref" "$((PORT + 47))"
fi
check "perf recorded"      '"mock/mock-1"'  cat "$T/agent/model-perf.json"
# default-on agent guards and auto thinking (WP-3 / WP-12); request_diff.sh checks the same scenarios against omp
REQS='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])][int(sys.argv[2]):]; r=[x for x in r if x.get("tools") or len(sys.argv)>3]
def t(m):
    c=m.get("content"); return c if isinstance(c,str) else "".join(b.get("text","") for b in c or [])
print(len(r)); [print(x.get("reasoning_effort","-"), "|".join(t(m) for m in x["messages"][1:])) for x in r]'
mark() { wc -l < "$T/req.jsonl"; }
n=$(mark); "$B" --model mock/mock-1 --no-session -p 'say:ok ultrathink and `orchestrate`' >/dev/null 2>&1 </dev/null
check "ultrathink notice" "<system-notice>"$'\n'"Multi-step reasoning"  python3 -I -c "$REQS" "$T/req.jsonl" $n
out=$(python3 -I -c "$REQS" "$T/req.jsonl" $n); [[ "$out" != *"orchestration request"* ]] && echo "   ok  keyword in code span" || { echo "   FAIL keyword in code span"; fail=1; }
n=$(mark); "$B" --model mock/mock-1 --no-session -p 'say:' >/dev/null 2>&1 </dev/null
check "empty stop retry" "Stopped without actionable output; task incomplete."  python3 -I -c "$REQS" "$T/req.jsonl" $n
n=$(mark); "$B" --model mock/mock-1 --no-session -p 'calls:[["bash",{"command":"echo same"}],["bash",{"command":"echo same"}],["bash",{"command":"echo same"}],["bash",{"command":"echo same"}],["bash",{"command":"echo same"}],["bash",{"command":"echo same"}]]' >/dev/null 2>&1 </dev/null
check "tool-call loop guard" 'The `bash` call pattern repeated for 5 consecutive turns:'  python3 -I -c "$REQS" "$T/req.jsonl" $n
# an empty wait poll is flagged `noop`, so repeated ones count toward the guard despite the wait exemption (omp d38d590b40)
n=$(mark); timeout 60 "$B" --model mock/mock-1 --no-session -p 'calls:[["wait",{}],["wait",{}],["wait",{}],["wait",{}],["wait",{}],["wait",{}]]' >/dev/null 2>&1 </dev/null
check "loop guard empty waits" 'The `wait` call pattern repeated for 5 consecutive turns:'  python3 -I -c "$REQS" "$T/req.jsonl" $n
# calls whose numbers drift while the assistant repeats its text still loop; distinct file paths are progress
# (omp 81728c2d69)
DRIFT='calls:'$(python3 -I -c 'import json; print(json.dumps([["bash",{"command":"sleep 0; echo try %d" % i},"Checking again."] for i in range(6)]))')
n=$(mark); "$B" --model mock/mock-1 --no-session -p "$DRIFT" >/dev/null 2>&1 </dev/null
check "loop guard drifting args" 'The `bash` call pattern repeated for 5 consecutive turns:'  python3 -I -c "$REQS" "$T/req.jsonl" $n
SWEEP='calls:'$(python3 -I -c 'import json; print(json.dumps([["read",{"path":"f%d.txt" % i},"Reading the next file."] for i in range(6)]))')
n=$(mark); "$B" --model mock/mock-1 --no-session -p "$SWEEP" >/dev/null 2>&1 </dev/null
out=$(python3 -I -c "$REQS" "$T/req.jsonl" $n); [[ "$out" != *"consecutive turns"* ]] && echo "   ok  loop guard path sweep" || { echo "   FAIL loop guard path sweep: $out"; fail=1; }
# turns that call only tools that do not exist trip the guard whatever the names (omp 27ef250111)
n=$(mark); "$B" --model mock/mock-1 --no-session -p 'calls:[["nope_a",{"x":1}],["nope_b",{"x":2}],["nope_c",{}],["nope_d",{"y":3}],["nope_e",{}],["nope_f",{}]]' >/dev/null 2>&1 </dev/null
check "unresolved tool loop guard" 'Your last 5 turns called only tools that do not exist. Latest: `nope_e` with'  python3 -I -c "$REQS" "$T/req.jsonl" $n
# an exemption naming a tool command covers the bash calls that run it (omp 7a6f101b82, de21c0ac45)
mkdir -p "$T/lgx" && cp "$T/agent/models.yml" "$T/lgx/" && printf 'model:\n  toolCallLoopGuard:\n    exemptTools: [wait, report_issue]\n' > "$T/lgx/config.yml"
LGX='calls:'$(python3 -I -c 'import json; print(json.dumps([["bash",{"command":"report_issue \"read: same\""}]]*6))')
n=$(mark); OMC_CODING_AGENT_DIR="$T/lgx" "$B" --model mock/mock-1 --no-session -p "$LGX" >/dev/null 2>&1 </dev/null
out=$(python3 -I -c "$REQS" "$T/req.jsonl" $n); [[ "$out" != *"consecutive times"* ]] && echo "   ok  loop guard command exemption" || { echo "   FAIL loop guard command exemption"; fail=1; }
check "todo reminder (rpc)" '"type": "todo_reminder", "todos": [{"content": "alpha", "status": "in_progress"}, {"content": "beta", "status": "pending"}], "attempt": 1, "maxAttempts": 3'  python3 -I "$ROOT/tests/parity/rpc_drive.py" "$B" "todo:alpha,beta" 1
# the session starts at the explicit level of the --models entry it starts on: a remembered default's entry, or the
# --model's own entry when its selector has no level; a --model outside the scope keeps its own (omp aead59a104,
# 2090c10083, 4af9a68449)
LASTEFF='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; r=[x for x in r if x.get("tools")]; print(r[-1]["model"], r[-1].get("reasoning_effort","-"))'
mkdir -p "$T/scopelv" && cp "$T/agent/models.yml" "$T/scopelv/"
OMC_CODING_AGENT_DIR="$T/scopelv" timeout 30 "$B" --model mock/mock-think --models mock/mock-think:low --no-session -p 'say:hi' >/dev/null 2>&1 </dev/null
check "scope level for --model" "mock-think low"  python3 -I -c "$LASTEFF" "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/scopelv" timeout 30 "$B" --model mock/mock-think --models mock/mock-1:low --no-session -p 'say:hi' >/dev/null 2>&1 </dev/null
check "scope level outside"  "mock-think high"  python3 -I -c "$LASTEFF" "$T/req.jsonl"
printf 'modelRoles:\n  default: mock/mock-think\n' > "$T/scopelv/config.yml"
OMC_CODING_AGENT_DIR="$T/scopelv" timeout 30 "$B" --models mock/mock-1:low,mock/mock-think:medium --no-session -p 'say:hi' >/dev/null 2>&1 </dev/null
check "scope level remembered"  "mock-think medium"  python3 -I -c "$LASTEFF" "$T/req.jsonl"
# mock-think's dialect is unverified (loopback, no thinkingFormat): a first run settles its probes in the cache
"$B" --model mock/mock-think --thinking auto --no-session -p 'say:medium sized change' >/dev/null 2>&1 </dev/null
n=$(mark); "$B" --model mock/mock-think --thinking auto --no-session -p 'say:medium sized change' >/dev/null 2>&1 </dev/null
check "auto thinking judge" $'2\nlow State:\n<request>say:medium sized change</request>'  python3 -I -c "$REQS" "$T/req.jsonl" $n all
check "auto thinking level" "medium <system-reminder>"  python3 -I -c "$REQS" "$T/req.jsonl" $n
n=$(mark); "$B" --model mock/mock-think --thinking auto --no-session -p 'say:please ultrathink' >/dev/null 2>&1 </dev/null
check "ultrathink max level" "xhigh <system-notice>"  python3 -I -c "$REQS" "$T/req.jsonl" $n
# each thinking block keeps how long it took (omp 9f5f6fbfb5)
timeout 30 "$B" --model mock/mock-1 -p 'think:pondering the duration|thought timed' >/dev/null 2>&1 </dev/null
check "thinking duration persisted" "int"  python3 -I -c 'import glob, json, os, sys
f = max(glob.glob(sys.argv[1] + "/sessions/*/*.jsonl"), key=os.path.getmtime)
b = [c for l in open(f) for e in [json.loads(l)] if e.get("type") == "message" for c in (e["message"].get("content") or []) if isinstance(c, dict) and c.get("type") == "thinking"]
print(type(b[-1].get("duration")).__name__ if b else "none")' "$T/agent"
# the agent:// listing advertises messaging when the session can message peers (omp 00b6a639ce `messaging`)
timeout 30 "$B" --model mock/mock-1 --no-session -p 'say:x' >/dev/null 2>&1 </dev/null
check "agent url messaging" "write = message"  python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])][-1]; print(json.dumps(r["messages"][0]))' "$T/req.jsonl"
# a thinking loop is cut and the turn continues in one follow-up request carrying the continuation notice (omp 773d42adc4)
n=$(mark); out=$(timeout 60 "$B" --model mock/mock-1 --no-session -p 'think:abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij abcdefghij |never' 2>&1 </dev/null)
check "thinking loop continuation" 'reason="thinking_loop_detected"'  python3 -I -c "$REQS" "$T/req.jsonl" $n
[[ "$out" == *"complied with rule"* ]] && echo "   ok  thinking loop continued answer" || { echo "   FAIL thinking loop continued answer: $out"; fail=1; }
# internal URLs: out:// is gone (omp 1d5058f56e), cfg:// view, conflict:// without a registered block
check "out:// gone"  "Unknown URI-like write target 'out://'. Prefix the path with './' to write it as a filesystem path."  "$B" --model mock/mock-1 --no-session -p 'call:write:{"path":"out://","content":"halfway there"}'
check "cfg:// read"   "maxRetries: 10"  "$B" --model mock/mock-1 --no-session -p "read:cfg://retry"
# cfg:// record writes are patches: an unchanged entry says so, a session write cannot remove a configured entry
# (omp 0fa75dd93f, a0b7c099a6); both decided before the approval prompt
if python3 -c 'import pty' 2>/dev/null; then
    printf 'modelRoles:\n  smol: mock/mock-2\n' > "$T/agent/config.yml"
    check "cfg:// record patch" '`modelRoles` already has {"smol":"mock/mock-2"}; nothing changed.'$'\n''----'$'\n''`modelRoles` gets smol from the user'"'"'s config files; a session change cannot remove entries configured there, so the user was not asked. To remove them from the global config, write `null` for them to `cfg://modelRoles/save`.'  python3 -I "$ROOT/tests/e2e/cfg_tui.py" "$B" "$T/cfgt" "$T/req.jsonl" 'call:write:{"path":"cfg://modelRoles","content":"{\"smol\":\"mock/mock-2\"}"}' 'call:write:{"path":"cfg://modelRoles","content":"{\"smol\":null}"}'
    rm -f "$T/agent/config.yml"
fi
# /new starts the tools' conversation state fresh: repeat-read counts do not carry over (omp 84f5adc3bb)
printf 'abc\n' > rr.txt; : > "$T/req.jsonl"
check "new resets repeat reads" "hinted=1 fresh=1" bash -c "( printf '%s\n' '{\"id\":\"1\",\"type\":\"prompt\",\"message\":\"seq:[[\\\"read\\\",{\\\"path\\\":\\\"rr.txt\\\"}],[\\\"read\\\",{\\\"path\\\":\\\"rr.txt\\\"}],[\\\"read\\\",{\\\"path\\\":\\\"rr.txt\\\"}]]\"}'; sleep 4; printf '%s\n' '{\"id\":\"2\",\"type\":\"new_session\"}'; sleep 1; printf '%s\n' '{\"id\":\"3\",\"type\":\"prompt\",\"message\":\"read:rr.txt\"}'; sleep 3 ) | timeout 20 '$B' --model mock/mock-1 --mode rpc >/dev/null 2>&1; python3 -I -c 'import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])]
def tools(r): return [\"\".join(p.get(\"text\",\"\") for p in m[\"content\"]) if not isinstance(m[\"content\"],str) else m[\"content\"] for m in r[\"messages\"] if m.get(\"role\")==\"tool\"]
first=max((tools(r) for r in rs), key=len)
last=[tools(r) for r in rs if tools(r)][-1]
print(\"hinted=%d fresh=%d\" % (\"identical output 3 times\" in first[-1], len(last)==1 and \"identical output\" not in last[0]))' '$T/req.jsonl'"
check "conflict:// unknown"  "Conflict #1 not found: it was resolved"  "$B" --model mock/mock-1 --no-session -p "read:conflict://1"
# a side with no lines leaves no blank line; a UTF-8 BOM survives the write (omp 47daf5e3bb, fca084bcdd)
printf '\xef\xbb\xbfa\n<<<<<<< ours\n=======\nx\n>>>>>>> theirs\nb\n' > cfe.txt
"$B" --model mock/mock-1 --no-session -p 'seq:[["read",{"path":"cfe.txt"}],["write",{"path":"conflict://1","content":"@ours"}]]' >/dev/null 2>&1 </dev/null
check "conflict:// empty side"  $'\xef\xbb\xbfa\nb'  cat cfe.txt
# a resolution that leaves the file unchanged (it repeats the marker block) fails instead of reporting a resolve
# (omp 68f3bc6733)
printf 'a\n<<<<<<< ours\ny\n=======\nx\n>>>>>>> theirs\nb\n' > cfn.txt
check "conflict:// no-op"  'Conflict #1 was not resolved: the content reproduces the marker block'  "$B" --model mock/mock-1 --no-session -p 'seq:[["read",{"path":"cfn.txt"}],["write",{"path":"conflict://1","content":"<<<<<<< ours\ny\n=======\nx\n>>>>>>> theirs"}]]'
# one per-id bulk over blocks in two files: the first file's write retires its entries, the second file still resolves
# (a use-after-free crashed omc 19.4.0 here)
printf 'a\n<<<<<<< ours\n1\n=======\n2\n>>>>>>> theirs\nb\n<<<<<<< ours\n3\n=======\n4\n>>>>>>> theirs\n' > cfm1.txt
printf 'c\n<<<<<<< ours\n5\n=======\n6\n>>>>>>> theirs\n' > cfm2.txt
"$B" --model mock/mock-1 --no-session -p 'seq:[["read",{"path":"cfm1.txt:conflicts"}],["read",{"path":"cfm2.txt:conflicts"}],["write",{"path":"conflict://*","content":"1: @ours\n2: @theirs\n3: @theirs"}]]' >/dev/null 2>&1 </dev/null
check "conflict://* two files"  $'a\n1\nb\n4\nc\n6'  cat cfm1.txt cfm2.txt
# turn-lifecycle signals (WP-11): terminal title + run state, OSC 7501, completion / error notifications, under a pty
if script --version 2>/dev/null | grep -q util-linux; then
    tui_signals() { # out-file prompt env...
        local out=$1 prompt=$2; shift 2
        rm -f "$T/sig.fifo"; mkfifo "$T/sig.fifo"
        env -u TMUX -u STY -u ZELLIJ -u TERM_PROGRAM -u KITTY_WINDOW_ID -u WEZTERM_PANE -u GHOSTTY_RESOURCES_DIR \
            -u LC_TERMINAL -u HERDR_PANE_ID -u CMUX_SURFACE_ID TERM=xterm-256color PI_NO_DESKTOP_NOTIFY=1 OMC_SKIP_SETUP=1 "$@" \
            timeout 30 script -qfec "$B --model mock/mock-1 --no-session '$prompt'" "$out" < "$T/sig.fifo" >/dev/null 2>&1 &
        local pid=$!
        exec 7>"$T/sig.fifo"
        for _ in $(seq 150); do grep -qa $'7501;state=\\(done\\|error\\)' "$out" 2>/dev/null && break; sleep 0.1; done
        sleep 0.3; printf '\004' >&7; exec 7>&-
        wait $pid 2>/dev/null
    }
    tui_signals "$T/sig1.out" "bash:echo signals"
    check "turn signals"  "signals ok"  python3 -I "$ROOT/tests/e2e/signals_check.py" "$T/sig1.out" turn
    # the run's activity, a background job's record, and a paused run that settles only once its job is delivered
    tui_signals "$T/sig4.out" 'calls:[["bash",{"command":"sleep 3.6; echo ok","timeout":4,"i":"Running it"}]]'
    check "job signals"   "signals ok"  python3 -I "$ROOT/tests/e2e/signals_check.py" "$T/sig4.out" job
    printf 'error:\n  notify: "on"\n' > "$T/agent/config.yml"
    tui_signals "$T/sig2.out" "fail:400:bad things" TERM_PROGRAM=WezTerm
    rm -f "$T/agent/config.yml"
    check "error signals" "signals ok"  python3 -I "$ROOT/tests/e2e/signals_check.py" "$T/sig2.out" error
    printf 'tui:\n  titlePrefix: "\\u001b\\u0007 🔵 "\n' > "$T/agent/config.yml"
    tui_signals "$T/sig3.out" "bash:echo signals"
    rm -f "$T/agent/config.yml"
    check "prefix signals" "signals ok"  python3 -I "$ROOT/tests/e2e/signals_check.py" "$T/sig3.out" prefix
fi
# the fake Tern (mock_tern.py) rejects what Tern rejects and holds the document Tern would hold
check "mock tern" "mock tern ok"  timeout 60 python3 -I "$ROOT/tests/e2e/mock_tern_check.py"
# omc drawn natively in it (native_tui.py: one process per case)
CHECK_TIMEOUT=280 check "native tern" "native ok"  env MOCK_LOG="$T/req.jsonl" python3 -I "$ROOT/tests/e2e/native_tui.py" "$B" "$T/agent/models.yml" "$T/native"
# and beside omp: the same surface, regions, order of blocks and settling (tests/fixtures/tsp/session.omp.outline.txt)
CHECK_TIMEOUT=280 check "native outline" "outlines: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" TSPD_DIR="$T/tspd" \
    bash "$ROOT/tests/parity/tsp_diff.sh" outline
# the dock: a turn, a queue, a retry, a compaction (dock-jobs takes longer: by hand)
for tsp in dock-turn dock-queue dock-retry dock-compaction dock-hook dock-approval dock-settings-change dock-hook-editor dock-omfg dock-ask-form dock-ask-more dock-ask-timeout dock-ask-draft dock-ask-deck dock-ask-deck-draft; do
    CHECK_TIMEOUT=280 check "native $tsp" "docks: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" \
        TSPD_DIR="$T/tspd" bash "$ROOT/tests/parity/tsp_diff.sh" dock $tsp
done
# the subagents' tray, their receipts and the Tape
for tsp in agents states approval tape threads steer; do
    CHECK_TIMEOUT=280 check "native tray $tsp" "trays: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" \
        TSPD_DIR="$T/tspd-t-$tsp" bash "$ROOT/tests/parity/tsp_diff.sh" tray tray-$tsp
done
# what the terminal is told beside the surface: titles, directory, progress, the session to resume
for tsp in session restart term hup; do
    CHECK_TIMEOUT=280 check "native reports $tsp" "reports: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" \
        TSPD_DIR="$T/tspd-r-$tsp" bash "$ROOT/tests/parity/tsp_diff.sh" reports reports-$tsp
done
# the transcript itself, props included: a resumed session with every kind of entry, then what live turns and notices leave,
# a cancelled retry with a prompt queued behind it, and a prompt sent while a handoff runs
for tsp in resumed messages retry-cancel handoff-prompt mcp-output btw; do
    CHECK_TIMEOUT=280 check "native $tsp" "transcripts: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" \
        TSPD_DIR="$T/tspd-$tsp" bash "$ROOT/tests/parity/tsp_diff.sh" main $tsp
done
# sheets, pickers and pages: what stands over the session
for tsp in pause thinking login history move model-picker model-hub agents-hub settings settings-edit usage reports session context jobs signin mcpwizard hook-editor plan btw setup resume resume-forks resume-start tree copy rewind agent-hub agent-family agent-viewer; do
    CHECK_TIMEOUT=280 check "native layer $tsp" "layers: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" \
        TSPD_DIR="$T/tspd-l-$tsp" bash "$ROOT/tests/parity/tsp_diff.sh" layer layer-$tsp
done
# and the composer: the field with its chips, cards and popups
for tsp in typing multiline queue shell slash mention paste paste-editor json image running ask; do
    CHECK_TIMEOUT=280 check "native composer $tsp" "composers: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" \
        TSPD_DIR="$T/tspd-c-$tsp" bash "$ROOT/tests/parity/tsp_diff.sh" composer composer-$tsp
done
# and the facts in it: the context meter, the model and effort chips, the bar's items, the cost
for tsp in status status-bar status-named; do
    CHECK_TIMEOUT=280 check "native $tsp" "facts: identical"  env -u OMC_CODING_AGENT_DIR -u PI_EDIT_VARIANT -u PI_INTENT_TRACING OMC_BIN="$B" \
        TSPD_DIR="$T/tspd-$tsp" bash "$ROOT/tests/parity/tsp_diff.sh" facts $tsp
done
# editor I/O (WP-6) under a pty: Ctrl+G, Ctrl+R, paste chip / menu, raw paste, `#` actions and refs, `@` mentions
mkdir -p "$T/eio"
check "editor io" "editor io ok"  python3 -I "$ROOT/tests/e2e/editor_io.py" "$B" "$T/req.jsonl" "$ROOT/tests/e2e/fake_editor.sh" "$T/eio"
# /loop (WP-23: count budget, --until / --while conditions, Esc pause) and /copy picker, /copy targets, /open (WP-20)
mkdir -p "$T/lc"
check "loop mode" "loop ok"  python3 -I "$ROOT/tests/e2e/loop_copy_tui.py" "$B" "$T/req.jsonl" "$T/lc" loop
check "copy + open" "copy ok"  python3 -I "$ROOT/tests/e2e/loop_copy_tui.py" "$B" "$T/req.jsonl" "$T/lc" copy
exit $fail
