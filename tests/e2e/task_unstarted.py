#!/usr/bin/env python3
"""e2e (omp 72eaa5c790): a task run cancelled while it waits for a task.maxConcurrency permit settles (progress
status aborted) and stops counting as running: proc:// no longer lists it as a running agent.

  task_unstarted.py <omc> <agent dir> <models.yml>

Prints "stale running <bool>"."""
import json, os, shutil, subprocess, sys, threading, time

omc, agent, models = sys.argv[1:4]
os.makedirs(agent, exist_ok=True)
shutil.copy(models, agent)
with open(os.path.join(agent, "config.yml"), "w") as f:
    f.write("task:\n  maxConcurrency: 1\n")
p = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "rpc", "--no-session"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL, text=True, env=dict(os.environ, OMC_CODING_AGENT_DIR=agent))
lock = threading.Lock()
frames = []


def reader():
    for line in p.stdout:
        try:
            m = json.loads(line)
        except ValueError:
            continue
        with lock:
            frames.append(m)


threading.Thread(target=reader, daemon=True).start()


def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()


def wait(pred, what):
    for _ in range(400):
        with lock:
            for f in frames:
                if pred(f):
                    return f
        time.sleep(0.05)
    print("timeout", what, [(f["payload"]["progress"].get("id"), f["payload"]["progress"].get("status")) for f in frames if f.get("type") == "subagent_progress"])
    p.kill()
    sys.exit(1)


send({"id": "l", "type": "set_subagent_subscription", "level": "progress"})
wait(lambda f: f.get("id") == "l", "subscription")
send({"id": "p", "type": "prompt", "message": "call:task:" + json.dumps({"context": "ctx", "tasks": [{"name": "Alpha", "task": "slow:30:a"},
                                                                                              {"name": "Beta", "task": "slow:30:b"}]})})
first = wait(lambda f: f.get("type") == "subagent_lifecycle" and f["payload"]["status"] == "started", "started")["payload"]["id"]
queued = "Beta" if first == "Alpha" else "Alpha"
wait(lambda f: f.get("type") == "agent_end", "parent turn")
send({"id": "k", "type": "prompt", "message": "call:write:" + json.dumps({"path": "proc://%s/kill" % queued, "content": ""})})
wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == "k", "kill")
time.sleep(0.5)
send({"id": "r", "type": "prompt", "message": "call:read:" + json.dumps({"path": "proc://"})})
res = wait(lambda f: f.get("type") == "tool_execution_end" and f["toolName"] == "read", "read")["result"]["content"][0]["text"]
print("stale running", any(l.startswith(queued + " ") and "running" in l for l in res.splitlines()))
p.kill()
p.wait(timeout=10)
