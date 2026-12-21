#!/usr/bin/env python3
"""Plan mode switched and approved over RPC (omp rpc-plan.ts): `/plan on|off|<task>`, get_state.planModeEnabled, the
plan approval select (approval, planFilePath, `Approve and execute` / `Refine plan`), a refined plan keeping plan mode
on, an approved one leaving it, and a new session starting outside plan mode.
Usage: plan_host_rpc.py <omc> [extra omc args...]. Prints one line per step."""
import json, subprocess, sys

PLAN = "# Retry plan\n\n## Steps\n\n1. Add retry.\n"
p = subprocess.Popen([sys.argv[1], "--model", "mock/mock-1", "--mode", "rpc", *sys.argv[2:]], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)


def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()


def state():
    send({"id": "s", "type": "get_state"})
    for line in p.stdout:
        m = json.loads(line)
        if m.get("type") == "response" and m.get("id") == "s":
            return m["data"]


def prompt(i, msg, answer=None):
    """Runs a prompt to its end; answers a plan approval with `answer`. Returns command outputs, tool results, the
    approval request."""
    send({"id": i, "type": "prompt", "message": msg})
    outs, tools, req = [], [], None
    builtin = msg.startswith("/")  # a builtin parked behind the previous run is acknowledged before its output
    answered = False
    for line in p.stdout:
        m = json.loads(line)
        t = m.get("type")
        if t == "command_output":
            outs.append(m.get("text") or m.get("output"))
        elif t == "extension_ui_request" and m.get("method") == "select":
            req = m
            send({"type": "extension_ui_response", "id": m["id"], "value": answer} if answer else
                 {"type": "extension_ui_response", "id": m["id"], "cancelled": True})
        elif t == "tool_execution_end":
            r = m.get("result") or {}
            tools.append(" ".join(b.get("text", "") for b in r.get("content", []) if b.get("type") == "text"))
        elif builtin and t == "response" and m.get("id") == i:
            answered = True
        if builtin and answered and outs:
            return outs, tools, req
        if t == "prompt_result" and m.get("id") == i:
            return outs, tools, req


print("state", state().get("planModeEnabled"))
print("on", prompt("1", "/plan on")[0], state().get("planModeEnabled"))
print("on again", prompt("2", "/plan on")[0], state().get("planModeEnabled"))
prompt("3", "call:write:" + json.dumps({"path": "local://retry-plan.md", "content": PLAN}))
_, tools, req = prompt("4", "bash:propose retry", "Refine plan")
print("request", req["approval"], req["options"], req["planFilePath"].endswith("/retry-plan.md"), json.dumps(req["title"]))
print("refined", json.dumps(tools[-1]), state().get("planModeEnabled"))
_, tools, req = prompt("5", "bash:propose retry", None)
print("dismissed", "did not approve plan retry" in tools[-1], state().get("planModeEnabled"))
_, tools, _ = prompt("6", "bash:propose retry", "Approve and execute")
print("approved", "1. Add retry." in tools[-1], state().get("planModeEnabled"))
print("off", prompt("7", "/plan off")[0], state().get("planModeEnabled"))
print("toggle", prompt("8", "/plan")[0], state().get("planModeEnabled"))
send({"id": "n", "type": "new_session"})
for line in p.stdout:
    m = json.loads(line)
    if m.get("type") == "response" and m.get("id") == "n":
        break
print("new session", state().get("planModeEnabled"))
p.stdin.close()
p.wait(timeout=10)
