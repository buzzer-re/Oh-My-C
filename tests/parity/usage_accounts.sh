#!/usr/bin/env bash
# usage_accounts.sh <agent dir> <work dir>   for tsp_diff.sh: logged-in accounts of several providers, whose quotas tests/e2e/mock_usage.py
# answers but for one, and a history of requests. The mock goes with the run: it carries the run's directory in its environment. omc keeps one
# account of a provider; what several look like is in tests/test_usage.c.
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/../.." && pwd) agent=$1 home=$(dirname "$1")/home
export TZ=UTC PI_CODING_AGENT_DIR=$agent OMC_CODING_AGENT_DIR=$agent HOME=$home
for _ in 1 2 3 4 5 6 7 8; do
    port=$((20000 + RANDOM % 10000))
    (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && continue
    python3 -I "$ROOT/tests/e2e/mock_usage.py" $port </dev/null >/dev/null 2>&1 & mock=$!
    for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && break; sleep 0.1; done
    (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && break
done
cat >> "$agent/models.yml" <<YML
  anthropic:
    baseUrl: http://127.0.0.1:$port/v1
  zai:
    baseUrl: http://127.0.0.1:$port/api/coding/paas/v4
  venice:
    baseUrl: http://127.0.0.1:$port/nowhere
YML
python3 -I - "$agent" <<'PY'
import json, os, sys, time, datetime
agent, now = sys.argv[1], time.time()
oauth = lambda name, **more: {"provider": "anthropic", "credential": dict({"type": "oauth", "access": "sk-ant-oat01-" + name, "refresh": "sk-ant-ort01-" + name,
                                                                           "expires": int((now + 86400) * 1000)}, **more)}
creds = [oauth("work", accountId="acct-1", email="ada@example.com", orgId="org-1", orgName="Analytical Engines"),
         {"provider": "zai", "credential": {"type": "api_key", "key": "zai-mock-key"}},
         {"provider": "venice", "credential": {"type": "api_key", "key": "venice-mock-key"}}]
json.dump({"version": 1, "credentials": creds}, open(os.path.join(agent, "creds.json"), "w"))
d = os.path.join(agent, "sessions", "-history-")
os.makedirs(d)
noon = datetime.datetime.now().replace(hour=12, minute=0, second=0, microsecond=0)
with open(os.path.join(d, "2026-01-01T00-00-00-000Z_0190a0a0-0000-7000-8000-000000000001.jsonl"), "w") as f:
    say = lambda o: f.write(json.dumps(o) + "\n")
    say({"type": "session", "version": 3, "id": "0190a0a0-0000-7000-8000-000000000001", "timestamp": "2026-01-01T00:00:00.000Z", "cwd": "/history"})
    parent = None
    for i, (back, cost) in enumerate([(200, 1.5), (45, 12.25), (12, 240.0), (11, 3.0), (11, 4.5), (10, 0.75), (3, 60.0), (1, 9.0)]):
        at = noon - datetime.timedelta(days=back) + datetime.timedelta(seconds=i)
        iso = at.astimezone(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.000Z")
        say({"type": "message", "id": "h%07d" % i, "parentId": parent, "timestamp": iso, "message": {
            "role": "assistant", "api": "anthropic-messages", "provider": "anthropic", "model": "claude-sonnet-4-5", "stopReason": "stop",
            "timestamp": int(at.timestamp() * 1000), "content": [{"type": "text", "text": "ok"}],
            "usage": {"input": 100, "output": 50, "cacheRead": 0, "cacheWrite": 0, "totalTokens": 150,
                      "cost": {"input": cost / 2, "output": cost / 2, "cacheRead": 0, "cacheWrite": 0, "total": cost}}}})
        parent = "h%07d" % i
PY
case $(basename "$(dirname "$agent")") in omc) app=${OMC_BIN:-$ROOT/build/omc} ;; *) app=${OMP_BIN:-omp} ;; esac
env -u ANTHROPIC_API_KEY -u ZAI_API_KEY timeout 60 "$app" auth import "$agent/creds.json" </dev/null >/dev/null 2>&1
