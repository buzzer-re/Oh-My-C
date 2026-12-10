#!/usr/bin/env python3
"""ACP forwards automatic retries as `_omp/retry/start` / `_omp/retry/end` extension notifications (omp 2530993d44).
usage: acp_retry.py <omc> <agent dir>; a request that always fails with HTTP 500, one retry allowed: prints "acp retry ok"."""
import json, os, shutil, subprocess, sys

omc, agent = sys.argv[1], sys.argv[2]
os.makedirs(agent, exist_ok=True)
shutil.copy(os.path.join(os.path.dirname(agent), "agent", "models.yml"), os.path.join(agent, "models.yml"))
with open(os.path.join(agent, "config.yml"), "w") as f:
    f.write("retry:\n  maxRetries: 1\n  baseDelayMs: 10\n")
env = dict(os.environ, OMC_CODING_AGENT_DIR=agent)
p = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "acp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL, text=True, env=env)
seen = []
next_id = 0


def call(method, params):
    global next_id
    next_id += 1
    rid = next_id
    p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": rid, "method": method, "params": params}) + "\n")
    p.stdin.flush()
    while True:
        line = p.stdout.readline()
        if not line:
            sys.exit("EOF")
        m = json.loads(line)
        if str(m.get("method", "")).startswith("_omp/retry/"):
            seen.append(m)
            continue
        if m.get("id") == rid and "method" not in m:
            return m.get("result")


call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
sid = call("session/new", {"cwd": os.getcwd(), "mcpServers": []})["sessionId"]
call("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "fail:500:upstream exploded"}]})
p.kill()
methods = [m["method"] for m in seen]
if methods != ["_omp/retry/start", "_omp/retry/end"]:
    sys.exit("FAIL methods " + json.dumps(seen))
start, end = seen[0]["params"], seen[1]["params"]
if sorted(start) != ["attempt", "delayMs", "errorMessage", "maxAttempts", "sessionId"] or start["sessionId"] != sid:
    sys.exit("FAIL start " + json.dumps(start))
if start["attempt"] != 1 or start["maxAttempts"] != 1 or "upstream exploded" not in start["errorMessage"]:
    sys.exit("FAIL start values " + json.dumps(start))
if end.get("success") is not False or end.get("sessionId") != sid or "upstream exploded" not in end.get("finalError", ""):
    sys.exit("FAIL end " + json.dumps(end))
print("acp retry ok")
