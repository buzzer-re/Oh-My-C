# Sourced by tests/e2e/run.sh: context maintenance (coding/compaction.c) over RPC against the mocks — the
# compaction.methodOrder ladder, omp's summary requests, overflow recovery, and provider-native compaction
# (OpenAI Responses /responses/compact, the Anthropic compaction beta) with its replay on the next turn.
CMPORT=$((PORT + 11))
MOCK_LOG="$T/cprov.jsonl" python3 -I "$ROOT/tests/e2e/mock_providers.py" $CMPORT & CMPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$CMPORT) 2>/dev/null && break; sleep 0.1; done
cagent() { # dir config-yaml: an agent dir with the mock providers and the given config
    mkdir -p "$1"
    cat > "$1/models.yml" <<YML
providers:
  mock:
    baseUrl: http://127.0.0.1:$PORT/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: mock-1
        contextWindow: 1000000
        maxTokens: 4096
  mockr:
    baseUrl: http://127.0.0.1:$CMPORT/v1
    apiKey: MOCK_KEY
    api: openai-responses
    models:
      - id: mock-r
        contextWindow: 100000
        maxTokens: 4096
        remoteCompaction:
          enabled: true
  mocka:
    baseUrl: http://127.0.0.1:$CMPORT
    apiKey: MOCK_KEY
    api: anthropic-messages
    models:
      - id: mock-a
        contextWindow: 100000
        maxTokens: 4096
        compat:
          supportsServerCompaction: true
          bedrockMessagesApi: true
YML
    printf '%s\n' "$2" > "$1/config.yml"
}
CR=(python3 -I "$ROOT/tests/e2e/rpc_compact.py" "$B")
BIG1=$(python3 -I -c 'print("say:" + " ".join("alpha%d beta%d gamma" % (i, i * 7) for i in range(4000)))')
BIG2=$(python3 -I -c 'print("say:" + " ".join("delta%d epsilon%d zeta" % (i, i * 3) for i in range(4000)))')
# threshold: the post-turn pass runs the soft summary (split turn: history + turn prefix + short summary)
cagent "$T/cg1" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 75000\n  asyncEnabled: false\n  methodOrder: [soft]'
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/cg1" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"$BIG1\"}" "{\"type\":\"prompt\",\"message\":\"$BIG2\"}" > "$T/cg1.out"
OMC_CODING_AGENT_DIR="$T/cg1" python3 -I "$ROOT/tests/e2e/acp_compaction.py" "$B" "$BIG1" "$BIG2" > "$T/cgacp.out" 2>&1
check "acp compaction start"   "_omp/compaction/start True True ['action', 'reason', 'sessionId'] threshold context-full"  cat "$T/cgacp.out"
check "acp compaction end"     "_omp/compaction/end True True ['aborted', 'action', 'sessionId', 'tokensBefore', 'willRetry'] None context-full False False"  cat "$T/cgacp.out"
check "auto compaction start"  '"type": "auto_compaction_start", "reason": "threshold", "action": "context-full"'  cat "$T/cg1.out"
check "auto compaction result" '"type": "auto_compaction_end", "action": "context-full", "result": {"summary": "plain answer\n\n---\n\n**Turn Context (split turn):**\n\nplain answer", "shortSummary": "plain answer"'  cat "$T/cg1.out"
check "summary transcript"     $'<conversation>\n\n\nHuman: say:alpha0 beta0 gamma'  python3 -I -c '
import json, sys
for l in open(sys.argv[1]):
    r = json.loads(l)
    m = r.get("messages") or []
    if m and "Summarize user" in json.dumps(m[0]) and "alpha0" in json.dumps(m[1]):
        print(m[1]["content"][0]["text"][:80]); break' "$T/req.jsonl"
check "compaction entry"       "soft plain answer"  python3 -I -c '
import glob, json, sys
for f in glob.glob(sys.argv[1] + "/**/*.jsonl", recursive=True):
    for l in open(f):
        e = json.loads(l)
        if e.get("type") == "compaction": print(e["method"], e["shortSummary"], e["fromExtension"] is False)' "$T/cg1"
# compaction.summaryMaxTokens replaces the regular summary's output budget (omp e2c57a3455)
cagent "$T/cg1b" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 75000\n  asyncEnabled: false\n  methodOrder: [soft]\n  summaryMaxTokens: 3000'
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/cg1b" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"$BIG1\"}" "{\"type\":\"prompt\",\"message\":\"$BIG2\"}" > "$T/cg1b.out"
check "summary output budget"  "budget 3000"  python3 -I -c '
import json, sys
for l in open(sys.argv[1]):
    r = json.loads(l)
    m = r.get("messages") or []
    if m and "Summarize user" in json.dumps(m[0]):
        print("budget", r.get("max_completion_tokens", r.get("max_tokens")))' "$T/req.jsonl"
# compaction.handoffTimeoutSeconds fails a handoff that runs too long, so the ladder moves on (omp 74d0c63d35)
cagent "$T/cg7t" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 75000\n  asyncEnabled: false\n  methodOrder: [handoff, soft]\n  handoffTimeoutSeconds: 1'
RPC_COMPACT_QUIET=6 OMC_CODING_AGENT_DIR="$T/cg7t" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"$BIG1 SLOWSUMMARY\"}" "{\"type\":\"prompt\",\"message\":\"$BIG2\"}" > "$T/cg7t.out"
check "handoff timeout"  '"action": "handoff", "aborted": false, "willRetry": false, "errorMessage": "Auto-compaction failed: Handoff timed out after 1s (compaction.handoffTimeoutSeconds); trying the next preferred compaction method."'  cat "$T/cg7t.out"
check "handoff timeout next method"  '"reason": "threshold", "action": "context-full"'  cat "$T/cg7t.out"
# the default ladder at the threshold: remote is unavailable, so auto-handoff writes the document (saved to the
# session artifacts with compaction.handoffSaveToDisk) and commits it as a handoff compaction
cagent "$T/cg5" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 75000\n  asyncEnabled: false\n  handoffSaveToDisk: true'
OMC_CODING_AGENT_DIR="$T/cg5" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"$BIG1\"}" "{\"type\":\"prompt\",\"message\":\"$BIG2\"}" > "$T/cg5.out"
check "auto handoff"           '"type": "auto_compaction_end", "action": "handoff", "result": {"summary": "## Goal\nplain answer"'  cat "$T/cg5.out"
check "handoff saved"          "plain answer"  python3 -I -c '
import glob, sys
fs = glob.glob(sys.argv[1] + "/**/handoff-*.md", recursive=True)
print(open(fs[0]).read() if fs else "no handoff file")' "$T/cg5"
# a handoff document without its leading Goal heading never replaces the history: the ladder moves on (omp 421281302f)
cagent "$T/cg6" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 75000\n  asyncEnabled: false'
OMC_CODING_AGENT_DIR="$T/cg6" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"BADHANDOFF $BIG1\"}" "{\"type\":\"prompt\",\"message\":\"$BIG2\"}" > "$T/cg6.out"
check "bad handoff skipped"    'auto_compaction_end'  bash -c 'grep -q "\"action\": \"handoff\", \"result\": {" "$1" && echo committed-handoff || grep -o auto_compaction_end "$1" | head -1' _ "$T/cg6.out"
# overflow: the ladder skips handoff, shake finds nothing, the soft summary commits and the turn retries
cagent "$T/cg2" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  asyncEnabled: false\n  keepRecentTokens: 10'
OMC_CODING_AGENT_DIR="$T/cg2" "${CR[@]}" '{"type":"prompt","message":"say:first answer here"}' \
    '{"type":"prompt","message":"fail:400:prompt is too long: 250000 tokens > 200000 maximum"}' > "$T/cg2.out"
check "overflow shake"         '"type": "auto_compaction_end", "action": "shake", "aborted": false, "willRetry": false, "skipped": true, "errorMessage": "Auto-shake found nothing eligible to drop; trying the next preferred compaction method."'  cat "$T/cg2.out"
check "overflow soft"          '"type": "auto_compaction_start", "reason": "overflow", "action": "context-full"'  cat "$T/cg2.out"
# manual /compact falls back to soft when compaction.methodOrder leaves it out (omp 4ca50193cd): remote alone on a model
# without a native lane summarizes instead of failing with "No configured compaction method can run manually."
cagent "$T/cgms" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  keepRecentTokens: 10\n  methodOrder: [remote]'
OMC_CODING_AGENT_DIR="$T/cgms" "${CR[@]}" '{"type":"prompt","message":"first question"}' '{"type":"prompt","message":"second question"}' \
    '{"type":"compact"}' > "$T/cgms.out"
check "manual compact soft fallback" '"command": "compact", "success": true'  cat "$T/cgms.out"
# OpenAI Responses remote compaction: /responses/compact with the native history, replayed next turn
cagent "$T/cg3" $'modelRoles:\n  default: mockr/mock-r\ncompaction:\n  keepRecentTokens: 10'
OMC_CODING_AGENT_DIR="$T/cg3" "${CR[@]}" '{"type":"prompt","message":"first question <think>x</think>"}' '{"type":"prompt","message":"second question"}' \
    '{"type":"compact"}' '{"type":"prompt","message":"third question"}' > "$T/cg3.out"
check "openai compact request" "/v1/responses/compact message,message,message,message"  python3 -I -c '
import json, sys
for l in open(sys.argv[1]):
    r = json.loads(l)
    if r["path"].endswith("/responses/compact"): print(r["path"], ",".join(i.get("type", "?") for i in r["body"]["input"]))' "$T/cprov.jsonl"
# the history is defused as the turns sent it, so the request shares their cached prefix (omp 18e6b939a0)
check "openai compact defused" "defused=True raw=False"  python3 -I -c '
import json, sys
for l in open(sys.argv[1]):
    r = json.loads(l)
    s = json.dumps(r["body"], ensure_ascii=False)
    if r["path"].endswith("/responses/compact"): print("defused=%s raw=%s" % ("<\u200bthink>" in s, "<think>" in s))' "$T/cprov.jsonl"
check "openai compact replay"  "compaction ENC:4"  python3 -I -c '
import json, sys
rs = [json.loads(l) for l in open(sys.argv[1])]
rs = [r for r in rs if r["path"] == "/v1/responses"]
print(" ".join("%s %s" % (i.get("type"), i.get("encrypted_content")) for i in rs[-1]["body"]["input"] if i.get("type") == "compaction"))' "$T/cprov.jsonl"
check "openai compact entry"   "remote Remote compaction preserved provider-native history for this session. ENC:4"  python3 -I -c '
import glob, json, sys
for f in glob.glob(sys.argv[1] + "/**/*.jsonl", recursive=True):
    for l in open(f):
        e = json.loads(l)
        if e.get("type") == "compaction": print(e["method"], e["summary"], e["preserveData"]["openaiRemoteCompaction"]["compactionItem"]["encrypted_content"])' "$T/cg3"
# compaction spend is journaled per method: model_usage purpose compaction:<method> (omp 625d62739c)
check "compaction spend journal" "remote=1234/1000/56 soft=True handoff=True"  python3 -I -c '
import glob, json, sys
def usage(d):
    return [e for f in glob.glob(d + "/**/*.jsonl", recursive=True) for e in map(json.loads, open(f)) if e.get("type") == "model_usage"]
r = [e for e in usage(sys.argv[1]) if e["purpose"] == "compaction:remote"]
u = r[0]["usage"] if r else {}
print("remote=%s/%s/%s soft=%s handoff=%s" % (u.get("input", 0) + u.get("cacheRead", 0), u.get("cacheRead"), u.get("output"),
      any(e["purpose"] == "compaction:soft" for e in usage(sys.argv[2])), any(e["purpose"] == "compaction:handoff" for e in usage(sys.argv[3]))))' "$T/cg3" "$T/cg1" "$T/cg5"
check "openai compact strips metadata" "clean"  python3 -I -c '
import json, sys
rs = [json.loads(l) for l in open(sys.argv[1])]
rs = [r for r in rs if r["path"] == "/v1/responses"]
print("leak" if "internal_chat_message_metadata_passthrough" in json.dumps(rs[-1]["body"]["input"]) else "clean")' "$T/cprov.jsonl"
# a provider switch away from an OpenAI remote compaction (omp f470ea46f9, b899f57f13): the new model cannot replay the
# payload, so it reads the history behind it instead of the placeholder summary; switching back replays it again
cagent "$T/cg3s" $'modelRoles:\n  default: mockr/mock-r\ncompaction:\n  keepRecentTokens: 10'
CG3M=$(cat "$T/req.jsonl" 2>/dev/null | wc -l)
OMC_CODING_AGENT_DIR="$T/cg3s" "${CR[@]}" '{"type":"prompt","message":"first question"}' '{"type":"prompt","message":"second question"}' \
    '{"type":"compact"}' '{"type":"set_model","provider":"mock","modelId":"mock-1"}' '{"type":"prompt","message":"say:after the switch"}' \
    '{"type":"set_model","provider":"mockr","modelId":"mock-r"}' '{"type":"prompt","message":"back on responses"}' > "$T/cg3s.out"
check "remote compaction switch" "raw history=True placeholder=False back replays=True"  python3 -I -c '
import json, sys
rs = [json.loads(l) for l in open(sys.argv[1])][int(sys.argv[3]):]
r = [x for x in rs if "say:after the switch" in json.dumps(x.get("messages", [])[-1:])][-1]
body = json.dumps(r["messages"])
pv = [json.loads(l) for l in open(sys.argv[2])]
back = [x for x in pv if x["path"] == "/v1/responses" and "back on responses" in json.dumps(x["body"]["input"])][-1]
enc = any(i.get("type") == "compaction" for i in back["body"]["input"])
print("raw history=%s placeholder=%s back replays=%s" % ("first question" in body and "second question" in body,
      "Remote compaction preserved" in body, enc))' "$T/req.jsonl" "$T/cprov.jsonl" "$CG3M"
# Anthropic compaction beta: `compaction` request param + beta, the signed block replays at the head of the tail
: > "$T/cprov.jsonl"
cagent "$T/cg4" $'modelRoles:\n  default: mocka/mock-a\ncompaction:\n  keepRecentTokens: 10'
OMC_CODING_AGENT_DIR="$T/cg4" "${CR[@]}" '{"type":"prompt","message":"first question"}' '{"type":"prompt","message":"second question"}' \
    '{"type":"compact"}' '{"type":"prompt","message":"third question"}' > "$T/cg4.out"
check "anthropic compact request" "summarize True"  python3 -I -c '
import json, sys
for l in open(sys.argv[1]):
    r = json.loads(l)
    if "compaction" in r["body"]: print(r["body"]["compaction"]["type"], "compact-2026-09-04" in r["headers"].get("anthropic-beta", ""))' "$T/cprov.jsonl"
check "anthropic compact replay"  "assistant compaction SIG123"  python3 -I -c '
import json, sys
rs = [json.loads(l) for l in open(sys.argv[1])]
m = rs[-1]["body"]["messages"][0]
print(m["role"], m["content"][0].get("type"), m["content"][0].get("signature"))' "$T/cprov.jsonl"
# a handoff whose prepared request cannot fit the model's window is refused before the provider is called and the
# ladder moves on (omp 7e27048049, 108af4ea8e): no handoff request reaches the mock, the soft summary commits
mkdir -p "$T/cg7"
cat > "$T/cg7/models.yml" <<YML
providers:
  mock:
    baseUrl: http://127.0.0.1:$PORT/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: mock-1
        contextWindow: 30000
        maxTokens: 4096
YML
printf 'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 15000\n  asyncEnabled: false\n  methodOrder: [handoff, soft]\n' > "$T/cg7/config.yml"
CG7M=$(cat "$T/req.jsonl" 2>/dev/null | wc -l)
OMC_CODING_AGENT_DIR="$T/cg7" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"$BIG1\"}" > "$T/cg7.out"
check "handoff fit gate" "refused=True sent=0 soft=True"  python3 -I -c '
import json, re, sys
ev = [json.loads(l) for l in open(sys.argv[1]) if l.startswith("{")]
pat = r"^Auto-compaction failed: Handoff input does not fit mock/mock-1: at least \d+ prompt tokens leave no room for output in its 30000-token window; trying the next preferred compaction method\.$"
refused = any(e.get("type") == "auto_compaction_end" and e.get("action") == "handoff" and re.match(pat, e.get("errorMessage", "")) for e in ev)
rs = [json.loads(l) for l in open(sys.argv[2])][int(sys.argv[3]):]
sent = sum("Write a handoff document" in json.dumps(r.get("messages", [])) for r in rs)
soft = any(e.get("type") == "auto_compaction_end" and e.get("action") == "context-full" and e.get("result") for e in ev)
print("refused=%s sent=%d soft=%s" % (refused, sent, soft))' "$T/cg7.out" "$T/req.jsonl" "$CG7M"
# a remote speculation the endpoint rejects for good (a 404 for the model) latches remote compaction off until a
# compaction commits (omp c398b30162): the threshold pass moves on to soft without re-sending it
cagent "$T/cg8" $'modelRoles:\n  default: mockr/mock-r\ncompaction:\n  thresholdTokens: 20000\n  methodOrder: [remote, soft]'
: > "$T/cprov.jsonl"
OMC_CODING_AGENT_DIR="$T/cg8" "${CR[@]}" '{"type":"prompt","message":"COMPACT404 CTX=15000 first question"}' \
    '{"type":"prompt","message":"CTX=30000 second question"}' > "$T/cg8.out"
check "remote speculation latch" "compact requests=1 speculated=True soft=True"  python3 -I -c '
import json, sys
rs = [json.loads(l) for l in open(sys.argv[1])]
compact = [i for i, r in enumerate(rs) if r["path"].endswith("/responses/compact")]
second = [i for i, r in enumerate(rs) if r["path"].endswith("/responses") and "CTX=30000" in json.dumps(r["body"].get("input"))]
ev = [json.loads(l) for l in open(sys.argv[2]) if l.startswith("{")]
soft = any(e.get("type") == "auto_compaction_end" and e.get("action") == "context-full" and e.get("result") for e in ev)
print("compact requests=%d speculated=%s soft=%s" % (len(compact), bool(compact and second and compact[0] < second[0]), soft))' "$T/cprov.jsonl" "$T/cg8.out"
# blank summaries never replace the conversation, and a threshold pass that leaves it over the ceiling is announced once and
# not repeated for the next prompt, only at the end of its turn (omp 4e3f111e10, 29deb9c7a9)
cagent "$T/cg9" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 75000\n  asyncEnabled: false\n  methodOrder: [soft]'
sed -i.bak '/^  mockr:/,$d' "$T/cg9/models.yml" # no other candidate answers the summary
: > "$T/req.jsonl"
OMC_CODING_AGENT_DIR="$T/cg9" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"$BIG1 BLANKSUMMARY\"}" "{\"type\":\"prompt\",\"message\":\"$BIG2\"}" \
    '{"type":"prompt","message":"say:third"}' '{"type":"get_state"}' > "$T/cg9.out"
check "blank summary refused"  "passes=3 blank=3 warned=1 committed=0"  python3 -I -c '
import json, sys
ev = [json.loads(l) for l in open(sys.argv[1]) if l.startswith("{")]
ends = [e for e in ev if e.get("type") == "auto_compaction_end"]
blank = sum(e.get("errorMessage", "").endswith("ummarization failed: empty summary") for e in ends)
warned = sum("over the 75K-token ceiling. omp tries again at the end of each turn" in e.get("message", "") for e in ev if e.get("type") == "notice")
print("passes=%d blank=%d warned=%d committed=%d" % (len(ends), blank, warned, sum(bool(e.get("result")) for e in ends)))' "$T/cg9.out"
# reaching the grace cap waits for the background summary already being written instead of starting it again (omp 4ce222e573)
cagent "$T/cg10" $'modelRoles:\n  default: mock/mock-1\ncompaction:\n  thresholdTokens: 75000\n  methodOrder: [handoff, soft]'
: > "$T/req.jsonl"
RPC_COMPACT_QUIET=0.4 OMC_CODING_AGENT_DIR="$T/cg10" "${CR[@]}" "{\"type\":\"prompt\",\"message\":\"$BIG1 SLOWSUMMARY\"}" \
    "{\"_quiet\":5,\"type\":\"prompt\",\"message\":\"$BIG2\"}" > "$T/cg10.out"
check "in-flight summary awaited" "handoffs=2 requests=2"  python3 -I -c '
import json, sys
ev = [json.loads(l) for l in open(sys.argv[1]) if l.startswith("{")]
print("handoffs=%d requests=%d" % (sum(e.get("type") == "auto_compaction_end" and e.get("action") == "handoff" and bool(e.get("result")) for e in ev),
    sum("Write a handoff document" in json.dumps(json.loads(l).get("messages", [])[-1:]) for l in open(sys.argv[2]))))' "$T/cg10.out" "$T/req.jsonl"
# images a request left out for the count budget are saved on the branch before its reply and stay out after a restart, even
# once the budget would allow them again; a /btw request leaves them out too (omp 8faa516da1)
cagent "$T/cg11" $'modelRoles:\n  default: mock/mock-1'
sed -i.bak 's/^      - id: mock-1$/&\n        input: [text, image]/' "$T/cg11/models.yml"
cp "$T/cg11/models.yml" "$T/cg11/models.big"
echo 'fallbackImageCountBudget: 2' >> "$T/cg11/models.yml"
: > "$T/req.jsonl"
CIMG=$(python3 -I -c '
import base64, json, struct, zlib
def c(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
for i in range(3):
    d = b"\x89PNG\r\n\x1a\n" + c(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)) + c(b"IDAT", zlib.compress(bytes([0, i, 9, 9]))) + c(b"IEND", b"")
    print(json.dumps({"type": "prompt", "message": "say:img%d" % i, "images": [{"type": "image", "data": base64.b64encode(d).decode(), "mimeType": "image/png"}]}))')
mapfile -t CIMGS <<< "$CIMG"
OMC_CODING_AGENT_DIR="$T/cg11" "${CR[@]}" "${CIMGS[@]}" '{"type":"btw","question":"say:side"}' > "$T/cg11.out"
mv "$T/cg11/models.big" "$T/cg11/models.yml"
OMC_CODING_AGENT_DIR="$T/cg11" timeout 60 "$B" -c -p "say:again" </dev/null >/dev/null 2>&1
check "image evictions kept" "images=1,2,2,2,2 order=True"  python3 -I -c '
import glob, json, sys
n = [json.dumps(json.loads(l)["messages"]).count("image_url\": {") for l in open(sys.argv[1])]
es = [json.loads(l) for f in glob.glob(sys.argv[2] + "/sessions/*/*.jsonl") for l in open(f)]
at = [i for i, e in enumerate(es) if e.get("customType") == "image-evictions"]
nxt = es[at[0] + 1] if len(at) == 1 else {}
print("images=%s order=%s" % (",".join(str(x) for x in n if x), nxt.get("message", {}).get("role") == "assistant"))' "$T/req.jsonl" "$T/cg11"
kill $CMPID 2>/dev/null
