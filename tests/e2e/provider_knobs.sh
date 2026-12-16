# Sourced by tests/e2e/run.sh: WP-14 provider knobs against mock_providers.py (catalog models with their baseUrl
# pointed at the mock through models.yml) and mock_openai.py. Expected values were checked against omp v18.14.2
# with tests/parity/tier_diff.sh, tests/parity/cachewarm_diff.sh and tests/e2e/tiers_rpc.py.
KPORT=$((PORT + 11))
MOCK_CACHE_TOKENS=200000 MOCK_LOG="$T/knobs.jsonl" python3 -I "$ROOT/tests/e2e/mock_providers.py" $KPORT & KPID=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$KPORT) 2>/dev/null && break; sleep 0.1; done
mkdir -p "$T/kagent" "$T/kroot"
cat > "$T/kagent/models.yml" <<YML
providers:
  openai:
    baseUrl: http://127.0.0.1:$KPORT/v1
  anthropic:
    baseUrl: http://127.0.0.1:$KPORT
    modelOverrides:
      claude-opus-4-6:
        promptCache:
          short: 12
YML
KENV=(env OMC_CODING_AGENT_DIR="$T/kagent" OMC_CONFIG_DIR="$T/kroot" OPENAI_API_KEY=sk-test ANTHROPIC_API_KEY=sk-ant-api-test)
KL=(python3 -I "$ROOT/tests/e2e/reqlog.py" "$T/knobs.jsonl")
kcfg() { printf '%b' "$1" > "$T/kagent/config.yml"; }
# service tiers on the wire (tier.* settings, --service-tier) and the persisted service_tier_change
kcfg 'tier:\n  openai: priority\n  google: flex\n'
check "tier openai"        "plain provider answer"  "${KENV[@]}" "$B" --model openai/gpt-5.2 -p hi
check "tier openai wire"   "priority"  "${KL[@]}" /v1/responses 'b.get("service_tier")' '"tools"'
# the latest entry of a type in the agent's sessions, as JSON of the named fields
SESS=(python3 -I -c 'import glob, json, sys
es = [json.loads(l) for f in sorted(glob.glob(sys.argv[1] + "/sessions/*/*.jsonl")) for l in open(f)]
es = [e for e in es if e.get("type") == sys.argv[2]]
print(json.dumps({k: es[-1].get(k) for k in sys.argv[3:]}) if es else "none")' "$T/kagent")
check "tier entry"         '{"serviceTier": {"openai": "priority", "google": "flex"}}'  "${SESS[@]}" service_tier_change serviceTier
check "service-tier flag"  "plain provider answer"  "${KENV[@]}" "$B" --model openai/gpt-5.2 --service-tier flex --no-session -p hi
check "service-tier wire"  "flex"  "${KL[@]}" /v1/responses 'b.get("service_tier")' '"tools"'
check "service-tier bad"   'Error: Invalid --service-tier value: "fastest". Expected one of: none, auto, default, flex, scale, priority, ultrafast.'  "${KENV[@]}" "$B" --service-tier fastest -p hi
# `--model <selector>:<speed>` sets the family tier (fast priority, slow flex, std none), before or after a thinking
# suffix; a speed the model cannot run is refused (omp splitCliModelSpeed / modelSpeedError, eca5412f32)
check "model speed slow"   "plain provider answer"  "${KENV[@]}" "$B" --model openai/gpt-5.2:sl:high --no-session -p hi
check "model speed wire"   "flex"  "${KL[@]}" /v1/responses 'b.get("service_tier")' '"tools"'
kcfg 'tier:\n  openai: priority\n'
check "model speed std"    "plain provider answer"  "${KENV[@]}" "$B" --model openai/gpt-5.2:std --no-session -p hi
check "model speed std wire" "None"  "${KL[@]}" /v1/responses 'b.get("service_tier")' '"tools"'
check "model speed refused" 'anthropic/claude-opus-4-6 cannot run at the "slow" speed.'  "${KENV[@]}" "$B" --model anthropic/claude-opus-4-6:slow --no-session -p hi
kcfg 'tier:\n  anthropic: priority\n'
check "tier anthropic"     "plain provider answer"  "${KENV[@]}" "$B" --model anthropic/claude-opus-4-6 --no-session -p hi
check "tier anthropic wire" "fast True"  "${KL[@]}" /v1/messages 'b.get("speed"), "fast-mode-2026-02-01" in h.get("anthropic-beta", "")' '"tools"'
# a refused fast mode is recorded against the serving credential: /fast stays on, the turn is retried without it
# (disabledFeatures priority) and later turns run at standard speed (service-tier) (omp 401b81cdc5, checked against omp
# 19.2.1 with this mock)
check "fast refused"       "plain provider answer"  "${KENV[@]}" "$B" --model anthropic/claude-opus-4-6 -p fastrefuse "fastrefuse again"
check "fast refused turns" '[["priority"], ["service-tier"]]'  python3 -I -c 'import glob, json, sys
es = [json.loads(l) for f in sorted(glob.glob(sys.argv[1] + "/sessions/*/*.jsonl")) for l in open(f)]
print(json.dumps([e["message"].get("disabledFeatures") for e in es if e.get("type") == "message" and e["message"].get("role") == "assistant"][-2:]))' "$T/kagent"
check "fast withheld wire" "None"  "${KL[@]}" /v1/messages 'b.get("speed")' 'fastrefuse again'
# print mode writes only omp's print-mode notice sources to stderr: the cost gate as is, nothing for the fast-mode
# warnings (both checked side by side with omp 19.2.1)
out=$("${KENV[@]}" timeout 30 "$B" --model anthropic/claude-opus-4-6 --no-session -p fastrefuse </dev/null 2>&1 >/dev/null)
[[ "$out" == "Working..." ]] && echo "   ok  print drops other notices" || { echo "   FAIL print drops other notices: $out"; fail=1; }
check "print cost warning" $'Working...\nCost warning: this session has spent $'  "${KENV[@]}" "$B" --model anthropic/claude-opus-4-6 --no-session --warn-cost 0.000001 -p hi
# /fast /slow /extended-context and set_fast_mode / set_slow_mode / set_cache_warming over RPC (omp's output)
kcfg 'modelRoles:\n  default: openai/gpt-5.2\n'
check "tiers rpc"          "rpc ok"  bash -c "${KENV[*]} OMC_NO_TITLE=1 python3 -I '$ROOT/tests/e2e/tiers_rpc.py' '$B' > '$T/tiers.out' 2>&1; diff '$ROOT/tests/e2e/tiers_rpc.expected' '$T/tiers.out' && echo rpc ok"
# a model without service-tier control: `/fast off` and bare `/fast` report unavailability (omp 276a3081be, 252b5d5875)
check "fast unavailable"   $'/fast off -> notice: The current model has no service-tier control for /fast to toggle.\n/fast off -> command_output: Fast mode is unavailable for the current model.\n/fast -> notice: The current model has no service-tier control for /fast to toggle.\n/fast -> command_output: Fast mode is unavailable for the current model.'  env OMC_NO_TITLE=1 python3 -I "$ROOT/tests/e2e/tiers_rpc.py" "$B" --model mock/mock-1 --no-session
# extended context: gpt-5.6 runs at its 272K standard-pricing window unless extendedContext is on
check "standard window"    "│ gpt-5.6                  │    272K │"  "${KENV[@]}" "$B" models openai
kcfg 'extendedContext: true\n'
check "extended window"    "│ gpt-5.6                  │    1.1M │"  "${KENV[@]}" "$B" models openai
# prompt-cache warming is gated on the catalog-declared refresh (omp 6bfa6424d0): anthropic on another base URL (a
# gateway) may not take the first-party pre-warm and has no replay, so its entry expires: no refresh in 5 idle seconds
# of a 12 s lifetime, and no cache-warm usage
kcfg 'modelRoles:\n  default: anthropic/claude-opus-4-6\n'
rm -rf "$T/kagent/sessions"
"${KENV[@]}" OMC_NO_TITLE=1 OMC_TEST_CACHE_WARMING_MARGIN_MS=1000 timeout 60 python3 -I "$ROOT/tests/parity/rpc_drive.py" "$B" "say hello" 5 >"$T/knobs-cw.out" 2>/dev/null </dev/null
check "cache warm gateway" "no refresh"  python3 -I -c '
import json, sys
rs = [json.loads(l)["body"] for l in open(sys.argv[1]) if "opus-4-6" in l]
rs = [b for b in rs if b.get("tools")]
evs = [json.loads(l) for l in open(sys.argv[2]) if l.strip()]
starts = [e for e in evs if e.get("type") == "cache_warming_start"]
small = [b for b in rs if b.get("max_tokens", 99) <= 1]
print("no refresh" if rs and not starts and not small else f"requests={len(rs)} starts={len(starts)} small={len(small)}")' "$T/knobs.jsonl" "$T/knobs-cw.out"
check "cache warm no usage" "none"  bash -c "grep -l cache-warm '$T'/kagent/sessions/*/*.jsonl 2>/dev/null || echo none"
kill $KPID 2>/dev/null
# stream watchdog (providers.streamFirstEventTimeoutSeconds) and providers.maxInFlightRequests slots
printf 'providers:\n  streamFirstEventTimeoutSeconds: 1\n  maxInFlightRequests:\n    mock: 1\nretry:\n  enabled: false\n' > "$T/agent/config.yml"
check "first-event timeout" "OpenAI completions stream timed out while waiting for the first event"  env OMC_CONFIG_DIR="$T/kroot" "$B" --model mock/mock-1 --no-session -p "slow:3:late"
# the cap is per process since omp 483bfd4899 (no lease files; test_providers_oai checks the slots)
check "in-flight no leases" "none"  bash -c "ls -d '$T'/kroot/run/provider-inflight 2>/dev/null || echo none"
rm -f "$T/agent/config.yml"
