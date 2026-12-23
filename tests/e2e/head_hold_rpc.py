#!/usr/bin/env python3
"""Committed request heads over RPC (tests/e2e/run.sh; omp b71f0e1662): a tool change while the prompt cache is warm is
held (the next request sends the same system prompt and tools, with a hidden tool-roster notice), `/reload keep` keeps
holding it, `/refresh` (the `/reload` alias) folds it (the following request declares the tool), a later `/reload tree`
has nothing to apply and no subagents to reload, an unknown word is a usage error, and goal mode's tool is declared at
once.
  head_hold_rpc.py <binary> <mock log>"""
import json, subprocess, sys, threading, time

binary, log = sys.argv[1], sys.argv[2]
p = subprocess.Popen([binary, "--mode", "rpc"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
pending, outputs = {}, []
lock = threading.Lock()


def send(o):
    with lock:
        p.stdin.write(json.dumps(o) + "\n")
        p.stdin.flush()


def reader():
    for line in p.stdout:
        try:
            m = json.loads(line)
        except ValueError:
            continue
        t = m.get("type")
        if t == "response":
            pending[m.get("id")] = m
        elif t == "prompt_result":
            pending["prompt:" + str(m.get("id"))] = m
        elif t == "agent_end":
            pending["end"] = pending.get("end", 0) + 1
        elif t == "command_output":
            outputs.append(m.get("text", ""))


threading.Thread(target=reader, daemon=True).start()


def call(o, key=None):
    send(o)
    key = key or o["id"]
    for _ in range(400):
        if key in pending:
            return pending[key]
        time.sleep(0.05)


def command(text):
    n = len(outputs)
    send({"id": "c", "type": "prompt", "message": text})
    for _ in range(400):
        if len(outputs) > n:
            return
        time.sleep(0.05)


def prompt(pid, text):
    ends = pending.get("end", 0)
    send({"id": pid, "type": "prompt", "message": text})
    for _ in range(400):
        if pending.get("end", 0) > ends:
            return
        time.sleep(0.05)


prompt("p1", "say:one")
call({"id": "h", "type": "set_host_tools", "tools": [{"name": "probe_tool", "description": "Probe", "parameters": {"type": "object", "properties": {}}}]})
prompt("p2", "say:two")
command("/reload keep")
command("/refresh")
prompt("p3", "say:three")
command("/reload tree")
command("/reload now")
# goal mode adds its tool as a mode switch: declared by the next request even while the cache is warm (omp d440074365)
call({"id": "g", "type": "goal", "op": "create", "objective": "finish the probe"})
prompt("p4", "say:four")
p.stdin.close()
p.wait(timeout=10)

reqs = [json.loads(l)["body"] for l in open(log) if "/messages" in l]
reqs = [b for b in reqs if b.get("max_tokens") and b.get("messages")]


def names(b):
    return [t["name"] for t in b.get("tools") or []]


def text_of(b):
    return json.dumps(b["messages"])


r1, r2, r3 = reqs[0], reqs[1], reqs[2]
# an Anthropic thread continuation omits a system prompt and tools it already holds: absent means unchanged
print("held-system", r2.get("system", r1["system"]) == r1["system"])
print("held-tools", (names(r2) or names(r1)) == names(r1) and "probe_tool" not in names(r2))
print("roster-notice", "Enabled, callable once the next context refresh declares them: probe_tool." in text_of(r2))
print("folded-tools", "probe_tool" in names(r3))
print("notice-once", "probe_tool." not in json.dumps(r3["messages"][-1]))
print("goal-declared", "goal" in names(reqs[-1]))
print("outputs", " | ".join(outputs))
