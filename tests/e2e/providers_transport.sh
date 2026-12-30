# Sourced by tests/e2e/run.sh: credentials stored by provider logins drive the chat request (URL, bearer, headers).
# Logins run over stdin against mock_auth.py (OMC_AUTH_URL_REWRITE); chat requests hit mock_providers.py through
# OMC_PROVIDER_URL_REWRITE, whose request log shows the URL/headers omc built. Fake credentials only.
XPORT=$((PORT + 8)); XAPORT=$((PORT + 9))
MOCK_LOG="$T/prov.jsonl" python3 -I "$ROOT/tests/e2e/mock_providers.py" $XPORT & XPID=$!
python3 -I "$ROOT/tests/e2e/mock_auth.py" $XAPORT & XAPID=$!
for p in $XPORT $XAPORT; do for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$p) 2>/dev/null && break; sleep 0.1; done; done
XB="http://127.0.0.1:$XPORT"; XA="http://127.0.0.1:$XAPORT"
mkdir -p "$T/pagent"
XENV=(env -u CLOUDFLARE_ACCOUNT_ID -u CLOUDFLARE_GATEWAY_ID -u CLOUDFLARE_AI_GATEWAY_API_KEY -u SNOWFLAKE_PAT -u SNOWFLAKE_ACCOUNT
      -u COPILOT_GITHUB_TOKEN -u COPILOT_INTEGRATION_ID -u XIAOMI_API_KEY -u KILO_API_KEY
      OMC_CODING_AGENT_DIR="$T/pagent" OMC_NO_BROWSER=1 OMC_AUTH_POLL_SCALE_MS=20 OMC_NO_TITLE=1
      OMC_AUTH_URL_REWRITE="https://github.com=$XA/gh,https://api.github.com=$XA/ghapi,https://api.individual.githubcopilot.com=$XA/capi,https://api.kilo.ai=$XA/kilo,https://auth.meta.com=$XA/meta,https://api.meta.ai=$XA/metaapi,https://qwen-custom.example=$XA/qwen"
      OMC_PROVIDER_URL_REWRITE="https://gateway.ai.cloudflare.com=$XB/cf,https://api.meta.ai=$XB/meta,https://acme-prod.snowflakecomputing.com=$XB/sf,https://qwen-custom.example=$XB/qwen,https://token-plan-sgp.xiaomimimo.com=$XB/xmtp,https://api.kilo.ai=$XB/kilo,https://api.individual.githubcopilot.com=$XB/capi,https://copilot-api.ghe.example.com=$XB/deny/ghe")
XL=(python3 -I "$ROOT/tests/e2e/reqlog.py" "$T/prov.jsonl")
# Cloudflare AI Gateway: {token, accountId, gatewayId} -> account/gateway URL, cf-aig-authorization, namespace routes
check "cf gateway login"  "Logged in to Cloudflare AI Gateway"  bash -c "printf 'cf-tok\nacct1\ngw1\n' | ${XENV[*]} '$B' login cloudflare-ai-gateway"
check "cf anthropic route" "plain provider answer"  "${XENV[@]}" "$B" --model cloudflare-ai-gateway/anthropic/claude-sonnet-4.5 --no-session -p hi
check "cf anthropic wire"  "/cf/v1/acct1/gw1/anthropic/v1/messages Bearer cf-tok None None claude-sonnet-4-5" \
    "${XL[@]}" /cf/ 'x["path"], h.get("cf-aig-authorization"), h.get("authorization"), h.get("x-api-key"), b.get("model")' claude-sonnet-4-5
check "cf openai route"   "plain provider answer"  "${XENV[@]}" "$B" --model cloudflare-ai-gateway/openai/gpt-5.1 --no-session -p hi
check "cf openai wire"    "/cf/v1/acct1/gw1/openai/chat/completions Bearer cf-tok None gpt-5.1" \
    "${XL[@]}" /cf/ 'x["path"], h.get("cf-aig-authorization"), h.get("authorization"), b.get("model")' gpt-5.1
check "cf workers route"  "plain provider answer"  "${XENV[@]}" "$B" --model "cloudflare-ai-gateway/workers-ai/@cf/google/gemma-4-26b-a4b-it" --no-session -p hi
check "cf workers wire"   "/cf/v1/acct1/gw1/compat/chat/completions workers-ai/@cf/google/gemma-4-26b-a4b-it" "${XL[@]}" /cf/ 'x["path"], b.get("model")' gemma
check "cf no gateway"     "Cloudflare AI Gateway ID is required"  "${XENV[@]}" CLOUDFLARE_ACCOUNT_ID=acct9 "$B" --model cloudflare-ai-gateway/openai/gpt-5.1 --api-key plain-tok --no-session -p hi
# Muse Code: device login mints the key bundle; requests send the minted key + x-api-version
check "muse login"        "Logged in to Muse Code (Subscription)"  bash -c "${XENV[*]} '$B' login muse-code </dev/null"
check "muse chat"         "plain provider answer"  "${XENV[@]}" "$B" --model muse-code/muse-spark-1.3 --no-session -p hi
check "muse wire"         "/meta/v1/responses Bearer muse-key 1.0.0"  "${XL[@]}" /meta/ 'x["path"], h.get("authorization"), h.get("x-api-version")'
# Muse Code subscriptions declare tools under the `_` prefix (403 client_attestation_denied otherwise); returned calls run
# under their own name and history replays the wire name
check "muse tool names"   "_bash True"  "${XL[@]}" /meta/ 'next(t["name"] for t in b["tools"] if t["name"].endswith("bash")), all(t["name"].startswith("_") for t in b["tools"])'
check "muse tool call"    "plain provider answer"  "${XENV[@]}" "$B" --model muse-code/muse-spark-1.3 --no-session -p "bash:echo muse-e2e"
check "muse call replay"  "_bash"  "${XL[@]}" /meta/ 'next(i["name"] for i in b["input"] if i.get("type") == "function_call")'
check "muse call result"  "muse-e2e"  "${XL[@]}" /meta/ 'next(i["output"] for i in b["input"] if i.get("type") == "function_call_output")'
# Snowflake: structured OAuth key -> account URL replaces the placeholder origin
FAR=$(( $(date +%s) * 1000 + 3600000 ))
python3 -I -c 'import json,sys; p=sys.argv[1]; d=json.load(open(p)); d["snowflake"]={"type":"oauth","access":"sf-at","refresh":"sf-rt","expires":int(sys.argv[2]),"enterpriseUrl":"https://acme-prod.snowflakecomputing.com"}; json.dump(d,open(p,"w"))' "$T/pagent/auth.json" $FAR
check "snowflake chat"    "plain provider answer"  "${XENV[@]}" "$B" --model snowflake/claude-opus-4-6 --no-session -p hi
check "snowflake wire"    "/sf/api/v2/cortex/v1/messages Bearer sf-at"  "${XL[@]}" /sf/ 'x["path"], h.get("authorization")'
check "snowflake pat env" "Snowflake account is required"  "${XENV[@]}" SNOWFLAKE_PAT=pat-1 "$B" --model snowflake/claude-opus-4-6 --api-key " " --no-session -p hi
# QwenCloud Token Plan: custom region base URL rides in the JSON key
check "token plan login"  "Logged in to QwenCloud Token Plan"  bash -c "printf '3\nhttps://qwen-custom.example/compatible-mode/v1\nsk-tp-good\n\n' | ${XENV[*]} '$B' login alibaba-token-plan"
check "token plan chat"   "plain provider answer"  "${XENV[@]}" "$B" --model alibaba-token-plan/qwen3.7-max --no-session -p hi
check "token plan wire"   "/qwen/compatible-mode/v1/chat/completions Bearer sk-tp-good"  "${XL[@]}" /qwen/ 'x["path"], h.get("authorization")'
check "token plan bad"    "Invalid QwenCloud Token Plan credential"  "${XENV[@]}" "$B" --model alibaba-token-plan/qwen3.7-max --api-key not-a-key --no-session -p hi
# Xiaomi Token Plan keys use the regional cluster; Kilo device login bearer
printf '{"version":1,"credentials":[{"provider":"xiaomi","credential":{"type":"api_key","key":"tp-xm-key"}}]}' | "${XENV[@]}" "$B" auth import - >/dev/null 2>&1
check "xiaomi tp chat"    "plain provider answer"  "${XENV[@]}" "$B" --model xiaomi/mimo-v2-flash --no-session -p hi
check "xiaomi tp wire"    "/xmtp/v1/chat/completions Bearer tp-xm-key"  "${XL[@]}" /xmtp/ 'x["path"], h.get("authorization")'
# only the standard host is redirected: a proxy (even one with xiaomi in its path) keeps the key (omp dfa8b2f442)
mkdir -p "$T/pagent-xm" && cp "$T/pagent/auth.json" "$T/pagent-xm/" && printf 'providers:\n  xiaomi:\n    baseUrl: %s/xmproxy/xiaomi/v1\n' "$XB" > "$T/pagent-xm/models.yml"
check "xiaomi tp proxy"   "plain provider answer"  "${XENV[@]}" OMC_CODING_AGENT_DIR="$T/pagent-xm" "$B" --model xiaomi/mimo-v2-flash --no-session -p hi
check "xiaomi proxy wire" "/xmproxy/xiaomi/v1/chat/completions Bearer tp-xm-key"  "${XL[@]}" /xmproxy/ 'x["path"], h.get("authorization")'
check "kilo login"        "Logged in to Kilo Gateway"  bash -c "${XENV[*]} '$B' login kilo </dev/null"
check "kilo chat"         "plain provider answer"  "${XENV[@]}" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p hi
check "kilo wire"         "/kilo/api/gateway/chat/completions Bearer kilo-tok"  "${XL[@]}" /kilo/ 'x["path"], h.get("authorization")'
# GitHub Copilot: discovered plan endpoint, identity headers, initiator per turn, enterprise CLI identity + fallback
check "copilot login"     "Logged in to GitHub Copilot"  bash -c "printf '\n' | ${XENV[*]} '$B' login github-copilot"
check "copilot claude"    "Tool said: cp-e2e"  "${XENV[@]}" "$B" --model github-copilot/claude-haiku-4.5 --no-session -p "bash:echo cp-e2e"
check "copilot user turn" "/capi/v1/messages Bearer gho_test copilot-chat user conversation-user None None" \
    bash -c "python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; x=[x for x in r if \"/capi/\" in x[\"path\"]][-2]; h=x[\"headers\"]; print(x[\"path\"], h.get(\"authorization\"), h.get(\"copilot-integration-id\"), h.get(\"x-initiator\"), h.get(\"x-interaction-type\"), h.get(\"x-api-key\"), h.get(\"anthropic-beta\"))' '$T/prov.jsonl'"
check "copilot agent turn" "agent conversation-agent copilot/1.0.82 2026-08-01"  "${XL[@]}" /capi/ 'h.get("x-initiator"), h.get("x-interaction-type"), h.get("user-agent"), h.get("x-github-api-version")'
check "copilot openai"    "plain provider answer"  "${XENV[@]}" "$B" --model github-copilot/gemini-2.5-pro --no-session -p hi
check "copilot openai wire" "/capi/chat/completions Bearer gho_test copilot-chat user"  "${XL[@]}" /capi/ 'x["path"], h.get("authorization"), h.get("copilot-integration-id"), h.get("x-initiator")'
check "copilot pinned id" "copilot-vscode"  bash -c "${XENV[*]} COPILOT_INTEGRATION_ID=copilot-vscode '$B' --model github-copilot/gemini-2.5-pro --no-session -p hi >/dev/null; python3 -I -c 'import json,sys; print([json.loads(l) for l in open(sys.argv[1])][-1][\"headers\"].get(\"copilot-integration-id\"))' '$T/prov.jsonl'"
check "copilot fallback"  "plain provider answer"  "${XENV[@]}" OMC_PROVIDER_URL_REWRITE="https://api.individual.githubcopilot.com=$XB/deny/capi" "$B" --model github-copilot/gemini-2.5-pro --no-session -p hi
check "copilot fallback wire" "copilot-chat copilot-developer-cli"  bash -c "python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])][-2:]; print(*[x[\"headers\"].get(\"copilot-integration-id\") for x in r])' '$T/prov.jsonl'"
python3 -I -c 'import json,sys; p=sys.argv[1]; d=json.load(open(p)); d["github-copilot"]["enterpriseUrl"]="ghe.example.com"; d["github-copilot"].pop("apiEndpoint",None); json.dump(d,open(p,"w"))' "$T/pagent/auth.json"
check "copilot enterprise" "plain provider answer"  "${XENV[@]}" "$B" --model github-copilot/gemini-2.5-pro --no-session -p hi
check "copilot ent wire"  "/deny/ghe/chat/completions copilot-developer-cli"  "${XL[@]}" /deny/ghe 'x["path"], h.get("copilot-integration-id")'
check "copilot denied"    "GitHub Copilot access denied (HTTP 403)"  "${XENV[@]}" COPILOT_INTEGRATION_ID=copilot-chat "$B" --model github-copilot/gemini-2.5-pro --no-session -p hi
# native judgment APIs as the judge role: TypeSafe System One (env key) and Workers AI Clef ({token, accountId} login)
JQ='call:eval:{"language":"py","code":"r = await judge({\"text\": \"ok\"}, {\"b\": {\"type\": \"bool\", \"instructions\": \"fine?\"}})\nprint(\"verdict\", r[\"b\"])"}'
printf 'modelRoles:\n  judge: typesafe/jev-latest\n' > "$T/pagent/config.yml"
check "typesafe judge"  "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" TYPESAFE_API_KEY=ts-key OMC_PROVIDER_URL_REWRITE="https://api.typesafe.ai=$XB/ts,https://api.kilo.ai=$XB/kilo" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p "$JQ"
check "typesafe wire"   "/ts/v1/systemone Bearer ts-key jev-latest {'b': {'type': 'noul', 'instructions': 'fine?'}}"  "${XL[@]}" /ts/ 'x["path"], h.get("authorization"), b.get("model"), b.get("questions")'
# OpenRouter Decisions: compat.openRouterRouting becomes `provider`, compat.extraBody overlays the body
mkdir -p "$T/ordagent"
printf 'providers:\n  ord:\n    baseUrl: %s/ord\n    apiKey: ord-key\n    api: openrouter-decisions\n    models:\n      - id: jev\n        name: Jev\n        compat:\n          openRouterRouting:\n            order: [cerebras]\n          extraBody:\n            zdr: true\n  mock:\n    baseUrl: %s/ord\n    apiKey: ord-key\n    api: openai-completions\n    models:\n      - id: c\n        name: C\n' "$XB" "$XB" > "$T/ordagent/models.yml"
printf 'modelRoles:\n  judge: ord/jev\n' > "$T/ordagent/config.yml"
check "decisions judge" "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" OMC_CODING_AGENT_DIR="$T/ordagent" "$B" --model mock/c --no-session -p "$JQ"
check "decisions wire"  "/ord/decisions Bearer ord-key {'order': ['cerebras']} True jev"  "${XL[@]}" /ord/decisions 'x["path"], h.get("authorization"), b.get("provider"), b.get("zdr"), b.get("model")'
# a question id outside [A-Za-z0-9_-]{1,64} travels under its position and comes back under its own id (omp 2aa9bec994)
PQ='call:eval:{"language":"py","code":"r = await judge({\"text\": \"ok\"}, {\"a/b\": {\"type\": \"bool\", \"instructions\": \"fine?\"}})\nprint(\"verdict\", r[\"a/b\"])"}'
check "decisions portable" "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" OMC_CODING_AGENT_DIR="$T/ordagent" "$B" --model mock/c --no-session -p "$PQ"
check "decisions portable wire" "/ord/decisions ['q0']"  "${XL[@]}" /ord/decisions 'x["path"], list(b.get("questions"))'
check "workers login"   "Logged in to Cloudflare Workers AI"  bash -c "printf 'wa-tok\nacct7\n' | ${XENV[*]} '$B' login cloudflare-workers-ai"
printf 'modelRoles:\n  judge: cloudflare-workers-ai/@cf/cloudflare/clef\n' > "$T/pagent/config.yml"
check "workers judge"   "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" OMC_PROVIDER_URL_REWRITE="https://api.cloudflare.com=$XB/cfapi,https://api.kilo.ai=$XB/kilo" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p "$JQ"
check "workers wire"    "/cfapi/client/v4/accounts/acct7/ai/run/@cf/cloudflare/clef Bearer wa-tok clef"  "${XL[@]}" /cfapi/ 'x["path"], h.get("authorization"), b.get("model")'
# a proxy baseUrl without `<account>` needs no account id and may answer unwrapped (omp 6c37390c77, bd1b08be0a)
mkdir -p "$T/wproxy"
printf 'providers:\n  cloudflare-workers-ai:\n    baseUrl: %s/wproxy/workers-ai/run\n    apiKey: wp-key\n  mock:\n    baseUrl: %s/wpm\n    apiKey: wpm-key\n    api: openai-completions\n    models:\n      - id: c\n        name: C\n' "$XB" "$XB" > "$T/wproxy/models.yml"
printf 'modelRoles:\n  judge: cloudflare-workers-ai/@cf/cloudflare/clef\n' > "$T/wproxy/config.yml"
check "workers proxy"   "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" OMC_CODING_AGENT_DIR="$T/wproxy" "$B" --model mock/c --no-session -p "$JQ"
check "workers proxy wire" "/wproxy/workers-ai/run/@cf/cloudflare/clef Bearer wp-key"  "${XL[@]}" /wproxy/ 'x["path"], h.get("authorization")'
# Liquid AI d1 (decisions/v1/systemone), Nace Drex (v1/systemone, media data URLs in text described) and Gemini
# Decisions (positional q<i> questions, x-goog-api-key) (omp 88201f3057, bd06875649, d2fee621ea, 1bd5c0c2b6)
printf 'modelRoles:\n  judge: liquid/d1.1\n' > "$T/pagent/config.yml"
check "liquid judge"    "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" LIQUID_API_KEY=lq-key OMC_PROVIDER_URL_REWRITE="https://api.liquid.ai=$XB/liquid,https://api.kilo.ai=$XB/kilo" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p "$JQ"
check "liquid wire"     "/liquid/decisions/v1/systemone Bearer lq-key d1.1"  "${XL[@]}" /liquid/ 'x["path"], h.get("authorization"), b.get("model")'
NQ='call:eval:{"language":"py","code":"r = await judge({\"text\": \"see data:image/png;base64,iVBOR==\"}, {\"b\": {\"type\": \"bool\", \"instructions\": \"fine?\"}})\nprint(\"verdict\", r[\"b\"])"}'
printf 'modelRoles:\n  judge: nace/drex-max-v1.1\n' > "$T/pagent/config.yml"
check "drex judge"      "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" NACE_API_KEY=nc-key OMC_PROVIDER_URL_REWRITE="https://console.nace.ai=$XB/nace,https://api.kilo.ai=$XB/kilo" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p "$NQ"
check "drex wire"       "/nace/v1/systemone Bearer nc-key {'text': 'see [image/png base64 data URL]'}"  "${XL[@]}" /nace/ 'x["path"], h.get("authorization"), b.get("state")'
# SubQ Snap (omp 17eb4f46fb): System One body beside the chat endpoint's /v1, images as {mediaType, base64}
printf 'modelRoles:\n  judge: subq/subq-snap-latest\n' > "$T/pagent/config.yml"
check "subq judge"      "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" SUBQ_API_KEY=sq-key OMC_PROVIDER_URL_REWRITE="https://api.subq.ai=$XB/subq,https://api.kilo.ai=$XB/kilo" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p "$JQ"
check "subq wire"       "/subq/v1/systemone Bearer sq-key subq-snap-latest"  "${XL[@]}" /subq/ 'x["path"], h.get("authorization"), b.get("model")'
# Ollama decision models (omp 0c1189b81f): System One at the server root's /v1
printf 'modelRoles:\n  judge: ollama-cloud/clef:27b\n' > "$T/pagent/config.yml"
check "ollama judge"    "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" OLLAMA_CLOUD_API_KEY=oc-key OMC_PROVIDER_URL_REWRITE="https://ollama.com=$XB/ocloud,https://api.kilo.ai=$XB/kilo" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p "$JQ"
check "ollama wire"     "/ocloud/v1/systemone Bearer oc-key clef:27b"  "${XL[@]}" /ocloud/ 'x["path"], h.get("authorization"), b.get("model")'
printf 'modelRoles:\n  judge: google/gemini-decision-1\n' > "$T/pagent/config.yml"
check "gemini decision judge" "verdict {'type': 'bool', 'bool': 0.9}"  "${XENV[@]}" GEMINI_API_KEY=gm-key OMC_PROVIDER_URL_REWRITE="https://generativelanguage.googleapis.com=$XB/gdec,https://api.kilo.ai=$XB/kilo" "$B" --model "kilo/~anthropic/claude-sonnet-latest" --no-session -p "$JQ"
check "gemini decision wire" "/gdec/v1beta/decisions gm-key None ['q0']"  "${XL[@]}" /gdec/ 'x["path"], h.get("x-goog-api-key"), h.get("authorization"), list(b.get("questions"))'
rm -f "$T/pagent/config.yml"
# externalThinking (WP-27): the private think scratchpad is forced on the turn's first request with reasoning off
mkdir -p "$T/thagent"
printf 'providers:\n  thk:\n    baseUrl: %s/think\n    apiKey: TK\n    api: anthropic-messages\n    models:\n      - id: thk-1\n        contextWindow: 100000\n        maxTokens: 4096\n  thr:\n    baseUrl: %s/thinkr\n    apiKey: TK\n    api: openai-responses\n    models:\n      - id: thr-1\n        contextWindow: 100000\n        maxTokens: 4096\n' "$XB" "$XB" > "$T/thagent/models.yml"
printf 'externalThinking: true\n' > "$T/thagent/config.yml"
check "think forced"    "Tool said: ------"  env OMC_CODING_AGENT_DIR="$T/thagent" TK=x OMC_NO_TITLE=1 "$B" --model thk/thk-1 --no-session -p hi
# a custom anthropic-messages endpoint gets omp's cloaked request shape (resolveCustomModelIsOAuth): prefixed tool names
check "think wire"      "{'type': 'tool', 'name': '_think'} None private scratchpad; not shown to user"  "${XL[@]}" /think/ 'b.get("tool_choice"), b.get("thinking"), [t for t in b["tools"] if t["name"] == "_think"][0]["description"]' '"tool_choice"'
check "think continue"  "None ------"  "${XL[@]}" /think/ 'b.get("tool_choice"), b["messages"][-1]["content"][0]["content"]'
check "think responses" "{'effort': 'none'} {'type': 'function', 'name': 'think'}"  bash -c "env OMC_CODING_AGENT_DIR='$T/thagent' TK=x OMC_NO_TITLE=1 '$B' --model thr/thr-1 --no-session -p hi >/dev/null; ${XL[*]} /thinkr/ 'b.get(\"reasoning\"), b.get(\"tool_choice\")'"
mkdir -p "$T/thagent2" && cp "$T/agent/models.yml" "$T/thagent2/" && cp "$T/thagent/config.yml" "$T/thagent2/"
check "think off"       "False"  bash -c "env OMC_CODING_AGENT_DIR='$T/thagent2' '$B' --model mock/mock-1 --no-session -p hi >/dev/null 2>&1; python3 -I -c 'import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; r=[x for x in r if x.get(\"tools\")]; print(any(t[\"function\"][\"name\"]==\"think\" for t in r[-1][\"tools\"]))' '$T/req.jsonl'"
# eval's `media.image` (omp f28e4e371a): the image role over xAI (openai-images) and an OpenAI hosted Responses carrier
mkdir -p "$T/igagent" && cp "$T/agent/models.yml" "$T/igagent/"
printf '  xai:\n    baseUrl: %s/img/v1\n    apiKey: XK\n  openai:\n    baseUrl: %s/imgo/v1\n    apiKey: XK\n' "$XB" "$XB" >> "$T/igagent/models.yml"
printf 'modelRoles:\n  image: xai/grok-imagine-image\n' > "$T/igagent/config.yml"
cp "$ROOT/assets/image.png" "$T/work/ref.png"
IG() { python3 -I -c 'import json,sys; print("call:eval:"+json.dumps({"language":"py","code":sys.argv[1]}))' "$1"; }
IGRUN=(env XK=x TMPDIR="$T")
check "media gen"       "Tool said: Provider: xai"  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --model mock/mock-1 --no-session -p "$(IG 'await media.image.gen("a red cube.", aspect_ratio="3 x 2")')"
check "media gen wire"  "/img/v1/images/generations grok-imagine-image a red cube. 3:2 1k b64_json 1"  "${XL[@]}" /img/ 'x["path"], b.get("model"), b.get("prompt"), b.get("aspect_ratio"), b.get("resolution"), b.get("response_format"), b.get("n")'
# the result names the files it wrote; an output file keeps its name and takes the format its extension asks for; what the
# role models cannot do is dropped and reported
check "media result"    "red/cube.webp image/webp images[0] True xai ['ignored seed: not supported by role-based image models', 'ignored bogus: unknown option'] silent" "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --model mock/mock-1 --no-session -p "$(IG 'import os
r = await media.image.gen("a red cube", output_path="red/cube.webp", seed=4, bogus=1, silent=True)
f = r["files"][0]
print(os.path.relpath(f["path"]), f["contentType"], f["field"], os.path.getsize(f["path"]) == f["size"] and f["width"] > 0, r["provider"], sorted(r["adjustments"], reverse=True), "silent")')"
check "media edit"      "red/cube-blue.png /img/v1/images/edits"  bash -c "env XK=x TMPDIR='$T' OMC_CODING_AGENT_DIR='$T/igagent' '$B' --model mock/mock-1 --no-session -p \"\$1\" </dev/null | grep -o 'red/cube-blue.png' | head -1 | tr '\n' ' '; ${XL[*]} /img/ 'x[\"path\"], len(b.get(\"images\"))'" _ "$(IG 'from pathlib import Path
await media.image.edit([Path("ref.png"), {"path": "ref.png"}], "make it blue", output_path="red/cube-blue.png")')"
check "media errors"    "media.image.gen requires a non-empty prompt. | media.image.edit requires an input image. | Image file not found: nope.png | media.image.gen takes prompt and an optional options object. | media.image.gen: prompt supplied twice."  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --model mock/mock-1 --no-session -p "$(IG 'out = []
for a, k in ((media.image.gen, dict()), (media.image.edit, dict(prompt="x")), (media.image.edit, dict(images="nope.png", prompt="x"))):
    try: await a(**k)
    except RuntimeError as e: out.append(str(e))
for args, k in ((("a", "b"), {}), (("a",), {"prompt": "b"})):
    try: await media.image.gen(*args, **k)
    except RuntimeError as e: out.append(str(e))
print(" | ".join(out))')"
# offered in the eval description and as help topics only while an image model can run and media.enabled is on
MEDIAD='import json,sys; r=[json.loads(l) for l in open(sys.argv[1])]; d=[t["function"]["description"] for t in [x for x in r if x.get("tools")][-1]["tools"] if t["function"]["name"]=="eval"][0]; print("listed" if "- `media`: Generate and edit images. \u2192 help://eval/media" in d else "absent")'
"${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --model mock/mock-1 --no-session -p 'say:x' </dev/null >/dev/null 2>&1
check "media listed"    "listed"  python3 -I -c "$MEDIAD" "$T/req.jsonl"
check "media help"      "media.image.edit(images, prompt, **options)"  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --model mock/mock-1 --no-session -p 'read:help://eval/media.image'
mkdir -p "$T/igagent2" && cp "$T/igagent/models.yml" "$T/igagent2/" && printf 'modelRoles:\n  image: xai/grok-imagine-image\nmedia:\n  enabled: false\n' > "$T/igagent2/config.yml"
"${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent2" "$B" --model mock/mock-1 --no-session -p 'say:x' </dev/null >/dev/null 2>&1
check "media off"       "absent"  python3 -I -c "$MEDIAD" "$T/req.jsonl"
check "media off cell"  "NameError: name 'media' is not defined"  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent2" "$B" --model mock/mock-1 --no-session -p "$(IG 'media.image')"
# approval: a `write` call of its own, under tools.approval.media
mkdir -p "$T/igagent4" && cp "$T/igagent/models.yml" "$T/igagent4/" && printf 'modelRoles:\n  image: xai/grok-imagine-image\ntools:\n  approval:\n    media: prompt\n' > "$T/igagent4/config.yml"
check "media approval"  'Eval prelude "media" requires approval but no interactive UI is available.'  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent4" "$B" --model mock/mock-1 --no-session -p "$(IG 'await media.image.gen("x")')"
printf 'modelRoles:\n  image: xai/grok-imagine-image\ntools:\n  approval:\n    media: deny\n' > "$T/igagent4/config.yml"
check "media denied"    'Tool "media" is blocked by user policy.'  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent4" "$B" --model mock/mock-1 --no-session -p "$(IG 'await media.image.gen("x")')"
# models.offline: only the session's own provider may be asked, so an image model elsewhere is no `media`
check "media offline"   "NameError: name 'media' is not defined"  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --offline --model mock/mock-1 --no-session -p "$(IG 'media.image')"
# openai-images merges compat.extraBody into the body (SenseNova's watermark: false, omp d820e9f73b)
mkdir -p "$T/igagent5" && cp "$T/agent/models.yml" "$T/igagent5/"
printf '  sen:\n    baseUrl: %s/sen/v1\n    apiKey: XK\n    api: openai-images\n    models:\n      - id: sen-img\n        compat:\n          extraBody:\n            watermark: false\n' "$XB" >> "$T/igagent5/models.yml"
printf 'modelRoles:\n  image: sen/sen-img\n' > "$T/igagent5/config.yml"
check "media extraBody" "Tool said: Provider: sen"  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent5" "$B" --model mock/mock-1 --no-session -p "$(IG 'await media.image.gen("a red cube", count=2)')"
check "media extraBody wire" "/sen/v1/images/generations sen-img False 2"  "${XL[@]}" /sen/ 'x["path"], b.get("model"), b.get("watermark"), b.get("n")'
# an exhausted chain names each provider failure, whitespace collapsed and its period dropped (omp a874c10430, f597096732)
mkdir -p "$T/igagent3" && cp "$T/agent/models.yml" "$T/igagent3/" && cp "$T/igagent/config.yml" "$T/igagent3/"
printf '  xai:\n    baseUrl: %s/img/v1\n    apiKey: XK\n' "$XB" >> "$T/igagent3/models.yml"
check "media fail"      "Image generation exhausted the resolved image chain: xai/grok-imagine-image. Failures: "  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent3" "$B" --model mock/mock-1 --no-session -p "$(IG 'await media.image.gen("fail now")')"
printf 'modelRoles:\n  image: openai/gpt-image-2\n' > "$T/igagent/config.yml"
check "media hosted"    "Model: gpt-image-2-2026 (catalog entry openai/gpt-image-2)"  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --model mock/mock-1 --no-session -p "$(IG 'await media.image.gen("a red cube")')"
check "media hosted wire" "/imgo/v1/responses gpt-5-nano {'type': 'image_generation'}"  "${XL[@]}" /imgo/ 'x["path"], b.get("model"), b.get("tool_choice")'
# the Codex carrier streams, takes the shape in the prompt and names the account
printf '  openai-codex:\n    baseUrl: %s/imgc/backend-api\n    apiKey: h.eyJodHRwczovL2FwaS5vcGVuYWkuY29tL2F1dGgiOnsiY2hhdGdwdF9hY2NvdW50X2lkIjoiYWNjdC0xIn19.s\n' "$XB" >> "$T/igagent/models.yml"
printf 'modelRoles:\n  image: openai-codex/gpt-image-2\n' > "$T/igagent/config.yml"
check "media codex"     "Model: gpt-image-codex (catalog entry openai-codex/gpt-image-2)"  "${IGRUN[@]}" OMC_CODING_AGENT_DIR="$T/igagent" "$B" --model mock/mock-1 --no-session -p "$(IG 'await media.image.gen("a red cube", aspect_ratio="16:9")')"
check "media codex wire" "/imgc/backend-api/codex/responses acct-1 True 'a red cube.\n\nOutput format: landscape image, 16:9 aspect ratio.'"  "${XL[@]}" /imgc/ 'x["path"], h.get("chatgpt-account-id"), b["stream"], repr(b["input"][0]["content"][0]["text"])'
kill $XPID $XAPID 2>/dev/null
