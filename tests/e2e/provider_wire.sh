# Sourced by tests/e2e/run.sh: provider wire behaviour with no better home.
WPORT=$((PORT + 42))
MOCK_FAIL_RETRY_AFTER_MS=none MOCK_SHOULD_RETRY=false MOCK_LOG="$T/wire.jsonl" python3 -I "$ROOT/tests/e2e/mock_openai.py" $WPORT & WPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$WPORT) 2>/dev/null && break; sleep 0.1; done
mkdir -p "$T/wagent"
sed "s#127.0.0.1:$PORT/#127.0.0.1:$WPORT/#" "$T/agent/models.yml" > "$T/wagent/models.yml"
printf 'retry:\n  enabled: false\n' > "$T/wagent/config.yml"
# a gateway's x-should-retry: false is terminal: one request (the transport owned the status, so no replay; omp 19.2.1)
OMC_CODING_AGENT_DIR="$T/wagent" timeout 30 "$B" --model mock/mock-1 --no-session -p "fail:503:gateway gave up" </dev/null >/dev/null 2>&1
n=$(grep -c "gateway gave up" "$T/wire.jsonl")
(( n == 1 )) && echo "   ok  x-should-retry false" || { echo "   FAIL x-should-retry false: $n requests"; fail=1; }
kill $WPID 2>/dev/null; wait $WPID 2>/dev/null
# retry.maxDelayMs caps the openai-wire transport's waits: a Retry-After past it surfaces the 429 at once (omp 818d587ca4)
MOCK_FAIL_RETRY_AFTER_MS=5000 MOCK_LOG="$T/wire2.jsonl" python3 -I "$ROOT/tests/e2e/mock_openai.py" $WPORT & WPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$WPORT) 2>/dev/null && break; sleep 0.1; done
printf 'retry:\n  enabled: false\n  maxDelayMs: 1000\n' > "$T/wagent/config.yml"
OMC_CODING_AGENT_DIR="$T/wagent" timeout 30 "$B" --model mock/mock-1 --no-session -p "fail:429:slow down" </dev/null >/dev/null 2>&1
n=$(grep -c "slow down" "$T/wire2.jsonl")
(( n == 1 )) && echo "   ok  openai retry delay cap" || { echo "   FAIL openai retry delay cap: $n requests"; fail=1; }
kill $WPID 2>/dev/null; wait $WPID 2>/dev/null
# an MCP tool whose schema OpenAI's validator refuses (a lookaround and a nested character class in `pattern`s, omp
# e48b03993b) reaches an OpenAI Responses host sanitized: the mock answers 400 invalid_function_parameters otherwise
SPORT=$((PORT + 44))
MOCK_OPENAI_SCHEMA_CHECK=1 MOCK_LOG="$T/rschema.jsonl" python3 -I "$ROOT/tests/e2e/mock_providers.py" $SPORT & SPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$SPORT) 2>/dev/null && break; sleep 0.1; done
mkdir -p "$T/rschema"
printf 'providers:\n  mockr:\n    baseUrl: http://127.0.0.1:%s/v1\n    apiKey: MOCK_KEY\n    api: openai-responses\n    models:\n      - id: mock-r\n        reasoning: false\n' $SPORT > "$T/rschema/models.yml"
printf 'tools:\n  commands: false\n' > "$T/rschema/config.yml" # MCP tools top-level, not bash tool commands
python3 -I - "$T/rschema/mcp.json" "$ROOT/tests/e2e/mock_mcp.py" <<'PY'
import json, sys
schema = {"type": "object", "properties": {"fileKey": {"type": "string", "pattern": "^(?!undefined$|null$)"},
                                           "query": {"type": "string", "pattern": "^[^[\\]]*$"},
                                           "slug": {"type": "string", "pattern": "^[a-z0-9_-]+$"}, "meta": {"type": "object"}},
          "required": ["fileKey"]}
json.dump({"mcpServers": {"figma": {"command": "python3", "args": ["-I", sys.argv[2]],
                                    "env": {"MOCK_MCP_EXTRA_TOOL": "get_design_context", "MOCK_MCP_EXTRA_SCHEMA": json.dumps(schema)}}}},
          open(sys.argv[1], "w"))
PY
check "responses mcp schema" "plain provider answer"  env OMC_CODING_AGENT_DIR="$T/rschema" "$B" --model mockr/mock-r --no-session -p "hi"
python3 -I - "$T/rschema.jsonl" <<'PY' && echo "   ok  responses mcp schema sanitized" || { echo "   FAIL responses mcp schema sanitized"; fail=1; }
import json, sys
reqs = [r["body"] for r in map(json.loads, open(sys.argv[1])) if r["path"].endswith("/responses") and r["body"].get("tools")]
tool = next(t for t in reqs[-1]["tools"] if t.get("name", "").endswith("get_design_context"))
props = tool["parameters"]["properties"]
assert "pattern" not in props["fileKey"] and "pattern" not in props["query"], props
assert props["slug"]["pattern"] == "^[a-z0-9_-]+$" and props["meta"] == {"type": "object", "properties": {}, "additionalProperties": True}, props
PY
# Codex sends a tool strict only when the tool itself is (omp's per-tool `strict = true`); task and MCP tools are never
# strict and say so (`strict: false`)
mkdir -p "$T/rcodex"
cp "$T/rschema/config.yml" "$T/rschema/mcp.json" "$T/rcodex/"
printf '{"openai-codex":{"type":"oauth","access":"tok-codex","refresh":"r","expires":4102444800000}}' > "$T/rcodex/auth.json"
check "codex tool strict" "plain provider answer"  env OMC_CODING_AGENT_DIR="$T/rcodex" PI_AI_CODEX_CLIENT_VERSION=0.150.0 \
    OMC_PROVIDER_URL_REWRITE="https://chatgpt.com=http://127.0.0.1:$SPORT/chatgpt,https://api.openai.com=http://127.0.0.1:$SPORT/openai" \
    "$B" --model openai-codex/gpt-6-luna --no-session -p "hi"
python3 -I - "$T/rschema.jsonl" <<'PY' && echo "   ok  codex tool strict flags" || { echo "   FAIL codex tool strict flags"; fail=1; }
import json, sys
reqs = [r["body"] for r in map(json.loads, open(sys.argv[1])) if r["path"].endswith("/codex/responses") and r["body"].get("tools")]
tools = {t.get("name"): t for t in reqs[-1]["tools"]}
assert tools["read"].get("strict") is True and tools["read"]["parameters"].get("additionalProperties") is False, tools["read"]
assert tools["task"].get("strict") is False, tools["task"]
mcp = next(t for n, t in tools.items() if n.endswith("get_design_context"))
assert mcp.get("strict") is False and "additionalProperties" not in mcp["parameters"], mcp
PY
# persistent thinking (omp b4245732f1): a Codex model that offers it sends reasoning.effort "disabled" with summaries,
# and the request carries the mode's developer control with the time and the task deadline
check "codex persistent" "plain provider answer"  env OMC_CODING_AGENT_DIR="$T/rcodex" PI_AI_CODEX_CLIENT_VERSION=0.150.0 \
    OMC_PROVIDER_URL_REWRITE="https://chatgpt.com=http://127.0.0.1:$SPORT/chatgpt,https://api.openai.com=http://127.0.0.1:$SPORT/openai" \
    "$B" --model openai-codex/gpt-6.3-astra --thinking persistent --no-session -p "hi"
python3 -I - "$T/rschema.jsonl" <<'PY' && echo "   ok  codex persistent wire" || { echo "   FAIL codex persistent wire"; fail=1; }
import json, sys
body = [r["body"] for r in map(json.loads, open(sys.argv[1])) if r["path"].endswith("/codex/responses")][-1]
assert body["reasoning"]["effort"] == "disabled" and body["reasoning"].get("summary") == "auto", body["reasoning"]
text = json.dumps(body["input"])
assert "Persistent mode is active until disabled." in text and "Task deadline: " in text, text[-800:]
PY
kill $SPID 2>/dev/null; wait $SPID 2>/dev/null
# a Vertex API key with a known project goes through the explicit project/location path (models published only on
# locations/global); without one, the express URL (omp eb719fabfb). mock_google.py from run.sh is still up.
mkdir -p "$T/vxkey" && printf 'providers:\n  google-vertex:\n    baseUrl: http://127.0.0.1:%s\n' "$GPORT" > "$T/vxkey/models.yml"
VXK=(env -u GOOGLE_APPLICATION_CREDENTIALS -u GOOGLE_CLOUD_PROJECT -u GCP_PROJECT -u GCLOUD_PROJECT -u GOOGLE_VERTEX_LOCATION
     -u VERTEX_LOCATION HOME="$T" OMC_CODING_AGENT_DIR="$T/vxkey" GOOGLE_CLOUD_API_KEY=vx-key GOOGLE_CLOUD_LOCATION=us-central1)
check "vertex key project" "plain google answer"  "${VXK[@]}" GOOGLE_CLOUD_PROJECT=proj-k "$B" --model google-vertex/gemini-3.1-pro-preview --no-session -p "hi"
grep -q '"path": "/v1beta1/projects/proj-k/locations/us-central1/publishers/google/models/gemini-3.1-pro-preview:streamGenerateContent?alt=sse"' "$T/google.jsonl" \
    && echo "   ok  vertex key project path" || { echo "   FAIL vertex key project path"; fail=1; }
check "vertex key express" "plain google answer"  "${VXK[@]}" "$B" --model google-vertex/gemini-3.1-pro-preview --no-session -p "hi"
grep -q '"path": "/v1beta1/publishers/google/models/gemini-3.1-pro-preview:streamGenerateContent?alt=sse"' "$T/google.jsonl" \
    && echo "   ok  vertex key express path" || { echo "   FAIL vertex key express path"; fail=1; }
# the Anthropic OAuth callback port follows PI_ANTHROPIC_OAUTH_CALLBACK_PORT (the rule's `port-env`); a value that is
# no port fails the login before anything opens (omp 1d7fadbc2d)
check "oauth callback port env" "PI_ANTHROPIC_OAUTH_CALLBACK_PORT must be a port number between 0 and 65535, got: 70000" \
    env HOME="$T" OMC_CODING_AGENT_DIR="$T/vxkey" PI_ANTHROPIC_OAUTH_CALLBACK_PORT=70000 BROWSER=true "$B" login anthropic
# Google AI Ultra (google-interactions): stateless step history on interactions:createPerUserQuota with the plan's
# bearer; a signed thought replays ahead of the call it signs; the plan's own refusal copy; Ultra web_search grounding
# with google_search (omp 28d999a1b0, ac4d15ae2c). mock_google.py from run.sh is still up.
mkdir -p "$T/ultra" && printf 'providers:\n  google-ai-ultra:\n    baseUrl: http://127.0.0.1:%s/v1beta\n' "$GPORT" > "$T/ultra/models.yml"
printf '{"google-ai-ultra":{"type":"oauth","access":"ultra-tok","refresh":"r","expires":4102444800000}}' > "$T/ultra/auth.json"
UL=(env HOME="$T" OMC_CODING_AGENT_DIR="$T/ultra")
check "ultra chat" "plain ultra answer"  "${UL[@]}" "$B" --model google-ai-ultra/gemini-4-neon --no-session -p "hi"
check "ultra tool turn" "Tool said: ultra-tool"  "${UL[@]}" "$B" --model google-ai-ultra/gemini-4-neon --no-session -p "bash:echo ultra-tool"
python3 -I - "$T/google.jsonl" <<'PY' && echo "   ok  ultra step history" || { echo "   FAIL ultra step history"; fail=1; }
import json, sys
reqs = [r for r in map(json.loads, open(sys.argv[1])) if r["path"] == "/v1beta/interactions:createPerUserQuota"]
r = reqs[-1]; b = r["body"]
assert r["auth"] == "Bearer ultra-tok" and b["store"] is False and b["stream"] is True and b["model"] == "gemini-4-neon", r
assert b["generation_config"].get("thinking_summaries") == "auto" and "max_output_tokens" not in b["generation_config"], b
kinds = [s["type"] for s in b["input"]]
i = kinds.index("thought")
assert kinds[i:i + 3] == ["thought", "function_call", "function_result"], kinds
call, res = b["input"][i + 1], b["input"][i + 2]
assert b["input"][i]["signature"] == "c2ln" and "signature" not in call and call["arguments"] == {"command": "echo ultra-tool"}, b["input"]
assert res["call_id"] == call["id"] == "call-u1" and res["name"] == "bash" and "ultra-tool" in res["result"], res
PY
check "ultra failed status errors" "Gemini interaction ended with status failed: Output blocked (blocked); unknown error (13)" \
    "${UL[@]}" "$B" --model google-ai-ultra/gemini-4-neon --no-session -p "status:failed"
n0=$(grep -c createPerUserQuota "$T/google.jsonl")
check "ultra allowance copy" "You've reached your monthly Google AI Ultra allowance in third-party apps; it resets in 1h. Every Gemini model on the plan shares it" \
    "${UL[@]}" "$B" --model google-ai-ultra/gemini-4-neon --no-session -p "quota:allowance"
n1=$(grep -c createPerUserQuota "$T/google.jsonl")
(( n1 - n0 == 1 )) && echo "   ok  ultra allowance not retried" || { echo "   FAIL ultra allowance retried: $((n1 - n0)) requests"; fail=1; }
check "ultra scope copy" "Your Google AI Ultra plan is off for this Google account" \
    "${UL[@]}" "$B" --model google-ai-ultra/gemini-4-neon --no-session -p "quota:scope"
[[ -f "$T/ultra/google-ai-ultra-reconsent.json" ]] && echo "   ok  ultra scope re-consent" || { echo "   FAIL ultra scope re-consent"; fail=1; }
out=$(cd "$T" && timeout 30 "${UL[@]}" NO_COLOR=1 "$B" search --model google-ai-ultra/gemini-3.5-flash-lite "ultra query" </dev/null 2>&1)
req=$(tail -1 "$T/google.jsonl" | python3 -c "import json,sys; b=json.load(sys.stdin)['body']; print(b['tools'], 'temperature' in json.dumps(b), b['input'][0]['content'][0]['text'])")
[[ "$out" == *"Ultra grounded answer"* && "$out" == *"ultra.example"* && "$req" == "[{'type': 'google_search'}] False ultra query" ]] \
    && echo "   ok  ultra web search grounding" || { echo "   FAIL ultra web search: $out / $req"; fail=1; }
# plan usage (usage/google-ai-ultra.ts, omp 7d68550689): one pooled getUsagePerUserQuota per account, the models'
# shares of the monthly allowance beside it
out=$(timeout 30 "${UL[@]}" "$B" usage -p google-ai-ultra --json </dev/null 2>&1)
lim=$(python3 -c 'import json,sys; r=json.loads(sys.argv[1])["reports"][0]
print([(l["id"], l["label"], l["scope"]["windowId"], l["window"]["id"], l["amount"]["used"], l["status"], [(s["modelId"], s["usedPercentage"]) for s in l["modelUsages"]]) for l in r["limits"]])' "$out" 2>&1)
[[ "$lim" == "[('monthly', 'Monthly allowance', 'monthly', 'monthly', 37.5, 'ok', [('gemini-4-neon', 30), ('gemini-3.5-flash-lite', 7.5)])]" ]] \
    && echo "   ok  ultra usage" || { echo "   FAIL ultra usage: $lim"; fail=1; }

# a gateway in front of Claude refuses thinking bound to a changed prefix: the refused thinking is stripped and the request
# goes out once more (omp e459aa5092)
PFXPORT=$((PORT + 487)); mkdir -p "$T/pfxagent"
python3 -I "$ROOT/tests/e2e/mock_prefix_binding.py" $PFXPORT "$T/pfx.log" & PFXPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$PFXPORT) 2>/dev/null && break; sleep 0.1; done
printf 'providers:\n  gate:\n    baseUrl: http://127.0.0.1:%s/v1\n    apiKey: K\n    api: openai-completions\n    models:\n      - id: claude-gate\n        reasoning: true\n' $PFXPORT > "$T/pfxagent/models.yml"
PFX=(env OMC_CODING_AGENT_DIR="$T/pfxagent" "$B" --model gate/claude-gate)
timeout 30 "${PFX[@]}" -p one >/dev/null 2>&1 </dev/null
check "prefix binding retry"  "second"  "${PFX[@]}" -c -p two
check "prefix binding wire"   "1 0"    bash -c "tr '\n' ' ' < '$T/pfx.log'"
kill $PFXPID 2>/dev/null
