#!/usr/bin/env python3
"""ACP e2e: a `propose` tool command waiting on the user's plan verdict holds the bash call's auto-background wait and
pauses its deadline (omp 5eaae4803a, 83922ad416). The client answers the approval form after 4 s; the call has a 2 s
deadline and a 1 s auto-background threshold, so without the hold it would be backgrounded or killed.
Usage: acp_propose_wait.py <omc>   (cwd: a work dir; the agent dir's config.yml sets the threshold)"""
import json, os, select, subprocess, sys, time

p = subprocess.Popen([sys.argv[1], "acp", "--model", "mock/mock-1"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL)
buf, nid, frames = b"", 0, []


def send(o):
    p.stdin.write((json.dumps({"jsonrpc": "2.0", **o}) + "\n").encode())
    p.stdin.flush()


def read(timeout):
    global buf
    while b"\n" not in buf:
        r, _, _ = select.select([p.stdout], [], [], timeout)
        if not r:
            return None
        chunk = os.read(p.stdout.fileno(), 65536)
        if not chunk:
            return None
        buf += chunk
    line, _, buf = buf.partition(b"\n")
    return json.loads(line)


def call(method, params):
    global nid
    nid += 1
    rid = nid
    send({"id": rid, "method": method, "params": params})
    start = len(frames)
    while True:
        m = read(60)
        if m is None:
            return None, frames[start:]
        frames.append(m)
        if "method" in m and "id" in m:
            res = {}
            if m["method"] == "elicitation/create":
                time.sleep(4)  # the user takes a while to decide
                enum = m["params"]["requestedSchema"]["properties"]["value"]["enum"]
                res = {"action": "accept", "content": {"value": enum[0]}}
            elif m["method"] == "session/request_permission":
                res = {"outcome": {"outcome": "selected", "optionId": "allow_once"}}
            send({"id": m["id"], "result": res})
        elif m.get("id") == rid and "method" not in m:
            return m, frames[start:]


def texts(fr):
    out = []
    for f in fr:
        u = (f.get("params") or {}).get("update") or {}
        for c in u.get("content", []) if isinstance(u.get("content"), list) else []:
            if c.get("type") == "content" and c["content"].get("type") == "text":
                out.append(c["content"]["text"])
    return "\n".join(out)


call("initialize", {"protocolVersion": 1, "clientCapabilities": {"elicitation": {"form": {}}}})
r, _ = call("session/new", {"cwd": os.getcwd(), "mcpServers": []})
sid = r["result"]["sessionId"]
call("session/set_config_option", {"sessionId": sid, "configId": "mode", "value": "plan"})
plan = "call:write:" + json.dumps({"path": "local://retry-plan.md", "content": "# Retry plan\n\n## Steps\n\n1. Add retry.\n"})
call("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": plan}]})
t0 = time.time()
cmd = "call:bash:" + json.dumps({"command": "propose retry && echo after-verdict", "timeout": 2})
r, fr = call("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": cmd}]})
took = time.time() - t0
t = texts(fr)
ok = "Plan approved" in t and "after-verdict" in t and "backgrounded" not in t and "timed out" not in t and took >= 4
print("propose wait ok" if ok else "propose wait FAIL (%.1fs): %s" % (took, t[-600:]))
p.stdin.close()
p.wait(timeout=20)
