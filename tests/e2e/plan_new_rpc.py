#!/usr/bin/env python3
"""A `/new` boundary ends plan mode (omp #reconcileModeFromSession -> #clearTransientModeState): an RPC session
started with omc's --plan-mode sends the hidden plan-mode-context rules with its prompts until new_session, and none
after it.
Usage: plan_new_rpc.py <omc> <mock request log>. Prints "plan new ok" or the failed checks."""
import json, subprocess, sys

p = subprocess.Popen([sys.argv[1], "--model", "mock/mock-1", "--mode", "rpc", "--no-session", "--plan-mode"],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
log = sys.argv[2]


def call(o, until=None):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()
    for line in p.stdout:
        m = json.loads(line)
        if until is None and m.get("type") == "response" and m.get("id") == o["id"]:
            return m
        if until is not None and m.get("type") == until and m.get("id") == o["id"]:
            return m


def last_request_has_rules():
    rs = [json.loads(l) for l in open(log)]
    rs = [r for r in rs if r.get("tools")]
    return bool(rs) and any("Plan mode active." in json.dumps(m) for m in rs[-1]["messages"][1:])


fails = []
open(log, "w").close()
call({"id": "p1", "type": "prompt", "message": "say:before"}, "prompt_result")
if not last_request_has_rules(): fails.append("plan rules missing before new_session")
call({"id": "n", "type": "new_session"})
call({"id": "p2", "type": "prompt", "message": "say:after"}, "prompt_result")
if last_request_has_rules(): fails.append("plan rules kept after new_session")
p.stdin.close()
p.wait(timeout=10)
print("plan new ok" if not fails else "\n".join(fails))
