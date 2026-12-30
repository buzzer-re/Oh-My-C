# Sourced by tests/e2e/run.sh: agent-core behaviour ported from omp 18.18 (sessions, skills, retries, task, titles).
AC="$T/acagent"; ACW="$T/acwork"
mkdir -p "$AC" "$ACW/.omc/skills"
cp "$T/agent/models.yml" "$AC/models.yml"
printf 'modelRoles:\n  default: mock/mock-1\nmemory:\n  backend: local\nautolearn:\n  enabled: true\n  autoContinue: false\n' > "$AC/config.yml"
export ACW
ACENV=(env OMC_CODING_AGENT_DIR="$AC")
# ac_req.py <log> <mark> <code>: python over the main (tool-carrying) requests logged since line <mark>
cat > "$T/ac_req.py" <<'PY'
import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])][int(sys.argv[2]):]
main=[r for r in rs if r.get("tools")]
def text(m):
    c=m.get("content"); return c if isinstance(c,str) else "".join(p.get("text","") for p in (c or []) if isinstance(p,dict))
exec(sys.argv[3])
PY
ac_mark() { cat "$T/req.jsonl" 2>/dev/null | wc -l; }
pushd "$ACW" >/dev/null
# skill notice (session-tools.ts takeSkillNotice): a skill manage_skill writes mid-session keeps the system prompt
# byte-stable and reaches the model as a hidden notice with the next prompt, once; a changed description is announced
# again under "Updated"; a skill created on disk mid-session is found by skill:// name (rediscoverForUnknownName)
M=$(ac_mark)
timeout 60 "${ACENV[@]}" python3 -I "$ROOT/tests/e2e/rpc_seq.py" "$B" --arg --model --arg mock/mock-1 \
    'call:manage_skill:{"action":"create","name":"sn-skill","description":"Use for notice tests","body":"Body one."}' \
    'say:after create' 'say:again' \
    'call:manage_skill:{"action":"update","name":"sn-skill","description":"Use for updated notice tests","body":"Body two."}' \
    'say:after update' \
    'bash:mkdir -p .omc/skills/late-skill && printf -- "---\nname: late-skill\ndescription: Late skill\n---\nLATE BODY\n" > .omc/skills/late-skill/SKILL.md' \
    'read:skill://late-skill' 'say:after late' </dev/null >/dev/null 2>&1
check "skill notice" "notice once=True stable=True updated=True late-read=True late-notice=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
sysp=lambda r: text(r["messages"][0])
def notices(r): return [text(m) for m in r["messages"] if "Skills changed this session" in text(m)]
def at(word): return [r for r in main if word in text(r["messages"][-1])][0]
a, b, c, d, e = at("after create"), at("again"), at("after update"), at("LATE BODY"), at("after late")
once = len(notices(a)) == 1 and "Now available:\n- sn-skill: Use for notice tests" in notices(a)[0] and len(notices(b)) == 1
stable = len({sysp(r) for r in main}) == 1 and "sn-skill" not in sysp(a)
upd = len(notices(c)) == 2 and "Updated (this description replaces the earlier one):\n- sn-skill: Use for updated notice tests" in notices(c)[1]
late = any("late-skill: Late skill" in n for n in notices(e))
print("notice once=%s stable=%s updated=%s late-read=%s late-notice=%s" % (once, stable, upd, "LATE BODY" in text(d["messages"][-1]), late))'
popd >/dev/null
# title usage (c5b2810dbc, 1ea6be1d9c): the fork title's billed request is journaled as a model_usage entry (purpose
# "title-fork", as omp writes it; omc wrote "title" before 19.2.1)
mkdir -p "$T/actitle"; cp "$T/agent/models.yml" "$T/actitle/models.yml"
check "title usage" $'title request sent\ntitle usage journaled'  env OMC_CODING_AGENT_DIR="$T/actitle" python3 -I "$ROOT/tests/e2e/tui_title.py" "$B" "$T/req.jsonl" "bash:echo titled usage" "$T/actitle"
# subagent assignment whitespace (b83f8d747c): blank-line runs, hard breaks and table padding reach the subagent
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 -p 'call:task:{"context":"ws","tasks":[{"task":"say:keep\r\n\n\n\nspacing  \n|  a  |  b |\n\n"}]}' </dev/null >/dev/null 2>&1)
check "task whitespace" "assignment kept" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
sub=[r for r in main if "Complete assignment thoroughly" in text(r["messages"][-1])]
print("assignment kept" if sub and text(sub[0]["messages"][-1]).endswith("Complete assignment thoroughly:\n\nsay:keep\n\n\n\nspacing  \n|  a  |  b |") else "got %r" % (sub and text(sub[0]["messages"][-1])))'
# subagents always get the shared lsp tool (a tool command under bash since de21c0ac45); task.enableLsp only gates
# edit checks (omp 3312e428d0)
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 -p 'call:task:{"context":"lsp","tasks":[{"task":"say:lsp-check"}]}' </dev/null >/dev/null 2>&1)
check "task subagent lsp" "lsp tool" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
sysp=lambda r: text(r["messages"][0])
sub=[r for r in main if "say:lsp-check" in text(r["messages"][-1])]
names=lambda r: [t["function"]["name"] for t in r.get("tools", [])]
print("lsp tool" if sub and ("lsp" in names(sub[0]) or "lsp --help" in sysp(sub[0]) or "`lsp`" in sysp(sub[0])) else (sub and (names(sub[0]), sysp(sub[0])[-400:])))'
# task model placeholders (9c75a72acd, ad36b9ac35, 05a8b9c180): "" / whitespace / [] route like an omitted model, a
# real per-call model is still refused, and the schema declares no `model` (seance and its selector list are gone:
# omp db5d932058)
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 -p 'call:task:{"context":"m","tasks":[{"task":"say:blank-model-a","model":"  "},{"task":"say:blank-model-b","model":[]}]}' </dev/null >/dev/null 2>&1)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 -p 'call:task:{"context":"m","tasks":[{"task":"say:pinned","model":"mock/mock-2"}]}' </dev/null >/dev/null 2>&1)
check "task blank model" "blank routed=True pinned refused=True schema model=False" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
subs=[text(r["messages"][-1]) for r in main if "Complete assignment thoroughly" in text(r["messages"][-1])]
routed=any("blank-model-a" in s for s in subs) and any("blank-model-b" in s for s in subs)
tools=[m for r in main for m in r["messages"] if m.get("role")=="tool"]
refused=any("per-call `model` is disabled" in text(m) for m in tools) and not any("say:pinned" in s for s in subs)
task=[t for t in main[-1]["tools"] if t["function"]["name"]=="task"][0]["function"]["parameters"]
props=task["properties"]["tasks"]["items"]["properties"] if "tasks" in task["properties"] else task["properties"]
print("blank routed=%s pinned refused=%s schema model=%s" % (routed, refused, "model" in props))'
# delegation tiers (c28b3e3e42, 0e2ab63349): a model without a delegation-bias rule is `balanced` (one scout nudge, no
# fan-out push in grep/glob); task.eager lifts it to the eager wording
M=$(ac_mark)
(cd "$ACW" && timeout 30 "$B" --model mock/mock-1 -p 'say:balanced' </dev/null >/dev/null 2>&1)
mkdir -p "$ACW/eager/.omc" && printf 'task:\n  eager: preferred\n' > "$ACW/eager/.omc/config.yml"
(cd "$ACW/eager" && timeout 30 "$B" --model mock/mock-1 -p 'say:eager tier' </dev/null >/dev/null 2>&1)
check "delegation tier" "balanced=True eager=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
def req(w): return [r for r in main if w in text(r["messages"][-1])][-1]
def desc(r, n): return [t for t in r["tools"] if t["function"]["name"] == n][0]["function"]["description"]
b, e = req("say:balanced"), req("say:eager tier")
bs, es = text(b["messages"][0]), text(e["messages"][0])
bal = "Unfamiliar subsystem? Explore it with a read-only `scout` while you keep working" in bs and "Map unknown code" not in bs and "Task + scout" not in desc(b, "grep")
eag = "Map unknown code via `task`" in es and "Delegation preferred." in es and "Unfamiliar subsystem?" not in es
print("balanced=%s eager=%s" % (bal, eag))'
# role ownership for retry chains (8cf606f833, 85ad332028): `--model pi/<role>` records the role after the default
# entry, so a retry walks that role's retry.fallbackChains entry instead of `default`'s, also on --continue
export RO="$T/acrole"; mkdir -p "$RO/agent" "$RO/work"; cp "$T/agent/models.yml" "$RO/agent/models.yml"
printf 'modelRoles:\n  slow: mock/mock-flaky\nretry:\n  fallbackChains:\n    default: [mock/mock-think]\n    slow: [mock/mock-2]\n' > "$RO/agent/config.yml"
M=$(ac_mark)
(cd "$RO/work" && timeout 60 env OMC_CODING_AGENT_DIR="$RO/agent" "$B" --model pi/slow -p 'say:role chain' </dev/null >/dev/null 2>&1)
(cd "$RO/work" && timeout 60 env OMC_CODING_AGENT_DIR="$RO/agent" "$B" --continue --model pi/slow -p 'say:role chain again' </dev/null >/dev/null 2>&1)
check "role retry chain" "chain=mock-2 again=mock-2 entries=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
import glob, os
def walk(w):  # the transport retries the 429 itself; the session then walks the role chain
    ms = [r["model"] for r in main if text(r["messages"][-1]).endswith(w)]
    return ms[-1] if ms and ms[0] == "mock-flaky" and "mock-think" not in ms else ms
f = sorted(glob.glob(os.path.join(os.environ["RO"], "agent", "sessions", "**", "*.jsonl"), recursive=True))[-1]
mc = [(e.get("model"), e.get("role")) for e in map(json.loads, open(f)) if e.get("type") == "model_change"]
ok = mc[:2] == [("mock/mock-flaky", None), ("mock/mock-flaky", "slow")] and ("mock/mock-flaky", "slow") in mc[2:]
print("chain=%s again=%s entries=%s" % (walk("role chain"), walk("role chain again"), ok))'
# compaction display summary (dc44458606, 2c43992f91): the 512-token short summary never asks for reasoning; the full (one window since omp 21d6b30d93 packs it against the window less its output)
# summary keeps the session's effort
SS="$T/acshort"; mkdir -p "$SS"; cp "$T/agent/models.yml" "$SS/models.yml"
printf 'modelRoles:\n  default: mock/mock-think\ndefaultThinkingLevel: high\ncompaction:\n  methodOrder: [soft]\n' > "$SS/config.yml"
SBIG=$(python3 -I -c 'print("say:" + " ".join("alpha%d beta%d gamma" % (i, i * 7) for i in range(4000)))')
M=$(ac_mark)
(cd "$ACW" && timeout 60 env OMC_CODING_AGENT_DIR="$SS" python3 -I "$ROOT/tests/e2e/rpc_compact.py" "$B" "{\"type\":\"prompt\",\"message\":\"$SBIG\"}" \
    '{"type":"prompt","message":"say:compact me"}' '{"type":"compact"}' </dev/null > "$T/acshort.out" 2>&1)
check "short summary reasoning" "short=['low'] full=['high']" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
rs=[json.loads(l) for l in open(sys.argv[1])][int(sys.argv[2]):]
short=[r for r in rs if "as a pull request description" in json.dumps(r.get("messages", [])[-1:])]
full=[r for r in rs if "<conversation>" in json.dumps(r.get("messages", [])[-1:]) and r not in short]
# disableReasoning on a model that cannot switch reasoning off sends its lowest effort
print("short=%s full=%s" % ([r.get("reasoning_effort") for r in short], [r.get("reasoning_effort") for r in full]))'
# fixed-context compaction gate (b7968ed353, 6ddfe5a1d8, f9bb58908d): a system prompt + tool schemas over the
# recovery band block every threshold pass with one warning per session instead of compacting each turn
FX="$T/acfixed"; mkdir -p "$FX"; cp "$T/agent/models.yml" "$FX/models.yml"
printf 'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 2000\n  asyncEnabled: false\n  methodOrder: [soft]\n' > "$FX/config.yml"
M=$(ac_mark)
(cd "$ACW" && timeout 60 env OMC_CODING_AGENT_DIR="$FX" python3 -I "$ROOT/tests/e2e/rpc_compact.py" "$B" '{"type":"prompt","message":"say:fixed one"}' \
    '{"type":"prompt","message":"say:fixed two"}' '{"type":"prompt","message":"say:fixed three"}' </dev/null > "$T/acfixed.out" 2>&1)
check "fixed context gate" "warnings=1 summaries=0 starts=0" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
ev=[json.loads(l) for l in open(sys.argv[1].replace("req.jsonl", "acfixed.out")) if l.startswith("{")]
w=[e for e in ev if e.get("type") == "notice" and "Compaction cannot create headroom" in e.get("message", "")]
rs=[json.loads(l) for l in open(sys.argv[1])][int(sys.argv[2]):]
summ=[r for r in rs if "<conversation>" in json.dumps(r.get("messages", [])[-1:])]
print("warnings=%d summaries=%d starts=%d" % (len(w), len(summ), len([e for e in ev if e.get("type") == "auto_compaction_start"])))'
# wait delivery lines (974c8b5a43, 1d6e0afcad): a job that finished during the wait was delivered by it; one that had
# already finished (its completion push still queued) is handed over by the snapshot, which supersedes that push
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 --no-session -p 'batch:[["bash",{"command":"echo early","timeout":1}],["bash",{"command":"sleep 1"}],["wait",{}]]' </dev/null >/dev/null 2>&1)
check "wait delivery" "superseded=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
import re
tools=[text(m) for r in main for m in r["messages"] if m.get("role") == "tool"]
ok=any(re.search(r"Delivery: handed over by this snapshot \(it finished [0-9.]+m?s before this call\) — this snapshot superseded its queued completion push\.", t) for t in tools)
print("superseded=%s" % ok)'
# `.` on a running turn interrupts it and continues (8e3a4c0436): the prompt the model never answered runs again
check "continue interrupts" "continue tui ok" env OMC_CODING_AGENT_DIR="$T/agent" python3 -I "$ROOT/tests/e2e/continue_tui.py" "$B" "$T/req.jsonl"
# tool-result text is sanitized where it enters the loop (agent-loop.ts coerceToolResult): CR, ANSI, C0 and C1 controls
# leave a returned result (read) in the request and the session; a thrown error (a missing path) keeps its text
printf 'alpha\rbeta \033[31mred\033[0m \001gamma \302\205delta\n' > "$ACW/ctl.txt"
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 --no-session -p 'read:ctl.txt' </dev/null >/dev/null 2>&1)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 --no-session -p 'call:read:{"path":"no\u0001such.txt"}' </dev/null >/dev/null 2>&1)
check "tool result sanitized" "read='[ctl.txt#B07C]\n1:alphabeta red gamma delta' thrown=\"Path 'no\x01such.txt' not found\"" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
tools=[text(m) for r in main for m in r["messages"] if m.get("role") == "tool"]
print("read=%r thrown=%r" % (next(t for t in tools if "ctl.txt#" in t), next(t for t in tools if "not found" in t)))'
# subagent definitions (omp 1eac58bdcd, 9c318a1ea9, ee43c81108, c0d6329a7c, bec1c82b44): `memory: false` drops the
# memory bank (no memory:// namespace), a `skills` allowlist filters the listed skills, every child is told where its
# relative paths resolve, ids are cleaned to [A-Za-z0-9_-] and a session-folder name (`local`) or Windows device name
# (`con`) gets a numbered id; task.peerMessaging: false drops the child's peer roster
SA="$T/acsub"; SAW="$T/acsubw"
mkdir -p "$SA" "$SAW/.omc/agents" "$SAW/.omc/skills/keep-one" "$SAW/.omc/skills/drop-one"
cp "$T/agent/models.yml" "$SA/models.yml"
printf 'modelRoles:\n  default: mock/mock-1\nmemory:\n  backend: local\n' > "$SA/config.yml"
printf -- '---\nname: nomem\ndescription: No memory agent\nmemory: false\nskills: [keep-*]\n---\nNo-memory role.\n' > "$SAW/.omc/agents/nomem.md"
printf -- '---\nname: keep-one\ndescription: Kept skill\n---\nK\n' > "$SAW/.omc/skills/keep-one/SKILL.md"
printf -- '---\nname: drop-one\ndescription: Dropped skill\n---\nD\n' > "$SAW/.omc/skills/drop-one/SKILL.md"
M=$(ac_mark)
(cd "$SAW" && timeout 60 env OMC_CODING_AGENT_DIR="$SA" "$B" --model mock/mock-1 --no-session -p \
    'call:task:{"context":"c","tasks":[{"task":"say:sub-a","agent":"nomem","name":"local"},{"task":"say:sub-b","name":"my task"},{"task":"say:sub-c","name":"con"}]}' </dev/null >/dev/null 2>&1)
printf 'modelRoles:\n  default: mock/mock-1\ntask:\n  peerMessaging: false\n' > "$SA/config.yml"
(cd "$SAW" && timeout 60 env OMC_CODING_AGENT_DIR="$SA" "$B" --model mock/mock-1 --no-session -p 'call:task:{"context":"c","tasks":[{"task":"say:sub-d"}]}' </dev/null >/dev/null 2>&1)
check "subagent definitions" "memory=True skills=True cwd=True ids=True peers=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
sysp=lambda r: "".join(text(m) for m in r["messages"] if m.get("role") == "system")
sub=lambda w: [r for r in main if ("Complete assignment thoroughly:\n\n" + w) in text(r["messages"][-1])][0]
a, b, d = sub("say:sub-a"), sub("say:sub-b"), sub("say:sub-d")
mem = "memory://root" not in sysp(a) and "memory://root" in sysp(b)
sk = "keep-one" in sysp(a) and "drop-one" not in sysp(a) and "drop-one" in sysp(b)
cwd = "File tools resolve relative paths against `%s`" % sys.argv[1].replace("req.jsonl", "acsubw") in sysp(a)
tools = " ".join(text(m) for r in main for m in r["messages"] if m.get("role") == "tool")
ids = all(("`%s`" % i) in tools for i in ("local-2", "mytask", "con-2"))
peers = "# Peers" in sysp(b) and "# Peers" not in sysp(d)
print("memory=%s skills=%s cwd=%s ids=%s peers=%s" % (mem, sk, cwd, ids, peers))'
# `@path` imports (omp 8500070700, b11df904a7) expand in context files and APPEND_SYSTEM.md (relative to the importing
# file, not inside inline code), and a repository whose root is dot-named loads its AGENTS.md (omp 2ff9b5cda3)
DR="$T/.dotrepo"; mkdir -p "$DR/.git" "$DR/.omc" "$DR/docs"
printf 'Project rules.\n@docs/notes.md\nKeep `@nope.md` literal; mail me at a@b.c.\n' > "$DR/AGENTS.md"
printf 'NOTE-BODY from @inner.md.\n' > "$DR/docs/notes.md"; printf 'INNER-BODY' > "$DR/docs/inner.md"
printf 'Append: @../app.md\n' > "$DR/.omc/APPEND_SYSTEM.md"; printf 'APPEND-BODY' > "$DR/app.md"
M=$(ac_mark)
(cd "$DR" && timeout 60 "$B" --model mock/mock-1 --no-session -p 'say:imports' </dev/null >/dev/null 2>&1)
check "context at-imports" "agents=True nested=True code=True append=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
s="".join(text(m) for r in main for m in r["messages"][:1])
print("agents=%s nested=%s code=%s append=%s" % ("Project rules." in s and "NOTE-BODY from" in s, "INNER-BODY." in s,
      "`@nope.md`" in s and "a@b.c" in s, "Append: APPEND-BODY" in s))'
# a same-session reload (switch_session to its own file) and a failed switch keep the session's ownership lease
# (omp 817aae606f, 634b47a997)
check "reload keeps lease" "reload lease kept=True failed-switch kept=True released=True" timeout 90 python3 -I "$ROOT/tests/e2e/rpc_reload_lease.py" "$B" "$T/agent"
# --skill <path> (omp 91be0a8307, 64e6e6160f): a skill directory outside discovery loads, also under --no-skills; a
# SKILL.md file loads its directory; a file of another name is only warned about
mkdir -p "$T/xskills/ext-one" "$T/xskills/ext-two"
printf -- '---\nname: ext-one\ndescription: Explicit one\n---\nE1\n' > "$T/xskills/ext-one/SKILL.md"
printf -- '---\nname: ext-two\ndescription: Explicit two\n---\nE2\n' > "$T/xskills/ext-two/SKILL.md"
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 --no-session --no-skills --skill "$T/xskills/ext-one" \
    --skill "$T/xskills/ext-two/SKILL.md" --skill "$T/xskills/ext-two/nope.md" -p 'say:explicit skills' </dev/null >/dev/null 2>&1)
check "explicit skill paths" "one=True two=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
s="".join(text(m) for r in main for m in r["messages"][:1])
print("one=%s two=%s" % ("ext-one" in s and "Explicit one" in s, "ext-two" in s))'
# an RPC prompt without streamingBehavior waits out a run the agent started (a background delivery) and takes the next
# turn; an abort while it waits drops it (omp 95575be824)
check "rpc prompt waits out wake" $'parked completed True\ndropped aborted True' timeout 90 python3 -I "$ROOT/tests/e2e/rpc_park_prompt.py" "$B"
# a retry saga that ends names the fallbacks the context guard skipped (omp 1b0f25058e, 6ab4213127, 4304a62a39): the
# chain's only candidate is too small for the live context, so the delay cap ends the saga with both reasons
mkdir -p "$T/fitskip" && sed 's/^\(      - id: mock-2\)$/      - id: mock-tiny\n        contextWindow: 10\n        maxTokens: 4\n\1/' "$T/agent/models.yml" > "$T/fitskip/models.yml"
printf 'retry:\n  maxDelayMs: 1\n  fallbackChains:\n    mock/mock-flaky:\n      - mock/mock-tiny\n' > "$T/fitskip/config.yml"
check "context-fit skip named" "Fallback skipped for context fit: mock/mock-tiny. Original error:" timeout 60 env OMC_CODING_AGENT_DIR="$T/fitskip" python3 -I -c '
import json, subprocess, sys, time
p = subprocess.Popen([sys.argv[1], "--model", "mock/mock-1", "--mode", "rpc", "--no-session"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
def send(o): p.stdin.write(json.dumps(o) + "\n"); p.stdin.flush()
def until(pred):
    for line in p.stdout:
        f = json.loads(line)
        if pred(f): return f
send({"id": "1", "type": "prompt", "message": "say:warm"})
until(lambda f: f.get("type") == "prompt_result")
send({"id": "2", "type": "set_model", "provider": "mock", "modelId": "mock-flaky"})
until(lambda f: f.get("type") == "response" and f.get("id") == "2")
send({"id": "3", "type": "prompt", "message": "say:x"})
print(until(lambda f: f.get("type") == "auto_retry_end").get("finalError"))
p.kill()' "$B"

# stale-result prunes are a branch-local shake delta: the next request reads the notice, the transcript keeps the
# original output (omp 6de152e43b)
mkdir -p "$T/prune" && cd "$T/prune"
python3 -I -c 'print("\n".join("line %d of the stale read fixture" % i for i in range(300)))' > big.txt
timeout 30 "$B" --model mock/mock-1 -p 'seq:[["read",{"path":"big.txt"}],["read",{"path":"big.txt"}]]' </dev/null >/dev/null 2>&1
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --continue -p 'say:x' </dev/null >/dev/null 2>&1
PRUNEQ='import json,sys,glob,os
r=[json.loads(l) for l in open(sys.argv[1])][-1]["messages"]
tools=[m for m in r if m["role"]=="tool"]
c=lambda m: m["content"] if isinstance(m["content"],str) else "".join(b.get("text","") for b in m["content"])
f=max(glob.glob(sys.argv[2]+"/*/*.jsonl"), key=os.path.getmtime)
ents=[json.loads(l) for l in open(f)]
orig=sum(1 for e in ents if e.get("type")=="message" and e["message"]["role"]=="toolResult" and "line 299 of" in json.dumps(e["message"]["content"]))
ops=[o["kind"] for e in ents if e.get("customType")=="shake-delta-v1" for o in e["data"]["ops"]]
print("sent:", [c(m)[:41] for m in tools][:1], "kept:", orig, "ops:", ops)'
check "prune delta" "sent: ['[Superseded by a newer read of this file]'] kept: 2 ops: ['prune']"  python3 -I -c "$PRUNEQ" "$T/req.jsonl" "$T/agent/sessions"
cd "$T/work"
# a call cut at the output limit never runs, and is asked again at most three times in a row (omp bf774d23a3, 0e5062e22f)
M=$(ac_mark)
(cd "$ACW" && rm -f cut-ran && timeout 60 "$B" --model mock/mock-1 -p 'cut:9:touch cut-ran' </dev/null >/dev/null 2>&1)
check "cut calls" "requests=4 ran=False told=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
import os
r=[r for r in main if any("cut:9" in text(m) for m in r["messages"])]
print("requests=%d ran=%s told=%s" % (len(r), os.path.exists(os.environ["ACW"]+"/cut-ran"), "hit its output token limit (stop_reason: length)" in text(r[-1]["messages"][-1])))'
# a reply that spent the output cap on reasoning is dropped and asked again with a hint, three times (omp d75e849c4d)
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 -p 'thinkcut:2' </dev/null > "$T/thinkcut.out" 2>&1)
check "length stop retried" "cut done" cat "$T/thinkcut.out"
M=$(ac_mark)
(cd "$ACW" && timeout 60 "$B" --model mock/mock-1 -p 'thinkcut:9' </dev/null >/dev/null 2>&1)
check "length stop capped" "requests=4 hint=True" python3 -I "$T/ac_req.py" "$T/req.jsonl" "$M" '
r=[r for r in main if any("thinkcut:9" in text(m) for m in r["messages"])]
print("requests=%d hint=%s" % (len(r), "hit the 20-token output limit" in text(r[-1]["messages"][-1]) and "Attempt #3/3" in text(r[-1]["messages"][-1])))'
# a `!` / RPC bash output too large for the message is kept whole in a session log (omp c22d6aba0f)
check "user bash spill" "saved=True lines=20000" python3 -I -c 'import glob,json,os,subprocess,sys
o=subprocess.run([sys.argv[1],"--model","mock/mock-1","--mode","rpc"],input=json.dumps({"id":"b","type":"bash","command":"seq 1 20000"})+"\n",stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,text=True,timeout=25).stdout
r=[json.loads(l) for l in o.splitlines() if l.startswith("{")]
d=[m["data"] for m in r if m.get("id")=="b"][0]
f=sorted(glob.glob(sys.argv[2]+"/**/%s.log"%d.get("artifactId"),recursive=True),key=os.path.getmtime)[-1:]  # each session numbers its own
print("saved=%s lines=%d"%(d["truncated"] and bool(f), len(open(f[0]).read().splitlines()) if f else 0))' "$B" "$T/agent/sessions"
# a usage-limit wait ends within seconds of a sign-in, here one from another omc process (omp 57dd21b915)
mkdir -p "$T/uwagent"; cp "$T/agent/models.yml" "$T/uwagent/models.yml"
( sleep 1.5; printf '{"mock":{"type":"api_key","key":"second-account"}}\n' > "$T/uwagent/auth.json" ) &
OMC_CODING_AGENT_DIR="$T/uwagent" timeout 11 "$B" --model mock/mock-1 --no-session -p "fail:429:You have reached your usage limit. Please try again in 60s" </dev/null > "$T/uw.out" 2>&1
check "usage wait wakes on login" "Retrying (2/10): 429 You have reached your usage limit" cat "$T/uw.out"
